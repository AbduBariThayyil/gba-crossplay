#include "companion_quetzal.h"

#include <string.h>

/* ---- guest addresses ---- */
#define ADDR_PARTY_COUNT   0x020235C9u
#define ADDR_PARTY         0x020235CCu
#define ADDR_SB1_PTR       0x030055BCu
#define ADDR_SB2_PTR       0x030055C0u
#define ADDR_GMAIN         0x03002660u
#define ADDR_BATTLE_FLAGS  0x02022FBCu
#define ADDR_BATTLERS_CNT  0x02023044u
#define ADDR_BATTLE_POS    0x0202304Eu
#define ADDR_BATTLE_MONS   0x0202305Cu
#define ADDR_ENEMY_PARTY   0x02023AACu

#define MON_SIZE           0x68u
#define BATTLE_MON_SIZE    0x60u
#define IN_BATTLE_OFF      0x439u
#define POS_OFF            0x470u
#define MONEY_OFF          0x918u
#define ENC_KEY_OFF        0x2Cu
#define TRAINER_FLAG_START 0x500u
#define FLAG_BANK2_OFF     0x2F2Cu
#define FLAG_BANK2_FIRST   0x1000u
#define DEX_SEEN_OFF       0x2560u
#define DEX_CAUGHT_OFFS    { 0x3850u, 0x304Cu, 0x3254u }
#define DEX_BYTES          150
#define BAG_OFF            0x940u
#define BAG_MID_OFF        0x29D8u
#define BAG_TAIL_OFF       0x3535u
#define BAG_LISTS          0x09201A00u
#define BAG_COUNTS         0x09201A2Cu
#define BAG_MAX_ENTRIES    0x5BC

static uint16_t rd16(GBACompReadFn r, void* c, uint32_t a) {
    return (uint16_t)(r(c, a) | ((uint16_t)r(c, a + 1) << 8));
}
static uint32_t rd32(GBACompReadFn r, void* c, uint32_t a) {
    return (uint32_t)r(c, a) | ((uint32_t)r(c, a + 1) << 8) |
           ((uint32_t)r(c, a + 2) << 16) | ((uint32_t)r(c, a + 3) << 24);
}

bool gba_comp_is_shiny(uint32_t personality, uint32_t ot_id) {
    uint32_t v = ((personality >> 16) ^ (personality & 0xFFFFu) ^
                  (ot_id >> 16) ^ (ot_id & 0xFFFFu));
    return v < 8;
}

const char* gba_comp_status_label(uint32_t status1) {
    if (status1 & (1u << 4)) return "TOX";
    if (status1 & (1u << 3)) return "PSN";
    if (status1 & (1u << 5)) return "BRN";
    if (status1 & (1u << 6)) return "FRZ";
    if (status1 & (1u << 7)) return "PAR";
    return "";
}

void gba_comp_decode_gen3_text(const uint8_t* in, size_t max_len, char* out, size_t out_size) {
    if (!out || out_size == 0) return;
    size_t n = 0;
    for (size_t i = 0; i < max_len && n + 1 < out_size; i++) {
        uint8_t b = in[i];
        if (b == 0xFF) break;
        char ch = '?';
        if (b == 0x00) ch = ' ';
        else if (b >= 0xBB && b <= 0xBB + 25) ch = (char)('A' + (b - 0xBB));
        else if (b >= 0xD5 && b <= 0xD5 + 25) ch = (char)('a' + (b - 0xD5));
        else if (b >= 0xA1 && b <= 0xAA) ch = (char)('0' + (b - 0xA1));
        else if (b == 0xBA) ch = '/';
        else if (b == 0xAB) ch = '!';
        else if (b == 0xAC) ch = '?';
        else if (b == 0xAD) ch = '.';
        else if (b == 0xAE) ch = '-';
        else if (b == 0xB8) ch = ',';
        else if (b == 0xB4) ch = '\'';
        else if (b == 0x1B) ch = 'e';
        else if (b == 0xB5 || b == 0xB6) ch = ' ';
        out[n++] = ch;
    }
    out[n] = '\0';
}

bool gba_comp_decode_mon_bytes(const uint8_t* rec, size_t len, GBACompMon* out) {
    if (!rec || !out || len < MON_SIZE) return false;
    memset(out, 0, sizeof(*out));
    out->personality = (uint32_t)rec[0] | ((uint32_t)rec[1] << 8) |
                       ((uint32_t)rec[2] << 16) | ((uint32_t)rec[3] << 24);
    uint32_t ot_id = (uint32_t)rec[4] | ((uint32_t)rec[5] << 8) |
                     ((uint32_t)rec[6] << 16) | ((uint32_t)rec[7] << 24);
    const uint8_t* box = rec + 0x28;
    out->species = (uint16_t)(box[0] | (box[1] << 8));
    out->held_item = (uint16_t)(box[2] | (box[3] << 8));
    const uint8_t* atk = box + 0x0C; /* rec + 0x34 */
    for (int i = 0; i < 4; i++) {
        out->moves[i] = (uint16_t)(atk[i * 2] | (atk[i * 2 + 1] << 8));
        out->pp[i] = atk[8 + i];
    }
    const uint8_t* evs = box + 0x18; /* rec + 0x40 */
    for (int i = 0; i < 6; i++) out->evs[i] = evs[i];
    const uint8_t* ivs = box + 0x28; /* rec + 0x50 */
    out->iv_word = (uint32_t)ivs[0] | ((uint32_t)ivs[1] << 8) |
                   ((uint32_t)ivs[2] << 16) | ((uint32_t)ivs[3] << 24);
    out->is_egg = (out->iv_word >> 30) & 1u;
    out->ability_slot = (int)((out->iv_word >> 31) & 1u);
    out->level = rec[0x58];
    out->max_hp = (uint16_t)(rec[0x5A] | (rec[0x5B] << 8));
    uint16_t hp_raw = (uint16_t)(rec[0x23] | (rec[0x24] << 8));
    out->hp = (uint16_t)(hp_raw & 0x3FFu);
    uint32_t status_word = (uint32_t)rec[0x24] | ((uint32_t)rec[0x25] << 8) |
                           ((uint32_t)rec[0x26] << 16) | ((uint32_t)rec[0x27] << 24);
    out->status1 = (status_word >> 2) & 0xFFFu;
    for (int i = 0; i < 5; i++) {
        out->stats[i] = (uint16_t)(rec[0x5C + i * 2] | (rec[0x5D + i * 2] << 8));
    }
    gba_comp_decode_gen3_text(rec + 0x08, 10, out->nickname, sizeof(out->nickname));
    out->nature = (int)(out->personality % 25u);
    out->is_shiny = gba_comp_is_shiny(out->personality, ot_id);
    return out->species != 0;
}

static void read_bag4(GBACompReadFn r, void* c, uint32_t sb1, uint32_t sb2,
                      GBACompBagItem* bag, int* count) {
    *count = 0;
    uint32_t key = rd32(r, c, sb2 + ENC_KEY_OFF) & 0x3FFFu;
    /* Virtual stream: bytes 0..0xC07 at sb1+0x940, 0xC08..0x10DF at
     * sb1+0x29D8 (offsets from 0xC08), rest at sb1+0x3535+0x4D8. */
    uint8_t head[0xC08];
    uint8_t mid[0x4D8];
    uint8_t tail[0x400];
    for (int i = 0; i < (int)sizeof(head); i++) head[i] = r(c, sb1 + BAG_OFF + (uint32_t)i);
    for (int i = 0; i < (int)sizeof(mid); i++) mid[i] = r(c, sb1 + BAG_MID_OFF + (uint32_t)i);
    for (int i = 0; i < (int)sizeof(tail); i++) tail[i] = r(c, sb1 + BAG_TAIL_OFF + 0x4D8u + (uint32_t)i);
    #define BAGBYTE(o) ((o) < 0xC08 ? head[o] : (((o) - 0xC08) < 0x4D8 ? mid[(o) - 0xC08] : tail[(o) - 0xC08 - 0x4D8]))
    if (BAGBYTE(0) != 'B' || BAGBYTE(1) != 'A' || BAGBYTE(2) != 'G' || BAGBYTE(3) != '4' || BAGBYTE(4) != 4) {
        return;
    }
    uint8_t bag_idx = BAGBYTE(5);
    if (bag_idx > 2) return;
    uint16_t lists[11];
    uint16_t counts[11];
    for (int i = 0; i < 11; i++) {
        lists[i] = (uint16_t)rd32(r, c, BAG_LISTS + (uint32_t)i * 4);
        counts[i] = rd16(r, c, BAG_COUNTS + (uint32_t)i * 2);
    }
    (void)lists; /* pointer table read below cell-by-cell; kept for clarity */
    #undef BAGBYTE
    #define BAGBYTE(o) ((o) < 0xC08 ? head[o] : (((o) - 0xC08) < 0x4D8 ? mid[(o) - 0xC08] : tail[(o) - 0xC08 - 0x4D8]))
    #define BAGU16(o) (BAGBYTE(o) | (BAGBYTE((o) + 1) << 8))

    int n = (bag_idx == 0) ? 0 : BAGU16(0x10 + 2 * (10 * (int)bag_idx - 1));
    for (int p = 0; p < 10; p++) {
        int end = BAGU16(0x10 + 2 * (10 * (int)bag_idx + p));
        while (n < end && n < BAG_MAX_ENTRIES && *count < GBA_COMP_MAX_BAG) {
            int bit = 0x300 * 8 + 22 * n;
            uint32_t v = 0;
            for (int k = 0; k < 4; k++) {
                v |= (uint32_t)BAGBYTE((bit >> 3) + k) << (8 * k);
            }
            uint32_t e = (v >> (bit & 7)) & 0x3FFFFFu;
            uint32_t list_ptr = rd32(r, c, BAG_LISTS + (uint32_t)p * 4);
            int idx = (int)(e & 0xFFu);
            uint16_t id = 0;
            if (idx < counts[p]) id = rd16(r, c, list_ptr + 2u * (uint32_t)idx);
            if (id != 0) {
                bag[*count].id = id;
                bag[*count].qty = ((e >> 8) ^ key) & 0x3FFFu;
                (*count)++;
            }
            n++;
        }
    }
    int nkeys = BAGBYTE(8 + bag_idx);
    if (nkeys > 128) nkeys = 128;
    for (int j = 0; j < nkeys && *count < GBA_COMP_MAX_BAG; j++) {
        int idx = BAGBYTE(0x100 + 128 * (int)bag_idx + j) & 0x7F;
        uint32_t list_ptr = rd32(r, c, BAG_LISTS + 10u * 4);
        uint16_t id = 0;
        if (idx < counts[10]) id = rd16(r, c, list_ptr + 2u * (uint32_t)idx);
        if (id != 0) {
            bag[*count].id = id;
            bag[*count].qty = 1;
            (*count)++;
        }
    }
    #undef BAGU16
    #undef BAGBYTE
}

bool gba_comp_trainer_defeated(const GBACompState* st, int trainer_id) {
    if (!st || !st->valid || trainer_id < 0) return false;
    int flag = (int)TRAINER_FLAG_START + trainer_id;
    if (flag < 0xE99) {
        return (st->flags_low[flag / 8] >> (flag % 8)) & 1u;
    }
    if (flag >= (int)FLAG_BANK2_FIRST && flag < (int)FLAG_BANK2_FIRST + 0x2000) {
        int f = flag - (int)FLAG_BANK2_FIRST;
        return (st->flags_high[f / 8] >> (f % 8)) & 1u;
    }
    return false;
}

bool gba_comp_decode(GBACompReadFn read, void* ctx, GBACompState* out) {
    if (!read || !out) return false;
    memset(out, 0, sizeof(*out));

    uint32_t sb1 = rd32(read, ctx, ADDR_SB1_PTR);
    uint32_t sb2 = rd32(read, ctx, ADDR_SB2_PTR);
    if (sb1 < 0x02000000u || sb1 >= 0x04000000u || sb2 < 0x02000000u || sb2 >= 0x04000000u) {
        return false;
    }
    out->valid = true;

    /* Position */
    out->x = rd16(read, ctx, sb1 + POS_OFF);
    out->y = rd16(read, ctx, sb1 + POS_OFF + 2);
    out->map_group = read(ctx, sb1 + POS_OFF + 4);
    out->map_num = read(ctx, sb1 + POS_OFF + 5);

    /* Money */
    out->money = rd32(read, ctx, sb1 + MONEY_OFF) ^ rd32(read, ctx, sb2 + ENC_KEY_OFF);
    if (out->money > 9999999u) out->money = 0;

    /* Flags (trainer-defeated + guide next-boss) */
    for (int i = 0; i < (int)sizeof(out->flags_low); i++) {
        out->flags_low[i] = read(ctx, sb1 + (uint32_t)i);
    }
    for (int i = 0; i < (int)sizeof(out->flags_high); i++) {
        out->flags_high[i] = read(ctx, sb1 + FLAG_BANK2_OFF + (uint32_t)i);
    }

    /* Party */
    int pc = read(ctx, ADDR_PARTY_COUNT);
    if (pc > GBA_COMP_MAX_PARTY) pc = GBA_COMP_MAX_PARTY;
    out->party_count = 0;
    for (int i = 0; i < pc; i++) {
        uint8_t rec[MON_SIZE];
        uint32_t base = ADDR_PARTY + (uint32_t)i * MON_SIZE;
        for (uint32_t j = 0; j < MON_SIZE; j++) rec[j] = read(ctx, base + j);
        GBACompMon m;
        if (gba_comp_decode_mon_bytes(rec, sizeof(rec), &m)) {
            out->party[out->party_count++] = m;
        }
    }

    /* Bag */
    read_bag4(read, ctx, sb1, sb2, out->bag, &out->bag_count);

    /* Dex: 3-bit seen levels at SB1+0x2560, NATIONAL-indexed (n-1).
     * Caught bits: per-region arrays OR'd, also national-indexed.
     * Verified on the counter-102 save: all 6 party nationals are
     * lvl>=2 + caught-bit; lvl>=2-without-caught-bit = 0 cases. seencount
     * = lvl>=1 over n=1..1034; caughtcount = caught-bit over n=1..1034. */
    static const uint32_t caught_offs[3] = DEX_CAUGHT_OFFS;
    uint8_t caught_a[DEX_BYTES], caught_b[DEX_BYTES], caught_c[DEX_BYTES];
    uint8_t* caughts[3] = { caught_a, caught_b, caught_c };
    for (int rgi = 0; rgi < 3; rgi++) {
        for (int i = 0; i < DEX_BYTES; i++) caughts[rgi][i] = read(ctx, sb1 + caught_offs[rgi] + (uint32_t)i);
    }
    for (int n = 1; n <= 1034; n++) {
        int i = n - 1;
        uint32_t w = rd32(read, ctx, sb1 + DEX_SEEN_OFF + (uint32_t)(i / 8) * 4u);
        int lvl = (int)((w >> (3 * (i % 8))) & 7u);
        bool caught_bit = i / 8 < DEX_BYTES && (((caught_a[i / 8] >> (i % 8)) & 1u) ||
                          ((caught_b[i / 8] >> (i % 8)) & 1u) ||
                          ((caught_c[i / 8] >> (i % 8)) & 1u));
        if (caught_bit) lvl = 2;
        else if (lvl > 1) lvl = 1; /* lvl>=2 w/o caught-bit: unverified, seen-only */
        out->dex_level[n] = (uint8_t)lvl;
        if (lvl >= 1) out->dex_seen++;
        if (lvl >= 2) out->dex_caught++;
    }

    /* Battle */
    out->in_battle = read(ctx, ADDR_GMAIN + IN_BATTLE_OFF) != 0;
    uint32_t type_flags = rd32(read, ctx, ADDR_BATTLE_FLAGS);
    out->is_trainer_battle = (type_flags & 0x08u) != 0;
    out->battlers_count = read(ctx, ADDR_BATTLERS_CNT);
    if (out->battlers_count > GBA_COMP_BATTLE_SLOTS) out->battlers_count = GBA_COMP_BATTLE_SLOTS;
    for (int slot = 0; slot < out->battlers_count; slot++) {
        uint8_t rec[BATTLE_MON_SIZE];
        uint32_t base = ADDR_BATTLE_MONS + (uint32_t)slot * BATTLE_MON_SIZE;
        for (uint32_t j = 0; j < BATTLE_MON_SIZE; j++) rec[j] = read(ctx, base + j);
        GBACompBattleMon* bm = &out->battle[slot];
        memset(bm, 0, sizeof(*bm));
        bm->species = (uint16_t)(rec[0x00] | (rec[0x01] << 8));
        out->battle_species_present[slot] = bm->species != 0;
        if (bm->species == 0) continue;
        for (int i = 0; i < 4; i++) {
            bm->moves[i] = (uint16_t)(rec[0x0C + i * 2] | (rec[0x0D + i * 2] << 8));
            bm->pp[i] = rec[0x25 + i];
        }
        bm->type1 = rec[0x22];
        bm->type2 = rec[0x23];
        bm->hp = (uint16_t)(rec[0x2A] | (rec[0x2B] << 8));
        bm->level = rec[0x2C];
        bm->max_hp = (uint16_t)(rec[0x2E] | (rec[0x2F] << 8));
        bm->item = (uint16_t)(rec[0x30] | (rec[0x31] << 8));
        bm->status1 = (uint32_t)rec[0x50] | ((uint32_t)rec[0x51] << 8) |
                      ((uint32_t)rec[0x52] << 16) | ((uint32_t)rec[0x53] << 24);
        bm->personality = (uint32_t)rec[0x4C] | ((uint32_t)rec[0x4D] << 8) |
                          ((uint32_t)rec[0x4E] << 16) | ((uint32_t)rec[0x4F] << 24);
        bm->ot_id = (uint32_t)rec[0x58] | ((uint32_t)rec[0x59] << 8) |
                    ((uint32_t)rec[0x5A] << 16) | ((uint32_t)rec[0x5B] << 24);
        bm->ability = (uint16_t)(rec[0x20] | (rec[0x21] << 8));
        for (int i = 0; i < 5; i++) {
            bm->stats[i] = (uint16_t)(rec[0x16 + i * 2] | (rec[0x17 + i * 2] << 8));
        }
        for (int i = 0; i < 7; i++) bm->stages[i] = (int8_t)rec[0x19 + i];
        bm->is_shiny = gba_comp_is_shiny(bm->personality, bm->ot_id);
    }
    /* Enemy party (trainer whole team; wild = encounter mon) */
    out->enemy_count = 0;
    int ec = 6;
    for (int i = 0; i < ec; i++) {
        uint8_t rec[MON_SIZE];
        uint32_t base = ADDR_ENEMY_PARTY + (uint32_t)i * MON_SIZE;
        for (uint32_t j = 0; j < MON_SIZE; j++) rec[j] = read(ctx, base + j);
        GBACompMon m;
        if (gba_comp_decode_mon_bytes(rec, sizeof(rec), &m)) {
            out->enemy_party[out->enemy_count++] = m;
        }
    }

    return true;
}
