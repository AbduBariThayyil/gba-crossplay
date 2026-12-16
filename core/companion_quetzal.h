#ifndef GBA_COMPANION_QUETZAL_H
#define GBA_COMPANION_QUETZAL_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/*
 * Read-only RAM decoding for the Moemon Quetzal (Alpha 9 v1, SHA1
 * c108cec7...994e7 - the build refs/Quetzal.gba in the Forge repo matches)
 * live companion. All decoding is done against an address->byte callback,
 * so the same code runs against a live emulator frame (mGBA RAM arrays)
 * and against a plain snapshot buffer in tests.
 *
 * Layout facts (verified headless against the ROM by behaviour + the
 * Forge's own verified extractor):
 *  - Party: 104-byte plaintext struct Pokemon at gPlayerParty 0x020235CC,
 *    count byte at 0x020235C9. HP is 10 bits at +0x23, status1 the u32 at
 *    +0x24 >> 2 & 0xFFF. Substructs plain from +0x28: growth (species u16,
 *    held item u16, exp u32), attacks at +0x34 (moves u16 x4, PP bytes),
 *    EVs at +0x40, IV word at +0x50 (bit30 = egg, bit31 = ability slot 1),
 *    level +0x58, maxHP u16 +0x5A, stats u16[5] at +0x5C (Atk..Spd).
 *    Nature = PID % 25. Nickname 10 bytes at +0x08 (Gen3 text, 0xFF
 *    terminated; cf. refs/pokeemerald/charmap.txt + src/save.ts).
 *  - SaveBlock1 pointer at 0x030055BC, SaveBlock2 at 0x030055C0 (IWRAM).
 *    Player pos at SB1+0x470: x u16, y u16, mapGroup u8, mapNum u8.
 *    Money at SB1+0x918 XOR u32 at SB2+0x2C. Trainer-defeated flags:
 *    TRAINER_FLAGS_START = 0x500, flag word = SB1 + (id/8) for id < 0xE99,
 *    bank at SB1+0x2F2C for ids 0x1000..0x2FFF.
 *  - Dex: seen = 3-bit levels at SB1+0x2560 (150 u32 words, 8 per word,
 *    level >= 1 seen) indexed by NATIONAL dex number (n-1), NOT species
 *    id. Caught = per-region bit arrays at SB1+0x3850 / 0x304C / 0x3254
 *    (150 bytes each, OR'd), also national-indexed. A national counts
 *    caught if its caught bit is set in any region; seen-nat with lvl>=2
 *    but no caught bit does not occur on the verified save (0 cases) and
 *    stays seen-only here until proven otherwise. The core reader stores
 *    dex_level by NATIONAL number (see GBACompState); the Linux UI maps
 *    national -> representative species via the wiki sidecar for display
 *    (forms share a national number and share its status).
 *  - Bag: "BAG4" record at SB1+0x940 (see read_bag below).
 *  - Battle: gMain 0x03002660, inBattle byte at +0x439.
 *    gBattleTypeFlags u32 at 0x02022FBC (bit 0x08 = trainer battle).
 *    gBattlersCount at 0x02023044, gBattlerPartyIndexes at 0x02023046,
 *    gBattlerPositions at 0x0202304E. gBattleMons at 0x0202305C:
 *    expansion BattlePokemon (species u16 +0x00, moves +0x0C, types
 *    +0x22/+0x23, PP +0x25, HP +0x2A, level +0x2C, maxHP +0x2E,
 *    item +0x30, status1 u32 +0x50, personality +0x4C, otId +0x58).
 *    gEnemyParty at 0x02023AAC (same 104-byte party struct layout).
 */

typedef uint8_t (*GBACompReadFn)(void* ctx, uint32_t addr);

#define GBA_COMP_MAX_PARTY 6
#define GBA_COMP_MAX_BAG 512
#define GBA_COMP_BATTLE_SLOTS 4

typedef struct {
    uint32_t personality;
    uint16_t species;     /* ROM internal species id */
    uint16_t held_item;
    uint16_t moves[4];
    uint8_t pp[4];
    uint8_t evs[6];
    uint32_t iv_word;
    uint8_t level;
    uint16_t hp;
    uint16_t max_hp;
    uint16_t stats[5];    /* Atk, Def, Spe, SpA, SpD (u16s at +0x5C) */
    uint32_t status1;
    char nickname[11];
    bool is_egg;
    bool is_shiny;
    int ability_slot;     /* 0 or 1, from IV-word bit 31 */
    int nature;           /* 0..24 */
} GBACompMon;

typedef struct {
    uint16_t id;
    uint32_t qty;
} GBACompBagItem;

typedef struct {
    uint16_t species;     /* ROM internal species id */
    uint8_t level;
    uint8_t type1;
    uint8_t type2;
    uint16_t hp;
    uint16_t max_hp;
    uint16_t moves[4];
    uint8_t pp[4];
    uint32_t status1;
    uint16_t item;
    uint32_t personality;
    uint32_t ot_id;
    uint16_t stats[5];    /* Atk, Def, Spe, SpA, SpD */
    int8_t stages[7];     /* Atk, Def, Spe, SpA, SpD, Acc, Eva (6 = neutral) */
    uint16_t ability;
    bool is_shiny;
} GBACompBattleMon;

typedef struct {
    bool valid;
    bool in_battle;
    bool is_trainer_battle;
    uint8_t battlers_count;
    /* Player position / map */
    uint16_t x;
    uint16_t y;
    uint8_t map_group;
    uint8_t map_num;
    uint32_t money;
    /* Party */
    GBACompMon party[GBA_COMP_MAX_PARTY];
    int party_count;
    /* Bag */
    GBACompBagItem bag[GBA_COMP_MAX_BAG];
    int bag_count;
    /* Dex by NATIONAL number: dex_level[n] for n=1..1034. */
    uint8_t dex_level[1035]; /* 0 unseen, 1 seen, 2 caught */
    int dex_seen;
    int dex_caught;
    /* Battle */
    GBACompBattleMon battle[GBA_COMP_BATTLE_SLOTS];
    uint8_t battle_species_present[GBA_COMP_BATTLE_SLOTS];
    GBACompMon enemy_party[GBA_COMP_MAX_PARTY];
    int enemy_count;
    /* Trainer-defeated flags (raw copy of first flag bank + 0x1000 bank) */
    uint8_t flags_low[0x1D3];
    uint8_t flags_high[0x2000 / 8];
} GBACompState;

/* Decode the whole live state. read() must return guest-RAM bytes for
 * addresses 0x02000000..0x03FFFFFF (EWRAM+IWRAM) and ROM bytes for
 * 0x08000000+ (bag item-id lists live in ROM). Returns false if the game
 * does not look loaded (save blocks not yet up). */
bool gba_comp_decode(GBACompReadFn read, void* ctx, GBACompState* out);

/* True if the defeated-flag for a trainer id is set. Trainer ids follow
 * the ROM table convention (ROXANNE_1 = 265). */
bool gba_comp_trainer_defeated(const GBACompState* st, int trainer_id);

/* Decode one 104-byte party record from a raw byte buffer. */
bool gba_comp_decode_mon_bytes(const uint8_t* rec, size_t len, GBACompMon* out);

/* Decode a Gen3 text field (nickname, 10 bytes, 0xFF-terminated) using the
 * ASCII-compatible subset of the Gen3 charmap. Unknown bytes become '?'. */
void gba_comp_decode_gen3_text(const uint8_t* in, size_t max_len, char* out, size_t out_size);

/* Shiny check for Gen3: ((pid >> 16) ^ pid) ^ (otId >> 16) ^ otId < 8. */
bool gba_comp_is_shiny(uint32_t personality, uint32_t ot_id);

/* Battle status1 -> short label ("", "PSN", "BRN", "FRZ", "PAR", "TOX"). */
const char* gba_comp_status_label(uint32_t status1);

#endif /* GBA_COMPANION_QUETZAL_H */
