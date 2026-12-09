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
    printf("All Link-Boy fix tests passed!\n");
    return 0;
}
