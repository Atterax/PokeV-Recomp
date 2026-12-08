// Crash and service diagnostics (runtime/diag.c) against a fake guest: memory, modules and symbols are tables here,
// so no game, kernel or platform is involved. Build + run: tools/test_diag.py
#include <assert.h>
#include <stdio.h>
#include <string.h>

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

int main(void) {
    char b[4096];

    // ---- result codes: the 2XXX-YYYY display, symbolic names only where known
    diag_result_str(b, sizeof b, 0xcc74);
    HAS(b, "0xcc74 (2116-0102, module 116 desc 102)");
    LACKS(b, " = ");  // not a result the table knows: no name invented
    diag_result_str(b, sizeof b, 0);
    HAS(b, "0x0 (2000-0000"); HAS(b, "= success");
    diag_result_str(b, sizeof b, 0xE401);
    HAS(b, "2001-0114"); HAS(b, "Kernel"); HAS(b, "= InvalidHandle");
    diag_result_str(b, sizeof b, 0x1002);  // FS module
    HAS(b, "2002-0008"); HAS(b, " FS");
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
    diag_break_report(b, sizeof b, &full, 0, 0x7300000000ull, 4, 0x7100001010ull, 0xFFFFFFFFu);
    HAS(b, "reason 0x0 = Panic"); HAS(b, "main+0x1010 (nn::diag::AbortImpl+0x10)");
    HAS(b, "failed result 0xcc74 (2116-0102"); HAS(b, "failed check is not identified" /* the text of the check is not known */ );
    LACKS(b, "SetTerminateResult");  // never set: not mentioned
    // a zero result: not an error, said so (Issue #108's log)
    poke(0x7300000100ull, 0);
    diag_break_report(b, sizeof b, &full, 0, 0x7300000100ull, 4, 0x7100001010ull, 0xFFFFFFFFu);
    HAS(b, "failed result 0x0"); HAS(b, "zero result is not an error");
    // SetTerminateResult recorded
    diag_break_report(b, sizeof b, &full, 0, 0x7300000000ull, 4, 0x7100001010ull, 0xcc74);
    HAS(b, "SetTerminateResult(0xcc74");
    // an assert with a different info size: no layout invented
    diag_break_report(b, sizeof b, &full, 1, 0x7300000000ull, 0x30, 0x7100001010ull, 0xFFFFFFFFu);
    HAS(b, "= Assert"); HAS(b, "no known layout"); HAS(b, "failed check is not identified"); LACKS(b, "failed result");
    // info unreadable / null / no memory access at all
    diag_break_report(b, sizeof b, &full, 0, 0x7399999999ull, 4, 0x7100001010ull, 0xFFFFFFFFu);
    HAS(b, "could not be read"); HAS(b, "not identified");
    diag_break_report(b, sizeof b, &full, 0, 0, 4, 0x7100001010ull, 0xFFFFFFFFu);
    HAS(b, "no info block");
    diag_break_report(b, sizeof b, &bare, 7, 0x7300000000ull, 4, 0x7100001010ull, 0xFFFFFFFFu);
    HAS(b, "= CppException"); HAS(b, "could not be read"); HAS(b, "outside every module");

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
    diag_hle_line(b, sizeof b, "IApplicationFunctions", 22, DIAG_HLE_IGNORED, 7, 1);
    HAS(b, "IApplicationFunctions cmd 22 (SetTerminateResult) ignored on purpose, answered ok"); HAS(b, "tid 7");
    LACKS(b, "unhandled"); LACKS(b, "so far");
    diag_hle_line(b, sizeof b, "ISelfController", 77, DIAG_HLE_UNHANDLED, 3, 10);
    HAS(b, "ISelfController cmd 77 (unhandled, ok)");  // (the old line's text is still there for scripts)
    HAS(b, "10 times so far");
    diag_hle_line(b, sizeof b, "IWindowController", 5, DIAG_HLE_FAILED, 3, 1);
    HAS(b, "failed"); LACKS(b, "answered ok");

    // ---- rate limit: 1st, 10th, 100th, 1000th; separate commands and interfaces count separately
    diag_hle_reset();
    uint32_t cnt = 0;
    int logged = 0;
    for (int i = 1; i <= 2000; i++) {
        bool l = diag_hle_note("IApplicationFunctions", 22, &cnt);
        logged += l;
        CHECK(cnt == (uint32_t)i, "count %u at %d", cnt, i);
        CHECK(l == (i == 1 || i == 10 || i == 100 || i == 1000), "logged at %d: %d", i, l);
    }
    CHECK(logged == 4, "4 lines for 2000 calls, got %d", logged);
    CHECK(diag_hle_note("IApplicationFunctions", 23, &cnt) && cnt == 1, "another command starts again");
    CHECK(diag_hle_note("ISelfController", 22, &cnt) && cnt == 1, "another interface starts again");
    // a full table stays quiet instead of overflowing
    diag_hle_reset();
    char name[16];
    for (uint32_t i = 0; i < 200; i++) { snprintf(name, sizeof name, "I%u", i); diag_hle_note(name, 1, &cnt); }
    CHECK(!diag_hle_note("Inew", 1, &cnt), "table full: not logged");

    if (fails) { printf("%d failures\n", fails); return 1; }
    printf("diag: ok\n");
    return 0;
}
