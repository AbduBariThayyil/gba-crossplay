#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_config_path[512] = {0};

const char* gba_config_get_default_path(void) {
    if (g_config_path[0] == '\0') {
        const char* home = getenv("HOME");
        if (!home) home = "/tmp";
        snprintf(g_config_path, sizeof(g_config_path), "%s/.config/gba-crossplay/config.ini", home);
    }
    return g_config_path;
}

void gba_config_load_defaults(GBAConfig* cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));

    /* Keyboard Defaults (WASD D-Pad + Arrows A/B/L/R + Tab Turbo Toggle) */
    cfg->key_a = SDLK_UP;
    cfg->key_b = SDLK_DOWN;
    cfg->key_l = SDLK_LEFT;
    cfg->key_r = SDLK_RIGHT;
    cfg->key_start = SDLK_RETURN;
    cfg->key_select = SDLK_RCTRL;
    cfg->key_up = SDLK_w;
    cfg->key_down = SDLK_s;
    cfg->key_left = SDLK_a;
    cfg->key_right = SDLK_d;
    cfg->key_turbo_hold = SDLK_UNKNOWN;
    cfg->key_turbo_toggle = SDLK_TAB;
    cfg->key_spam_a = SDLK_c;
    cfg->key_spam_b = SDLK_v;
    cfg->key_hud = SDLK_o;
    cfg->key_quicksave = SDLK_q;
    cfg->key_quickload = SDLK_e;
    cfg->key_spam_mod = SDLK_LSHIFT;
    cfg->key_hold_spam = SDLK_LCTRL;
    cfg->key_rewind_slower = SDLK_MINUS;
    cfg->key_rewind_faster = SDLK_EQUALS;

    /* Gamepad Defaults */
    cfg->pad_a = SDL_CONTROLLER_BUTTON_A;
    cfg->pad_b = SDL_CONTROLLER_BUTTON_B;
    cfg->pad_l = SDL_CONTROLLER_BUTTON_LEFTSHOULDER;
    cfg->pad_r = SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
    cfg->pad_start = SDL_CONTROLLER_BUTTON_START;
    cfg->pad_select = SDL_CONTROLLER_BUTTON_BACK;
    cfg->pad_turbo_hold = SDL_CONTROLLER_BUTTON_MISC1; // Or trigger
    cfg->pad_turbo_toggle = SDL_CONTROLLER_BUTTON_RIGHTSTICK;
    cfg->pad_spam_a = SDL_CONTROLLER_BUTTON_X;
    cfg->pad_spam_b = SDL_CONTROLLER_BUTTON_Y;

    cfg->turbo_multiplier = 3;
    cfg->dark_mode = true;
    cfg->rewind_minutes = 10;
    cfg->rewind_interval_frames = 10;
    cfg->rewind_speed = 2;
    cfg->save_interval_sec = 5;
    cfg->resume_on_start = true;
    cfg->persistent_rewind = false;
}

bool gba_config_save_file(const GBAConfig* cfg, const char* path) {
    if (!cfg || !path) return false;

    // Ensure directory exists
    char dir[512];
    snprintf(dir, sizeof(dir), "%s", path);
    char* last_slash = strrchr(dir, '/');
    if (last_slash) {
        *last_slash = '\0';
        char cmd[600];
        snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", dir);
        system(cmd);
    }

    FILE* fp = fopen(path, "w");
    if (!fp) return false;

    fprintf(fp, "# GBA Crossplay Configuration\n");
    fprintf(fp, "# Modify key bindings using SDL Key names (e.g. x, z, a, s, return, backspace, tab, t, c, v, f1, space)\n\n");
    fprintf(fp, "[Keyboard]\n");
    fprintf(fp, "key_a=%s\n", SDL_GetKeyName(cfg->key_a));
    fprintf(fp, "key_b=%s\n", SDL_GetKeyName(cfg->key_b));
    fprintf(fp, "key_l=%s\n", SDL_GetKeyName(cfg->key_l));
    fprintf(fp, "key_r=%s\n", SDL_GetKeyName(cfg->key_r));
    fprintf(fp, "key_start=%s\n", SDL_GetKeyName(cfg->key_start));
    fprintf(fp, "key_select=%s\n", SDL_GetKeyName(cfg->key_select));
    fprintf(fp, "key_up=%s\n", SDL_GetKeyName(cfg->key_up));
    fprintf(fp, "key_down=%s\n", SDL_GetKeyName(cfg->key_down));
    fprintf(fp, "key_left=%s\n", SDL_GetKeyName(cfg->key_left));
    fprintf(fp, "key_right=%s\n", SDL_GetKeyName(cfg->key_right));
    fprintf(fp, "key_turbo_hold=%s\n", SDL_GetKeyName(cfg->key_turbo_hold));
    fprintf(fp, "key_turbo_toggle=%s\n", SDL_GetKeyName(cfg->key_turbo_toggle));
    fprintf(fp, "key_spam_a=%s\n", SDL_GetKeyName(cfg->key_spam_a));
    fprintf(fp, "key_spam_b=%s\n", SDL_GetKeyName(cfg->key_spam_b));
    fprintf(fp, "key_hud=%s\n", SDL_GetKeyName(cfg->key_hud));
    fprintf(fp, "key_quicksave=%s\n", SDL_GetKeyName(cfg->key_quicksave));
    fprintf(fp, "key_quickload=%s\n", SDL_GetKeyName(cfg->key_quickload));
    fprintf(fp, "key_spam_mod=%s\n", SDL_GetKeyName(cfg->key_spam_mod));
    fprintf(fp, "key_hold_spam=%s\n", SDL_GetKeyName(cfg->key_hold_spam));
    fprintf(fp, "key_rewind_slower=%s\n", SDL_GetKeyName(cfg->key_rewind_slower));
    fprintf(fp, "key_rewind_faster=%s\n\n", SDL_GetKeyName(cfg->key_rewind_faster));

    fprintf(fp, "[Settings]\n");
    fprintf(fp, "turbo_multiplier=%u\n", cfg->turbo_multiplier);
    fprintf(fp, "dark_mode=%s\n", cfg->dark_mode ? "true" : "false");
    fprintf(fp, "rewind_minutes=%d\n", cfg->rewind_minutes);
    fprintf(fp, "rewind_interval_frames=%d\n", cfg->rewind_interval_frames);
    fprintf(fp, "rewind_speed=%d\n", cfg->rewind_speed);
    fprintf(fp, "save_interval_sec=%d\n", cfg->save_interval_sec);
    fprintf(fp, "resume_on_start=%s\n", cfg->resume_on_start ? "true" : "false");
    fprintf(fp, "persistent_rewind=%s\n", cfg->persistent_rewind ? "true" : "false");

    fclose(fp);
    return true;
}

bool gba_config_load_file(GBAConfig* cfg, const char* path) {
    if (!cfg || !path) return false;

    gba_config_load_defaults(cfg);

    FILE* fp = fopen(path, "r");
    if (!fp) {
        /* File doesn't exist yet, save defaults */
        gba_config_save_file(cfg, path);
        return true;
    }

    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char* key = line;
        char* val = eq + 1;

        // Trim leading/trailing whitespace
        while (*key == ' ' || *key == '\t') key++;
        char* end = key + strlen(key) - 1;
        while (end > key && (*end == ' ' || *end == '\t')) *end-- = '\0';

        while (*val == ' ' || *val == '\t') val++;
        end = val + strlen(val) - 1;
        while (end >= val && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')) *end-- = '\0';

        if (strcmp(key, "key_a") == 0) cfg->key_a = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_b") == 0) cfg->key_b = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_l") == 0) cfg->key_l = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_r") == 0) cfg->key_r = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_start") == 0) cfg->key_start = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_select") == 0) cfg->key_select = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_up") == 0) cfg->key_up = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_down") == 0) cfg->key_down = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_left") == 0) cfg->key_left = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_right") == 0) cfg->key_right = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_turbo_hold") == 0) cfg->key_turbo_hold = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_turbo_toggle") == 0) cfg->key_turbo_toggle = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_spam_a") == 0) cfg->key_spam_a = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_spam_b") == 0) cfg->key_spam_b = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_hud") == 0) cfg->key_hud = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_quicksave") == 0) cfg->key_quicksave = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_quickload") == 0) cfg->key_quickload = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_spam_mod") == 0) cfg->key_spam_mod = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_hold_spam") == 0) cfg->key_hold_spam = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_rewind_slower") == 0) cfg->key_rewind_slower = SDL_GetKeyFromName(val);
        else if (strcmp(key, "key_rewind_faster") == 0) cfg->key_rewind_faster = SDL_GetKeyFromName(val);
        else if (strcmp(key, "turbo_multiplier") == 0) cfg->turbo_multiplier = (uint8_t)atoi(val);
        else if (strcmp(key, "dark_mode") == 0) cfg->dark_mode = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
        else if (strcmp(key, "rewind_minutes") == 0) cfg->rewind_minutes = atoi(val);
        else if (strcmp(key, "rewind_interval_frames") == 0) cfg->rewind_interval_frames = atoi(val);
        else if (strcmp(key, "rewind_speed") == 0) {
            int sp = atoi(val);
            if (sp >= 1 && sp <= 5) cfg->rewind_speed = sp;
        } else if (strcmp(key, "save_interval_sec") == 0) cfg->save_interval_sec = atoi(val);
        else if (strcmp(key, "resume_on_start") == 0) cfg->resume_on_start = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
        else if (strcmp(key, "persistent_rewind") == 0) cfg->persistent_rewind = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
    }

    fclose(fp);
    return true;
}
