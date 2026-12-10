// The Vulkan recorder thread's trace for crash reports (issue #131): which queued command (runtime/nvn/vulkan/record.c
// packet) the recorder was running when the process crashed, and the 16 before it. A crash inside the GPU driver on
// that thread otherwise shows only "PokeV-Recomp+<offset>" under the driver: the handlers are static and end in a
// tail call, so the backtrace names neither the handler nor the Vulkan call.
//
// Writer: the recorder thread alone (rec_trace_enter / rec_trace_leave around each packet: a few relaxed stores, no
// locks, no allocation). Reader: the crash report (rt_fatal_trace), from any thread; on the recorder thread itself the
// values are exact (the handler interrupted the writer), from another thread a best-effort snapshot.
// Platform-free (no Vulkan, no OS calls): tools/test_rec_trace.c builds it alone.
#pragma once
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define REC_TRACE_N 16  // packets kept (a power of two)

typedef struct { uintptr_t fn; const char *name; } RecTraceName;

extern _Atomic uintptr_t rec_trace_cur_fn, rec_trace_cur_args;  // 0: no packet running
extern _Atomic uint32_t rec_trace_cur_size;                     // its argument bytes (the packet's size less its header)
extern _Atomic uint64_t rec_trace_seq;                          // packets started
extern _Atomic uintptr_t rec_trace_hist[REC_TRACE_N];           // handler of packet k at [k % REC_TRACE_N]

// (recorder thread) a packet's handler is about to run with its arguments at `args` (`size` bytes)
static inline void rec_trace_enter(uintptr_t fn, const void *args, uint32_t size) {
    uint64_t s = atomic_load_explicit(&rec_trace_seq, memory_order_relaxed);
    atomic_store_explicit(&rec_trace_hist[s & (REC_TRACE_N - 1)], fn, memory_order_relaxed);
    atomic_store_explicit(&rec_trace_cur_args, (uintptr_t)args, memory_order_relaxed);
    atomic_store_explicit(&rec_trace_cur_size, size, memory_order_relaxed);
    atomic_store_explicit(&rec_trace_cur_fn, fn, memory_order_relaxed);
    atomic_store_explicit(&rec_trace_seq, s + 1, memory_order_release);
}
// (recorder thread) it returned
static inline void rec_trace_leave(void) { atomic_store_explicit(&rec_trace_cur_fn, 0, memory_order_relaxed); }

void rec_trace_thread(void);                              // (recorder thread, once) this is the recorder
void rec_trace_names(const RecTraceName *t, int n);       // handler names (a static table: kept, not copied)
void rec_trace_ring(const void *base, uint64_t size);     // the packet ring: argument bytes are shown only from inside it

// The crash report's lines for the calling thread into out (always NUL-terminated); returns their length, 0 when
// there is nothing to say (no recorder, or it never ran a packet). Formats only: reads the trace, the name table and,
// for a running packet whose arguments lie inside the registered ring, up to 64 of their bytes, which it shows in hex
// and never interprets (the Vulkan handles in them are not followed).
size_t rec_trace_format(char *out, size_t n);
