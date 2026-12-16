#ifndef GBA_CROSSPLAY_EMULATOR_H
#define GBA_CROSSPLAY_EMULATOR_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "../../core/link_protocol.h"
#include "../../core/turbo_sync.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GBA_VIDEO_WIDTH  240
#define GBA_VIDEO_HEIGHT 160

typedef struct GBAEmulator GBAEmulator;

/* Creates emulator instance for given ROM */
GBAEmulator* gba_emulator_create(const char* rom_path, uint8_t player_id, int socket_fd);
void gba_emulator_destroy(GBAEmulator* emu);

/* Steps one frame */
void gba_emulator_step_frame(GBAEmulator* emu);

/* Input updates */
void gba_emulator_set_keys(GBAEmulator* emu, uint32_t keys_bitmask);

/* Video framebuffer access (240x160 RGBA32) */
const uint32_t* gba_emulator_get_pixels(const GBAEmulator* emu);

/* Network poll / processing */
void gba_emulator_process_network(GBAEmulator* emu);

/* Turbo access */
GBATurboCoordinator* gba_emulator_get_turbo(GBAEmulator* emu);

/* Returns game title */
const char* gba_emulator_get_title(const GBAEmulator* emu);

/* ROM CRC32 */
uint32_t gba_emulator_get_crc32(const GBAEmulator* emu);

/* Live GBA core access for the read-only companion RAM reader.
 * Returns an opaque pointer (struct GBA* in mGBA headers); NULL if unready. */
void* gba_emulator_get_gba(const GBAEmulator* emu);

/* Savestates (Slot 1-9) */
bool gba_emulator_save_state(GBAEmulator* emu, int slot);
bool gba_emulator_load_state(GBAEmulator* emu, int slot);
bool gba_emulator_has_state(GBAEmulator* emu, int slot);
int  gba_emulator_undo_last_state_op(GBAEmulator* emu);

/* Multiplayer Savestates (Slot 1-9, Host only, uses dedicated slots 10-18) */
bool gba_emulator_save_multiplayer_state(GBAEmulator* emu, int slot);
bool gba_emulator_load_multiplayer_state(GBAEmulator* emu, int slot);

bool gba_emulator_rewind_step(GBAEmulator* emu);
float gba_emulator_get_rewind_fill(const GBAEmulator* emu);
void gba_emulator_configure_rewind(GBAEmulator* emu, int minutes, int interval_frames);
void gba_emulator_set_persistence(GBAEmulator* emu, bool resume_on_start, bool persistent_rewind);
bool gba_emulator_save_resume_state(GBAEmulator* emu);
bool gba_emulator_load_resume_state(GBAEmulator* emu);
bool gba_emulator_save_rewind_buffer(const GBAEmulator* emu);
bool gba_emulator_load_rewind_buffer(GBAEmulator* emu);
void gba_emulator_flush_save(GBAEmulator* emu);
void gba_emulator_reset_reload_save(GBAEmulator* emu);

/* Dynamic Network attach / detach */
void gba_emulator_set_network(GBAEmulator* emu, int socket_fd, uint8_t player_id);
void gba_emulator_disconnect_network(GBAEmulator* emu);
int  gba_emulator_get_socket(const GBAEmulator* emu);
uint8_t gba_emulator_get_player_id(const GBAEmulator* emu);
void gba_emulator_set_paused(GBAEmulator* emu, bool paused);

#ifdef __cplusplus
}
#endif

#endif /* GBA_CROSSPLAY_EMULATOR_H */
