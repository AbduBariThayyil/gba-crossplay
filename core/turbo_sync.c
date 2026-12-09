#include "turbo_sync.h"
#include <string.h>
#include <stdio.h>

bool gba_turbo_is_valid_multiplier(uint8_t m) {
    return (m == GBA_SPEED_0_25X || m == GBA_SPEED_0_50X || m == GBA_SPEED_0_75X ||
            m == GBA_SPEED_MAX || (m >= 2 && m <= 16));
}

static uint32_t compute_frame_us(uint8_t multiplier) {
    if (multiplier == GBA_SPEED_MAX) return GBA_MAX_FRAME_US; /* capped: no hot spin */
    if (multiplier == GBA_SPEED_0_25X) return GBA_BASE_FRAME_US * 4;
    if (multiplier == GBA_SPEED_0_50X) return GBA_BASE_FRAME_US * 2;
    if (multiplier == GBA_SPEED_0_75X) return (GBA_BASE_FRAME_US * 4) / 3;
    if (multiplier >= 2 && multiplier <= 16) return GBA_BASE_FRAME_US / multiplier;
    return GBA_BASE_FRAME_US / 2;
}

void gba_turbo_init(GBATurboCoordinator* tc, uint8_t local_id, uint8_t multiplier) {
    if (!tc) return;
    memset(tc, 0, sizeof(*tc));
    tc->local_player_id = local_id;
    tc->multiplier = gba_turbo_is_valid_multiplier(multiplier) ? multiplier : 2;
    tc->effective_turbo = false;
    tc->target_frame_us = GBA_BASE_FRAME_US;
}

void gba_turbo_set_callback(GBATurboCoordinator* tc, GBATurboCallback cb, void* userdata) {
    if (!tc) return;
    tc->on_change = cb;
    tc->callback_userdata = userdata;
}

static void update_effective_state(GBATurboCoordinator* tc) {
    bool any_active = false;
    for (int i = 0; i < GBA_MAX_PLAYERS; i++) {
        if (tc->player_states[i]) {
            any_active = true;
            break;
        }
    }

    uint32_t new_delay = any_active ? compute_frame_us(tc->multiplier) : GBA_BASE_FRAME_US;
    bool state_changed = (tc->effective_turbo != any_active);
    tc->effective_turbo = any_active;
    tc->target_frame_us = new_delay;

    if (state_changed && tc->on_change) {
        tc->on_change(tc->effective_turbo, tc->multiplier, tc->callback_userdata);
    }
}

void gba_turbo_set_multiplier(GBATurboCoordinator* tc, uint8_t multiplier) {
    if (!tc || !gba_turbo_is_valid_multiplier(multiplier)) return;
    tc->multiplier = multiplier;
    if (tc->effective_turbo) {
        tc->target_frame_us = compute_frame_us(multiplier);
        if (tc->on_change) {
            tc->on_change(true, tc->multiplier, tc->callback_userdata);
        }
    }
}

bool gba_turbo_set_local(GBATurboCoordinator* tc, bool active) {
    if (!tc || tc->local_player_id >= GBA_MAX_PLAYERS) return false;
    if (tc->player_states[tc->local_player_id] == active) {
        return false;
    }

    tc->player_states[tc->local_player_id] = active;
    update_effective_state(tc);
    return true;
}

bool gba_turbo_set_remote(GBATurboCoordinator* tc, uint8_t player_id, bool active) {
    if (!tc || player_id >= GBA_MAX_PLAYERS) return false;
    if (tc->player_states[player_id] == active) {
        return false;
    }

    tc->player_states[player_id] = active;
    update_effective_state(tc);
    return true;
}

bool gba_turbo_is_active(const GBATurboCoordinator* tc) {
    return tc ? tc->effective_turbo : false;
}

uint32_t gba_turbo_get_frame_us(const GBATurboCoordinator* tc) {
    uint32_t d = tc ? tc->target_frame_us : GBA_BASE_FRAME_US;
    return d ? d : GBA_MAX_FRAME_US; /* defensive: never return a spin deadline */
}

uint32_t gba_turbo_frames_per_tick(const GBATurboCoordinator* tc) { (void)tc; return 1; }
uint32_t gba_turbo_frameskip_for(const GBATurboCoordinator* tc) { (void)tc; return 0; }

bool gba_turbo_audio_keep(const GBATurboCoordinator* tc, uint32_t sample_ctr) {
    if (!tc || !tc->effective_turbo) return true;
    uint8_t m = tc->multiplier;
    if (m == GBA_SPEED_0_25X || m == GBA_SPEED_0_50X || m == GBA_SPEED_0_75X) return true;
    if (m >= 4 && m <= 16) return false; /* >=4x: drop audio (ring drains to live edge) */
    if (m == GBA_SPEED_MAX) return false;
    if (m >= 2 && m <= 3) return (sample_ctr % m) == 0;
    return true;
}

void gba_turbo_format_label(uint8_t multiplier, bool active, char* out, size_t out_len) {
    if (!out || out_len == 0) return;
    if (!active) {
        snprintf(out, out_len, "1x");
    } else if (multiplier == GBA_SPEED_MAX) {
        snprintf(out, out_len, "MAX");
    } else if (multiplier == GBA_SPEED_0_25X) {
        snprintf(out, out_len, "0.25x");
    } else if (multiplier == GBA_SPEED_0_50X) {
        snprintf(out, out_len, "0.5x");
    } else if (multiplier == GBA_SPEED_0_75X) {
        snprintf(out, out_len, "0.75x");
    } else {
        snprintf(out, out_len, "%ux", multiplier);
    }
}
