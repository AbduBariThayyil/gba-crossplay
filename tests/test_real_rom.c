/* Optional real-ROM smoke test.
 *
 * Runs only when LINKBOY_REAL_ROM is set to a GBA ROM path; otherwise it
 * prints SKIP and exits 0 so CI without a copyrighted ROM still passes.
 * Optionally set LINKBOY_REAL_SAVE to a .sav file to test real save loading.
 *
 * Coverage:
 *  - real GBA ROM boots and renders a frame
 *  - mid-game Guest join keeps the Guest's own state (no Host snapshot bleed)
 *  - fresh Host/Guest advance in lockstep with state/frame parity
 *  - Host save/load state + multiplayer save/load sync with a live Guest
 */
#include "../linux/include/emulator.h"
#include "../linux/include/audio.h"

#include <mgba/core/log.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/video.h>

#include <assert.h>
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("[FAIL] "); printf(__VA_ARGS__); printf("\n"); failures++; } \
    else { printf("[OK] "); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static void silent_log(struct mLogger* logger, int category,
                       enum mLogLevel level, const char* format, va_list args) {
    (void)logger; (void)category; (void)level; (void)format; (void)args;
}
static struct mLogger silent_mgba_logger = { .log = silent_log, .filter = NULL };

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

static uint64_t fnv1a(uint64_t h, const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static uint64_t state_hash(const GBAEmulator* emu) {
    struct GBA* gba = (struct GBA*)gba_emulator_get_gba(emu);
    if (!gba) return 0;
    uint64_t h = 1469598103934665603ull;
    /* EWRAM 256 KiB, IWRAM 32 KiB, VRAM 96 KiB, palette 1 KiB, OAM 1 KiB. */
    h = fnv1a(h, gba->memory.wram, 0x40000);
    h = fnv1a(h, gba->memory.iwram, 0x8000);
    h = fnv1a(h, gba->video.vram, 0xC000);
    h = fnv1a(h, gba->video.palette, sizeof(gba->video.palette));
    h = fnv1a(h, &gba->video.oam, sizeof(gba->video.oam));
    return h;
}

static bool copy_file(const char* src, const char* dst) {
    FILE* in = fopen(src, "rb");
    if (!in) return false;
    FILE* out = fopen(dst, "wb");
    if (!out) { fclose(in); return false; }
    char buf[65536];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    }
    if (ferror(in)) ok = false;
    fclose(in);
    fclose(out);
    return ok;
}

static void remove_dir_contents(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char path[1400];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        unlink(path);
    }
    closedir(d);
    rmdir(dir);
}

/* Clean up temporary files/dirs (best-effort). */
static void cleanup_temp(const char* tmpdir, const char* rom_path,
                         const char* sav_dir, const char* ss_dir) {
    remove_dir_contents(sav_dir);
    remove_dir_contents(ss_dir);
    unlink(rom_path);
    rmdir(tmpdir);
}

static const char* base_name(const char* path) {
    const char* slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

int main(void) {
    const char* src_rom = getenv("LINKBOY_REAL_ROM");
    if (!src_rom || !src_rom[0]) {
        printf("[SKIP] LINKBOY_REAL_ROM not set; real-ROM smoke test skipped\n");
        return 0;
    }
    const char* src_save = getenv("LINKBOY_REAL_SAVE");
    if (src_save && !src_save[0]) src_save = NULL;

    mLogSetDefaultLogger(&silent_mgba_logger);

    char tmpdir[] = "/tmp/linkboy_real_XXXXXX";
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return 1;
    }
    const char* rom_base = base_name(src_rom);
    char rom_path[1024];
    snprintf(rom_path, sizeof(rom_path), "%s/%s", tmpdir, rom_base);
    if (!copy_file(src_rom, rom_path)) {
        fprintf(stderr, "failed to copy ROM %s -> %s\n", src_rom, rom_path);
        return 1;
    }

    char sav_dir[1040], ss_dir[1040], sav_path[1200];
    snprintf(sav_dir, sizeof(sav_dir), "%s/.sav", tmpdir);
    snprintf(ss_dir, sizeof(ss_dir), "%s/.ss", tmpdir);
    mkdir(sav_dir, 0755);
    mkdir(ss_dir, 0755);
    bool used_save = false;
    if (src_save) {
        const char* dot = strrchr(rom_base, '.');
        size_t stem_len = dot ? (size_t)(dot - rom_base) : strlen(rom_base);
        char stem[512];
        if (stem_len >= sizeof(stem)) stem_len = sizeof(stem) - 1;
        memcpy(stem, rom_base, stem_len);
        stem[stem_len] = '\0';
        snprintf(sav_path, sizeof(sav_path), "%s/.sav/%s.sav", tmpdir, stem);
        if (copy_file(src_save, sav_path)) used_save = true;
        else fprintf(stderr, "warning: failed to copy save %s\n", src_save);
    }

    printf("[TEST] Real ROM: %s (%s)\n", src_rom, used_save ? "with save" : "no save");

    GBAEmulator* host = gba_emulator_create(rom_path, 0, -1);
    CHECK(host != NULL, "emulator creates real ROM");
    if (!host) return 1;

    struct GBA* hg = (struct GBA*)gba_emulator_get_gba(host);
    CHECK(hg != NULL && gba_emulator_get_title(host)[0] != '\0',
          "title='%s'", gba_emulator_get_title(host));

    uint64_t initial_hash = state_hash(host);
    for (int i = 0; i < 300; i++) gba_emulator_step_frame(host);
    const uint32_t* pixels = gba_emulator_get_pixels(host);
    uint64_t nonzero = 0;
    for (int i = 0; i < GBA_VIDEO_WIDTH * GBA_VIDEO_HEIGHT; i++) {
        if (pixels[i]) nonzero++;
    }
    CHECK(nonzero > 0, "rendered %llu non-black pixels after 300 frames", (unsigned long long)nonzero);
    CHECK(state_hash(host) != initial_hash, "game state advanced during boot");
    uint32_t pc = hg->cpu->gprs[15];
    CHECK(pc >= 0x08000000u && pc < 0x0A000000u, "CPU PC is in ROM (0x%08x)", pc);
    printf("[INFO] Host frame 300: PC=0x%08x state_hash=0x%016llx\n",
           hg->cpu->gprs[15], (unsigned long long)state_hash(host));

    /* Mid-game Guest join: Host sends only WELCOME, never a state snapshot.
     * Each side must keep its OWN game/save state instead of overwriting the
     * Guest with the Host's mid-game state/savedata. */
    int join_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, join_sv) == 0);
    GBAEmulator* join_guest = gba_emulator_create(rom_path, 1, -1);
    CHECK(join_guest != NULL, "joining Guest emulator creates real ROM");
    if (!join_guest) return 1;
    uint64_t host_before_join = state_hash(host);
    uint64_t guest_before_join = state_hash(join_guest);
    gba_emulator_set_network(host, join_sv[0], 0);
    gba_emulator_set_network(join_guest, join_sv[1], 1);
    gba_emulator_process_network(host);        /* HANDSHAKE -> WELCOME */
    gba_emulator_process_network(join_guest);  /* WELCOME */
    gba_emulator_process_network(host);        /* FRAME_ACK */
    CHECK(gba_emulator_get_socket(host) >= 0 && gba_emulator_get_socket(join_guest) >= 0,
          "Host/Guest stay connected after join");
    CHECK(state_hash(host) == host_before_join,
          "Host state unchanged by Guest join");
    CHECK(state_hash(join_guest) == guest_before_join,
          "Guest keeps its own state on join (no Host snapshot bleed)");
    gba_emulator_destroy(join_guest);
    gba_emulator_destroy(host);
    host = NULL;

    /* Fresh Host + Guest booted together with the link active: lockstep must
     * keep their real-ROM states and rendered frames identical. */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    host = gba_emulator_create(rom_path, 0, -1);
    CHECK(host != NULL, "fresh Host emulator creates real ROM");
    if (!host) return 1;
    GBAEmulator* guest = gba_emulator_create(rom_path, 1, -1);
    CHECK(guest != NULL, "Guest emulator creates real ROM");
    if (!guest) return 1;
    gba_emulator_set_network(host, sv[0], 0);
    gba_emulator_set_network(guest, sv[1], 1);
    gba_emulator_process_network(host);   /* HANDSHAKE -> WELCOME */
    gba_emulator_process_network(guest);  /* WELCOME */
    gba_emulator_process_network(host);   /* FRAME_ACK */
    CHECK(gba_emulator_get_socket(host) >= 0 && gba_emulator_get_socket(guest) >= 0,
          "Host/Guest stay connected after fresh join");

    /* Lockstep advance on the real ROM (single-threaded alternating steps). */
    for (int i = 0; i < 300; i++) {
        gba_emulator_step_frame(host);
        gba_emulator_step_frame(guest);
    }
    CHECK(gba_emulator_get_socket(host) >= 0 && gba_emulator_get_socket(guest) >= 0,
          "Host/Guest stay connected after 300 lockstep frames");
    uint64_t host_hash = state_hash(host);
    uint64_t guest_hash = state_hash(guest);
    CHECK(host_hash == guest_hash,
          "Lockstep states match after 300 frames (host=0x%016llx guest=0x%016llx)",
          (unsigned long long)host_hash, (unsigned long long)guest_hash);
    CHECK(memcmp(gba_emulator_get_pixels(host), gba_emulator_get_pixels(guest),
                 GBA_VIDEO_WIDTH * GBA_VIDEO_HEIGHT * sizeof(uint32_t)) == 0,
          "Host/Guest rendered frames match after lockstep");

    /* Host save/load state + multiplayer save/load sync with live Guest. */
    struct GuestPumpCtx pump = { .emu = guest, .stop = false };
    pthread_t tid;
    assert(pthread_create(&tid, NULL, guest_pump_thread, &pump) == 0);

    bool saved = gba_emulator_save_state(host, 2);
    bool loaded = gba_emulator_load_state(host, 2);
    bool mp_saved = gba_emulator_save_multiplayer_state(host, 1);
    bool mp_loaded = gba_emulator_load_multiplayer_state(host, 1);

    atomic_store(&pump.stop, true);
    pthread_join(tid, NULL);

    CHECK(saved, "real-ROM Host save_state slot 2 synced");
    CHECK(loaded, "real-ROM Host load_state slot 2 synced");
    CHECK(mp_saved, "real-ROM Host multiplayer save slot 1 synced");
    CHECK(mp_loaded, "real-ROM Host multiplayer load slot 1 synced");
    CHECK(gba_emulator_get_socket(host) >= 0 && gba_emulator_get_socket(guest) >= 0,
          "Host/Guest stay connected after state sync");
    host_hash = state_hash(host);
    guest_hash = state_hash(guest);
    CHECK(host_hash == guest_hash,
          "States match after load_state sync (host=0x%016llx guest=0x%016llx)",
          (unsigned long long)host_hash, (unsigned long long)guest_hash);

    gba_emulator_destroy(guest);
    gba_emulator_destroy(host);
    close(sv[0]);
    close(sv[1]);

    cleanup_temp(tmpdir, rom_path, sav_dir, ss_dir);

    printf(failures ? "[FAIL] real-ROM test: %d failure(s)\n" : "[PASS] real-ROM test passed\n", failures);
    return failures ? 1 : 0;
}
