// The vertex cache's table (runtime/nvn/vulkan/exec.c: vc_drop, vc_free_dead, vc_expire, vcache_lookup, vc_quick) against
// stubbed Vulkan: no GPU, no game. tools/test_vcache.py pastes exec.c's code at the marker below and runs each mode.
//   probe     a range placed past a slot emptied - by a drop, by expiry - is still found, locked and by vc_quick, and no
//             range is ever in the table twice
//   expire    entries claimed for the pending submission never expire; idle ones do, within the configured age
//   seconds   the age is in seconds (LARECOMP_VK_VC_IDLE): the same at 30 fps as at 60 (a fixed frame count was twice
//             as long at 30)
//   lifetime  buffers are freed only once the submissions that may read them are done; a long dead list (past the old
//             fixed 1024) grows instead of waiting for the GPU (vk_wait_seq isn't defined here: a call wouldn't link)
//   evict     batch eviction keeps the cache under its budget, and past that drops at most VC_EVICT_MAX a scan
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- stubs: Vulkan / VMA handles and calls, the submission sequence, the frame counter, the guest window
typedef struct Buf { uint64_t last_used, size; bool freed; } Buf;
typedef Buf *VkBuffer;
typedef void *VmaAllocation;
typedef void *VmaAllocator;
typedef uint64_t VkDeviceSize;
typedef int VkResult;
typedef struct { int sType; uint64_t size; unsigned usage; } VkBufferCreateInfo;
typedef struct { int usage; } VmaAllocationCreateInfo;
#define VK_NULL_HANDLE NULL
#define VK_SUCCESS 0
#define VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO 12
#define VK_BUFFER_USAGE_VERTEX_BUFFER_BIT 0x80u
#define VK_BUFFER_USAGE_INDEX_BUFFER_BIT 0x40u
#define VK_BUFFER_USAGE_TRANSFER_DST_BIT 0x2u
#define VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE 8
#define VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU 1
#define VK_DEAD_MARGIN 2
#define HEAP_MAX (1ull << 30)
static struct { VmaAllocator vma; struct { int deviceType; } props; } g_vk;
static uint64_t pend_seq = 1, done_seq = 0, frame_no = 0;
uint64_t vk_pending_seq(void) { return pend_seq; }
uint64_t vk_completed_seq(void) { return done_seq; }
uint64_t vk_frame_counter(void) { return frame_no; }
static uint64_t clock_ns = 1, frame_ns = 1000000000ull / 60;  // (the frame clock: submit() moves it a frame on)
uint64_t plat_now_ns(void) { return clock_ns; }
static int failed, n_created, n_freed, n_early;
static VkResult vmaCreateBuffer(VmaAllocator a, const VkBufferCreateInfo *bi, const VmaAllocationCreateInfo *ai, VkBuffer *b, VmaAllocation *m, void *x) {
    (void)a, (void)ai, (void)x;
    *b = calloc(1, sizeof **b);
    (*b)->size = bi->size;
    *m = *b;
    n_created++;
    return VK_SUCCESS;
}
static void vmaDestroyBuffer(VmaAllocator a, VkBuffer b, VmaAllocation m) {
    (void)a, (void)m;
    if (b->freed) { printf("FAIL a buffer freed twice\n"); failed++; }
    if (b->last_used > done_seq) n_early++;  // (a submission that read it may still run)
    b->freed = true;
    n_freed++;
}
#define ENV(n) getenv(n)
#define LOG(...) printf(__VA_ARGS__)
static uint64_t prof_vc_hits, prof_vc_bypass;
static bool gmem_userptr, gc_lazy;
static void *gmem_buf = (void *)1;
static uint64_t gmem_lo, gmem_size = HEAP_MAX, gwin_base = 0x80000000ull;
static bool gmem_covers(uint64_t o, uint64_t n) { return o + n <= gmem_size; }
static bool pt_init(void);

// @@exec.c@@

static bool pt_init(void) {
    if (!vc_page_gpu) {
        vc_page_gen = calloc(HEAP_MAX / VC_PAGE, 4), vc_page_gpu = calloc(HEAP_MAX / VC_PAGE, 4);
        vc_page_wfr = calloc(HEAP_MAX / VC_PAGE, 4), vc_page_settle = calloc(HEAP_MAX / VC_PAGE, 4);
    }
    return true;
}

// ---- the harness
static void expect(bool ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failed += !ok;
}
static uint64_t range_lo(uint64_t i) { return i * 4 * VC_PAGE; }  // (range i: 4 pages, apart from every other)
static uint32_t home(uint64_t lo, uint64_t hi) {  // (vcache_lookup's first slot for [lo, hi))
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    return (uint32_t)(h ^ (h >> 32)) & vc_mask();
}
// a draw of range i in the pending submission: vcache_lookup (locked) or vc_quick
static VkBuffer draw(uint64_t i, bool quick) {
    VkBuffer b = NULL;
    VkDeviceSize off;
    uint64_t a = gwin_base + range_lo(i);
    bool ok = quick ? vc_quick(a, 4 * VC_PAGE, &b, &off) == 1 : vcache_lookup(a, 4 * VC_PAGE, &b, &off);
    if (!ok) return NULL;
    if (b->last_used < pend_seq) b->last_used = pend_seq;
    return b;
}
static void submit(void) { pend_seq++, frame_no++, clock_ns += frame_ns, vc_npend = 0; }  // (vc_flush's reset of the claims)
static void gpu_done(uint64_t s) { done_seq = s; }
static int copies(uint64_t i) {  // entries holding range i
    int n = 0;
    for (uint32_t k = 0; k <= vc_mask(); k++) n += vc_tab[k].buf && vc_tab[k].lo == range_lo(i) && vc_tab[k].hi == range_lo(i) + 4 * VC_PAGE;
    return n;
}
static VcEnt *slot_of(uint64_t i) {
    for (uint32_t k = 0; k <= vc_mask(); k++)
        if (vc_tab[k].buf && vc_tab[k].lo == range_lo(i)) return &vc_tab[k];
    return NULL;
}
// two ranges with the same first slot (the second goes past the first) and one with another
static void colliding(uint64_t *a, uint64_t *b, uint64_t *c) {
    uint32_t want = home(range_lo(1), range_lo(1) + 4 * VC_PAGE);
    *a = 1, *b = 0, *c = 0;
    for (uint64_t i = 2; !*b || !*c; i++) {
        uint32_t h = home(range_lo(i), range_lo(i) + 4 * VC_PAGE);
        if (h == want && !*b) *b = i;
        else if (h != want && ((h - want) & vc_mask()) > 2 && !*c) *c = i;
    }
}

static int mode_probe(void) {
    uint64_t a, b, c;
    colliding(&a, &b, &c);
    VkBuffer ba = draw(a, false), bb = draw(b, false);
    expect(ba && bb && slot_of(b) == &vc_tab[(home(range_lo(a), range_lo(a) + 4 * VC_PAGE) + 1) & vc_mask()],
           "two ranges with one first slot: the second placed past the first");
    submit(), submit();
    expect(vc_drop(slot_of(a)) && !slot_of(a), "the first dropped: its slot empty, a hole before the second");
    int made = n_created;
    expect(draw(b, false) == bb && n_created == made, "locked: the second found past the hole (no new range)");
    expect(draw(b, true) == bb, "vc_quick: the second found past the hole");
    expect(copies(b) == 1, "the second in the table once");
    VkBuffer ba2 = draw(a, false);  // (made again: in the hole, the first free slot)
    expect(ba2 && ba2 != ba && copies(a) == 1 && copies(b) == 1, "the first made again, each range once");
    // expiry makes the hole: LARECOMP_VK_VC_IDLE_FRAMES=100 (the test's); only the first left idle
    submit();
    for (int k = 0; k < 120; k++) { draw(b, true), submit(); }
    frame_no += 5;
    draw(c, false);  // (a new range: vc_expire's sweep)
    expect(!slot_of(a), "expiry: the idle first range dropped");
    expect(draw(b, false) == bb && draw(b, true) == bb && copies(b) == 1, "the second still found past it, locked and by vc_quick, once");
    return failed;
}

static int mode_expire(void) {
    // LARECOMP_VK_VC_IDLE_FRAMES=100: 20 ranges; 0-9 claimed by the pending submission, 10-19 idle; 20-29 drawn lately
    for (uint64_t i = 0; i < 30; i++) draw(100 + i, false);
    submit();
    for (int k = 0; k < 110; k++) {
        for (uint64_t i = 20; i < 30; i++) draw(100 + i, true);
        submit();
    }
    for (uint64_t i = 0; i < 10; i++) {  // (claimed now, with a used_frame long past: the age alone would drop them)
        VcEnt *e = slot_of(100 + i);
        vc_claim(e, pend_seq);
        e->used_frame = 0;
    }
    frame_no++;
    draw(500, false);  // (a new range: the sweep)
    int claimed = 0, idle = 0, recent = 0;
    for (uint64_t i = 0; i < 30; i++) {
        bool in = slot_of(100 + i) != NULL;
        if (i < 10) claimed += in; else if (i < 20) idle += in; else recent += in;
    }
    expect(claimed == 10, "entries claimed for the pending submission kept, however old");
    expect(idle == 0, "entries idle past the age (100 frames) dropped");
    expect(recent == 10, "entries drawn within the age kept");
    // within the age: an entry idle 99 frames stays, 101 goes (one sweep covers this table)
    VkBuffer x = draw(600, false);
    submit();
    frame_no += 99;
    draw(601, false);
    expect(slot_of(600) && slot_of(600)->buf == x, "an entry idle 100 frames (age 100) kept");
    frame_no += 2;
    draw(602, false);
    expect(!slot_of(600), "... and dropped once idle 102");
    return failed;
}

static int mode_seconds(int fps) {
    // LARECOMP_VK_VC_IDLE=2 (seconds), at fps frames a second: a range drawn once, new ranges every frame (the sweep)
    frame_ns = 1000000000ull / (uint64_t)fps;
    uint64_t next = 5000;
    for (int k = 0; k < 130; k++) draw(next++, false), submit();  // (the frame rate measured: 60 frames or more)
    draw(1, false), submit();
    for (int k = 0; k < fps * 3 / 2; k++) draw(next++, false), submit();
    char what[96];
    snprintf(what, sizeof what, "%d fps: a range idle 1.5 s (age 2 s) kept", fps);
    expect(slot_of(1) != NULL, what);
    for (int k = 0; k < fps; k++) draw(next++, false), submit();
    snprintf(what, sizeof what, "%d fps: ... and dropped by 2.5 s", fps);
    expect(slot_of(1) == NULL, what);
    return failed;
}

static int mode_lifetime(void) {
    // LARECOMP_VK_VC_TAB=8192: 3000 ranges drawn in submission 1, all dropped while the GPU has finished nothing
    int made = 0;
    for (uint64_t i = 0; i < 3000; i++) made += draw(i, false) != NULL;  // (a few may find no slot in 16 probes)
    submit(), submit();
    int dropped = 0;
    uint64_t at_drop = pend_seq;  // (submission 3 pending: freed after it, and the margin)
    for (uint64_t i = 0; i < 3000; i++) { VcEnt *e = slot_of(i); if (e) dropped += vc_drop(e); }
    printf("     %d ranges made, %d dropped\n", made, dropped);
    expect(dropped == made && made > 2048 && vc_ndead == made, "all dropped with nothing complete: the dead list grew past 1024, no wait");
    vc_free_dead(false);
    expect(n_freed == 0, "none freed while the submission that read them may run");
    gpu_done(at_drop + VK_DEAD_MARGIN - 1);
    vc_free_dead(false);
    expect(n_freed == 0, "none freed before the submission pending at the drop, and the margin, are done");
    gpu_done(at_drop + VK_DEAD_MARGIN);
    vc_free_dead(false);
    expect(n_freed == made && vc_ndead == 0, "all freed once past it");
    // DLAA's per-object motion (objmv_replay): a range drawn in a submission is bound again, unclaimed, 4 submissions
    // later in the same frame. Dropped after the drawing submission and freed at its end + the margin, it was gone first
    VkBuffer rb = draw(9100, false);
    for (int k = 0; k < 4; k++) pend_seq++, vc_npend = 0;  // (more submissions, the same frame)
    rb->last_used = pend_seq;  // (the replay's bind)
    expect(!vc_drop(slot_of(9100)), "a range drawn this frame isn't dropped (the frame's replay may bind it again)");
    submit();
    expect(!vc_drop(slot_of(9100)), "... nor the next frame");
    submit();
    expect(vc_drop(slot_of(9100)), "... then it is");
    for (uint64_t d = done_seq; d <= pend_seq + VK_DEAD_MARGIN; d++) gpu_done(d), vc_free_dead(false);
    expect(rb->freed && n_early == 0, "and freed only after the replay's submission is done");
    // drawn then dropped in a steady stream, the GPU 3 submissions behind
    int streamed = 0;
    for (int s = 0; s < 200; s++) {
        for (uint64_t i = 0; i < 40; i++) streamed += draw(10000 + (uint64_t)s * 40 + i, false) != NULL;
        submit();
        if (pend_seq > 4) gpu_done(pend_seq - 4);
        for (uint64_t i = 0; i < 40 && s >= 2; i++) { VcEnt *e = slot_of(10000 + (uint64_t)(s - 2) * 40 + i); if (e) vc_drop(e); }
        vc_free_dead(false);
    }
    expect(streamed == 8000 && n_freed > made + 7000 && n_early == 0,
           "8000 more drawn and dropped, the GPU behind: none freed before the submissions that read it were done");
    // a claim between the check and the drop: vc_drop leaves a range the pending submission draws from
    VkBuffer k = draw(9000, false);
    expect(!vc_drop(slot_of(9000)) && slot_of(9000) && slot_of(9000)->buf == k, "a range claimed by the pending submission isn't dropped");
    return failed;
}

static int mode_evict(void) {
    // LARECOMP_VK_VC_BUDGET_MB=64: 16 KB ranges, 100 a submission; the GPU 3 behind
    uint64_t budget = 64ull << 20, worst = 0;
    int scans = 0, worst_scan = 0;
    for (uint64_t i = 0; i < 12000; i++) {
        uint64_t d0 = vc_st_drop, s0 = vc_st_scan;
        if (!draw(i, false)) { expect(false, "a new range made under the budget"); return failed; }
        if (vc_st_scan != s0) {
            scans++;
            if ((int)(vc_st_drop - d0) > worst_scan) worst_scan = (int)(vc_st_drop - d0);
        }
        if (vc_bytes > worst) worst = vc_bytes;
        if (i % 100 == 99) { submit(); if (pend_seq > 4) gpu_done(pend_seq - 4); vc_free_dead(false); }
    }
    printf("     %d scans, at most %d dropped by one, %.1f MB at most\n", scans, worst_scan, worst / 1048576.0);
    expect(worst <= budget, "never over the budget");
    expect(scans > 0 && worst_scan <= VC_EVICT_MAX, "a scan drops at most VC_EVICT_MAX once under the budget");
    expect(n_early == 0, "no buffer freed before the submissions that read it were done");
    return failed;
}

int main(int argc, char **argv) {
    const char *m = argc > 1 ? argv[1] : "";
    setvbuf(stdout, NULL, _IONBF, 0);
    vc_on = 1, pt_init();  // (vcache_lookup's first-call checks, done)
    int r = !strcmp(m, "probe") ? mode_probe() : !strcmp(m, "expire") ? mode_expire() : !strcmp(m, "lifetime") ? mode_lifetime()
          : !strcmp(m, "seconds30") ? mode_seconds(30) : !strcmp(m, "seconds60") ? mode_seconds(60)
          : !strcmp(m, "evict") ? mode_evict() : (printf("mode?\n"), 1);
    printf("%s: %s\n", m, r ? "FAILED" : "all checks passed");
    return r != 0;
}
