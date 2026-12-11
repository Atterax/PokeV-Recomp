// Test of the Tera Raid Shiny Cheat (runtime/hle/sv_tera_raid_shiny.c). Run from the repo root:
//   cc -std=gnu11 -O2 -UNDEBUG -Iruntime tools/test_sv_tera_raid_shiny.c -lpthread -lm -o /tmp/t && \
//     SV_RAID_TABLES_TXT=<cache/sv_raid_tables.txt made by zaprompts --raid-tables> /tmp/t
// Without SV_RAID_TABLES_TXT (game data: never committed) the parts that need the real tables are skipped (and said so).
// SV_TERA_PKHEX_LIST=<file>: writes "orig sub species stars" lines for tools/pkhex_raid_check (legality in PKHeX).
// Expected values that do not come from this code: the game's own logged EC/PID/fake-ID-xor for d5e36017
// (gen-ec / gen-out, docs SHINY-RATE.md 3.16/P2.5), the six logged f54 entries and stars (P2.3a), the Tera types the
// player saw (Water for d5e36017, Bug for 32ae3feb), the P2.4 shiny substitutes 01165f1d / f0061feb / 7012fbb4
// (LEGAL in PKHeX, P2.5).
#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "rt.h"
#include "settings.h"
Settings g_settings;
static char g_log[8192];
#undef LOG
#define LOG(...) test_log(__VA_ARGS__)
static void test_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_log, sizeof g_log, fmt, ap);
    va_end(ap);
}
static const char *g_slot = "violet";
const char *fs_game_slot(void) { return g_slot; }
#include <stdbool.h>
bool plat_self_read(uint64_t a, void *to, size_t n, size_t *got) {
    memcpy(to, (const void *)(uintptr_t)a, n);
    if (got) *got = n;
    return true;
}
#include "hle/sv_tera_raid_shiny.c"

static SvRaidTables T;
static int have_tables;
static FILE *pk_list;

static void synth_tables(void) {  // per star: entries of rate 100 (romver 0) to PKHeX's totals, one rate-x per version
    static char buf[64 << 10];
    char *p = buf;
    p += sprintf(p, "svraid 1\n");
    static const int lv[6] = {12, 20, 35, 45, 75, 90};
    for (int s = 1; s <= 6; s++) {
        uint32_t sl = k_total[s - 1][0], vl = k_total[s - 1][1], common = sl < vl ? sl : vl;
        for (uint32_t r = 0, i = 0; r < common; r += 100, i++) p += sprintf(p, "%d 0 100 %u 0 %d 1\n", s, 100 + i, lv[s - 1]);
        if (sl > common) p += sprintf(p, "%d 1 %u 999 0 %d 1\n", s, sl - common, lv[s - 1]);
        if (vl > common) p += sprintf(p, "%d 2 %u 998 0 %d 1\n", s, vl - common, lv[s - 1]);
    }
    p += sprintf(p, "d 1 1 80\nd 1 2 20\nd 2 1 30\nd 2 2 40\nd 2 3 30\nd 3 1 20\nd 3 2 20\nd 3 3 30\nd 3 4 30\n"
                    "d 4 3 40\nd 4 4 35\nd 4 5 25\nd 5 3 30\nd 5 4 40\nd 5 5 30\n");
    char why[160];
    assert(rt_sv_tera_tables_parse(&T, buf, why, sizeof why));
}

static void test_parse(void) {
    char why[160];
    SvRaidTables t;
    assert(!rt_sv_tera_tables_parse(&t, "nope\n", why, sizeof why));
    assert(!rt_sv_tera_tables_parse(&t, "svraid 1\n1 0 100 1 0 12 1\n", why, sizeof why));  // no rows
    assert(strstr(why, "difficulty rows"));
    assert(!rt_sv_tera_tables_parse(&t, "svraid 1\n1 0 100 1 0 12 1\nd 1 1 100\nd 2 1 100\nd 3 1 100\nd 4 1 100\n"
                                    "d 5 1 100\n", why, sizeof why));  // totals wrong
    assert(strstr(why, "total"));
    synth_tables();
    // the rows as PKHeX documents them (Tera9RNG.IsValidStarRand): 1* rand <= 80 somewhere; 70 -> 3* in row 3
    assert(rt_sv_tera_stars_of(&T, 2, 70, 1) == 3 && rt_sv_tera_stars_of(&T, 2, 70, 0) == 4);
    for (uint32_t r = 0; r < 100; r++) {
        int any1 = 0, any5 = 0;
        for (int row = 0; row < 5; row++) any1 |= rt_sv_tera_stars_of(&T, row, r, 1) == 1, any5 |= rt_sv_tera_stars_of(&T, row, r, 1) == 5;
        assert(any1 == (r <= 80) && any5 == (r > 70));
        assert(rt_sv_tera_same_stars(&T, r, r));
    }
    // a boundary value is never "the same" as a value across it
    assert(!rt_sv_tera_same_stars(&T, 20, 21) && !rt_sv_tera_same_stars(&T, 19, 20) && rt_sv_tera_same_stars(&T, 10, 11));
    assert(!rt_sv_tera_tables_parse(&t, "svraid 1\nd 1 1 80\n", why, sizeof why));
    assert(rt_sv_tera_star_table(&T, 12) == 0 && rt_sv_tera_star_table(&T, 75) == 4 && rt_sv_tera_star_table(&T, 13) == -1);
    puts("parse/totals: ok");
}

static void test_rng_against_game(void) {
    // d5e36017 (Kricketot 1*, Tera Water): the game's log gave EC f880ca72, PID 6f22c5ce, not shiny (xor 20196 in
    // PKHeX with the captor's ID: here only shininess against the fake ID matters)
    SvTeraSeedInfo o;
    rt_sv_tera_describe(0xd5e36017, &T, 0, 1, &o);
    assert(o.ec == 0xf880ca72 && o.star_rand == 10 && o.tera == 10 && !o.shiny);
    assert(o.ec == 0xd5e36017u + 0x229D6A5Bu);  // (PKHeX Tera9RNG.GetOriginalSeed: EC - 0x229D6A5B)
    rt_sv_tera_describe(0x32ae3feb, &T, 2, 1, &o);
    assert(o.star_rand == 70 && o.tera == 6);  // (3*, Tera Bug)
    puts("rng vs game log: ok");
}

static void test_block(void) {
    uint8_t b[SV_RAID_BLOCK_SIZE] = {0};
    #define REC(i, en, area, seed, fl) do { uint32_t v_[8] = {en, area, 1, i, seed, 0, fl, 0}; memcpy(b + 0x10 + 0x20 * (i), v_, 0x20); } while (0)
    REC(0, 1, 8, 0x11111111, 0);
    REC(1, 1, 8, 0x22222222, 1);  // black
    REC(2, 1, 8, 0x33333333, 2);  // event
    REC(3, 1, 8, 0x44444444, 3);  // event (any >= 2)
    REC(4, 0, 8, 0x55555555, 0);  // disabled
    REC(5, 1, 8, 0x66666666, 0);
    REC(6, 1, 9, 0x66666666, 0);  // same seed twice
    REC(7, 1, 23, 0x77777777, 0);  // area out of Paldea's range
    REC(99, 1, 1, 0x99999999, 0);  // last record
    assert(rt_sv_tera_block_lookup(b, sizeof b, 0x11111111) == SV_TERA_BLOCK_NORMAL);
    assert(rt_sv_tera_block_lookup(b, sizeof b, 0x22222222) == SV_TERA_BLOCK_EXCLUDED);
    assert(rt_sv_tera_block_lookup(b, sizeof b, 0x33333333) == SV_TERA_BLOCK_EXCLUDED);
    assert(rt_sv_tera_block_lookup(b, sizeof b, 0x44444444) == SV_TERA_BLOCK_EXCLUDED);
    assert(rt_sv_tera_block_lookup(b, sizeof b, 0x55555555) == SV_TERA_BLOCK_EXCLUDED);
    assert(rt_sv_tera_block_lookup(b, sizeof b, 0x66666666) == SV_TERA_BLOCK_AMBIGUOUS);
    assert(rt_sv_tera_block_lookup(b, sizeof b, 0x77777777) == SV_TERA_BLOCK_EXCLUDED);
    assert(rt_sv_tera_block_lookup(b, sizeof b, 0x99999999) == SV_TERA_BLOCK_NORMAL);
    assert(rt_sv_tera_block_lookup(b, sizeof b, 0x12345678) == SV_TERA_BLOCK_ABSENT);
    puts("raid block flags: ok");
}

static int g_stat[8];
// the pick's invariants: same star draw, same entry, same Tera, shiny on the first roll; deterministic
static void check_pick(uint32_t seed, int violet, int expect_entry_no_or_neg) {
    (void)expect_entry_no_or_neg;
    SvTeraSeedInfo o;
    int done = 0;  // (each star table in turn, as if the den's level were that table's)
    for (int k = 0; k < 5; k++) {
        rt_sv_tera_describe(seed, &T, k, violet, &o);
        if (o.entry < 0) continue;
        const SvRaidEnc *e = &T.e[k][o.entry];
        uint32_t sub = 0, tried = 0, sub2 = 0;
        SvTeraSeedInfo oi;
        int st = rt_sv_tera_pick(&T, violet, seed, e->species, e->form, e->level, &sub, &oi, &tried);
        g_stat[st]++;
        if (st != SV_TERA_SUBSTITUTED) {  // (kept: the stars impossible for this table, gem Default, already shiny, none)
            assert(st == SV_TERA_NOT_ENTRY || st == SV_TERA_GEM || st == SV_TERA_ALREADY_SHINY || st == SV_TERA_NONE_FOUND);
            continue;
        }
        assert(rt_sv_tera_pick(&T, violet, seed, e->species, e->form, e->level, &sub2, NULL, NULL) == st && sub2 == sub);
        SvTeraSeedInfo c;
        rt_sv_tera_describe(sub, &T, k, violet, &c);
        assert(c.entry == o.entry && c.tera == o.tera && c.shiny && sub != seed);
        for (int row = 0; row < 5; row++)  // (the stars, whatever the player's story progress)
            for (int inc = 0; inc < 2; inc++) assert(rt_sv_tera_stars_of(&T, row, c.star_rand, inc) == rt_sv_tera_stars_of(&T, row, o.star_rand, inc));
        if (pk_list)  // (every star table: 1..5)
            fprintf(pk_list, "%08x %08x %u %d %s\n", seed, sub, e->species, k + 1, violet ? "violet" : "scarlet");
        done++;
    }
}

static void test_real(void) {
    // the six logged Violet seeds (P2.3a) and their f54 entries / stars
    static const struct { uint32_t seed; int stars; int entry; uint16_t species; } logged[] = {
        {0xd5e36017, 1, 14, 401}, {0x1af37bb4, 1, 1, 174}, {0x8264788d, 1, 34, 915},
        {0x32ae3feb, 3, 11, 188}, {0x27c7e962, 3, 45, 921}, {0x99554fc1, 2, 52, 974}};
    for (size_t i = 0; i < sizeof logged / sizeof *logged; i++) {
        int k = logged[i].stars - 1;
        SvTeraSeedInfo o;
        rt_sv_tera_describe(logged[i].seed, &T, k, 1, &o);
        // (the entry: its species is the one the game generated for that crystal; logged[i].entry is P2.3a's index in
        // the version's available list, kept for reference)
        const SvRaidEnc *e = &T.e[k][o.entry];
        assert(e->species == logged[i].species && e->gem == 1);
        uint32_t sub, tried;
        SvTeraSeedInfo oi;
        int st = rt_sv_tera_pick(&T, 1, logged[i].seed, e->species, e->form, e->level, &sub, &oi, &tried);
        if (st != SV_TERA_SUBSTITUTED) printf("  %08x: %s (%u tried)\n", logged[i].seed, rt_sv_tera_status_name(st), tried);
        assert(st == SV_TERA_SUBSTITUTED);
        SvTeraSeedInfo c;
        rt_sv_tera_describe(sub, &T, k, 1, &c);
        assert(rt_sv_tera_same_stars(&T, c.star_rand, o.star_rand) && c.entry == o.entry && c.tera == o.tera && c.shiny);
        printf("  %08x -> %08x (%u tried) species %u %d* tera %u star_rand %u\n", logged[i].seed, sub, tried, e->species,
               logged[i].stars, o.tera, o.star_rand);
        if (pk_list) fprintf(pk_list, "%08x %08x %u %d violet\n", logged[i].seed, sub, e->species, logged[i].stars);
        // a wrong spec (other species, other level) is refused
        assert(rt_sv_tera_pick(&T, 1, logged[i].seed, e->species + 1, e->form, e->level, &sub, NULL, NULL) == SV_TERA_NOT_ENTRY);
        assert(rt_sv_tera_pick(&T, 1, logged[i].seed, e->species, e->form, 13, &sub, NULL, NULL) == SV_TERA_NO_STARS);
    }
    // P2.4's substitutes (PKHeX LEGAL in P2.5) are valid substitutes under the same rules
    static const uint32_t pairs[][3] = {{0xd5e36017, 0x01165f1d, 0}, {0x32ae3feb, 0xf0061feb, 2}, {0x1af37bb4, 0x7012fbb4, 0}};
    for (size_t i = 0; i < 3; i++) {
        SvTeraSeedInfo a, b;
        rt_sv_tera_describe(pairs[i][0], &T, (int)pairs[i][2], 1, &a);
        rt_sv_tera_describe(pairs[i][1], &T, (int)pairs[i][2], 1, &b);
        assert(b.shiny && a.entry == b.entry && a.tera == b.tera);
    }
    // 5 stars: the gem-Default entries are refused
    int gem0 = 0;
    for (int i = 0; i < T.n[4]; i++)
        if (T.e[4][i].gem != 1) {
            for (uint32_t sd = 1; sd < 2000000; sd++) {
                SvTeraSeedInfo o;
                rt_sv_tera_describe(sd, &T, 4, 1, &o);
                if (o.entry == i) {
                    uint32_t sub;
                    assert(rt_sv_tera_pick(&T, 1, sd, T.e[4][i].species, T.e[4][i].form, 75, &sub, NULL, NULL) == SV_TERA_GEM);
                    gem0++;
                    break;
                }
            }
        }
    assert(gem0 > 0);
    // a seed already shiny on its own is kept
    int shiny_kept = 0;
    for (uint32_t sd = 1; !shiny_kept; sd++) {
        SvTeraSeedInfo o;
        rt_sv_tera_describe(sd, &T, 0, 1, &o);
        if (!o.shiny) continue;
        const SvRaidEnc *e = &T.e[0][o.entry];
        uint32_t sub = 0xdeadbeef;
        assert(rt_sv_tera_pick(&T, 1, sd, e->species, e->form, e->level, &sub, NULL, NULL) == SV_TERA_ALREADY_SHINY);
        assert(sub == 0xdeadbeef);
        shiny_kept = 1;
    }
    // random dens, both games, every star level 1..5: every pick holds the invariants
    uint64_t x = 0x9E3779B97F4A7C15ull;
    int n = 0;
    for (int i = 0; i < 400; i++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        check_pick((uint32_t)x, i & 1, -1);
        n++;
    }
    printf("  random dens: substituted %d, no substitute %d, stars impossible for the table %d, gem Default %d, "
           "already shiny %d\n", g_stat[SV_TERA_SUBSTITUTED], g_stat[SV_TERA_NONE_FOUND], g_stat[SV_TERA_NOT_ENTRY],
           g_stat[SV_TERA_GEM], g_stat[SV_TERA_ALREADY_SHINY]);
    printf("real tables: ok (6 logged seeds, 3 P2.4 substitutes, %d gem-Default refused, %d random dens x 5 tables)\n", gem0, n);
}

static void tables_load_noop(void) {}

static void test_glue(void) {
    // the block inside the guest window, as the patch sees it
    uint8_t *blk = mmap((void *)0x7100000000ull, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(blk != MAP_FAILED && (uint64_t)(uintptr_t)blk == 0x7100000000ull);
    uint32_t rec[3][8] = {{1, 8, 1, 6, 0xd5e36017, 0, 0, 0}, {1, 8, 1, 7, 0x32ae3feb, 0, 1, 0}, {1, 8, 1, 8, 0x1af37bb4, 0, 2, 0}};
    memcpy(blk + 0x10, rec, sizeof rec);
    g_tables = T, g_tables_ok = 1;
    pthread_once(&g_tables_once, tables_load_noop);
    // OFF (default): every seed comes back as is, whatever the rest
    g_settings.sv_tera_raid_shiny = false;
    rt_sv_tera_block_seen(0x7100000000ull);
    uint64_t x = 88172645463325252ull;
    for (int i = 0; i < 100000; i++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        uint64_t sd = i & 1 ? (uint32_t)x : x;
        assert(rt_sv_tera_raid_seed(sd, (uint32_t)(x >> 8) & 0x3ff, 0, (uint32_t)(x >> 40) % 101) == sd);
    }
    assert(rt_sv_tera_raid_seed(0xd5e36017, 401, 0, 12) == 0xd5e36017);
    // ON: the normal den gets a substitute; black / event / unknown seeds / network on: kept
    g_settings.sv_tera_raid_shiny = true;
    uint64_t sub = rt_sv_tera_raid_seed(0xd5e36017, 401, 0, 12);
    if (have_tables) {
        assert(sub != 0xd5e36017 && strstr(g_log, "result=substituted"));
        SvTeraSeedInfo c, o;
        rt_sv_tera_describe((uint32_t)sub, &T, 0, 1, &c);
        rt_sv_tera_describe(0xd5e36017, &T, 0, 1, &o);
        assert(c.shiny && c.entry == o.entry && c.tera == o.tera && rt_sv_tera_same_stars(&T, c.star_rand, o.star_rand));
        assert(rt_sv_tera_raid_seed(0xd5e36017, 401, 0, 12) == sub);  // (the same again)
    }
    assert(rt_sv_tera_raid_seed(0x32ae3feb, 188, 0, 35) == 0x32ae3feb && strstr(g_log, "reason=black-event-or-disabled"));
    assert(rt_sv_tera_raid_seed(0x1af37bb4, 174, 0, 12) == 0x1af37bb4 && strstr(g_log, "reason=black-event-or-disabled"));
    assert(rt_sv_tera_raid_seed(0x12345678, 401, 0, 12) == 0x12345678 && strstr(g_log, "reason=not-a-paldea-den"));
    assert(rt_sv_tera_raid_seed(0x1d5e36017ull, 401, 0, 12) == 0x1d5e36017ull && strstr(g_log, "seed-over-32-bits"));
    g_settings.net_enabled = true;
    assert(rt_sv_tera_raid_seed(0xd5e36017, 401, 0, 13) == 0xd5e36017 && strstr(g_log, "reason=network-on"));
    g_settings.net_enabled = false;
    // the spec the game filled must be the den's own entry
    assert(rt_sv_tera_raid_seed(0xd5e36017, 402, 0, 12) == 0xd5e36017);
    if (have_tables) assert(strstr(g_log, "reason=seed-does-not-pick-this-entry"));
    // no block seen yet: kept
    rt_sv_tera_block_seen(0);
    assert(rt_sv_tera_raid_seed(0xd5e36017, 401, 0, 12) == 0xd5e36017 && strstr(g_log, "reason=no-block"));
    g_settings.sv_tera_raid_shiny = false;
    puts("runtime glue (off / on / exclusions / network / no block): ok");
}

int main(void) {
    const char *tp = getenv("SV_RAID_TABLES_TXT");
    const char *pl = getenv("SV_TERA_PKHEX_LIST");
    if (pl) pk_list = fopen(pl, "w");
    test_parse();
    test_block();
    if (tp) {
        FILE *f = fopen(tp, "rb");
        assert(f);
        static char buf[64 << 10];
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        char why[160];
        assert(rt_sv_tera_tables_parse(&T, buf, why, sizeof why));
        have_tables = 1;
        test_rng_against_game();
        test_real();
    } else {
        puts("real tables: SKIPPED (no SV_RAID_TABLES_TXT)");
    }
    test_glue();
    if (pk_list) fclose(pk_list);
    puts("sv tera raid shiny: passed");
    return 0;
}
