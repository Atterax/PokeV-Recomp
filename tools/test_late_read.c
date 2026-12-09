// The late controller read's steering (runtime/nvn/late_read.c) against simulated 30 fps frames, closed loop: each
// frame the game reads the controller R ms into its frame time, after the wait, then steps the world (W ms); the
// presenting thread takes the frame at the start of the next frame time, and its gap - its own ~2 ms - grows by however
// late the frame was. A wait the frame can't afford shows up there; one it can, doesn't (the reviewer's open-loop
// model: a frame that always fits). A little lateness is what the steering feels its way with (the display lock's
// ~9 ms from the GPU's done to the vsync takes it); the checks bound its mean, and its worst near the drop rule's
// 3 ms (a frame that much over the median is when it drops: one can come that late before it does).
// usage: test_late_read [case [t]]: no case prints how many there are; t traces every 30th frame.
#include "../runtime/nvn/late_read.h"
#include <stdio.h>
#include <stdlib.h>

static uint64_t rng = 88172645463325252ull;
static double urand(void) {  // [0, 1)
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return (double)(rng >> 11) / 9007199254740992.0;
}

#define T 33.333  // ms, a frame time at 30 fps
#define R 1.0     // ms into the frame time the game's first controller read comes

typedef struct {
    const char *name;
    double own_jitter;          // the presenting thread's own time: 2 ms +- this
    double (*work)(int frame);  // the game's work after the read, ms
    int frames;
    // checks over the last half (the steady state), or from frame `from`
    double wait_min, wait_max;  // the mean wait (ms) within
    double late_mean_max;       // the frames' mean lateness (the presenting thread waited for them, ms) at most
    double late_max;            // and none later than this (ms)
    int from;                   // (0: the last half)
} Case;

static double w_light(int f) { (void)f; return 4.0 + (urand() - 0.5); }                       // a menu: always fits
static double w_typical(int f) { (void)f; return 12.0 + 2.0 * (urand() - 0.5); }              // the open world
static double w_noisy(int f) {                                                                 // a busy town
    (void)f;
    double w = 12.0 + 4.0 * (urand() - 0.5);
    if (urand() < 0.05) w += 6.0 * urand();  // (now and then a heavier frame)
    return w;
}
static double w_step(int f) { return (f < 1500 ? 8.0 : 18.0) + 2.0 * (urand() - 0.5); }      // the work grows at once
static double w_heavy(int f) { (void)f; return 31.0 + 2.0 * (urand() - 0.5); }                // no room at all

static const Case cases[] = {
    // the reviewer's model: a regular presenting thread (jitter well under 1 ms) and a frame that always fits - the
    // wait goes to its bound and stays, and no frame is late for it
    {"frame always fits, regular presenter (open loop)", 0.3, w_light, 3000, 24.9, 25.0, 0.0, 0.0, 0},
    // a regular presenting thread and the world's ~12 ms: the wait settles near the room (33.3 - 1 - 12 = ~20 ms)
    // and stays there, not at the bound with every frame late
    {"regular presenter, typical work", 0.3, w_typical, 3000, 15.0, 20.5, 0.6, 3.5, 0},
    {"noisier presenter, typical work", 1.0, w_typical, 3000, 14.0, 20.5, 0.6, 3.5, 0},
    // (the heavier frames - up to 6 ms more, 5% of them - come late whatever the wait: their worst is theirs)
    {"busy town: heavier frames now and then", 0.5, w_noisy, 3000, 8.0, 19.5, 0.6, 8.0, 0},
    // the work grows from 8 to 18 ms: the wait (near 24) comes down to the new room (~14) within a few seconds
    {"work grows at once (8 -> 18 ms)", 0.3, w_step, 3000, 9.0, 14.5, 0.6, 3.5, 1800},
    // the game's own work fills the frame (late by up to ~0.7 ms with no wait): the wait stays near 0
    {"no room: work fills the frame", 0.3, w_heavy, 3000, 0.0, 1.0, 0.8, 3.5, 0},
};
#define NCASES (int)(sizeof cases / sizeof *cases)

int main(int argc, char **argv) {
    if (argc < 2) { printf("%d\n", NCASES); return 0; }
    const Case *c = &cases[atoi(argv[1])];
    int trace = argc > 2;
    LrSteer s = {0};
    int from = c->from ? c->from : c->frames / 2, n = 0, at_max = 0;
    double wsum = 0, late_sum = 0, late_worst = 0;
    for (int f = 0; f < c->frames; f++) {
        double w = s.wait / 1e6;                       // this frame's wait
        double late = R + w + c->work(f) - T;          // the game's frame past the next frame time's start
        if (late < 0) late = 0;
        double gap = 2.0 + c->own_jitter * 2.0 * (urand() - 0.5) + late;
        int what;
        lr_step(&s, (uint64_t)(gap * 1e6), &what);
        if (trace && (f % 30 == 29 || what == LR_KNEE || what == LR_DROP))
            printf("  %5d wait %5.1f late %4.1f gap %4.1f %s own %.2f cap %.1f\n", f, w, late, gap,
                   (const char *[]){"hold", "creep", "ease", "DROP", "KNEE"}[what], s.own / 1e6, s.cap / 1e6);
        if (f >= from) {
            n++, wsum += w, late_sum += late;
            if (late > late_worst) late_worst = late;
            at_max += s.wait == LR_WAIT_MAX_NS;
        }
    }
    double wmean = wsum / n, lmean = late_sum / n;
    int ok = wmean >= c->wait_min && wmean <= c->wait_max && lmean <= c->late_mean_max && late_worst <= c->late_max;
    printf("%s %-50s wait %.1f ms (%.1f-%.1f), frames late %.2f ms on average (at most %.1f), worst %.2f (at most "
           "%.1f), at the bound %.0f%%\n", ok ? "ok  " : "FAIL", c->name, wmean, c->wait_min, c->wait_max, lmean,
           c->late_mean_max, late_worst, c->late_max, 100.0 * at_max / n);
    return !ok;
}
