#include "emulator.h"
#include "audio.h"
#include "discovery.h"
#include "hud.h"
#include "config.h"
#include "browser.h"
#include "companion.h"
#include "../../core/link_protocol.h"

#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <time.h>
#include <sys/time.h>
#include <netdb.h>
#include <poll.h>
#include <errno.h>

#include <mgba/internal/gba/input.h>

static const char* DEFAULT_GBA_DIR = "/home/vibecoder/Games/Console Games/GBA";

static volatile bool g_running = true;

static const uint8_t SPEED_STEPS[] = {
    GBA_SPEED_0_25X, GBA_SPEED_0_50X, GBA_SPEED_0_75X, 1, 2, 3, 4, 6, 8, GBA_SPEED_MAX
};
static const int SPEED_STEPS_COUNT = (int)(sizeof(SPEED_STEPS) / sizeof(SPEED_STEPS[0]));

static int speed_step_index(uint8_t mult, bool active) {
    if (!active) return 3; /* 1x */
    for (int i = 0; i < SPEED_STEPS_COUNT; i++) {
        if (SPEED_STEPS[i] == mult) return i;
    }
    return 4; /* 2x fallback */
}

static int gba_key_for_sdl_key(SDL_Keycode k, const GBAConfig* cfg) {
    if (k == cfg->key_a) return GBA_KEY_A;
    if (k == cfg->key_b) return GBA_KEY_B;
    if (k == cfg->key_l) return GBA_KEY_L;
    if (k == cfg->key_r) return GBA_KEY_R;
    if (k == cfg->key_start) return GBA_KEY_START;
    if (k == cfg->key_select) return GBA_KEY_SELECT;
    if (k == cfg->key_up) return GBA_KEY_UP;
    if (k == cfg->key_down) return GBA_KEY_DOWN;
    if (k == cfg->key_left) return GBA_KEY_LEFT;
    if (k == cfg->key_right) return GBA_KEY_RIGHT;
    return -1;
}

static SDL_Keycode* config_key_slot(GBAConfig* cfg, int idx) {
    switch (idx) {
        case 0: return &cfg->key_up;
        case 1: return &cfg->key_down;
        case 2: return &cfg->key_left;
        case 3: return &cfg->key_right;
        case 4: return &cfg->key_a;
        case 5: return &cfg->key_b;
        case 6: return &cfg->key_l;
        case 7: return &cfg->key_r;
        case 8: return &cfg->key_start;
        case 9: return &cfg->key_select;
        case 10: return &cfg->key_turbo_toggle;
        case 11: return &cfg->key_quicksave;
        case 12: return &cfg->key_quickload;
        case 13: return &cfg->key_hud;
        case 14: return &cfg->key_spam_mod;
        case 15: return &cfg->key_hold_spam;
        case 16: return &cfg->key_rewind_slower;
        case 17: return &cfg->key_rewind_faster;
        default: return NULL;
    }
}

static const char* rewind_speed_label(int sp) {
    static const char* const labels[] = { "0.5x", "1x", "2x", "4x", "8x" };
    int idx = sp - 1;
    if (idx < 0 || idx > 4) idx = 1;
    return labels[idx];
}

static bool is_spam_mod_held(const GBAConfig* cfg) {
    const Uint8* ks = SDL_GetKeyboardState(NULL);
    if (!ks || !cfg || cfg->key_spam_mod == SDLK_UNKNOWN) return false;
    return ks[SDL_GetScancodeFromKey(cfg->key_spam_mod)] != 0;
}

static bool is_hold_spam_active(const GBAConfig* cfg) {
    const Uint8* ks = SDL_GetKeyboardState(NULL);
    if (!ks || !cfg || cfg->key_hold_spam == SDLK_UNKNOWN) return false;
    return ks[SDL_GetScancodeFromKey(cfg->key_hold_spam)] != 0;
}

static void sync_hud_controls(GBAHUDState* hud, GBAConfig* cfg) {
    static const char* names[18] = {
        "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right",
        "Button A", "Button B", "Shoulder L", "Shoulder R",
        "Start", "Select", "Speed Toggle", "Quick Save", "Quick Load", "Overlay Toggle",
        "Spam Toggle", "Hold Spam", "Rewind Slower", "Rewind Faster"
    };
    for (int i = 0; i < 18; i++) {
        hud->control_names[i] = names[i];
        SDL_Keycode* ptr = config_key_slot(cfg, i);
        const char* kn = ptr ? SDL_GetKeyName(*ptr) : "";
        snprintf(hud->control_keys[i], sizeof(hud->control_keys[i]), "%s", (kn && kn[0]) ? kn : "Unbound");
    }
}

static bool is_client_locked(const GBAHUDState* hud) {
    return hud && hud->net_mode == GBA_NET_CONNECTED && hud->player_id != 0;
}

static void sigint_handler(int sig) {
    (void)sig;
    g_running = false;
}

static uint64_t get_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000ULL);
}

int main(int argc, char** argv) {
    char picked_rom[1024] = {0};
    char* dynamic_rom = NULL;
    const char* rom_path = NULL;

    /* Load user configuration from ~/.config/gba-crossplay/config.ini */
    GBAConfig config;
    gba_config_load_file(&config, gba_config_get_default_path());

    bool headless = false;
    bool is_multiplayer = false;
    bool is_host = false;
    char remote_ip[64] = "127.0.0.1";
    uint16_t port = GBA_LINK_DEFAULT_PORT;
    uint8_t turbo_mult = config.turbo_multiplier;

    /* Parse CLI options first */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--headless") == 0) {
            headless = true;
        } else if (strcmp(argv[i], "--host") == 0) {
            is_multiplayer = true;
            is_host = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                port = (uint16_t)atoi(argv[++i]);
            }
        } else if (strcmp(argv[i], "--join") == 0) {
            is_multiplayer = true;
            is_host = false;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                strncpy(remote_ip, argv[++i], sizeof(remote_ip) - 1);
            }
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                port = (uint16_t)atoi(argv[++i]);
            }
        } else if (strcmp(argv[i], "--turbo") == 0 && i + 1 < argc) {
            turbo_mult = (uint8_t)atoi(argv[++i]);
        } else if (argv[i][0] != '-' && !rom_path) {
            rom_path = argv[i];
        }
    }

    signal(SIGINT, sigint_handler);

    /* Initialize SDL early for Window & Renderer */
    SDL_Window* window = NULL;
    SDL_Renderer* renderer = NULL;
    SDL_Texture* texture = NULL;
    SDL_GameController* controller = NULL;

    if (!headless) {
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) < 0) {
            fprintf(stderr, "SDL Init failed: %s\n", SDL_GetError());
            return 1;
        }

        /* Use nearest-neighbor scaling & disable VSync so fast-forward (3x..MAX) is never capped at 60Hz */
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
        SDL_SetHint(SDL_HINT_RENDER_VSYNC, "0");
        setenv("vblank_mode", "0", 0);

        window = SDL_CreateWindow("LinkBoy [Arch Linux]",
                                  SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                  720, 480, SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_RESIZABLE);
        if (!window) {
            fprintf(stderr, "Window creation failed: %s\n", SDL_GetError());
            return 1;
        }

        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
        if (!renderer) {
            renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
        }

        /* Open first available gamepad */
        for (int i = 0; i < SDL_NumJoysticks(); i++) {
            if (SDL_IsGameController(i)) {
                controller = SDL_GameControllerOpen(i);
                if (controller) {
                    printf("[GBA-Crossplay] Gamepad connected: %s\n", SDL_GameControllerName(controller));
                    break;
                }
            }
        }
    }

    /* If no ROM path provided, open interactive Game Browser or File Picker */
    if (!rom_path) {
        if (!headless && renderer) {
            GBABrowser browser;
            if (gba_browser_scan(&browser, DEFAULT_GBA_DIR, renderer)) {
                dynamic_rom = gba_browser_run(&browser, window, renderer);
                gba_browser_free(&browser);
                if (!dynamic_rom) {
                    /* User exited browser with Escape */
                    if (controller) SDL_GameControllerClose(controller);
                    if (renderer) SDL_DestroyRenderer(renderer);
                    if (window) SDL_DestroyWindow(window);
                    SDL_Quit();
                    return 0;
                }
                rom_path = dynamic_rom;
            }
        }

        /* Fallback if browser didn't return a path */
        if (!rom_path) {
            char cmd[1024];
            snprintf(cmd, sizeof(cmd),
                     "GTK_THEME=catppuccin-mocha-teal-standard+default ADW_DEBUG_COLOR_SCHEME=prefer-dark zenity --file-selection --filename='%s/' --title='Select GBA ROM' --file-filter='GBA ROMs (*.gba *.bin)|*.gba *.bin' --file-filter='All Files|*' 2>/dev/null",
                     DEFAULT_GBA_DIR);

            FILE* fp = popen(cmd, "r");
            if (fp) {
                if (fgets(picked_rom, sizeof(picked_rom), fp)) {
                    size_t len = strlen(picked_rom);
                    if (len > 0 && picked_rom[len - 1] == '\n') {
                        picked_rom[len - 1] = '\0';
                    }
                }
                pclose(fp);
            }

            if (picked_rom[0] != '\0') {
                rom_path = picked_rom;
            } else {
                printf("No ROM selected. Exiting.\n");
                if (!headless) {
                    if (controller) SDL_GameControllerClose(controller);
                    if (renderer) SDL_DestroyRenderer(renderer);
                    if (window) SDL_DestroyWindow(window);
                    SDL_Quit();
                }
                return 0;
            }
        }
    }

    /* Initial Socket Setup (if CLI specified --host or --join) */
    int socket_fd = -1;
    int listen_fd = -1;
    uint8_t player_id = is_host ? 0 : 1;

    if (is_multiplayer) {
        if (is_host) {
            listen_fd = socket(AF_INET, SOCK_STREAM, 0);
            if (listen_fd >= 0) {
                int reuse = 1;
                setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

                struct sockaddr_in addr;
                memset(&addr, 0, sizeof(addr));
                addr.sin_family = AF_INET;
                addr.sin_port = htons(port);
                addr.sin_addr.s_addr = htonl(INADDR_ANY);

                if (bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
                    listen(listen_fd, 1);
                    int flags = fcntl(listen_fd, F_GETFL, 0);
                    fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);
                    printf("[GBA-Crossplay] Hosting on port %d... Beacon active.\n", port);
                    gba_discovery_start_beacon("GBA Game", port);
                }
            }
        } else {
            printf("[GBA-Crossplay] Connecting to %s:%d...\n", remote_ip, port);
            socket_fd = socket(AF_INET, SOCK_STREAM, 0);
            if (socket_fd >= 0) {
                int one = 1;
                setsockopt(socket_fd, IPPROTO_TCP, TCP_NODELAY, (char*)&one, sizeof(one));

                struct sockaddr_in addr;
                memset(&addr, 0, sizeof(addr));
                addr.sin_family = AF_INET;
                addr.sin_port = htons(port);
                inet_pton(AF_INET, remote_ip, &addr.sin_addr);

                if (connect(socket_fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
                    printf("[GBA-Crossplay] Connected to host successfully!\n");
                } else {
                    printf("[GBA-Crossplay] Host unreachable, continuing in single-player...\n");
                    close(socket_fd);
                    socket_fd = -1;
                    is_multiplayer = false;
                }
            }
        }
    }

    /* Initialize Emulator Texture & Audio */
    if (!headless) {
        texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_XBGR8888,
                                    SDL_TEXTUREACCESS_STREAMING,
                                    GBA_VIDEO_WIDTH, GBA_VIDEO_HEIGHT);
        gba_audio_init(32768, 2);
    }

    /* Initialize Emulator Core */
    GBAEmulator* emu = gba_emulator_create(rom_path, player_id, socket_fd);
    if (!emu) {
        fprintf(stderr, "Failed to initialize GBA core for %s.\n", rom_path);
        if (dynamic_rom) free(dynamic_rom);
        if (!headless) {
            if (texture) SDL_DestroyTexture(texture);
            if (renderer) SDL_DestroyRenderer(renderer);
            if (window) SDL_DestroyWindow(window);
            SDL_Quit();
        }
        return 1;
    }

    GBATurboCoordinator* turbo = gba_emulator_get_turbo(emu);
    if (turbo && turbo_mult > 1) {
        turbo->multiplier = turbo_mult;
    }

    GBACompanion companion;
    gba_companion_init(&companion);

    GBAHUDState hud;
    gba_hud_init(&hud);
    hud.rewind_minutes = config.rewind_minutes;
    hud.rewind_interval_frames = config.rewind_interval_frames;
    hud.rewind_speed = config.rewind_speed;
    hud.save_interval_sec = config.save_interval_sec;
    hud.resume_on_start = config.resume_on_start;
    hud.persistent_rewind = config.persistent_rewind;
    sync_hud_controls(&hud, &config);
    gba_emulator_configure_rewind(emu, config.rewind_minutes, config.rewind_interval_frames);
    gba_emulator_set_persistence(emu, config.resume_on_start, config.persistent_rewind);
    if (!is_multiplayer) {
        if (config.resume_on_start && gba_emulator_load_resume_state(emu)) {
            gba_hud_show_toast(&hud, "[RESUMED LAST SESSION]", (SDL_Color){ 166, 227, 161, 255 }, 1800);
        }
        if (config.persistent_rewind) {
            gba_emulator_load_rewind_buffer(emu);
        }
    }
    bool prev_menu_open = false;

    if (is_multiplayer) {
        if (is_host) {
            hud.net_mode = GBA_NET_HOSTING;
            hud.connected = false;
        } else {
            hud.net_mode = (socket_fd >= 0) ? GBA_NET_CONNECTED : GBA_NET_SINGLE_PLAYER;
            hud.connected = (socket_fd >= 0);
        }
    } else {
        hud.net_mode = GBA_NET_SINGLE_PLAYER;
        hud.connected = false;
    }

    hud.player_id = player_id;
    hud.total_players = 2;
    snprintf(hud.remote_ip, sizeof(hud.remote_ip), "%s", remote_ip);
    hud.turbo_multiplier = turbo_mult;

    uint32_t keys = 0;
    int dpad_stack[4] = {0};
    int dpad_stack_len = 0;
    bool turbo_hold = false;
    bool turbo_toggle = false;
    bool rewind_hold = false;
    uint32_t rewind_tick = 0;
    uint64_t last_autosave_us = get_time_us();
    bool spam_a_active = false;
    bool spam_b_active = false;
    uint32_t spam_keys_mask = 0;

    uint64_t last_frame_time = get_time_us();
    uint64_t fps_timer = last_frame_time;
    int frame_count = 0;

    printf("[GBA-Crossplay] Running game: %s (Mode: %s)\n",
           gba_emulator_get_title(emu),
           (hud.net_mode == GBA_NET_SINGLE_PLAYER) ? "Single Player" : "Multiplayer");

    while (g_running) {
        /* Check incoming connection for host (supports Midgame Connection like MyBoy!) */
        if (hud.net_mode == GBA_NET_HOSTING && socket_fd < 0 && listen_fd >= 0) {
            struct sockaddr_in client_addr;
            socklen_t client_len = sizeof(client_addr);
            int new_fd = accept(listen_fd, (struct sockaddr*)&client_addr, &client_len);
            if (new_fd >= 0) {
                socket_fd = new_fd;
                int one = 1;
                setsockopt(socket_fd, IPPROTO_TCP, TCP_NODELAY, (char*)&one, sizeof(one));

                char client_ip[64];
                inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip));
                printf("[GBA-Crossplay] Midgame peer connected from %s!\n", client_ip);
                snprintf(hud.remote_ip, sizeof(hud.remote_ip), "%s", client_ip);
                hud.net_mode = GBA_NET_CONNECTED;
                hud.connected = true;
                gba_emulator_set_network(emu, socket_fd, 0);
                if (hud.menu_open) {
                    gba_emulator_set_paused(emu, true);
                }
                gba_hud_show_toast(&hud, "[PEER CONNECTED - LINK ACTIVE!]", (SDL_Color){ 166, 227, 161, 255 }, 2500);
            }
        }

        /* Keep HUD and local socket state in sync when the core drops a link
           (peer disconnect, EOF, or send/recv error). */
        if (socket_fd >= 0 && gba_emulator_get_socket(emu) < 0) {
            socket_fd = -1;
            hud.connected = false;
            if (hud.player_id == 0 && listen_fd >= 0) {
                hud.net_mode = GBA_NET_HOSTING;
                gba_hud_show_toast(&hud, "[PEER DISCONNECTED - WAITING FOR PEER]", (SDL_Color){ 249, 226, 175, 255 }, 2200);
            } else {
                hud.net_mode = GBA_NET_SINGLE_PLAYER;
                hud.player_id = 0;
                gba_hud_show_toast(&hud, "[LINK LOST - SINGLE PLAYER]", (SDL_Color){ 243, 139, 168, 255 }, 2200);
            }
        }

        if (!headless) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT) {
                    g_running = false;
                } else if (ev.type == SDL_WINDOWEVENT) {
                    if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST || ev.window.event == SDL_WINDOWEVENT_MINIMIZED) {
                        gba_audio_set_muted(true);
                    } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED || ev.window.event == SDL_WINDOWEVENT_RESTORED) {
                        gba_audio_set_muted(false);
                    }
                }

                /* ========================================================
                 *  MENU NAVIGATION (When Pause Menu is Active)
                 * ======================================================== */
                else if (hud.menu_open) {
                    if (ev.type == SDL_KEYDOWN) {
                        SDL_Keycode k = ev.key.keysym.sym;
                        if (hud.controls_open) {
                            if (hud.controls_waiting_key) {
                                if (k == SDLK_ESCAPE) {
                                    hud.controls_waiting_key = false;
                                } else {
                                    SDL_Keycode* slot = config_key_slot(&config, hud.controls_selected);
                                    if (slot) *slot = k;
                                    gba_config_save_file(&config, gba_config_get_default_path());
                                    sync_hud_controls(&hud, &config);
                                    hud.controls_waiting_key = false;
                                }
                            } else {
                                if (k == SDLK_ESCAPE) {
                                    hud.controls_open = false;
                                } else if (k == SDLK_UP || k == SDLK_w) {
                                    hud.controls_selected = (hud.controls_selected - 1 + 18) % 18;
                                } else if (k == SDLK_DOWN || k == SDLK_s) {
                                    hud.controls_selected = (hud.controls_selected + 1) % 18;
                                } else if (k == SDLK_RETURN || k == SDLK_SPACE) {
                                    hud.controls_waiting_key = true;
                                }
                            }
                            continue;
                        }
                        if (k == SDLK_ESCAPE) {
                            hud.menu_open = false;
                        } else if (k == SDLK_UP || k == SDLK_w) {
                            hud.menu_selected = (hud.menu_selected - 1 + MENU_COUNT) % MENU_COUNT;
                        } else if (k == SDLK_DOWN || k == SDLK_s) {
                            hud.menu_selected = (hud.menu_selected + 1) % MENU_COUNT;
                        } else if (k == SDLK_LEFT || k == SDLK_a) {
                            if (hud.menu_selected == MENU_MULTIPLAYER && hud.net_mode == GBA_NET_SINGLE_PLAYER) {
                                hud.mp_action_mode = (hud.mp_action_mode == 0) ? 1 : 0;
                            } else if (hud.menu_selected == MENU_TURBO_SPEED) {
                                if (!is_client_locked(&hud)) {
                                    int idx = speed_step_index(hud.turbo_multiplier, gba_turbo_is_active(turbo));
                                    idx = (idx - 1 + SPEED_STEPS_COUNT) % SPEED_STEPS_COUNT;
                                    uint8_t next_speed = SPEED_STEPS[idx];
                                    if (next_speed == 1) {
                                        turbo_toggle = false;
                                        turbo_hold = false;
                                        hud.turbo_is_toggle = false;
                                        gba_turbo_set_local(turbo, false);
                                    } else {
                                        hud.turbo_multiplier = next_speed;
                                        turbo_toggle = true;
                                        hud.turbo_is_toggle = true;
                                        if (turbo) gba_turbo_set_multiplier(turbo, next_speed);
                                        gba_turbo_set_local(turbo, true);
                                    }
                                }
                            } else if (hud.menu_selected == MENU_REWIND_LEN) {
                                static const int mins[] = {0, 2, 5, 10, 15, 30};
                                int idx = 3;
                                for (int i = 0; i < 6; i++) if (mins[i] == config.rewind_minutes) idx = i;
                                idx = (idx + 5) % 6;
                                config.rewind_minutes = mins[idx];
                                hud.rewind_minutes = config.rewind_minutes;
                                gba_emulator_configure_rewind(emu, config.rewind_minutes, config.rewind_interval_frames);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_REWIND_STEP) {
                                static const int steps[] = {5, 10, 15, 30, 60};
                                int idx = 1;
                                for (int i = 0; i < 5; i++) if (steps[i] == config.rewind_interval_frames) idx = i;
                                idx = (idx + 4) % 5;
                                config.rewind_interval_frames = steps[idx];
                                hud.rewind_interval_frames = config.rewind_interval_frames;
                                gba_emulator_configure_rewind(emu, config.rewind_minutes, config.rewind_interval_frames);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_REWIND_SPEED) {
                                config.rewind_speed = (config.rewind_speed > 1) ? config.rewind_speed - 1 : 5;
                                hud.rewind_speed = config.rewind_speed;
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_SAVE_INTERVAL) {
                                static const int sints[] = {0, 5, 10, 30, 60};
                                int idx = 1;
                                for (int i = 0; i < 5; i++) if (sints[i] == config.save_interval_sec) idx = i;
                                idx = (idx + 4) % 5;
                                config.save_interval_sec = sints[idx];
                                hud.save_interval_sec = config.save_interval_sec;
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_RESUME_ON_START) {
                                config.resume_on_start = !config.resume_on_start;
                                hud.resume_on_start = config.resume_on_start;
                                gba_emulator_set_persistence(emu, config.resume_on_start, config.persistent_rewind);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_PERSISTENT_REWIND) {
                                config.persistent_rewind = !config.persistent_rewind;
                                hud.persistent_rewind = config.persistent_rewind;
                                gba_emulator_set_persistence(emu, config.resume_on_start, config.persistent_rewind);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            }
                        } else if (k == SDLK_RIGHT || k == SDLK_d) {
                            if (hud.menu_selected == MENU_MULTIPLAYER && hud.net_mode == GBA_NET_SINGLE_PLAYER) {
                                hud.mp_action_mode = (hud.mp_action_mode == 0) ? 1 : 0;
                            } else if (hud.menu_selected == MENU_TURBO_SPEED) {
                                if (!is_client_locked(&hud)) {
                                    int idx = speed_step_index(hud.turbo_multiplier, gba_turbo_is_active(turbo));
                                    idx = (idx + 1) % SPEED_STEPS_COUNT;
                                    uint8_t next_speed = SPEED_STEPS[idx];
                                    if (next_speed == 1) {
                                        turbo_toggle = false;
                                        turbo_hold = false;
                                        hud.turbo_is_toggle = false;
                                        gba_turbo_set_local(turbo, false);
                                    } else {
                                        hud.turbo_multiplier = next_speed;
                                        turbo_toggle = true;
                                        hud.turbo_is_toggle = true;
                                        if (turbo) gba_turbo_set_multiplier(turbo, next_speed);
                                        gba_turbo_set_local(turbo, true);
                                    }
                                }
                            } else if (hud.menu_selected == MENU_REWIND_LEN) {
                                static const int mins[] = {0, 2, 5, 10, 15, 30};
                                int idx = 3;
                                for (int i = 0; i < 6; i++) if (mins[i] == config.rewind_minutes) idx = i;
                                idx = (idx + 1) % 6;
                                config.rewind_minutes = mins[idx];
                                hud.rewind_minutes = config.rewind_minutes;
                                gba_emulator_configure_rewind(emu, config.rewind_minutes, config.rewind_interval_frames);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_REWIND_STEP) {
                                static const int steps[] = {5, 10, 15, 30, 60};
                                int idx = 1;
                                for (int i = 0; i < 5; i++) if (steps[i] == config.rewind_interval_frames) idx = i;
                                idx = (idx + 1) % 5;
                                config.rewind_interval_frames = steps[idx];
                                hud.rewind_interval_frames = config.rewind_interval_frames;
                                gba_emulator_configure_rewind(emu, config.rewind_minutes, config.rewind_interval_frames);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_REWIND_SPEED) {
                                config.rewind_speed = (config.rewind_speed < 5) ? config.rewind_speed + 1 : 1;
                                hud.rewind_speed = config.rewind_speed;
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_SAVE_INTERVAL) {
                                static const int sints[] = {0, 5, 10, 30, 60};
                                int idx = 1;
                                for (int i = 0; i < 5; i++) if (sints[i] == config.save_interval_sec) idx = i;
                                idx = (idx + 1) % 5;
                                config.save_interval_sec = sints[idx];
                                hud.save_interval_sec = config.save_interval_sec;
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_RESUME_ON_START) {
                                config.resume_on_start = !config.resume_on_start;
                                hud.resume_on_start = config.resume_on_start;
                                gba_emulator_set_persistence(emu, config.resume_on_start, config.persistent_rewind);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_PERSISTENT_REWIND) {
                                config.persistent_rewind = !config.persistent_rewind;
                                hud.persistent_rewind = config.persistent_rewind;
                                gba_emulator_set_persistence(emu, config.resume_on_start, config.persistent_rewind);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            }
                        } else if (k == SDLK_RETURN || k == SDLK_SPACE) {
                            if (hud.menu_selected == MENU_RESUME) {
                                hud.menu_open = false;
                            } else if (hud.menu_selected == MENU_MULTIPLAYER) {
                                if (hud.net_mode == GBA_NET_SINGLE_PLAYER) {
                                    if (hud.mp_action_mode == 0) {
                                        /* MIDGAME HOST: Start listening on port 8765 */
                                        listen_fd = socket(AF_INET, SOCK_STREAM, 0);
                                        if (listen_fd >= 0) {
                                            int reuse = 1;
                                            setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
                                            struct sockaddr_in addr;
                                            memset(&addr, 0, sizeof(addr));
                                            addr.sin_family = AF_INET;
                                            addr.sin_port = htons(port);
                                            addr.sin_addr.s_addr = htonl(INADDR_ANY);
                                            if (bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
                                                listen(listen_fd, 1);
                                                int flags = fcntl(listen_fd, F_GETFL, 0);
                                                fcntl(listen_fd, F_SETFL, flags | O_NONBLOCK);
                                                gba_discovery_start_beacon(gba_emulator_get_title(emu), port);
                                                hud.net_mode = GBA_NET_HOSTING;
                                                hud.player_id = 0;
                                                gba_emulator_set_network(emu, -1, 0);
                                                gba_hud_show_toast(&hud, "[HOSTING ACTIVE - READY FOR PEER]", (SDL_Color){249, 226, 175, 255}, 2500);
                                            }
                                        }
                                        hud.menu_open = false;
                                    } else {
                                        /* MIDGAME JOIN: Auto-discover LAN hosts first, fallback to Manual IP */
                                        char target_ip[64] = "";
                                        uint16_t target_port = port;
                                        GBADiscoveredHost found[8];
                                        int n_hosts = gba_discovery_scan(found, 8, 1200);
                                        if (n_hosts > 0) {
                                            char cmd[2048] = "GTK_THEME=catppuccin-mocha-teal-standard+default ADW_DEBUG_COLOR_SCHEME=prefer-dark zenity --list --title='Link Remote (My Boy! Mode)' --text='Select Nearby Host:' --column='Target' --column='Host' --column='Game' ";
                                            for (int h = 0; h < n_hosts; h++) {
                                                char entry[256];
                                                snprintf(entry, sizeof(entry), "'%s:%u' '%s' '%s' ",
                                                         found[h].ip, found[h].port, found[h].hostname, found[h].game_title);
                                                strncat(cmd, entry, sizeof(cmd) - strlen(cmd) - 1);
                                            }
                                            strncat(cmd, "'MANUAL' 'Manual IP...' 'Enter IP address' 2>/dev/null", sizeof(cmd) - strlen(cmd) - 1);
                                            FILE* lp = popen(cmd, "r");
                                            if (lp) {
                                                char choice[128] = "";
                                                if (fgets(choice, sizeof(choice), lp)) {
                                                    size_t len = strlen(choice);
                                                    if (len > 0 && choice[len - 1] == '\n') choice[len - 1] = '\0';
                                                    if (strcmp(choice, "MANUAL") != 0 && choice[0] != '\0') {
                                                        char* colon = strchr(choice, ':');
                                                        if (colon) {
                                                            *colon = '\0';
                                                            target_port = (uint16_t)atoi(colon + 1);
                                                        }
                                                        snprintf(target_ip, sizeof(target_ip), "%s", choice);
                                                    }
                                                }
                                                pclose(lp);
                                            }
                                        }
                                        if (target_ip[0] == '\0') {
                                            snprintf(target_ip, sizeof(target_ip), "192.168.1.");
                                            FILE* p = popen("GTK_THEME=catppuccin-mocha-teal-standard+default ADW_DEBUG_COLOR_SCHEME=prefer-dark zenity --entry --title='Join Multiplayer' --text='Enter Host IP Address:' --entry-text='192.168.1.' 2>/dev/null", "r");
                                            if (p) {
                                                if (fgets(target_ip, sizeof(target_ip), p)) {
                                                    size_t len = strlen(target_ip);
                                                    if (len > 0 && target_ip[len - 1] == '\n') target_ip[len - 1] = '\0';
                                                } else {
                                                    target_ip[0] = '\0';
                                                }
                                                pclose(p);
                                            }
                                        }
                                        if (target_ip[0] != '\0' && strcmp(target_ip, "192.168.1.") != 0) {
                                            char port_str[16];
                                            snprintf(port_str, sizeof(port_str), "%u", target_port);
                                            struct addrinfo hints, *res = NULL;
                                            memset(&hints, 0, sizeof(hints));
                                            hints.ai_family = AF_INET;
                                            hints.ai_socktype = SOCK_STREAM;
                                            int sfd = -1;
                                            if (getaddrinfo(target_ip, port_str, &hints, &res) == 0 && res) {
                                                sfd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
                                                if (sfd >= 0) {
                                                    int fl = fcntl(sfd, F_GETFL, 0);
                                                    if (fl >= 0) fcntl(sfd, F_SETFL, fl | O_NONBLOCK);
                                                    int cr = connect(sfd, res->ai_addr, res->ai_addrlen);
                                                    bool conn_ok = (cr == 0);
                                                    if (!conn_ok && errno == EINPROGRESS) {
                                                        struct pollfd pfd = { .fd = sfd, .events = POLLOUT, .revents = 0 };
                                                        if (poll(&pfd, 1, 2500) > 0) {
                                                            int soerr = 0;
                                                            socklen_t slen = sizeof(soerr);
                                                            if (getsockopt(sfd, SOL_SOCKET, SO_ERROR, &soerr, &slen) == 0 && soerr == 0) {
                                                                conn_ok = true;
                                                            }
                                                        }
                                                    }
                                                    if (conn_ok) {
                                                        socket_fd = sfd;
                                                        hud.net_mode = GBA_NET_CONNECTED;
                                                        hud.connected = true;
                                                        hud.player_id = 1;
                                                        snprintf(hud.remote_ip, sizeof(hud.remote_ip), "%s", target_ip);
                                                        gba_emulator_set_network(emu, socket_fd, 1);
                                                        gba_hud_show_toast(&hud, "[CONNECTED TO HOST - LINK ACTIVE!]", (SDL_Color){166, 227, 161, 255}, 2500);
                                                    } else {
                                                        close(sfd);
                                                        gba_hud_show_toast(&hud, "[FAILED TO CONNECT]", (SDL_Color){243, 139, 168, 255}, 2500);
                                                    }
                                                }
                                                freeaddrinfo(res);
                                            }
                                        }
                                        hud.menu_open = false;
                                    }
                                } else {
                                    /* MIDGAME DISCONNECT */
                                    gba_discovery_stop_beacon();
                                    if (listen_fd >= 0) { close(listen_fd); listen_fd = -1; }
                                    gba_emulator_disconnect_network(emu);
                                    socket_fd = -1;
                                    hud.net_mode = GBA_NET_SINGLE_PLAYER;
                                    hud.connected = false;
                                    hud.player_id = 0;
                                    gba_hud_show_toast(&hud, "[RETURNED TO SINGLE PLAYER]", (SDL_Color){137, 180, 250, 255}, 2500);
                                    hud.menu_open = false;
                                }
                            } else if (hud.menu_selected == MENU_TURBO_SPEED) {
                                if (is_client_locked(&hud)) {
                                    gba_hud_show_toast(&hud, "[HOST ONLY IN LINK MODE]", (SDL_Color){243,139,168,255}, 2000);
                                } else {
                                    int idx = speed_step_index(hud.turbo_multiplier, gba_turbo_is_active(turbo));
                                    idx = (idx + 1) % SPEED_STEPS_COUNT;
                                    uint8_t next_speed = SPEED_STEPS[idx];
                                    if (next_speed == 1) {
                                        turbo_toggle = false;
                                        turbo_hold = false;
                                        hud.turbo_is_toggle = false;
                                        gba_turbo_set_local(turbo, false);
                                    } else {
                                        hud.turbo_multiplier = next_speed;
                                        turbo_toggle = true;
                                        hud.turbo_is_toggle = true;
                                        if (turbo) gba_turbo_set_multiplier(turbo, next_speed);
                                        gba_turbo_set_local(turbo, true);
                                    }
                                }
                            } else if (hud.menu_selected == MENU_RESUME_ON_START) {
                                config.resume_on_start = !config.resume_on_start;
                                hud.resume_on_start = config.resume_on_start;
                                gba_emulator_set_persistence(emu, config.resume_on_start, config.persistent_rewind);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_PERSISTENT_REWIND) {
                                config.persistent_rewind = !config.persistent_rewind;
                                hud.persistent_rewind = config.persistent_rewind;
                                gba_emulator_set_persistence(emu, config.resume_on_start, config.persistent_rewind);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_CONTROLS) {
                                sync_hud_controls(&hud, &config);
                                hud.controls_open = true;
                                hud.controls_waiting_key = false;
                            } else if (hud.menu_selected == MENU_QUIT) {
                                g_running = false;
                            }
                        }
                    } else if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                        SDL_GameControllerButton b = ev.cbutton.button;
                        if (b == SDL_CONTROLLER_BUTTON_B || b == SDL_CONTROLLER_BUTTON_START) {
                            hud.menu_open = false;
                        } else if (b == SDL_CONTROLLER_BUTTON_DPAD_UP) {
                            hud.menu_selected = (hud.menu_selected - 1 + MENU_COUNT) % MENU_COUNT;
                        } else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) {
                            hud.menu_selected = (hud.menu_selected + 1) % MENU_COUNT;
                        } else if (b == SDL_CONTROLLER_BUTTON_A) {
                            if (hud.menu_selected == MENU_RESUME) {
                                hud.menu_open = false;
                            } else if (hud.menu_selected == MENU_RESUME_ON_START) {
                                config.resume_on_start = !config.resume_on_start;
                                hud.resume_on_start = config.resume_on_start;
                                gba_emulator_set_persistence(emu, config.resume_on_start, config.persistent_rewind);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_PERSISTENT_REWIND) {
                                config.persistent_rewind = !config.persistent_rewind;
                                hud.persistent_rewind = config.persistent_rewind;
                                gba_emulator_set_persistence(emu, config.resume_on_start, config.persistent_rewind);
                                gba_config_save_file(&config, gba_config_get_default_path());
                            } else if (hud.menu_selected == MENU_CONTROLS) {
                                sync_hud_controls(&hud, &config);
                                hud.controls_open = true;
                                hud.controls_waiting_key = false;
                            } else if (hud.menu_selected == MENU_QUIT) {
                                g_running = false;
                            }
                        }
                    }
                }

                /* ========================================================
                 *  GAMEPLAY CONTROLS & DIRECT SHORTCUTS
                 * ======================================================== */
                else if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
                    bool down = (ev.type == SDL_KEYDOWN);
                    SDL_Keycode k = ev.key.keysym.sym;

                    /* Ctrl+R: Reset to start screen & reload .sav from disk */
                    if (down && k == SDLK_r && (ev.key.keysym.mod & KMOD_CTRL)) {
                        gba_emulator_reset_reload_save(emu);
                        last_autosave_us = get_time_us();
                        gba_hud_show_toast(&hud, "[RESET & RELOADED .SAV]", (SDL_Color){ 148, 226, 213, 255 }, 1800);
                    }
                    /* Ctrl+Z: Undo last quick-load or quick-save */
                    else if (down && k == SDLK_z && (ev.key.keysym.mod & KMOD_CTRL)) {
                        if (is_client_locked(&hud)) {
                            gba_hud_show_toast(&hud, "[UNDO: HOST ONLY IN LINK MODE]", (SDL_Color){ 243, 139, 168, 255 }, 1800);
                        } else {
                            int res = gba_emulator_undo_last_state_op(emu);
                            if (res == 1) {
                                gba_hud_show_toast(&hud, "[UNDID LOAD]", (SDL_Color){ 166, 227, 161, 255 }, 1600);
                            } else if (res == 2) {
                                gba_hud_show_toast(&hud, "[UNDID SAVE]", (SDL_Color){ 249, 226, 175, 255 }, 1600);
                            } else {
                                gba_hud_show_toast(&hud, "[NOTHING TO UNDO]", (SDL_Color){ 166, 173, 200, 255 }, 1200);
                            }
                        }
                    }
                    /* Ctrl+1..9: Multiplayer Save State (Host only, dedicated MP slots) */
                    else if (down && (ev.key.keysym.mod & KMOD_CTRL) && k >= SDLK_1 && k <= SDLK_9) {
                        if (hud.net_mode != GBA_NET_CONNECTED || hud.player_id != 0) {
                            gba_hud_show_toast(&hud, "[MP SAVE: HOST ONLY IN LINK MODE]", (SDL_Color){ 243, 139, 168, 255 }, 2000);
                        } else {
                            int slot = k - SDLK_1 + 1;
                            bool ok = gba_emulator_save_multiplayer_state(emu, slot);
                            char msg[64];
                            if (ok) {
                                snprintf(msg, sizeof(msg), "[MP Save slot %d synced]", slot);
                                gba_hud_show_toast(&hud, msg, (SDL_Color){ 166, 227, 161, 255 }, 2000);
                            } else {
                                snprintf(msg, sizeof(msg), "[MP Save slot %d failed]", slot);
                                gba_hud_show_toast(&hud, msg, (SDL_Color){ 243, 139, 168, 255 }, 2000);
                            }
                        }
                    }
                    /* Ctrl+F1..F9: Multiplayer Load State (Host only, dedicated MP slots) */
                    else if (down && (ev.key.keysym.mod & KMOD_CTRL) && k >= SDLK_F1 && k <= SDLK_F9) {
                        if (hud.net_mode != GBA_NET_CONNECTED || hud.player_id != 0) {
                            gba_hud_show_toast(&hud, "[MP LOAD: HOST ONLY IN LINK MODE]", (SDL_Color){ 243, 139, 168, 255 }, 2000);
                        } else {
                            int slot = k - SDLK_F1 + 1;
                            bool ok = gba_emulator_load_multiplayer_state(emu, slot);
                            char msg[64];
                            if (ok) {
                                snprintf(msg, sizeof(msg), "[MP Load slot %d synced]", slot);
                                gba_hud_show_toast(&hud, msg, (SDL_Color){ 148, 226, 213, 255 }, 2000);
                            } else {
                                snprintf(msg, sizeof(msg), "[MP Slot %d empty]", slot);
                                gba_hud_show_toast(&hud, msg, (SDL_Color){ 243, 139, 168, 255 }, 2000);
                            }
                        }
                    }
                    /* 1-9 & Q: Save State (Host or Single Player only; auto-synced when linked) */
                    else if (down && ((k >= SDLK_1 && k <= SDLK_9 && !(ev.key.keysym.mod & KMOD_CTRL)) || k == config.key_quicksave)) {
                        if (is_client_locked(&hud)) {
                            gba_hud_show_toast(&hud, "[SAVE: HOST ONLY IN LINK MODE]", (SDL_Color){ 243, 139, 168, 255 }, 2000);
                        } else {
                            int slot = (k == config.key_quicksave) ? 1 : (k - SDLK_1 + 1);
                            bool ok = gba_emulator_save_state(emu, slot);
                            char msg[64];
                            if (ok) {
                                snprintf(msg, sizeof(msg), hud.net_mode == GBA_NET_CONNECTED ? "[Save slot %d synced]" : "[Save slot %d]", slot);
                                gba_hud_show_toast(&hud, msg, (SDL_Color){ 166, 227, 161, 255 }, 2000);
                            } else {
                                snprintf(msg, sizeof(msg), "[Save slot %d failed]", slot);
                                gba_hud_show_toast(&hud, msg, (SDL_Color){ 243, 139, 168, 255 }, 2000);
                            }
                        }
                    }
                    /* F1-F9 & E: Load State (Host or Single Player only; auto-synced when linked) */
                    else if (down && ((k >= SDLK_F1 && k <= SDLK_F9 && !(ev.key.keysym.mod & KMOD_CTRL)) || k == config.key_quickload)) {
                        if (is_client_locked(&hud)) {
                            gba_hud_show_toast(&hud, "[LOAD: HOST ONLY IN LINK MODE]", (SDL_Color){ 243, 139, 168, 255 }, 2000);
                        } else {
                            int slot = (k == config.key_quickload) ? 1 : (k - SDLK_F1 + 1);
                            bool ok = gba_emulator_load_state(emu, slot);
                            char msg[64];
                            if (ok) {
                                snprintf(msg, sizeof(msg), hud.net_mode == GBA_NET_CONNECTED ? "[Load slot %d synced]" : "[Load slot %d]", slot);
                                gba_hud_show_toast(&hud, msg, (SDL_Color){ 148, 226, 213, 255 }, 2000);
                            } else {
                                snprintf(msg, sizeof(msg), "[Slot %d empty]", slot);
                                gba_hud_show_toast(&hud, msg, (SDL_Color){ 243, 139, 168, 255 }, 2000);
                            }
                        }
                    }
                    /* Standard Controls + Shift+Button Spam Toggle */
                    int gba_bit = gba_key_for_sdl_key(k, &config);
                    if (gba_bit >= 0) {
                        if (down) {
                            if (ev.key.repeat == 0) {
                                if (is_spam_mod_held(&config)) {
                                    spam_keys_mask ^= (1u << gba_bit);
                                } else {
                                    spam_keys_mask &= ~(1u << gba_bit);
                                    keys |= (1u << gba_bit);
                                    if (gba_bit == GBA_KEY_UP || gba_bit == GBA_KEY_DOWN ||
                                        gba_bit == GBA_KEY_LEFT || gba_bit == GBA_KEY_RIGHT) {
                                        int new_len = 0;
                                        for (int i = 0; i < dpad_stack_len; i++) {
                                            if (dpad_stack[i] != gba_bit) dpad_stack[new_len++] = dpad_stack[i];
                                        }
                                        if (new_len < 4) dpad_stack[new_len++] = gba_bit;
                                        dpad_stack_len = new_len;
                                    }
                                }
                            }
                        } else {
                            keys &= ~(1u << gba_bit);
                            if (gba_bit == GBA_KEY_UP || gba_bit == GBA_KEY_DOWN ||
                                gba_bit == GBA_KEY_LEFT || gba_bit == GBA_KEY_RIGHT) {
                                int new_len = 0;
                                for (int i = 0; i < dpad_stack_len; i++) {
                                    if (dpad_stack[i] != gba_bit) dpad_stack[new_len++] = dpad_stack[i];
                                }
                                dpad_stack_len = new_len;
                            }
                        }
                    } else if (k == config.key_turbo_hold) {
                        if (config.key_turbo_hold != SDLK_UNKNOWN) {
                            if (is_client_locked(&hud)) {
                                if (down) gba_hud_show_toast(&hud, "[TURBO: HOST ONLY IN LINK MODE]", (SDL_Color){ 243, 139, 168, 255 }, 1800);
                            } else {
                                turbo_hold = down;
                                gba_turbo_set_local(turbo, turbo_hold || turbo_toggle);
                            }
                        }
                    } else if (k == SDLK_BACKQUOTE) {
                        if (hud.net_mode == GBA_NET_CONNECTED) {
                            if (down) gba_hud_show_toast(&hud, "[REWIND: SINGLE PLAYER ONLY]", (SDL_Color){ 243, 139, 168, 255 }, 1600);
                            rewind_hold = false;
                        } else {
                            rewind_hold = down;
                        }
                    } else if (k == config.key_turbo_toggle && down) {
                        if (is_client_locked(&hud)) {
                            gba_hud_show_toast(&hud, "[SPEED: HOST ONLY IN LINK MODE]", (SDL_Color){ 243, 139, 168, 255 }, 1800);
                        } else {
                            turbo_toggle = !turbo_toggle;
                            hud.turbo_is_toggle = turbo_toggle;
                            if (turbo_toggle && hud.turbo_multiplier == 1) hud.turbo_multiplier = 2;
                            if (turbo) gba_turbo_set_multiplier(turbo, hud.turbo_multiplier);
                            gba_turbo_set_local(turbo, turbo_hold || turbo_toggle);
                        }
                    } else if ((k == SDLK_PAGEUP || k == SDLK_PAGEDOWN) && down) {
                        if (is_client_locked(&hud)) {
                            gba_hud_show_toast(&hud, "[SPEED: HOST ONLY IN LINK MODE]", (SDL_Color){ 243, 139, 168, 255 }, 1800);
                        } else {
                            bool active_now = gba_turbo_is_active(turbo);
                            int idx = speed_step_index(hud.turbo_multiplier, active_now);
                            if (k == SDLK_PAGEUP && idx < SPEED_STEPS_COUNT - 1) idx++;
                            else if (k == SDLK_PAGEDOWN && idx > 0) idx--;

                            uint8_t next_speed = SPEED_STEPS[idx];
                            if (next_speed == 1) {
                                turbo_toggle = false;
                                turbo_hold = false;
                                hud.turbo_is_toggle = false;
                                gba_turbo_set_local(turbo, false);
                            } else {
                                hud.turbo_multiplier = next_speed;
                                turbo_toggle = true;
                                hud.turbo_is_toggle = true;
                                if (turbo) gba_turbo_set_multiplier(turbo, next_speed);
                                gba_turbo_set_local(turbo, true);
                            }
                        }
                    } else if (k == config.key_spam_a) {
                        spam_a_active = down;
                    } else if (k == config.key_spam_b) {
                        spam_b_active = down;
                    } else if (k == config.key_rewind_slower && down && config.key_rewind_slower != SDLK_UNKNOWN) {
                        if (config.rewind_speed > 1) config.rewind_speed--;
                        hud.rewind_speed = config.rewind_speed;
                        gba_config_save_file(&config, gba_config_get_default_path());
                        char msg[48];
                        snprintf(msg, sizeof(msg), "[REWIND SPEED: %s]", rewind_speed_label(config.rewind_speed));
                        gba_hud_show_toast(&hud, msg, (SDL_Color){ 203, 166, 247, 255 }, 1400);
                    } else if (k == config.key_rewind_faster && down && config.key_rewind_faster != SDLK_UNKNOWN) {
                        if (config.rewind_speed < 5) config.rewind_speed++;
                        hud.rewind_speed = config.rewind_speed;
                        gba_config_save_file(&config, gba_config_get_default_path());
                        char msg[48];
                        snprintf(msg, sizeof(msg), "[REWIND SPEED: %s]", rewind_speed_label(config.rewind_speed));
                        gba_hud_show_toast(&hud, msg, (SDL_Color){ 203, 166, 247, 255 }, 1400);
                    } else if (k == config.key_hud && down) {
                        hud.show_hud = !hud.show_hud;
                    /* No F2 overlay toggle: F1-F9 are load-state keys
                     * (handled above). Overlay opens only via code
                     * (menu/config) - keybind TBD, decide with user. */
                    } else if (companion.open && gba_companion_handle_key(&companion, k, down)) {
                        /* consumed by overlay (Tab / 1-4 / arrows / G) */
                    } else if (k == SDLK_F11 && down && window) {
                        Uint32 flags = SDL_GetWindowFlags(window);
                        SDL_SetWindowFullscreen(window, (flags & SDL_WINDOW_FULLSCREEN_DESKTOP) ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                    } else if (k == SDLK_ESCAPE && down) {
                        hud.menu_open = true;
                        hud.menu_selected = MENU_RESUME;
                    }
                } else if (ev.type == SDL_CONTROLLERBUTTONDOWN || ev.type == SDL_CONTROLLERBUTTONUP) {
                    bool down = (ev.type == SDL_CONTROLLERBUTTONDOWN);
                    SDL_GameControllerButton b = ev.cbutton.button;

                    if (b == config.pad_a) { down ? (keys |= (1 << GBA_KEY_A)) : (keys &= ~(1 << GBA_KEY_A)); }
                    else if (b == config.pad_b) { down ? (keys |= (1 << GBA_KEY_B)) : (keys &= ~(1 << GBA_KEY_B)); }
                    else if (b == config.pad_l) { down ? (keys |= (1 << GBA_KEY_L)) : (keys &= ~(1 << GBA_KEY_L)); }
                    else if (b == config.pad_r) { down ? (keys |= (1 << GBA_KEY_R)) : (keys &= ~(1 << GBA_KEY_R)); }
                    else if (b == config.pad_start) { down ? (keys |= (1 << GBA_KEY_START)) : (keys &= ~(1 << GBA_KEY_START)); }
                    else if (b == config.pad_select) { down ? (keys |= (1 << GBA_KEY_SELECT)) : (keys &= ~(1 << GBA_KEY_SELECT)); }
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_UP) { down ? (keys |= (1 << GBA_KEY_UP)) : (keys &= ~(1 << GBA_KEY_UP)); }
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_DOWN) { down ? (keys |= (1 << GBA_KEY_DOWN)) : (keys &= ~(1 << GBA_KEY_DOWN)); }
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT) { down ? (keys |= (1 << GBA_KEY_LEFT)) : (keys &= ~(1 << GBA_KEY_LEFT)); }
                    else if (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) { down ? (keys |= (1 << GBA_KEY_RIGHT)) : (keys &= ~(1 << GBA_KEY_RIGHT)); }
                    else if (b == config.pad_turbo_hold) {
                        if (!is_client_locked(&hud)) {
                            turbo_hold = down;
                            gba_turbo_set_local(turbo, turbo_hold || turbo_toggle);
                        }
                    } else if (b == config.pad_turbo_toggle && down) {
                        if (!is_client_locked(&hud)) {
                            turbo_toggle = !turbo_toggle;
                            hud.turbo_is_toggle = turbo_toggle;
                            gba_turbo_set_local(turbo, turbo_hold || turbo_toggle);
                        }
                    } else if (b == config.pad_spam_a) {
                        spam_a_active = down;
                    } else if (b == config.pad_spam_b) {
                        spam_b_active = down;
                    } else if (b == SDL_CONTROLLER_BUTTON_BACK && down) {
                        hud.menu_open = true;
                        hud.menu_selected = MENU_RESUME;
                    }
                }
            }
        }

        /* Broadcast Host pause/resume to Guest when opening/closing Pause Menu */
        if (hud.menu_open != prev_menu_open) {
            prev_menu_open = hud.menu_open;
            if (hud.net_mode == GBA_NET_CONNECTED && hud.player_id == 0) {
                gba_emulator_set_paused(emu, hud.menu_open);
            }
        }

        /* If Menu is Open: Keep Network Active + Render Menu Frame */
        if (hud.menu_open) {
            gba_emulator_process_network(emu);
            if (!headless && renderer && texture) {
                int win_w, win_h;
                SDL_GetWindowSize(window, &win_w, &win_h);

                SDL_SetRenderDrawColor(renderer, 10, 10, 12, 255);
                SDL_RenderClear(renderer);

                int scale_x = win_w / GBA_VIDEO_WIDTH;
                int scale_y = win_h / GBA_VIDEO_HEIGHT;
                int scale = (scale_x < scale_y) ? scale_x : scale_y;
                if (scale < 1) scale = 1;

                int dst_w = GBA_VIDEO_WIDTH * scale;
                int dst_h = GBA_VIDEO_HEIGHT * scale;
                SDL_Rect dst_rect = { (win_w - dst_w) / 2, (win_h - dst_h) / 2, dst_w, dst_h };

                SDL_RenderCopy(renderer, texture, NULL, &dst_rect);
                gba_hud_draw(renderer, win_w, win_h, &hud);
                gba_companion_maybe_refresh(&companion, emu);
                if (companion.open) {
                    gba_companion_draw(&companion, renderer, win_w, win_h,
                                       dst_rect.x, dst_rect.w);
                }
                SDL_RenderPresent(renderer);
            }
            usleep(16000);
            continue;
        }

        /* Apply 4-way Last-Input-Priority D-Pad */
        uint32_t base_keys = keys;
        if (dpad_stack_len > 0) {
            uint32_t dpad_mask = (1u << GBA_KEY_UP) | (1u << GBA_KEY_DOWN) | (1u << GBA_KEY_LEFT) | (1u << GBA_KEY_RIGHT);
            base_keys = (base_keys & ~dpad_mask) | (1u << dpad_stack[dpad_stack_len - 1]);
        }

        hud.is_rewinding = rewind_hold;
        int batch = 1; /* single pacing mechanism: deadline only, no batching */

        if (rewind_hold) {
            gba_emulator_set_keys(emu, base_keys);
            rewind_tick++;
            int steps = 0;
            if (config.rewind_speed <= 1) steps = ((rewind_tick % 4) == 0) ? 1 : 0;      /* 0.5x */
            else if (config.rewind_speed == 2) steps = ((rewind_tick % 2) == 0) ? 1 : 0; /* 1x */
            else if (config.rewind_speed == 3) steps = 1;                                 /* 2x */
            else if (config.rewind_speed == 4) steps = 2;                                 /* 4x */
            else steps = 4;                                                               /* 8x */
            for (int st = 0; st < steps; st++) {
                if (!gba_emulator_rewind_step(emu)) {
                    gba_hud_show_toast(&hud, "[REWIND BUFFER EMPTY]", (SDL_Color){ 203, 166, 247, 255 }, 1000);
                    rewind_hold = false;
                    hud.is_rewinding = false;
                    break;
                }
            }
            frame_count++;
        } else {
            bool hold_spam = is_hold_spam_active(&config);
            uint32_t ablr = (1u << GBA_KEY_A) | (1u << GBA_KEY_B) | (1u << GBA_KEY_L) | (1u << GBA_KEY_R);
            for (int bf = 0; bf < batch; bf++) {
                uint32_t f_idx = frame_count + (uint32_t)bf;
                bool pulse_on = ((f_idx % 4) < 2);
                uint32_t frame_keys = base_keys;
                if (spam_keys_mask) {
                    if (pulse_on) frame_keys |= spam_keys_mask;
                    else frame_keys &= ~spam_keys_mask;
                }
                if (hold_spam) {
                    uint32_t held_ablr = frame_keys & ablr;
                    if (held_ablr && !pulse_on) {
                        frame_keys &= ~held_ablr;
                    }
                }
                if (spam_a_active) {
                    if (pulse_on) frame_keys |= (1u << GBA_KEY_A);
                    else frame_keys &= ~(1u << GBA_KEY_A);
                }
                if (spam_b_active) {
                    if (pulse_on) frame_keys |= (1u << GBA_KEY_B);
                    else frame_keys &= ~(1u << GBA_KEY_B);
                }
                gba_emulator_set_keys(emu, frame_keys);
                gba_emulator_step_frame(emu);
            }
            frame_count += (uint32_t)batch;
        }

        hud.is_turbo = gba_turbo_is_active(turbo);
        if (turbo) hud.turbo_multiplier = turbo->multiplier;
        hud.rewind_fill = gba_emulator_get_rewind_fill(emu);

        uint64_t now = get_time_us();
        if (now - fps_timer >= 1000000) {
            hud.current_fps = (float)frame_count;
            frame_count = 0;
            fps_timer = now;
        }
        if (config.save_interval_sec > 0 && (now - last_autosave_us) >= (uint64_t)config.save_interval_sec * 1000000ULL) {
            gba_emulator_flush_save(emu);
            last_autosave_us = now;
        }

        bool skip_render = false;
        if (!headless && renderer && texture && !skip_render) {
            int win_w, win_h;
            SDL_GetWindowSize(window, &win_w, &win_h);

            /* Update GBA screen texture */
            const uint32_t* pixels = gba_emulator_get_pixels(emu);
            if (pixels) {
                SDL_UpdateTexture(texture, NULL, pixels, GBA_VIDEO_WIDTH * sizeof(uint32_t));
            }

            SDL_SetRenderDrawColor(renderer, 10, 10, 12, 255);
            SDL_RenderClear(renderer);

            /* Calculate 3:2 aspect ratio destination rect filling window cleanly.
             * With the companion open, reserve left/right columns for party/bag
             * and the tabbed views, and place the game in the middle column. */
            int avail_w = win_w;
            int avail_x = 0;
            if (companion.open && win_w >= 900) {
                int side = (win_w * 28) / 100;
                if (side < 260) side = 260;
                avail_w = win_w - side * 2;
                avail_x = side;
            }
            int dst_h = win_h;
            int dst_w = (win_h * GBA_VIDEO_WIDTH) / GBA_VIDEO_HEIGHT;
            if (dst_w > avail_w) {
                dst_w = avail_w;
                dst_h = (avail_w * GBA_VIDEO_HEIGHT) / GBA_VIDEO_WIDTH;
            }
            SDL_Rect dst_rect = { avail_x + (avail_w - dst_w) / 2, (win_h - dst_h) / 2, dst_w, dst_h };

            SDL_RenderCopy(renderer, texture, NULL, &dst_rect);

            /* Companion overlay: refresh live RAM state (<=4 Hz) */
            gba_companion_maybe_refresh(&companion, emu);

            /* Draw HUD overlay */
            gba_hud_draw(renderer, win_w, win_h, &hud);

            if (companion.open) {
                gba_companion_draw(&companion, renderer, win_w, win_h,
                                   dst_rect.x, dst_rect.w);
            }

            SDL_RenderPresent(renderer);
        }

        /* Timing: single monotonic deadline from the shared turbo coordinator.
         * MAX is capped at GBA_MAX_FRAME_US in core, so no hot 0-us spin. */
        uint32_t target_delay = rewind_hold ? GBA_BASE_FRAME_US : gba_turbo_get_frame_us(turbo);
        if (target_delay > 0) {
            last_frame_time += target_delay;
            uint64_t now_us = get_time_us();
            if (now_us > last_frame_time + 4ULL * GBA_BASE_FRAME_US) {
                last_frame_time = now_us;
            }
            if (last_frame_time > now_us) {
                usleep((useconds_t)(last_frame_time - now_us));
            }
        } else {
            last_frame_time = get_time_us();
        }
    }

    printf("[GBA-Crossplay] Cleaning up and exiting...\n");

    gba_discovery_stop_beacon();
    if (listen_fd >= 0) close(listen_fd);

    gba_emulator_destroy(emu);
    socket_fd = -1;
    if (dynamic_rom) free(dynamic_rom);

    if (!headless) {
        gba_audio_deinit();
        if (controller) SDL_GameControllerClose(controller);
        if (texture) SDL_DestroyTexture(texture);
        if (renderer) SDL_DestroyRenderer(renderer);
        if (window) SDL_DestroyWindow(window);
        SDL_Quit();
    }

    return 0;
}
