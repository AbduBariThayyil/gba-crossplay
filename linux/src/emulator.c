#include "audio.h"
#include "emulator.h"
#include "../../core/link_protocol.h"
#include "../../core/turbo_sync.h"

#include <mgba/core/core.h>
#include <mgba/core/config.h>
#include <mgba/core/interface.h>
#include <mgba/core/log.h>
#include <mgba/core/serialize.h>
#include <mgba-util/vfs.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/input.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio.h>
#include <mgba/internal/gba/memory.h>

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>
#include <poll.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>

struct CustomSIODriver {
    struct GBASIODriver d;
    struct GBAEmulator* emu;
};

/* mCoreInitConfig() installs a default stdout logger that runs on the core's
 * hot path (BIOS/DMA/memory diagnostics on every frame), which both floods
 * stdout and costs measurable CPU. Link_Boy has no log surfacing UI, so keep
 * the mGBA core quiet unless a diagnostics logger is added later. */
static void silent_mgba_log(struct mLogger* logger, int category,
                            enum mLogLevel level, const char* format, va_list args) {
    (void)logger;
    (void)category;
    (void)level;
    (void)format;
    (void)args;
}

static struct mLogger silent_mgba_logger = {
    .log = silent_mgba_log,
    .filter = NULL,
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

    /* Batched Audio Buffer + Turbo Box-Average Resampler */
    int16_t audio_buf[256 * 2];
    size_t audio_buf_count;
    int32_t turbo_acc_l;
    int32_t turbo_acc_r;
    uint32_t turbo_acc_n;

    GBATurboCoordinator turbo;
    char title[16];
    uint32_t crc32;

    /* Lockstep & State Sync */
    uint32_t frame_id;
    uint32_t remote_frame_id;
    bool peer_ready;
    bool local_in_sio;
    bool peer_in_sio;
    uint64_t last_heartbeat_us;
    struct mTimingEvent sio_event;
    uint32_t sio_waiting_transfer_id;
    uint16_t sio_pending_siocnt;
    uint16_t sio_reply_data;
    bool sio_reply_ready;
    uint16_t sio_start_word;       /* SIOMLT_SEND latched when the transfer starts */
    uint64_t sio_wait_deadline_us; /* wall-clock bound for waiting on the peer reply */
    bool sio_active;
    bool in_run_frame;

    bool state_ack_received;
    bool state_ack_ok;
    uint8_t state_ack_kind;
    uint32_t state_ack_frame;
    uint32_t expected_state_ack_frame;
    uint8_t expected_state_ack_kind;
    bool pending_snapshot_ack;
    bool pause_ack_received;
    bool host_menu_paused;
    char rwb_path[1024];
    bool resume_on_start;
    bool persistent_rewind;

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

static void sync_sio_registers(GBAEmulator* emu, bool clear_busy) {
    if (!emu || !emu->gba) return;
    uint16_t siocnt = emu->gba->sio.siocnt;
    if ((siocnt & 0x3000) == 0 && (emu->gba->memory.io[REG_SIOCNT >> 1] & 0x3000) != 0) {
        siocnt = emu->gba->memory.io[REG_SIOCNT >> 1];
    }
    siocnt = (siocnt & ~0x003C) | ((emu->player_id & 0x03) << 4);
    if (emu->socket_fd >= 0) {
        siocnt |= 0x0008; /* Ready / SD high */
        if (emu->player_id != 0) siocnt |= 0x0004; /* Slave flag */
    }
    if (clear_busy) siocnt &= ~0x00C0;
    emu->gba->sio.siocnt = siocnt;
    emu->gba->memory.io[REG_SIOCNT >> 1] = siocnt;
}

/* Read an exact fixed-size payload. Oversized payloads are drained by
 * gba_link_recv_payload and rejected (-3) while keeping framing aligned;
 * truncated/short payloads are rejected without acting on partial data.
 * A stalled/EOF read means the stream can no longer be trusted: drop link. */
static bool recv_expected(GBAEmulator* emu, const GBALinkHeader* hdr, void* out, size_t out_sz) {
    if (!emu || !hdr || !out || emu->socket_fd < 0) return false;
    int r = gba_link_recv_payload(emu->socket_fd, hdr, out, out_sz);
    if (r == (int)out_sz) return true;
    if (r == -1 || (r == 0 && hdr->length > 0)) {
        gba_emulator_disconnect_network(emu);
    }
    return false;
}

static void send_state_ack_pkt(GBAEmulator* emu, uint32_t frame_id, uint8_t kind, bool ok) {
    if (!emu || emu->socket_fd < 0) return;
    GBAPacketStateAck ack = { .frame_id = frame_id, .kind = kind, .ok = ok ? 1 : 0, .pad = 0 };
    gba_link_send_packet(emu->socket_fd, PKT_STATE_ACK, emu->player_id, &ack, sizeof(ack));
}

/* Leave the SIO unit in an idle, unlinked state (BUSY/IRQ clear, ready line
 * high) with the network timer cancelled. Without clearing BUSY+IRQ a game
 * disconnected mid-transfer stays frozen waiting for a completion that can
 * never arrive. */
static void reset_sio_after_unlink(GBAEmulator* emu) {
    if (!emu || !emu->gba) return;
    if (mTimingIsScheduled(&emu->gba->timing, &emu->sio_event)) {
        mTimingDeschedule(&emu->gba->timing, &emu->sio_event);
    }
    uint16_t cnt = emu->gba->sio.siocnt;
    if ((cnt & 0x3000) == 0 && (emu->gba->memory.io[REG_SIOCNT >> 1] & 0x3000) != 0) {
        cnt = emu->gba->memory.io[REG_SIOCNT >> 1];
    }
    cnt &= ~0x00F4; /* BUSY (0x80), IRQ (0x40), slave/ID bits (0x34) */
    cnt |= 0x0008;  /* ready/idle line high when unlinked */
    emu->gba->sio.siocnt = cnt;
    emu->gba->memory.io[REG_SIOCNT >> 1] = cnt;
    emu->gba->sio.rcnt |= 1;
    emu->gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
    emu->gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
    emu->gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
    emu->gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
}

/* Send a full compressed snapshot of the Host's current state so a joining
 * Guest (including a mid-game accept after the Host already played) starts
 * from the exact same game state instead of a fresh boot. The Guest's blob
 * branch loads it and replies PKT_STATE_ACK. */
static bool send_host_state_snapshot(GBAEmulator* emu) {
    if (!emu || !emu->core || emu->socket_fd < 0) return false;
    struct VFile* mem = VFileMemChunk(NULL, 0);
    if (!mem) return false;
    uint8_t* raw = NULL;
    uint8_t* comp = NULL;
    bool ok = false;
    size_t raw_len = 0;
    if (mCoreSaveStateNamed(emu->core, mem, 0)) {
        raw_len = mem->size(mem);
        if (raw_len > 0 && raw_len <= GBA_LINK_MAX_STATE_SIZE) {
            raw = (uint8_t*)malloc(raw_len);
            if (raw) {
                mem->seek(mem, 0, SEEK_SET);
                if (mem->read(mem, raw, raw_len) == (ssize_t)raw_len) {
                    uLongf comp_len = compressBound((uLong)raw_len);
                    if (comp_len <= GBA_LINK_MAX_STATE_SIZE) {
                        comp = (uint8_t*)malloc((size_t)comp_len);
                        if (comp && compress2(comp, &comp_len, raw, (uLong)raw_len, Z_BEST_SPEED) == Z_OK) {
                            GBAPacketSaveState meta;
                            memset(&meta, 0, sizeof(meta));
                            meta.slot = 1;
                            meta.crc32 = gba_link_crc32(comp, (size_t)comp_len);
                            meta.data_size = (uint32_t)comp_len;
                            meta.raw_size = (uint32_t)raw_len;
                            meta.frame_id = emu->frame_id;
                            meta.transfer_counter = emu->transfer_counter;
                            emu->pending_snapshot_ack = true;
                            if (gba_link_send_state_blob(emu->socket_fd, PKT_SAVE_STATE, 0,
                                                         &meta, sizeof(meta), comp, (size_t)comp_len) == 0) {
                                ok = true;
                            } else {
                                emu->pending_snapshot_ack = false;
                            }
                        }
                    }
                }
            }
        }
    }
    free(raw);
    free(comp);
    mem->close(mem);
    return ok;
}

/* Bounded, non-blocking peer-reply wait for the Host. The SIO completion
 * callback runs inside runFrame (mTiming), so it must never poll()-block:
 * BUSY stays set and the event re-fires every ~1 ms of GBA time until the
 * reply lands or the wall-clock deadline expires (then the transfer finishes
 * with 0xFFFF in the peer slot, exactly like hardware when a child never
 * outputs data). */
#define GBA_SIO_REPLY_WAIT_CYCLES 16780u    /* ~1 ms of GBA time per re-check */
#define GBA_SIO_REPLY_DEADLINE_US 100000ull /* 100 ms covers Wi-Fi RTT spikes */

static void send_frame_heartbeat(GBAEmulator* emu) {
    if (!emu || emu->socket_fd < 0) return;
    if (emu->player_id == 0) {
        GBAPacketFrameSync fs;
        memset(&fs, 0, sizeof(fs));
        fs.frame_id = emu->frame_id;
        fs.is_turbo = gba_turbo_is_active(&emu->turbo) ? 1 : 0;
        fs.multiplier = emu->turbo.multiplier;
        fs.is_paused = emu->is_paused ? 1 : 0;
        fs.flags = emu->local_in_sio ? 1 : 0;
        fs.local_send_data = emu->local_send_data;
        gba_link_send_packet(emu->socket_fd, PKT_FRAME_SYNC, 0, &fs, sizeof(fs));
    } else {
        GBAPacketFrameAck ack;
        memset(&ack, 0, sizeof(ack));
        ack.frame_id = emu->frame_id;
        ack.local_send_data = emu->gba ? emu->gba->memory.io[REG_SIOMLT_SEND >> 1] : emu->local_send_data;
        ack.siocnt = emu->gba ? emu->gba->sio.siocnt : 0;
        ack.ready = (uint8_t)(1 | (emu->local_in_sio ? 2 : 0) | (emu->sio_active ? 4 : 0));
        gba_link_send_packet(emu->socket_fd, PKT_FRAME_ACK, emu->player_id, &ack, sizeof(ack));
    }
}

static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static bool handle_incoming_packet(GBAEmulator* emu, const GBALinkHeader* hdr, bool* got_sio_reply, GBAPacketSIOMulti* out_sio_reply) {
    if (!emu || !hdr || emu->socket_fd < 0) return false;

    if (hdr->type == PKT_TURBO_STATE) {
        GBAPacketTurbo turbo_pkt;
        if (recv_expected(emu, hdr, &turbo_pkt, sizeof(turbo_pkt))) {
            if (gba_turbo_is_valid_multiplier(turbo_pkt.multiplier)) {
                gba_turbo_set_multiplier(&emu->turbo, turbo_pkt.multiplier);
            }
            gba_turbo_set_remote(&emu->turbo, hdr->player_id, turbo_pkt.is_turbo == 1);
        }
        return true;
    } else if (hdr->type == PKT_HANDSHAKE) {
        GBAPacketHandshake hs;
        if (recv_expected(emu, hdr, &hs, sizeof(hs)) && emu->player_id == 0) {
            emu->peer_ready = true;
            GBAPacketWelcome welcome;
            memset(&welcome, 0, sizeof(welcome));
            welcome.assigned_id = 1;
            welcome.total_players = 2;
            welcome.turbo_multiplier = emu->turbo.multiplier;
            welcome.flags = (gba_turbo_is_active(&emu->turbo) ? 1 : 0)
                          | (emu->is_paused ? 2 : 0)
                          | (emu->local_in_sio ? 4 : 0);
            welcome.host_frame = emu->frame_id;
            snprintf(welcome.host_name, sizeof(welcome.host_name), "%s", emu->title[0] ? emu->title : "GBA Host");
            gba_link_send_packet(emu->socket_fd, PKT_WELCOME, 0, &welcome, sizeof(welcome));
            /* A joining/mid-game Guest boots fresh: send the Host's current
             * state so both start from the same game state. */
            if (emu->socket_fd >= 0 && !send_host_state_snapshot(emu)) {
                gba_emulator_disconnect_network(emu);
                return false;
            }
        }
        return true;
    } else if (hdr->type == PKT_WELCOME) {
        GBAPacketWelcome welcome;
        if (recv_expected(emu, hdr, &welcome, sizeof(welcome)) && emu->player_id != 0) {
            if (gba_turbo_is_valid_multiplier(welcome.turbo_multiplier)) {
                gba_turbo_set_multiplier(&emu->turbo, welcome.turbo_multiplier);
            }
            gba_turbo_set_remote(&emu->turbo, 0, (welcome.flags & 1) != 0);
            emu->is_paused = (welcome.flags & 2) != 0;
            emu->peer_in_sio = (welcome.flags & 4) != 0;
            emu->remote_frame_id = welcome.host_frame;
            emu->frame_id = welcome.host_frame;
            emu->peer_ready = true;
            sync_sio_registers(emu, true);
            send_frame_heartbeat(emu);
        }
        return true;
    } else if (hdr->type == PKT_FRAME_SYNC) {
        GBAPacketFrameSync fs;
        if (recv_expected(emu, hdr, &fs, sizeof(fs)) && emu->player_id != 0) {
            emu->peer_ready = true;
            emu->remote_frame_id = fs.frame_id;
            emu->peer_in_sio = (fs.flags & 1) != 0;
            if (gba_turbo_is_valid_multiplier(fs.multiplier)) {
                gba_turbo_set_multiplier(&emu->turbo, fs.multiplier);
            }
            gba_turbo_set_remote(&emu->turbo, 0, fs.is_turbo != 0);
            emu->is_paused = (fs.is_paused != 0);
            send_frame_heartbeat(emu);
        }
        return true;
    } else if (hdr->type == PKT_FRAME_ACK) {
        GBAPacketFrameAck ack;
        if (recv_expected(emu, hdr, &ack, sizeof(ack)) && emu->player_id == 0) {
            emu->peer_ready = true;
            emu->remote_frame_id = ack.frame_id;
            emu->peer_in_sio = (ack.ready & 2) != 0 || ((ack.siocnt & 0x3000) == 0x2000);
        }
        return true;
    } else if (hdr->type == PKT_PING) {
        GBAPacketPingPong ping;
        if (recv_expected(emu, hdr, &ping, sizeof(ping))) {
            gba_link_send_packet(emu->socket_fd, PKT_PONG, emu->player_id, &ping, sizeof(ping));
        }
        return true;
    } else if (hdr->type == PKT_SIO_MULTI) {
        GBAPacketSIOMulti multi_pkt;
        if (recv_expected(emu, hdr, &multi_pkt, sizeof(multi_pkt))) {
            if (emu->player_id == 0) {
                if (emu->sio_waiting_transfer_id != 0 && multi_pkt.transfer_id == emu->sio_waiting_transfer_id) {
                    emu->sio_reply_data = multi_pkt.data[1];
                    emu->sio_reply_ready = true;
                    if (out_sio_reply) *out_sio_reply = multi_pkt;
                    if (got_sio_reply) *got_sio_reply = true;
                }
            } else {
                bool in_multi = emu->gba && (emu->local_in_sio || ((emu->gba->sio.siocnt & 0x3000) == 0x2000));
                uint16_t guest_send = emu->gba ? emu->gba->memory.io[REG_SIOMLT_SEND >> 1] : emu->local_send_data;
                emu->transfer_counter = multi_pkt.transfer_id;

                if (in_multi && emu->gba) {
                    bool was_busy = (emu->gba->sio.siocnt & 0x0080) != 0;
                    /* Hardware parity (GBATEK + mGBA lockstep _finishTransfer):
                     * every unit's SIOMULTI0-3 receive the same words after a
                     * transfer - [master, child1, child2, child3]. */
                    emu->gba->memory.io[REG_SIOMULTI0 >> 1] = multi_pkt.data[0];
                    emu->gba->memory.io[REG_SIOMULTI1 >> 1] = guest_send;
                    emu->gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
                    emu->gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
                    if (was_busy) {
                        /* The Guest's own transfer was pending (its game set BUSY
                         * when it wrote SIOCNT start): finish it now that the Host
                         * word has arrived. Never complete on a local timer -
                         * it would fire before the Wi-Fi packet and hand the game
                         * stale data. */
                        if (mTimingIsScheduled(&emu->gba->timing, &emu->sio_event)) {
                            mTimingDeschedule(&emu->gba->timing, &emu->sio_event);
                        }
                        /* Clear status, keep READY|SLAVE, restore the unit's ID
                         * bits (hardware: ID is valid after the first transfer). */
                        uint16_t cnt = (emu->sio_pending_siocnt & ~0x00FC) | 0x0008 | 0x0004 |
                                       ((emu->player_id & 0x03) << 4);
                        emu->gba->sio.rcnt |= 1; /* SD line idle-high after transfer */
                        emu->gba->sio.siocnt = cnt;
                        emu->gba->memory.io[REG_SIOCNT >> 1] = cnt;
                        emu->sio_waiting_transfer_id = 0;
                        emu->sio_reply_ready = false;
                        if (cnt & 0x4000) {
                            GBARaiseIRQ(emu->gba, GBA_IRQ_SIO, 0);
                        }
                    }
                }

                GBAPacketSIOMulti reply;
                memset(&reply, 0, sizeof(reply));
                reply.transfer_id = multi_pkt.transfer_id;
                reply.data[0] = multi_pkt.data[0];
                reply.data[emu->player_id] = in_multi ? guest_send : 0xFFFF;
                reply.frame_id = emu->frame_id;
                gba_link_send_packet(emu->socket_fd, PKT_SIO_MULTI, emu->player_id, &reply, sizeof(reply));
            }
        }
        return true;
    } else if (hdr->type == PKT_DISCONNECT) {
        gba_emulator_disconnect_network(emu);
        return false;
    } else if (hdr->type == PKT_SAVE_STATE) {
        if (emu->player_id != 0) {
            /* Guest: align to Host's sync frame and save/load Guest's OWN
             * local slot (data_size==0) or load a full Host snapshot blob. */
            GBAPacketSaveState pkt;
            if (recv_expected(emu, hdr, &pkt, sizeof(pkt))) {
                bool saved = false;
                bool transport_ok = true;
                if (pkt.data_size == 0) {
                    if (pkt.slot >= 1 && pkt.slot <= 18) {
                        bool aligned = (emu->frame_id == pkt.frame_id);
                        if (!emu->in_run_frame && emu->frame_id < pkt.frame_id) {
                            uint32_t behind = (uint32_t)(pkt.frame_id - emu->frame_id);
                            if (behind <= 16) {
                                while (emu->frame_id < pkt.frame_id) {
                                    emu->core->runFrame(emu->core);
                                    emu->frame_id++;
                                }
                                aligned = true;
                            }
                        }
                        saved = mCoreSaveState(emu->core, (int)pkt.slot, 0);
                        if (saved) {
                            emu->transfer_counter = pkt.transfer_counter;
                            /* Only align frame counters if we actually reached
                             * the Host's sync frame; otherwise keep run-frame
                             * progress honest and catch up via lockstep. */
                            if (aligned) {
                                emu->frame_id = pkt.frame_id;
                                emu->remote_frame_id = pkt.frame_id;
                            }
                        }
                    }
                } else {
                    if (!gba_link_state_meta_valid(pkt.slot, pkt.crc32, pkt.data_size, pkt.raw_size, 0)) {
                        send_state_ack_pkt(emu, pkt.frame_id, 0, false);
                        gba_emulator_disconnect_network(emu);
                        return false;
                    }
                    uint8_t* comp = (uint8_t*)malloc(pkt.data_size);
                    int blob_r = -1;
                    if (comp) {
                        blob_r = gba_link_recv_state_blob(emu->socket_fd, PKT_SAVE_STATE, comp, pkt.data_size, pkt.data_size);
                        if (blob_r > 0 && gba_link_crc32(comp, pkt.data_size) == pkt.crc32) {
                            uLongf destLen = (uLongf)pkt.raw_size;
                            uint8_t* raw = (uint8_t*)malloc(destLen);
                            if (raw && uncompress(raw, &destLen, comp, (uLong)pkt.data_size) == Z_OK) {
                                struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
                                if (vf) {
                                    saved = mCoreLoadStateNamed(emu->core, vf, 0);
                                    vf->close(vf);
                                }
                            }
                            free(raw);
                        }
                    }
                    free(comp);
                    if (blob_r <= 0) transport_ok = false;
                    if (saved) {
                        emu->frame_id = pkt.frame_id;
                        emu->remote_frame_id = pkt.frame_id;
                        emu->transfer_counter = pkt.transfer_counter;
                        sync_sio_registers(emu, true);
                        gba_audio_clear();
                        emu->audio_buf_count = 0;
                    }
                }
                send_state_ack_pkt(emu, pkt.frame_id, 0, saved);
                if (!transport_ok) {
                    gba_emulator_disconnect_network(emu);
                    return false;
                }
            }
        } else {
            char sink[64];
            int r = gba_link_recv_payload(emu->socket_fd, hdr, sink, sizeof(sink));
            if (r == -1 || (r == 0 && hdr->length > 0)) {
                gba_emulator_disconnect_network(emu);
                return false;
            }
        }
        return true;
    } else if (hdr->type == PKT_LOAD_STATE) {
        if (emu->player_id != 0) {
            /* Guest: load Guest's OWN saved slot at synced frame + clear SIO busy bits */
            GBAPacketLoadState pkt;
            if (recv_expected(emu, hdr, &pkt, sizeof(pkt))) {
                bool loaded = false;
                bool transport_ok = true;
                bool is_blob = (pkt.data_size != 0);
                if (pkt.data_size == 0) {
                    if (pkt.slot >= 1 && pkt.slot <= 18) {
                        loaded = mCoreLoadState(emu->core, (int)pkt.slot, 0);
                    }
                } else {
                    if (!gba_link_state_meta_valid(pkt.slot, pkt.crc32, pkt.data_size, pkt.raw_size, 0)) {
                        send_state_ack_pkt(emu, pkt.frame_id, 1, false);
                        gba_emulator_disconnect_network(emu);
                        return false;
                    }
                    uint8_t* comp = (uint8_t*)malloc(pkt.data_size);
                    int blob_r = -1;
                    if (comp) {
                        blob_r = gba_link_recv_state_blob(emu->socket_fd, PKT_LOAD_STATE, comp, pkt.data_size, pkt.data_size);
                        if (blob_r > 0 && gba_link_crc32(comp, pkt.data_size) == pkt.crc32) {
                            uLongf destLen = (uLongf)pkt.raw_size;
                            uint8_t* raw = (uint8_t*)malloc(destLen);
                            if (raw && uncompress(raw, &destLen, comp, (uLong)pkt.data_size) == Z_OK) {
                                struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
                                if (vf) {
                                    loaded = mCoreLoadStateNamed(emu->core, vf, 0);
                                    vf->close(vf);
                                }
                            }
                            free(raw);
                        }
                    }
                    free(comp);
                    if (blob_r <= 0) transport_ok = false;
                }
                if (loaded) {
                    bool aligned = (emu->frame_id == pkt.frame_id);
                    if (!is_blob) {
                        if (!emu->in_run_frame && emu->frame_id < pkt.frame_id) {
                            uint32_t behind = (uint32_t)(pkt.frame_id - emu->frame_id);
                            if (behind <= 16) {
                                while (emu->frame_id < pkt.frame_id) {
                                    emu->core->runFrame(emu->core);
                                    emu->frame_id++;
                                }
                                aligned = true;
                            }
                        }
                    } else {
                        aligned = true;
                    }
                    if (aligned) emu->frame_id = pkt.frame_id;
                    emu->remote_frame_id = pkt.frame_id;
                    emu->transfer_counter = pkt.transfer_counter;
                    sync_sio_registers(emu, true);
                    gba_audio_clear();
                    emu->audio_buf_count = 0;
                    if (!emu->in_run_frame) emu->core->runFrame(emu->core);
                }
                send_state_ack_pkt(emu, pkt.frame_id, 1, loaded);
                if (!transport_ok) {
                    gba_emulator_disconnect_network(emu);
                    return false;
                }
            }
        } else {
            char sink[64];
            int r = gba_link_recv_payload(emu->socket_fd, hdr, sink, sizeof(sink));
            if (r == -1 || (r == 0 && hdr->length > 0)) {
                gba_emulator_disconnect_network(emu);
                return false;
            }
        }
        return true;
    } else if (hdr->type == PKT_STATE_ACK) {
        GBAPacketStateAck ack;
        if (recv_expected(emu, hdr, &ack, sizeof(ack)) && emu->player_id == 0) {
            if (emu->pending_snapshot_ack) {
                /* Ack for the join-time full snapshot; not a state-sync barrier. */
                emu->pending_snapshot_ack = false;
            } else if (ack.frame_id == emu->expected_state_ack_frame &&
                       ack.kind == emu->expected_state_ack_kind) {
                emu->state_ack_received = true;
                emu->state_ack_ok = (ack.ok != 0);
                emu->state_ack_kind = ack.kind;
                emu->state_ack_frame = ack.frame_id;
                emu->remote_frame_id = ack.frame_id;
            }
        }
        return true;
    } else if (hdr->type == PKT_PAUSE_SYNC) {
        GBAPacketPauseSync pkt;
        if (recv_expected(emu, hdr, &pkt, sizeof(pkt)) && emu->player_id != 0) {
            /* Guest: catch up to Host's pause frame if slightly behind, then pause & ack */
            if (pkt.is_paused && !emu->in_run_frame && emu->frame_id < pkt.frame_id) {
                uint32_t behind = (uint32_t)(pkt.frame_id - emu->frame_id);
                if (behind <= 16) {
                    while (emu->frame_id < pkt.frame_id) {
                        emu->core->runFrame(emu->core);
                        emu->frame_id++;
                    }
                }
            }
            emu->is_paused = (pkt.is_paused != 0);
            emu->remote_frame_id = pkt.frame_id;
            GBAPacketPauseAck pack = { .frame_id = emu->frame_id, .is_paused = pkt.is_paused };
            gba_link_send_packet(emu->socket_fd, PKT_PAUSE_ACK, emu->player_id, &pack, sizeof(pack));
        }
        return true;
    } else if (hdr->type == PKT_PAUSE_ACK) {
        GBAPacketPauseAck pack;
        if (recv_expected(emu, hdr, &pack, sizeof(pack)) && emu->player_id == 0) {
            emu->pause_ack_received = true;
            emu->remote_frame_id = pack.frame_id;
        }
        return true;
    } else {
        char sink[256];
        int r = gba_link_recv_payload(emu->socket_fd, hdr, sink, sizeof(sink));
        if (r == -1 || (r == 0 && hdr->length > 0)) {
            gba_emulator_disconnect_network(emu);
            return false;
        }
        return true;
    }
}

static void av_post_audio_frame(struct mAVStream* stream, int16_t left, int16_t right) {
    struct CustomAVStream* custom = (struct CustomAVStream*)stream;
    if (!custom || !custom->emu) return;
    GBAEmulator* emu = custom->emu;

    bool turbo_on = gba_turbo_is_active(&emu->turbo);
    uint8_t mult = emu->turbo.multiplier;

    if (turbo_on && ((mult >= 4 && mult <= 16) || mult == GBA_SPEED_MAX)) {
        emu->turbo_acc_l = 0;
        emu->turbo_acc_r = 0;
        emu->turbo_acc_n = 0;
        gba_audio_set_speed(1.0f);
        return;
    }

    int16_t out_l = left;
    int16_t out_r = right;

    if (turbo_on && (mult == 2 || mult == 3)) {
        gba_audio_set_speed(1.0f);
        emu->turbo_acc_l += left;
        emu->turbo_acc_r += right;
        emu->turbo_acc_n++;
        if (emu->turbo_acc_n < mult) return;
        out_l = (int16_t)(emu->turbo_acc_l / (int32_t)emu->turbo_acc_n);
        out_r = (int16_t)(emu->turbo_acc_r / (int32_t)emu->turbo_acc_n);
        emu->turbo_acc_l = 0;
        emu->turbo_acc_r = 0;
        emu->turbo_acc_n = 0;
    } else {
        emu->turbo_acc_l = 0;
        emu->turbo_acc_r = 0;
        emu->turbo_acc_n = 0;
        float speed_scale = 1.0f;
        if (turbo_on) {
            if (mult == GBA_SPEED_0_25X) speed_scale = 0.25f;
            else if (mult == GBA_SPEED_0_50X) speed_scale = 0.50f;
            else if (mult == GBA_SPEED_0_75X) speed_scale = 0.75f;
        }
        gba_audio_set_speed(speed_scale);
    }

    emu->audio_buf[emu->audio_buf_count * 2] = out_l;
    emu->audio_buf[emu->audio_buf_count * 2 + 1] = out_r;
    emu->audio_buf_count++;

    if (emu->audio_buf_count >= 256) {
        gba_audio_feed(emu->audio_buf, emu->audio_buf_count, turbo_on);
        emu->audio_buf_count = 0;
    }
}

static void sio_finish_transfer_cb(struct mTiming* timing, void* context, uint32_t cycles_late) {
    (void)timing;
    GBAEmulator* emu = (GBAEmulator*)context;
    if (!emu || !emu->gba) return;

    if (emu->socket_fd >= 0 && emu->sio_waiting_transfer_id != 0) {
        gba_emulator_process_network(emu);
        bool keep_waiting = !emu->sio_reply_ready && emu->peer_in_sio &&
                            emu->socket_fd >= 0 &&
                            monotonic_us() < emu->sio_wait_deadline_us;
        if (keep_waiting) {
            /* Non-blocking: BUSY stays set (the transfer really is in flight)
             * and the event re-fires shortly. This callback runs inside
             * runFrame, so poll()-blocking here would freeze video, audio and
             * input for the whole Wi-Fi round trip. */
            if (mTimingIsScheduled(&emu->gba->timing, &emu->sio_event)) {
                mTimingDeschedule(&emu->gba->timing, &emu->sio_event);
            }
            mTimingSchedule(&emu->gba->timing, &emu->sio_event, GBA_SIO_REPLY_WAIT_CYCLES);
            return;
        }
    }

    /* Finish the transfer (mGBA lockstep _finishTransfer parity): the Host
     * slot carries the word latched when the transfer started; the peer slot
     * carries the Guest's reply, or 0xFFFF when the Guest never answered
     * (hardware: "transfer ends if next child does not output data"). */
    uint16_t peer_word = 0xFFFF;
    if (emu->socket_fd >= 0 && emu->sio_waiting_transfer_id != 0 && emu->sio_reply_ready) {
        peer_word = emu->sio_reply_data;
    }
    emu->gba->memory.io[REG_SIOMULTI0 >> 1] = emu->sio_start_word;
    emu->gba->memory.io[REG_SIOMULTI1 >> 1] = peer_word;
    emu->gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
    emu->gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
    emu->gba->sio.rcnt |= 1; /* SD line idle-high after transfer */

    uint16_t cnt = (emu->sio_pending_siocnt & ~0x00FC) | 0x0008;
    if (emu->socket_fd < 0) {
        cnt |= 0x0040;
    }
    emu->gba->sio.siocnt = cnt;
    emu->gba->memory.io[REG_SIOCNT >> 1] = cnt;

    emu->sio_waiting_transfer_id = 0;
    emu->sio_reply_ready = false;

    if (cnt & 0x4000) {
        GBARaiseIRQ(emu->gba, GBA_IRQ_SIO, cycles_late);
    }
}

static bool sio_driver_load(struct GBASIODriver* driver) {
    struct CustomSIODriver* custom = (struct CustomSIODriver*)driver;
    if (!custom || !custom->emu) return false;
    GBAEmulator* emu = custom->emu;
    /* GBASIOSetDriver() invokes load() immediately at registration (the mode
     * slot is still empty), before the game has enabled any SIO mode. Only
     * claim "in SIO" for a real switch into MULTI - otherwise both peers
     * advertise peer_in_sio from connect time and the Host's zero-freeze /
     * menu-isolation gating never works. mGBA sets sio->mode before load(). */
    if (emu->gba && emu->gba->sio.mode == SIO_MULTI) {
        emu->local_in_sio = true;
    }
    sync_sio_registers(emu, false);
    if (emu->socket_fd >= 0) {
        send_frame_heartbeat(emu);
    }
    return true;
}

static bool sio_driver_unload(struct GBASIODriver* driver) {
    struct CustomSIODriver* custom = (struct CustomSIODriver*)driver;
    if (!custom || !custom->emu) return false;
    GBAEmulator* emu = custom->emu;
    emu->local_in_sio = false;
    emu->sio_active = false;
    emu->sio_waiting_transfer_id = 0;
    emu->sio_reply_ready = false;
    if (emu->gba && mTimingIsScheduled(&emu->gba->timing, &emu->sio_event)) {
        mTimingDeschedule(&emu->gba->timing, &emu->sio_event);
    }
    if (emu->socket_fd >= 0) {
        send_frame_heartbeat(emu);
    }
    return true;
}

static uint16_t sio_write_register(struct GBASIODriver* driver, uint32_t address, uint16_t value) {
    struct CustomSIODriver* custom = (struct CustomSIODriver*)driver;
    if (!custom || !custom->emu) return value;
    GBAEmulator* emu = custom->emu;
    if (!emu || !emu->gba) return value;

    if (address == REG_SIOMLT_SEND) {
        emu->local_send_data = value;
        emu->gba->memory.io[REG_SIOMLT_SEND >> 1] = value;
        return value;
    }

    if (address == REG_SIOCNT) {
        if (value & 0x80) {
            emu->local_send_data = emu->gba->memory.io[REG_SIOMLT_SEND >> 1];
            if (emu->socket_fd >= 0) {
                emu->local_in_sio = ((value & 0x3000) == 0x2000) && ((emu->gba->sio.rcnt & 0xC000) != 0x8000);
                emu->sio_active = true;
            }
            if (emu->socket_fd >= 0 && emu->player_id == 0) {
                if (emu->sio_waiting_transfer_id != 0) {
                    /* A transfer is already in flight: hardware ignores a second
                     * start until BUSY clears (mGBA lockstep only starts from
                     * TRANSFER_IDLE). */
                    return emu->sio_pending_siocnt;
                }
                emu->sio_pending_siocnt = (value & ~0x007C) | 0x0088;
                /* Latch the outgoing word and reset the receive registers at
                 * transfer start, exactly like hardware (GBATEK: SIOMULTI0-3
                 * "are automatically reset to FFFFh upon transfer start"). */
                emu->sio_start_word = emu->local_send_data;
                emu->gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
                emu->gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
                emu->gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
                emu->gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
                /* ALWAYS put a started transfer on the wire while connected.
                 * Gating the send on peer_in_sio deadlocked the "Waiting for
                 * other players" handshake: peer_in_sio is the Host's lagging
                 * belief about the Guest's SIO state (established via ACK, or
                 * never, if the game's RCNT/SIOCNT writes don't match the
                 * local_in_sio heuristic). The handshake game starts transfers
                 * before that belief is confirmed, so a gated Host never sent
                 * and the Guest's BUSY waited forever. The WAIT is still gated
                 * on peer_in_sio below, so a truly idle/unanswered peer still
                 * completes with 0xFFFF after the transfer timer (zero-freeze
                 * preserved); the Guest completes off the live siocnt mode
                 * bits, so it answers even while peer_in_sio is still false. */
                emu->sio_waiting_transfer_id = ++emu->transfer_counter;
                emu->sio_reply_ready = false;
                emu->sio_reply_data = 0xFFFF;
                emu->sio_wait_deadline_us = monotonic_us() + GBA_SIO_REPLY_DEADLINE_US;
                /* Every started transfer goes on the wire - link handshake
                 * protocols legitimately repeat the same word back-to-back,
                 * so no word-dedup here (dropping one desyncs both games). */
                GBAPacketSIOMulti pkt;
                memset(&pkt, 0, sizeof(pkt));
                pkt.transfer_id = emu->sio_waiting_transfer_id;
                pkt.data[0] = emu->local_send_data;
                pkt.siocnt = value;
                pkt.frame_id = emu->frame_id;
                if (gba_link_send_packet(emu->socket_fd, PKT_SIO_MULTI, 0, &pkt, sizeof(pkt)) < 0) {
                    gba_emulator_disconnect_network(emu);
                    return (value & ~0x0080) | 0x0040;
                }
                int attached = emu->peer_ready ? 1 : 0;
                int cycles = GBASIOCyclesPerTransfer[value & 3][attached];
                if (cycles <= 0) cycles = 12000;
                if (mTimingIsScheduled(&emu->gba->timing, &emu->sio_event)) {
                    mTimingDeschedule(&emu->gba->timing, &emu->sio_event);
                }
                mTimingSchedule(&emu->gba->timing, &emu->sio_event, cycles);
                return emu->sio_pending_siocnt;
            } else if (emu->socket_fd >= 0 && emu->player_id != 0) {
                /* Slave: only the Host starts a Multi-Play transfer (GBATEK:
                 * SIOCNT bit 7 is read-only for slaves). Keep BUSY set until
                 * the Host's packet arrives - the SIO_MULTI handler completes
                 * the transfer and raises the SIO IRQ. Completing on a local
                 * timer instead would fire before the Wi-Fi packet and hand
                 * the game the Host's stale/own word. */
                if ((emu->gba->sio.siocnt & 0x0080) == 0) {
                    uint16_t cnt = (value & ~0x00BC) | ((emu->player_id & 0x03) << 4) | 0x008C;
                    emu->sio_pending_siocnt = cnt;
                    emu->gba->sio.siocnt = cnt;
                    emu->gba->memory.io[REG_SIOCNT >> 1] = cnt;
                    return cnt;
                }
                return emu->gba->sio.siocnt; /* already BUSY: re-start ignored */
            } else {
                return (value & ~0x0080) | 0x0040;
            }
        } else if (emu->socket_fd >= 0) {
            emu->local_in_sio = ((value & 0x3000) == 0x2000) && ((emu->gba->sio.rcnt & 0xC000) != 0x8000);
            emu->sio_active = ((value & 0x3000) == 0x2000);
            value = (value & ~0x003C) | ((emu->player_id & 0x03) << 4) | 0x0008;
            if (emu->player_id != 0) value |= 0x0004;
            emu->gba->sio.siocnt = value;
            emu->gba->memory.io[REG_SIOCNT >> 1] = value;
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
    if (socket_fd >= 0) {
        /* CLI --join passes an already connected socket here; it must be
           non-blocking before the receive loop touches it. */
        gba_link_configure_socket(socket_fd);
    }
    gba_turbo_init(&emu->turbo, player_id, 3);
    gba_turbo_set_callback(&emu->turbo, on_turbo_changed_cb, emu);

    emu->core = mCoreFind(rom_path);
    if (!emu->core) {
        fprintf(stderr, "Failed to load mGBA core for: %s\n", rom_path);
        free(emu);
        return NULL;
    }

    mLogSetDefaultLogger(&silent_mgba_logger);
    mCoreInitConfig(emu->core, "mgba");
    {
        /* Keep battery saves and save states out of the ROM folder:
           <romdir>/.sav for .sav files, <romdir>/.ss for .ssN states.
           Set before init/load so mCoreAutoloadSave + mCoreSaveState
           resolve through these directories. */
        char sav_dir[1024];
        char ss_dir[1024];
        const char* romdir_end = strrchr(rom_path, '/');
        size_t romdir_len = romdir_end ? (size_t)(romdir_end - rom_path) : 0;
        if (romdir_len > 0 && romdir_len < 1000) {
            snprintf(sav_dir, sizeof(sav_dir), "%.*s/.sav", (int)romdir_len, rom_path);
            snprintf(ss_dir, sizeof(ss_dir), "%.*s/.ss", (int)romdir_len, rom_path);
            mkdir(sav_dir, 0755);
            mkdir(ss_dir, 0755);
            mCoreConfigSetOverrideValue(&emu->core->config, "savegamePath", sav_dir);
            mCoreConfigSetOverrideValue(&emu->core->config, "savestatePath", ss_dir);
            /* dirs.save/state are attached after mCoreLoadFile below
               (loadROM resets the dir set). Nothing to do here. */
        }
    }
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

    /* Re-attach save/state dirs: loadROM sets dirs.base to the ROM
       folder and drops the pre-init dirs. Attach the .sav/.ss dirs
       now so autoload + states resolve there, not beside the ROM. */
    {
        char sav_dir[1024];
        char ss_dir[1024];
        const char* romdir_end = strrchr(rom_path, '/');
        size_t romdir_len = romdir_end ? (size_t)(romdir_end - rom_path) : 0;
        if (romdir_len > 0 && romdir_len < 1000) {
            snprintf(sav_dir, sizeof(sav_dir), "%.*s/.sav", (int)romdir_len, rom_path);
            snprintf(ss_dir, sizeof(ss_dir), "%.*s/.ss", (int)romdir_len, rom_path);
            /* Attach .sav/.ss as the core's save/state dirs. The old
               ROM-folder dirs are left open (leaked) on purpose:
               closing them segfaults (dirs.base owns them). */
            emu->core->dirs.save = VDirOpen(sav_dir);
            emu->core->dirs.state = VDirOpen(ss_dir);
            const char* fname = strrchr(rom_path, '/');
            fname = fname ? fname + 1 : rom_path;
            snprintf(emu->rwb_path, sizeof(emu->rwb_path), "%s/%s.rwb", ss_dir, fname);
            fprintf(stderr, "[save dirs] save=%s state=%s\n", sav_dir, ss_dir);
        } else {
            const char* fname = strrchr(rom_path, '/');
            fname = fname ? fname + 1 : rom_path;
            snprintf(emu->rwb_path, sizeof(emu->rwb_path), "/tmp/%s.rwb", fname);
        }
    }
    emu->resume_on_start = false;
    emu->persistent_rewind = false;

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
        emu->sio_driver.d.load = sio_driver_load;
        emu->sio_driver.d.unload = sio_driver_unload;
        emu->sio_driver.d.writeRegister = sio_write_register;
        memset(&emu->sio_event, 0, sizeof(emu->sio_event));
        emu->sio_event.context = emu;
        emu->sio_event.callback = sio_finish_transfer_cb;
        emu->sio_event.name = "LinkBoy SIO";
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

static void rewind_capture_snapshot(GBAEmulator* emu);

void gba_emulator_reset_reload_save(GBAEmulator* emu) {
    if (!emu || !emu->core) return;
    /* Preserve rewind history across Ctrl+R so accidental resets remain rewindable */
    rewind_capture_snapshot(emu);
    mCoreAutoloadSave(emu->core);
    emu->core->reset(emu->core);
    gba_audio_clear();
    emu->audio_buf_count = 0;
}

void gba_emulator_set_persistence(GBAEmulator* emu, bool resume_on_start, bool persistent_rewind) {
    if (!emu) return;
    emu->resume_on_start = resume_on_start;
    emu->persistent_rewind = persistent_rewind;
}

bool gba_emulator_save_resume_state(GBAEmulator* emu) {
    if (!emu || !emu->core) return false;
    return mCoreSaveState(emu->core, 0, 0);
}

bool gba_emulator_load_resume_state(GBAEmulator* emu) {
    if (!emu || !emu->core) return false;
    bool ok = mCoreLoadState(emu->core, 0, 0);
    if (ok) {
        gba_audio_clear();
        emu->audio_buf_count = 0;
    }
    return ok;
}

bool gba_emulator_save_rewind_buffer(const GBAEmulator* emu) {
    if (!emu || !emu->rwb_path[0]) return false;
    if (!emu->rewind_ring || emu->rewind_max_slots <= 0 || emu->rewind_count <= 0) {
        unlink(emu->rwb_path);
        return true;
    }
    char tmp_path[1040];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", emu->rwb_path);
    FILE* fp = fopen(tmp_path, "wb");
    if (!fp) return false;

    uint32_t hdr[3] = { 0x31425752u /* 'RWB1' */, (uint32_t)emu->rewind_count, (uint32_t)emu->rewind_interval_frames };
    bool ok = fwrite(hdr, sizeof(hdr), 1, fp) == 1;
    int start = (emu->rewind_head - emu->rewind_count + emu->rewind_max_slots) % emu->rewind_max_slots;
    for (int i = 0; ok && i < emu->rewind_count; i++) {
        int idx = (start + i) % emu->rewind_max_slots;
        const struct RewindSlot* s = &emu->rewind_ring[idx];
        uint32_t meta[2] = { (uint32_t)s->comp_size, (uint32_t)s->raw_size };
        if (fwrite(meta, sizeof(meta), 1, fp) != 1) { ok = false; break; }
        if (s->comp_size > 0 && s->data && fwrite(s->data, 1, s->comp_size, fp) != s->comp_size) {
            ok = false;
            break;
        }
    }
    fclose(fp);
    if (ok) {
        rename(tmp_path, emu->rwb_path);
    } else {
        unlink(tmp_path);
    }
    return ok;
}

bool gba_emulator_load_rewind_buffer(GBAEmulator* emu) {
    if (!emu || !emu->rwb_path[0] || !emu->rewind_ring || emu->rewind_max_slots <= 0) return false;
    FILE* fp = fopen(emu->rwb_path, "rb");
    if (!fp) return false;

    uint32_t hdr[3] = {0};
    if (fread(hdr, sizeof(hdr), 1, fp) != 1 || hdr[0] != 0x31425752u || hdr[1] == 0 || hdr[1] > 10800u) {
        fclose(fp);
        return false;
    }

    for (int i = 0; i < emu->rewind_max_slots; i++) {
        free(emu->rewind_ring[i].data);
        emu->rewind_ring[i].data = NULL;
        emu->rewind_ring[i].comp_size = 0;
        emu->rewind_ring[i].raw_size = 0;
    }
    emu->rewind_head = 0;
    emu->rewind_count = 0;

    uint32_t total = hdr[1];
    for (uint32_t i = 0; i < total; i++) {
        uint32_t meta[2] = {0};
        if (fread(meta, sizeof(meta), 1, fp) != 1) break;
        if (meta[0] == 0 || meta[0] > 4u * 1024u * 1024u || meta[1] == 0 || meta[1] > 8u * 1024u * 1024u) break;
        uint8_t* buf = (uint8_t*)malloc(meta[0]);
        if (!buf || fread(buf, 1, meta[0], fp) != meta[0]) {
            free(buf);
            break;
        }
        int idx = emu->rewind_head;
        free(emu->rewind_ring[idx].data);
        emu->rewind_ring[idx].data = buf;
        emu->rewind_ring[idx].comp_size = meta[0];
        emu->rewind_ring[idx].raw_size = meta[1];
        emu->rewind_head = (idx + 1) % emu->rewind_max_slots;
        if (emu->rewind_count < emu->rewind_max_slots) emu->rewind_count++;
    }
    fclose(fp);
    return emu->rewind_count > 0;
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
        if (emu->persistent_rewind) {
            gba_emulator_save_rewind_buffer(emu);
        }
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

    if (emu->socket_fd >= 0) {
        gba_emulator_process_network(emu);
    }

    /* Skip frame if paused (for MP menu/save/load sync) */
    if (emu->is_paused) return;

    if (emu->socket_fd >= 0 && emu->peer_ready) {
        uint64_t now_us = monotonic_us();
        /* Symmetric non-blocking lockstep window: both sides may run a few
         * frames ahead of the last frame reported by the peer. A small window
         * keeps frame pacing independent of Wi-Fi round-trip phase (the Guest
         * used to be capped at 1 frame, which forced ~30 fps on jitter).
         * SIO handler still catches the Guest up to the Host's transfer frame. */
        int32_t max_lead = (emu->local_in_sio || emu->peer_in_sio) ? 8 : 6;
        if ((int32_t)(emu->frame_id - emu->remote_frame_id) > max_lead) {
            if ((now_us - emu->last_heartbeat_us) >= 20000ULL) {
                send_frame_heartbeat(emu);
                emu->last_heartbeat_us = now_us;
            }
            return;
        }
    }

    bool turbo_on = gba_turbo_is_active(&emu->turbo);
    if (emu->gba) emu->gba->video.frameskip = 0; /* pacing is the deadline only (no double-count) */

    if (emu->socket_fd < 0 && emu->rewind_max_slots > 0 && emu->rewind_interval_frames > 0) {
        if ((emu->rewind_frame_tick++ % (uint32_t)emu->rewind_interval_frames) == 0) {
            uint64_t now_us = monotonic_us();
            if (!turbo_on || (now_us - emu->last_rewind_snap_us) >= 200000ULL) {
                rewind_capture_snapshot(emu);
                emu->last_rewind_snap_us = now_us;
            }
        }
    }

    if (emu->socket_fd >= 0) {
        gba_emulator_process_network(emu);
    }
    emu->in_run_frame = true;
    emu->core->runFrame(emu->core);
    emu->in_run_frame = false;
    emu->frame_id++;

    if (emu->socket_fd >= 0) {
        send_frame_heartbeat(emu);
        emu->last_heartbeat_us = monotonic_us();
    }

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

void* gba_emulator_get_gba(const GBAEmulator* emu) {
    if (!emu) return NULL;
    return emu->gba;
}

const char* gba_emulator_get_title(const GBAEmulator* emu) {
    return emu ? emu->title : "Unknown";
}

uint32_t gba_emulator_get_crc32(const GBAEmulator* emu) {
    return emu ? emu->crc32 : 0;
}

static bool wait_for_pause_ack(GBAEmulator* emu, int timeout_ms) {
    if (!emu || emu->socket_fd < 0 || emu->player_id != 0) return true;
    emu->pause_ack_received = false;
    for (int i = 0; i < timeout_ms && !emu->pause_ack_received && emu->socket_fd >= 0; i++) {
        gba_emulator_process_network(emu);
        if (emu->pause_ack_received || emu->socket_fd < 0) break;
        struct pollfd pfd = { .fd = emu->socket_fd, .events = POLLIN, .revents = 0 };
        poll(&pfd, 1, 1);
    }
    return emu->pause_ack_received;
}

static bool wait_for_state_ack(GBAEmulator* emu, int timeout_ms) {
    if (!emu || emu->socket_fd < 0 || emu->player_id != 0) return true;
    emu->state_ack_received = false;
    for (int i = 0; i < timeout_ms && !emu->state_ack_received && emu->socket_fd >= 0; i++) {
        gba_emulator_process_network(emu);
        if (emu->state_ack_received || emu->socket_fd < 0) break;
        struct pollfd pfd = { .fd = emu->socket_fd, .events = POLLIN, .revents = 0 };
        poll(&pfd, 1, 1);
    }
    return emu->state_ack_received;
}

static bool sync_state_with_guest(GBAEmulator* emu, int slot, bool is_load, int save_slot_target) {
    if (!emu || !emu->core || slot < 1 || slot > 9) return false;
    if (emu->socket_fd < 0 || emu->player_id != 0) return false;

    bool prev_paused = emu->is_paused;
    emu->is_paused = true;
    GBAPacketPauseSync pausePkt = { .is_paused = 1, .frame_id = emu->frame_id };
    if (gba_link_send_packet(emu->socket_fd, PKT_PAUSE_SYNC, 0, &pausePkt, sizeof(pausePkt)) < 0) {
        gba_emulator_disconnect_network(emu);
        return false;
    }
    wait_for_pause_ack(emu, 120);

    bool ok = true;
    if (is_load) {
        ok = mCoreLoadState(emu->core, save_slot_target, 0);
        if (ok) {
            emu->transfer_counter = 0;
            sync_sio_registers(emu, true);
            gba_audio_clear();
            emu->audio_buf_count = 0;
        }
    } else {
        ok = mCoreSaveState(emu->core, save_slot_target, 0);
    }

    bool transport_ok = true;
    if (ok && emu->socket_fd >= 0) {
        GBALinkPacketType ptype = is_load ? PKT_LOAD_STATE : PKT_SAVE_STATE;
        GBAPacketSaveState pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.slot = (uint32_t)save_slot_target;
        pkt.frame_id = emu->frame_id;
        pkt.transfer_counter = emu->transfer_counter;
        emu->expected_state_ack_frame = emu->frame_id;
        emu->expected_state_ack_kind = is_load ? 1 : 0;
        emu->state_ack_ok = false;
        if (gba_link_send_packet(emu->socket_fd, ptype, 0, &pkt, sizeof(pkt)) < 0) {
            transport_ok = false;
        } else {
            /* Require the Guest's barrier ack and honor its ok flag: silently
             * resuming after a failed/timed-out sync can leave the machines
             * on different game states. */
            bool acked = wait_for_state_ack(emu, 500);
            if (!acked || !emu->state_ack_ok) transport_ok = false;
        }
    }
    if (!transport_ok) {
        gba_emulator_disconnect_network(emu);
        return false;
    }

    if (is_load && ok) {
        emu->remote_frame_id = emu->frame_id;
        emu->core->runFrame(emu->core);
    }

    emu->is_paused = prev_paused;
    if (!prev_paused && emu->socket_fd >= 0) {
        GBAPacketPauseSync resumePkt = { .is_paused = 0, .frame_id = emu->frame_id };
        if (gba_link_send_packet(emu->socket_fd, PKT_PAUSE_SYNC, 0, &resumePkt, sizeof(resumePkt)) >= 0) {
            wait_for_pause_ack(emu, 120);
        }
    }
    return ok;
}

bool gba_emulator_save_state(GBAEmulator* emu, int slot) {
    if (!emu || !emu->core || slot < 1 || slot > 9) return false;
    if (emu->socket_fd >= 0) {
        if (emu->player_id != 0) return false; /* Host only in link mode */
        bool ok = sync_state_with_guest(emu, slot, false, slot);
        if (ok) emu->undo_op = 2;
        return ok;
    }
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
    if (emu->socket_fd >= 0) {
        if (emu->player_id != 0) return false; /* Host only in link mode */
        return sync_state_with_guest(emu, slot, true, slot);
    }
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
    return sync_state_with_guest(emu, slot, false, slot + 9);
}

bool gba_emulator_load_multiplayer_state(GBAEmulator* emu, int slot) {
    return sync_state_with_guest(emu, slot, true, slot + 9);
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
    emu->frame_id = 0;
    emu->remote_frame_id = 0;
    emu->peer_ready = false;
    emu->peer_in_sio = false;
    emu->local_in_sio = false;
    emu->sio_waiting_transfer_id = 0;
    emu->sio_reply_ready = false;
    emu->sio_start_word = 0xFFFF;
    emu->sio_wait_deadline_us = 0;
    emu->sio_active = false;
    emu->sio_pending_siocnt = 0;
    emu->last_heartbeat_us = 0;
    emu->is_paused = false;
    emu->state_ack_received = false;
    emu->state_ack_ok = false;
    emu->pending_snapshot_ack = false;
    emu->pause_ack_received = false;
    if (emu->gba && mTimingIsScheduled(&emu->gba->timing, &emu->sio_event)) {
        mTimingDeschedule(&emu->gba->timing, &emu->sio_event);
    }
    gba_turbo_init(&emu->turbo, player_id, emu->turbo.multiplier);
    gba_turbo_set_callback(&emu->turbo, on_turbo_changed_cb, emu);

    if (socket_fd >= 0) {
        gba_link_configure_socket(socket_fd);
    }

    if (emu->gba) {
        if (socket_fd >= 0) {
            sync_sio_registers(emu, true);
        } else {
            reset_sio_after_unlink(emu);
        }
        if (socket_fd >= 0) {
            emu->gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
            emu->gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
            emu->gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
            emu->gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
        }
    }

    if (socket_fd >= 0 && player_id != 0) {
        GBAPacketHandshake hs;
        memset(&hs, 0, sizeof(hs));
        snprintf(hs.game_title, sizeof(hs.game_title), "%s", emu->title[0] ? emu->title : "GBA");
        hs.requested_slot = player_id;
        hs.protocol_version = 2;
        gba_link_send_packet(socket_fd, PKT_HANDSHAKE, player_id, &hs, sizeof(hs));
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
    emu->frame_id = 0;
    emu->remote_frame_id = 0;
    emu->peer_ready = false;
    emu->peer_in_sio = false;
    emu->local_in_sio = false;
    emu->sio_waiting_transfer_id = 0;
    emu->sio_reply_ready = false;
    emu->sio_start_word = 0xFFFF;
    emu->sio_wait_deadline_us = 0;
    emu->sio_active = false;
    emu->sio_pending_siocnt = 0;
    emu->is_paused = false;
    emu->state_ack_received = false;
    emu->state_ack_ok = false;
    emu->pending_snapshot_ack = false;
    emu->pause_ack_received = false;
    if (emu->gba && mTimingIsScheduled(&emu->gba->timing, &emu->sio_event)) {
        mTimingDeschedule(&emu->gba->timing, &emu->sio_event);
    }
    gba_turbo_init(&emu->turbo, 0, emu->turbo.multiplier);
    gba_turbo_set_callback(&emu->turbo, on_turbo_changed_cb, emu);

    reset_sio_after_unlink(emu);
}

int gba_emulator_get_socket(const GBAEmulator* emu) {
    return emu ? emu->socket_fd : -1;
}

uint8_t gba_emulator_get_player_id(const GBAEmulator* emu) {
    return emu ? emu->player_id : 0;
}

void gba_emulator_set_paused(GBAEmulator* emu, bool paused) {
    if (!emu || emu->is_paused == paused) return;
    emu->is_paused = paused;
    if (emu->socket_fd >= 0 && emu->player_id == 0) {
        GBAPacketPauseSync pkt = { .is_paused = paused ? 1 : 0, .frame_id = emu->frame_id };
        gba_link_send_packet(emu->socket_fd, PKT_PAUSE_SYNC, 0, &pkt, sizeof(pkt));
    }
}
