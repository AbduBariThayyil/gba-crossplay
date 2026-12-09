#include "audio.h"
#include "emulator.h"
#include "../../core/link_protocol.h"
#include "../../core/turbo_sync.h"

#include <mgba/core/core.h>
#include <mgba/core/interface.h>
#include <mgba/core/serialize.h>
#include <mgba-util/vfs.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/input.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio.h>
#include <mgba/internal/gba/memory.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>

struct CustomSIODriver {
    struct GBASIODriver d;
    struct GBAEmulator* emu;
};

struct CustomAVStream {
    struct mAVStream s;
    struct GBAEmulator* emu;
};

struct RewindSlot {
    uint8_t* data;
    size_t comp_size;
    size_t raw_size;
};

struct GBAEmulator {
    struct mCore* core;
    struct GBA* gba;
    struct CustomSIODriver sio_driver;
    struct CustomAVStream av_stream;

    uint32_t video_buffer[GBA_VIDEO_WIDTH * GBA_VIDEO_HEIGHT];
    uint8_t player_id;
    int socket_fd;

    uint16_t local_send_data;
    uint32_t transfer_counter;

    /* Batched Audio Buffer */
    int16_t audio_buf[256 * 2];
    size_t audio_buf_count;

    GBATurboCoordinator turbo;
    char title[16];
    uint32_t crc32;

    /* In-Memory Rewind Ring Buffer (zlib-compressed, dynamically sized) */
    struct RewindSlot* rewind_ring;
    int rewind_max_slots;
    int rewind_interval_frames;
    int rewind_head;
    int rewind_count;
    uint32_t rewind_frame_tick;
    uint64_t last_rewind_snap_us;

    /* Undo Last Save/Load Snapshot */
    uint8_t* undo_buf;
    size_t undo_size;
    int undo_slot;
    int undo_op; /* 0 = none, 1 = load, 2 = save */
    bool undo_slot_existed;

    /* Pause synchronization (host-controlled) */
    bool is_paused;
};

static bool handle_incoming_packet(GBAEmulator* emu, const GBALinkHeader* hdr, bool* got_sio_reply, GBAPacketSIOMulti* out_sio_reply) {
    if (!emu || !hdr || emu->socket_fd < 0) return false;

    if (hdr->type == PKT_TURBO_STATE) {
        GBAPacketTurbo turbo_pkt;
        if (gba_link_recv_payload(emu->socket_fd, hdr, &turbo_pkt, sizeof(turbo_pkt)) > 0) {
            if (gba_turbo_is_valid_multiplier(turbo_pkt.multiplier)) {
                gba_turbo_set_multiplier(&emu->turbo, turbo_pkt.multiplier);
            }
            gba_turbo_set_remote(&emu->turbo, hdr->player_id, turbo_pkt.is_turbo == 1);
        }
        return true;
    } else if (hdr->type == PKT_HANDSHAKE) {
        GBAPacketHandshake hs;
        if (gba_link_recv_payload(emu->socket_fd, hdr, &hs, sizeof(hs)) > 0 && emu->player_id == 0) {
            GBAPacketWelcome welcome;
            memset(&welcome, 0, sizeof(welcome));
            welcome.assigned_id = 1;
            welcome.total_players = 2;
            welcome.turbo_multiplier = emu->turbo.multiplier;
            snprintf(welcome.host_name, sizeof(welcome.host_name), "%s", emu->title[0] ? emu->title : "GBA Host");
            gba_link_send_packet(emu->socket_fd, PKT_WELCOME, 0, &welcome, sizeof(welcome));
        }
        return true;
    } else if (hdr->type == PKT_PING) {
        GBAPacketPingPong ping;
        if (gba_link_recv_payload(emu->socket_fd, hdr, &ping, sizeof(ping)) > 0) {
            gba_link_send_packet(emu->socket_fd, PKT_PONG, emu->player_id, &ping, sizeof(ping));
        }
        return true;
    } else if (hdr->type == PKT_SIO_MULTI) {
        GBAPacketSIOMulti multi_pkt;
        if (gba_link_recv_payload(emu->socket_fd, hdr, &multi_pkt, sizeof(multi_pkt)) > 0) {
            if (emu->player_id == 0) {
                if (out_sio_reply) *out_sio_reply = multi_pkt;
                if (got_sio_reply) *got_sio_reply = true;
            } else {
                GBAPacketSIOMulti reply;
                memset(&reply, 0, sizeof(reply));
                reply.transfer_id = multi_pkt.transfer_id;
                reply.data[0] = multi_pkt.data[0];
                reply.data[emu->player_id] = emu->local_send_data;
                gba_link_send_packet(emu->socket_fd, PKT_SIO_MULTI, emu->player_id, &reply, sizeof(reply));

                if (emu->gba) {
                    emu->gba->memory.io[REG_SIOMULTI0 >> 1] = multi_pkt.data[0];
                    emu->gba->memory.io[REG_SIOMULTI1 >> 1] = emu->local_send_data;
                    emu->gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
                    emu->gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
                    emu->gba->memory.io[REG_SIOCNT >> 1] &= ~0x00C0;
                    if (emu->gba->memory.io[REG_SIOCNT >> 1] & 0x4000) {
                        GBARaiseIRQ(emu->gba, GBA_IRQ_SIO, 0);
                    }
                }
            }
        }
        return true;
    } else if (hdr->type == PKT_DISCONNECT) {
        gba_emulator_disconnect_network(emu);
        return false;
    } else if (hdr->type == PKT_SAVE_STATE) {
        if (emu->player_id != 0) {
            /* Guest: receive and apply save state */
            GBAPacketSaveState pkt;
            if (gba_link_recv_payload(emu->socket_fd, hdr, &pkt, sizeof(pkt)) > 0) {
                if (!gba_link_state_meta_valid(pkt.slot, pkt.crc32, pkt.data_size, pkt.raw_size, 0)) return true;
                uint8_t* comp = (uint8_t*)malloc(pkt.data_size);
                if (comp && gba_link_recv_state_blob(emu->socket_fd, PKT_SAVE_STATE, comp, pkt.data_size, pkt.data_size) > 0
                    && gba_link_crc32(comp, pkt.data_size) == pkt.crc32) {
                    uLongf destLen = (uLongf)pkt.raw_size;
                    uint8_t* raw = (uint8_t*)malloc(destLen);
                    if (raw && uncompress(raw, &destLen, comp, (uLong)pkt.data_size) == Z_OK) {
                        struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
                        if (vf) {
                            mCoreLoadStateNamed(emu->core, vf, 0);
                            vf->close(vf);
                        }
                    }
                    free(raw);
                }
                free(comp);
            }
        }
        return true;
    } else if (hdr->type == PKT_LOAD_STATE) {
        if (emu->player_id != 0) {
            /* Guest: receive and apply load state */
            GBAPacketLoadState pkt;
            if (gba_link_recv_payload(emu->socket_fd, hdr, &pkt, sizeof(pkt)) > 0) {
                if (!gba_link_state_meta_valid(pkt.slot, pkt.crc32, pkt.data_size, pkt.raw_size, 0)) return true;
                uint8_t* comp = (uint8_t*)malloc(pkt.data_size);
                if (comp && gba_link_recv_state_blob(emu->socket_fd, PKT_LOAD_STATE, comp, pkt.data_size, pkt.data_size) > 0
                    && gba_link_crc32(comp, pkt.data_size) == pkt.crc32) {
                    uLongf destLen = (uLongf)pkt.raw_size;
                    uint8_t* raw = (uint8_t*)malloc(destLen);
                    if (raw && uncompress(raw, &destLen, comp, (uLong)pkt.data_size) == Z_OK) {
                        struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
                        if (vf) {
                            mCoreLoadStateNamed(emu->core, vf, 0);
                            emu->core->runFrame(emu->core);
                            vf->close(vf);
                        }
                    }
                    free(raw);
                }
                free(comp);
            }
        }
        return true;
    } else if (hdr->type == PKT_PAUSE_SYNC) {
        if (emu->player_id != 0) {
            /* Guest: sync pause state from host */
            GBAPacketPauseSync pkt;
            if (gba_link_recv_payload(emu->socket_fd, hdr, &pkt, sizeof(pkt)) > 0) {
                emu->is_paused = pkt.is_paused;
            }
        }
        return true;
    } else {
        char sink[256];
        gba_link_recv_payload(emu->socket_fd, hdr, sink, sizeof(sink));
        return true;
    }
}

static void av_post_audio_frame(struct mAVStream* stream, int16_t left, int16_t right) {
    struct CustomAVStream* custom = (struct CustomAVStream*)stream;
    if (!custom || !custom->emu) return;
    GBAEmulator* emu = custom->emu;

    static uint32_t s_sample_counter = 0;
    s_sample_counter++;

    /* Network is polled only on the emu thread (step_frame / SIO write),
     * never from this audio callback (the old poll raced the emu thread). */
    bool turbo_on = gba_turbo_is_active(&emu->turbo);
    uint8_t mult = emu->turbo.multiplier;
    if (!gba_turbo_audio_keep(&emu->turbo, s_sample_counter)) return;

    int repeat = 1;
    if (turbo_on && mult == GBA_SPEED_0_50X) repeat = 2;
    else if (turbo_on && mult == GBA_SPEED_0_25X) repeat = 4;

    for (int r = 0; r < repeat; r++) {
        emu->audio_buf[emu->audio_buf_count * 2] = left;
        emu->audio_buf[emu->audio_buf_count * 2 + 1] = right;
        emu->audio_buf_count++;

        if (emu->audio_buf_count >= 256) {
            gba_audio_feed(emu->audio_buf, emu->audio_buf_count, turbo_on);
            emu->audio_buf_count = 0;
        }
    }
}

static uint16_t sio_write_register(struct GBASIODriver* driver, uint32_t address, uint16_t value) {
    struct CustomSIODriver* custom = (struct CustomSIODriver*)driver;
    if (!custom || !custom->emu) return value;
    GBAEmulator* emu = custom->emu;
    if (!emu || !emu->gba) return value;

    if (address == REG_SIOMLT_SEND) {
        emu->local_send_data = value;
        if (emu->socket_fd >= 0 && emu->player_id != 0) {
            gba_emulator_process_network(emu);
        }
        return value;
    }

    if (address == REG_SIOCNT) {
        /* Check Start bit (Bit 7 = 0x80) */
        if (value & 0x80) {
            if (emu->socket_fd >= 0) {
                if (emu->player_id == 0) {
                    /* Master: Send multi packet to Client with extended timeout for Gen 3 multiplayer */
                    GBAPacketSIOMulti pkt;
                    memset(&pkt, 0, sizeof(pkt));
                    pkt.transfer_id = ++emu->transfer_counter;
                    pkt.data[0] = emu->local_send_data;
                    pkt.siocnt = value;

                    if (gba_link_send_packet(emu->socket_fd, PKT_SIO_MULTI, 0, &pkt, sizeof(pkt)) < 0) {
                        gba_emulator_disconnect_network(emu);
                        return (value & ~0x0080) | 0x0040;
                    }

                    /* Extended timeout for SIO reply (Gen 3 multiplayer handshake needs ~50-100ms) */
                    int max_attempts = 120;
                    bool got_reply = false;
                    GBAPacketSIOMulti client_pkt;
                    memset(&client_pkt, 0, sizeof(client_pkt));

                    /* Socket is permanently nonblocking (gba_link_configure_socket). */
                    for (int attempt = 0; attempt < max_attempts && !got_reply && emu->socket_fd >= 0; attempt++) {
                        GBALinkHeader reply_hdr;
                        int r = gba_link_recv_header(emu->socket_fd, &reply_hdr);
                        if (r > 0) {
                            if (!handle_incoming_packet(emu, &reply_hdr, &got_reply, &client_pkt)) {
                                break;
                            }
                            continue;
                        } else if (r == GBA_LINK_RECV_WOULDBLOCK) {
                            struct pollfd pfd = { .fd = emu->socket_fd, .events = POLLIN, .revents = 0 };
                            if (poll(&pfd, 1, 1) <= 0) {
                                continue;
                            }
                        } else {
                            gba_emulator_disconnect_network(emu);
                            break;
                        }
                    }

                    if (got_reply && emu->gba) {
                        emu->gba->memory.io[REG_SIOMULTI0 >> 1] = pkt.data[0];
                        emu->gba->memory.io[REG_SIOMULTI1 >> 1] = client_pkt.data[1];
                        emu->gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
                        emu->gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;

                        /* Clear Start bit, Clear Error bit, Set Ready bit */
                        value = (value & ~0x00C0) | 0x0008;

                        if (value & 0x4000) {
                            GBARaiseIRQ(emu->gba, GBA_IRQ_SIO, 0);
                        }
                    } else {
                        /* Link timeout: set Error bit (0x40), clear Start bit (0x80) */
                        value = (value & ~0x0080) | 0x0040;
                    }
                } else {
                    /* Slave: drain any pending packets */
                    gba_emulator_process_network(emu);
                }
            } else {
                /* No cable connected in single player: clear Start bit, set Error bit */
                value = (value & ~0x0080) | 0x0040;
            }
        } else if (emu->socket_fd >= 0) {
            /* Keep Ready bit set when cable is connected */
            value |= 0x0008;
            if (emu->player_id != 0) {
                value |= 0x0004;
            }
        }
        return value;
    }

    return value;
}

static void on_turbo_changed_cb(bool active, uint8_t multiplier, void* userdata) {
    GBAEmulator* emu = (GBAEmulator*)userdata;
    if (!emu || emu->socket_fd < 0 || emu->player_id != 0) return;

    GBAPacketTurbo pkt;
    pkt.is_turbo = active ? 1 : 0;
    pkt.multiplier = multiplier;
    pkt.sender_id = emu->player_id;

    gba_link_send_packet(emu->socket_fd, PKT_TURBO_STATE, emu->player_id, &pkt, sizeof(pkt));
}

GBAEmulator* gba_emulator_create(const char* rom_path, uint8_t player_id, int socket_fd) {
    if (!rom_path) return NULL;

    GBAEmulator* emu = (GBAEmulator*)calloc(1, sizeof(GBAEmulator));
    if (!emu) return NULL;

    emu->player_id = player_id;
    emu->socket_fd = socket_fd;
    gba_turbo_init(&emu->turbo, player_id, 3);
    gba_turbo_set_callback(&emu->turbo, on_turbo_changed_cb, emu);

    emu->core = mCoreFind(rom_path);
    if (!emu->core) {
        fprintf(stderr, "Failed to load mGBA core for: %s\n", rom_path);
        free(emu);
        return NULL;
    }

    mCoreInitConfig(emu->core, "mgba");
    if (!emu->core->init(emu->core)) {
        fprintf(stderr, "Failed to init core\n");
        emu->core->deinit(emu->core);
        free(emu);
        return NULL;
    }

    emu->core->setVideoBuffer(emu->core, (color_t*)emu->video_buffer, GBA_VIDEO_WIDTH);

    if (!mCoreLoadFile(emu->core, rom_path)) {
        fprintf(stderr, "Failed to load ROM file: %s\n", rom_path);
        emu->core->deinit(emu->core);
        free(emu);
        return NULL;
    }

    mCoreAutoloadSave(emu->core);
    emu->core->reset(emu->core);

    /* Setup Audio */
    memset(&emu->av_stream, 0, sizeof(emu->av_stream));
    emu->av_stream.emu = emu;
    emu->av_stream.s.postAudioFrame = av_post_audio_frame;
    emu->core->setAVStream(emu->core, &emu->av_stream.s);

    /* Attach SIO Driver to GBA board */
    emu->gba = (struct GBA*)emu->core->board;
    if (emu->gba) {
        memset(&emu->sio_driver, 0, sizeof(emu->sio_driver));
        emu->sio_driver.emu = emu;
        emu->sio_driver.d.writeRegister = sio_write_register;
        GBASIOSetDriver(&emu->gba->sio, &emu->sio_driver.d, SIO_MULTI);

        /* Initialize SIO multi registers */
        emu->gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
        emu->gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
        emu->gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
        emu->gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
    }

    /* Extract Title */
    emu->core->getGameTitle(emu->core, emu->title);

    /* Default Rewind: 10 minutes @ 10-frame interval */
    gba_emulator_configure_rewind(emu, 10, 10);

    return emu;
}

static void rewind_free_ring(GBAEmulator* emu) {
    if (!emu || !emu->rewind_ring) return;
    for (int i = 0; i < emu->rewind_max_slots; i++) {
        free(emu->rewind_ring[i].data);
    }
    free(emu->rewind_ring);
    emu->rewind_ring = NULL;
    emu->rewind_max_slots = 0;
    emu->rewind_head = 0;
    emu->rewind_count = 0;
}

void gba_emulator_configure_rewind(GBAEmulator* emu, int minutes, int interval_frames) {
    if (!emu) return;
    rewind_free_ring(emu);
    if (minutes <= 0) {
        emu->rewind_interval_frames = 10;
        return;
    }
    if (interval_frames < 1) interval_frames = 10;
    int slots = (minutes * 60 * 60) / interval_frames;
    if (slots < 60) slots = 60;
    if (slots > 10800) slots = 10800; /* Safety cap (~30 mins @ 10f) */

    emu->rewind_ring = calloc((size_t)slots, sizeof(*emu->rewind_ring));
    if (emu->rewind_ring) {
        emu->rewind_max_slots = slots;
        emu->rewind_interval_frames = interval_frames;
    }
}

void gba_emulator_flush_save(GBAEmulator* emu) {
    if (!emu || !emu->gba || !emu->gba->memory.savedata.vf) return;
    struct VFile* vf = emu->gba->memory.savedata.vf;
    if (vf->sync) {
        vf->sync(vf, NULL, 0);
    }
}

void gba_emulator_reset_reload_save(GBAEmulator* emu) {
    if (!emu || !emu->core) return;
    mCoreAutoloadSave(emu->core);
    emu->core->reset(emu->core);
    gba_audio_clear();
    emu->audio_buf_count = 0;
    emu->rewind_head = 0;
    emu->rewind_count = 0;
}

void gba_emulator_destroy(GBAEmulator* emu) {
    if (!emu) return;

    gba_emulator_disconnect_network(emu);
    gba_emulator_flush_save(emu);

    if (emu->gba) {
        GBASIOSetDriver(&emu->gba->sio, NULL, SIO_MULTI);
    }

    if (emu->core) {
        mCoreSaveState(emu->core, 0, 0);
        emu->core->unloadROM(emu->core);
        emu->core->deinit(emu->core);
    }
    rewind_free_ring(emu);
    free(emu->undo_buf);
    free(emu);
}

static void rewind_capture_snapshot(GBAEmulator* emu) {
    if (!emu || !emu->core || !emu->rewind_ring || emu->rewind_max_slots <= 0) return;
    struct VFile* vf = VFileMemChunk(NULL, 0);
    if (!vf) return;
    if (mCoreSaveStateNamed(emu->core, vf, 0)) {
        size_t sz = vf->size(vf);
        if (sz > 0) {
            uint8_t* raw = (uint8_t*)malloc(sz);
            if (raw) {
                vf->seek(vf, 0, SEEK_SET);
                if (vf->read(vf, raw, sz) == (ssize_t)sz) {
                    uLongf comp_bound = compressBound((uLong)sz);
                    uint8_t* comp = (uint8_t*)malloc(comp_bound);
                    if (comp && compress2(comp, &comp_bound, raw, (uLong)sz, Z_BEST_SPEED) == Z_OK) {
                        uint8_t* shrunk = (uint8_t*)realloc(comp, comp_bound);
                        int idx = emu->rewind_head;
                        free(emu->rewind_ring[idx].data);
                        emu->rewind_ring[idx].data = shrunk ? shrunk : comp;
                        emu->rewind_ring[idx].comp_size = (size_t)comp_bound;
                        emu->rewind_ring[idx].raw_size = sz;
                        emu->rewind_head = (idx + 1) % emu->rewind_max_slots;
                        if (emu->rewind_count < emu->rewind_max_slots) emu->rewind_count++;
                    } else {
                        free(comp);
                    }
                }
                free(raw);
            }
        }
    }
    vf->close(vf);
}

bool gba_emulator_rewind_step(GBAEmulator* emu) {
    if (!emu || !emu->core || !emu->rewind_ring || emu->rewind_max_slots <= 0 || emu->rewind_count <= 0) return false;

    emu->rewind_head = (emu->rewind_head - 1 + emu->rewind_max_slots) % emu->rewind_max_slots;
    emu->rewind_count--;
    int idx = emu->rewind_head;

    uint8_t* comp = emu->rewind_ring[idx].data;
    size_t comp_sz = emu->rewind_ring[idx].comp_size;
    size_t raw_sz = emu->rewind_ring[idx].raw_size;
    emu->rewind_ring[idx].data = NULL;
    emu->rewind_ring[idx].comp_size = 0;
    emu->rewind_ring[idx].raw_size = 0;

    if (!comp || comp_sz == 0 || raw_sz == 0) {
        free(comp);
        return false;
    }

    uint8_t* raw = (uint8_t*)malloc(raw_sz);
    bool ok = false;
    uLongf dest_len = (uLongf)raw_sz;
    if (raw && uncompress(raw, &dest_len, comp, (uLong)comp_sz) == Z_OK) {
        struct VFile* vf = VFileMemChunk(raw, (size_t)dest_len);
        if (vf) {
            ok = mCoreLoadStateNamed(emu->core, vf, 0);
            vf->close(vf);
        }
    }
    free(raw);
    free(comp);

    if (ok) {
        gba_audio_clear();
        emu->audio_buf_count = 0;
        /* Render one frame so video_buffer updates immediately */
        emu->core->runFrame(emu->core);
    }
    return ok;
}

float gba_emulator_get_rewind_fill(const GBAEmulator* emu) {
    if (!emu || emu->rewind_max_slots <= 0) return 0.0f;
    float r = (float)emu->rewind_count / (float)emu->rewind_max_slots;
    if (r < 0.0f) r = 0.0f;
    if (r > 1.0f) r = 1.0f;
    return r;
}

void gba_emulator_step_frame(GBAEmulator* emu) {
    if (!emu || !emu->core) return;

    /* Skip frame if paused (for MP save/load sync) */
    if (emu->is_paused) return;

    bool turbo_on = gba_turbo_is_active(&emu->turbo);
    if (emu->gba) emu->gba->video.frameskip = 0; /* pacing is the deadline only (no double-count) */

    if (emu->socket_fd < 0 && emu->rewind_max_slots > 0 && emu->rewind_interval_frames > 0) {
        if ((emu->rewind_frame_tick++ % (uint32_t)emu->rewind_interval_frames) == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            uint64_t now_us = (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
            if (!turbo_on || (now_us - emu->last_rewind_snap_us) >= 200000ULL) {
                rewind_capture_snapshot(emu);
                emu->last_rewind_snap_us = now_us;
            }
        }
    }

    if (emu->socket_fd >= 0) {
        gba_emulator_process_network(emu);
    }
    emu->core->runFrame(emu->core);

    /* Flush any pending batched audio samples */
    if (emu->audio_buf_count > 0) {
        gba_audio_feed(emu->audio_buf, emu->audio_buf_count, gba_turbo_is_active(&emu->turbo));
        emu->audio_buf_count = 0;
    }
}

void gba_emulator_set_keys(GBAEmulator* emu, uint32_t keys_bitmask) {
    if (!emu || !emu->core) return;
    emu->core->setKeys(emu->core, keys_bitmask);
}

const uint32_t* gba_emulator_get_pixels(const GBAEmulator* emu) {
    return emu ? emu->video_buffer : NULL;
}

void gba_emulator_process_network(GBAEmulator* emu) {
    if (!emu || emu->socket_fd < 0) return;

    /* Socket is permanently nonblocking; recv_header returns WOULDBLOCK. */

    GBALinkHeader hdr;
    while (emu->socket_fd >= 0) {
        int r = gba_link_recv_header(emu->socket_fd, &hdr);
        if (r == GBA_LINK_RECV_WOULDBLOCK) {
            break;
        }
        if (r <= 0) {
            gba_emulator_disconnect_network(emu);
            break;
        }
        if (!handle_incoming_packet(emu, &hdr, NULL, NULL)) {
            break;
        }
    }

}

GBATurboCoordinator* gba_emulator_get_turbo(GBAEmulator* emu) {
    return emu ? &emu->turbo : NULL;
}

const char* gba_emulator_get_title(const GBAEmulator* emu) {
    return emu ? emu->title : "Unknown";
}

uint32_t gba_emulator_get_crc32(const GBAEmulator* emu) {
    return emu ? emu->crc32 : 0;
}

bool gba_emulator_save_state(GBAEmulator* emu, int slot) {
    if (!emu || !emu->core || slot < 1 || slot > 9) return false;
    /* Back up existing slot contents for Ctrl+Z undo */
    free(emu->undo_buf);
    emu->undo_buf = NULL;
    emu->undo_size = 0;
    emu->undo_slot = slot;
    emu->undo_slot_existed = false;
    struct VFile* prev = mCoreGetState(emu->core, slot, false);
    if (prev) {
        size_t sz = prev->size(prev);
        if (sz > 0) {
            uint8_t* buf = (uint8_t*)malloc(sz);
            if (buf) {
                prev->seek(prev, 0, SEEK_SET);
                if (prev->read(prev, buf, sz) == (ssize_t)sz) {
                    emu->undo_buf = buf;
                    emu->undo_size = sz;
                    emu->undo_slot_existed = true;
                } else {
                    free(buf);
                }
            }
        }
        prev->close(prev);
    }
    bool ok = mCoreSaveState(emu->core, slot, 0);
    if (ok) emu->undo_op = 2;
    return ok;
}

bool gba_emulator_load_state(GBAEmulator* emu, int slot) {
    if (!emu || !emu->core || slot < 1 || slot > 9) return false;
    /* Snapshot current RAM before loading for Ctrl+Z undo */
    uint8_t* pre_buf = NULL;
    size_t pre_sz = 0;
    struct VFile* mem = VFileMemChunk(NULL, 0);
    if (mem) {
        if (mCoreSaveStateNamed(emu->core, mem, 0)) {
            size_t sz = mem->size(mem);
            if (sz > 0) {
                pre_buf = (uint8_t*)malloc(sz);
                if (pre_buf) {
                    mem->seek(mem, 0, SEEK_SET);
                    if (mem->read(mem, pre_buf, sz) == (ssize_t)sz) {
                        pre_sz = sz;
                    } else {
                        free(pre_buf);
                        pre_buf = NULL;
                    }
                }
            }
        }
        mem->close(mem);
    }

    bool ok = mCoreLoadState(emu->core, slot, 0);
    if (ok) {
        free(emu->undo_buf);
        emu->undo_buf = pre_buf;
        emu->undo_size = pre_sz;
        emu->undo_slot = slot;
        emu->undo_op = 1;
        gba_audio_clear();
        emu->audio_buf_count = 0;
    } else {
        free(pre_buf);
    }
    return ok;
}

/* Multiplayer Save/Load - Host only, uses dedicated slots 10-18 */
bool gba_emulator_save_multiplayer_state(GBAEmulator* emu, int slot) {
    if (!emu || !emu->core || slot < 1 || slot > 9) return false;
    if (emu->socket_fd < 0 || emu->player_id != 0) return false; // Host only

    int mpSlot = slot + 9; // Map to slots 10-18

    /* Broadcast pause to guest FIRST so they pause before saving */
    GBAPacketPauseSync pausePkt = { .is_paused = 1 };
    gba_link_send_packet(emu->socket_fd, PKT_PAUSE_SYNC, emu->player_id, &pausePkt, sizeof(pausePkt));
    usleep(5000); // Give guest time to process

    /* Serialize save state to memory */
    struct VFile* vf = VFileMemChunk(NULL, 0);
    if (!vf) return false;

    bool ok = false;
    if (mCoreSaveStateNamed(emu->core, vf, 0)) {
        size_t sz = vf->size(vf);
        if (sz > 0) {
            uint8_t* raw = (uint8_t*)malloc(sz);
            if (raw) {
                vf->seek(vf, 0, SEEK_SET);
                if (vf->read(vf, raw, sz) == (ssize_t)sz) {
                    uLongf compBound = compressBound((uLong)sz);
                    uint8_t* comp = (uint8_t*)malloc(compBound);
                    if (comp && compress2(comp, &compBound, raw, (uLong)sz, Z_BEST_SPEED) == Z_OK) {
                        /* Broadcast to guest */
                        GBAPacketSaveState pkt;
                        pkt.slot = (uint32_t)slot;
                        pkt.crc32 = gba_link_crc32(comp, compBound);
                        pkt.data_size = (uint32_t)compBound;
                        pkt.raw_size = (uint32_t)sz;

                        if (gba_link_send_state_blob(emu->socket_fd, PKT_SAVE_STATE, emu->player_id, &pkt, sizeof(pkt), comp, compBound) == 0) {
                            /* Save locally */
                            ok = mCoreSaveState(emu->core, mpSlot, 0);
                        }
                    }
                    if (comp) free(comp);
                }
                free(raw);
            }
        }
    }
    vf->close(vf);

    /* Resume emulation */
    GBAPacketPauseSync resumePkt = { .is_paused = 0 };
    gba_link_send_packet(emu->socket_fd, PKT_PAUSE_SYNC, emu->player_id, &resumePkt, sizeof(resumePkt));

    return ok;
}

bool gba_emulator_load_multiplayer_state(GBAEmulator* emu, int slot) {
    if (!emu || !emu->core || slot < 1 || slot > 9) return false;
    if (emu->socket_fd < 0 || emu->player_id != 0) return false; // Host only

    int mpSlot = slot + 9; // Map to slots 10-18

    /* Broadcast pause to guest FIRST so they pause before loading */
    GBAPacketPauseSync pausePkt = { .is_paused = 1 };
    gba_link_send_packet(emu->socket_fd, PKT_PAUSE_SYNC, emu->player_id, &pausePkt, sizeof(pausePkt));
    usleep(5000); // Give guest time to process

    /* Load locally first */
    bool ok = mCoreLoadState(emu->core, mpSlot, 0);

    /* Broadcast load state to guest */
    if (ok && emu->socket_fd >= 0) {
        struct VFile* vf = VFileMemChunk(NULL, 0);
        if (vf && mCoreSaveStateNamed(emu->core, vf, 0)) {
            size_t sz = vf->size(vf);
            if (sz > 0) {
                uint8_t* raw = (uint8_t*)malloc(sz);
                if (raw) {
                    vf->seek(vf, 0, SEEK_SET);
                    if (vf->read(vf, raw, sz) == (ssize_t)sz) {
                        uLongf compBound = compressBound((uLong)sz);
                        uint8_t* comp = (uint8_t*)malloc(compBound);
                        if (comp && compress2(comp, &compBound, raw, (uLong)sz, Z_BEST_SPEED) == Z_OK) {
                            GBAPacketLoadState pkt;
                            pkt.slot = (uint32_t)slot;
                            pkt.crc32 = gba_link_crc32(comp, compBound);
                            pkt.data_size = (uint32_t)compBound;
                            pkt.raw_size = (uint32_t)sz;

                            gba_link_send_state_blob(emu->socket_fd, PKT_LOAD_STATE, emu->player_id, &pkt, sizeof(pkt), comp, compBound);
                        }
                        if (comp) free(comp);
                    }
                    free(raw);
                }
            }
        }
        if (vf) vf->close(vf);
    }

    /* Resume emulation */
    GBAPacketPauseSync resumePkt = { .is_paused = 0 };
    gba_link_send_packet(emu->socket_fd, PKT_PAUSE_SYNC, emu->player_id, &resumePkt, sizeof(resumePkt));

    return ok;
}

int gba_emulator_undo_last_state_op(GBAEmulator* emu) {
    if (!emu || !emu->core || emu->undo_op == 0) return 0;
    int op = emu->undo_op;
    if (op == 1 && emu->undo_buf && emu->undo_size > 0) {
        struct VFile* vf = VFileMemChunk(emu->undo_buf, emu->undo_size);
        bool ok = false;
        if (vf) {
            ok = mCoreLoadStateNamed(emu->core, vf, 0);
            vf->close(vf);
        }
        if (ok) {
            gba_audio_clear();
            emu->audio_buf_count = 0;
            emu->core->runFrame(emu->core);
        }
        emu->undo_op = 0;
        return ok ? 1 : 0;
    } else if (op == 2 && emu->undo_slot >= 1 && emu->undo_slot <= 9) {
        if (emu->undo_slot_existed && emu->undo_buf && emu->undo_size > 0) {
            struct VFile* dst = mCoreGetState(emu->core, emu->undo_slot, true);
            if (dst) {
                dst->seek(dst, 0, SEEK_SET);
                dst->write(dst, emu->undo_buf, emu->undo_size);
                dst->close(dst);
            }
        }
        emu->undo_op = 0;
        return 2;
    }
    return 0;
}

bool gba_emulator_has_state(GBAEmulator* emu, int slot) {
    if (!emu || !emu->core || slot < 1 || slot > 9) return false;
    struct VFile* vf = mCoreGetState(emu->core, slot, false);
    if (vf) {
        size_t sz = vf->size(vf);
        vf->close(vf);
        return sz > 0;
    }
    return false;
}

void gba_emulator_set_network(GBAEmulator* emu, int socket_fd, uint8_t player_id) {
    if (!emu) return;
    if (emu->socket_fd >= 0 && emu->socket_fd != socket_fd) {
        close(emu->socket_fd);
    }
    emu->socket_fd = socket_fd;
    emu->player_id = player_id;
    emu->transfer_counter = 0;
    gba_turbo_init(&emu->turbo, player_id, emu->turbo.multiplier);
    gba_turbo_set_callback(&emu->turbo, on_turbo_changed_cb, emu);

    if (socket_fd >= 0) {
        /* Enable TCP_NODELAY and SO_NOSIGPIPE for sub-millisecond packet transmission */
        gba_link_configure_socket(socket_fd);
    }

    if (emu->gba) {
        /* Set player ID in REG_SIOCNT:
           Bits 4-5: 00 = Master (Player 1), 01 = Slave 1 (Player 2)
           Bit 2: Slave flag, Bit 3: Ready/SD flag */
        uint16_t siocnt = emu->gba->memory.io[REG_SIOCNT >> 1];
        siocnt = (siocnt & ~0x003C) | ((player_id & 0x03) << 4);
        if (socket_fd >= 0) {
            siocnt |= 0x0008;
            if (player_id != 0) siocnt |= 0x0004;
        }
        siocnt &= ~0x00C0; /* Clear error and start bits */
        emu->gba->memory.io[REG_SIOCNT >> 1] = siocnt;

        /* Reset Multi-play data registers */
        emu->gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
        emu->gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
        emu->gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
        emu->gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
    }
}

void gba_emulator_disconnect_network(GBAEmulator* emu) {
    if (!emu) return;
    if (emu->socket_fd >= 0) {
        gba_link_send_packet(emu->socket_fd, PKT_DISCONNECT, emu->player_id, NULL, 0);
        close(emu->socket_fd);
        emu->socket_fd = -1;
    }
    emu->player_id = 0;
    emu->transfer_counter = 0;
    gba_turbo_init(&emu->turbo, 0, emu->turbo.multiplier);
    gba_turbo_set_callback(&emu->turbo, on_turbo_changed_cb, emu);

    if (emu->gba) {
        /* Reset back to Single Player / Master ID 0 */
        emu->gba->memory.io[REG_SIOCNT >> 1] &= ~0x0030;
        emu->gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
        emu->gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
        emu->gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
        emu->gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
    }
}

int gba_emulator_get_socket(const GBAEmulator* emu) {
    return emu ? emu->socket_fd : -1;
}
