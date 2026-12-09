// The present waiter (runtime/nvn/present_wait.c) against fake swapchains and waits: no window, no GPU.
// Build + run: tools/test_present_wait.py.
// - one-thread cases with a fake clock: shown after some slices, the 100 ms give-up and the 2 s pause, a retired
//   swapchain never waited on, errors, the Vulkan results (VK_SUBOPTIMAL_KHR: shown);
// - the one-slot hand-off: a newer present replaces a pending one, never a backlog;
// - races on real threads: the render thread's order (presents handed off at a fast pace, each with its watch, a
//   swapchain made every few ms - each retiring the last, then destroying it) beside the waiter's waits - the fake
//   wait checks every call is on the current, non-retired, non-destroyed swapchain, and a destruction checks no wait
//   is on it; how long a swapchain's making waits for the lock;
// - shutdown: idle, in the middle of a wait, and hand-offs refused after.
// What is checked, and how: every guarantee here is a count, an ordering of events (stamps from one counter) or a state
// - never a wall-clock bound, and never a sleep standing for "the other thread has got there": a thread that has to
// be somewhere says so (Evt, below) and the test waits for that. Times are printed, as diagnostics. A wait that
// never ends is a failure (30 s, then the process says what it was waiting for), and a watchdog ends a stuck run.
// The "one slice" rule below is a property of PresentWaiter's present design (the waiter steps aside between slices
// while a thread wants sc_mu), not a contract of the API: a swapchain's making meets at most the slice in flight.
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sched.h>
#include <unistd.h>
#endif

#include "../runtime/nvn/present_wait.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAILED %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t real_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void real_sleep_us(unsigned us) {
#ifdef _WIN32
    // (spin below 3 ms: Sleep rounds up to the 15.6 ms timer tick, which would make every 1 ms slice 16 ms)
    if (us < 3000) { uint64_t t = real_now(); while (real_now() - t < us * 1000ull) SwitchToThread(); }
    else Sleep(us / 1000);
#else
    usleep(us);
#endif
}
static void real_yield(void) {
#ifdef _WIN32
    SwitchToThread();
#else
    sched_yield();
#endif
}

// ---- explicit synchronisation: events counted under a mutex, waited for with a bound that only detects a hang
typedef struct { pthread_mutex_t m; pthread_cond_t c; long n; } Evt;
#define EVT_INIT { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 }
static void evt_reset(Evt *e) { pthread_mutex_lock(&e->m); e->n = 0; pthread_mutex_unlock(&e->m); }
static void evt_signal(Evt *e) { pthread_mutex_lock(&e->m); e->n++; pthread_cond_broadcast(&e->c); pthread_mutex_unlock(&e->m); }
static long evt_count(Evt *e) { pthread_mutex_lock(&e->m); long n = e->n; pthread_mutex_unlock(&e->m); return n; }
static bool evt_wait(Evt *e, long want, unsigned ms) {  // (true: at least `want` events)
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000;
    until.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) until.tv_sec++, until.tv_nsec -= 1000000000L;
    pthread_mutex_lock(&e->m);
    while (e->n < want && pthread_cond_timedwait(&e->c, &e->m, &until) == 0) {}
    bool ok = e->n >= want;
    pthread_mutex_unlock(&e->m);
    return ok;
}
#define HANG_MS 30000u
static void stuck(const char *what) {  // (a thread that never got where it had to: a deadlock, or a lost wake-up)
    printf("FAILED (stuck for %u ms): %s\n", HANG_MS, what);
    fflush(stdout);
    _Exit(3);
}
#define MUST(e, want, what) do { if (!evt_wait((e), (want), HANG_MS)) stuck(what); } while (0)
static _Atomic uint64_t order_seq;  // (one counter for "A happened before B": stamps, no clock)
static uint64_t stamp(void) { return atomic_fetch_add(&order_seq, 1) + 1; }
static void *watchdog(void *arg) {  // (the whole run: far above what it takes, only so that a stuck CI job ends)
    (void)arg;
    for (int s = 0; s < 240; s++) real_sleep_us(1000000);
    printf("FAILED: the whole run took more than 240 s (watchdog)\n");
    fflush(stdout);
    _Exit(3);
    return NULL;
}
static _Atomic uint64_t fclk;  // (a fake clock for the cases that need no real time)
static uint64_t fnow(void *u) { (void)u; return atomic_load(&fclk); }

// ---- one thread, a fake clock
typedef struct {
    uint64_t clock, sc;
    int script[64], nscript, at;  // the outcomes the fake wait returns in turn (then PW_TIMEOUT)
    int waits;
    uint64_t shown_id, shown_at, missed_id;
    bool missed_timeout;
    int nshown, nmissed, nbegin;
    bool overrun;  // the fake wait was called past the give-up (see GIVE_UP_SLICES)
} Fake;
// A waiter that has not given up by twice the slices it should have used is not going to: the fake waits end its item
// (PW_ERROR) and say so, so that a missing give-up is a failed check on the count, not a loop that never ends.
#define GIVE_UP_SLICES (PW_GIVE_UP_NS / PW_SLICE_NS)
static int f_wait(void *u, uint64_t sc, uint64_t id, uint64_t timeout) {
    Fake *f = u;
    (void)id;
    CHECK(sc == f->sc, "waited on swapchain %llu, the current is %llu", (unsigned long long)sc, (unsigned long long)f->sc);
    if (f->waits >= 2 * (int)GIVE_UP_SLICES) return f->overrun = true, PW_ERROR;
    f->waits++;
    int r = f->at < f->nscript ? f->script[f->at++] : PW_TIMEOUT;
    f->clock += r == PW_TIMEOUT ? timeout : timeout / 3;
    return r;
}
static uint64_t f_current(void *u) { return ((Fake *)u)->sc; }
static uint64_t f_now(void *u) { return ((Fake *)u)->clock; }
static void f_yield(void *u) { (void)u; }
static void f_begin(void *u, uint64_t id, uint64_t ns, uint64_t d[4]) { (void)id, (void)ns, (void)d; ((Fake *)u)->nbegin++; }
static void f_shown(void *u, uint64_t id, uint64_t ns, uint64_t at, const uint64_t d[4]) {
    Fake *f = u;
    (void)ns, (void)d;
    f->nshown++, f->shown_id = id, f->shown_at = at;
}
static void f_missed(void *u, uint64_t id, uint64_t ns, bool to, const uint64_t d[4]) {
    Fake *f = u;
    (void)ns, (void)d;
    f->nmissed++, f->missed_id = id, f->missed_timeout = to;
}

static void one_thread_cases(void) {
    Fake f;
    PwOps ops = {f_wait, f_current, f_now, f_yield, f_begin, f_shown, f_missed, NULL, NULL, &f};
    PresentWaiter w;
    // shown on the 4th slice
    memset(&f, 0, sizeof f), f.clock = 1000000000ull, f.sc = 7, f.nscript = 4;
    f.script[0] = f.script[1] = f.script[2] = PW_TIMEOUT, f.script[3] = PW_SHOWN;
    pw_init(&w, &ops);
    pw_wait_one(&w, (PwItem){5, f.clock, 7, {0}});
    CHECK(f.nshown == 1 && f.shown_id == 5 && f.waits == 4 && f.nbegin == 1, "shown on the 4th slice: %d shown, %d waits", f.nshown, f.waits);
    CHECK(f.shown_at == 1000000000ull + 3 * PW_SLICE_NS + PW_SLICE_NS / 3, "shown at the fake clock's time");
    // never shown: given up after 100 ms, hand-offs paused 2 s (hand-offs are refused by time, before any thread)
    memset(&f, 0, sizeof f), f.clock = 5000000000ull, f.sc = 7;
    pw_init(&w, &ops);
    uint64_t t0 = f.clock;
    pw_wait_one(&w, (PwItem){9, t0, 7, {0}});
    CHECK(f.nmissed == 1 && f.missed_timeout && f.nshown == 0, "timed out: %d missed (timeout %d)", f.nmissed, f.missed_timeout);
    CHECK(!f.overrun, "the waiter went on past the give-up (stopped by the fake wait after %d slices)", f.waits);
    CHECK(f.waits == (int)(PW_GIVE_UP_NS / PW_SLICE_NS), "%d waits until the give-up, not %d", f.waits, (int)(PW_GIVE_UP_NS / PW_SLICE_NS));
    CHECK(atomic_load(&w.timeouts) == 1 && atomic_load(&w.off_until) == f.clock + PW_PAUSE_NS, "the pause set");
    CHECK(!pw_handoff(&w, 10, f.clock + PW_PAUSE_NS - 1, 7, NULL), "a hand-off inside the pause refused");
    // (inside the pause nothing is started: no thread made)
    CHECK(!w.started, "no thread started by a refused hand-off");
    // a retired swapchain: never waited on
    memset(&f, 0, sizeof f), f.clock = 1, f.sc = 8;
    pw_init(&w, &ops);
    pw_wait_one(&w, (PwItem){3, 1, 7, {0}});
    CHECK(f.waits == 0 && f.nmissed == 1 && !f.missed_timeout && atomic_load(&w.gone) == 1, "a retired swapchain waited on (%d waits)", f.waits);
    CHECK(atomic_load(&w.off_until) == 0, "a retired swapchain doesn't pause the hand-offs");
    // out of date mid-wait, and an error
    memset(&f, 0, sizeof f), f.clock = 1, f.sc = 7, f.nscript = 2, f.script[0] = PW_TIMEOUT, f.script[1] = PW_GONE;
    pw_init(&w, &ops);
    pw_wait_one(&w, (PwItem){3, 1, 7, {0}});
    CHECK(f.waits == 2 && f.nmissed == 1 && !f.missed_timeout && atomic_load(&w.gone) == 1, "out of date mid-wait");
    memset(&f, 0, sizeof f), f.clock = 1, f.sc = 7, f.nscript = 1, f.script[0] = PW_ERROR;
    pw_init(&w, &ops);
    pw_wait_one(&w, (PwItem){3, 1, 7, {0}});
    CHECK(f.waits == 1 && f.nmissed == 1 && atomic_load(&w.errors) == 1 && atomic_load(&w.off_until) == 0, "an error");
    // the Vulkan results
    CHECK(pw_from_vk(0) == PW_SHOWN, "VK_SUCCESS");
    CHECK(pw_from_vk(1000001003) == PW_SHOWN, "VK_SUBOPTIMAL_KHR is a success code: shown");
    CHECK(pw_from_vk(2) == PW_TIMEOUT, "VK_TIMEOUT");
    CHECK(pw_from_vk(-1000001004) == PW_GONE && pw_from_vk(-1000000000) == PW_GONE, "out of date / surface lost");
    CHECK(pw_from_vk(-4) == PW_ERROR && pw_from_vk(-1) == PW_ERROR && pw_from_vk(-2) == PW_ERROR, "device lost / out of memory");
    printf("one-thread cases done\n");
}

// ---- real threads
#define NSC 4096
typedef struct {
    _Atomic uint64_t cur;              // the current swapchain
    _Atomic bool retired[NSC], destroyed[NSC];
    _Atomic int in_wait[NSC];
    _Atomic bool block;                // the fake wait blocks until cleared (the hand-off case)
    _Atomic uint64_t shown, missed, bad;
    _Atomic uint64_t last_shown_id;
    _Atomic int order_bad;
    uint64_t ids[256];                 // (the hand-off case: the ids that reached the waiter)
    _Atomic int nids;
    _Atomic uint64_t dropped, dropped_data_bad;
} Sim;
static Sim sim;
static PresentWaiter W;
static Evt ev_in_wait = EVT_INIT, ev_item = EVT_INIT;  // (a wait entered; an item ended - shown or missed)
static _Atomic uint64_t started_while_want, wait_calls;  // (slices started while a swapchain's making was waiting; slices)
static int s_wait(void *u, uint64_t sc, uint64_t id, uint64_t timeout) {
    Sim *s = u;
    (void)id;
    if (atomic_load(&W.sc_want) > 0) atomic_fetch_add(&started_while_want, 1);
    atomic_fetch_add(&wait_calls, 1);
    if (sc != atomic_load(&s->cur) || atomic_load(&s->retired[sc % NSC]) || atomic_load(&s->destroyed[sc % NSC]))
        atomic_fetch_add(&s->bad, 1);
    atomic_fetch_add(&s->in_wait[sc % NSC], 1);
    evt_signal(&ev_in_wait);
    while (atomic_load(&s->block)) real_yield();
    unsigned r = (unsigned)(real_now() >> 4) % 100;
    real_sleep_us(r % 3 == 0 ? (unsigned)(timeout / 1000) : 50);  // (a slice used up, or shown soon)
    atomic_fetch_sub(&s->in_wait[sc % NSC], 1);
    return r % 3 == 0 ? PW_TIMEOUT : PW_SHOWN;
}
static uint64_t s_current(void *u) { return atomic_load(&((Sim *)u)->cur); }
static uint64_t s_now(void *u) { (void)u; return real_now(); }
static void s_yield(void *u) { (void)u; real_yield(); }
static void s_shown(void *u, uint64_t id, uint64_t ns, uint64_t at, const uint64_t d[4]) {
    Sim *s = u;
    (void)ns, (void)at, (void)d;
    int n = atomic_fetch_add(&s->nids, 1);
    if (n < 256) s->ids[n] = id;
    if (id <= atomic_load(&s->last_shown_id)) atomic_fetch_add(&s->order_bad, 1);
    atomic_store(&s->last_shown_id, id);
    atomic_fetch_add(&s->shown, 1);
    evt_signal(&ev_item);
}
static void s_missed(void *u, uint64_t id, uint64_t ns, bool to, const uint64_t d[4]) {
    Sim *s = u;
    (void)ns, (void)to, (void)d;
    int n = atomic_fetch_add(&s->nids, 1);
    if (n < 256) s->ids[n] = id;
    atomic_fetch_add(&s->missed, 1);
    evt_signal(&ev_item);
}
static void s_dropped(void *u, uint64_t id, uint64_t ns, const uint64_t d[4]) {
    Sim *s = u;
    (void)ns;
    atomic_fetch_add(&s->dropped, 1);
    if (d[0] != id * 3) atomic_fetch_add(&s->dropped_data_bad, 1);  // (the hand-off's own data with it)
}
static PwOps sim_ops = {s_wait, s_current, s_now, s_yield, NULL, s_shown, s_missed, NULL, s_dropped, &sim};
static _Atomic bool run_threads;
static _Atomic uint64_t presents, watches, retire_max_ns, retires;

// (device.c's order: the presents - and the watch right after each, a 0-timeout wait on the current swapchain -, the
// acquires and the making of a swapchain never overlap - vk_frame_begin waits for the queued presents, and
// recreate_swapchain drains them -: one thread here. Only the waiter's runs beside it)
static void *render_thread(void *arg) {
    (void)arg;
    uint64_t id = 0, make_at = real_now() + 2000000;
    while (atomic_load(&run_threads)) {
        uint64_t sc = atomic_load(&sim.cur);
        id++;
        pw_handoff(&W, id, real_now(), sc, (uint64_t[4]){id * 3, 0, 0, 0});
        atomic_fetch_add(&presents, 1);
        // the watch: no lock (beside the waiter's own waits: the spec's exception for vkWaitForPresentKHR)
        if (atomic_load(&sim.retired[sc % NSC]) || atomic_load(&sim.destroyed[sc % NSC])) atomic_fetch_add(&sim.bad, 1);
        atomic_fetch_add(&watches, 1);
        real_sleep_us(200 + (unsigned)(id % 7) * 300);
        if (real_now() < make_at) continue;
        make_at = real_now() + 2000000 + real_now() % 3000000;  // (a new swapchain every 2-5 ms)
        uint64_t t = real_now();
        pw_retire_begin(&W);  // (create_swapchain: the new one retires the old)
        uint64_t dt = real_now() - t;
        uint64_t old = atomic_load(&sim.cur);
        atomic_store(&sim.retired[old % NSC], true);
        // (the flags are a ring of NSC swapchains: a run that goes on until its events are seen can go round it - the
        // new one's slot starts clean)
        atomic_store(&sim.retired[(old + 1) % NSC], false), atomic_store(&sim.destroyed[(old + 1) % NSC], false);
        atomic_store(&sim.cur, old + 1);
        pw_retire_end(&W);
        if (dt > atomic_load(&retire_max_ns)) atomic_store(&retire_max_ns, dt);
        atomic_fetch_add(&retires, 1);
        // the old one destroyed: no wait may be on it
        if (atomic_load(&sim.in_wait[old % NSC])) atomic_fetch_add(&sim.bad, 1);
        atomic_store(&sim.destroyed[old % NSC], true);
    }
    return NULL;
}

static void handoff_case(void) {
    memset(&sim, 0, sizeof sim);
    atomic_store(&sim.cur, 1);
    atomic_store(&sim.block, true);
    pw_init(&W, &sim_ops);
    evt_reset(&ev_in_wait), evt_reset(&ev_item);
    pw_handoff(&W, 1, real_now(), 1, NULL);  // (the waiter takes it and blocks in its wait)
    MUST(&ev_in_wait, 1, "the waiter never started waiting");
    CHECK(atomic_load(&sim.in_wait[1]) == 1, "the waiter didn't start waiting");
    for (uint64_t id = 2; id <= 100; id++) pw_handoff(&W, id, real_now(), 1, (uint64_t[4]){id * 3, 0, 0, 0});
    CHECK(atomic_load(&W.replaced) == 98, "%llu of 98 pending hand-offs replaced", (unsigned long long)atomic_load(&W.replaced));
    CHECK(atomic_load(&sim.dropped) == 98 && !atomic_load(&sim.dropped_data_bad), "%llu of 98 replaced hand-offs reported dropped",
          (unsigned long long)atomic_load(&sim.dropped));
    atomic_store(&sim.block, false);
    MUST(&ev_item, 2, "the two hand-offs that were kept never ended");
    pw_stop(&W);  // (joins: the waiter has done everything it will do before the ids are read)
    int n = atomic_load(&sim.nids);
    CHECK(n == 2 && sim.ids[0] == 1 && sim.ids[1] == 100, "%d hand-offs waited for (want 1 then 100: no backlog)", n);
    CHECK(!pw_handoff(&W, 101, real_now(), 1, NULL), "a hand-off after the stop refused");
    printf("hand-off case done\n");
}

// A swapchain's making (pw_retire_begin) beside a waiter in the middle of a slice, with nothing timed. The waiter
// is held inside its first slice; the making announces itself (sc_want) and blocks on sc_mu; the slice is released.
// Expected, in any scheduling: the making gets the lock only after that slice returned, and the waiter starts no
// slice while the making is waiting or holds the lock (it steps aside: this is how PresentWaiter is built today, one
// slice at most - not a contract of the API).
static _Atomic bool y_release;
static _Atomic uint64_t y_slice_end, y_acquired, y_calls_at_acquire;
static int y_wait(void *u, uint64_t sc, uint64_t id, uint64_t timeout) {
    (void)u, (void)sc, (void)id, (void)timeout;
    int n = (int)atomic_fetch_add(&wait_calls, 1) + 1;
    if (atomic_load(&W.sc_want) > 0) atomic_fetch_add(&started_while_want, 1);
    if (n > 1) return PW_SHOWN;
    evt_signal(&ev_in_wait);
    while (!atomic_load(&y_release)) real_yield();
    atomic_store(&y_slice_end, stamp());  // (before it returns, so before the lock can pass on)
    return PW_TIMEOUT;                    // (it runs on to a second slice: that one must wait for the making)
}
static Evt ev_try = EVT_INIT, ev_acq = EVT_INIT, ev_go = EVT_INIT;
static void *retire_once(void *arg) {
    (void)arg;
    evt_signal(&ev_try);
    pw_retire_begin(&W);
    atomic_store(&y_acquired, stamp());
    atomic_store(&y_calls_at_acquire, atomic_load(&wait_calls));
    evt_signal(&ev_acq);
    MUST(&ev_go, 1, "the making was never told to finish");
    pw_retire_end(&W);  // (the thread that took the lock gives it back)
    return NULL;
}
static void retire_waits_case(void) {
    memset(&sim, 0, sizeof sim);
    atomic_store(&sim.cur, 1);
    atomic_store(&wait_calls, 0), atomic_store(&started_while_want, 0), atomic_store(&y_release, false);
    atomic_store(&y_slice_end, 0), atomic_store(&y_acquired, 0), atomic_store(&y_calls_at_acquire, 0);
    evt_reset(&ev_in_wait), evt_reset(&ev_item), evt_reset(&ev_try), evt_reset(&ev_acq), evt_reset(&ev_go);
    PwOps ops = sim_ops;
    ops.wait = y_wait;
    ops.now = fnow;  // (a fake clock that stands still: no give-up, however long the machine keeps the waiter off the CPU)
    atomic_store(&fclk, 1000000000ull);
    pw_init(&W, &ops);
    pw_handoff(&W, 1, atomic_load(&fclk), 1, NULL);
    MUST(&ev_in_wait, 1, "the waiter never entered its first slice");
    pthread_t t;
    pthread_create(&t, NULL, retire_once, NULL);
    MUST(&ev_try, 1, "the making never started");
    // (it has announced itself once sc_want is up; the lock is held by the slice, so it can only be blocked)
    for (uint64_t t_spin = real_now(); atomic_load(&W.sc_want) < 1;)
        if (real_now() - t_spin > HANG_MS * 1000000ull) stuck("the making never announced itself (sc_want stayed 0)");
        else real_yield();
    CHECK(evt_count(&ev_acq) == 0, "the making got the lock while a slice held it");
    atomic_store(&y_release, true);
    MUST(&ev_acq, 1, "the making never got the lock: the waiter did not step aside, or the lock was lost");
    CHECK(atomic_load(&y_slice_end) && atomic_load(&y_slice_end) < atomic_load(&y_acquired),
          "the making got the lock (stamp %llu) before the slice in flight returned (stamp %llu)",
          (unsigned long long)atomic_load(&y_acquired), (unsigned long long)atomic_load(&y_slice_end));
    CHECK(atomic_load(&y_calls_at_acquire) == 1, "the waiter started %llu slices by the time the making had the lock (want the one in flight)",
          (unsigned long long)atomic_load(&y_calls_at_acquire));
    evt_signal(&ev_go);
    pthread_join(t, NULL);
    MUST(&ev_item, 1, "the item never ended after the making was done");
    pw_stop(&W);
    CHECK(atomic_load(&started_while_want) == 0, "%llu slices started while a making was waiting", (unsigned long long)atomic_load(&started_while_want));
    CHECK(atomic_load(&sim.shown) == 1, "the item wasn't shown after the making");
    printf("retire waits case done\n");
}

// The races on real threads: runs until each kind of event has been seen (counts), not for a fixed time. Nothing
// here is a time bound: retire_max_ns and stop_ns are printed for a human; a thread that never gets anywhere is
// the 30 s limit (with the counts reached).
static void race_case(void) {
    memset(&sim, 0, sizeof sim);
    atomic_store(&sim.cur, 1);
    atomic_store(&started_while_want, 0), atomic_store(&wait_calls, 0);
    atomic_store(&presents, 0), atomic_store(&watches, 0), atomic_store(&retire_max_ns, 0), atomic_store(&retires, 0);
    pw_init(&W, &sim_ops);
    atomic_store(&run_threads, true);
    pthread_t t;
    pthread_create(&t, NULL, render_thread, NULL);
    uint64_t t_start = real_now();
    bool seen = false;
    while (real_now() - t_start < 30000000000ull) {
        if (atomic_load(&retires) >= 200 && atomic_load(&sim.shown) >= 300 && atomic_load(&W.gone) > 0) { seen = true; break; }
        real_sleep_us(1000);
    }
    uint64_t r = atomic_load(&retires), sh = atomic_load(&sim.shown), g = atomic_load(&W.gone);
    atomic_store(&run_threads, false);
    pthread_join(t, NULL);
    uint64_t t0 = real_now();
    pw_stop(&W);
    uint64_t stop_ns = real_now() - t0;
    CHECK(seen, "after 30 s only %llu swapchains made (want 200), %llu shown (want 300), %llu gone (want > 0); %llu presents",
          (unsigned long long)r, (unsigned long long)sh, (unsigned long long)g, (unsigned long long)atomic_load(&presents));
    CHECK(atomic_load(&sim.bad) == 0, "%llu waits on a retired / destroyed swapchain, or destructions under a wait",
          (unsigned long long)atomic_load(&sim.bad));
    CHECK(atomic_load(&sim.order_bad) == 0, "shown out of order");
    // (the waiter steps aside for a making: at most the one slice it was already in can start while a making waits)
    CHECK(atomic_load(&started_while_want) <= atomic_load(&retires),
          "%llu slices started while a making was waiting, for %llu makings (at most one each)",
          (unsigned long long)atomic_load(&started_while_want), (unsigned long long)atomic_load(&retires));
    printf("race: %llu presents, %llu hand-offs (%llu replaced), %llu waits, %llu shown, %llu gone, %llu timed out; "
           "%llu swapchains made (longest wait for the lock %.2f ms, diagnostic); %llu watches; %llu slices began beside a waiting making; "
           "stop %.1f ms (diagnostic)\n",
           (unsigned long long)presents, (unsigned long long)W.handoffs, (unsigned long long)W.replaced,
           (unsigned long long)W.waits, (unsigned long long)sim.shown, (unsigned long long)W.gone,
           (unsigned long long)W.timeouts, (unsigned long long)retires, retire_max_ns / 1e6, (unsigned long long)watches,
           (unsigned long long)atomic_load(&started_while_want), stop_ns / 1e6);
}

static void shutdown_cases(void) {
    // idle: never started, then started and idle
    memset(&sim, 0, sizeof sim);
    atomic_store(&sim.cur, 1);
    pw_init(&W, &sim_ops);
    pw_stop(&W);
    pw_init(&W, &sim_ops);
    evt_reset(&ev_item);
    pw_handoff(&W, 1, real_now(), 1, NULL);
    MUST(&ev_item, 1, "the waiter never ended its item");  // (now it is idle, back on the slot's condition variable)
    uint64_t t0 = real_now();
    pw_stop(&W);  // (a stop that did not wake an idle waiter would hang here: the watchdog)
    CHECK(atomic_load(&sim.shown) + atomic_load(&sim.missed) == 1, "the idle waiter's one item ended once");
    printf("idle waiter's stop %.1f ms (diagnostic)\n", (real_now() - t0) / 1e6);
    printf("shutdown cases done\n");
}

// A stop in the middle of a wait. The waiter is in its first slice (it says so); a second thread calls pw_stop; the
// slice is released once the stop has been seen to be under way (stop is set under the slot's lock, which the test may
// take). The clock is a fake one that each slice advances, so the give-up is a count of slices, not time that passes.
// The last slice (the one that reaches the give-up) is held too: pw_stop has to wait for the waiter to be done with
// its item, so it must not return while the waiter is in that slice.
static _Atomic bool m_release, m_release_last, m_overrun;
static Evt ev_last = EVT_INIT, ev_stopped = EVT_INIT;
static int m_wait(void *u, uint64_t sc, uint64_t id, uint64_t timeout) {  // (never shown: every slice runs out)
    (void)u, (void)sc, (void)id;
    uint64_t n = atomic_load(&W.waits);
    if (n == 0) {  // (the first slice: held until the test lets it go)
        evt_signal(&ev_in_wait);
        while (!atomic_load(&m_release)) real_yield();
    } else if (n == PW_GIVE_UP_NS / PW_SLICE_NS - 1) {  // (the last one)
        evt_signal(&ev_last);
        while (!atomic_load(&m_release_last)) real_yield();
    }
    if (n >= 2 * GIVE_UP_SLICES) return atomic_store(&m_overrun, true), PW_ERROR;  // (see GIVE_UP_SLICES)
    atomic_fetch_add(&fclk, timeout);
    return PW_TIMEOUT;
}
static Evt ev_stopping = EVT_INIT;
static void *stopper(void *arg) {
    (void)arg;
    evt_signal(&ev_stopping);
    pw_stop(&W);
    evt_signal(&ev_stopped);
    return NULL;
}
static void shutdown_mid_wait(void) {
    memset(&sim, 0, sizeof sim);
    atomic_store(&sim.cur, 1);
    atomic_store(&fclk, 1000000000ull), atomic_store(&m_release, false), atomic_store(&m_release_last, false), atomic_store(&m_overrun, false);
    evt_reset(&ev_in_wait), evt_reset(&ev_item), evt_reset(&ev_stopping), evt_reset(&ev_last), evt_reset(&ev_stopped);
    PwOps ops = sim_ops;
    ops.wait = m_wait;
    ops.now = fnow;
    pw_init(&W, &ops);
    pw_handoff(&W, 1, atomic_load(&fclk), 1, NULL);
    MUST(&ev_in_wait, 1, "the waiter never entered its wait");
    pthread_t t;
    pthread_create(&t, NULL, stopper, NULL);
    MUST(&ev_stopping, 1, "the stop never started");
    for (uint64_t t_spin = real_now();;) {  // (the stop has set `stop` once the slot's lock shows it)
        pthread_mutex_lock(&W.mu);
        bool stopping = W.stop;
        pthread_mutex_unlock(&W.mu);
        if (stopping) break;
        if (real_now() - t_spin > HANG_MS * 1000000ull) stuck("the stop never took the slot's lock");
        real_yield();
    }
    atomic_store(&m_release, true);
    MUST(&ev_last, 1, "the waiter never reached its last slice");
    // (A negative check that can only miss a bug, never invent one: a correct pw_stop cannot return before the waiter
    // is released, so this wait always runs its 200 ms out; a stop that doesn't join returns at once and is seen.)
    CHECK(!evt_wait(&ev_stopped, 1, 200), "pw_stop returned while the waiter was still in its last slice");
    atomic_store(&m_release_last, true);
    pthread_join(t, NULL);  // (the stop returns after the waiter ended its item: a hang here is the watchdog's)
    CHECK(!atomic_load(&m_overrun), "the waiter went on past the give-up (stopped by the fake wait after %llu slices)",
          (unsigned long long)atomic_load(&W.waits));
    CHECK(atomic_load(&sim.missed) == 1 && atomic_load(&W.timeouts) == 1, "the wait ran out as a miss");
    CHECK(atomic_load(&W.waits) == PW_GIVE_UP_NS / PW_SLICE_NS, "%llu slices until the give-up, not %llu",
          (unsigned long long)atomic_load(&W.waits), (unsigned long long)(PW_GIVE_UP_NS / PW_SLICE_NS));
    printf("stop in the middle of a wait: gave up after %llu slices\n", (unsigned long long)atomic_load(&W.waits));
}

int main(void) {
    pthread_t wd;
    pthread_create(&wd, NULL, watchdog, NULL), pthread_detach(wd);
    one_thread_cases();
    // (first of the cases with threads: a pw_stop that doesn't join leaves a thread that would meddle with the
    // next case's use of W, so that has to be seen here, as the failed check, before anything reuses W)
    shutdown_mid_wait();
    handoff_case();
    retire_waits_case();
    race_case();
    shutdown_cases();
    printf("%s\n", fails ? "FAILED" : "all present waiter checks passed");
    return fails != 0;
}
