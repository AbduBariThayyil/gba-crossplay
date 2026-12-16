#ifndef GBA_CROSSPLAY_HUD_H
#define GBA_CROSSPLAY_HUD_H

#include <SDL2/SDL.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GBA_NET_SINGLE_PLAYER,
    GBA_NET_HOSTING,
    GBA_NET_CONNECTED
} GBANetMode;

typedef enum {
    MENU_RESUME = 0,
    MENU_MULTIPLAYER,
    MENU_TURBO_SPEED,
    MENU_REWIND_LEN,
    MENU_REWIND_STEP,
    MENU_REWIND_SPEED,
    MENU_SAVE_INTERVAL,
    MENU_RESUME_ON_START,
    MENU_PERSISTENT_REWIND,
    MENU_CONTROLS,
    MENU_QUIT,
    MENU_COUNT
} GBAMenuItem;

typedef struct {
    GBANetMode net_mode;
    bool connected;
    uint8_t player_id;
    uint8_t total_players;
    char remote_ip[64];
    uint32_t ping_ms;
    bool is_turbo;
    bool is_rewinding;
    float rewind_fill;
    bool turbo_is_toggle;
    uint8_t turbo_multiplier;
    float current_fps;
    bool show_hud;

    /* Toast Notification */
    char toast_msg[64];
    SDL_Color toast_color;
    uint32_t toast_until_ms;

    /* In-Game Menu Overlay */
    bool menu_open;
    int menu_selected;
    int selected_slot; /* 1 - 9 */
    int mp_action_mode; /* 0: Host, 1: Join */
    int rewind_minutes;
    int rewind_interval_frames;
    int rewind_speed;
    int save_interval_sec;
    bool resume_on_start;
    bool persistent_rewind;

    /* Controls Sub-Menu */
    bool controls_open;
    int controls_selected;
    bool controls_waiting_key;
    const char* control_names[18];
    char control_keys[18][32];
} GBAHUDState;

void gba_hud_init(GBAHUDState* state);
void gba_hud_show_toast(GBAHUDState* state, const char* msg, SDL_Color color, uint32_t duration_ms);
void gba_hud_draw(SDL_Renderer* renderer, int window_w, int window_h, const GBAHUDState* state);

#ifdef __cplusplus
}
#endif

#endif /* GBA_CROSSPLAY_HUD_H */
