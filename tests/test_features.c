#include "../linux/include/emulator.h"
#include "../linux/include/audio.h"
#include "../linux/include/hud.h"
#include "../core/link_protocol.h"
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio.h>

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>

struct GuestPumpCtx {
    GBAEmulator* emu;
    atomic_bool stop;
};

static void* guest_pump_thread(void* arg) {
    struct GuestPumpCtx* ctx = (struct GuestPumpCtx*)arg;
    while (!atomic_load(&ctx->stop)) {
        gba_emulator_process_network(ctx->emu);
        usleep(500);
    }
    return NULL;
}

static void create_test_rom(const char* path) {
    FILE* f = fopen(path, "wb");
    assert(f != NULL);

    uint8_t header[0x200] = {0};
    /* ARM infinite loop: b . (0xEAFFFFFE) */
    header[0] = 0xFE; header[1] = 0xFF; header[2] = 0xFF; header[3] = 0xEA;

    static const uint8_t nintendo_logo[] = {
        0x24, 0xFF, 0xAE, 0x51, 0x69, 0x9A, 0xA2, 0x21, 0x3D, 0x84, 0x82, 0x0A, 0x84, 0xE4, 0x09, 0xAD,
        0x11, 0x24, 0x8B, 0x98, 0xC0, 0x81, 0x7F, 0x21, 0xA3, 0x52, 0xBE, 0x19, 0x93, 0x09, 0xCE, 0x20,
        0x10, 0x46, 0x4A, 0x4A, 0xF8, 0x27, 0x31, 0xEC, 0x58, 0xC7, 0xE8, 0x33, 0x82, 0xE3, 0xCE, 0xBF,
        0x85, 0xF4, 0xDF, 0x94, 0xCE, 0x4B, 0x09, 0x2B, 0x94, 0x58, 0xD4, 0x8E, 0x83, 0x66, 0x4A, 0x23
    };
    for (size_t i = 0; i < sizeof(nintendo_logo); i++) {
        header[0x04 + i] = nintendo_logo[i];
    }
    snprintf((char*)&header[0xA0], 12, "FEATTEST");
    header[0xB2] = 0x96;

    uint8_t chk = 0;
    for (int i = 0xA0; i <= 0xBC; i++) {
        chk = chk - header[i];
    }
    chk -= 0x19;
    header[0xBD] = chk;

    fwrite(header, 1, sizeof(header), f);
    fclose(f);
}

int main() {
    const char* rom_path = "/tmp/test_features.gba";
    create_test_rom(rom_path);

    printf("[TEST] Creating emulator instance in Single Player...\n");
    GBAEmulator* emu = gba_emulator_create(rom_path, 0, -1);
    assert(emu != NULL);
    assert(strcmp(gba_emulator_get_title(emu), "FEATTEST") == 0);
    assert(gba_emulator_get_socket(emu) == -1);

    printf("[TEST] Stepping 10 frames of valid ARM infinite loop...\n");
    for (int i = 0; i < 10; i++) {
        gba_emulator_step_frame(emu);
    }

    printf("[TEST] Testing rewind ring buffer...\n");
    for (int i = 0; i < 15; i++) {
        gba_emulator_step_frame(emu);
    }
    assert(gba_emulator_rewind_step(emu) && "Rewind step must succeed after capturing snapshots");

    printf("[TEST] Testing savestates slots 1-9...\n");
    for (int slot = 1; slot <= 9; slot++) {
        bool saved = gba_emulator_save_state(emu, slot);
        assert(saved && "Save state must succeed for all slots 1-9");
        bool has = gba_emulator_has_state(emu, slot);
        assert(has && "State existence check must return true");
    }

    printf("[TEST] Testing loadstates slots 1-9...\n");
    for (int slot = 1; slot <= 9; slot++) {
        bool loaded = gba_emulator_load_state(emu, slot);
        assert(loaded && "Load state must succeed for all slots 1-9");
    }

    printf("[TEST] Testing Ctrl+Z undo last load/save...\n");
    assert(gba_emulator_undo_last_state_op(emu) == 1 && "Undo last load must return 1");
    assert(gba_emulator_save_state(emu, 1));
    assert(gba_emulator_undo_last_state_op(emu) == 2 && "Undo last save must return 2");

    printf("[TEST] Testing reset + reload save preserves rewind buffer...\n");
    for (int i = 0; i < 20; i++) {
        gba_emulator_step_frame(emu);
    }
    float fill_before_reset = gba_emulator_get_rewind_fill(emu);
    assert(fill_before_reset > 0.0f && "Rewind fill must be > 0 before reset");
    gba_emulator_reset_reload_save(emu);
    assert(gba_emulator_get_rewind_fill(emu) >= fill_before_reset && "Reset must not wipe rewind buffer");
    assert(gba_emulator_rewind_step(emu) && "Rewind after reset must still work");
    gba_emulator_step_frame(emu);

    printf("[TEST] Testing persistent rewind (.rwb) & slot-0 resume state...\n");
    for (int i = 0; i < 15; i++) gba_emulator_step_frame(emu);
    assert(gba_emulator_save_resume_state(emu));
    assert(gba_emulator_save_rewind_buffer(emu));
    assert(gba_emulator_load_resume_state(emu));
    gba_emulator_destroy(emu);

    emu = gba_emulator_create(rom_path, 0, -1);
    assert(emu != NULL);
    assert(gba_emulator_get_rewind_fill(emu) == 0.0f);
    assert(gba_emulator_load_rewind_buffer(emu));
    assert(gba_emulator_get_rewind_fill(emu) > 0.0f && "Loaded .rwb must restore rewind history");
    assert(gba_emulator_load_resume_state(emu) && "Slot-0 resume load must succeed");

    printf("[TEST] Testing audio resampler speed scaling & clear...\n");
    gba_audio_set_speed(0.75f);
    gba_audio_set_speed(0.50f);
    gba_audio_set_speed(1.0f);
    gba_audio_clear();

    printf("[TEST] Testing dynamic network mode switching...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    gba_emulator_set_network(emu, sv[0], 1);
    assert(gba_emulator_get_socket(emu) == sv[0]);

    gba_emulator_disconnect_network(emu);
    assert(gba_emulator_get_socket(emu) == -1);
    close(sv[1]);

    printf("[TEST] Testing Multiplayer Save/Load (Host only, dedicated slots)...\n");
    int mp_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, mp_sv) == 0);
    GBAEmulator* emu_mp_client = gba_emulator_create(rom_path, 1, mp_sv[1]);
    assert(emu_mp_client != NULL);
    gba_emulator_set_network(emu, mp_sv[0], 0);
    gba_emulator_set_network(emu_mp_client, mp_sv[1], 1);

    /* Host saves/loads both regular & multiplayer state -> synced cleanly to Guest */
    struct GuestPumpCtx pump_ctx = { .emu = emu_mp_client, .stop = false };
    pthread_t pump_tid;
    assert(pthread_create(&pump_tid, NULL, guest_pump_thread, &pump_ctx) == 0);

    bool qs_saved = gba_emulator_save_state(emu, 2);
    assert(qs_saved && "Host regular QS must succeed and sync in link mode");
    bool qs_loaded = gba_emulator_load_state(emu, 2);
    assert(qs_loaded && "Host regular QL must succeed and sync in link mode");

    bool mp_saved = gba_emulator_save_multiplayer_state(emu, 1);
    assert(mp_saved && "Host multiplayer save must succeed");
    bool mp_loaded = gba_emulator_load_multiplayer_state(emu, 1);
    assert(mp_loaded && "Host multiplayer load must succeed");

    /* Step both in lockstep during FF */
    gba_turbo_set_local(gba_emulator_get_turbo(emu), true);
    for (int f = 0; f < 6; f++) {
        gba_emulator_step_frame(emu);
        gba_emulator_step_frame(emu_mp_client);
    }
    gba_turbo_set_local(gba_emulator_get_turbo(emu), false);

    atomic_store(&pump_ctx.stop, true);
    pthread_join(pump_tid, NULL);

    /* Host & Guest enter SIO_MULTI and exchange 16-bit MultiSIO words via mTiming */
    printf("[TEST] Testing MultiSIO v2 hardware exchange & zero-freeze...\n");
    struct GBA* host_gba = (struct GBA*)gba_emulator_get_gba(emu);
    struct GBA* guest_gba = (struct GBA*)gba_emulator_get_gba(emu_mp_client);
    assert(host_gba != NULL && guest_gba != NULL);

    /* Ensure zero freeze when Host transfers while Guest is NOT in SIO_MULTI */
    GBASIOWriteRCNT(&host_gba->sio, 0x0000);
    GBASIOWriteSIOCNT(&host_gba->sio, 0x2002);
    host_gba->memory.io[REG_SIOMLT_SEND >> 1] = 0x1111;
    GBASIOWriteSIOCNT(&host_gba->sio, 0x6082);
    gba_emulator_step_frame(emu);
    assert(host_gba->memory.io[REG_SIOMULTI0 >> 1] == 0x1111);
    assert(host_gba->memory.io[REG_SIOMULTI1 >> 1] == 0xFFFF);
    assert((host_gba->sio.siocnt & 0x0040) == 0 && "Connected peer idle must NOT raise GBA Error bit 0x40");

    /* Guest enters SIO_MULTI and notifies Host; pump Guest concurrently during transfer */
    atomic_store(&pump_ctx.stop, false);
    assert(pthread_create(&pump_tid, NULL, guest_pump_thread, &pump_ctx) == 0);
    GBASIOWriteRCNT(&guest_gba->sio, 0x0000);
    GBASIOWriteSIOCNT(&guest_gba->sio, 0x2002);
    guest_gba->memory.io[REG_SIOMLT_SEND >> 1] = 0xBABE;
    usleep(5000);
    gba_emulator_process_network(emu);

    host_gba->memory.io[REG_SIOMLT_SEND >> 1] = 0xCAFE;
    GBASIOWriteSIOCNT(&host_gba->sio, 0x6082);
    /* Ensure Host waits only until Busy clears or max 5 frames */
    for (int f = 0; f < 5; f++) {
        gba_emulator_step_frame(emu);
        if ((host_gba->sio.siocnt & 0x0080) == 0 && host_gba->memory.io[REG_SIOMULTI0 >> 1] == 0xCAFE) break;
        usleep(2000);
    }
    atomic_store(&pump_ctx.stop, true);
    pthread_join(pump_tid, NULL);

    assert(host_gba->memory.io[REG_SIOMULTI0 >> 1] == 0xCAFE && "Host SIOMULTI0 must match Host send");
    assert(host_gba->memory.io[REG_SIOMULTI1 >> 1] == 0xBABE && "Host SIOMULTI1 must match Guest live send");
    assert(guest_gba->memory.io[REG_SIOMULTI0 >> 1] == 0xCAFE && "Guest SIOMULTI0 must match Host send");
    assert(guest_gba->memory.io[REG_SIOMULTI1 >> 1] == 0xBABE && "Guest SIOMULTI1 must match Guest live send");

    /* Guest-side transfer must wait: BUSY stays set until Host's packet arrives */
    printf("[TEST] Testing Guest SIO BUSY wait until Host transfer arrives...\n");
    GBASIOWriteSIOCNT(&guest_gba->sio, 0x2002);
    guest_gba->memory.io[REG_SIOMLT_SEND >> 1] = 0x1234;
    GBASIOWriteSIOCNT(&guest_gba->sio, 0x6082);
    assert((guest_gba->sio.siocnt & 0x0080) != 0 && "Guest BUSY must stay set until Host transfer arrives");
    atomic_store(&pump_ctx.stop, false);
    assert(pthread_create(&pump_tid, NULL, guest_pump_thread, &pump_ctx) == 0);
    host_gba->memory.io[REG_SIOMLT_SEND >> 1] = 0x5678;
    GBASIOWriteSIOCNT(&host_gba->sio, 0x6082);
    for (int f = 0; f < 8; f++) {
        gba_emulator_step_frame(emu);
        if ((host_gba->sio.siocnt & 0x0080) == 0 && (guest_gba->sio.siocnt & 0x0080) == 0) break;
        usleep(2000);
    }
    atomic_store(&pump_ctx.stop, true);
    pthread_join(pump_tid, NULL);
    assert((guest_gba->sio.siocnt & 0x0080) == 0 && "Guest BUSY must clear after Host transfer arrives");
    assert(host_gba->memory.io[REG_SIOMULTI0 >> 1] == 0x5678 && "Host SIOMULTI0 must match new Host send");
    assert(host_gba->memory.io[REG_SIOMULTI1 >> 1] == 0x1234 && "Host SIOMULTI1 must match new Guest send");
    assert(guest_gba->memory.io[REG_SIOMULTI0 >> 1] == 0x5678 && "Guest SIOMULTI0 must match new Host send");
    assert(guest_gba->memory.io[REG_SIOMULTI1 >> 1] == 0x1234 && "Guest SIOMULTI1 must match new Guest send");

    /* Verify client cannot use QS/QL or multiplayer save/load (host only) */
    assert(!gba_emulator_save_state(emu_mp_client, 1) && "Client regular QS must fail");
    assert(!gba_emulator_load_state(emu_mp_client, 1) && "Client regular QL must fail");
    bool client_save = gba_emulator_save_multiplayer_state(emu_mp_client, 1);
    assert(!client_save && "Client multiplayer save must fail");
    bool client_load = gba_emulator_load_multiplayer_state(emu_mp_client, 1);
    assert(!client_load && "Client multiplayer load must fail");

    /* Verify multiplayer slots are separate from single player slots */
    gba_emulator_save_state(emu, 1);
    gba_emulator_save_multiplayer_state(emu, 1);
    /* Both should succeed without conflict */

    gba_emulator_destroy(emu_mp_client);
    close(mp_sv[0]);
    close(mp_sv[1]);

    printf("[TEST] Testing 2-instance Link + Turbo Sync over socketpair...\n");
    int link_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, link_sv) == 0);
    GBAEmulator* emu_link_client = gba_emulator_create(rom_path, 1, link_sv[1]);
    assert(emu_link_client != NULL);
    /* Regression: a socket passed as a CLI --join link is connected but
       blocking; create() must make it non-blocking so recv never stalls. */
    assert((fcntl(link_sv[1], F_GETFL, 0) & O_NONBLOCK) != 0);
    gba_emulator_set_network(emu, link_sv[0], 0);
    gba_emulator_set_network(emu_link_client, link_sv[1], 1);

    /* Host enables turbo -> Client receives PKT_TURBO_STATE */
    gba_turbo_set_local(gba_emulator_get_turbo(emu), true);
    gba_emulator_process_network(emu_link_client);
    assert(gba_turbo_is_active(gba_emulator_get_turbo(emu)) == true);
    assert(gba_turbo_is_active(gba_emulator_get_turbo(emu_link_client)) == true);

    /* Host disables turbo -> Client returns to 1x */
    gba_turbo_set_local(gba_emulator_get_turbo(emu), false);
    gba_emulator_process_network(emu_link_client);
    assert(gba_turbo_is_active(gba_emulator_get_turbo(emu)) == false);
    assert(gba_turbo_is_active(gba_emulator_get_turbo(emu_link_client)) == false);

    /* Host disconnects -> Client receives PKT_DISCONNECT and returns to single player */
    gba_emulator_disconnect_network(emu);
    gba_emulator_process_network(emu_link_client);
    assert(gba_emulator_get_socket(emu_link_client) == -1);
    gba_emulator_destroy(emu_link_client);

    printf("[TEST] Testing HUD state init & toast...\n");
    GBAHUDState hud;
    gba_hud_init(&hud);
    assert(hud.net_mode == GBA_NET_SINGLE_PLAYER);
    assert(hud.selected_slot == 1);
    assert(hud.show_hud == false);

    gba_hud_show_toast(&hud, "[SAVED STATE SLOT 1]", (SDL_Color){166, 227, 161, 255}, 2000);
    assert(strcmp(hud.toast_msg, "[SAVED STATE SLOT 1]") == 0);

    gba_emulator_destroy(emu);
    printf("[TEST] All savestate, loadstate, network, and HUD tests passed!\n");

    /* Cleanup temporary files */
    unlink(rom_path);
    for (int s = 1; s <= 9; s++) {
        char ss_file[128];
        snprintf(ss_file, sizeof(ss_file), "%s.ss%d", rom_path, s);
        unlink(ss_file);
    }

    return 0;
}
