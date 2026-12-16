#ifndef GBA_LINUX_COMPANION_H
#define GBA_LINUX_COMPANION_H

#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <stdbool.h>
#include <stdint.h>

#include "../../core/companion_quetzal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GBA_COMP_VIEW_MAP = 0,
    GBA_COMP_VIEW_DEX,
    GBA_COMP_VIEW_GUIDE,
    GBA_COMP_VIEW_BATTLE,
    GBA_COMP_VIEW_COUNT
} GBACompView;

typedef struct {
    bool open;
    GBACompView view;
    int difficulty;      /* 0=VeryEasy 1=Easy 2=Normal 3=Hard 4=VeryHard */
    int gym_team;        /* 0=Normal 1=Hard */
    int dex_filter;      /* 0=all 1=missing 2=seen-not-caught */
    int dex_page;
    int bag_scroll;
    int guide_scroll;
    int map_scroll;
    int battle_scroll;
    /* live snapshot (re-decoded at ~4 Hz while open) */
    GBACompState state;
    uint64_t last_read_us;
    bool have_state;
} GBACompanion;

void gba_companion_init(GBACompanion* comp);
/* Refresh from the emulator's live RAM if stale (>250 ms) and open. */
void gba_companion_maybe_refresh(GBACompanion* comp, void* emu);
/* Handle one key event (only called while the overlay is open). Returns
 * true if the key was consumed by the overlay. */
bool gba_companion_handle_key(GBACompanion* comp, SDL_Keycode key, bool down);
/* Draw into the left and right columns. gem_w/gem_h is the game's draw
 * rect; panels fill [0, x0) and [x1, win_w) with win_h height. */
void gba_companion_draw(GBACompanion* comp, SDL_Renderer* ren,
                        int win_w, int win_h, int gem_x, int gem_w);

/* Wiki sidecar (companion_data.bin): species/move/item/map/trainer/leader
 * names + per-map encounters, generated from Forge public/data/*.json by
 * tools/gen_companion_data.py. Loaded once; NULL-tolerant. */
const char* gba_companion_species_name(uint16_t id);
int gba_companion_species_national(uint16_t id);
const char* gba_companion_move_name(uint16_t id);
const char* gba_companion_item_name(uint16_t id);
const char* gba_companion_map_name(uint16_t group, uint8_t num);
/* Encounter slots for a map: kind 0=land 1=water 2=rock 3=fishing.
 * Returns count written (<=12); species/min/max arrays may be NULL. */
int gba_companion_encounters(uint16_t group, uint8_t num, int kind,
                              uint16_t* species, uint8_t* mins, uint8_t* maxs);

#endif /* GBA_LINUX_COMPANION_H */
