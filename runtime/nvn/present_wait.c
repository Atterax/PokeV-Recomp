// The present waiter: when each presented image was shown (the 30 fps display lock's measure, present_lock.c), on a
// thread of its own so the presents never wait for it.
// - A present hands its id, time and swapchain to one slot (pw_handoff): a newer present replaces one not waited for
//   yet, so waits never pile up behind a slow one.
// - The thread waits for it in slices of PW_SLICE_NS (vkWaitForPresentKHR) until it is shown, its swapchain is no
//   longer the current one, or PW_GIVE_UP_NS have passed since the present (an occluded window SDL doesn't report as
//   one shows nothing): then the hand-offs are off for PW_PAUSE_NS.
// - The swapchain lock (sc_mu) is held for each slice and by the swapchain's making (pw_retire_begin: the new one
//   retires the old) - nothing else. vkWaitForPresentKHR's swapchain is externally synchronized, "as an exception ...
//   may be simultaneously used by other threads in calls to functions other than vkDestroySwapchainKHR", and it must
//   be a non-retired one: so acquires, presents and other waits (device.c's watch) go on beside a wait, and only the
//   making of a swapchain waits for the slice running (at most PW_SLICE_NS) - after it no wait starts on the old one
//   (the current one is checked under the lock), so its destruction needs none. Between slices the waiter steps aside
//   while a thread wants the lock (sc_want: a default mutex isn't fair, and its own unlock-then-lock could win every
//   time - an acquire waited up to 19 ms for it in a player's game when acquires took the lock too).
// Checked by tools/test_present_wait.py (fakes for the calls: hand-offs, races with swapchain changes, the timeout and
// pause, shutdown).
#include "present_wait.h"

#include <string.h>

void pw_init(PresentWaiter *w, const PwOps *ops) {
    memset(w, 0, sizeof *w);
    w->ops = ops;
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->cv, NULL);
    pthread_mutex_init(&w->sc_mu, NULL);
}

void pw_wait_one(PresentWaiter *w, PwItem it) {
    const PwOps *o = w->ops;
    if (o->begin) o->begin(o->u, it.id, it.ns, it.data);
    int r = PW_TIMEOUT;
    while (r == PW_TIMEOUT && o->now(o->u) - it.ns < PW_GIVE_UP_NS) {
        while (atomic_load(&w->sc_want)) o->yield(o->u);  // (a swapchain being made goes first)
        pthread_mutex_lock(&w->sc_mu);
        if (it.sc == o->current(o->u)) r = o->wait(o->u, it.sc, it.id, PW_SLICE_NS), atomic_fetch_add(&w->waits, 1);
        else r = PW_GONE;  // (retired: never waited on - and soon destroyed)
        pthread_mutex_unlock(&w->sc_mu);
    }
    uint64_t now = o->now(o->u);
    if (r == PW_SHOWN) {
        atomic_fetch_add(&w->shown_n, 1);
        o->shown(o->u, it.id, it.ns, now, it.data);
        return;
    }
    if (r == PW_TIMEOUT) atomic_fetch_add(&w->timeouts, 1), atomic_store(&w->off_until, now + PW_PAUSE_NS);
    else if (r == PW_GONE) atomic_fetch_add(&w->gone, 1);
    else atomic_fetch_add(&w->errors, 1);
    o->missed(o->u, it.id, it.ns, r == PW_TIMEOUT, it.data);
}

static void *pw_thread(void *arg) {
    PresentWaiter *w = arg;
    if (w->ops->thread_start) w->ops->thread_start(w->ops->u);
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (!w->slot.id && !w->stop) pthread_cond_wait(&w->cv, &w->mu);
        if (w->stop) { pthread_mutex_unlock(&w->mu); return NULL; }
        PwItem it = w->slot;
        w->slot.id = 0;
        pthread_mutex_unlock(&w->mu);
        pw_wait_one(w, it);
    }
}

bool pw_handoff(PresentWaiter *w, uint64_t id, uint64_t present_ns, uint64_t sc, const uint64_t data[4]) {
    if (!id || present_ns < atomic_load(&w->off_until)) return false;
    pthread_mutex_lock(&w->mu);
    bool ok = !w->stop;
    if (ok && !w->started) ok = w->started = pthread_create(&w->th, NULL, pw_thread, w) == 0;
    if (ok) {
        atomic_fetch_add(&w->handoffs, 1);
        if (w->slot.id) {
            atomic_fetch_add(&w->replaced, 1);
            if (w->ops->dropped) w->ops->dropped(w->ops->u, w->slot.id, w->slot.ns, w->slot.data);
        }
        w->slot = (PwItem){id, present_ns, sc, {0}};
        if (data) memcpy(w->slot.data, data, sizeof w->slot.data);
        pthread_cond_signal(&w->cv);
    }
    pthread_mutex_unlock(&w->mu);
    return ok;
}

void pw_stop(PresentWaiter *w) {
    pthread_mutex_lock(&w->mu);
    w->stop = true;
    w->slot.id = 0;
    bool started = w->started;
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
    if (started) pthread_join(w->th, NULL);
}

void pw_retire_begin(PresentWaiter *w) {
    atomic_fetch_add(&w->sc_want, 1);
    pthread_mutex_lock(&w->sc_mu);
}

void pw_retire_end(PresentWaiter *w) {
    pthread_mutex_unlock(&w->sc_mu);
    atomic_fetch_sub(&w->sc_want, 1);
}

// (the VkResult values, so this file builds without the Vulkan headers - the Metal backend's too)
int pw_from_vk(int32_t r) {
    switch (r) {
    case 0:            // VK_SUCCESS
    case 1000001003:   // VK_SUBOPTIMAL_KHR: a success code - shown, the swapchain just no longer matches the surface
        return PW_SHOWN;
    case 2:            // VK_TIMEOUT
        return PW_TIMEOUT;
    case -1000001004:  // VK_ERROR_OUT_OF_DATE_KHR
    case -1000000000:  // VK_ERROR_SURFACE_LOST_KHR
        return PW_GONE;
    default:           // (device lost, out of memory...: not seen shown, nothing to wait for)
        return PW_ERROR;
    }
}
