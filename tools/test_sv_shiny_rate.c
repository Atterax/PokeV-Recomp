// Deterministic test of the Scarlet/Violet Shiny Rate runtime (runtime/hle/sv_shiny_rate.c) driven the way the four
// generated patches drive it (tools/sv_patches.py): the setter's tag, the generator entry, the loop-bound reload; and
// the generator's mode-3 loop itself (f_7000def2b8, 0x7000def44c..0x7000def48c) on a scripted RNG. Run from the repo root:
//   cc -std=gnu11 -O1 -UNDEBUG -Iruntime tools/test_sv_shiny_rate.c -lpthread -lm -o /tmp/t && /tmp/t
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "settings.h"
Settings g_settings;
#include "hle/sv_shiny_rate.c"

#define MODE3 0x3ffffffffull
#define LOCK1 0x1ffffffffull
#define FORCE2 0x2ffffffffull

// What the patched generator does with a block (only the parts the patches touch): entry, then the unseeded loop.
static uint32_t rolls_used(uint64_t x1, uint64_t mode, uint8_t rc) {
    if (rt_sv_shiny_gen_begin(x1)) rt_sv_shiny_gen_check(x1, mode, rc);
    if (mode != MODE3 || rc == 0) return 0;  // (other modes draw one PID / none; 0 rolls skips the loop)
    uint32_t i = 0;
    do { i++; } while (i < rt_sv_shiny_rolls(rc));  // every draw non-shiny: the loop runs to its bound
    return i;
}

static void wild(uint64_t block, uint8_t rc) { rt_sv_shiny_rolls_tag(block, 0x37, rc); }

static void *other_thread(void *p) {
    (void)p;
    // a tag set on the main thread must not leak here
    assert(rolls_used(0x7000001000ull, MODE3, 3) == 3);
    return NULL;
}

static void *interleave(void *p) {
    uint64_t blk = (uint64_t)(uintptr_t)p;
    for (int i = 0; i < 20000; i++) {
        uint8_t rc = (uint8_t)(1 + (i & 3));
        wild(blk, rc);
        assert(rolls_used(blk, MODE3, rc) == rc * 8u);
        assert(rolls_used(blk + 0x60, MODE3, rc) == rc);  // a display model right after: the game's own
    }
    return NULL;
}

static double p_shiny(double rolls) { return 1.0 - pow(1.0 - 1.0 / 4096.0, rolls); }

int main(void) {
    unsetenv("LARECOMP_SV_SHINY_RATE");  // (the ini value is what is tested; the override has its own checks)
    const uint64_t B = 0x7000001000ull, B2 = 0x7000002000ull; (void)B2;
    // Higher Shiny Rate OFF (the default): whatever the multiplier, every wild generation is the game's own
    assert(!g_settings.sv_higher_shiny_rate);
    for (int m = 1; m <= 4096; m *= 4) {
        g_settings.sv_shiny_rate = m;
        assert(rt_sv_shiny_rate_setting() == 1);
        for (int rc = 0; rc < 256; rc++) { wild(B, (uint8_t)rc); assert(rolls_used(B, MODE3, (uint8_t)rc) == (uint32_t)rc); }
    }
    // ON with the default multiplier 64: 64 draws without the Shiny Charm, 192 with it (the configuration tested in game)
    assert(rt_sv_shiny_rate_effective(0, 64) == 1 && rt_sv_shiny_rate_effective(1, 64) == 64);
    assert(rt_sv_shiny_rate_effective(1, 0) == 1 && rt_sv_shiny_rate_effective(1, 99999) == 4096);
    g_settings.sv_higher_shiny_rate = true;
    g_settings.sv_shiny_rate = 64;
    wild(B, 1); assert(rolls_used(B, MODE3, 1) == 64);
    wild(B, 3); assert(rolls_used(B, MODE3, 3) == 192);
    // ON: still nothing for untagged (raid, egg, fixed, raid partner) generations, nor for locks / forced / fixed PIDs
    assert(rolls_used(B2, MODE3, 1) == 1);
    wild(B, 1); rolls_used(B, LOCK1, 1); assert(t_rate == 1);
    wild(B, 1); rolls_used(B, FORCE2, 1); assert(t_rate == 1);
    // the 192 draws all fail: the loop ends at its bound ("exhausted"), a non-shiny PID, nothing rewritten afterwards
    {
        char line[256];
        rt_sv_shiny_rec_format(line, sizeof line, 1, 1, B, 3, MODE3, 64, 192, 192, NULL);
        assert(strstr(line, "bound=192 reloads=192 draws=192 result=exhausted"));
        rt_sv_shiny_rec_format(line, sizeof line, 1, 2, B, 3, MODE3, 64, 192, 56, NULL);
        assert(strstr(line, "draws=57 result=shiny-test-passed"));
    }
    // default (setting 0 / 1): the game's own counts, wild or not
    g_settings.sv_shiny_rate = 0;
    wild(B, 3); assert(rolls_used(B, MODE3, 3) == 3);
    g_settings.sv_shiny_rate = 1;
    wild(B, 1); assert(rolls_used(B, MODE3, 1) == 1);

    g_settings.sv_shiny_rate = 8;
    // wild, Charm off / on / Charm + outbreak 60 + Sparkling 3: the game's count, times 8
    wild(B, 1); assert(rolls_used(B, MODE3, 1) == 8);
    wild(B, 3); assert(rolls_used(B, MODE3, 3) == 24);
    wild(B, 8); assert(rolls_used(B, MODE3, 8) == 64);
    // the tag is one-shot: the next (untagged) generation is the game's own
    assert(rolls_used(B, MODE3, 3) == 3);
    // untagged callers (raids, Titans, display models, FlatBuffers rareTryCount...): untouched
    assert(rolls_used(B2, MODE3, 1) == 1);
    // tag on another block, then a different block generates: untouched, and the tag is gone
    wild(B, 3); assert(rolls_used(B2, MODE3, 3) == 3); assert(rolls_used(B, MODE3, 3) == 3);
    // the block's count changed after the setter (rewritten by someone else): untouched
    wild(B, 3); assert(rolls_used(B, MODE3, 1) == 1);
    // shiny lock / forced shiny (rarePercentage, re-created spawns) / fixed PID: no rate
    wild(B, 1); rolls_used(B, LOCK1, 1); assert(t_rate == 1);
    wild(B, 1); rolls_used(B, FORCE2, 1); assert(t_rate == 1);
    wild(B, 1); rolls_used(B, 0x12345678ull, 1); assert(t_rate == 1);
    // 0 rolls stays 0 (the loop's own cbz)
    wild(B, 0); assert(rolls_used(B, MODE3, 0) == 0);
    // setter with its offset unset (-1): no tag
    rt_sv_shiny_rolls_tag(B, (uint64_t)-1, 3); assert(rolls_used(B, MODE3, 3) == 3);
    // per thread
    wild(B, 3);
    pthread_t th; pthread_create(&th, NULL, other_thread, NULL); pthread_join(th, NULL);
    assert(rolls_used(B, MODE3, 3) == 24);

    // repeated setter calls on one block (the game's own 1,3,3,3): the last value is the one checked
    wild(B, 1); wild(B, 3); wild(B, 3); wild(B, 3); assert(rolls_used(B, MODE3, 3) == 24);
    // a value that went down between the setter and the generator (1,3 then something wrote 1): untouched
    wild(B, 1); wild(B, 3); assert(rolls_used(B, MODE3, 1) == 1);
    // two blocks tagged in a row: only the newest tag exists, the older block's generation is the game's own
    wild(B, 3); wild(B2, 3); assert(rolls_used(B, MODE3, 3) == 3); assert(rolls_used(B2, MODE3, 3) == 3);
    wild(B, 3); wild(B2, 3); assert(rolls_used(B2, MODE3, 3) == 24);
    // setter, then an unrelated generation (another block) consumes the tag; the block's address reused later by a
    // non-wild generation with the same count: untouched (the tag is gone)
    wild(B, 1); assert(rolls_used(B2, MODE3, 1) == 1); assert(rolls_used(B, MODE3, 1) == 1);
    // a non-mode-3 generation of the tagged block consumes the tag too
    wild(B, 3); rolls_used(B, LOCK1, 3); assert(rolls_used(B, MODE3, 3) == 3);
    // overflow: 255 rolls (the byte's maximum) times 4096 stops at 65535
    g_settings.sv_shiny_rate = 4096; wild(B, 255); assert(rolls_used(B, MODE3, 255) == 65535);
    g_settings.sv_shiny_rate = 8;
    // interleaving: two threads each tag and generate their own block, many times
    {
        pthread_t ts[4];
        for (int i = 0; i < 4; i++) pthread_create(&ts[i], NULL, interleave, (void *)(uintptr_t)(0x7000100000ull + i * 0x1000));
        for (int i = 0; i < 4; i++) pthread_join(ts[i], NULL);
    }
    // default equivalence: rate 1, every combination gives the game's count
    g_settings.sv_shiny_rate = 1;
    for (int rc = 0; rc < 256; rc++) {
        wild(B, (uint8_t)rc); assert(rolls_used(B, MODE3, (uint8_t)rc) == (uint32_t)rc);
        assert(rt_sv_shiny_rolls((uint32_t)rc) == (uint32_t)rc);
    }
    // the environment value's parsing (the override itself is read once per process)
    {
        long v;
        assert(!rt_sv_shiny_rate_parse_env(NULL, &v) && !rt_sv_shiny_rate_parse_env("", &v));
        assert(!rt_sv_shiny_rate_parse_env("abc", &v) && !rt_sv_shiny_rate_parse_env("64x", &v));
        assert(rt_sv_shiny_rate_parse_env("64", &v) && v == 64);
        assert(rt_sv_shiny_rate_parse_env("-5", &v) && clamp_rate(v) == 1);
        assert(rt_sv_shiny_rate_parse_env("0", &v) && clamp_rate(v) == 1);
        assert(rt_sv_shiny_rate_parse_env("999999", &v) && clamp_rate(v) == 4096);
    }

    // limits: setting clamps to 1..4096, rolls to 65535
    g_settings.sv_shiny_rate = 100000; assert(rt_sv_shiny_rate_setting() == 4096);
    g_settings.sv_shiny_rate = -5; assert(rt_sv_shiny_rate_setting() == 1);
    assert(rt_sv_shiny_rolls_scale(255, 4096) == 65535);
    assert(rt_sv_shiny_rolls_scale(3, 1) == 3);

    // the odds this gives (per Pokémon: 1 - (1 - 1/4096)^(rolls * rate))
    struct { int rc, rate; double one_in; } t[] = {
        {1, 1, 4096.0}, {3, 1, 1365.67}, {1, 2, 2048.25}, {3, 2, 683.08}, {1, 16, 256.5}, {3, 16, 85.83}, {8, 16, 32.5},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        double got = 1.0 / p_shiny((double)t[i].rc * t[i].rate);
        if (fabs(got - t[i].one_in) > 0.05) { fprintf(stderr, "rc %d rate %d: 1/%.2f\n", t[i].rc, t[i].rate, got); return 1; }
    }
    printf("sv shiny rate: passed\n");
    return 0;
}
