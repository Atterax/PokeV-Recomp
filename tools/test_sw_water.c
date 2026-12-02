// The handover water_cube rides on when shadow workers make an async run's water draws (runtime/nvn/vulkan/exec.c),
// modelled with the same atomics, for ThreadSanitizer (tools/test_sw_water.py, Linux): workers write the cube under
// the spin lock (SWL / SWU: acquire exchange, release store) and finish each job with release decrements
// (sw_async_job); the render thread waits for sw_aj_out with acquire loads (sw_async_sync), then reads and clears the
// cube (water_apply_pending). -DNO_SYNC: the apply without that wait (#81's first version) - TSan must report it.
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define WORKERS 3
#define FRAMES 2000
static _Atomic int sw_mx, sw_aj_out, go;
static uintptr_t water_cube;  // (plain, as in exec.c)
static uint32_t water_cube_w;
static _Atomic int frame_no;

static void SWL(void) { while (atomic_exchange_explicit(&sw_mx, 1, memory_order_acquire)) ; }
static void SWU(void) { atomic_store_explicit(&sw_mx, 0, memory_order_release); }

static void *worker(void *arg) {
    uint32_t w = (uint32_t)(uintptr_t)arg;
    for (int f = 1; f <= FRAMES; f++) {
        while (atomic_load_explicit(&frame_no, memory_order_acquire) < f) ;  // (a run's jobs queued: sw_mu in exec.c)
        SWL();  // (water_surface_cube: the biggest cube of the frame's water draws)
        if (64 * (w + 1) > water_cube_w) water_cube = 0x1000 * (w + 1) + f, water_cube_w = 64 * (w + 1);
        SWU();
        atomic_fetch_sub_explicit(&sw_aj_out, 1, memory_order_release);  // (sw_async_job: the job done)
    }
    return NULL;
}

int main(void) {
    pthread_t th[WORKERS];
    for (uintptr_t w = 0; w < WORKERS; w++) pthread_create(&th[w], NULL, worker, (void *)w);
    unsigned long bad = 0;
    for (int f = 1; f <= FRAMES; f++) {
        atomic_store_explicit(&sw_aj_out, WORKERS, memory_order_relaxed);
        atomic_store_explicit(&frame_no, f, memory_order_release);  // (the async run queued)
#ifndef NO_SYNC
        while (atomic_load_explicit(&sw_aj_out, memory_order_acquire) > 0) ;  // (sw_async_sync)
#endif
        uintptr_t probe = water_cube;  // (water_apply_pending)
        if (probe != 0x1000 * WORKERS + (uintptr_t)f) bad++;  // (the biggest cube - the last worker's - of this frame)
        water_cube = 0, water_cube_w = 0;
#ifdef NO_SYNC
        while (atomic_load_explicit(&sw_aj_out, memory_order_acquire) > 0) ;  // (the frame's end: the submission waits)
#endif
    }
    for (int w = 0; w < WORKERS; w++) pthread_join(th[w], NULL);
    printf("%lu of %d frames applied another frame's cube or none\n", bad, FRAMES);
    return bad != 0;
}
