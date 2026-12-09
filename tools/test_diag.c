// Crash and service diagnostics (runtime/diag.c) against a fake guest: memory, modules and symbols are tables here,
// so no game, kernel or platform is involved. Build + run: tools/test_diag.py
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "../runtime/diag.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define HAS(s, sub) CHECK(strstr((s), (sub)), "expected \"%s\" in:\n%s", (sub), (s))
#define LACKS(s, sub) CHECK(!strstr((s), (sub)), "unexpected \"%s\" in:\n%s", (sub), (s))

// fake guest memory: 64-bit words at known addresses
static struct { uint64_t addr, val; } mem[32];
static int nmem;
static void poke(uint64_t a, uint64_t v) { mem[nmem].addr = a; mem[nmem++].val = v; }
static bool rd64(void *ctx, uint64_t a, uint64_t *out) {
    (void)ctx;
    for (int i = 0; i < nmem; i++) if (mem[i].addr == a) { *out = mem[i].val; return true; }
    return false;
}
static bool rd32(void *ctx, uint64_t a, uint32_t *out) {
    uint64_t v;
    if (!rd64(ctx, a, &v)) return false;
    *out = (uint32_t)v;
    return true;
}
static bool module_of(void *ctx, uint64_t a, const char **name, uint64_t *off) {
    (void)ctx;
    if (a >= 0x7100000000ull && a < 0x7100100000ull) { *name = "main"; *off = a - 0x7100000000ull; return true; }
    return false;
}
static const char *symbol_of(void *ctx, uint64_t a, uint64_t *off) {
    (void)ctx;
    if (a >= 0x7100001000ull && a < 0x7100001100ull) { *off = a - 0x7100001000ull; return "nn::diag::AbortImpl"; }
    return NULL;
}
static const DiagEnv full = {rd64, rd32, module_of, symbol_of, NULL};
static const DiagEnv bare = {0};  // nothing available: no memory, modules or symbols

// ---- helpers for the real-memory and thread tests
static bool real_read64(void *ctx, uint64_t a, uint64_t *out) { return diag_window_read64(&((struct { DiagWindow w; } *)ctx)->w, a, out); }
static bool real_read32(void *ctx, uint64_t a, uint32_t *out) { return diag_window_read32(&((struct { DiagWindow w; } *)ctx)->w, a, out); }

enum { THREADS = 8, CALLS = 50000, PER_THREAD = 40 };
typedef struct Stat { int logged; uint32_t max; } Stat;
static void *same_cmd(void *arg) {
    Stat *st = arg;
    for (int i = 0; i < CALLS; i++) {
        uint32_t c;
        if (diag_hle_note("IApplicationFunctions", 22, &c, NULL)) st->logged++;
        if (c > st->max) st->max = c;
    }
    return NULL;
}
static void *many_cmds(void *arg) {
    char nm[16];
    snprintf(nm, sizeof nm, "T%ld", *(long *)arg);
    for (int rep = 0; rep < 5; rep++)
        for (int k = 0; k < PER_THREAD; k++) diag_hle_note(nm, (uint32_t)k, NULL, NULL);
    return NULL;
}

int main(void) {
    char b[4096];

    // ---- result codes: the 2XXX-YYYY display, symbolic names only where known
    diag_result_str(b, sizeof b, 0xcc74);
    HAS(b, "0xcc74 (2116-0102, module 116 desc 102)");
    LACKS(b, " = ");  // not a result the table knows: no name invented
    diag_result_str(b, sizeof b, 0);
    HAS(b, "0x0 (2000-0000"); HAS(b, "= success");
    diag_result_str(b, sizeof b, 0xE401);  // (names: only those with a source, runtime/diag.c k_results)
    HAS(b, "2001-0114"); HAS(b, " Svc"); HAS(b, "= InvalidHandle");
    diag_result_str(b, sizeof b, 0xEA01);
    HAS(b, "= TimedOut");
    diag_result_str(b, sizeof b, 0x1002);  // module 2 (Fs)
    HAS(b, "2002-0008"); HAS(b, " Fs"); LACKS(b, " = ");
    // Results an earlier version named without a source stay numeric: 0xCC01 is InvalidAddress on the page it cites,
    // never "InvalidState"; the others did not match it either.
    static const uint32_t unnamed[] = {0xCC01, 0xF001, 0xE001, 0xCE01, 0x6C01, 0xFA01, 0xcc74, 0x7FFFFFFF, 0xFFFFFFFF};
    for (unsigned i = 0; i < sizeof unnamed / sizeof *unnamed; i++) {
        diag_result_str(b, sizeof b, unnamed[i]);
        LACKS(b, " = "); LACKS(b, "InvalidState"); HAS(b, "(2");
    }
    diag_result_str(b, sizeof b, 0xFFFFFFFF);
    HAS(b, "module 511");  // (every bit set: formats, no overrun)
    diag_result_str(b, 8, 0xcc74);  // a small buffer is cut, never overrun, always terminated
    CHECK(strlen(b) == 7, "truncated to the buffer: %zu", strlen(b));

    // ---- break kinds
    CHECK(!strcmp(diag_break_kind(0), "Panic"), "panic");
    CHECK(!strcmp(diag_break_kind(1), "Assert"), "assert");
    CHECK(!strcmp(diag_break_kind(2), "User"), "user");
    CHECK(!strcmp(diag_break_kind(7), "CppException"), "cpp exception");
    CHECK(!strcmp(diag_break_kind(0x80000003), "PreLoadDll"), "notification bit is not part of the kind");
    CHECK(!strcmp(diag_break_kind(0x42), "unknown(66)"), "unknown kind says so: %s", diag_break_kind(0x42));

    // ---- addresses: module+offset always, the symbol only when one covers it
    diag_addr_str(b, sizeof b, &full, 0x7100001010ull);
    CHECK(!strcmp(b, "main+0x1010 (nn::diag::AbortImpl+0x10)"), "%s", b);
    diag_addr_str(b, sizeof b, &full, 0x7100002000ull);
    CHECK(!strcmp(b, "main+0x2000"), "no symbol: module offset only: %s", b);
    diag_addr_str(b, sizeof b, &full, 0x1234);
    HAS(b, "outside every module");
    diag_addr_str(b, sizeof b, &bare, 0x7100001010ull);
    HAS(b, "outside every module");  // no module table: say so rather than guess
    LACKS(b, "AbortImpl");

    // ---- svcBreak report: an abort whose info block holds a Result
    poke(0x7300000000ull, 0xcc74);
    diag_break_report(b, sizeof b, &full, 0, 0x7300000000ull, 4, 0x7100001010ull, 0xFFFFFFFFu, NULL);
    HAS(b, "reason 0x0 = Panic"); HAS(b, "main+0x1010 (nn::diag::AbortImpl+0x10)");
    HAS(b, "the info block reads as result 0xcc74 (2116-0102"); LACKS(b, "holds the failed result"); HAS(b, "failed check is not identified" /* the text of the check is not known */ );
    LACKS(b, "SetTerminateResult");  // never set: not mentioned
    // a zero result: not an error, said so (Issue #108's log)
    poke(0x7300000100ull, 0);
    diag_break_report(b, sizeof b, &full, 0, 0x7300000100ull, 4, 0x7100001010ull, 0xFFFFFFFFu, NULL);
    // the whole two lines, in order: what the block reads as, then that 0 is Success and what that does not tell
    HAS(b, "[break] the info block reads as result 0x0 (2000-0000, module 0 desc 0) = success\n"
           "[break] 0 is Success; the info block may not contain a Result for this break.\n");
    LACKS(b, "failed result");  // (neither line calls a 0 a failure)
    LACKS(b, "not a Result"); LACKS(b, "is not an error");  // (no claim about what the check was)
    // SetTerminateResult recorded
    diag_break_report(b, sizeof b, &full, 0, 0x7300000000ull, 4, 0x7100001010ull, 0xcc74, NULL);
    HAS(b, "SetTerminateResult(0xcc74");
    // an assert with a different info size: no layout invented
    diag_break_report(b, sizeof b, &full, 1, 0x7300000000ull, 0x30, 0x7100001010ull, 0xFFFFFFFFu, NULL);
    HAS(b, "= Assert"); HAS(b, "no known layout"); HAS(b, "failed check is not identified"); LACKS(b, "failed result");
    // info unreadable / null / no memory access at all
    diag_break_report(b, sizeof b, &full, 0, 0x7399999999ull, 4, 0x7100001010ull, 0xFFFFFFFFu, NULL);
    HAS(b, "could not be read"); HAS(b, "not identified");
    diag_break_report(b, sizeof b, &full, 0, 0, 4, 0x7100001010ull, 0xFFFFFFFFu, NULL);
    HAS(b, "no info block");
    diag_break_report(b, sizeof b, &bare, 7, 0x7300000000ull, 4, 0x7100001010ull, 0xFFFFFFFFu, NULL);
    HAS(b, "= CppException"); HAS(b, "could not be read"); HAS(b, "outside every module");

    // ---- a game script's own assertion (Issue #108): its line replaces the "not identified" note, never both
    {
        char sl[512];
        diag_script_assert_str(sl, sizeof sl, DIAG_SCRIPT_TEXT, "Nemona script check", false, 0x1234, 0x7300000200ull);
        CHECK(!strcmp(sl, "[break] script assertion (a Lua function called Abort; arg 1 was true): message \"Nemona script check\", "
                          "message hash 0000000000001234, message at 0x7300000200\n"), "%s", sl);
        diag_break_report(b, sizeof b, &full, 0, 0x7300000000ull, 4, 0x7100001010ull, 0xFFFFFFFFu, sl);
        HAS(b, "script assertion"); HAS(b, "\"Nemona script check\""); LACKS(b, "not identified");  // (no contradiction)
        HAS(b, "the info block reads as result");  // (the rest of the report is as before)
        diag_break_report(b, sizeof b, &full, 0, 0x7300000000ull, 4, 0x7100001010ull, 0xFFFFFFFFu, "");
        HAS(b, "failed check is not identified"); LACKS(b, "script assertion");  // an empty line is no line: the fallback stays
        diag_script_assert_str(sl, sizeof sl, DIAG_SCRIPT_TEXT, "a\x01\n%s%n\x7f", true, 1, 2);
        HAS(sl, "\"a??%s%n?...\""); CHECK(strchr(sl, '\n') == sl + strlen(sl) - 1, "one line only: %s", sl);
        diag_script_assert_str(sl, sizeof sl, DIAG_SCRIPT_TEXT, "", false, 3, 4);
        HAS(sl, "message \"\", message hash 0000000000000003");
        diag_script_assert_str(sl, sizeof sl, DIAG_SCRIPT_NOPTR, "", false, 5, 0);
        HAS(sl, "no message (NULL pointer)");
        diag_script_assert_str(sl, sizeof sl, DIAG_SCRIPT_BADPTR, "", false, 6, 0x7399999999ull);
        HAS(sl, "0x7399999999 is not readable");
        diag_script_assert_str(sl, sizeof sl, DIAG_SCRIPT_NOFRAME, "", false, 0, 0x10);
        HAS(sl, "frame (0x10) is not readable");
        char tiny[40];  // a buffer too small: cut, terminated, never overrun
        diag_script_assert_str(tiny, sizeof tiny, DIAG_SCRIPT_TEXT, "Nemona script check", false, 1, 2);
        CHECK(strlen(tiny) < sizeof tiny, "terminated");
    }

    // ---- guest stack walk: frame records, pc and lr first
    poke(0x7400000000ull, 0x7400000100ull); poke(0x7400000008ull, 0x7100001020ull);
    poke(0x7400000100ull, 0x7400000200ull); poke(0x7400000108ull, 0x7100003000ull);
    poke(0x7400000200ull, 0);               poke(0x7400000208ull, 0);  // the chain ends: a null return address
    diag_guest_frames(b, sizeof b, &full, 0x7100001010ull, 0x7100001020ull, 0x7400000000ull, 16);
    HAS(b, "guest pc  main+0x1010"); HAS(b, "guest lr  main+0x1020"); HAS(b, "guest #0  main+0x1020");
    HAS(b, "guest #1  main+0x3000"); LACKS(b, "#2"); LACKS(b, "stopped");
    // the frame count is capped, and says so
    diag_guest_frames(b, sizeof b, &full, 0, 0, 0x7400000000ull, 1);
    HAS(b, "guest #0"); LACKS(b, "#1"); HAS(b, "stopped at 1 frames");
    // a loop (fp not climbing), a misaligned fp, unreadable stack, no memory access, no frame pointer
    poke(0x7500000000ull, 0x7500000000ull); poke(0x7500000008ull, 0x7100001020ull);
    diag_guest_frames(b, sizeof b, &full, 0, 0, 0x7500000000ull, 16);
    HAS(b, "guest #0"); HAS(b, "does not climb");
    diag_guest_frames(b, sizeof b, &full, 0, 0, 0x7500000004ull, 16);
    HAS(b, "misaligned");
    diag_guest_frames(b, sizeof b, &full, 0, 0, 0x7600000000ull, 16);
    HAS(b, "stack memory not readable");
    diag_guest_frames(b, sizeof b, &bare, 0, 0x7100001020ull, 0x7400000000ull, 16);
    HAS(b, "stack memory not readable");
    diag_guest_frames(b, sizeof b, &full, 0, 0, 0, 16);
    HAS(b, "no guest frames");

    // ---- registers and thread context
    uint64_t x[32] = {0};
    x[0] = 0x1122334455667788ull; x[29] = 0x7400000000ull; x[30] = 0x7100001020ull;
    diag_regs_str(b, sizeof b, x, 0x7400000010ull, 0);
    HAS(b, "guest: sp=7400000010 lr=7100001020\n"); LACKS(b, "pc=");  // (the line's old form: no pc when unknown)
    HAS(b, "x0  1122334455667788"); HAS(b, "x29 0000007400000000"); HAS(b, "x30 0000007100001020");
    diag_regs_str(b, sizeof b, x, 0x7400000010ull, 0x7100001010ull);
    HAS(b, "pc=7100001010");
    HAS(b, "x19-x28 can be stale"); HAS(b, "x29/x30 are not promoted");  // (tools/regpromote.py)
    CHECK(strstr(b, "x30 0000007100001020") < strstr(b, "x19-x28 can be stale"), "the note follows the registers");
    diag_thread_str(b, sizeof b, &full, 7, 0xd001, 0x7100001010ull, "IApplicationFunctions", 22);
    HAS(b, "thread id 7 handle 0xd001"); HAS(b, "entry main+0x1010"); HAS(b, "name not tracked");
    HAS(b, "last IPC IApplicationFunctions cmd 22");
    diag_thread_str(b, sizeof b, &bare, 3, 0xd002, 0, "", 0);
    HAS(b, "entry unknown"); HAS(b, "no IPC yet");
    diag_thread_str(b, sizeof b, &bare, 0, 0, 0, NULL, 0);
    HAS(b, "no guest thread");

    // ---- unhandled service commands: known-harmless named and marked, unknown ones neither named nor excused
    CHECK(!strcmp(diag_am_cmd_name("IApplicationFunctions", 22), "SetTerminateResult"), "name");
    CHECK(diag_am_cmd_kind("IApplicationFunctions", 22) == DIAG_HLE_IGNORED, "22 is on the ignored list");
    CHECK(diag_am_cmd_name("IApplicationFunctions", 9999) == NULL, "unknown command: no invented name");
    CHECK(diag_am_cmd_kind("IApplicationFunctions", 9999) == DIAG_HLE_UNHANDLED, "unknown command is unhandled");
    CHECK(diag_am_cmd_kind("ISelfController", 22) == DIAG_HLE_UNHANDLED, "the list is per interface");
    diag_hle_line(b, sizeof b, "IApplicationFunctions", 22, DIAG_HLE_IGNORED, 7, 1, false);
    HAS(b, "IApplicationFunctions cmd 22 (SetTerminateResult) ignored on purpose, answered ok"); HAS(b, "tid 7");
    LACKS(b, "unhandled"); LACKS(b, "so far");
    diag_hle_line(b, sizeof b, "ISelfController", 77, DIAG_HLE_UNHANDLED, 3, 10, false);
    HAS(b, "ISelfController cmd 77 (unhandled, ok)");  // (the old line's text is still there for scripts)
    HAS(b, "10 times so far");
    diag_hle_line(b, sizeof b, "IWindowController", 5, DIAG_HLE_FAILED, 3, 1, false);
    HAS(b, "failed"); LACKS(b, "answered ok");

    // ---- rate limit: 1st, 10th, 100th, 1000th; separate commands and interfaces count separately
    diag_hle_reset();
    uint32_t cnt = 0;
    int logged = 0;
    for (int i = 1; i <= 2000; i++) {
        bool l = diag_hle_note("IApplicationFunctions", 22, &cnt, NULL);
        logged += l;
        CHECK(cnt == (uint32_t)i, "count %u at %d", cnt, i);
        CHECK(l == (i == 1 || i == 10 || i == 100 || i == 1000), "logged at %d: %d", i, l);
    }
    CHECK(logged == 4, "4 lines for 2000 calls, got %d", logged);
    CHECK(diag_hle_note("IApplicationFunctions", 23, &cnt, NULL) && cnt == 1, "another command starts again");
    CHECK(diag_hle_note("ISelfController", 22, &cnt, NULL) && cnt == 1, "another interface starts again");
    // table full: new commands share one counter and are still logged (the first, the 10th ...), flagged as shared
    diag_hle_reset();
    char name[16];
    bool shared = true;
    for (uint32_t i = 0; i < DIAG_HLE_SEEN - 1; i++) {
        snprintf(name, sizeof name, "I%u", i);
        CHECK(diag_hle_note(name, 1, &cnt, &shared) && cnt == 1 && !shared, "entry %u is its own", i);
    }
    CHECK(diag_hle_note("Inew", 1, &cnt, &shared) && cnt == 1 && shared, "the first command past the table is logged, shared");
    CHECK(!diag_hle_note("Inew2", 7, &cnt, &shared) && cnt == 2 && shared, "the shared count adds up across commands");
    diag_hle_line(b, sizeof b, "Inew", 1, DIAG_HLE_UNHANDLED, 5, 10, true);
    HAS(b, "shared with every other command past the table's 63");
    diag_hle_note("I0", 1, &cnt, &shared);
    CHECK(cnt == 2 && !shared, "a command in the table keeps its own count: %u", cnt);

    // ---- which image a backtrace frame is in (macOS's rule): only the image holding the game library is "game"
    CHECK(diag_frame_kind(0x1000, 0x1000, false) == DIAG_FRAME_GAME, "same image as the game library, no symbol");
    CHECK(diag_frame_kind(0x1000, 0x1000, true) == DIAG_FRAME_GAME, "same image: a symbol does not change that");
    CHECK(diag_frame_kind(0x2000, 0x1000, true) == DIAG_FRAME_HOST_SYMBOL, "another image with a symbol: host");
    CHECK(diag_frame_kind(0x2000, 0x1000, false) == DIAG_FRAME_HOST, "another image, no symbol: host, never a guest name");
    CHECK(diag_frame_kind(0x2000, 0, false) == DIAG_FRAME_HOST, "game library not found: nothing is game");
    CHECK(diag_frame_kind(0, 0, false) == DIAG_FRAME_HOST, "two unknown bases are not the same image");
    CHECK(diag_frame_kind(0, 0, true) == DIAG_FRAME_HOST_SYMBOL, "two unknown bases, with a symbol");
    CHECK(diag_frame_kind(0, 0x1000, false) == DIAG_FRAME_HOST, "the frame's image unknown");

    // ---- the guest window checks: the real helpers (runtime/diag.c) against a real mapping with unreadable pages
    // either side. A rejected address is never dereferenced - if one were, the guard page would kill this test.
    {
        size_t page = 4096;
#ifdef _WIN32
        SYSTEM_INFO si; GetSystemInfo(&si); page = si.dwPageSize;
        char *base = VirtualAlloc(NULL, 3 * page, MEM_RESERVE, PAGE_NOACCESS);
        CHECK(base && VirtualAlloc(base + page, page, MEM_COMMIT, PAGE_READWRITE), "map the window page");
#else
        page = (size_t)sysconf(_SC_PAGESIZE);
        char *base = mmap(NULL, 3 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(base != MAP_FAILED && !mprotect(base + page, page, PROT_READ | PROT_WRITE), "map the window page");
#endif
        char *win = base + page;
        for (size_t i = 0; i < page; i += 8) { uint64_t v = 0x1000 + i; memcpy(win + i, &v, 8); }
        uint64_t lo = (uint64_t)(uintptr_t)win, hi = lo + page;
        DiagWindow w = {lo, hi};
        uint64_t v64 = 0xdead;
        uint32_t v32 = 0xdead;
        // inside
        CHECK(diag_window_read64(&w, lo, &v64) && v64 == 0x1000, "first word of the window");
        CHECK(diag_window_read64(&w, hi - 8, &v64) && v64 == 0x1000 + page - 8, "the last permitted 64-bit read");
        v32 = 0xdead;
        CHECK(diag_window_read32(&w, hi - 4, &v32) && v32 == 0, "the last permitted 32-bit read (the high half of the last word)");
        CHECK(diag_window_read32(&w, lo + 4, &v32), "a 4-aligned 32-bit read");
        // rejected: nothing may be read (v is left alone, and the guard pages would fault)
        v64 = 0xdead; v32 = 0xdead;
        CHECK(!diag_window_read64(&w, lo - 8, &v64) && v64 == 0xdead, "just below lo");
        CHECK(!diag_window_read32(&w, lo - 4, &v32) && v32 == 0xdead, "just below lo (32)");
        CHECK(!diag_window_read64(&w, hi, &v64), "exactly hi");
        CHECK(!diag_window_read64(&w, hi + 8, &v64), "past the end");
        CHECK(!diag_window_read64(&w, hi - 4, &v64), "a 64-bit read that starts 4 below hi (and is misaligned)");
        CHECK(!diag_window_read32(&w, hi, &v32), "exactly hi (32)");
        // the window's last three bytes: a 4-byte read from any of them runs past hi (the plain LD32 of the abort log did)
        for (uint64_t k = 1; k <= 3; k++) {
            v32 = 0xdead;
            CHECK(!diag_window_read32(&w, hi - k, &v32) && v32 == 0xdead, "32-bit read %llu byte(s) below hi", (unsigned long long)k);
            CHECK(!diag_range_ok(&w, hi - k, 4, 1), "4 bytes from %llu byte(s) below hi, unaligned allowed", (unsigned long long)k);
        }
        CHECK(diag_range_ok(&w, hi - 4, 4, 1) && !diag_range_ok(&w, hi - 4, 5, 1), "exactly 4 bytes left: 4 fit, 5 do not");
        CHECK(!diag_range_ok(&w, hi - 4, 8, 1), "a read that starts inside and ends past hi (unaligned)");
        CHECK(!diag_range_ok(&w, hi - 8, 16, 8), "a length that runs past hi");
        CHECK(!diag_window_read64(&w, lo + 4, &v64), "misaligned");
        CHECK(!diag_window_read32(&w, lo + 2, &v32), "misaligned (32)");
        CHECK(!diag_window_read64(&w, 0, &v64) && !diag_window_read32(&w, 0, &v32), "null");
        CHECK(!diag_window_read64(&w, 8, &v64), "a small address");
        // wraparound: addr + len wraps to a small number, which a naive `addr + 8 > hi` check accepts
        CHECK(!diag_window_read64(&w, UINT64_MAX - 7, &v64), "UINT64_MAX - 7 (addr + 8 wraps to 0)");
        CHECK(!diag_window_read64(&w, 0xFFFFFFFFFFFFFFF8ull, &v64), "0xFFFFFFFFFFFFFFF8");
        CHECK(!diag_window_read32(&w, 0xFFFFFFFFFFFFFFFCull, &v32), "0xFFFFFFFFFFFFFFFC (addr + 4 wraps to 0)");
        CHECK(!diag_window_read64(&w, UINT64_MAX, &v64), "UINT64_MAX");
        CHECK(!diag_range_ok(&w, lo, UINT64_MAX, 1), "a length of UINT64_MAX");
        CHECK(!diag_range_ok(&w, lo + 1, UINT64_MAX, 1), "lo + 1 + UINT64_MAX wraps back inside");
        // degenerate windows read nothing
        DiagWindow empty = {lo, lo}, backwards = {hi, lo}, top = {UINT64_MAX - 15, UINT64_MAX};
        CHECK(!diag_window_read64(&empty, lo, &v64) && !diag_window_read64(&backwards, lo, &v64), "empty / inverted window");
        CHECK(!diag_window_read64(&top, UINT64_MAX - 7, &v64), "a window ending at UINT64_MAX: rejected, not dereferenced");
        CHECK(!diag_window_read64(NULL, lo, &v64), "no window");
        // the stack walk on top of them (an env over the real helpers): a frame pointer outside the window ends the walk
        // without a read, and a chain inside it is followed
        uint64_t *rec = (uint64_t *)(void *)win;
        rec[0] = lo + 64; rec[1] = 0x7100001020ull;  // frame at lo: next frame, return address
        rec[8] = 0;       rec[9] = 0;                // frame at lo + 64: the chain ends
        struct { DiagWindow w; } ctx = {w};
        DiagEnv env = {real_read64, real_read32, module_of, symbol_of, &ctx};
        diag_guest_frames(b, sizeof b, &env, 0, 0, lo, 16);
        HAS(b, "guest #0  main+0x1020"); LACKS(b, "#1"); LACKS(b, "stopped");
        diag_guest_frames(b, sizeof b, &env, 0, 0, UINT64_MAX - 7, 16);
        HAS(b, "stack memory not readable"); LACKS(b, "guest #0");
        diag_guest_frames(b, sizeof b, &env, 0, 0, hi - 8, 16);  // [fp + 8] is past hi
        HAS(b, "stack memory not readable");
        diag_break_report(b, sizeof b, &env, 0, UINT64_MAX - 3, 4, 0x7100001010ull, 0xFFFFFFFFu, NULL);  // an abort whose info wraps
        HAS(b, "could not be read");
#ifdef _WIN32
        VirtualFree(base, 0, MEM_RELEASE);
#else
        munmap(base, 3 * page);
#endif
    }

    // ---- the note table under threads: nothing lost, nothing out of bounds, rate limiting exact
    {
        diag_hle_reset();
        pthread_t th[THREADS];
        static Stat st[THREADS];
        // (a) every thread calls the same command: no update lost, and each rate-limit point (1, 10, 100, 1000) logged by one thread
        for (int i = 0; i < THREADS; i++) pthread_create(&th[i], NULL, same_cmd, &st[i]);
        for (int i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
        int logged = 0;
        uint32_t seen_max = 0;
        for (int i = 0; i < THREADS; i++) { logged += st[i].logged; if (st[i].max > seen_max) seen_max = st[i].max; }
        CHECK(seen_max == THREADS * CALLS, "no lost update: %u of %d", seen_max, THREADS * CALLS);
        CHECK(logged == 4, "each of the 4 rate-limit points logged by exactly one thread: %d", logged);
        // (b) each thread inserts its own 40 commands (8 x 40 = 320 distinct, far more than the table holds), 5 calls each
        diag_hle_reset();
        long ids[THREADS];
        for (int i = 0; i < THREADS; i++) { ids[i] = i; pthread_create(&th[i], NULL, many_cmds, &ids[i]); }
        for (int i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
        // read every key back with one more call: exactly 63 are in the table (count 6 = 5 + this one); the rest
        // share the overflow slot, whose total is every call made on them (6 each) - nothing lost, nothing past the table
        int own = 0, over = 0;
        uint32_t shared_max = 0, c;
        bool sh;
        for (int t = 0; t < THREADS; t++)
            for (int k = 0; k < PER_THREAD; k++) {
                char nm[16];
                snprintf(nm, sizeof nm, "T%d", t);
                diag_hle_note(nm, (uint32_t)k, &c, &sh);
                if (sh) { over++; if (c > shared_max) shared_max = c; }
                else { own++; CHECK(c == 6, "an entry in the table counted %u, not 6", c); }
            }
        CHECK(own == DIAG_HLE_SEEN - 1, "exactly %d commands own an entry: %d", DIAG_HLE_SEEN - 1, own);
        CHECK(over == THREADS * PER_THREAD - (DIAG_HLE_SEEN - 1), "the rest share: %d", over);
        CHECK(shared_max == 6u * (uint32_t)over, "the shared slot lost no call: %u of %u", shared_max, 6u * (uint32_t)over);
    }

    if (fails) { printf("%d failures\n", fails); return 1; }
    printf("diag: ok\n");
    return 0;
}
