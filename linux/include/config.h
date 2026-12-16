#ifndef GBA_CROSSPLAY_CONFIG_H
#define GBA_CROSSPLAY_CONFIG_H

#include <SDL2/SDL.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* Keyboard Mappings */
    SDL_Keycode key_a;
    SDL_Keycode key_b;
    SDL_Keycode key_l;
    SDL_Keycode key_r;
    SDL_Keycode key_start;
    SDL_Keycode key_select;
    SDL_Keycode key_up;
    SDL_Keycode key_down;
    SDL_Keycode key_left;
    SDL_Keycode key_right;
    SDL_Keycode key_turbo_hold;
    SDL_Keycode key_turbo_toggle;
    SDL_Keycode key_spam_a;
    SDL_Keycode key_spam_b;
    SDL_Keycode key_hud;
    SDL_Keycode key_quicksave;
    SDL_Keycode key_quickload;
    SDL_Keycode key_spam_mod;
    SDL_Keycode key_hold_spam;
    SDL_Keycode key_rewind_slower;
    SDL_Keycode key_rewind_faster;

    /* Gamepad Button Mappings */
    SDL_GameControllerButton pad_a;
    SDL_GameControllerButton pad_b;
    SDL_GameControllerButton pad_l;
    SDL_GameControllerButton pad_r;
    SDL_GameControllerButton pad_start;
    SDL_GameControllerButton pad_select;
    SDL_GameControllerButton pad_turbo_hold;
    SDL_GameControllerButton pad_turbo_toggle;
    SDL_GameControllerButton pad_spam_a;
    SDL_GameControllerButton pad_spam_b;

    /* Settings */
    uint8_t turbo_multiplier;
    bool dark_mode;
    int rewind_minutes;         /* 0 = off, default 10 */
    int rewind_interval_frames; /* default 10 */
    int rewind_speed;           /* 1=0.5x, 2=1x, 3=2x, 4=4x, 5=8x */
    int save_interval_sec;      /* 0 = exit only, default 5 */
    bool resume_on_start;       /* auto-load slot 0 on launch */
    bool persistent_rewind;     /* persist rewind buffer across restarts */
} GBAConfig;

void gba_config_load_defaults(GBAConfig* cfg);
bool gba_config_load_file(GBAConfig* cfg, const char* path);
bool gba_config_save_file(const GBAConfig* cfg, const char* path);
const char* gba_config_get_default_path(void);

#ifdef __cplusplus
}
#endif

#endif /* GBA_CROSSPLAY_CONFIG_H */
