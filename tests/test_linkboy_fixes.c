#include "link_protocol.h"
#include "turbo_sync.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

int main(void) {
    /* 1. MAX must be capped (not 0/unbounded-spin) and 8x must be base/8 */
    {
        GBATurboCoordinator tc;
        gba_turbo_init(&tc, 0, 8);
        gba_turbo_set_local(&tc, true);
        uint32_t f8 = gba_turbo_get_frame_us(&tc);
        assert(f8 == GBA_BASE_FRAME_US / 8);
        gba_turbo_set_multiplier(&tc, GBA_SPEED_MAX);
        assert(gba_turbo_get_frame_us(&tc) == GBA_MAX_FRAME_US);
        assert(gba_turbo_get_frame_us(&tc) > 0);
        /* batch helper: single pacing mechanism, no double count */
        assert(gba_turbo_frames_per_tick(&tc) == 1);
        gba_turbo_set_multiplier(&tc, 8);
        assert(gba_turbo_frames_per_tick(&tc) == 1);
        assert(gba_turbo_frameskip_for(&tc) == 0);
        printf("[OK] pacing capped, single mechanism\n");
    }
    /* 2. crc32 IEEE known vector */
    {
        assert(gba_link_crc32((const uint8_t*)"123456789", 9) == 0xCBF43926u);
        assert(gba_link_crc32(NULL, 0) == 0);
        assert(gba_link_crc32((const uint8_t*)"", 0) == 0);
        printf("[OK] crc32 vector\n");
    }
    /* 3. State meta validation: slot 1..9, sizes bounded, raw_size present */
    {
        GBAPacketSaveState ok; memset(&ok, 0, sizeof ok);
        ok.slot = 1; ok.data_size = 1000; ok.raw_size = 4000;
        ok.crc32 = gba_link_crc32((const uint8_t*)"x", 1);
        assert(gba_link_state_meta_valid(ok.slot, ok.crc32, ok.data_size, ok.raw_size,
                                         gba_link_crc32((const uint8_t*)"x", 1)));
        GBAPacketSaveState bad = ok; bad.slot = 10;
        assert(!gba_link_state_meta_valid(bad.slot, bad.crc32, bad.data_size, bad.raw_size, bad.crc32));
        bad = ok; bad.data_size = GBA_LINK_MAX_STATE_SIZE + 1;
        assert(!gba_link_state_meta_valid(bad.slot, bad.crc32, bad.data_size, bad.raw_size, bad.crc32));
        bad = ok; bad.raw_size = 0;
        assert(!gba_link_state_meta_valid(bad.slot, bad.crc32, bad.data_size, bad.raw_size, bad.crc32));
        bad = ok; bad.crc32 ^= 0xFF;
        assert(!gba_link_state_meta_valid(bad.slot, bad.crc32, bad.data_size, bad.raw_size, ok.crc32));
        printf("[OK] state meta validation\n");
    }
    /* 4. Chunked blob send/recv over socketpair round-trips >64KiB (regression:
          old code truncated with (uint16_t)compBound and reused meta header len) */
    {
        int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        size_t n = 200000;
        uint8_t* blob = malloc(n); uint8_t* back = malloc(n);
        for (size_t i = 0; i < n; i++) blob[i] = (uint8_t)(i * 31u + 7u);
        uint32_t crc = gba_link_crc32(blob, n);
        GBAPacketSaveState meta; memset(&meta, 0, sizeof meta);
        meta.slot = 2; meta.crc32 = crc; meta.data_size = (uint32_t)n; meta.raw_size = (uint32_t)n;
        assert(gba_link_send_state_blob(sv[0], PKT_SAVE_STATE, 0, &meta, sizeof meta, blob, n) == 0);
        /* receiver: header 1 = meta, header 2 = blob packet (own length) */
        GBALinkHeader h1; assert(gba_link_recv_header(sv[1], &h1) == (int)sizeof h1);
        assert(h1.type == PKT_SAVE_STATE);
        GBAPacketSaveState got; assert(gba_link_recv_payload(sv[1], &h1, &got, sizeof got) > 0);
        assert(got.slot == 2 && got.data_size == n && got.raw_size == n);
        assert(gba_link_recv_state_blob(sv[1], PKT_SAVE_STATE, back, n, n) > 0);
        assert(memcmp(blob, back, n) == 0);
        assert(gba_link_crc32(back, n) == crc);
        free(blob); free(back); close(sv[0]); close(sv[1]);
        printf("[OK] chunked state blob >64KiB round-trip\n");
    }
    /* 5. Permanently-nonblocking configure is idempotent-safe to call twice */
    {
        int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        gba_link_configure_socket(sv[0]);
        gba_link_configure_socket(sv[0]);
        assert(gba_link_recv_header(sv[0], &(GBALinkHeader){0}) == GBA_LINK_RECV_WOULDBLOCK);
        close(sv[0]); close(sv[1]);
        printf("[OK] socket stays nonblocking\n");
    }
    /* 6. MyBoy-style frame lockstep, state ACK, and pause ACK packet roundtrips */
    {
        int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        GBAPacketFrameSync fs = { .frame_id = 12345, .multiplier = 3, .is_turbo = 1, .is_paused = 0, .flags = 1 };
        assert(gba_link_send_packet(sv[0], PKT_FRAME_SYNC, 0, &fs, sizeof(fs)) == 0);

        GBAPacketFrameAck fa = { .frame_id = 12344, .local_send_data = 0xBEEF, .siocnt = 0x2008, .ready = 1 };
        assert(gba_link_send_packet(sv[1], PKT_FRAME_ACK, 1, &fa, sizeof(fa)) == 0);

        GBAPacketStateAck sa = { .frame_id = 12345, .kind = 1, .ok = 1, .pad = 0 };
        assert(gba_link_send_packet(sv[1], PKT_STATE_ACK, 1, &sa, sizeof(sa)) == 0);

        GBAPacketPauseAck pa = { .frame_id = 12345, .is_paused = 1 };
        assert(gba_link_send_packet(sv[1], PKT_PAUSE_ACK, 1, &pa, sizeof(pa)) == 0);

        GBALinkHeader hdr;
        GBAPacketFrameSync got_fs;
        assert(gba_link_recv_header(sv[1], &hdr) == (int)sizeof(hdr));
        assert(hdr.type == PKT_FRAME_SYNC);
        assert(gba_link_recv_payload(sv[1], &hdr, &got_fs, sizeof(got_fs)) == (int)sizeof(got_fs));
        assert(got_fs.frame_id == 12345 && got_fs.multiplier == 3 && got_fs.is_turbo == 1);

        GBAPacketFrameAck got_fa;
        assert(gba_link_recv_header(sv[0], &hdr) == (int)sizeof(hdr));
        assert(hdr.type == PKT_FRAME_ACK);
        assert(gba_link_recv_payload(sv[0], &hdr, &got_fa, sizeof(got_fa)) == (int)sizeof(got_fa));
        assert(got_fa.frame_id == 12344 && got_fa.local_send_data == 0xBEEF && got_fa.siocnt == 0x2008);

        GBAPacketStateAck got_sa;
        assert(gba_link_recv_header(sv[0], &hdr) == (int)sizeof(hdr));
        assert(hdr.type == PKT_STATE_ACK);
        assert(gba_link_recv_payload(sv[0], &hdr, &got_sa, sizeof(got_sa)) == (int)sizeof(got_sa));
        assert(got_sa.frame_id == 12345 && got_sa.kind == 1 && got_sa.ok == 1);

        GBAPacketPauseAck got_pa;
        assert(gba_link_recv_header(sv[0], &hdr) == (int)sizeof(hdr));
        assert(hdr.type == PKT_PAUSE_ACK);
        assert(gba_link_recv_payload(sv[0], &hdr, &got_pa, sizeof(got_pa)) == (int)sizeof(got_pa));
        assert(got_pa.frame_id == 12345 && got_pa.is_paused == 1);

        close(sv[0]); close(sv[1]);
        printf("[OK] lockstep & sync ack packet round-trips\n");
    }
    /* 7. Oversized payloads are drained so the next header stays aligned */
    {
        int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        uint8_t big[300]; memset(big, 0xA5, sizeof big);
        assert(gba_link_send_packet(sv[0], PKT_SAVE_STATE, 0, big, sizeof big) == 0);
        GBAPacketPingPong ping = { .timestamp_us = 0x1122334455667788ull };
        assert(gba_link_send_packet(sv[0], PKT_PING, 1, &ping, sizeof ping) == 0);

        GBALinkHeader hdr;
        assert(gba_link_recv_header(sv[1], &hdr) == (int)sizeof hdr);
        assert(hdr.type == PKT_SAVE_STATE && hdr.length == sizeof big);
        uint8_t small[10];
        assert(gba_link_recv_payload(sv[1], &hdr, small, sizeof small) == -3);

        GBAPacketPingPong got;
        assert(gba_link_recv_header(sv[1], &hdr) == (int)sizeof hdr);
        assert(hdr.type == PKT_PING && hdr.length == sizeof got);
        assert(gba_link_recv_payload(sv[1], &hdr, &got, sizeof got) == (int)sizeof got);
        assert(got.timestamp_us == ping.timestamp_us);
        close(sv[0]); close(sv[1]);
        printf("[OK] oversized payload drained, framing stays aligned\n");
    }
    /* 8. State blob mismatch drains its offending chunk and stays aligned */
    {
        int sv[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        uint8_t junk[16]; memset(junk, 0x5A, sizeof junk);
        assert(gba_link_send_packet(sv[0], PKT_LOAD_STATE, 0, junk, sizeof junk) == 0);
        GBAPacketPingPong ping = { .timestamp_us = 99 };
        assert(gba_link_send_packet(sv[0], PKT_PING, 1, &ping, sizeof ping) == 0);

        uint8_t buf[64];
        assert(gba_link_recv_state_blob(sv[1], PKT_SAVE_STATE, buf, sizeof buf, 64) == -2);
        GBALinkHeader hdr;
        GBAPacketPingPong got;
        assert(gba_link_recv_header(sv[1], &hdr) == (int)sizeof hdr);
        assert(hdr.type == PKT_PING);
        assert(gba_link_recv_payload(sv[1], &hdr, &got, sizeof got) == (int)sizeof got);
        assert(got.timestamp_us == 99);
        close(sv[0]); close(sv[1]);
        printf("[OK] state blob mismatch drains bad chunk\n");
    }
    printf("All Link-Boy fix tests passed!\n");
    return 0;
}
