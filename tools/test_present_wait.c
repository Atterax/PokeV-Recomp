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

// ---- one thread, a fake clock
typedef struct {
    uint64_t clock, sc;
    int script[64], nscript, at;  // the outcomes the fake wait returns in turn (then PW_TIMEOUT)
    int waits;
    uint64_t shown_id, shown_at, missed_id;
    bool missed_timeout;
    int nshown, nmissed, nbegin;
} Fake;
static int f_wait(void *u, uint64_t sc, uint64_t id, uint64_t timeout) {
    Fake *f = u;
    (void)id;
    CHECK(sc == f->sc, "waited on swapchain %llu, the current is %llu", (unsigned long long)sc, (unsigned long long)f->sc);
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
static int s_wait(void *u, uint64_t sc, uint64_t id, uint64_t timeout) {
    Sim *s = u;
    (void)id;
    if (sc != atomic_load(&s->cur) || atomic_load(&s->retired[sc % NSC]) || atomic_load(&s->destroyed[sc % NSC]))
        atomic_fetch_add(&s->bad, 1);
    atomic_fetch_add(&s->in_wait[sc % NSC], 1);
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
}
static void s_missed(void *u, uint64_t id, uint64_t ns, bool to, const uint64_t d[4]) {
    Sim *s = u;
    (void)ns, (void)to, (void)d;
    int n = atomic_fetch_add(&s->nids, 1);
    if (n < 256) s->ids[n] = id;
    atomic_fetch_add(&s->missed, 1);
}
static void s_dropped(void *u, uint64_t id, uint64_t ns, const uint64_t d[4]) {
    Sim *s = u;
    (void)ns;
    atomic_fetch_add(&s->dropped, 1);
    if (d[0] != id * 3) atomic_fetch_add(&s->dropped_data_bad, 1);  // (the hand-off's own data with it)
}
static PwOps sim_ops = {s_wait, s_current, s_now, s_yield, NULL, s_shown, s_missed, NULL, s_dropped, &sim};
static PresentWaiter W;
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
    pw_handoff(&W, 1, real_now(), 1, NULL);  // (the waiter takes it and blocks in its wait)
    for (int i = 0; i < 2000 && !atomic_load(&sim.in_wait[1]); i++) real_sleep_us(1000);
    CHECK(atomic_load(&sim.in_wait[1]) == 1, "the waiter didn't start waiting");
    for (uint64_t id = 2; id <= 100; id++) pw_handoff(&W, id, real_now(), 1, (uint64_t[4]){id * 3, 0, 0, 0});
    CHECK(atomic_load(&W.replaced) == 98, "%llu of 98 pending hand-offs replaced", (unsigned long long)atomic_load(&W.replaced));
    CHECK(atomic_load(&sim.dropped) == 98 && !atomic_load(&sim.dropped_data_bad), "%llu of 98 replaced hand-offs reported dropped",
          (unsigned long long)atomic_load(&sim.dropped));
    atomic_store(&sim.block, false);
    for (int i = 0; i < 2000 && atomic_load(&sim.nids) < 2; i++) real_sleep_us(1000);
    real_sleep_us(20000);
    int n = atomic_load(&sim.nids);
    CHECK(n == 2 && sim.ids[0] == 1 && sim.ids[1] == 100, "%d hand-offs waited for (want 1 then 100: no backlog)", n);
    pw_stop(&W);
    CHECK(!pw_handoff(&W, 101, real_now(), 1, NULL), "a hand-off after the stop refused");
    printf("hand-off case done\n");
}

static void race_case(int ms) {
    memset(&sim, 0, sizeof sim);
    atomic_store(&sim.cur, 1);
    pw_init(&W, &sim_ops);
    atomic_store(&run_threads, true);
    pthread_t t;
    pthread_create(&t, NULL, render_thread, NULL);
    real_sleep_us((unsigned)ms * 1000);
    atomic_store(&run_threads, false);
    pthread_join(t, NULL);
    uint64_t t0 = real_now();
    pw_stop(&W);
    uint64_t stop_ns = real_now() - t0;
    CHECK(atomic_load(&sim.bad) == 0, "%llu waits on a retired / destroyed swapchain, or destructions under a wait",
          (unsigned long long)atomic_load(&sim.bad));
    CHECK(atomic_load(&sim.order_bad) == 0, "shown out of order");
    CHECK(atomic_load(&sim.shown) > 100, "only %llu shown", (unsigned long long)atomic_load(&sim.shown));
    CHECK(atomic_load(&W.gone) > 0, "no hand-off met a retired swapchain (the race wasn't exercised)");
    CHECK(atomic_load(&retires) > 50, "only %llu swapchains made", (unsigned long long)atomic_load(&retires));
    // (a making waits for one slice at most - 1 ms -; the bound is loose for shared CI machines)
    CHECK(atomic_load(&retire_max_ns) < 50000000ull, "a swapchain's making waited %.1f ms for the lock", atomic_load(&retire_max_ns) / 1e6);
    CHECK(stop_ns < PW_GIVE_UP_NS + 200000000ull, "the stop took %.0f ms", stop_ns / 1e6);
    printf("race %d ms: %llu presents, %llu hand-offs (%llu replaced), %llu waits, %llu shown, %llu gone, %llu timed out; "
           "%llu swapchains made (longest wait for the lock %.2f ms); %llu watches; stop %.1f ms\n",
           ms, (unsigned long long)presents, (unsigned long long)W.handoffs, (unsigned long long)W.replaced,
           (unsigned long long)W.waits, (unsigned long long)sim.shown, (unsigned long long)W.gone,
           (unsigned long long)W.timeouts, (unsigned long long)retires, retire_max_ns / 1e6, (unsigned long long)watches, stop_ns / 1e6);
}

static void shutdown_cases(void) {
    // idle: never started, then started and idle
    memset(&sim, 0, sizeof sim);
    atomic_store(&sim.cur, 1);
    pw_init(&W, &sim_ops);
    pw_stop(&W);
    pw_init(&W, &sim_ops);
    pw_handoff(&W, 1, real_now(), 1, NULL);
    real_sleep_us(20000);
    uint64_t t0 = real_now();
    pw_stop(&W);
    CHECK(real_now() - t0 < 100000000ull, "an idle waiter's stop took %.0f ms", (real_now() - t0) / 1e6);
    printf("shutdown cases done\n");
}

static int t_wait(void *u, uint64_t sc, uint64_t id, uint64_t timeout) {  // (never shown: every slice runs out)
    (void)u, (void)sc, (void)id;
    real_sleep_us((unsigned)(timeout / 1000));
    return PW_TIMEOUT;
}
static void shutdown_mid_wait(void) {
    memset(&sim, 0, sizeof sim);
    atomic_store(&sim.cur, 1);
    PwOps ops = sim_ops;
    ops.wait = t_wait;
    pw_init(&W, &ops);
    pw_handoff(&W, 1, real_now(), 1, NULL);
    real_sleep_us(10000);
    uint64_t t0 = real_now();
    pw_stop(&W);
    uint64_t dt = real_now() - t0;
    CHECK(dt < PW_GIVE_UP_NS + 200000000ull, "a stop in the middle of a wait took %.0f ms", dt / 1e6);
    CHECK(atomic_load(&sim.missed) == 1 && atomic_load(&W.timeouts) == 1, "the wait ran out as a miss");
    printf("stop in the middle of a wait: %.0f ms\n", dt / 1e6);
}

int main(void) {
    one_thread_cases();
    handoff_case();
    race_case(3000);
    shutdown_cases();
    shutdown_mid_wait();
    printf("%s\n", fails ? "FAILED" : "all present waiter checks passed");
    return fails != 0;
}
