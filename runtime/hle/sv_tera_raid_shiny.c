// Pokémon Scarlet & Violet 4.0.0: Tera Raid Shiny Cheat (setting `sv_tera_raid_shiny`, off by default; launcher:
// Cheats > Shiny Cheats). Normal Paldea Tera Raids only (docs/investigations/SHINY-RATE.md 3.18).
//
// PKHeX checks a raid Pokémon by regenerating it from its seed (EncounterTera9: RollCount 1; Encounter9RNG.IsMatch;
// Tera9RNG.IsMatchStarChoice / IsMatchTeraType): EC, fake ID, PID, IVs, ability, gender, nature, size and Tera all
// come from the seed in a fixed order, and the seed's first two draws must pick the same stars and the same encounter.
// So no field can be changed after the generation, and extra PID rolls are illegal. What this does instead is pick,
// BEFORE the generation, another seed whose whole Pokémon is the game's own for that seed:
//   - a star draw (draw 1, NextInt(100)) that gives the same stars as the den's own in EVERY story-progress row of
//     raid_difficulty_lottery, under both the inclusive (<=, PKHeX's) and the exclusive comparison: the player's row
//     is never needed, the stars are the same whichever it is;
//   - same encounter (draw 2, NextInt(total of that star table for this game version), the same entry);
//   - same Tera type (gem Random: a fresh Xoroshiro(seed).NextInt(18));
//   - a shiny PID on the first and only roll (EC, fake ID, PID: three next32 draws, xor < 16).
// The den's seed in the save is never written: the substitute goes only into the generator's spec (sp+0x10 in the
// builder f_7001878778, site 0x70018788a8: str x26, [sp, #0x10], the only store of the seed; read only by the
// generator: f_700160e108, the next call, reads spec+0x10 only when its 8th argument is set, false in the crystal
// script).
//
// Eligible only when all of these hold (anything else: the game's own seed, unchanged):
//   - the option is on and the network is off (settings net_enabled false: offline, no shared generation);
//   - the seed is < 2^32 and is the seed of exactly ONE enabled record of the Paldea raid block (0xCAAC8800, captured
//     at its load / save) and that record's flags (+0x18) are 0: not black (1), not event (>= 2). Kitakami and
//     Blueberry dens live in other blocks: never matched;
//   - the spec the game just filled (species +0x28, form +0x2a, level +0x2e) is the entry the seed itself picks, in
//     the star table its level belongs to (levels 12/20/35/45/75 for 1..5 stars; unique per table), with gem Random;
//   - the raid tables (cache/sv_raid_tables.txt, made from the player's own game by zaprompts --raid-tables) loaded
//     and their per-star totals equal to PKHeX's (5800/5300/7400/8800 or 8700/9100).
// NPC partners use another builder (f_7001905ce0, shiny-lock mode) and never reach the site.
#include "../rt.h"
#include "../settings.h"
#include "../platform.h"
#include "sv_tera_raid_shiny.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XORO_CONST 0x82A2B175229D6A5Bull

static inline uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
typedef struct { uint64_t s0, s1; } Xoro;
static inline Xoro xoro(uint32_t seed) { Xoro r = {seed, XORO_CONST}; return r; }
static inline uint64_t xoro_next(Xoro *r) {
    uint64_t s0 = r->s0, s1 = r->s1, res = s0 + s1;
    s1 ^= s0;
    r->s0 = rotl(s0, 24) ^ s1 ^ (s1 << 16);
    r->s1 = rotl(s1, 37);
    return res;
}
static inline uint64_t xoro_int(Xoro *r, uint64_t n) {  // NextInt(n): masked to the next power of two, redrawn
    uint64_t m = n - 1;
    m |= m >> 1; m |= m >> 2; m |= m >> 4; m |= m >> 8; m |= m >> 16; m |= m >> 32;
    uint64_t v;
    do v = xoro_next(r) & m; while (v >= n);
    return v;
}

const char *rt_sv_tera_status_name(int st) {
    switch (st) {
    case SV_TERA_SUBSTITUTED: return "substituted";
    case SV_TERA_ALREADY_SHINY: return "already-shiny";
    case SV_TERA_NO_STARS: return "no-star-table-for-level";
    case SV_TERA_NOT_ENTRY: return "seed-does-not-pick-this-entry";
    case SV_TERA_GEM: return "gem-not-random";
    case SV_TERA_NONE_FOUND: return "no-substitute";
    case SV_TERA_SEED_RANGE: return "seed-over-32-bits";
    default: return "?";
    }
}

int rt_sv_tera_star_table(const SvRaidTables *t, uint8_t level) {
    int found = -1;
    for (int s = 0; s < SV_RAID_STARS; s++)
        for (int i = 0; i < t->n[s]; i++)
            if (t->e[s][i].level == level) {
                if (found >= 0 && found != s) return -1;  // (a level in two tables: ambiguous)
                found = s;
            }
    return found;
}

uint32_t rt_sv_tera_total(const SvRaidTables *t, int s, int violet) {
    uint32_t sum = 0;
    for (int i = 0; i < t->n[s]; i++) {
        const SvRaidEnc *e = &t->e[s][i];
        if (e->romver == 0 || e->romver == (violet ? 2 : 1)) sum += e->rate;
    }
    return sum;
}

// the stars a draw gives in one row: the first slot whose cumulative rate is >= the draw (inclusive, as PKHeX and the
// logged raids: 70 -> 3 stars at 20/20/30/30) or > it (exclusive: checked too, so the rule doesn't matter here)
int rt_sv_tera_stars_of(const SvRaidTables *t, int row, uint32_t r, int inclusive) {
    uint32_t cum = 0;
    for (int i = 0; i < t->slots[row]; i++) {
        cum += t->slot_rate[row][i];
        if (inclusive ? r <= cum : r < cum) return t->slot_stars[row][i];
    }
    return t->slots[row] ? t->slot_stars[row][t->slots[row] - 1] : -1;
}

int rt_sv_tera_same_stars(const SvRaidTables *t, uint32_t a, uint32_t b) {
    if (t->rows != SV_RAID_ROWS) return 0;
    for (int row = 0; row < t->rows; row++)
        for (int inc = 0; inc < 2; inc++)
            if (rt_sv_tera_stars_of(t, row, a, inc) != rt_sv_tera_stars_of(t, row, b, inc)) return 0;
    return 1;
}

// draw 2 -> the entry index, as the game and PKHeX pick it: the first available entry (file order) whose
// [min, min + rate) holds the draw; -1 if none (can't happen with a matching total)
static int entry_for(const SvRaidTables *t, int s, int violet, uint32_t r) {
    uint32_t min = 0;
    for (int i = 0; i < t->n[s]; i++) {
        const SvRaidEnc *e = &t->e[s][i];
        if (!(e->romver == 0 || e->romver == (violet ? 2 : 1))) continue;
        if (r - min < e->rate) return i;
        min += e->rate;
    }
    return -1;
}

void rt_sv_tera_describe(uint32_t seed, const SvRaidTables *t, int s, int violet, SvTeraSeedInfo *o) {
    Xoro r = xoro(seed);
    o->star_rand = (uint32_t)xoro_int(&r, 100);
    uint32_t tot = rt_sv_tera_total(t, s, violet);
    o->rate_rand = tot ? (uint32_t)xoro_int(&r, tot) : 0;
    o->entry = tot ? entry_for(t, s, violet, o->rate_rand) : -1;
    Xoro r2 = xoro(seed);
    o->tera = (uint8_t)xoro_int(&r2, 18);
    Xoro g = xoro(seed);  // the generator, RollCount 1: EC, fake ID, PID (NextInt(0xFFFFFFFF) each)
    o->ec = (uint32_t)xoro_int(&g, 0xFFFFFFFFull);
    o->fake_id = (uint32_t)xoro_int(&g, 0xFFFFFFFFull);
    o->pid = (uint32_t)xoro_int(&g, 0xFFFFFFFFull);
    uint32_t x = (o->fake_id >> 16) ^ (o->fake_id & 0xFFFF) ^ (o->pid >> 16) ^ (o->pid & 0xFFFF);
    o->shiny = x < 16;
}

int rt_sv_tera_pick(const SvRaidTables *t, int violet, uint64_t seed64, uint16_t species, uint16_t form,
                    uint8_t level, uint32_t *out, SvTeraSeedInfo *orig_info, uint32_t *tried) {
    if (tried) *tried = 0;
    if (seed64 >> 32) return SV_TERA_SEED_RANGE;
    uint32_t seed = (uint32_t)seed64;
    int s = rt_sv_tera_star_table(t, level);
    if (s < 0 || s >= 5) return SV_TERA_NO_STARS;  // (6 stars: black raids only; excluded by the flags anyway)
    SvTeraSeedInfo o;
    rt_sv_tera_describe(seed, t, s, violet, &o);
    if (orig_info) *orig_info = o;
    if (o.entry < 0) return SV_TERA_NOT_ENTRY;
    const SvRaidEnc *e = &t->e[s][o.entry];
    if (e->species != species || e->form != form || e->level != level) return SV_TERA_NOT_ENTRY;
    if (e->gem != 1) return SV_TERA_GEM;
    if (o.shiny) return SV_TERA_ALREADY_SHINY;
    // (the seed's own stars must be possible: some row maps its draw to this table's stars)
    int possible = 0;
    for (int row = 0; row < t->rows; row++) possible |= rt_sv_tera_stars_of(t, row, o.star_rand, 1) == s + 1;
    if (!possible) return SV_TERA_NOT_ENTRY;
    // A fresh generator's first output is (seed + 0x229D6A5B) mod 2^64; its low 7 bits v fix the Tera type when
    // v & 31 < 18 (NextInt(18) takes it with no redraw) and, when v < 100, the star draw too (v itself). So only the
    // 2^25-seed stripes of these v can match: v < 100 with the same Tera and the same stars in every row, then
    // v >= 100 with the same Tera (the star draw is redrawn from the next output and checked). Each stripe is walked
    // from a point fixed by the den's seed (the same den always gets the same substitute), every candidate in full.
    uint32_t k0 = (seed >> 7) & 0x1FFFFFF;
    for (uint32_t v = 0; v < 128; v++) {
        if ((v & 31) != o.tera || (v < 100 && !rt_sv_tera_same_stars(t, v, o.star_rand))) continue;
        uint32_t low = (v - (uint32_t)(XORO_CONST & 0x7F)) & 0x7F;
        for (uint32_t i = 0; i < (1u << 25); i++) {
            uint32_t c = (((k0 + i) & 0x1FFFFFF) << 7) | low;
            if (c == seed) continue;
            if (tried) (*tried)++;
            Xoro g = xoro(c);  // shiny first: the cheapest filter (1/4096)
            (void)xoro_int(&g, 0xFFFFFFFFull);  // (EC)
            uint32_t id = (uint32_t)xoro_int(&g, 0xFFFFFFFFull), pid = (uint32_t)xoro_int(&g, 0xFFFFFFFFull);
            if (((id >> 16) ^ (id & 0xFFFF) ^ (pid >> 16) ^ (pid & 0xFFFF)) >= 16) continue;
            SvTeraSeedInfo ci;
            rt_sv_tera_describe(c, t, s, violet, &ci);
            if (!rt_sv_tera_same_stars(t, ci.star_rand, o.star_rand) || ci.entry != o.entry || ci.tera != o.tera ||
                !ci.shiny)
                continue;
            *out = c;
            return SV_TERA_SUBSTITUTED;
        }
    }
    return SV_TERA_NONE_FOUND;
}

// ---- tables: cache/sv_raid_tables.txt ("svraid 1", then "<stars> <romver> <rate> <species> <form> <level> <gem>" per
// entry, in file order per star table; tools/za/sv_raid_tables.py)
static const uint32_t k_total[SV_RAID_STARS][2] = {  // PKHeX EncounterTera9 GetRateTotalBaseSL / VL
    {5800, 5800}, {5300, 5300}, {7400, 7400}, {8800, 8700}, {9100, 9100}, {6500, 6500}};

int rt_sv_tera_tables_parse(SvRaidTables *t, const char *text, char *why, size_t why_n) {
    memset(t, 0, sizeof *t);
    const char *p = text;
    if (strncmp(p, "svraid 1\n", 9)) { snprintf(why, why_n, "bad header"); return 0; }
    p += 9;
    while (*p) {
        int s, rv, rate, sp, fm, lv, gem, used = 0;
        if (*p == 'd') {
            int row, st, rt;
            if (sscanf(p, "d %d %d %d%n", &row, &st, &rt, &used) != 3 || row < 1 || row > SV_RAID_ROWS ||
                (row != t->rows && row != t->rows + 1) || st < 1 || st > SV_RAID_STARS || rt < 0 || rt > 100) {
                snprintf(why, why_n, "bad difficulty line");
                return 0;
            }
            if (row == t->rows + 1) t->rows = row;
            if (t->slots[row - 1] >= SV_RAID_ROW_SLOTS) { snprintf(why, why_n, "too many difficulty slots"); return 0; }
            t->slot_stars[row - 1][t->slots[row - 1]] = (uint8_t)st;
            t->slot_rate[row - 1][t->slots[row - 1]++] = (uint8_t)rt;
            p += used;
            while (*p == '\n' || *p == '\r' || *p == ' ') p++;
            continue;
        }
        if (sscanf(p, "%d %d %d %d %d %d %d%n", &s, &rv, &rate, &sp, &fm, &lv, &gem, &used) != 7) {
            snprintf(why, why_n, "bad line");
            return 0;
        }
        if (s < 1 || s > SV_RAID_STARS || t->n[s - 1] >= SV_RAID_MAX_ENC || rv < 0 || rv > 2 || rate < 0 || rate > 255 ||
            sp < 0 || sp > 0xFFFF || fm < 0 || fm > 0xFFFF || lv < 1 || lv > 100 || gem < 0 || gem > 255) {
            snprintf(why, why_n, "value out of range");
            return 0;
        }
        SvRaidEnc *e = &t->e[s - 1][t->n[s - 1]++];
        e->romver = (uint8_t)rv, e->rate = (uint8_t)rate, e->species = (uint16_t)sp, e->form = (uint16_t)fm;
        e->level = (uint8_t)lv, e->gem = (uint8_t)gem;
        p += used;
        while (*p == '\n' || *p == '\r' || *p == ' ') p++;
    }
    if (t->rows != SV_RAID_ROWS) { snprintf(why, why_n, "%d difficulty rows, expected %d", t->rows, SV_RAID_ROWS); return 0; }
    for (int row = 0; row < t->rows; row++) {
        int sum = 0;
        for (int i = 0; i < t->slots[row]; i++) sum += t->slot_rate[row][i];
        if (sum != 100) { snprintf(why, why_n, "difficulty row %d sums to %d", row + 1, sum); return 0; }
    }
    for (int s = 0; s < SV_RAID_STARS; s++)
        for (int v = 0; v < 2; v++)
            if (rt_sv_tera_total(t, s, v) != k_total[s][v]) {
                snprintf(why, why_n, "%d-star total %u for %s, expected %u", s + 1, rt_sv_tera_total(t, s, v),
                         v ? "Violet" : "Scarlet", k_total[s][v]);
                return 0;
            }
    return 1;
}

// ---- the Paldea raid block (0xCAAC8800, 0xC98 bytes: 0x10 header, then 0x20-byte records: +0 enabled, +4 area,
// +8 lottery group, +0xc den, +0x10 seed, +0x18 flags: 0 normal, 1 black, >= 2 event)
int rt_sv_tera_block_lookup(const uint8_t *blk, size_t n, uint32_t seed) {
    int hits = 0, normal = 0;
    for (size_t o = 0x10; o + 0x20 <= n; o += 0x20) {
        uint32_t en, area, sd, fl;
        memcpy(&en, blk + o, 4), memcpy(&area, blk + o + 4, 4), memcpy(&sd, blk + o + 0x10, 4);
        memcpy(&fl, blk + o + 0x18, 4);
        if (sd != seed) continue;
        hits++;
        if (en == 1 && fl == 0 && area >= 1 && area <= 22) normal++;
    }
    if (hits == 0) return SV_TERA_BLOCK_ABSENT;
    if (hits > 1) return SV_TERA_BLOCK_AMBIGUOUS;
    return normal ? SV_TERA_BLOCK_NORMAL : SV_TERA_BLOCK_EXCLUDED;
}

const char *rt_sv_tera_block_name(int b) {
    switch (b) {
    case SV_TERA_BLOCK_NORMAL: return "normal";
    case SV_TERA_BLOCK_EXCLUDED: return "black-event-or-disabled";
    case SV_TERA_BLOCK_AMBIGUOUS: return "seed-in-several-dens";
    case SV_TERA_BLOCK_ABSENT: return "not-a-paldea-den";
    default: return "no-block";
    }
}

// ---- runtime glue
static _Atomic uint64_t g_block;  // guest address of the block (load: 0x7002a0852c, save: 0x70014cd9ec)

void rt_sv_tera_block_seen(uint64_t addr) { atomic_store(&g_block, addr); }

static SvRaidTables g_tables;
static int g_tables_ok;
static pthread_once_t g_tables_once = PTHREAD_ONCE_INIT;
static void tables_load(void) {
    char why[160] = "";
    FILE *f = fopen(SV_RAID_TABLES_FILE, "rb");
    if (!f) { LOG("[sv-tera-raid-shiny] tables: %s missing (made by zaprompts --raid-tables)\n", SV_RAID_TABLES_FILE); return; }
    static char buf[64 << 10];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    g_tables_ok = rt_sv_tera_tables_parse(&g_tables, buf, why, sizeof why);
    LOG("[sv-tera-raid-shiny] tables: %s%s%s\n", g_tables_ok ? "loaded" : "rejected: ", g_tables_ok ? "" : why, "");
}

extern const char *fs_game_slot(void);

uint64_t rt_sv_tera_raid_seed(uint64_t seed, uint32_t species, uint32_t form, uint32_t level) {
    if (!g_settings.sv_tera_raid_shiny) return seed;  // (off: not even logged; the game's own seed)
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    // (the confirmation screen regenerates the same raid: the last search is kept, keyed on everything it read; the
    // eligibility checks above it run every time)
    static struct { int valid, violet, st; uint32_t seed, species, form, level, sub, tried; SvTeraSeedInfo oi; } last;
    static int lines;
    pthread_mutex_lock(&mu);
    uint64_t out = seed;
    const char *why = NULL;
    int st = -1, b = -1;
    uint32_t tried = 0, sub = 0;
    SvTeraSeedInfo oi = {0};
    int violet = strcmp(fs_game_slot(), "scarlet") != 0;
    if (g_settings.net_enabled) why = "network-on";
    else if (seed >> 32) why = "seed-over-32-bits";
    else {
        uint64_t a = atomic_load(&g_block);
        static uint8_t blk[SV_RAID_BLOCK_SIZE];
        if (!a || !(a >= GUEST_LO && a < GUEST_HI && SV_RAID_BLOCK_SIZE <= GUEST_HI - a) ||
            !plat_self_read(a, blk, sizeof blk, NULL))
            why = "no-block";
        else if ((b = rt_sv_tera_block_lookup(blk, sizeof blk, (uint32_t)seed)) != SV_TERA_BLOCK_NORMAL)
            why = rt_sv_tera_block_name(b);
        else {
            pthread_once(&g_tables_once, tables_load);
            if (!g_tables_ok) why = "no-tables";
            else {
                if (last.valid && last.seed == (uint32_t)seed && last.species == species && last.form == form &&
                    last.level == level && last.violet == violet)
                    st = last.st, sub = last.sub, oi = last.oi, tried = last.tried;
                else {
                    st = rt_sv_tera_pick(&g_tables, violet, seed, (uint16_t)species, (uint16_t)form, (uint8_t)level,
                                         &sub, &oi, &tried);
                    last.valid = 1, last.seed = (uint32_t)seed, last.species = species, last.form = form;
                    last.level = level, last.violet = violet, last.st = st, last.sub = sub, last.oi = oi;
                    last.tried = tried;
                }
                if (st == SV_TERA_SUBSTITUTED) out = sub;
                else why = rt_sv_tera_status_name(st);
            }
        }
    }
    if (lines++ < 2000)
        LOG("[sv-tera-raid-shiny] seed=%08llx game=%s species=%u form=%u level=%u result=%s%s%s out=%08llx tried=%u "
            "star_rand=%u rate_rand=%u entry=%d tera=%u\n",
            (unsigned long long)seed, violet ? "violet" : "scarlet", species, form, level,
            st == SV_TERA_SUBSTITUTED ? "substituted" : "kept", why ? " reason=" : "", why ? why : "",
            (unsigned long long)out, tried, oi.star_rand, oi.rate_rand, oi.entry, oi.tera);
    pthread_mutex_unlock(&mu);
    return out;
}
