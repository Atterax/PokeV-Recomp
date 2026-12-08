// runtime/hle/fiber.c: a FiberType reused on another thread while the thread that finished it is still leaving it.
//
// The SDK's fiber entry trampoline (InitializeFiber's, 0x7008379cc0 in Violet 4.0.0's SDK) calls the fiber function,
// marks the fiber finished (FiberType+0x20 = 4) and then switches away (DispatchFiberContext); if that switch ever
// returns, it aborts (AbortImpl, no message: the svcBreak(0) of the FinalizeFiber/AbortImpl crashes). Here a
// fiber finishes on thread X; between its "finished" mark and X's switch, thread Y re-initialises the same FiberType
// (fiber_initialize); after X is off it, Y switches to it. The new generation must start afresh - not resume X's
// finished one (the trampoline after its last switch, which on the console aborts).
//
// The order is forced with barriers (no network, no game): the window is real on the host, where the switch takes a
// lock, a trampoline and maybe sched_yield after the guest has already published "finished". Build and run:
//   clang -std=gnu11 -O1 -Iruntime tools/test_fiber.c -o /tmp/test_fiber -lpthread && /tmp/test_fiber
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "../runtime/hle/fiber.c"

void rt_fatal_msg(const char *fmt, ...) { va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); }
void rt_fatal_trace(void) { abort(); }
void kernel_note_run_cpu(Cpu *c) { (void)c; }  // (kernel.c's crash-report note of the Cpu a thread runs on: not under test here)

// guest memory: one FiberType (0x40 stack base, 0x48 stack size, 0x50 context, 0x20 state) with its stack, and the
// two threads' own contexts (the SDK keeps a thread's on its stack, in SwitchToFiber)
static uint8_t fiber_type[0x100] __attribute__((aligned(16)));
static uint8_t fiber_stack[0x10000] __attribute__((aligned(16)));
static uint8_t x_stack[0x4000] __attribute__((aligned(16))), y_stack[0x4000] __attribute__((aligned(16)));
static uint64_t x_ctx, y_ctx;  // the threads' context slots
#define F ((uint64_t)(uintptr_t)fiber_type)
#define ENTRY 0x1000ull         // the "fiber entry" pc: rt_dispatch below runs fiber_body for it

static pthread_barrier_t b_finished, b_reinit, b_x_off;
static int runs, resumed_after_last_switch;

static void call_dispatch(Cpu *c, uint64_t from, uint64_t to) { c->x[0] = from, c->x[1] = to; fiber_dispatch(c); }

// what runs on the fiber: run 1 (on X) finishes and leaves - with Y's re-initialisation forced into the window; any
// later fresh run (on Y) leaves to Y at once. Code after a fiber's last switch is the SDK trampoline's abort.
static void fiber_body(Cpu *c) {
    int run = ++runs;
    fiber_type[0x20] = 4;  // finished (as the trampoline marks it before its switch)
    if (run == 1) {
        pthread_barrier_wait(&b_finished);  // Y may now re-initialise the FiberType...
        pthread_barrier_wait(&b_reinit);    // ... and has
        call_dispatch(c, F + 0x50, (uint64_t)(uintptr_t)&x_ctx);
    } else {
        call_dispatch(c, F + 0x50, (uint64_t)(uintptr_t)&y_ctx);
    }
    // the switch came back: the SDK aborts here. Count it, and leave to Y so the test can report it.
    resumed_after_last_switch++;
    call_dispatch(c, F + 0x50, (uint64_t)(uintptr_t)&y_ctx);
    abort();
}
static int g_seq;
static void seq_body(Cpu *c);
void rt_dispatch(Cpu *c) {
    assert(c->pc == ENTRY);
    if (g_seq) seq_body(c);
    else fiber_body(c);
}

static void init_fiber(Cpu *c) {  // nn::os::InitializeFiber's part that reaches the HLE
    ST64(F + 0x40, (uint64_t)(uintptr_t)fiber_stack);
    ST64(F + 0x48, sizeof fiber_stack);
    fiber_type[0x20] = 1;  // ready
    c->x[0] = F, c->x[1] = ENTRY;
    fiber_initialize(c);
}

static void *thread_x(void *p) {
    (void)p;
    static Cpu c;
    c.sp = (uint64_t)(uintptr_t)(x_stack + sizeof x_stack);
    init_fiber(&c);
    call_dispatch(&c, (uint64_t)(uintptr_t)&x_ctx, F + 0x50);  // run 1: back here when it leaves
    pthread_barrier_wait(&b_x_off);
    return NULL;
}
static void *thread_y(void *p) {
    (void)p;
    static Cpu c;
    c.sp = (uint64_t)(uintptr_t)(y_stack + sizeof y_stack);
    pthread_barrier_wait(&b_finished);
    init_fiber(&c);  // reuse the FiberType: a new generation
    pthread_barrier_wait(&b_reinit);
    pthread_barrier_wait(&b_x_off);  // X is off the old generation
    call_dispatch(&c, (uint64_t)(uintptr_t)&y_ctx, F + 0x50);
    return NULL;
}

// ---- the SDK's own name for the hook. Scarlet/Violet 4.0.0's SDK (709BFD66...) reaches the fiber set-up through
// its PLT as nn::os::detail::FiberImplByHorizon::Initialize(FiberType*, void (*)(FiberType*)) (GOT 0x7008ce1040),
// not Z-A's InitializeImpl(FiberType*, void*): a hook under the other name never runs, the runtime never hears of a
// reused FiberType, and the next switch to it resumes the finished one. One thread, no race: run, finish, set up the
// FiberType again by the name the game uses (or, with no hook by that name, as the SDK alone does), run again.
extern const HleImplEntry __start_hle_impls[], __stop_hle_impls[];
static HostFn hook_named(const char *name) {
    for (const HleImplEntry *e = __start_hle_impls; e < __stop_hle_impls; e++)
        if (!strcmp(e->name, name)) return e->fn;
    return NULL;
}
static int seq_runs, seq_resumed;
static uint64_t seq_thread_ctx;
static void seq_body(Cpu *c) {
    ++seq_runs;
    fiber_type[0x20] = 4;
    call_dispatch(c, F + 0x50, (uint64_t)(uintptr_t)&seq_thread_ctx);
    // the switch came back: a finished fiber was resumed (the SDK trampoline aborts here, svcBreak(0))
    seq_resumed++;
    printf("[test] FAILED: a finished fiber was resumed after its FiberType was set up again (run %d)\n", seq_runs);
    exit(1);
}
static int test_sequential_reuse(const char *sdk_name) {
    HostFn hook = hook_named(sdk_name);
    static Cpu c;
    c.sp = (uint64_t)(uintptr_t)(x_stack + sizeof x_stack);
    seq_runs = seq_resumed = 0;
    g_seq = 1;
    for (int run = 0; run < 2; run++) {
        ST64(F + 0x40, (uint64_t)(uintptr_t)fiber_stack);
        ST64(F + 0x48, sizeof fiber_stack);
        fiber_type[0x20] = 1;
        c.x[0] = F, c.x[1] = ENTRY;
        if (hook) hook(&c);
        else {  // what the SDK's own Initialize writes, with the runtime not told
            uint64_t sp = LD64(F + 0x40) + LD64(F + 0x48) - CTX_FRAME;
            ST64(sp, F), ST64(sp + 0x60, ENTRY), ST64(F + 0x50, sp);
        }
        call_dispatch(&c, (uint64_t)(uintptr_t)&seq_thread_ctx, F + 0x50);
    }
    g_seq = 0;
    printf("[test] sequential reuse via %s: hook %s, %d run(s), %d resume(s) of a finished fiber\n", sdk_name,
           hook ? "found" : "MISSING", seq_runs, seq_resumed);
    return hook && seq_runs == 2 && !seq_resumed;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int ok = 1;
    ok &= test_sequential_reuse("_ZN2nn2os6detail18FiberImplByHorizon14InitializeImplEPNS0_9FiberTypeEPv");  // Z-A
    ok &= test_sequential_reuse("_ZN2nn2os6detail18FiberImplByHorizon10InitializeEPNS0_9FiberTypeEPFvS4_E");  // S/V
    // (the cross-thread case below starts from a fresh table: its fiber is another FiberType generation anyway)
    pthread_barrier_init(&b_finished, NULL, 2);
    pthread_barrier_init(&b_reinit, NULL, 2);
    pthread_barrier_init(&b_x_off, NULL, 2);
    pthread_t x, y;
    pthread_create(&x, NULL, thread_x, NULL);
    pthread_create(&y, NULL, thread_y, NULL);
    pthread_join(x, NULL);
    pthread_join(y, NULL);
    printf("[test] fiber reused across threads: %d run(s), %d resume(s) of a finished fiber\n", runs,
           resumed_after_last_switch);
    if (!ok || runs != 2 || resumed_after_last_switch) {
        printf("[test] FAILED: the new generation must start afresh (2 runs, 0 resumes)\n");
        return 1;
    }
    printf("[test] fiber reuse across threads passed\n");
    return 0;
}
