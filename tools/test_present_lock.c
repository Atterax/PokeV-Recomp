// The 30 fps display lock (runtime/nvn/present_lock.c) against simulated displays: no window, no GPU.
// Build + run: tools/test_present_lock.py. Each case runs 10 simulated minutes twice with the same random frames - and
// that for RUNS seeds, each with the display's vsyncs at another phase to the game's clock -: once as main does (the
// plain 2 x 16.67 ms timer, the lock never fed) and once with the lock fed as device.c's present waiter feeds it. The game: a frame's work 4-24 ms, then present_pace's timer (the same lines as objects.c), the
// present 0.5-2.5 ms after the timer (the render thread and the recorder), the image shown on the display's next vsync
// at least 0.2 ms later (a fixed-rate display), as it comes (VRR: no sooner than its fastest refresh after the last; or
// immediate), and seen by the waiter 0-0.3 ms after (its wake-up).
// A short frame: an image on screen at least 4 ms less than a 30 fps frame (50 / 17 at 60 Hz, 25 at 120). Every run of
// a case must pass its checks, but a case whose lock only comes on briefly (120 Hz with its mode saying 60: the phase
// check turns it off) is judged on all its runs together: while on, its steering moves the timer, and a phase's short
// frames are its luck - so the lock must give the plain timer back its own phase (present_lock.c steps it back):
// each run's short frames at most 1.1 x the plain timer's + 30 (the brief lock's own: its steering sweeps the phase
// over a vsync or two), and over all the runs at most the plain timer's + 30 a run. (Before the step back: 2.5 x the
// plain timer's, 8 of 12 phases with short frames all through the run where the plain timer had none.)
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
    int resets;        // new swapchains spread over the run (a resize, a display mode change: device.c plock_unlock, then
                       // the waiter's plock_reset) - the lock starts over, and must lock again
    bool switch60;     // 3 times 30 s at 60 fps (present interval 1: the F1 menu's 60 fps, or the game's own) and back
    double swing_ms;   // the GPU's last work moving within 0 to this ms in ramps of 0.2-0.45 ms a frame, each 20-80
                       // frames one way (the camera turning, walking into a busier place): often faster than the
                       // steering's 0.25 ms a frame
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
    // (a player's sessions, 2026-12-10: the lock off as "VRR" on a fixed 60 Hz display, the camera turning - a check's
    // images all on the beat, 2.7 ms late on average)
    {"60 Hz, the GPU's work moving 0-14 ms in ramps", FIXED, 60.012, 60, 0, 0, 30.006, true, true, true, .swing_ms = 14},
    {"60 Hz, 3 new swapchains", FIXED, 60.012, 60, 0, 0, 30.006, true, true, true, false, 0, false, 3},
    {"60 Hz, 30 -> 60 -> 30 fps 3 times", FIXED, 60.012, 60, 0, 0, -1, true, true, true, false, 0, false, 0, true},
    {"59.94 Hz, 30 -> 60 -> 30 fps 3 times, 3 new swapchains", FIXED, 60000.0 / 1001, 59.94, 0, 0, -1, true, true, true,
     false, 0, false, 3, true},
};
#define NCASES (int)(sizeof cases / sizeof cases[0])

static uint64_t rng;
static double rnd(void) {  // [0, 1)
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return (double)(rng >> 11) / 9007199254740992.0;
}

typedef struct { double fps; int shorts, shorts_late; bool locked; int locks; } Result;
#define RUNS 12

#define FRAMES 18000  // 10 min at 30 fps
static Result run(const Case *c, bool lock, int seed) {
    rng = 12345 + 7919ull * (uint64_t)seed;
    double vsync = 1e9 / c->hz, phase0 = 3.1e6 + vsync * seed / RUNS;  // (the display's first vsync, ns)
    uint64_t t = 1000000000ull, next = 0;         // the game's clock; present_pace's timer
    double last_shown = 0, first_shown = 0, prev_d = 0;
    int shorts = 0, shorts_late = 0, settled_from = FRAMES / 30, prev_interval = 2, locks = 0;  // (late: after the first 20 s)
    bool was_locked = false;
    if (lock) plock_reset(c->reported_hz, c->kind == IMMEDIATE);
    for (int f = 0; f < FRAMES; f++) {
        int interval = 2;
        if (c->switch60 && f % 6000 >= 2000 && f % 6000 < 3800) interval = 1;  // (30 s at 60 fps every 6000 frames)
        if (c->resets && f % (FRAMES / c->resets) == FRAMES / c->resets * 3 / 4) {  // (at 30 fps: the pacer sees it off)
            // (a new swapchain: the lock off at once, the waiter starting over with the next image - and as at the start,
            // 20 s to lock again and settle)
            if (lock) plock_unlock(), plock_reset(c->reported_hz, c->kind == IMMEDIATE);
            settled_from = f + FRAMES / 30;
        }
        // (back to 30 fps: the lock was kept - the 60 fps images are on the grid too - and the phase steers back within
        // SETTLE images: 5 s)
        if (interval == 2 && prev_interval == 1 && settled_from < f + 150) settled_from = f + 150;
        double work = interval == 1 ? 4e6 + rnd() * 8e6 : 4e6 + rnd() * 20e6;
        if (c->hitches && f % (FRAMES / c->hitches) == FRAMES / c->hitches / 2) work = 45e6;
        if (c->hitches && f % (FRAMES / c->hitches) == FRAMES / c->hitches / 4) work = 400e6;  // (a load)
        if (c->busy && c->hitches) {
            int since_load = f % (FRAMES / c->hitches) - FRAMES / c->hitches / 4;
            if (since_load > 0 && since_load <= 300) work = 25e6 + rnd() * 20e6;
        }
        t += (uint64_t)work;
        // ---- objects.c present_pace
        uint64_t period = 16666667ull * (uint64_t)interval, now = t;
        if (lock && interval == 2) {
            uint64_t p = plock_period30();  // (only here: it hands the pacer each image's steering once)
            if (p) period = p;
            locks += p && !was_locked, was_locked = p != 0;
        }
        if (next > now && next - now <= period) t = next;
        else { next = now; if (lock && interval == 2) plock_rephase(); }
        next += period;
        // ---- the present and the display
        double present = (double)t + 0.5e6 + rnd() * (c->ready_ms > 0 ? c->ready_ms : 2) * 1e6, shown;
        if (c->swing_ms > 0) {
            static double sw, slope;
            static int left;
            if (f == 0) sw = 0, slope = 0, left = 0;
            if (--left <= 0) left = 20 + (int)(rnd() * 60), slope = (rnd() < 0.5 ? -1 : 1) * (0.2 + rnd() * 0.25);
            sw += slope;
            if (sw < 0 || sw > c->swing_ms) slope = -slope, sw = sw < 0 ? 0 : c->swing_ms;
            present += sw * 1e6;
        }
        if (c->kind == FIXED) shown = phase0 + ceil((present + 0.2e6 - phase0) / vsync) * vsync;
        else if (c->kind == VRR) shown = fmax(present + 0.2e6, last_shown + vsync);
        else shown = present + 0.1e6;
        double seen = shown + rnd() * (c->wake_ms > 0 ? c->wake_ms : 0.3) * 1e6;
        if (c->wake_ms < 0 && rnd() < 1.0 / 200) seen += 5e6 + rnd() * 7e6;
        if (lock) plock_shown((uint64_t)f + 1, (uint64_t)present, (uint64_t)seen);
        if (f) {
            double d = shown - last_shown;  // the last image's time on screen
            bool s = d < 33333333.0 - 4e6;
            // (a hitch's own frame and the one after don't count: the hitch is the game's; nor 60 fps images, nor the
            // first 30 fps one after them - shown one period after the last 60 fps one)
            bool hitch_near = c->hitches && (prev_d > 40e6 || d > 40e6);
            if (s && !hitch_near && interval == 2 && prev_interval == 2) shorts++, shorts_late += f > settled_from;
            prev_d = d;
        } else first_shown = shown;
        last_shown = shown;
        prev_interval = interval;
    }
    Result r = {(FRAMES - 1) / ((last_shown - first_shown) / 1e9), shorts, shorts_late, lock && plock_period30() != 0, locks};
    return r;
}

// one run's checks (a case judged on all its runs together - phase_moved - skips the short frame comparisons here)
static bool check(const Case *c, Result m, Result l, char *why, size_t n) {
    double want = c->fps > 0 ? c->fps : 30.0;
    if (c->fps >= 0 && fabs(l.fps - want) > 0.01) return snprintf(why, n, "fps %.3f, not %.3f", l.fps, want), false;
    if (l.locked != c->locked) return snprintf(why, n, "%s at the end", l.locked ? "locked" : "not locked"), false;
    // (each new swapchain: the lock off, and on again)
    if (c->locked && l.locks != 1 + c->resets) return snprintf(why, n, "locked %d times, not %d", l.locks, 1 + c->resets), false;
    if (c->no_short && l.shorts_late) return snprintf(why, n, "%d short frames after settling", l.shorts_late), false;
    if (!c->locked && !c->phase_moved && l.shorts > m.shorts) return snprintf(why, n, "%d new short frames", l.shorts - m.shorts), false;
    if (c->locked && l.shorts > m.shorts) return snprintf(why, n, "more short frames than the plain timer"), false;
    if (c->main_slips && !m.shorts) return snprintf(why, n, "the plain timer showed no slips (the case tests nothing)"), false;
    return true;
}

// ---- the phase check's "two in a row": the lock fed by hand, image by image, no pacer, on a perfect 60 Hz grid at
// 30 fps. Only the lock's own answer is looked at (plock_period30(): 0 once it is off). A check is 2 x SETTLE images
// (present_lock.c's; if it moves, the "off" scenarios stop turning it off: they fail). An image's phase is how long
// it was ready before its vsync: 0.1 of a period is early (a VRR display's), 0.5 the middle, 0.9 late.
#define SETTLE 60
#define W (2 * SETTLE)
#define P_NS (1e9 / 60.0)
typedef enum { EARLY = 10, MIDDLE = 50, LATE = 90 } Phase;
static uint64_t u_id;
static double u_shown;
static void u_image(int beats, Phase ph) {  // (beats: 2 periods after the last image is on the 30 fps beat, 3 is off it)
    u_shown += beats * P_NS;
    plock_shown(++u_id, (uint64_t)(u_shown - ph / 100.0 * P_NS), (uint64_t)u_shown);
}
static void u_feed(int n, Phase ph) { while (n-- > 0) u_image(2, ph); }
static bool u_start(void) {  // (locked on the 121st image, the 120th chained to the one before: a clean start)
    u_id = 0, u_shown = 1e9;
    plock_reset(60, false);
    u_feed(121, MIDDLE);
    return plock_period30() != 0;
}
// A scenario: what it feeds, then one more image (an unwinding lock goes off with the next) and the lock's state.
// Each runs in its own process: plock_period30() moves the timer's count the unwinding steps back, so it is asked once.
typedef struct { const char *name; bool locked; const char *steps; } Unit;
// steps: 'E' the first check, early (W - 1 images: the lock's own counted one), 'e' 'm' 'l' a check of W early / middle /
// late images, 'r' the pacer starting over (plock_rephase: the next image starts the check, one of its W), 'o' an image
// off the beat (the check starts over after it), 'X' the one more image
static const Unit units[] = {
    {"checks: early, early (VRR): off", false, "EeX"},
    {"checks: early, rephase, early: on", true, "EreX"},
    {"checks: early, rephase, early, early: off", false, "EreeX"},
    {"checks: early, image off the beat, early: on", true, "EoeX"},
    {"checks: early, image off the beat, early, early: off", false, "EoeeX"},
    {"checks: early, middle, early: on", true, "EmeX"},
    {"checks: early, middle, early, early: off", false, "EmeeX"},
    {"checks: early, late, early: on", true, "EleX"},
    {"checks: early, late, early, early: off", false, "EleeX"},
};
#define NUNITS (int)(sizeof units / sizeof units[0])

static bool unit(const Unit *u) {
    if (!u_start()) return printf("%-54s FAILED: not locked to start with\n", u->name), false;
    for (const char *p = u->steps; *p; p++) {
        switch (*p) {
        case 'E': u_feed(W - 1, EARLY); break;  // (the first check: from the lock image)
        case 'e': u_feed(W, EARLY); break;
        case 'm': u_feed(W, MIDDLE); break;
        case 'l': u_feed(W, LATE); break;
        case 'r': plock_rephase(); break;
        case 'o': u_image(3, EARLY); break;
        case 'X': u_image(2, EARLY); break;
        }
    }
    bool locked = plock_period30() != 0;
    printf("%-54s %s\n", u->name, locked == u->locked ? "ok" : locked ? "FAILED: still locked" : "FAILED: off");
    return locked == u->locked;
}

int main(int argc, char **argv) {
    if (argc < 2) { printf("%d\n", NCASES + NUNITS); return 0; }
    if (atoi(argv[1]) >= NCASES) return unit(&units[atoi(argv[1]) - NCASES]) ? 0 : 1;
    const Case *c = &cases[atoi(argv[1])];
    bool ok = true;
    char why[256] = "";
    int ms[RUNS], ls[RUNS], m_sum = 0, l_sum = 0;
    double m_fps = 0, l_fps = 0;
    int l_locked = 0;
    int only = argc > 2 ? atoi(argv[2]) : -1;  // (one seed / phase: with -v its log lines alone)
    for (int i = 0; i < RUNS; i++) {
        if (only >= 0 && i != only) { ms[i] = ls[i] = 0; continue; }
        Result m = run(c, false, i), l = run(c, true, i);
        ms[i] = m.shorts, ls[i] = l.shorts;
        m_sum += m.shorts, l_sum += l.shorts, m_fps += m.fps / RUNS, l_fps += l.fps / RUNS, l_locked += l.locked;
        char w[200];
        if (ok && !check(c, m, l, w, sizeof w)) ok = false, snprintf(why, sizeof why, "run %d (seed / phase %d): %s", i, i, w);
    }
    if (ok && c->phase_moved) {  // (the lock's phases no worse than the plain timer's: the run's own and over all)
        for (int i = 0; i < RUNS && ok; i++)
            if (ls[i] > ms[i] * 1.1 + 30) ok = false, snprintf(why, sizeof why, "run %d: %d short frames, the plain timer's %d", i, ls[i], ms[i]);
        if (ok && l_sum > m_sum + 30 * RUNS) ok = false, snprintf(why, sizeof why, "%d short frames over the runs, the plain timer's %d", l_sum, m_sum);
    }
    printf("%-42s plain timer: %.3f fps, %4d short | lock: %.3f fps, %4d short, locked %2d/%d  %s%s\n", c->name, m_fps,
           m_sum, l_fps, l_sum, l_locked, RUNS, ok ? "ok" : "FAILED: ", why);
    if (c->phase_moved || !ok) {  // (the per-run counts: the distributions compared, or the failing run's neighbours)
        printf("    short frames per seed / phase, plain timer:");
        for (int i = 0; i < RUNS; i++) printf(" %d", ms[i]);
        printf("\n    short frames per seed / phase, lock:       ");
        for (int i = 0; i < RUNS; i++) printf(" %d", ls[i]);
        printf("\n");
    }
    return ok ? 0 : 1;
}
