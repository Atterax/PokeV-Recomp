// The present waiter (present_wait.c): when each presented image was shown, for the 30 fps display lock
// (present_lock.c). Backend-free - the Vulkan backend (vulkan/device.c) gives it its calls (PwOps) - so its thread,
// hand-off, lock and swapchain changes run in tools/test_present_wait.py against fakes.
#pragma once
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

enum { PW_SHOWN, PW_TIMEOUT, PW_GONE, PW_ERROR };  // a wait's outcome (PW_GONE: the swapchain out of date / retired)

typedef struct {
    // wait up to timeout_ns for present id on swapchain sc (called with the swapchain lock held, sc the current one)
    int (*wait)(void *u, uint64_t sc, uint64_t id, uint64_t timeout_ns);
    uint64_t (*current)(void *u);  // the swapchain now (read with the swapchain lock held)
    uint64_t (*now)(void *u);      // ns, monotonic
    void (*yield)(void *u);        // let a thread wanting the swapchain lock have it
    // before each hand-off's wait, or NULL (the backend's swapchain generation check). data: the hand-off's own
    void (*begin)(void *u, uint64_t id, uint64_t present_ns, uint64_t data[4]);
    // the outcome of one hand-off: shown at shown_ns, or not seen shown (timed_out: its wait ran out)
    void (*shown)(void *u, uint64_t id, uint64_t present_ns, uint64_t shown_ns, const uint64_t data[4]);
    void (*missed)(void *u, uint64_t id, uint64_t present_ns, bool timed_out, const uint64_t data[4]);
    void (*thread_start)(void *u);  // on the waiter's thread when it starts (its priority), or NULL
    // a hand-off replaced before the waiter took it (on the handing-off thread, the slot's lock held), or NULL
    void (*dropped)(void *u, uint64_t id, uint64_t present_ns, const uint64_t data[4]);
    void *u;
} PwOps;

typedef struct { uint64_t id, ns, sc, data[4]; } PwItem;

typedef struct {
    const PwOps *ops;
    pthread_mutex_t mu;  // the hand-off slot
    pthread_cond_t cv;
    PwItem slot;  // (one slot: a newer present replaces one not waited for yet - never a backlog)
    bool stop, started;
    pthread_t th;
    pthread_mutex_t sc_mu;  // the swapchain lock: the waits against its retirement and destruction (pw_retire_begin)
    _Atomic int sc_want;    // threads waiting for sc_mu (the waiter steps aside between its slices)
    _Atomic uint64_t off_until;  // hand-offs off until then (a wait that ran out: a window that shows nothing)
    _Atomic uint64_t handoffs, replaced, waits, gone, timeouts, errors, shown_n;  // (counts: the log, the tests)
} PresentWaiter;

#define PW_SLICE_NS 1000000ull      // one wait call at most (a swapchain being made waits at most this)
#define PW_GIVE_UP_NS 100000000ull  // a present not seen shown this long after it was made: missed
#define PW_PAUSE_NS 2000000000ull   // ... and the hand-offs off this long

void pw_init(PresentWaiter *w, const PwOps *ops);
// a present made at present_ns on swapchain sc, for the thread (started by the first): false when paused or stopped
bool pw_handoff(PresentWaiter *w, uint64_t id, uint64_t present_ns, uint64_t sc, const uint64_t data[4]);
void pw_stop(PresentWaiter *w);  // the thread ends and is joined (a pending hand-off dropped); hand-offs refused after
// around making a swapchain (which retires the old one) or destroying one: no wait runs on it meanwhile, none after
void pw_retire_begin(PresentWaiter *w);
void pw_retire_end(PresentWaiter *w);
void pw_wait_one(PresentWaiter *w, PwItem it);  // one hand-off's wait (the thread's body; the tests call it directly)
int pw_from_vk(int32_t vk_result);  // a vkWaitForPresentKHR result as an outcome (VK_SUBOPTIMAL_KHR: shown)
