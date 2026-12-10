// The recorder thread's trace for crash reports: see rec_trace.h.
#include "rec_trace.h"

#include <stdarg.h>
#include <stdio.h>

_Atomic uintptr_t rec_trace_cur_fn, rec_trace_cur_args;
_Atomic uint32_t rec_trace_cur_size;
_Atomic uint64_t rec_trace_seq;
_Atomic uintptr_t rec_trace_hist[REC_TRACE_N];

static _Thread_local bool is_recorder;
static const RecTraceName *names;
static int nnames;
static uintptr_t ring_lo, ring_hi;

void rec_trace_thread(void) { is_recorder = true; }
void rec_trace_names(const RecTraceName *t, int n) { names = t, nnames = n; }
void rec_trace_ring(const void *base, uint64_t size) { ring_lo = (uintptr_t)base, ring_hi = (uintptr_t)base + size; }

static const char *name_of(uintptr_t fn, char *buf, size_t n) {
    for (int i = 0; i < nnames; i++) if (names[i].fn == fn) return names[i].name;
    snprintf(buf, n, "handler %#llx", (unsigned long long)fn);  // (not in the table: its address)
    return buf;
}

// snprintf into out at *len, clamped (no allocation: the crash handler's own formatting is snprintf / fprintf too)
static void put(char *out, size_t n, size_t *len, const char *fmt, ...) {
    if (*len + 1 >= n) return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(out + *len, n - *len, fmt, ap);
    va_end(ap);
    if (k > 0) *len += (size_t)k < n - *len ? (size_t)k : n - *len - 1;
}

size_t rec_trace_format(char *out, size_t n) {
    if (!out || !n) return 0;
    out[0] = 0;
    uint64_t seq = atomic_load_explicit(&rec_trace_seq, memory_order_acquire);
    if (!seq) return 0;
    uintptr_t cur = atomic_load_explicit(&rec_trace_cur_fn, memory_order_relaxed);
    uintptr_t args = atomic_load_explicit(&rec_trace_cur_args, memory_order_relaxed);
    uint32_t size = atomic_load_explicit(&rec_trace_cur_size, memory_order_relaxed);
    size_t len = 0;
    char nb[48];
    if (!is_recorder) {  // another thread crashed: where the recorder was, for a race between the two
        put(out, n, &len, "[crash] Vulkan recorder: not this thread; it %s %s (packet %llu)\n", cur ? "was running" : "had finished",
            name_of(cur ? cur : atomic_load_explicit(&rec_trace_hist[(seq - 1) & (REC_TRACE_N - 1)], memory_order_relaxed), nb, sizeof nb),
            (unsigned long long)seq);
        return len;
    }
    if (cur) put(out, n, &len, "[crash] thread: the Vulkan recorder, running packet %llu: %s, arguments at %#llx (%u bytes)\n",
                 (unsigned long long)seq, name_of(cur, nb, sizeof nb), (unsigned long long)args, size);
    else put(out, n, &len, "[crash] thread: the Vulkan recorder, between packets (last: %llu)\n", (unsigned long long)seq);
    // the arguments' bytes: only from the ring (memory this process owns for its whole life), never through a pointer in
    // them. The ring wraps with a skip packet, so a packet's arguments never cross its end
    if (cur && args >= ring_lo && args < ring_hi && ring_hi) {
        uint32_t k = size < 64 ? size : 64;
        if (args + k > ring_hi) k = (uint32_t)(ring_hi - args);
        put(out, n, &len, "[crash] its argument bytes (%u of %u):", k, size);
        for (uint32_t i = 0; i < k; i++) put(out, n, &len, "%s%02x", i % 8 ? "" : " ", ((const volatile uint8_t *)args)[i]);
        put(out, n, &len, "\n");
    }
    uint64_t m = seq < REC_TRACE_N ? seq : REC_TRACE_N;
    put(out, n, &len, "[crash] the recorder's last %llu packets, oldest first:", (unsigned long long)m);
    for (uint64_t k = seq - m; k < seq; k++)
        put(out, n, &len, "%s %s", k == seq - m ? "" : ",",
            name_of(atomic_load_explicit(&rec_trace_hist[k & (REC_TRACE_N - 1)], memory_order_relaxed), nb, sizeof nb));
    put(out, n, &len, cur ? " (running)\n" : "\n");
    return len;
}
