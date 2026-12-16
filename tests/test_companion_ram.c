/* Headless test: boots Quetzal.*, advances past title to the overworld
 * (presses START to continue the save), then decodes live RAM through the
 * shared companion reader and prints party / position / dex / bag / flags.
 *
 * Usage: test_companion_ram [rom] [save-copy]
 *   rom       default: /home/vibecoder/Games/Console Games/GBA/Quetzal.gba
 *   save-copy default: /tmp/companion_test.sav (copied from the ROM's .sav)
 *
 * The ROM's real .sav is never written: the test works on a copy, and the
 * emulator is destroyed without flushing if COMPANION_NO_FLUSH is set...
 * mGBA flushes on destroy through the frontend; to be safe this test
 * copy is made BEFORE the emulator loads, and we compare afterwards only
 * the copy (the copy may be rewritten by mGBA - harmless, it's a temp).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "emulator.h"
#include "../../core/companion_quetzal.h"
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/memory.h>
#include <mgba/internal/gba/input.h>

typedef struct {
    const uint8_t* ewram;
    const uint8_t* iwram;
    const uint8_t* rom;
    size_t rom_size;
} Ctx;

static uint8_t rd(void* c, uint32_t addr) {
    Ctx* s = (Ctx*)c;
    if (addr >= 0x02000000u && addr < 0x02040000u) return s->ewram[addr - 0x02000000u];
    if (addr >= 0x03000000u && addr < 0x03008000u) return s->iwram[addr - 0x03000000u];
    if (addr >= 0x08000000u) {
        uint32_t off = addr - 0x08000000u;
        if (off < s->rom_size) return s->rom[off];
    }
    return 0;
}

static void run_frames(GBAEmulator* emu, int n, uint32_t keys) {
    for (int i = 0; i < n; i++) {
        gba_emulator_set_keys(emu, keys);
        gba_emulator_step_frame(emu);
    }
    gba_emulator_set_keys(emu, 0);
}

static uint8_t read8_at(GBAEmulator* emu, uint32_t addr) {
    struct GBA* gba = (struct GBA*)gba_emulator_get_gba(emu);
    if (!gba) return 0;
    const uint8_t* e = (const uint8_t*)gba->memory.wram;
    const uint8_t* i = (const uint8_t*)gba->memory.iwram;
    if (addr >= 0x02000000u && addr < 0x02040000u) return e[addr - 0x02000000u];
    if (addr >= 0x03000000u && addr < 0x03008000u) return i[addr - 0x03000000u];
    return 0;
}

static uint32_t read32_at(GBAEmulator* emu, uint32_t addr) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)read8_at(emu, addr + (uint32_t)i) << (8 * i);
    return v;
}

int main(int argc, char** argv) {
    const char* rom = argc > 1 ? argv[1]
        : "/home/vibecoder/Games/Console Games/GBA/Quetzal.gba";
    const char* sav_copy = argc > 2 ? argv[2] : "/tmp/companion_test.sav";

    /* Copy ROM sav next to a temp mangling: mGBA resolves .sav from the ROM
     * path, so copy the ROM next to a writable .sav in /tmp instead. */
    char rom_copy[512];
    snprintf(rom_copy, sizeof(rom_copy), "/tmp/companion_test.gba");
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "cp -f \"%s\" \"%s\" 2>/dev/null", rom, rom_copy);
    if (system(cmd) != 0) { fprintf(stderr, "copy rom failed\n"); return 1; }
    /* derive save of the original rom */
    char sav_orig[512];
    snprintf(sav_orig, sizeof(sav_orig), "%s", rom);
    char* dot = strrchr(sav_orig, '.');
    if (dot) strcpy(dot, ".sav");
    snprintf(cmd, sizeof(cmd), "cp -f \"%s\" /tmp/companion_test.sav 2>/dev/null", sav_orig);
    (void)system(cmd);

    GBAEmulator* emu = gba_emulator_create(rom_copy, 0, -1);
    if (!emu) { fprintf(stderr, "create failed\n"); return 1; }
    printf("title=%s\n", gba_emulator_get_title(emu));

    /* Boot ~3s, then START to continue; repeat until gMain inBattle reads
     * sane and save blocks are up (valid decode). */
    run_frames(emu, 60 * 2, 0);
    for (int attempt = 0; attempt < 20; attempt++) {
        /* Title screen -> main menu -> CONTINUE: START then A, again and again. */
        run_frames(emu, 20, 1u << GBA_KEY_START);
        run_frames(emu, 20, 1u << GBA_KEY_A);
        run_frames(emu, 90, 0);
        uint32_t sb1 = read32_at(emu, 0x030055BCu);
        printf("attempt %d sb1=%08x inBattle=%d partyCount=%d pos=%d,%d map=%d-%d\n",
               attempt, sb1, read8_at(emu, 0x03002660u + 0x439u),
               read8_at(emu, 0x020235C9u),
               (int)(read32_at(emu, (sb1 >= 0x02000000u && sb1 < 0x04000000u) ? sb1 + 0x470u : 0) & 0xFFFF),
               0, 0, 0);
        if (sb1 >= 0x02000000u && sb1 < 0x04000000u) {
            uint32_t p = sb1 + 0x470u;
            int x = read8_at(emu, p) | (read8_at(emu, p + 1) << 8);
            int y = read8_at(emu, p + 2) | (read8_at(emu, p + 3) << 8);
            printf("  pos x=%d y=%d map %d-%d\n", x, y, read8_at(emu, p + 4), read8_at(emu, p + 5));
            if (read8_at(emu, 0x020235C9u) > 0) break;
        }
    }

    struct GBA* gba = (struct GBA*)gba_emulator_get_gba(emu);
    Ctx ctx = { (const uint8_t*)gba->memory.wram, (const uint8_t*)gba->memory.iwram,
                (const uint8_t*)gba->memory.rom, gba->memory.romSize };
    GBACompState st;
    bool ok = gba_comp_decode(rd, &ctx, &st);
    printf("decode=%d valid=%d party=%d money=%u dexSeen=%d dexCaught=%d bag=%d\n",
           (int)ok, (int)st.valid, st.party_count, st.money, st.dex_seen, st.dex_caught, st.bag_count);
    printf("pos=%d,%d map=%d-%d inBattle=%d trainerBattle=%d battlers=%d\n",
           st.x, st.y, st.map_group, st.map_num, (int)st.in_battle,
           (int)st.is_trainer_battle, st.battlers_count);
    for (int i = 0; i < st.party_count; i++) {
        GBACompMon* m = &st.party[i];
        printf(" party[%d] sp=%u lvl=%d hp=%d/%d item=%u nick=%s moves=%u,%u,%u,%u pp=%d,%d,%d,%d nat=%d shiny=%d egg=%d\n",
               i, m->species, m->level, m->hp, m->max_hp, m->held_item, m->nickname,
               m->moves[0], m->moves[1], m->moves[2], m->moves[3],
               m->pp[0], m->pp[1], m->pp[2], m->pp[3], m->nature,
               (int)m->is_shiny, (int)m->is_egg);
    }
    for (int i = 0; i < st.bag_count && i < 20; i++) {
        printf(" bag[%d] id=%u qty=%u\n", i, st.bag[i].id, st.bag[i].qty);
    }
    printf("leader_defeated:");
    for (int id = 265; id <= 272; id++) {
        printf(" %d=%d", id, (int)gba_comp_trainer_defeated(&st, id));
    }
    printf("\n");

    /* raw hex helpers for offset verification */
    {
        printf("partyCount@0x020235C9=%d  bytes C8..D0:", read8_at(emu, 0x020235C9u));
        uint32_t base = 0x020235CCu;
        printf("\nparty rec0 hex:");
        for (int i = 0; i < 0x68; i++) printf(" %02x", read8_at(emu, base + (uint32_t)i));
        printf("\nparty rec1 hex:");
        for (int i = 0; i < 0x68; i++) printf(" %02x", read8_at(emu, base + 0x68u + (uint32_t)i));
        printf("\nnick0 bytes:");
        for (int i = 0; i < 10; i++) printf(" %02x", read8_at(emu, base + 8u + (uint32_t)i));
        uint32_t sb1 = read32_at(emu, 0x030055BCu);
        uint32_t sb2 = read32_at(emu, 0x030055C0u);
        printf("\nsb1=%08x sb2=%08x key=%08x moneyRaw=%08x\n", sb1, sb2,
               read32_at(emu, sb2 + 0x2Cu), read32_at(emu, sb1 + 0x918u));
        printf("bag head:");
        for (int i = 0; i < 48; i++) printf(" %02x", read8_at(emu, sb1 + 0x940u + (uint32_t)i));
        printf("\nbag counts rom:");
        for (int i = 0; i < 11; i++) {
            uint32_t ptr = read32_at(emu, 0x09201A00u + (uint32_t)i * 4);
            int cnt = read8_at(emu, 0x09201A2Cu + (uint32_t)i * 2) | (read8_at(emu, 0x09201A2Cu + (uint32_t)i * 2 + 1) << 8);
            printf(" [%d] ptr=%08x cnt=%d", i, ptr, cnt);
        }
        printf("\n");
    }
    gba_emulator_destroy(emu);
    printf("DONE ok=%d party=%d dex=%d/%d\n", (int)ok, st.party_count, st.dex_seen, st.dex_caught);
    return ok ? 0 : 2;
}
