/* Unit tests for the Quetzal companion core reader (companion_quetzal.c).
 * Contracts verified against the live counter-102 save (6-party):
 *   1. Gen3 nickname charmap (0xFF terminator, 'A'=0xBB, 'a'=0xD5, digits
 *      0xA1..0xAA, 0x00 = space) — CAT / pepe / iceman byte patterns.
 *   2. Party stats at +0x5C are 5 u16s (Atk..Spd), not 6.
 *   3. Dex packing is NATIONAL-indexed: 3-bit levels at SB1+0x2560 and
 *      caught-bit regions OR'd, both bit (n-1); caught only via a caught
 *      bit (lvl>=2 without one stays seen-only), matching the save where
 *      all 6 party nationals are lvl>=2 + caught-bit.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "../core/companion_quetzal.h"

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("[FAIL] "); printf(__VA_ARGS__); printf("\n"); failures++; } \
    else { printf("[OK] "); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* Two-region fake RAM mirroring the harness: EWRAM 0x02000000, IWRAM
 * 0x03000000, plus a small ROM window at 0x08000000 (all zero). */
static uint8_t ewram[0x40000];
static uint8_t iwram[0x8000];
static uint8_t fakerom[0x1000];
static uint8_t fake_rd(void* ctx, uint32_t addr) {
    (void)ctx;
    if (addr >= 0x02000000u && addr < 0x02040000u) return ewram[addr - 0x02000000u];
    if (addr >= 0x03000000u && addr < 0x03008000u) return iwram[addr - 0x03000000u];
    if (addr >= 0x08000000u && addr < 0x08001000u) return fakerom[addr - 0x08000000u];
    return 0;
}
static void put_e(uint32_t addr, uint32_t v, int nbytes) {
    uint32_t o = addr - 0x02000000u;
    for (int i = 0; i < nbytes; i++) ewram[o + i] = (uint8_t)(v >> (8 * i));
}
static void put_i32(uint32_t addr, uint32_t v) {
    uint32_t o = addr - 0x03000000u;
    for (int i = 0; i < 4; i++) iwram[o + i] = (uint8_t)(v >> (8 * i));
}

static void test_text(void) {
    char out[16];
    uint8_t cat[10] = { 0xBD, 0xBB, 0xCE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    gba_comp_decode_gen3_text(cat, sizeof(cat), out, sizeof(out));
    CHECK(strcmp(out, "CAT") == 0, "text CAT (got '%s')", out);
    uint8_t pepe[10] = { 0xE4, 0xD9, 0xE4, 0xD9, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    gba_comp_decode_gen3_text(pepe, sizeof(pepe), out, sizeof(out));
    CHECK(strcmp(out, "pepe") == 0, "text pepe (got '%s')", out);
    uint8_t ice[10] = { 0xDD, 0xD7, 0xD9, 0xE1, 0xD5, 0xE2, 0xFF, 0xFF, 0xFF, 0xFF };
    gba_comp_decode_gen3_text(ice, sizeof(ice), out, sizeof(out));
    CHECK(strcmp(out, "iceman") == 0, "text iceman (got '%s')", out);
    uint8_t ab[10] = { 0xBB, 0x00, 0xBC, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    gba_comp_decode_gen3_text(ab, sizeof(ab), out, sizeof(out));
    CHECK(strcmp(out, "A B") == 0, "text A<sp>B (got '%s')", out);
    uint8_t dg[10] = { 0xA1, 0xAA, 0xAB, 0xBA, 0xB8, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    gba_comp_decode_gen3_text(dg, sizeof(dg), out, sizeof(out));
    CHECK(strcmp(out, "09!/,") == 0, "text digits/punct (got '%s')", out);
}

static void test_mon_stats(void) {
    uint8_t rec[0x68] = {0};
    rec[0x28] = 923 & 0xFF; rec[0x29] = 923 >> 8;
    rec[0x58] = 100;
    rec[0x5A] = 290 & 0xFF; rec[0x5B] = 290 >> 8;
    uint16_t want[5] = {192, 169, 230, 388, 281};
    for (int i = 0; i < 5; i++) {
        rec[0x5C + i*2] = want[i] & 0xFF; rec[0x5D + i*2] = (want[i] >> 8) & 0xFF;
    }
    GBACompMon m;
    bool ok = gba_comp_decode_mon_bytes(rec, sizeof(rec), &m);
    CHECK(ok && m.species == 923 && m.level == 100, "mon species/level");
    CHECK(m.stats[0] == 192 && m.stats[1] == 169 && m.stats[2] == 230 &&
          m.stats[3] == 388 && m.stats[4] == 281,
          "mon stats[0..4] = %u,%u,%u,%u,%u", m.stats[0], m.stats[1], m.stats[2], m.stats[3], m.stats[4]);
}

static void test_dex(void) {
    memset(ewram, 0, sizeof(ewram));
    memset(iwram, 0, sizeof(iwram));
    memset(fakerom, 0, sizeof(fakerom));
    uint32_t sb1 = 0x020244ACu, sb2 = 0x02023E1Cu;
    put_i32(0x030055BCu, sb1);
    put_i32(0x030055C0u, sb2);
    /* money: raw ^ key = 30084 */
    put_e(sb1 + 0x918u, 30084u ^ 0x1234u, 4);
    put_e(sb2 + 0x2Cu, 0x1234u, 4);
    /* dex seen levels: national 282 (i=281) lvl 2; national 1 (i=0) lvl 1;
     * national 468 (i=467) lvl 4 (no caught bit -> seen-only). */
    /* word index i/8, field 3*(i%8) */
    uint32_t o;
    o = sb1 + 0x2560u + (281 / 8) * 4; put_e(o, (uint32_t)2 << (3 * (281 % 8)), 4);
    o = sb1 + 0x2560u + (467 / 8) * 4; put_e(o, (uint32_t)4 << (3 * (467 % 8)), 4);
    o = sb1 + 0x2560u + 0;             put_e(o, (uint32_t)1 << 0, 4);
    /* caught bits: 282 in region 0x3850; 257 (i=256) in region 0x304C;
     * 998 (i=997) in region 0x3254. */
    ewram[(sb1 - 0x02000000u) + 0x3850u + (281 / 8)] |= (uint8_t)(1u << (281 % 8));
    ewram[(sb1 - 0x02000000u) + 0x304Cu + (256 / 8)] |= (uint8_t)(1u << (256 % 8));
    ewram[(sb1 - 0x02000000u) + 0x3254u + (997 / 8)] |= (uint8_t)(1u << (997 % 8));
    /* species-indexed trap: species 923 as national would be i=922 (zero) */
    GBACompState st;
    bool ok = gba_comp_decode(fake_rd, NULL, &st);
    CHECK(ok && st.valid, "dex decode valid");
    CHECK(st.money == 30084, "money=%u", st.money);
    CHECK(st.dex_level[282] == 2, "nat282 caught via bit (lvl=%u)", st.dex_level[282]);
    CHECK(st.dex_level[257] == 2, "nat257 caught via region2 bit (lvl=%u)", st.dex_level[257]);
    CHECK(st.dex_level[998] == 2, "nat998 caught via region3 bit (lvl=%u)", st.dex_level[998]);
    CHECK(st.dex_level[1] == 1, "nat1 seen-only (lvl=%u)", st.dex_level[1]);
    CHECK(st.dex_level[468] == 1, "nat468 lvl4 w/o caught bit -> seen-only (lvl=%u)", st.dex_level[468]);
    CHECK(st.dex_level[923] == 0, "nat923 untouched (species-index trap, lvl=%u)", st.dex_level[923]);
    CHECK(st.dex_seen == 5 && st.dex_caught == 3,
          "counts seen=%d caught=%d (want 5/3)", st.dex_seen, st.dex_caught);
}

int main(void) {
    test_text();
    test_mon_stats();
    test_dex();
    printf(failures ? "FAILURES=%d\n" : "ALL OK\n", failures);
    return failures ? 1 : 0;
}
