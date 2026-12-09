#ifndef GBA_TURBO_SYNC_H
#define GBA_TURBO_SYNC_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "link_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GBA_BASE_FRAME_US 16742 /* ~59.7275 FPS */
/* Capped floor for MAX/unbounded: fastest pacing deadline (~4000 fps nominal).
 * Prevents the old 0-us hot spin that starved the OS/audio/network threads. */
#define GBA_MAX_FRAME_US 250

/* Speed multiplier codes stored in uint8_t GBAPacketTurbo.multiplier:
 *   25  = 0.25x slow-mo
 *   50  = 0.50x slow-mo
 *   75  = 0.75x slow-mo
 *   2..16 = 2x..16x fast-forward
 *   255 (GBA_SPEED_MAX) = Unbounded / highest possible speed (0 us delay)
 */
#define GBA_SPEED_0_25X 25
#define GBA_SPEED_0_50X 50
#define GBA_SPEED_0_75X 75
#define GBA_SPEED_MAX   255

typedef void (*GBATurboCallback)(bool is_active, uint8_t multiplier, void* userdata);

typedef struct {
    uint8_t  local_player_id;
    uint8_t  multiplier;
    bool     player_states[GBA_MAX_PLAYERS];
    bool     effective_turbo;
    uint32_t target_frame_us;
    GBATurboCallback on_change;
    void*    callback_userdata;
} GBATurboCoordinator;

void gba_turbo_init(GBATurboCoordinator* tc, uint8_t local_id, uint8_t multiplier);
void gba_turbo_set_callback(GBATurboCoordinator* tc, GBATurboCallback cb, void* userdata);

/* Updates speed multiplier and notifies callback if currently active */
void gba_turbo_set_multiplier(GBATurboCoordinator* tc, uint8_t multiplier);

/* Updates local player's intent (e.g. user pressed/released Turbo button) */
bool gba_turbo_set_local(GBATurboCoordinator* tc, bool active);

/* Updates a remote player's state based on received PKT_TURBO_STATE */
bool gba_turbo_set_remote(GBATurboCoordinator* tc, uint8_t player_id, bool active);

/* Returns whether custom speed (slow/fast/max) is currently active */
bool gba_turbo_is_active(const GBATurboCoordinator* tc);

/* Returns current target frame delay in microseconds.
 * MAX is capped at GBA_MAX_FRAME_US (never 0). This single deadline is the
 * ONLY pacing mechanism every frontend may use: frames_per_tick is always 1
 * and frameskip is always 0, so speed can never triple-count. */
uint32_t gba_turbo_get_frame_us(const GBATurboCoordinator* tc);
uint32_t gba_turbo_frames_per_tick(const GBATurboCoordinator* tc);
uint32_t gba_turbo_frameskip_for(const GBATurboCoordinator* tc);

/* Audio policy at high speed: keep sample at 2x/3x (decimation), drop at
 * >=4x and MAX (avoids pitch/alias garbage and queue buildup). */
bool gba_turbo_audio_keep(const GBATurboCoordinator* tc, uint32_t sample_ctr);

/* Formats a human-readable speed label (e.g. "0.5x", "2x", "MAX") */
void gba_turbo_format_label(uint8_t multiplier, bool active, char* out, size_t out_len);

/* Validates a multiplier code */
bool gba_turbo_is_valid_multiplier(uint8_t multiplier);

#ifdef __cplusplus
}
#endif

#endif /* GBA_TURBO_SYNC_H */
