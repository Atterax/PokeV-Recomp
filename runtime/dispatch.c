// Guest address -> recompiled function lookup, and host (HLE) function registry.
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rec_trace.h"
#include "diag.h"
#include "gamelib.h"
#include "hle.h"

typedef struct { const uint64_t *addrs; const GuestFn *fns; uint64_t count, lo, hi; } FnTable;
static FnTable tables[GAMELIB_MAX_MODULES];
static volatile int g_in_fault;  // rt_fault_report: a signal / exception handler is running (no allocating, no guest reads)
static int ntables;

// HLE stubs live at fake addresses HLE_BASE + 16*i
#define MAX_HLE 4096
typedef struct { const char *name; HostFn fn; } HleSlot;
static HleSlot hle_slots[MAX_HLE];
static int hle_count;

// Overrides of recompiled guest functions (by address)
#define MAX_OVERRIDE 1024
static struct { uint64_t addr; HostFn fn; const char *name; } overrides[MAX_OVERRIDE];
static int override_count;

// Host implementations registered by name (runtime/hle/*.c fill this via HLE_FUNC)
typedef struct { const char *name; HostFn fn; } HleImpl;
#ifdef __APPLE__
extern const HleImpl __start_hle_impls[] __asm__("section$start$__DATA$__hle_impls");
extern const HleImpl __stop_hle_impls[] __asm__("section$end$__DATA$__hle_impls");
#elif defined(__linux__)
extern const HleImpl __start_hle_impls[], __stop_hle_impls[];  // (ELF: defined by the linker)
#else
// PE/COFF: the linker sorts .hle$a < .hle$m (entries, hle.h) < .hle$z by the text after '$'.
__attribute__((section(".hle$a"), used)) static const HleImpl __start_hle_impls[1];
__attribute__((section(".hle$z"), used)) static const HleImpl __stop_hle_impls[1];
#endif

HostFn hle_lookup_impl(const char *name) {
    const char *skip = getenv("LARECOMP_HLE_SKIP");  // debugging: disable HLE for names containing this
    if (skip && strstr(name, skip)) return NULL;
    const HleImpl *start = __start_hle_impls, *stop = __stop_hle_impls;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    for (const HleImpl *p = start; p < stop; p++)
        if (p->name && !strcmp(p->name, name)) return p->fn;
    return NULL;
}

static void hle_unimplemented(Cpu *c);

uint64_t hle_register(const char *name, HostFn fn) {
    for (int i = 0; i < hle_count; i++)
        if (!strcmp(hle_slots[i].name, name)) return HLE_BASE + 16ull * i;
    if (hle_count == MAX_HLE) FATAL("too many HLE stubs\n");
    hle_slots[hle_count].name = strdup(name);
    hle_slots[hle_count].fn = fn;
    return HLE_BASE + 16ull * hle_count++;
}

// (diagnostics) the host function behind an HLE stub address, NULL if pc isn't one
const char *hle_name_at(uint64_t pc) {
    if (pc < HLE_BASE || pc >= HLE_BASE + HLE_SIZE) return NULL;
    int i = (int)((pc - HLE_BASE) / 16);
    return i < hle_count ? hle_slots[i].name : NULL;
}

void hle_override(uint64_t addr, HostFn fn, const char *name) {
    if (override_count == MAX_OVERRIDE) FATAL("too many overrides\n");
    overrides[override_count].addr = addr;
    overrides[override_count].fn = fn;
    overrides[override_count].name = name;
    override_count++;
}

static int unimpl_counts[MAX_HLE];
static void hle_unimplemented(Cpu *c) {
    int i = (int)((c->pc - HLE_BASE) / 16);
    if (i >= 0 && i < hle_count && unimpl_counts[i]++ < 3)
        LOG("[hle] UNIMPLEMENTED %s (x0=%llx x1=%llx lr=%llx) -> returning 0\n", hle_slots[i].name, c->x[0],
            c->x[1], c->x[30]);
    c->x[0] = 0;
}

uint64_t guest_sym(const char *name) {
    // small cache: callers pass string literals, so pointer identity is a good key
    static struct { const char *name; uint64_t addr; } cache[64];
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64 && cache[i].name; i++)
        if (cache[i].name == name) { uint64_t a = cache[i].addr; pthread_mutex_unlock(&m); return a; }
    pthread_mutex_unlock(&m);
    uint64_t a = loader_find_symbol(name);
    if (!a) FATAL("guest symbol %s not found\n", name);
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64; i++) if (!cache[i].name) { cache[i].name = name; cache[i].addr = a; break; }
    pthread_mutex_unlock(&m);
    return a;
}

static uint64_t hle_next = HLE_HEAP;
RT_ON_RESET(hle_heap_reset) { hle_next = HLE_HEAP; }  // (guest memory, wiped by the reboot)

void *hle_alloc(uint64_t size) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    uint64_t a = hle_next;
    hle_next += (size + 63) & ~63ull;
    if (hle_next > HLE_HEAP + HLE_HEAP_SIZE) FATAL("HLE heap exhausted\n");
    pthread_mutex_unlock(&m);
    plat_commit(a, size);
    memset((void *)a, 0, size);
    return (void *)a;
}

static uint64_t g_l2[1 << 16];  // (dispatch_lookup_cached)
static void host_index_prepare(void);
void dispatch_init(void) {  // (after gamelib_load)
    const GameLibTables *g = gamelib_tables();
    memset(g_l2, 0, sizeof g_l2);  // (a reboot may bring other tables)
    ntables = 0;
    for (uint32_t i = 0; i < g->nmods && i < GAMELIB_MAX_MODULES; i++) {
        const GameLibModule *m = &g->mods[i];
        uint64_t n = *m->count;
        if (n) tables[ntables++] = (FnTable){m->addrs, m->fns, n, m->addrs[0], m->addrs[n - 1]};
    }
    host_index_prepare();
}

GuestFn dispatch_lookup(uint64_t addr) {
    for (int t = 0; t < ntables; t++) {
        FnTable *ft = &tables[t];
        if (addr < ft->lo || addr > ft->hi) continue;
        uint64_t lo = 0, hi = ft->count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (ft->addrs[mid] < addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo < ft->count && ft->addrs[lo] == addr) return ft->fns[lo];
    }
    return NULL;
}

// A second level behind each thread's dispatch cache (cpu.h, 4096 entries, direct-mapped - its size is in the game
// code's ABI): one for all threads, 64K entries, so a target evicted from a thread's cache is found again without the
// binary search over ~200K functions (~18 dependent cache misses). On Scarlet / Violet's route ~1.7K of those a frame
// across the game threads (the rest of the ~12.6K misses are HLE calls, never cached). An entry is one 64-bit word -
// (address - first table's base) / 4 + 1 in the high 32 bits, table and index below - so it's read and written whole,
// no lock. Only for the lookup's results (overrides and HLE stubs are found before it). LARECOMP_DISPATCH_L2=0 off.
static int g_l2_on = -1;
static GuestFn dispatch_lookup_cached(uint64_t addr) {
    if (__builtin_expect(g_l2_on < 0, 0)) { const char *e = getenv("LARECOMP_DISPATCH_L2"); g_l2_on = !e || atoi(e) != 0; }
    uint64_t base = ntables ? tables[0].lo & ~0xffffffffull : 0, off = (addr - base) >> 2;
    bool fits = g_l2_on && ntables && addr >= base && off < 0xffffffffull && !(addr & 3);
    unsigned h = (unsigned)((addr >> 2) ^ (addr >> 18)) & 0xffff;
    if (fits) {
        uint64_t e = __atomic_load_n(&g_l2[h], __ATOMIC_RELAXED);
        if ((e >> 32) == off + 1) {
            unsigned t = (unsigned)(e >> 28) & 0xf, i = (unsigned)e & 0x0fffffff;
            if (t < (unsigned)ntables && i < tables[t].count) return tables[t].fns[i];
        }
    }
    for (int t = 0; t < ntables; t++) {
        FnTable *ft = &tables[t];
        if (addr < ft->lo || addr > ft->hi) continue;
        uint64_t lo = 0, hi = ft->count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (ft->addrs[mid] < addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo < ft->count && ft->addrs[lo] == addr) {
            if (fits && lo < 0x10000000) __atomic_store_n(&g_l2[h], (off + 1) << 32 | (uint64_t)t << 28 | lo, __ATOMIC_RELAXED);
            return ft->fns[lo];
        }
    }
    return NULL;
}

// Direct-mapped cache and setjmp sites are stored on struct Cpu (cpu.h) to eliminate TLS overhead and prevent TLS crashes.
RtJmp *rt_setjmp_site(Cpu *c, uint64_t ret) {
    RtJmp *j = NULL;
    for (int i = 0; i < NJMP; i++) {
        if (c->jmps[i].buf && c->jmps[i].sp < c->sp) c->jmps[i].buf = 0;  // frame below current SP already returned
        if (!j && (c->jmps[i].buf == c->x[0] || (c->jmps[i].buf && c->jmps[i].ret == ret && c->jmps[i].sp == c->sp))) j = &c->jmps[i];
    }
    for (int i = 0; i < NJMP && !j; i++)
        if (!c->jmps[i].buf) j = &c->jmps[i];
    if (!j) j = &c->jmps[c->jmp_next++ % NJMP];
    j->buf = c->x[0], j->ret = ret, j->sp = c->sp;
    return j;
}

__attribute__((noinline)) static GuestFn dispatch_slow(Cpu *c) {
    uint64_t pc = c->pc;
    if (pc >= HLE_BASE && pc < HLE_BASE + HLE_SIZE) {
        rt_unwind_point();  // (HLE calls aren't cached below, so every one passes here: a reboot's safe point)
        int i = (int)((pc - HLE_BASE) / 16);
        if (i < hle_count) {
            if (hle_slots[i].fn) return hle_slots[i].fn;
            return hle_unimplemented;
        }
    }
    for (int i = 0; i < override_count; i++)
        if (overrides[i].addr == pc) return overrides[i].fn;
    GuestFn f = dispatch_lookup_cached(pc);
    if (!f) {
        for (int i = 0; i < NJMP; i++)  // a guest longjmp returning to its setjmp (exact SP match first)
            if (c->jmps[i].buf && c->jmps[i].ret == pc && c->jmps[i].sp == c->sp) longjmp(c->jmps[i].host, 1);
        for (int i = 0; i < NJMP; i++)  // fallback: match return PC if SP was adjusted
            if (c->jmps[i].buf && c->jmps[i].ret == pc) longjmp(c->jmps[i].host, 1);
        uint64_t off;
        const char *s = loader_symbol_at(c->x[30], &off);
        FATAL("no function at %llx (lr=%llx %s+%llx)\n", pc, c->x[30], s ? s : "?", off);
    }
    unsigned h = (unsigned)(pc >> 2) & (DCACHE - 1);
    c->dcache[h].addr = pc;
    c->dcache[h].fn = f;
    return f;
}

// A cache miss / an HLE call: looked up, then tail-called. Kept out of rt_dispatch so the cached path needs no stack
// frame: with the lookup inlined, every guest indirect call saved and restored registers on the way through (it was
// 17% of the game thread's samples in Mabe on an M-series Mac, with the macOS TLS call).
__attribute__((noinline)) static void dispatch_miss(Cpu *c) {
    GuestFn f = dispatch_slow(c);
    __attribute__((musttail)) return f(c);
}

// Always tail-calls, so chains of indirect jumps don't grow the host stack.
void rt_dispatch(Cpu *c) {
    unsigned h = (unsigned)(c->pc >> 2) & (DCACHE - 1);
    if (__builtin_expect(c->dcache[h].addr == c->pc, 1)) {
        GuestFn f = c->dcache[h].fn;
        __attribute__((musttail)) return f(c);
    }
    __attribute__((musttail)) return dispatch_miss(c);
}

void guest_call(Cpu *c, uint64_t addr) {
    uint64_t lr = c->x[30];
    c->x[30] = 0;
    c->pc = addr;
    rt_dispatch(c);
    c->x[30] = lr;
}

// Host pc -> recompiled guest function containing it ("f_<addr>"), for hosts without symbol lookup.
static int cmp_host(const void *a, const void *b) {
    uint64_t x = ((const uint64_t *)a)[0], y = ((const uint64_t *)b)[0];
    return x < y ? -1 : x > y;
}
// The index: {host address, guest address} sorted by host address, built once (it allocates and sorts every function
// of the game: ~tens of ms). dispatch_init starts a thread that builds it at boot, so a crash handler finds it ready;
// a handler never builds it itself (malloc / qsort are not safe in a signal handler, and two threads crashing would
// race on the build), it just gets no f_<addr> name when the thread has not finished. Immutable once published.
// ("A handler" = rt_fault_report's path, which sets g_in_fault. The opt-in debug handlers - the LARECOMP_WATCH_ADDR watch
// log in rt_fault_watch and the renderer's LARECOMP_LOG_FAULTS line via rt_host_sym - call host_sym with it clear and may
// build the index right there, as they always did.)
typedef struct { uint64_t (*v)[2]; uint64_t n, tail; } HostIndex;
static HostIndex *g_hidx;  // (atomic: published with release, read with acquire)
static pthread_mutex_t g_hidx_lock = PTHREAD_MUTEX_INITIALIZER;

static const HostIndex *host_index(bool build) {
    HostIndex *h = __atomic_load_n(&g_hidx, __ATOMIC_ACQUIRE);
    if (h || !build) return h;
    pthread_mutex_lock(&g_hidx_lock);
    h = g_hidx;
    if (!h) {
        uint64_t total = 0, k = 0;
        for (int t = 0; t < ntables; t++) total += tables[t].count;
        uint64_t (*v)[2] = total ? malloc(total * sizeof *v) : NULL;
        HostIndex *nh = v ? malloc(sizeof *nh) : NULL;
        if (nh) {
            for (int t = 0; t < ntables; t++)
                for (uint64_t i = 0; i < tables[t].count; i++) {
                    v[k][0] = (uint64_t)(uintptr_t)tables[t].fns[i];
                    v[k++][1] = tables[t].addrs[i];
                }
            qsort(v, k, sizeof *v, cmp_host);
            // How far past the last function a pc may be and still be "in" it: the largest gap between neighbours
            // (so it is about a function's length, not the old fixed 1 MiB that named whatever was mapped after the image).
            uint64_t tail = 0x1000;
            for (uint64_t i = 1; i < k; i++)
                if (v[i][0] - v[i - 1][0] > tail && v[i][0] - v[i - 1][0] <= 0x100000) tail = v[i][0] - v[i - 1][0];
            nh->v = v, nh->n = k, nh->tail = tail;
            __atomic_store_n(&g_hidx, nh, __ATOMIC_RELEASE);
            h = nh;
        } else {
            free(v);
        }
    }
    pthread_mutex_unlock(&g_hidx_lock);
    return h;
}

static void *host_index_thread(void *a) { (void)a; host_index(true); return NULL; }
static void host_index_prepare(void) {  // (dispatch_init, once: the tables do not change after it)
    static int started;
    pthread_t t;
    if (started++ || __atomic_load_n(&g_hidx, __ATOMIC_ACQUIRE)) return;
    if (!pthread_create(&t, NULL, host_index_thread, NULL)) pthread_detach(t);
}

// One function of the recompiled game code (NULL before the tables exist): a platform backtrace asks the system which
// image holds it, to tell the game library's frames (the game is a separate library, runtime/gamelib.c) from the rest.
const void *rt_game_code_sample(void) {
    return ntables > 0 && tables[0].count && tables[0].fns ? (const void *)(uintptr_t)tables[0].fns[0] : NULL;
}

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) {
    static char name[4][32];
    static int name_idx;
    const HostIndex *h = host_index(!g_in_fault);  // (a fault handler uses what is ready)
    if (!h || !h->n) return NULL;
    uint64_t lo = 0, hi = h->n;  // last entry with host address <= pc
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (h->v[mid][0] <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return NULL;
    uint64_t d = pc - h->v[lo - 1][0];
    if (d > (lo == h->n ? h->tail : 0x100000)) return NULL;  // (beyond the last function: not in the image)
    char *buf = name[(name_idx++) & 3];
    snprintf(buf, sizeof(name[0]), "f_%llx", (unsigned long long)h->v[lo - 1][1]);
    if (offset) *offset = d;
    return buf;
}

static const char *host_sym(uint64_t pc, uint64_t *offset) {
    // (game functions first: they live in lasgame.dll, which the OS lookup can only name as a whole)
    const char *s = rt_host_fn_name(pc, offset);
    return s ? s : plat_symbol(pc, offset);
}

// ---- crash diagnostics' view of the guest (runtime/diag.h)
// (The reads: runtime/diag.c's range check, which cannot wrap; refused outright while a fault report runs - the guest
// stack may be what faulted - and for any address outside the guest window.)
static const DiagWindow g_diag_window = {GUEST_LO, GUEST_HI};
static bool diag_read64(void *ctx, uint64_t a, uint64_t *out) {
    (void)ctx;
    return !g_in_fault && diag_window_read64(&g_diag_window, a, out);
}
static bool diag_read32(void *ctx, uint64_t a, uint32_t *out) {
    (void)ctx;
    return !g_in_fault && diag_window_read32(&g_diag_window, a, out);
}
static bool diag_module(void *ctx, uint64_t a, const char **name, uint64_t *off) {
    (void)ctx;
    for (int i = 0; i < g_nmodules; i++)
        if (a >= g_modules[i].base && a < g_modules[i].base + g_modules[i].size) {
            *name = g_modules[i].name ? g_modules[i].name : "?";
            *off = a - g_modules[i].base;
            return true;
        }
    return false;
}
static const char *diag_symbol(void *ctx, uint64_t a, uint64_t *off) { (void)ctx; return loader_symbol_covering(a, off); }
const struct DiagEnv *rt_diag_env(void) {
    static const DiagEnv env = {diag_read64, diag_read32, diag_module, diag_symbol, NULL};
    return &env;
}
void rt_fatal_trace(void) {
    fprintf(stderr, "host backtrace (guest functions are f_<addr>):\n");
    plat_print_backtrace();
    {   // the Vulkan recorder's packets (#131: a driver crash on that thread names the Vulkan command it was recording)
        char rt[2048];  // (16 of the longest handler names, the header and 64 argument bytes: ~900)
        if (rec_trace_format(rt, sizeof rt)) fprintf(stderr, "%s", rt);
    }
    bool trusted = false;
    Cpu *c = kernel_diag_cpu(&trusted);  // (the fiber's Cpu when the thread is on a fiber: runtime/hle/fiber.c)
    if (c && !trusted) {
        fprintf(stderr, "[crash] guest registers and call chain not shown: the Cpu found for this thread does not "
                        "belong to it, so they could be another context's\n");
    } else if (c) {
        char regs[1024], th[320], fr[3072];
        const DiagEnv *env = (const DiagEnv *)rt_diag_env();
        uint64_t tid = 0, entry = 0;
        uint32_t handle = 0, last_cmd = 0;
        char last_svc[32] = "";
        kernel_current_thread_info(&tid, &handle, &entry, last_svc, sizeof last_svc, &last_cmd);
        diag_thread_str(th, sizeof th, env, tid, handle, entry, last_svc, last_cmd);
        diag_regs_str(regs, sizeof regs, c->x, c->sp, 0);
        fprintf(stderr, "[crash] %s\n%s", th, regs);
        // (the walk reads guest stack memory: not from a fault handler, where a bad frame pointer would fault again)
        if (!g_in_fault) {
            diag_guest_frames(fr, sizeof fr, env, 0, c->x[30], c->x[29], 24);
            fprintf(stderr, "%s", fr);
        } else {
            fprintf(stderr, "  (guest stack walk skipped: crashed in a fault handler)\n");
        }
    }
    plat_fatal_notice();
    // our crash handler also catches SIGABRT: without this abort() re-entered it forever (a 5 GB log)
    signal(SIGABRT, SIG_DFL);
    abort();
}

void rt_udf(Cpu *c, uint64_t pc) {
    (void)c;
    FATAL("undefined instruction / trap at %llx\n", pc);
}

void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) {
    (void)c;
    FATAL("brk #%u at %llx\n", imm, pc);
}

// ---- crash reporting

// Debug data watchpoint: the page is protected; accesses in [lo, hi) are attributed to the host
// function (f_<guest addr>) doing them, then the page is reopened until the next re-arm.
uint64_t g_watch_lo, g_watch_hi;
uint64_t g_fault_lr;  // (the platform's handler: the faulting thread's link register, for the watch log)
static uint64_t watch_page;
static void *watch_thread(void *a) {
    (void)a;
    int r = plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_NONE);
    fprintf(stderr, "[watch] page %llx protect -> %d\n", (unsigned long long)watch_page, r);
    extern volatile int g_watch_stop;
    while (!g_watch_stop) { plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_NONE); usleep(100); }
    plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_RW);
    fprintf(stderr, "[watch] page %llx released\n", (unsigned long long)watch_page);
    return NULL;
}
volatile int g_watch_stop;  // (set by the watcher's client: the watch ends, the page opens for good)
const char *rt_host_sym(uint64_t pc, uint64_t *off) { return host_sym(pc, off); }  // (the renderer's fault log)
void watch_arm(void) {
    if (!g_watch_lo) {  // (debug) LARECOMP_WATCH_ADDR=<lo>,<hi> (hex): who touches [lo, hi) - one page watched
        const char *e = getenv("LARECOMP_WATCH_ADDR");
        if (e) { g_watch_lo = strtoull(e, (char **)&e, 16); if (*e == ',') g_watch_hi = strtoull(e + 1, NULL, 16); }
    }
    if (!g_watch_lo || watch_page) return;
    watch_page = g_watch_lo & ~(PLAT_PAGE - 1);
    pthread_t t;
    pthread_create(&t, NULL, watch_thread, NULL);
}

// The renderer's write watch on storage buffers (the Vulkan backend's renderer_watch_fault, exec.c; the Metal one's,
// renderer.m): registered by the backend when it arms pages, called first for every fault on any thread. A plain
// pointer, not a weak symbol: an undefined weak function reference doesn't link on Mach-O.
static bool (*g_watch_hook)(uint64_t fa);
void rt_fault_watch_hook(bool (*hook)(uint64_t fa)) { g_watch_hook = hook; }
bool rt_fault_watch(uint64_t fa, uint64_t pc) {
    if (g_watch_hook && g_watch_hook(fa)) return true;
    if (!watch_page || fa < watch_page || fa >= watch_page + PLAT_PAGE) return false;
    if (fa >= g_watch_lo && fa < g_watch_hi) {
        uint64_t lr = g_fault_lr;
        static int hits;  // (LARECOMP_WATCH_ADDR) each (frame, caller) once with its offset, the first 4000
        extern uint64_t renderer_present_count(void);
        static uint64_t last_frame, last_pc;
        uint64_t fr = renderer_present_count();
        if (getenv("LARECOMP_WATCH_ADDR") && (fr != last_frame || pc != last_pc) && hits++ < 4000) {
            last_frame = fr, last_pc = pc;
            uint64_t lo = 0;
            const char *ls = host_sym(lr, &lo);
            fprintf(stderr, "[watch] frame %llu +%#llx pc %s lr %s+%llx\n", (unsigned long long)fr,
                    (unsigned long long)(fa - g_watch_lo), host_sym(pc, NULL) ? host_sym(pc, NULL) : "?", ls ? ls : "?", (unsigned long long)lo);
        }
        static char seen[64][48];
        static int nseen;
        const char *nm = host_sym(pc, NULL);
        if (!nm) nm = "?";
        char key[48];  // (each function + offset once)
        snprintf(key, sizeof key, "%.36s+%llx", nm, (unsigned long long)(fa - g_watch_lo));
        bool found = false;
        for (int i = 0; i < nseen; i++) found |= !strcmp(seen[i], key);
        if (!found && nseen < 64) {
            snprintf(seen[nseen++], 48, "%s", key);
            fprintf(stderr, "[watch] +%#llx by %s\n", fa - g_watch_lo, nm);
        }
    }
    plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_RW);
    return true;
}

void rt_fault_report(const char *what, uint64_t fa, uint64_t pc, uint64_t lr) {
    g_in_fault = 1;
    rt_crash_fault(what, fa, pc);
    uint64_t po = 0, lo = 0;
    const char *ps = host_sym(pc, &po), *ls = host_sym(lr, &lo);
    fprintf(stderr, "\n*** %s accessing %#llx\n    host pc %llx (%s+%llx)\n    host lr %llx (%s)\n", what,
            (unsigned long long)fa, (unsigned long long)pc, ps ? ps : "?", (unsigned long long)po,
            (unsigned long long)lr, ls ? ls : "?");
    rt_fatal_trace();
}

void crash_handler_install(void) { plat_crash_handler_install(); }
