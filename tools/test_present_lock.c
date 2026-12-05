// The 30 fps display lock (runtime/nvn/present_lock.c) against simulated displays: no window, no GPU.
// Build + run: tools/test_present_lock.py. Each case runs 10 simulated minutes twice with the same random frames: once
// as main does (the plain 2 x 16.67 ms timer, the lock never fed) and once with the lock fed as device.c's present
// waiter feeds it. The game: a frame's work 4-24 ms, then present_pace's timer (the same lines as objects.c), the
// present 0.5-2.5 ms after the timer (the render thread and the recorder), the image shown on the display's next vsync
// at least 0.2 ms later (a fixed-rate display), as it comes (VRR: no sooner than its fastest refresh after the last; or
// immediate), and seen by the waiter 0-0.3 ms after (its wake-up).
// A short frame: an image on screen at least 4 ms less than a 30 fps frame (50 / 17 at 60 Hz, 25 at 120).
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/nvn/present_lock.h"

typedef enum { FIXED, VRR, IMMEDIATE } Kind;
typedef struct {
    const char *name;
    Kind kind;
    double hz, reported_hz;  // the display's real refresh (VRR: its fastest), and what its mode says
    int hitches;             // frames of 45 ms spread over the run (a load, a save)
    double wake_ms;          // the waiter's wake-up: 0 to this late (0: 0.3 ms); negative: also 1 in 200 5-12 ms late
    // expectations with the lock: fps (0: 30.00), whether it should end locked, whether main shows slips
    double fps;
    bool locked, main_slips, no_short;
    bool phase_moved;  // a brief lock leaves the plain timer at another phase: its short frames are that phase's luck
    double ready_ms;   // the image ready (the GPU done) 0.5 ms + 0 to this after the present timer (0: 2)
    bool busy;         // after each load 300 frames of 25-45 ms work (a fast travel's arrival: images off the beat)
} Case;

static const Case cases[] = {
    {"60 Hz", FIXED, 60, 60, 0, 0, 0, true, false, true},
    {"60 Hz, display clock 0.02% fast", FIXED, 60.012, 60, 0, 0, 30.006, true, true, true},
    {"59.94 Hz", FIXED, 60000.0 / 1001, 59.94, 0, 0, 30000.0 / 1001, true, true, true},
    {"60 Hz with 6 hitches and 6 loads", FIXED, 60.012, 60, 6, 0, -1, true, true, false},
    {"60 Hz, the waiter waking 0-1.5 ms late", FIXED, 60.012, 60, 0, 1.5, 30.006, true, true, true},
    {"60 Hz, the waiter 1 in 200 5-12 ms late", FIXED, 60.012, 60, 0, -1, 30.006, true, true, true},
    {"75 Hz", FIXED, 75, 75, 0, 0, 0, false, false, false},
    {"120 Hz", FIXED, 120, 120, 0, 0, 0, false, false, false},
    {"144 Hz", FIXED, 144, 144, 0, 0, 0, false, false, false},
    {"165 Hz", FIXED, 165, 165, 0, 0, 0, false, false, false},
    {"240 Hz", FIXED, 240, 240, 0, 0, 0, false, false, false},
    {"VRR up to 144 Hz", VRR, 144, 144, 0, 0, 0, false, false, false},
    {"VRR up to 144 Hz, its mode saying 60", VRR, 144, 60, 0, 0, 0, false, false, false},
    {"immediate, 60 Hz", IMMEDIATE, 60, 60, 0, 0, 0, false, false, false},
    {"120 Hz, its mode saying 60", FIXED, 120, 60, 0, 0, 0, false, false, false, true},
    // (a player's route, 2026-12-04: the lock turned off as "VRR" on a fixed 60 Hz display after a fast travel)
    {"60 Hz, GPU done 0.5-12 ms, busy after loads", FIXED, 60.012, 60, 6, 0, -1, true, true, false, false, 12, true},
};
#define NCASES (int)(sizeof cases / sizeof cases[0])

static uint64_t rng;
static double rnd(void) {  // [0, 1)
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return (double)(rng >> 11) / 9007199254740992.0;
}

typedef struct { double fps; int shorts, shorts_late; bool locked; } Result;

#define FRAMES 18000  // 10 min at 30 fps
static Result run(const Case *c, bool lock) {
    rng = 12345;
    double vsync = 1e9 / c->hz, phase0 = 3.1e6;  // (the display's first vsync, ns)
    uint64_t t = 1000000000ull, next = 0;         // the game's clock; present_pace's timer
    double last_shown = 0, first_shown = 0, prev_d = 0;
    int shorts = 0, shorts_late = 0;
    if (lock) plock_reset(c->reported_hz, c->kind == IMMEDIATE);
    for (int f = 0; f < FRAMES; f++) {
        double work = 4e6 + rnd() * 20e6;
        if (c->hitches && f % (FRAMES / c->hitches) == FRAMES / c->hitches / 2) work = 45e6;
        if (c->hitches && f % (FRAMES / c->hitches) == FRAMES / c->hitches / 4) work = 400e6;  // (a load)
        if (c->busy && c->hitches) {
            int since_load = f % (FRAMES / c->hitches) - FRAMES / c->hitches / 4;
            if (since_load > 0 && since_load <= 300) work = 25e6 + rnd() * 20e6;
        }
        t += (uint64_t)work;
        // ---- objects.c present_pace, interval 2
        uint64_t period = 33333334ull, now = t;
        if (lock) { uint64_t p = plock_period30(); if (p) period = p; }
        if (next > now && next - now <= period) t = next;
        else { next = now; if (lock) plock_rephase(); }
        next += period;
        // ---- the present and the display
        double present = (double)t + 0.5e6 + rnd() * (c->ready_ms > 0 ? c->ready_ms : 2) * 1e6, shown;
        if (c->kind == FIXED) shown = phase0 + ceil((present + 0.2e6 - phase0) / vsync) * vsync;
        else if (c->kind == VRR) shown = fmax(present + 0.2e6, last_shown + vsync);
        else shown = present + 0.1e6;
        double seen = shown + rnd() * (c->wake_ms > 0 ? c->wake_ms : 0.3) * 1e6;
        if (c->wake_ms < 0 && rnd() < 1.0 / 200) seen += 5e6 + rnd() * 7e6;
        if (lock) plock_shown((uint64_t)f + 1, (uint64_t)present, (uint64_t)seen);
        if (f) {
            double d = shown - last_shown;  // the last image's time on screen
            bool s = d < 33333333.0 - 4e6;
            // (a hitch's own frame and the one after don't count: the hitch is the game's)
            bool hitch_near = c->hitches && (prev_d > 40e6 || d > 40e6);
            if (s && !hitch_near) shorts++, shorts_late += f > FRAMES / 30;  // (late: after the first 20 s)
            prev_d = d;
        } else first_shown = shown;
        last_shown = shown;
    }
    Result r = {(FRAMES - 1) / ((last_shown - first_shown) / 1e9), shorts, shorts_late, lock && plock_period30() != 0};
    return r;
}

int main(int argc, char **argv) {
    if (argc < 2) { printf("%d\n", NCASES); return 0; }
    const Case *c = &cases[atoi(argv[1])];
    Result m = run(c, false), l = run(c, true);
    double want = c->fps > 0 ? c->fps : 30.0;
    bool ok = true;
    char why[256] = "";
    if (c->fps >= 0 && fabs(l.fps - want) > 0.01) ok = false, snprintf(why, sizeof why, "fps %.3f, not %.3f", l.fps, want);
    else if (l.locked != c->locked) ok = false, snprintf(why, sizeof why, "%s at the end", l.locked ? "locked" : "not locked");
    else if (c->no_short && l.shorts_late) ok = false, snprintf(why, sizeof why, "%d short frames after the first 20 s", l.shorts_late);
    else if (!c->locked && !c->phase_moved && l.shorts > m.shorts) ok = false, snprintf(why, sizeof why, "%d new short frames", l.shorts - m.shorts);
    else if (c->locked && l.shorts > m.shorts) ok = false, snprintf(why, sizeof why, "more short frames than the plain timer");
    else if (c->main_slips && !m.shorts) ok = false, snprintf(why, sizeof why, "the plain timer showed no slips (the case tests nothing)");
    printf("%-42s plain timer: %.3f fps, %3d short | lock: %.3f fps, %3d short, %-10s %s%s\n", c->name, m.fps, m.shorts,
           l.fps, l.shorts, l.locked ? "locked" : "not locked", ok ? "ok" : "FAILED: ", why);
    return ok ? 0 : 1;
}
