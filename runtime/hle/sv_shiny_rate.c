// Pokémon Scarlet & Violet: Higher Shiny Rate, wild encounters only (settings `sv_higher_shiny_rate` on/off and
// `sv_shiny_rate` its multiplier, default 64; env LARECOMP_SV_SHINY_RATE=<n> overrides both, for diagnostics).
//
// How the game rolls a shiny (docs/investigations/SHINY-RATE.md, 3.8 and 3.9): the native generator f_7000def2b8, in
// its random mode (block +0x18 == 0x3_ffffffff), draws up to RollCount PIDs (block +0x37, one byte) and stops at the
// first one whose 16-bit xor with the trainer ID is < 16 (1/4096 a draw). For wild spawns only, the Lua script
// (bundle 04280, proto <0.7585>) builds RollCount as 1 + 2 (Shiny Charm) + Sparkling Power + outbreak bonus and writes
// it through a single native setter, f_7001c380f0 (Lua `f28857118`), right before calling the generator. Nothing else
// in the scripts calls that setter: raids, Titans, eggs, display models, fixed encounters (FlatBuffers rareTryCount),
// re-created spawns (<0.7670>: mode 1 or 2) and the rarePercentage forced shiny (mode 2) never go through it.
//
// So the option multiplies the number of draws of exactly those generations: rolls = RollCount * rate. The < 16 test,
// the RNG, the block and the saved PID format stay the game's own (a higher threshold would stop the loop on a PID the
// game later reads as not shiny); Charm, Sparkling and outbreak keep their share because they are part of RollCount.
//   - 0x7001c38164 (the setter's strb): records a one-shot, per-thread tag {block, value}.
//   - 0x7000def2b8 (generator entry): the tag counts only if x1 is that block, its +0x37 still holds that value and
//     it is in mode 3; the tag is consumed either way, so a later generation can't inherit it.
//   - 0x7000def480 / 0x7000defcf4 (the unseeded and seeded loops' RollCount reloads): RollCount * rate.
// rate 1 (the option off, the default) leaves every value as the game computed it.
#include "../rt.h"
#include "../settings.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define SV_SHINY_RATE_MAX 4096u
#define SV_SHINY_ROLLS_MAX 65535u

static _Thread_local uint64_t t_tag_block;  // the block the setter last wrote RollCount into on this thread, 0 = none
static _Thread_local uint8_t t_tag_value;
static _Thread_local uint32_t t_rate;       // this generation's multiplier (1 unless the entry check passed)

// LARECOMP_SV_SHINY_RATE_LOG=1 (diagnostic, off by default): one "[sv-shiny-rate]" line per generation of a tagged
// (wild) block. Read only: it never changes t_rate, the bound or the guest. In both loops (0x7000def44c / 0x7000defcc0)
// a draw that passes the game's < 16 test leaves the loop before the bound reload; a draw that fails it reloads the bound
// (the patched site), so R reloads of a bound B mean: R == B -> all B draws failed ("exhausted"); R < B -> draw R + 1
// passed ("shiny-test-passed"); B == 0 -> no loop. A record is open from its generator entry to the next generator entry
// or setter call on that thread (a loop runs whole in between), and is printed then: the last one before quitting may
// never print.
typedef struct {
    int open;
    uint64_t seq, block, mode;
    uint8_t rc;
    uint32_t rate, bound, reloads;
    const char *excluded;  // NULL = the option applied (rate 1 included); else why not: "no-mode" / "no-rc-changed"
} ShinyRec;
static _Thread_local ShinyRec t_rec;
uint32_t rt_sv_shiny_rolls_scale(uint32_t rolls, uint32_t rate);
static _Thread_local uint32_t t_log_tid;

int rt_sv_shiny_rate_log_enabled(void) {
    static int st;  // 0 unread, 1 on, 2 off
    if (!st) { const char *e = getenv("LARECOMP_SV_SHINY_RATE_LOG"); st = e && e[0] == '1' && !e[1] ? 1 : 2; }
    return st == 1;
}

// formats the record (pure, for the tests); returns the length
int rt_sv_shiny_rec_format(char *out, size_t n, uint32_t tid, uint64_t seq, uint64_t block, uint8_t rc, uint64_t mode,
                           uint32_t rate, uint32_t bound, uint32_t reloads, const char *excluded) {
    const char *result;
    uint32_t draws;
    if (bound == 0) result = "no-loop", draws = 0;
    else if (reloads >= bound) result = "exhausted", draws = bound;
    else result = "shiny-test-passed", draws = reloads + 1;
    return snprintf(out, n, "[sv-shiny-rate] gen=%llu thread=%u block=%llx rc=%u mode=%llx rate=%u bound=%u reloads=%u "
                    "draws=%u result=%s applied=%s\n", (unsigned long long)seq, tid, (unsigned long long)block, rc,
                    (unsigned long long)mode, rate, bound, reloads, draws, result, excluded ? excluded : "yes");
}

static void rec_close(void) {
    if (!t_rec.open) return;
    t_rec.open = 0;
    if (!t_log_tid) { static _Atomic uint32_t next_tid; t_log_tid = ++next_tid; }
    char line[256];
    rt_sv_shiny_rec_format(line, sizeof line, t_log_tid, t_rec.seq, t_rec.block, t_rec.rc, t_rec.mode, t_rec.rate,
                           t_rec.bound, t_rec.reloads, t_rec.excluded);
    LOG("%s", line);
}

// LARECOMP_SV_SHINY_RATE: a number overrides the ini (clamped to 1..4096, so 0 or a negative one means the game's own);
// unset, empty or not a number (garbage, trailing text) leaves the ini's value in charge.
int rt_sv_shiny_rate_parse_env(const char *e, long *out) {
    if (!e || !*e) return 0;
    char *end;
    long v = strtol(e, &end, 10);
    if (end == e || *end) return 0;
    *out = v;
    return 1;
}

static uint32_t clamp_rate(long v) {
    if (v < 1) return 1;
    return v > (long)SV_SHINY_RATE_MAX ? SV_SHINY_RATE_MAX : (uint32_t)v;
}

// Higher Shiny Rate (launcher: Cheats > Shiny Cheats): off -> 1, the game's own draws; on -> the multiplier (default
// 64: 64 draws without the Shiny Charm, 192 with it). Pure, for the tests.
uint32_t rt_sv_shiny_rate_effective(int enabled, long multiplier) {
    return enabled ? clamp_rate(multiplier) : 1;
}

uint32_t rt_sv_shiny_rate_setting(void) {
    static int env_state;  // 0 not read yet, 1 set, 2 not set (read once: the environment doesn't change in a session)
    static long env_val;
    if (!env_state) {
        long v;
        int ok = rt_sv_shiny_rate_parse_env(getenv("LARECOMP_SV_SHINY_RATE"), &v);
        env_val = ok ? v : 0;
        env_state = ok ? 1 : 2;
    }
    if (env_state == 1) return clamp_rate(env_val);  // (diagnostic override, as before)
    return rt_sv_shiny_rate_effective(g_settings.sv_higher_shiny_rate, g_settings.sv_shiny_rate);
}

void rt_sv_shiny_rolls_tag(uint64_t block, uint64_t offset, uint32_t value) {
    rec_close();  // (the previous wild generation's loop is over by the next setter call)
    if (offset != 0x37) return;  // (the setter's offset is -1 when its class table isn't set up: no store happens)
    t_tag_block = block;
    t_tag_value = (uint8_t)value;
}

// pure: the decision the generator entry makes, testable without guest memory
uint32_t rt_sv_shiny_rate_decide(uint64_t x1, uint64_t tag_block, uint8_t tag_value, uint64_t mode, uint8_t rolls,
                                 uint32_t rate) {
    if (rate <= 1 || !x1 || x1 != tag_block) return 1;
    if (mode != 0x3ffffffffull || rolls != tag_value) return 1;
    return rate;
}

// Generator entry, step 1: consumes the tag. Returns 1 when x1 is the tagged block and the option is on: only then does
// the patch read the block (x1 may be anything for other callers) and call step 2.
int rt_sv_shiny_gen_begin(uint64_t x1) {
    uint64_t tag = t_tag_block;
    t_tag_block = 0;
    t_rate = 1;
    rec_close();
    // with the log on, a tagged block is read even at rate 1 (to log the game's own generation); decide() still
    // returns 1 there, so the bound stays the game's
    return tag && x1 == tag && (rt_sv_shiny_rate_setting() > 1 || rt_sv_shiny_rate_log_enabled());
}

void rt_sv_shiny_gen_check(uint64_t x1, uint64_t mode, uint8_t rolls) {
    uint32_t rate = rt_sv_shiny_rate_setting();
    t_rate = rt_sv_shiny_rate_decide(x1, x1, t_tag_value, mode, rolls, rate);
    if (!rt_sv_shiny_rate_log_enabled()) return;
    static _Atomic uint64_t seq;
    t_rec = (ShinyRec){.open = 1, .seq = ++seq, .block = x1, .mode = mode, .rc = rolls, .rate = rate};
    // the bound the loop will use: 0 outside mode 3 (no loop), else the block's count times t_rate (1 when excluded)
    if (mode != 0x3ffffffffull) t_rec.excluded = "no-mode";
    else if (rolls != t_tag_value) t_rec.excluded = "no-rc-changed";
    t_rec.bound = mode != 0x3ffffffffull ? 0 : rt_sv_shiny_rolls_scale(rolls, t_rate);
}

uint32_t rt_sv_shiny_rolls_scale(uint32_t rolls, uint32_t rate) {
    if (rate <= 1) return rolls;
    uint64_t n = (uint64_t)rolls * rate;
    return n > SV_SHINY_ROLLS_MAX ? SV_SHINY_ROLLS_MAX : (uint32_t)n;
}

uint32_t rt_sv_shiny_rolls(uint32_t rolls) {
    uint32_t r = t_rate;
    if (t_rec.open) t_rec.reloads++;  // (diagnostic only: counts, never changes the value)
    return rt_sv_shiny_rolls_scale(rolls, r ? r : 1);
}
