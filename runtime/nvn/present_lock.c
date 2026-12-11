// The 30 fps mode's display lock. Scarlet / Violet's 30 fps (present interval 2) on a 60 Hz display: the present
// timer alone (objects.c present_pace, 2 x 16.67 ms) isn't tied to the display's vsyncs, and a player's monitor
// (2026-12-01, a still character) showed a frame for 50 ms and the next for 17 every ~8.5 s - the images went out
// ~1.8 ms before the vsync they were shown on, so a frame a couple of ms slower missed it. So, on a display that has
// shown it is a steady ~60 Hz, the timer follows the display's vsyncs instead:
// - The display's period is measured from when the images were shown (the Vulkan backend's present waiter,
//   vkWaitForPresentKHR: device.c): the spacing of two consecutive ones over the whole vsyncs between them (seeded from
//   the display mode's refresh rate: at 30 fps a 120 Hz display's spacing is 33.3 ms too), filtered, with its
//   deviation.
// - Locked only with 120 such samples in a row, a deviation under 1 ms, a period within 2% of 16.67 ms and no
//   immediate present mode. Anything else - 75 / 120 / 144 / 165 / 240 Hz, no VK_KHR_present_wait, a hidden window,
//   LARECOMP_PRESENT_LOCK=0 - is the plain timer, exactly as before: plock_period30() says 0.
// - Locked, a frame is two measured periods (a 59.94 Hz display: 29.97 fps, every image on its own two vsyncs - not
//   30.00 with a 50 / 17 pair every 17 s), and each image's phase (ready to shown, folded into one period: ready is
//   the GPU finishing it, as the image goes out before its last work - objects.c low_latency) is
//   steered toward half a period - the most room either way - by moving the next frame at most 0.25 ms (a tenth of
//   the error). A late image (a vsync late) still gives its phase: the fold makes it.
// - A display that isn't a fixed grid of vsyncs (VRR, a compositor that shows each image as it comes) can look like
//   60 Hz at 30 fps, but there the phase never settles: the image is shown just after its present whatever the timer
//   does, and the steering would pull the timer the same way every frame (the game running fast). From any phase the
//   steering settles within 60 images, so a phase still an eighth of a period early on average over the next 60 on the
//   30 fps beat (counted from the lock, from the pacer starting its timer over or from an image off the beat: a load's
//   don't count; either one starts the count of checks in a row over too), in two such checks in a row, turns the
//   lock off until the next swapchain (late never does: a VRR
//   display or a finer grid can't show an image after the middle of a 60 Hz period). So does a
//   period that moves over 1.5% while locked (there it follows the timer: the image spacing is the timer's).
//   The lock off for any other reason (the timing unsteady) needs 120 good samples again.
// - Going off because the display isn't a 60 Hz grid after all (the phase or period checks above, the timing
//   unsteady), the lock first steps the timer back - at the steering's own 0.25 ms a frame - to the last phase known
//   good (the lock's start, the pacer starting over, the last phase check passed; the pacer counts how far each
//   locked frame moved its timer from the plain timer's - the period measured, and the steering: g_applied). A 120 Hz
//   display whose mode says 60 looks like 60 Hz at 30 fps (a 33.3 ms spacing), and the steering's target, half a
//   60 Hz period, is on one of its vsyncs - its worst phase -, where the lock would otherwise leave the plain timer
//   (tools/test_present_lock.py, over 12 phases: 2.5x the plain timer's short frames, now its own + ~10).
// LARECOMP_PRESENT_LOCK=0: off (device.c measures nothing); =2: measured, never locked (with the log: the plain
// timer's slips). LARECOMP_PRESENT_LOG=1: every 300 images, how many came a vsync off, the phase, the period; each slip with its time.
// Lock / unlock: always logged. tools/test_present_lock.py: the lock against simulated displays.
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "../rt.h"
#include "present_lock.h"

#define LOCK_SAMPLES 120
#define LOCK_DEV_NS 1000000.0
#define LOCK_RANGE 0.02
#define NOMINAL_NS (1e9 / 60.0)
#define STEER_MAX_NS 250000.0
#define PLAIN_PERIOD30 33333334ull  // (objects.c present_pace's 2 x 16666667)
#define SETTLE 60  // (images for the steering to settle, then as many to check it did)

// published to the pacer (any thread)
static _Atomic uint64_t g_period2;  // 2 x the measured period, ns; 0: not locked
static _Atomic int64_t g_adj;       // the newest image's steering, ns
static _Atomic uint64_t g_adj_seq;  // bumped with each g_adj
static _Atomic uint64_t g_rephase;  // bumped by the pacer when its timer starts over
static _Atomic int64_t g_applied;   // how far the pacer's frames moved its timer from the plain timer's, ns, summed

// the waiter thread's own
static struct {
    double est, dev;  // the display's period and its deviation, ns
    double est_lock;  // the period when it locked
    int good;         // samples in a row on the vsync grid
    uint64_t last_id, last_shown, rephase;
    bool locked, immediate, blocked;  // blocked: a steering that never settled (VRR): no lock until the next swapchain
    int since;                        // locked: images since the lock or the pacer starting over
    int early;                        // phase checks in a row that found the images shown early in the period (VRR?)
    double err_bias;                  // the phase error's sum over the check's images
    int64_t home;                     // g_applied at the last phase known good: the lock, the pacer starting over, a check passed
    bool unwinding, unwind_block;     // stepping the timer back to home, then off (and blocked)
    const char *unwind_why;
    int log, log_n, log_off;  // (LARECOMP_PRESENT_LOG)
    bool observe;             // (LARECOMP_PRESENT_LOCK=2: measured and logged, never locked - the plain timer's slips)
    double log_phase;
} S = {.log = -1};

static void set_locked(bool on, const char *why) {
    if (on == S.locked) return;
    S.locked = on;
    S.since = 0, S.err_bias = 0, S.unwinding = false, S.early = 0;
    S.home = atomic_load_explicit(&g_applied, memory_order_acquire);
    if (!on) S.good = 0;
    atomic_store_explicit(&g_period2, on ? (uint64_t)llround(2 * S.est) : 0, memory_order_release);
    if (on) S.est_lock = S.est;
    if (on) LOG("[nvn] 30 fps display lock on: display period %.3f ms (deviation %.2f ms)\n", S.est / 1e6, S.dev / 1e6);
    else LOG("[nvn] 30 fps display lock off: %s\n", why);
}

// the phase check starts over - the pacer's timer starting over, an image off the beat: the images before it and after it
// aren't one run of images any more, so two checks either side of it aren't "in a row" (S.early)
static void restart_check(void) { S.since = 0, S.err_bias = 0, S.early = 0; }

void plock_reset(double refresh_hz, bool immediate) {
    set_locked(false, "new swapchain");
    S.est = refresh_hz > 20 && refresh_hz < 1000 ? 1e9 / refresh_hz : NOMINAL_NS;
    S.dev = 0, S.good = 0, S.last_id = 0, S.last_shown = 0;
    S.immediate = immediate, S.blocked = false;
}

void plock_missed(void) { S.last_id = 0; }

// the lock off once the timer is back at the last phase known good (what the steering moved since: the pacer's own count)
static void unwind(const char *why, bool block) {
    if (S.unwinding) return;
    S.unwinding = true, S.unwind_block = block, S.unwind_why = why;
    LOG("[nvn] 30 fps display lock: %s - the timer stepped back %.1f ms first\n", why,
        (atomic_load_explicit(&g_applied, memory_order_acquire) - S.home) / 1e6);
}

void plock_unlock(void) { atomic_store_explicit(&g_period2, 0, memory_order_release); }

void plock_shown(uint64_t id, uint64_t present_ns, uint64_t shown_ns) {
    if (!S.est) plock_reset(0, false);
    if (S.log < 0) {
        S.log = getenv("LARECOMP_PRESENT_LOG") != NULL;
        const char *e = getenv("LARECOMP_PRESENT_LOCK");
        S.observe = e && atoi(e) == 2;
    }
    bool chained = S.last_id && id == S.last_id + 1 && shown_ns > S.last_shown;
    double spacing = chained ? (double)(shown_ns - S.last_shown) : 0;
    S.last_id = id, S.last_shown = shown_ns;
    if (!chained) return;
    double k = round(spacing / S.est);
    if (k < 1) k = 1;
    if (k > 8) return;  // (a load, a hitch: too far apart to count the vsyncs between - the chain starts over)
    double s = spacing / k, r = s - S.est;
    if (fabs(r) > 0.25 * S.est) {
        // (off the grid: the waiter woke late - then the next spacing is off too, so the chain starts over -, or not a
        // fixed-rate display at that period. Not locked: the 120 in a row start over. Locked: skipped - a display that
        // isn't one shows it in the phase, below)
        S.last_id = 0;
        if (!S.locked) S.good = 0;
        return;
    }
    // (the first samples settle the seed quickly; then a slow filter: the waiter's wake-ups are noisy)
    double a = S.good < 16 ? 1.0 / (S.good + 1) : S.good < 64 ? 1.0 / 16 : 1.0 / 64;
    S.est += r * a;
    S.dev += (fabs(r) - S.dev) * (S.good < 16 ? a : 1.0 / 16);
    S.good++;
    bool steady = S.dev < LOCK_DEV_NS && fabs(S.est - NOMINAL_NS) < LOCK_RANGE * NOMINAL_NS;
    if (S.locked && fabs(S.est - S.est_lock) > 0.015 * S.est_lock)
        unwind("the period followed the timer (not a fixed-rate display: a finer grid, VRR?) - off until the next swapchain", true);
    else if (S.locked && !steady) unwind(S.dev >= LOCK_DEV_NS ? "the display's timing unsteady" : "the display isn't ~60 Hz", false);
    else if (!S.locked && steady && S.good >= LOCK_SAMPLES && !S.immediate && !S.blocked && !S.observe) set_locked(true, NULL);
    // the phase: where in the display's period the image was presented, folded (a late image too)
    double margin = shown_ns > present_ns ? (double)(shown_ns - present_ns) : 0;
    double phase = fmod(margin, S.est), err = phase - S.est / 2;
    if (S.log) {
        double vsyncs = round(2 * NOMINAL_NS / S.est);  // (an image's vsyncs at 30 fps: 2 at 60 Hz, 4 at 120)
        bool off = fabs(k - vsyncs) >= 1;
        S.log_off += off;
        S.log_phase += phase;
        if (off) LOG("[nvn] slip: shown %.1f ms after the last, present to vsync %.1f ms, t=%.2f\n", spacing / 1e6, margin / 1e6, shown_ns / 1e9);
        if (++S.log_n == 300) {
            LOG("[nvn] 30 fps on the display: %d of the last 300 images a vsync off, phase %.1f ms, period %.3f ms +-%.2f, %s\n",
                S.log_off, S.log_phase / 300 / 1e6, S.est / 1e6, S.dev / 1e6, S.locked ? "locked" : "not locked");
            S.log_n = S.log_off = 0, S.log_phase = 0;
        }
    }
    if (!S.locked) return;
    int64_t applied = atomic_load_explicit(&g_applied, memory_order_acquire);
    uint64_t rp = atomic_load_explicit(&g_rephase, memory_order_relaxed);
    if (rp != S.rephase) S.rephase = rp, S.home = applied, restart_check();  // (a new phase: it settles again)
    double adj = err / 10;
    if (S.unwinding) {
        // (the steering's phase taken back: the plain timer goes on from the phase it had - a 120 Hz display whose mode
        // says 60 looks like 60 Hz at 30 fps, and the steering's target, half a 60 Hz period, is on one of its vsyncs:
        // its worst phase, where the lock would otherwise leave the plain timer. Stepped at the steering's own pace)
        adj = (double)(S.home - applied);
        if (fabs(adj) < 20000) {
            S.blocked |= S.unwind_block;
            set_locked(false, S.unwind_why);
            return;
        }
    }
    // (stepping back: the plain timer's period, so each step moves it by just that)
    atomic_store_explicit(&g_period2, S.unwinding ? PLAIN_PERIOD30 : (uint64_t)llround(2 * S.est), memory_order_relaxed);
    adj = adj > STEER_MAX_NS ? STEER_MAX_NS : adj < -STEER_MAX_NS ? -STEER_MAX_NS : adj;
    atomic_store_explicit(&g_adj, (int64_t)llround(adj), memory_order_relaxed);
    atomic_fetch_add_explicit(&g_adj_seq, 1, memory_order_release);
    if (S.unwinding) return;
    // (only images on the 30 fps beat - shown two periods after the one before - judge the phase: a load's or a
    // hitch's images come late and uneven, their phases all over the period, and on a player's fast travel that read
    // as a phase that never settles - the lock off for the rest of the session, a fixed 60 Hz display. A hitch starts
    // the check over. A VRR display shows its images on the beat too, so it's still found)
    if (fabs(k - round(2 * NOMINAL_NS / S.est)) >= 1) { restart_check(); return; }
    if (++S.since > SETTLE) S.err_bias += err;
    if (S.since == 2 * SETTLE) {
        // (settled: the errors' average near 0, whatever their spread - with the GPU finishing each image a few ms
        // sooner or later the phase spreads over a third of the period and more on a fixed display in a busy place,
        // ~3.3 ms on average from its middle. Not settled: a VRR display's errors all one way, each image shown as soon
        // as it's ready - ~8 ms. Stepped back like the check above)
        // (Only early counts, and twice in a row: a VRR display shows each image as soon as it's ready, a finer grid
        // within its own shorter period - either way before the middle of a 60 Hz one, never after. On a fixed 60 Hz
        // display the camera turning or walking into a busier place moves the GPU's work faster than the steering's
        // 0.25 ms a frame for a few seconds - in a player's sessions (5 of 19 in a day) and a visible test run, a check
        // averaging 2.7 ms late, all its images on the beat, turned the lock off for the rest of the session)
        double mean = S.err_bias / SETTLE;
        if (mean < -S.est / 8) {
            if (++S.early >= 2)
                unwind("the phase never settled (not a fixed-rate display: a finer grid, VRR?) - off until the next swapchain", true);
        } else {
            S.early = 0;
            if (fabs(mean) <= S.est / 8) S.home = applied;  // (settled: this phase is good)
        }
        S.since = 0, S.err_bias = 0;  // (and checked again: a display that stops being one; S.early goes on counting)
    }
}

uint64_t plock_period30(void) {
    static uint64_t seen;
    uint64_t p = atomic_load_explicit(&g_period2, memory_order_acquire);
    if (!p) return 0;
    uint64_t s = atomic_load_explicit(&g_adj_seq, memory_order_acquire);
    if (s != seen) seen = s, p = (uint64_t)((int64_t)p + atomic_load_explicit(&g_adj, memory_order_relaxed));
    // (how far this frame moves the timer from where the plain one would be: the period measured and the steering)
    atomic_fetch_add_explicit(&g_applied, (int64_t)p - (int64_t)PLAIN_PERIOD30, memory_order_release);
    return p;
}

void plock_rephase(void) { atomic_fetch_add_explicit(&g_rephase, 1, memory_order_relaxed); }
