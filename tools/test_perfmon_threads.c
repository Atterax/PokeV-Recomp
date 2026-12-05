// The "[slow]" line's per-frame thread sampling (runtime/perfmon.c perfmon_slow_threads), against fake threads: no
// game, no window. Build + run: tools/test_perfmon_threads.py.
//   off   LARECOMP_PC_THREADS unset: "-", nothing sampled
//   on    LARECOMP_PC_THREADS=1: "-" until a set is in; the first frame after a swap only starts the clock; then the
//         busiest threads; while another thread holds the set's lock (as the "perf line" thread does for the swap),
//         every frame returns at once with "-" (skipped, never waited for) and the next one only starts the clock
//         again; the old set's handles are closed after the lock is let go
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../runtime/platform.h"
#include "../runtime/settings.h"

Settings g_settings;
bool kernel_thread_label(uint32_t tid, char *out, size_t n) { (void)tid, (void)out, (void)n; return false; }
bool kernel_thread_waits(uint32_t tid, uint64_t *out) { (void)tid, (void)out; return false; }
bool plat_profile_focus(double dur, const char *path) { (void)dur, (void)path; return false; }
bool plat_profile_threads(double dur, const uint32_t *tids, const char *const *labels, int n, const char *path) {
    (void)dur, (void)tids, (void)labels, (void)n, (void)path;
    return false;
}
void plat_thread_name(const char *name) { (void)name; }
int plat_threads_cpu(PlatThreadCpu *out, int max) { (void)out, (void)max; return 0; }
void *plat_thread_open(uint32_t tid) { (void)tid; return NULL; }

// a fake thread's handle: its CPU time so far (ns)
static uint64_t cpu[4];
uint64_t plat_thread_open_cpu_ns(void *h) { return *(uint64_t *)h; }
extern pthread_mutex_t *perfmon_test_ft_mu(void);
static int closed, closed_locked;
void plat_thread_close(void *h) {  // (must come after the lock is let go)
    (void)h;
    closed++;
    if (pthread_mutex_trylock(perfmon_test_ft_mu())) closed_locked++;
    else pthread_mutex_unlock(perfmon_test_ft_mu());
}

void perfmon_slow_threads(char *out, size_t n);
void perfmon_test_ft_set(void *const *h, const char *const *labels, int n);

static int failed;
static void expect(const char *what, const char *got, const char *want) {
    bool ok = !strcmp(got, want);
    printf("%s %s: \"%s\"%s%s%s\n", ok ? "ok  " : "FAIL", what, got, ok ? "" : " (want \"", ok ? "" : want, ok ? "" : "\")");
    failed += !ok;
}
static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}
static void frame(uint64_t a, uint64_t b, uint64_t c) { cpu[0] += a * 1000000, cpu[1] += b * 1000000, cpu[2] += c * 1000000; }

static volatile int holding, release_now;
static void *holder(void *arg) {  // (the "perf line" thread in its swap, held long)
    (void)arg;
    pthread_mutex_lock(perfmon_test_ft_mu());
    holding = 1;
    while (!release_now) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    pthread_mutex_unlock(perfmon_test_ft_mu());
    return NULL;
}

int main(int argc, char **argv) {
    char out[200];
    bool on = argc > 1 && !strcmp(argv[1], "on");
    void *h[3] = {&cpu[0], &cpu[1], &cpu[2]};
    const char *lab[3] = {"game MainThread", "render", "npc detail"};
    if (!on) {
        perfmon_test_ft_set(h, lab, 3);
        frame(5, 2, 0);
        perfmon_slow_threads(out, sizeof out);
        frame(5, 2, 0);
        perfmon_slow_threads(out, sizeof out);
        expect("off: not sampled", out, "-");
        printf("%s\n", failed ? "off: FAILED" : "off: all checks passed");
        return failed != 0;
    }
    perfmon_slow_threads(out, sizeof out);
    expect("on, no set yet", out, "-");
    perfmon_test_ft_set(h, lab, 3);
    frame(5, 2, 0);
    perfmon_slow_threads(out, sizeof out);
    expect("on, the swap's first frame (starts the clock)", out, "-");
    frame(9, 3, 0);
    perfmon_slow_threads(out, sizeof out);
    expect("on, a frame", out, "game MainThread 9, render 3");
    frame(1, 0, 7);
    perfmon_slow_threads(NULL, 0);  // (a frame that wasn't slow: sampled, no text)
    frame(2, 4, 6);
    perfmon_slow_threads(out, sizeof out);
    expect("on, after an unreported frame", out, "npc detail 6, render 4, game MainThread 2");

    // the lock held by another thread: every frame returns at once
    pthread_t th;
    pthread_create(&th, NULL, holder, NULL);
    while (!holding) {
        struct timespec ts = {0, 100000};
        nanosleep(&ts, NULL);
    }
    double worst = 0;
    for (int i = 0; i < 200; i++) {
        frame(3, 3, 3);
        double t0 = now_ms();
        perfmon_slow_threads(out, sizeof out);
        double dt = now_ms() - t0;
        if (dt > worst) worst = dt;
        if (strcmp(out, "-")) { expect("on, lock held elsewhere", out, "-"); break; }
    }
    release_now = 1;
    pthread_join(th, NULL);
    printf("%s lock held elsewhere: 200 frames, each returned \"-\", the slowest in %.3f ms\n",
           worst < 5 ? "ok  " : "FAIL", worst);
    failed += worst >= 5;
    frame(4, 1, 1);
    perfmon_slow_threads(out, sizeof out);
    expect("on, the first frame after a skip (starts the clock)", out, "-");
    frame(8, 1, 1);
    perfmon_slow_threads(out, sizeof out);
    expect("on, then frames again", out, "game MainThread 8, render 1, npc detail 1");

    // a new set: the old one's handles are closed, after the lock is let go
    closed = closed_locked = 0;
    perfmon_test_ft_set(h, lab, 2);
    printf("%s a swap closes the old set's 3 handles (%d), none with the lock held (%d)\n",
           closed == 3 && !closed_locked ? "ok  " : "FAIL", closed, closed_locked);
    failed += closed != 3 || closed_locked;
    printf("%s\n", failed ? "on: FAILED" : "on: all checks passed");
    return failed != 0;
}
