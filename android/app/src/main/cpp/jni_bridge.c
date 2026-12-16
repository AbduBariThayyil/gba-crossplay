#include <jni.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <zlib.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "link_protocol.h"
#include "turbo_sync.h"

#include <mgba/core/core.h>
#include <mgba/core/interface.h>
#include <mgba/core/serialize.h>
#include <mgba-util/vfs.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio.h>

#define GBA_WIDTH  240
#define GBA_HEIGHT 160
#define AUDIO_RING_CAP 32768

typedef struct {
    uint8_t* data;
    size_t comp_size;
    size_t raw_size;
} RewindSlot;

static struct mCore* g_core = NULL;
static struct GBA* g_gba = NULL;
static struct GBASIODriver g_sio_driver;
static struct mAVStream g_av_stream;
static pthread_mutex_t g_emu_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t g_video_buf[GBA_WIDTH * GBA_HEIGHT];
static int16_t g_audio_ring[AUDIO_RING_CAP * 2];
static volatile uint32_t g_ring_w = 0;
static volatile uint32_t g_ring_r = 0;
static uint32_t g_sample_ctr = 0;

static int g_socket_fd = -1;
static int g_listen_fd = -1;
static uint8_t g_player_id = 0;
static uint16_t g_local_send = 0;
static uint32_t g_xfer_ctr = 0;
static GBATurboCoordinator g_turbo;
static char g_title[16] = "LinkBoy";

static pthread_t g_beacon_thread;
static volatile bool g_beacon_running = false;
static uint16_t g_host_port = GBA_LINK_DEFAULT_PORT;

static RewindSlot* g_rew_ring = NULL;
static int g_rew_max = 0;
static int g_rew_step = 10;
static int g_rew_head = 0;
static int g_rew_count = 0;
static uint32_t g_rew_tick = 0;
static uint32_t g_rew_play_tick = 0;
static bool g_rew_active = false;

static int g_autosave_sec = 5;
static uint64_t g_last_autosave_ns = 0;

static uint8_t* g_undo_buf = NULL;
static size_t g_undo_size = 0;
static int g_undo_slot = 0;
static int g_undo_op = 0;
static bool g_undo_existed = false;
static bool g_is_paused = false;

static void disconnect_internal(void);
static void process_net_internal(void);

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static bool is_host_or_sp(void) {
    return !(g_socket_fd >= 0 && g_player_id != 0);
}

static void free_rewind_ring(void) {
    if (g_rew_ring) {
        for (int i = 0; i < g_rew_max; i++) free(g_rew_ring[i].data);
        free(g_rew_ring);
        g_rew_ring = NULL;
    }
    g_rew_max = 0;
    g_rew_head = 0;
    g_rew_count = 0;
}

static void configure_rewind(int minutes, int step) {
    free_rewind_ring();
    if (minutes <= 0) return;
    if (step < 1) step = 10;
    int slots = (minutes * 60 * 60) / step;
    if (slots < 60) slots = 60;
    if (slots > 10800) slots = 10800;
    g_rew_ring = calloc((size_t)slots, sizeof(RewindSlot));
    if (g_rew_ring) {
        g_rew_max = slots;
        g_rew_step = step;
    }
}

static void flush_save_internal(void) {
    if (!g_gba || !g_gba->memory.savedata.vf) return;
    struct VFile* vf = g_gba->memory.savedata.vf;
    if (vf->sync) vf->sync(vf, NULL, 0);
}

static void on_turbo_cb(bool active, uint8_t mult, void* ud) {
    (void)ud;
    if (g_socket_fd >= 0 && g_player_id == 0) {
        GBAPacketTurbo pkt = { .is_turbo = active ? 1 : 0, .multiplier = mult, .sender_id = 0 };
        gba_link_send_packet(g_socket_fd, PKT_TURBO_STATE, 0, &pkt, sizeof(pkt));
    }
}

static void av_post_audio(struct mAVStream* s, int16_t left, int16_t right) {
    (void)s;
    g_sample_ctr++;
    /* Network polled only on emu thread (step/SIO), never from audio callback. */
    bool turbo_on = gba_turbo_is_active(&g_turbo);
    uint8_t mult = g_turbo.multiplier;
    if (!gba_turbo_audio_keep(&g_turbo, g_sample_ctr)) return;
    int rep = 1;
    if (turbo_on && mult == GBA_SPEED_0_50X) rep = 2;
    else if (turbo_on && mult == GBA_SPEED_0_25X) rep = 4;
    for (int i = 0; i < rep; i++) {
        uint32_t w = g_ring_w;
        uint32_t r = g_ring_r;
        if ((w - r) < AUDIO_RING_CAP - 1) {
            uint32_t idx = (w % AUDIO_RING_CAP) * 2;
            g_audio_ring[idx] = left;
            g_audio_ring[idx + 1] = right;
            g_ring_w = w + 1;
        }
    }
}

static bool handle_packet(const GBALinkHeader* hdr, bool* got_sio, GBAPacketSIOMulti* out_sio) {
    if (g_socket_fd < 0 || !hdr) return false;
    if (hdr->type == PKT_TURBO_STATE) {
        GBAPacketTurbo pkt;
        if (gba_link_recv_payload(g_socket_fd, hdr, &pkt, sizeof(pkt)) > 0) {
            if (gba_turbo_is_valid_multiplier(pkt.multiplier)) {
                gba_turbo_set_multiplier(&g_turbo, pkt.multiplier);
            }
            gba_turbo_set_remote(&g_turbo, hdr->player_id, pkt.is_turbo == 1);
        }
        return true;
    } else if (hdr->type == PKT_HANDSHAKE) {
        GBAPacketHandshake hs;
        if (gba_link_recv_payload(g_socket_fd, hdr, &hs, sizeof(hs)) > 0 && g_player_id == 0) {
            GBAPacketWelcome w;
            memset(&w, 0, sizeof(w));
            w.assigned_id = 1;
            w.total_players = 2;
            w.turbo_multiplier = g_turbo.multiplier;
            snprintf(w.host_name, sizeof(w.host_name), "%s", g_title);
            gba_link_send_packet(g_socket_fd, PKT_WELCOME, 0, &w, sizeof(w));
        }
        return true;
    } else if (hdr->type == PKT_PING) {
        GBAPacketPingPong p;
        if (gba_link_recv_payload(g_socket_fd, hdr, &p, sizeof(p)) > 0) {
            gba_link_send_packet(g_socket_fd, PKT_PONG, g_player_id, &p, sizeof(p));
        }
        return true;
    } else if (hdr->type == PKT_SIO_MULTI) {
        GBAPacketSIOMulti pkt;
        if (gba_link_recv_payload(g_socket_fd, hdr, &pkt, sizeof(pkt)) > 0) {
            if (g_player_id == 0) {
                /* Host: ignore stale replies from a transfer that already timed out. */
                if (pkt.transfer_id == g_xfer_ctr) {
                    if (out_sio) *out_sio = pkt;
                    if (got_sio) *got_sio = true;
                }
            } else {
                GBAPacketSIOMulti reply;
                memset(&reply, 0, sizeof(reply));
                reply.transfer_id = pkt.transfer_id;
                reply.data[0] = pkt.data[0];
                reply.data[g_player_id] = g_local_send;
                gba_link_send_packet(g_socket_fd, PKT_SIO_MULTI, g_player_id, &reply, sizeof(reply));
                if (g_gba) {
                    g_gba->memory.io[REG_SIOMULTI0 >> 1] = pkt.data[0];
                    g_gba->memory.io[REG_SIOMULTI1 >> 1] = g_local_send;
                    g_gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
                    g_gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
                    g_gba->memory.io[REG_SIOCNT >> 1] &= ~0x00C0;
                    if (g_gba->memory.io[REG_SIOCNT >> 1] & 0x4000) GBARaiseIRQ(g_gba, GBA_IRQ_SIO, 0);
                }
            }
        }
        return true;
    } else if (hdr->type == PKT_DISCONNECT) {
        disconnect_internal();
        return false;
    } else if (hdr->type == PKT_SAVE_STATE) {
        if (g_player_id != 0) {
            /* Guest: receive and apply save state */
            GBAPacketSaveState pkt;
            if (gba_link_recv_payload(g_socket_fd, hdr, &pkt, sizeof(pkt)) > 0) {
                if (!gba_link_state_meta_valid(pkt.slot, pkt.crc32, pkt.data_size, pkt.raw_size, 0)) return true;
                uint8_t* comp = (uint8_t*)malloc(pkt.data_size);
                if (comp && gba_link_recv_state_blob(g_socket_fd, PKT_SAVE_STATE, comp, pkt.data_size, pkt.data_size) > 0
                    && gba_link_crc32(comp, pkt.data_size) == pkt.crc32) {
                    uLongf destLen = (uLongf)pkt.raw_size;
                    uint8_t* raw = (uint8_t*)malloc(destLen);
                    if (raw && uncompress(raw, &destLen, comp, (uLong)pkt.data_size) == Z_OK) {
                        struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
                        if (vf) {
                            int mpSlot = (int)pkt.slot + 9;
                            mCoreLoadStateNamed(g_core, vf, 0);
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
        if (g_player_id != 0) {
            /* Guest: receive and apply load state */
            GBAPacketLoadState pkt;
            if (gba_link_recv_payload(g_socket_fd, hdr, &pkt, sizeof(pkt)) > 0) {
                if (!gba_link_state_meta_valid(pkt.slot, pkt.crc32, pkt.data_size, pkt.raw_size, 0)) return true;
                uint8_t* comp = (uint8_t*)malloc(pkt.data_size);
                if (comp && gba_link_recv_state_blob(g_socket_fd, PKT_LOAD_STATE, comp, pkt.data_size, pkt.data_size) > 0
                    && gba_link_crc32(comp, pkt.data_size) == pkt.crc32) {
                    uLongf destLen = (uLongf)pkt.raw_size;
                    uint8_t* raw = (uint8_t*)malloc(destLen);
                    if (raw && uncompress(raw, &destLen, comp, (uLong)pkt.data_size) == Z_OK) {
                        struct VFile* vf = VFileMemChunk(raw, (size_t)destLen);
                        if (vf) {
                            int mpSlot = (int)pkt.slot + 9;
                            mCoreLoadStateNamed(g_core, vf, 0);
                            g_core->runFrame(g_core);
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
        if (g_player_id != 0) {
            /* Guest: sync pause state from host */
            GBAPacketPauseSync pkt;
            if (gba_link_recv_payload(g_socket_fd, hdr, &pkt, sizeof(pkt)) > 0) {
                g_is_paused = pkt.is_paused;
            }
        }
        return true;
    } else {
        char sink[256];
        gba_link_recv_payload(g_socket_fd, hdr, sink, sizeof(sink));
        return true;
    }
}

static void process_net_internal(void) {
    if (g_socket_fd < 0) return;
    GBALinkHeader hdr; /* socket permanently nonblocking */
    while (g_socket_fd >= 0) {
        int r = gba_link_recv_header(g_socket_fd, &hdr);
        if (r == GBA_LINK_RECV_WOULDBLOCK) break;
        if (r <= 0) { disconnect_internal(); break; }
        if (!handle_packet(&hdr, NULL, NULL)) break;
    }
}

static uint16_t sio_write_reg(struct GBASIODriver* drv, uint32_t addr, uint16_t val) {
    (void)drv;
    if (!g_gba) return val;
    if (addr == REG_SIOMLT_SEND) {
        g_local_send = val;
        if (g_socket_fd >= 0 && g_player_id != 0) process_net_internal();
        return val;
    }
    if (addr == REG_SIOCNT) {
        if (val & 0x80) {
            if (g_socket_fd >= 0) {
                if (g_player_id == 0) {
                    GBAPacketSIOMulti pkt;
                    memset(&pkt, 0, sizeof(pkt));
                    pkt.transfer_id = ++g_xfer_ctr;
                    pkt.data[0] = g_local_send;
                    pkt.siocnt = val;
                    if (gba_link_send_packet(g_socket_fd, PKT_SIO_MULTI, 0, &pkt, sizeof(pkt)) < 0) {
                        disconnect_internal();
                        return (val & ~0x0080) | 0x0040;
                    }
                    bool got = false;
                    GBAPacketSIOMulti rep;
                    memset(&rep, 0, sizeof(rep));
                    /* Socket permanently nonblocking. Extended timeout ONLY for initial handshake (first 5 transfers), then fast path */
                    int maxAttempts = (g_xfer_ctr <= 5) ? 120 : 4;
                    for (int a = 0; a < maxAttempts && !got && g_socket_fd >= 0; a++) {
                        GBALinkHeader rh;
                        int r = gba_link_recv_header(g_socket_fd, &rh);
                        if (r > 0) {
                            if (!handle_packet(&rh, &got, &rep)) break;
                            continue;
                        } else if (r == GBA_LINK_RECV_WOULDBLOCK) {
                            struct pollfd pfd = { .fd = g_socket_fd, .events = POLLIN, .revents = 0 };
                            if (poll(&pfd, 1, 1) <= 0) continue;
                        } else {
                            disconnect_internal();
                            break;
                        }
                    }
                    if (got && g_gba) {
                        g_gba->memory.io[REG_SIOMULTI0 >> 1] = pkt.data[0];
                        g_gba->memory.io[REG_SIOMULTI1 >> 1] = rep.data[1];
                        g_gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
                        g_gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
                        val = (val & ~0x00C0) | 0x0008;
                        if (val & 0x4000) GBARaiseIRQ(g_gba, GBA_IRQ_SIO, 0);
                    } else {
                        val = (val & ~0x0080) | 0x0040;
                    }
                } else {
                    process_net_internal();
                }
            } else {
                val = (val & ~0x0080) | 0x0040;
            }
        } else if (g_socket_fd >= 0) {
            val |= 0x0008;
            if (g_player_id != 0) val |= 0x0004;
        }
    }
    return val;
}

static void* beacon_worker(void* arg) {
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return NULL;
    int bcast = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(GBA_DISCOVERY_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    char msg[128];
    while (g_beacon_running) {
        snprintf(msg, sizeof(msg), "GBALINK:HOST:Android:%s:%u", g_title, g_host_port);
        sendto(fd, msg, strlen(msg), 0, (struct sockaddr*)&addr, sizeof(addr));
        usleep(1000000);
    }
    close(fd);
    return NULL;
}

static void stop_beacon(void) {
    if (g_beacon_running) {
        g_beacon_running = false;
        pthread_join(g_beacon_thread, NULL);
    }
}

static void disconnect_internal(void) {
    stop_beacon();
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    if (g_socket_fd >= 0) {
        gba_link_send_packet(g_socket_fd, PKT_DISCONNECT, g_player_id, NULL, 0);
        close(g_socket_fd);
        g_socket_fd = -1;
    }
    g_player_id = 0;
    g_xfer_ctr = 0;
    g_is_paused = false;
    gba_turbo_init(&g_turbo, 0, g_turbo.multiplier);
    gba_turbo_set_callback(&g_turbo, on_turbo_cb, NULL);
    if (g_gba) {
        g_gba->memory.io[REG_SIOCNT >> 1] &= ~0x003C;
        g_gba->memory.io[REG_SIOMULTI0 >> 1] = 0xFFFF;
        g_gba->memory.io[REG_SIOMULTI1 >> 1] = 0xFFFF;
        g_gba->memory.io[REG_SIOMULTI2 >> 1] = 0xFFFF;
        g_gba->memory.io[REG_SIOMULTI3 >> 1] = 0xFFFF;
    }
}

static void capture_rewind_snapshot(void) {
    if (!g_core || !g_rew_ring || g_rew_max <= 0) return;
    struct VFile* vf = VFileMemChunk(NULL, 0);
    if (!vf) return;
    if (mCoreSaveStateNamed(g_core, vf, 0)) {
        size_t sz = vf->size(vf);
        if (sz > 0) {
            uint8_t* raw = malloc(sz);
            if (raw) {
                vf->seek(vf, 0, SEEK_SET);
                if (vf->read(vf, raw, sz) == (ssize_t)sz) {
                    uLongf cb = compressBound((uLong)sz);
                    uint8_t* comp = malloc(cb);
                    if (comp && compress2(comp, &cb, raw, (uLong)sz, Z_BEST_SPEED) == Z_OK) {
                        uint8_t* shrunk = realloc(comp, cb);
                        int idx = g_rew_head;
                        free(g_rew_ring[idx].data);
                        g_rew_ring[idx].data = shrunk ? shrunk : comp;
                        g_rew_ring[idx].comp_size = (size_t)cb;
                        g_rew_ring[idx].raw_size = sz;
                        g_rew_head = (idx + 1) % g_rew_max;
                        if (g_rew_count < g_rew_max) g_rew_count++;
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

static bool rewind_step_internal(void) {
    if (!g_core || !g_rew_ring || g_rew_count <= 0) return false;
    g_rew_head = (g_rew_head - 1 + g_rew_max) % g_rew_max;
    g_rew_count--;
    int idx = g_rew_head;
    uint8_t* comp = g_rew_ring[idx].data;
    size_t csz = g_rew_ring[idx].comp_size;
    size_t rsz = g_rew_ring[idx].raw_size;
    g_rew_ring[idx].data = NULL;
    if (!comp || !csz || !rsz) { free(comp); return false; }

    uint8_t* raw = malloc(rsz);
    bool ok = false;
    uLongf dlen = (uLongf)rsz;
    if (raw && uncompress(raw, &dlen, comp, (uLong)csz) == Z_OK) {
        struct VFile* vf = VFileMemChunk(raw, (size_t)dlen);
        if (vf) {
            ok = mCoreLoadStateNamed(g_core, vf, 0);
            vf->close(vf);
        }
    }
    free(raw);
    free(comp);
    if (ok) {
        g_ring_r = g_ring_w;
        g_core->runFrame(g_core);
    }
    return ok;
}

JNIEXPORT jboolean JNICALL Java_cc_daudau_linkboy_MainActivity_nativeLoadROM(JNIEnv* env, jobject thiz, jstring jpath) {
    (void)thiz;
    const char* path = (*env)->GetStringUTFChars(env, jpath, NULL);
    if (!path) return JNI_FALSE;

    pthread_mutex_lock(&g_emu_lock);
    flush_save_internal();
    if (g_gba) { GBASIOSetDriver(&g_gba->sio, NULL, SIO_MULTI); g_gba = NULL; }
    if (g_core) { g_core->unloadROM(g_core); g_core->deinit(g_core); g_core = NULL; }

    g_core = mCoreFind(path);
    if (!g_core) {
        pthread_mutex_unlock(&g_emu_lock);
        (*env)->ReleaseStringUTFChars(env, jpath, path);
        return JNI_FALSE;
    }
    mCoreInitConfig(g_core, "mgba");
    if (!g_core->init(g_core)) {
        g_core->deinit(g_core); g_core = NULL;
        pthread_mutex_unlock(&g_emu_lock);
        (*env)->ReleaseStringUTFChars(env, jpath, path);
        return JNI_FALSE;
    }
    g_core->setVideoBuffer(g_core, (color_t*)g_video_buf, GBA_WIDTH);
    if (!mCoreLoadFile(g_core, path)) {
        g_core->deinit(g_core); g_core = NULL;
        pthread_mutex_unlock(&g_emu_lock);
        (*env)->ReleaseStringUTFChars(env, jpath, path);
        return JNI_FALSE;
    }
    mCoreAutoloadSave(g_core);
    g_core->reset(g_core);
    memset(&g_av_stream, 0, sizeof(g_av_stream));
    g_av_stream.postAudioFrame = av_post_audio;
    g_core->setAVStream(g_core, &g_av_stream);

    g_gba = (struct GBA*)g_core->board;
    if (g_gba) {
        memset(&g_sio_driver, 0, sizeof(g_sio_driver));
        g_sio_driver.writeRegister = sio_write_reg;
        GBASIOSetDriver(&g_gba->sio, &g_sio_driver, SIO_MULTI);
    }
    g_core->getGameTitle(g_core, g_title);
    gba_turbo_init(&g_turbo, g_player_id, 3);
    gba_turbo_set_callback(&g_turbo, on_turbo_cb, NULL);
    configure_rewind(10, 10);
    g_last_autosave_ns = mono_ns();
    pthread_mutex_unlock(&g_emu_lock);

    (*env)->ReleaseStringUTFChars(env, jpath, path);
    return JNI_TRUE;
}

JNIEXPORT jint JNICALL Java_cc_daudau_linkboy_MainActivity_nativeStepFrame(JNIEnv* env, jobject thiz, jint keys, jintArray outPixels) {
    (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    if (!g_core) { pthread_mutex_unlock(&g_emu_lock); return GBA_BASE_FRAME_US; }

    if (g_listen_fd >= 0 && g_socket_fd < 0) {
        struct sockaddr_in ca; socklen_t cl = sizeof(ca);
        int nfd = accept(g_listen_fd, (struct sockaddr*)&ca, &cl);
        if (nfd >= 0) {
            gba_link_configure_socket(nfd);
            g_socket_fd = nfd;
            g_player_id = 0;
            if (g_gba) g_gba->memory.io[REG_SIOCNT >> 1] = (g_gba->memory.io[REG_SIOCNT >> 1] & ~0x003C) | 0x0008;
        }
    }

    process_net_internal();

    if (g_rew_active && g_socket_fd < 0) {
        if ((g_rew_play_tick++ % 2) == 0) rewind_step_internal();
    } else {
        if (g_socket_fd < 0 && g_rew_max > 0 && (g_rew_tick++ % (uint32_t)g_rew_step) == 0) {
            capture_rewind_snapshot();
        }
        g_core->setKeys(g_core, (uint32_t)keys);
        g_core->runFrame(g_core); /* single pacing: returned deadline only */
    }

    if (g_autosave_sec > 0) {
        uint64_t now = mono_ns();
        if ((now - g_last_autosave_ns) >= (uint64_t)g_autosave_sec * 1000000000ULL) {
            flush_save_internal();
            g_last_autosave_ns = now;
        }
    }

    /* Convert mGBA ABGR8888 (0xAABBGGRR) -> Android ARGB_8888 (0xFFRRGGBB) */
    jint tmp[GBA_WIDTH * GBA_HEIGHT];
    for (int i = 0; i < GBA_WIDTH * GBA_HEIGHT; i++) {
        uint32_t c = g_video_buf[i];
        uint32_t r = c & 0xFF;
        uint32_t g = (c >> 8) & 0xFF;
        uint32_t b = (c >> 16) & 0xFF;
        tmp[i] = (jint)(0xFF000000u | (r << 16) | (g << 8) | b);
    }
    (*env)->SetIntArrayRegion(env, outPixels, 0, GBA_WIDTH * GBA_HEIGHT, tmp);

    uint32_t delay = (g_rew_active && g_socket_fd < 0) ? GBA_BASE_FRAME_US : gba_turbo_get_frame_us(&g_turbo);
    pthread_mutex_unlock(&g_emu_lock);
    return (jint)delay;
}

JNIEXPORT jint JNICALL Java_cc_daudau_linkboy_MainActivity_nativeDrainAudio(JNIEnv* env, jobject thiz, jshortArray outPcm) {
    (void)thiz;
    jsize cap = (*env)->GetArrayLength(env, outPcm) / 2;
    int16_t buf[2048 * 2];
    if (cap > 2048) cap = 2048;
    int count = 0;
    while (count < cap && g_ring_r != g_ring_w) {
        uint32_t idx = (g_ring_r % AUDIO_RING_CAP) * 2;
        buf[count * 2] = g_audio_ring[idx];
        buf[count * 2 + 1] = g_audio_ring[idx + 1];
        g_ring_r++;
        count++;
    }
    if (count > 0) (*env)->SetShortArrayRegion(env, outPcm, 0, count * 2, buf);
    return count * 2;
}

JNIEXPORT void JNICALL Java_cc_daudau_linkboy_MainActivity_nativeSetSpeed(JNIEnv* env, jobject thiz, jint mult, jboolean active) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    if (is_host_or_sp()) {
        gba_turbo_set_multiplier(&g_turbo, (uint8_t)mult);
        gba_turbo_set_local(&g_turbo, active == JNI_TRUE);
    }
    pthread_mutex_unlock(&g_emu_lock);
}

JNIEXPORT void JNICALL Java_cc_daudau_linkboy_MainActivity_nativeSetRewindActive(JNIEnv* env, jobject thiz, jboolean active) {
    (void)env; (void)thiz;
    g_rew_active = (active == JNI_TRUE && g_socket_fd < 0);
}

JNIEXPORT jfloat JNICALL Java_cc_daudau_linkboy_MainActivity_nativeGetRewindFill(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    if (g_rew_max <= 0) return 0.0f;
    return (jfloat)g_rew_count / (jfloat)g_rew_max;
}

JNIEXPORT void JNICALL Java_cc_daudau_linkboy_MainActivity_nativeConfigureRewind(JNIEnv* env, jobject thiz, jint mins, jint step) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    configure_rewind(mins, step);
    pthread_mutex_unlock(&g_emu_lock);
}

JNIEXPORT void JNICALL Java_cc_daudau_linkboy_MainActivity_nativeSetAutoSaveSec(JNIEnv* env, jobject thiz, jint sec) {
    (void)env; (void)thiz;
    g_autosave_sec = sec;
}

JNIEXPORT void JNICALL Java_cc_daudau_linkboy_MainActivity_nativeFlushSave(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    flush_save_internal();
    pthread_mutex_unlock(&g_emu_lock);
}

JNIEXPORT void JNICALL Java_cc_daudau_linkboy_MainActivity_nativeResetReloadSave(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    if (g_core) {
        mCoreAutoloadSave(g_core);
        g_core->reset(g_core);
        g_ring_r = g_ring_w;
        g_rew_head = 0; g_rew_count = 0;
    }
    pthread_mutex_unlock(&g_emu_lock);
}

JNIEXPORT jboolean JNICALL Java_cc_daudau_linkboy_MainActivity_nativeSaveState(JNIEnv* env, jobject thiz, jint slot) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    jboolean ok = JNI_FALSE;
    if (g_core && is_host_or_sp() && slot >= 1 && slot <= 9) {
        free(g_undo_buf); g_undo_buf = NULL; g_undo_size = 0; g_undo_slot = slot; g_undo_existed = false;
        struct VFile* prev = mCoreGetState(g_core, slot, false);
        if (prev) {
            size_t sz = prev->size(prev);
            if (sz > 0) {
                g_undo_buf = malloc(sz);
                if (g_undo_buf) { prev->seek(prev, 0, SEEK_SET); g_undo_size = (size_t)prev->read(prev, g_undo_buf, sz); g_undo_existed = true; }
            }
            prev->close(prev);
        }
        if (mCoreSaveState(g_core, slot, 0)) { g_undo_op = 2; ok = JNI_TRUE; }
    }
    pthread_mutex_unlock(&g_emu_lock);
    return ok;
}

JNIEXPORT jboolean JNICALL Java_cc_daudau_linkboy_MainActivity_nativeLoadState(JNIEnv* env, jobject thiz, jint slot) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    jboolean ok = JNI_FALSE;
    if (g_core && is_host_or_sp() && slot >= 1 && slot <= 9) {
        uint8_t* pre = NULL; size_t psz = 0;
        struct VFile* mem = VFileMemChunk(NULL, 0);
        if (mem) {
            if (mCoreSaveStateNamed(g_core, mem, 0)) {
                psz = mem->size(mem);
                if (psz > 0) { pre = malloc(psz); if (pre) { mem->seek(mem, 0, SEEK_SET); mem->read(mem, pre, psz); } }
            }
            mem->close(mem);
        }
        if (mCoreLoadState(g_core, slot, 0)) {
            free(g_undo_buf); g_undo_buf = pre; g_undo_size = psz; g_undo_slot = slot; g_undo_op = 1;
            g_ring_r = g_ring_w;
            ok = JNI_TRUE;
        } else {
            free(pre);
        }
    }
    pthread_mutex_unlock(&g_emu_lock);
    return ok;
}

JNIEXPORT jboolean JNICALL Java_cc_daudau_linkboy_MainActivity_nativeSaveMultiplayerState(JNIEnv* env, jobject thiz, jint slot) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    jboolean ok = JNI_FALSE;
    if (g_core && is_host_or_sp() && g_player_id == 0 && g_socket_fd >= 0 && slot >= 1 && slot <= 9) {
        int mpSlot = slot + 9;
        struct VFile* vf = VFileMemChunk(NULL, 0);
        if (vf && mCoreSaveStateNamed(g_core, vf, 0)) {
            size_t sz = vf->size(vf);
            if (sz > 0) {
                uint8_t* raw = malloc(sz);
                if (raw) {
                    vf->seek(vf, 0, SEEK_SET);
                    if (vf->read(vf, raw, sz) == (ssize_t)sz) {
                        uLongf compBound = compressBound((uLong)sz);
                        uint8_t* comp = malloc(compBound);
                        if (comp && compress2(comp, &compBound, raw, (uLong)sz, Z_BEST_SPEED) == Z_OK) {
                            GBAPacketSaveState pkt = { .slot = (uint32_t)slot, .crc32 = gba_link_crc32(comp, compBound), .data_size = (uint32_t)compBound, .raw_size = (uint32_t)sz };
                            if (gba_link_send_state_blob(g_socket_fd, PKT_SAVE_STATE, 0, &pkt, sizeof(pkt), comp, compBound) == 0) {
                                if (mCoreSaveState(g_core, mpSlot, 0)) ok = JNI_TRUE;
                            }
                        }
                        if (comp) free(comp);
                    }
                    free(raw);
                }
            }
        }
        if (vf) vf->close(vf);
    }
    pthread_mutex_unlock(&g_emu_lock);
    return ok;
}

JNIEXPORT jboolean JNICALL Java_cc_daudau_linkboy_MainActivity_nativeLoadMultiplayerState(JNIEnv* env, jobject thiz, jint slot) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    jboolean ok = JNI_FALSE;
    if (g_core && is_host_or_sp() && g_player_id == 0 && g_socket_fd >= 0 && slot >= 1 && slot <= 9) {
        int mpSlot = slot + 9;
        if (mCoreLoadState(g_core, mpSlot, 0)) {
            struct VFile* vf = VFileMemChunk(NULL, 0);
            if (vf && mCoreSaveStateNamed(g_core, vf, 0)) {
                size_t sz = vf->size(vf);
                if (sz > 0) {
                    uint8_t* raw = malloc(sz);
                    if (raw) {
                        vf->seek(vf, 0, SEEK_SET);
                        if (vf->read(vf, raw, sz) == (ssize_t)sz) {
                            uLongf compBound = compressBound((uLong)sz);
                            uint8_t* comp = malloc(compBound);
                            if (comp && compress2(comp, &compBound, raw, (uLong)sz, Z_BEST_SPEED) == Z_OK) {
                                GBAPacketLoadState pkt = { .slot = (uint32_t)slot, .crc32 = gba_link_crc32(comp, compBound), .data_size = (uint32_t)compBound, .raw_size = (uint32_t)sz };
                                gba_link_send_state_blob(g_socket_fd, PKT_LOAD_STATE, 0, &pkt, sizeof(pkt), comp, compBound);
                            }
                            if (comp) free(comp);
                        }
                        free(raw);
                    }
                }
            }
            if (vf) vf->close(vf);
            ok = JNI_TRUE;
        }
    }
    pthread_mutex_unlock(&g_emu_lock);
    return ok;
}

JNIEXPORT jint JNICALL Java_cc_daudau_linkboy_MainActivity_nativeUndoStateOp(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    jint res = 0;
    if (g_core && is_host_or_sp()) {
        if (g_undo_op == 1 && g_undo_buf && g_undo_size > 0) {
            struct VFile* vf = VFileMemChunk(g_undo_buf, g_undo_size);
            if (vf && mCoreLoadStateNamed(g_core, vf, 0)) { g_ring_r = g_ring_w; g_core->runFrame(g_core); res = 1; }
            if (vf) vf->close(vf);
            g_undo_op = 0;
        } else if (g_undo_op == 2 && g_undo_slot >= 1 && g_undo_slot <= 9 && g_undo_existed && g_undo_buf) {
            struct VFile* dst = mCoreGetState(g_core, g_undo_slot, true);
            if (dst) { dst->seek(dst, 0, SEEK_SET); dst->write(dst, g_undo_buf, g_undo_size); dst->close(dst); res = 2; }
            g_undo_op = 0;
        }
    }
    pthread_mutex_unlock(&g_emu_lock);
    return res;
}

JNIEXPORT jboolean JNICALL Java_cc_daudau_linkboy_MainActivity_nativeStartHost(JNIEnv* env, jobject thiz, jint port) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    disconnect_internal();
    uint16_t bp = port ? (uint16_t)port : GBA_LINK_DEFAULT_PORT;
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { pthread_mutex_unlock(&g_emu_lock); return JNI_FALSE; }
    int reuse = 1; setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in addr; memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET; addr.sin_port = htons(bp); addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(lfd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(lfd, 1) != 0) {
        close(lfd); pthread_mutex_unlock(&g_emu_lock); return JNI_FALSE;
    }
    int fl = fcntl(lfd, F_GETFL, 0); fcntl(lfd, F_SETFL, fl | O_NONBLOCK);
    g_listen_fd = lfd; g_host_port = bp; g_player_id = 0;
    g_beacon_running = true;
    pthread_create(&g_beacon_thread, NULL, beacon_worker, NULL);
    pthread_mutex_unlock(&g_emu_lock);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL Java_cc_daudau_linkboy_MainActivity_nativeConnectHost(JNIEnv* env, jobject thiz, jstring jip, jint port) {
    (void)thiz;
    const char* ip = (*env)->GetStringUTFChars(env, jip, NULL);
    if (!ip) return JNI_FALSE;
    pthread_mutex_lock(&g_emu_lock);
    disconnect_internal();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        struct sockaddr_in addr; memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET; addr.sin_port = htons(port ? (uint16_t)port : GBA_LINK_DEFAULT_PORT);
        bool connected = false;
        if (inet_pton(AF_INET, ip, &addr.sin_addr) == 1) {
            /* Non-blocking connect with a bounded wait (EINPROGRESS is normal). */
            gba_link_configure_socket(fd);
            int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
            if (rc == 0) {
                connected = true;
            } else if (errno == EINPROGRESS) {
                struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
                int pr;
                do {
                    pr = poll(&pfd, 1, 3000);
                } while (pr < 0 && errno == EINTR);
                int soerr = 0; socklen_t slen = sizeof(soerr);
                if (pr > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) == 0 && soerr == 0) connected = true;
            }
        }
        if (connected) {
            g_socket_fd = fd; g_player_id = 1; g_is_paused = false;
            gba_turbo_init(&g_turbo, 1, g_turbo.multiplier);
            gba_turbo_set_callback(&g_turbo, on_turbo_cb, NULL);
            if (g_gba) g_gba->memory.io[REG_SIOCNT >> 1] = (g_gba->memory.io[REG_SIOCNT >> 1] & ~0x003C) | (1 << 4) | 0x000C;
            GBAPacketHandshake hs; memset(&hs, 0, sizeof(hs));
            snprintf(hs.game_title, sizeof(hs.game_title), "%s", g_title);
            hs.requested_slot = 1; hs.protocol_version = 1;
            gba_link_send_packet(g_socket_fd, PKT_HANDSHAKE, 1, &hs, sizeof(hs));
            pthread_mutex_unlock(&g_emu_lock);
            (*env)->ReleaseStringUTFChars(env, jip, ip);
            return JNI_TRUE;
        }
        close(fd);
    }
    pthread_mutex_unlock(&g_emu_lock);
    (*env)->ReleaseStringUTFChars(env, jip, ip);
    return JNI_FALSE;
}

JNIEXPORT void JNICALL Java_cc_daudau_linkboy_MainActivity_nativeDisconnect(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    pthread_mutex_lock(&g_emu_lock);
    disconnect_internal();
    pthread_mutex_unlock(&g_emu_lock);
}

JNIEXPORT jboolean JNICALL Java_cc_daudau_linkboy_MainActivity_nativeIsLinkedClient(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    return (g_socket_fd >= 0 && g_player_id != 0) ? JNI_TRUE : JNI_FALSE;
}
