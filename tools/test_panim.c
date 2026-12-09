// Far people animation's bookkeeping (runtime/hle/panim.h) against the ways the game's loader (f_7001748ba8) can write the
// rate manager's tables and quota, and against a manager made again or replaced. No game files: the manager is two arrays.
// Every scenario ends by checking each distance, its square and each count against the game's own value times the factor.
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../runtime/hle/panim.h"

#define NE PANIM_STEPS
static AnimStep T[NE];
static int Q[2 * PANIM_QUOTAS];
static PanimState S;
static uint64_t MGR = 0x7004000000ull;
static float GD[NE];  // the game's distances for the manager now there
static int GR[NE], GQ[2 * PANIM_QUOTAS];
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void game_data(float add) {  // (the game's own data: profile 0's 8 / 16 / 24 and 64 / 256 / 576 as its tables say, profile 1's 24 / 32 / 40 and 32 / 46 / 60)
    static const float d[NE] = {8, 16, 24, 8, 16, 24, 24, 32, 40, 32, 46, 60};
    static const int r[NE] = {2, 4, 6, 2, 4, 6, 2, 4, 6, 2, 3, 4};
    static const int q[8] = {4, 0, 4, 2, 2, 4, 2, 6};
    for (int i = 0; i < NE; i++) GD[i] = d[i] + add, GR[i] = r[i];
    memcpy(GQ, q, sizeof q);
}
// the loader's writes, each as the game does them (a table entry: distance, its square, its rate)
static void w_steps(int first, int cnt) { for (int i = first; i < first + cnt; i++) T[i].d = GD[i], T[i].d2 = GD[i] * GD[i], T[i].rate = GR[i]; }
static void w_quota(void) { memcpy(Q, GQ, sizeof Q); }
static void out_A(void) { w_steps(0, 12); w_quota(); }  // all
static void out_B(void) { w_quota(); }                  // the data lookup found no profile: the quota alone
static void out_C(void) { w_steps(0, 6); w_quota(); }   // one profile in the data: profile 0 and the quota
static void out_D(void) { w_steps(0, 12); }             // the selector past 1: the tables, no quota
static void out_E(void) { }                             // the loader's gate failed: nothing
static void zero(void) { memset(T, 0, sizeof T); memset(Q, 0, sizeof Q); }  // (the constructor's memset)
static int frames(int n, int cnt) { int r = 0; for (int f = 0; f < cnt; f++) r = panim_apply(&S, MGR, T, Q, n); return r; }
static bool is_n(int n, const char *what) {
    bool ok = true;
    for (int i = 0; i < NE; i++) {
        float w = GD[i] * (float)n;
        if (T[i].d != w || T[i].d2 != w * w || T[i].rate != GR[i]) { ok = false; printf("  %s: step %d: d %g d2 %g rate %d, wanted %g %g %d\n", what, i, T[i].d, T[i].d2, T[i].rate, w, w * w, GR[i]); }
    }
    for (int i = 0; i < PANIM_QUOTAS; i++)
        if (Q[2 * i] != GQ[2 * i] * n || Q[2 * i + 1] != GQ[2 * i + 1]) { ok = false; printf("  %s: quota %d: %d %d, wanted %d %d\n", what, i, Q[2 * i], Q[2 * i + 1], GQ[2 * i] * n, GQ[2 * i + 1]); }
    return ok;
}
static void fresh(float add) { memset(&S, 0, sizeof S); zero(); game_data(add); out_A(); }

static void t_basic(void) {
    fresh(0);
    CHECK(frames(1, 5) & PANIM_ACTIVE, "active at n=1");
    CHECK(is_n(1, "n=1"), "n=1 leaves the game's values");
    int r = frames(8, 1);
    CHECK((r & PANIM_ACTIVE) && is_n(8, "n=8"), "n=8 scales");
    frames(8, 200);
    CHECK(is_n(8, "200 frames"), "200 frames at 8: no build-up");
    int seq[] = {2, 16, 4, 1, 8, 1, 3};
    for (unsigned s = 0; s < sizeof seq / sizeof *seq; s++) { frames(seq[s], 3); CHECK(is_n(seq[s], "change"), "setting changed to %d", seq[s]); }
    frames(16, 200);
    frames(1, 1);
    CHECK(is_n(1, "back"), "the setting back to 1 restores the game's values");
}
// the loader runs again over a manager already scaled, in each of its ways to write
static void t_loader(const char *name, void (*out)(void), bool fully) {
    for (int n = 2; n <= 16; n *= 2) {
        fresh(0);
        frames(n, 5);
        out();
        frames(n, 5);
        char w[64]; snprintf(w, sizeof w, "%s, n=%d", name, n);
        CHECK(is_n(n, w), "%s: the entries are the game's x%d", name, n);
        frames(n, 200);
        CHECK(is_n(n, w), "%s: stable over 200 frames", name);
        (void)fully;
    }
}
static void t_loader_then_change(void) {  // a partial reload, then the setting changes: from the game's values
    fresh(0); frames(8, 5); out_C(); frames(8, 2); frames(2, 2);
    CHECK(is_n(2, "C then 2"), "partial reload then n=2");
    out_B(); frames(2, 1); frames(1, 1);
    CHECK(is_n(1, "B then 1"), "quota-only reload then n=1");
}
static void t_torn(void) {  // the loader on another thread: a distance written, its square not yet
    fresh(0); frames(8, 5);
    T[3].d = GD[3];                     // d new, d2 still the scaled one
    frames(8, 1);                       // (looked at again next time: not adopted, not rescaled)
    T[3].d2 = GD[3] * GD[3];            // the square arrives
    frames(8, 3);
    CHECK(is_n(8, "torn"), "half-written entry is taken once complete");
}
// the square alone differs while the distance is the one written (nothing the loader does: it writes both, the distance
// first): the distance is not the game's, taken as its own it would be scaled twice (n * n)
static void d2_alone(float k, const char *what) {
    fresh(0); frames(4, 3);
    CHECK(is_n(4, "before"), "%s: scaled before", what);
    T[3].d2 *= k;
    frames(4, 3);
    CHECK(T[3].d == GD[3] * 4, "%s: d %g, wanted %g (n * n: %g)", what, T[3].d, GD[3] * 4, GD[3] * 16);
    CHECK(S.game[3] == GD[3], "%s: the game's own distance is %g, wanted %g", what, S.game[3], GD[3]);
    CHECK(T[3].d2 == T[3].d * T[3].d, "%s: d2 %g is not d squared %g", what, T[3].d2, T[3].d * T[3].d);
    CHECK(is_n(4, what), "%s: every entry the game's times 4", what);
    frames(4, 200);
    CHECK(is_n(4, "200 frames"), "%s: nothing builds up", what);
    frames(8, 3);
    CHECK(is_n(8, "then 8"), "%s: a setting change afterwards scales from the game's own", what);
}
static void t_d2_alone(void) {
    d2_alone(1.0005f, "T1 d2 + 0.05%");  // (inside the plausibility tolerance: the case that was adopted)
    d2_alone(2.0f, "T2 d2 x 2");         // (outside it: stayed skipped, never made consistent)
    d2_alone(0.0f, "d2 zero");
    // the game's own rewrite of both still wins
    fresh(0); frames(4, 3);
    T[3].d = 9, T[3].d2 = 81;
    frames(4, 3);
    CHECK(S.game[3] == 9 && T[3].d == 36 && T[3].d2 == 1296, "the game's own new pair: game %g d %g d2 %g", S.game[3], T[3].d, T[3].d2);
}

static void t_new_manager(void) {
    fresh(0); frames(8, 5);
    uint64_t old = MGR; static AnimStep T2[NE]; static int Q2[2 * PANIM_QUOTAS];
    memcpy(T2, T, sizeof T); memcpy(Q2, Q, sizeof Q);   // (the old one stays as it was)
    MGR = old + 0x10000; memset(T, 0, sizeof T); memset(Q, 0, sizeof Q);
    CHECK(!(frames(8, 1) & PANIM_ACTIVE), "a new manager still zeroed: nothing touched");
    game_data(0); out_A();
    int r = frames(4, 1);
    CHECK((r & PANIM_NEW) && is_n(4, "new manager"), "a new manager is scaled from its own values");
    frames(4, 200);
    CHECK(is_n(4, "new manager 200"), "stable");
    MGR = old;
}
static void t_reboot_same_address(void) {
    fresh(0); frames(8, 5);
    zero();                              // the constructor, seen by a frame
    CHECK(!(frames(8, 3) & PANIM_ACTIVE), "zeroed tables: inert");
    out_A();
    int r = frames(8, 1);
    CHECK((r & PANIM_NEW) && is_n(8, "reboot seen"), "reload after the zeroing is scaled once");
    frames(8, 200);
    CHECK(is_n(8, "reboot seen 200"), "stable");
    // ...and one no frame saw zeroed: the loader's values land over scaled ones
    zero(); out_A();
    frames(8, 2);
    CHECK(is_n(8, "reboot unseen"), "reboot not seen between frames");
    // ...at another game data (a different build's values at the same address)
    zero(); game_data(0.5f); out_A();
    frames(8, 2);
    CHECK(is_n(8, "reboot other data"), "other data at the same address");
    // a reboot after a partial first load: the quota alone first
    zero(); game_data(0); out_B(); frames(8, 2);
    CHECK(!(frames(8, 1) & PANIM_ACTIVE), "tables still zero: inert");
    out_A(); frames(8, 3);
    CHECK(is_n(8, "reboot B then A"), "quota first, then the tables");
}
static void t_fractional(void) {
    fresh(0.1f); frames(1, 2); frames(8, 30);
    CHECK(is_n(8, "fractional"), "game distances with fractions, 8x");
    frames(3, 5); CHECK(is_n(3, "fractional 3"), "...then 3x");
    out_A(); frames(3, 5); CHECK(is_n(3, "fractional reload"), "...then reloaded");
    fresh(0.37f); frames(16, 200);
    CHECK(is_n(16, "fractional 16"), "16x over 200 frames");
}
static void t_invalid(void) {  // entries that are not plausible are never taken as the game's
    fresh(0); frames(8, 5);
    T[7].d = 5000000.0f; T[7].d2 = T[7].d * T[7].d;  // not a distance
    frames(8, 3);
    CHECK(T[7].d == 5000000.0f, "an implausible entry is left alone, not scaled");
    T[7].d = GD[7]; T[7].d2 = GD[7] * GD[7];
    frames(8, 3);
    CHECK(is_n(8, "after invalid"), "and taken once the game writes a real one");
    memset(&S, 0, sizeof S); zero(); game_data(0); out_A();
    T[5].d = 3; T[5].d2 = 9;  // not farther than the one before it
    CHECK(!(frames(8, 1) & PANIM_ACTIVE), "a table not in order: nothing touched at the first look");
    game_data(0); out_A();
    CHECK((frames(8, 1) & PANIM_ACTIVE) && is_n(8, "after order"), "fine once it is");
}
static void t_rates_never_touched(void) {
    fresh(0); frames(16, 50); out_C(); frames(16, 50); out_B(); frames(16, 50);
    for (int i = 0; i < NE; i++) CHECK(T[i].rate == GR[i], "rate of step %d changed", i);
    for (int i = 0; i < PANIM_QUOTAS; i++) CHECK(Q[2 * i + 1] == GQ[2 * i + 1], "quota rate %d changed", i);
}

int main(void) {
    t_basic();
    t_loader("A all", out_A, true);
    t_loader("B quota only", out_B, false);
    t_loader("C profile 0 + quota", out_C, false);
    t_loader("D tables, no quota", out_D, false);
    t_loader("E nothing", out_E, false);
    t_loader_then_change();
    t_torn();
    t_d2_alone();
    t_new_manager();
    t_reboot_same_address();
    t_fractional();
    t_invalid();
    t_rates_never_touched();
    printf("panim: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
