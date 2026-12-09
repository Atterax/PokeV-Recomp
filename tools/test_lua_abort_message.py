#!/usr/bin/env python3
"""Script-assertion diagnostics of an svcBreak (issue #108): runtime/kernel.c guest_peek(), lua_abort_message(), the frame
walk in svc_impl's Break case (which hands the line to runtime/diag.c's report), and runtime/crash_explain.c's explanation.

Each part cuts the production text out of the source (nothing is re-implemented here; the platform's own
plat_self_read, runtime/platform/linux.c, is cut out as well) and runs it in a small C program against real memory: a
mapping at the guest window's address, its last page protected, everything else unmapped. Parts report PASS, SKIPPED
(this platform lacks what they need: a fixed-address mmap, process_vm_readv, a clang) or FAIL; a skip never fails the run,
and the last line says which it was. Exit status: 0 unless a part failed."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
KERNEL = (ROOT / "runtime" / "kernel.c").read_text(encoding="utf-8")
LINUX_C = (ROOT / "runtime" / "platform" / "linux.c").read_text(encoding="utf-8")


class Skip(Exception):
    pass


def cut(pattern, what, src=KERNEL):
    m = re.search(pattern, src, re.S)
    if not m:
        raise RuntimeError(f"{what} not found in runtime/kernel.c (the test cuts it out; update the pattern)")
    return m.group(0)


def compilers(need_clang):
    """The C compiler command: clang or zig cc (cpu.h needs clang's builtins) / any of gcc, cc for the others."""
    zig = ROOT / "build" / "zig" / ("zig.exe" if os.name == "nt" else "zig")
    found = []
    if os.environ.get("CC"):  # (CC="/path/to/zig cc": a compiler of the caller's choice, tried first)
        found.append(shlex.split(os.environ["CC"]))
    for name in (("clang",) if need_clang else ("clang", "gcc", "cc")):
        if shutil.which(name):
            found.append([name])
    if zig.exists():
        found.append([str(zig), "cc"])
    if not found:
        raise Skip("no C compiler found" + (" (needs clang or zig cc)" if need_clang else ""))
    return found[0]


PRELUDE = r'''
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/uio.h>
#include <sys/mman.h>
#include "diag.h"
#ifdef MAP_FIXED_NOREPLACE
# define HAVE_FIXED_MMAP 1
#endif
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define GUEST_LO 0x7000000000ull
#define GUEST_HI 0x8000000000ull
static char logbuf[4096];
static void logf_(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    size_t n = strlen(logbuf);
    vsnprintf(logbuf + n, sizeof logbuf - n, fmt, ap);
    va_end(ap);
}
#define LOG(...) logf_(__VA_ARGS__)
typedef struct Module { uint64_t base, text_off, text_size; } Module;
static Module g_modules[4];
static int g_nmodules = 1, g_game_is_la = 0;
@@SELFREAD@@
@@PEEK@@
'''

# the fake guest for every part: one mapping at the guest window's address, readable except its last page
GUEST = r'''
#define MAP_BASE 0x7000000000ull
#define MAP_SIZE 0x100000ull
#define HOLE (MAP_BASE + MAP_SIZE - 0x1000)   // the last page: mapped but PROT_NONE; past MAP_BASE + MAP_SIZE nothing is mapped
#define TEXT 0x1000ull                // main's text: offset 0x1000, 0x1000 long (the "code" with the call patterns)
#define RET  (MAP_BASE + TEXT + 0x20)
#define RET2 (MAP_BASE + TEXT + 0x80)
#define W64(a, v) (*(uint64_t *)(uintptr_t)(a) = (v))
static int have_edges;  // (pages mapped just below and just above the window)
static void guest_init(void) {
#ifdef HAVE_FIXED_MMAP
    void *m = mmap((void *)(uintptr_t)MAP_BASE, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (m != (void *)(uintptr_t)MAP_BASE) { puts("SKIPPED: cannot map the guest address"); exit(77); }
    if (mprotect((void *)(uintptr_t)HOLE, 0x1000, PROT_NONE)) { puts("SKIPPED: cannot protect a page"); exit(77); }
    g_modules[0].base = MAP_BASE; g_modules[0].text_off = TEXT; g_modules[0].text_size = 0x1000;
    // readable pages just outside the window: a read there must be refused by the window check, not by luck
    void *lo = mmap((void *)(uintptr_t)(GUEST_LO - 0x1000), 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    void *hi = mmap((void *)(uintptr_t)GUEST_HI, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    have_edges = lo == (void *)(uintptr_t)(GUEST_LO - 0x1000) && hi == (void *)(uintptr_t)GUEST_HI;
    uint64_t probe = 0;
    if (!plat_self_read(MAP_BASE + 0x100, &probe, 8, NULL)) { puts("SKIPPED: process_vm_readv is not permitted here"); exit(77); }
#else
    puts("SKIPPED: no fixed-address mmap on this platform"); exit(77);
#endif
}
static void pattern_at(uint64_t ret) {  // cmp w19,#0 ; cset w0,ne ; mov x1,sp ; bl
    static const uint32_t pat[4] = {0x7100027f, 0x1a9f07e0, 0x910003e1, 0x94000000};
    memcpy((void *)(uintptr_t)(ret - 16), pat, sizeof pat);
}
'''


HARNESS = r'''
// the dialog's short form of a result, as svc_impl gives it to rt_crash_script_assertion; the report line goes to logbuf
static void render(const ScriptAssert *sa, char *out, size_t n) {
    char line[512];
    diag_script_assert_str(line, sizeof line, sa->kind, sa->text, sa->cut, sa->hash, sa->addr);
    logf_("%s", line);
    snprintf(out, n, "%s", sa->kind == DIAG_SCRIPT_TEXT ? (sa->text[0] ? sa->text : "(empty message)") :
                           sa->kind == DIAG_SCRIPT_NOFRAME ? "(frame unreadable)" : "(no message)");
}
static void lam(uint64_t ret, uint64_t lfp, char *out, size_t n) {
    ScriptAssert sa;
    out[0] = 0;
    if (lua_abort_message(ret, lfp, &sa)) render(&sa, out, n);
}
'''

PEEK_MAIN = r'''
int main(void) {
    guest_init();
    char buf[64] = "";
    size_t got = 99;
    memset((void *)(uintptr_t)(MAP_BASE + 0x2000), 'a', 64);
    CHECK(guest_peek(MAP_BASE, buf, 16, &got) && got == 16);
    CHECK(guest_peek(MAP_BASE + 0x2000, buf, 64, &got) && got == 64 && buf[0] == 'a' && buf[63] == 'a');
    CHECK(guest_peek(HOLE - 16, buf, 16, &got) && got == 16);            // up to the last readable byte
    CHECK(guest_peek(HOLE - 1, buf, 1, &got) && got == 1);
    CHECK(!guest_peek(HOLE - 15, buf, 16, &got) && got == 15);           // one byte into the protected page: partial, refused
    CHECK(!guest_peek(HOLE - 8, buf, 16, &got) && got == 8);
    CHECK(!guest_peek(HOLE, buf, 1, &got) && got == 0);                  // the protected page
    CHECK(!guest_peek(MAP_BASE + MAP_SIZE, buf, 1, &got) && got == 0);   // nothing mapped
    CHECK(!guest_peek(0x7100000000ull, buf, 8, &got) && got == 0);       // inside the window, mapped by nothing
    CHECK(!guest_peek(MAP_BASE - 1, buf, 1, NULL));                      // just before the mapping
    CHECK(!guest_peek(GUEST_LO - 1, buf, 1, &got) && got == 0);          // outside the window: never read at all
    CHECK(!guest_peek(0, buf, 1, NULL) && !guest_peek(8, buf, 8, NULL));
    CHECK(!guest_peek(GUEST_HI, buf, 1, NULL) && !guest_peek(GUEST_HI - 1, buf, 2, NULL));
    if (have_edges) {  // (readable memory right outside the window: still refused)
        CHECK(!guest_peek(GUEST_LO - 8, buf, 8, &got) && got == 0);
        CHECK(!guest_peek(GUEST_HI, buf, 8, &got) && got == 0);
        CHECK(!guest_peek(GUEST_HI - 8, buf, 16, NULL));
    }
    CHECK(!guest_peek(~0ull, buf, 1, &got) && got == 0);                 // UINT64_MAX: a + n wrapped to 0
    CHECK(!guest_peek(~0ull, buf, 0, NULL));
    CHECK(!guest_peek(~0ull - 15, buf, 16, NULL) && !guest_peek(~0ull - 1, buf, 2, NULL));
    CHECK(!guest_peek(MAP_BASE, buf, ~0ull, NULL));                      // a huge length
    CHECK(!guest_peek(GUEST_LO + 0x100, buf, ~0ull - 0x100, NULL));
    CHECK(!guest_peek(0x8000000000000000ull, buf, 1, NULL));
    CHECK(guest_peek(MAP_BASE, buf, 0, &got) && got == 0);               // zero length inside the window: nothing to read
    // every offset and length around the edges, against what the mapping is: [MAP_BASE, HOLE) readable
    int bad = 0;
    uint64_t base[] = {MAP_BASE - 20, MAP_BASE, HOLE - 40, MAP_BASE + MAP_SIZE - 20, GUEST_LO - 20, GUEST_HI - 20};
    for (unsigned i = 0; i < sizeof base / sizeof *base; i++)
        for (int d = 0; d < 40; d++)
            for (size_t n = 1; n <= 40; n++) {
                uint64_t a = base[i] + (uint64_t)d;
                bool want = a >= MAP_BASE && a + n <= HOLE;
                char tmp[64];
                if (guest_peek(a, tmp, n, NULL) != want) { printf("differs: %llx + %zu\n", (unsigned long long)a, n); bad++; }
            }
    CHECK(bad == 0);
    puts("OK");
    return 0;
}
'''

HELPER_MAIN = r'''
#define LFP (MAP_BASE + 0x9000)    // the Lua function's x29: its info lies at LFP - 0x20 (what [fp] of the helper's record holds)
static char *str;
static void setup(uint64_t msg, uint64_t hash) {
    pattern_at(RET);
    W64(LFP - 0x20, hash); W64(LFP - 0x18, msg);
}
static void runf(const char *want, uint64_t ret, uint64_t lfp) {
    char out[200] = "";
    lam(ret, lfp, out, sizeof out);
    if (strcmp(out, want)) { printf("FAIL: got \"%s\", wanted \"%s\"\n", out, want); exit(1); }
}
static void run(const char *want, uint64_t ret) { runf(want, ret, LFP); }
int main(void) {
    guest_init();
    str = (char *)(uintptr_t)(MAP_BASE + 0xA000);
    strcpy(str, "Nemona script check");  setup((uint64_t)(uintptr_t)str, 0x1234);
    run("Nemona script check", RET);
    CHECK(strstr(logbuf, "message \"Nemona script check\", message hash 0000000000001234") != NULL);
    str[0] = 0;  setup((uint64_t)(uintptr_t)str, 1);  run("(empty message)", RET);
    setup(0, 2);  run("(no message)", RET);                       // NULL
    CHECK(strstr(logbuf, "no message (NULL pointer)") != NULL);
    setup(0x7100000000ull, 3);  run("(no message)", RET);         // inside the guest window, mapped by nothing
    CHECK(strstr(logbuf, "is not readable") != NULL);
    setup(~0ull, 4);  run("(no message)", RET);                   // UINT64_MAX
    setup(~0ull - 3, 5);  run("(no message)", RET);
    setup(MAP_BASE - 1, 6);  run("(no message)", RET);            // just before the mapping
    setup(HOLE, 7);  run("(no message)", RET);                    // the protected page
    setup(MAP_BASE + MAP_SIZE, 8);  run("(no message)", RET);     // nothing mapped past it
    setup(GUEST_HI - 1, 9);  run("(no message)", RET);            // the last byte of the window
    setup(GUEST_LO - 1, 10);  run("(no message)", RET);           // outside the window: host memory is never read for a message
    if (have_edges) { setup(GUEST_HI, 10); run("(no message)", RET); setup(GUEST_LO - 8, 10); run("(no message)", RET); }
    setup(HOLE - 4, 11);                                          // a string running into the protected page: what was read
    memcpy((void *)(uintptr_t)(HOLE - 4), "abcd", 4);  run("abcd", RET);
    setup(MAP_BASE + 0x4000 - 3, 12);                             // a string across two pages: read whole
    memcpy((void *)(uintptr_t)(MAP_BASE + 0x4000 - 3), "xy\0", 3); *(char *)(uintptr_t)(MAP_BASE + 0x4000) = 0;
    run("xy", RET);
    memset(str, 'x', 400); str[400] = 0;  setup((uint64_t)(uintptr_t)str, 13);
    { char out[200] = ""; lam(RET, LFP, out, sizeof out); CHECK(strlen(out) == 159); }  // cut
    CHECK(strstr(logbuf, "...\"") != NULL);
    strcpy(str, "a\x01\n%s%nz");  setup((uint64_t)(uintptr_t)str, 14);  run("a??%s%nz", RET);  // control characters
    strcpy(str, "x");  setup((uint64_t)(uintptr_t)str, 15);
    runf("(frame unreadable)", RET, 0x7100000000ull);   // the Lua function's frame: unmapped
    runf("(frame unreadable)", RET, 0);                 // NULL
    runf("(frame unreadable)", RET, ~0ull);             // UINT64_MAX
    runf("(frame unreadable)", RET, LFP + 4);           // misaligned
    runf("(frame unreadable)", RET, GUEST_LO + 0x10);   // too close to the start of the window for its info
    runf("(frame unreadable)", RET, HOLE + 0x20);       // its info in the protected page
    runf("(frame unreadable)", RET, MAP_BASE + 0x10);   // its info starts before the mapping
    setup((uint64_t)(uintptr_t)str, 16);
    memset((void *)(uintptr_t)(RET - 16), 0, 16);  run("", RET);  // no call pattern before the return address
    pattern_at(RET); *(uint32_t *)(uintptr_t)(RET - 8) ^= 1;  run("", RET);   // one instruction off
    pattern_at(RET);
    {   // a real call pattern, but not at an address of main's text (below it, after it, not word-aligned): no message
        uint64_t outside[] = {MAP_BASE + 0x7020, MAP_BASE + TEXT + 0x1000, MAP_BASE + TEXT + 0x1004, MAP_BASE + TEXT - 4,
                              MAP_BASE + TEXT + 8, MAP_BASE + TEXT + 0x29 /* misaligned */};
        for (unsigned i = 0; i < sizeof outside / sizeof *outside; i++) { pattern_at(outside[i]); run("", outside[i]); }
    }
    run("", 0);
    g_modules[0].base = 0;  run("", RET);  g_modules[0].base = MAP_BASE;  // (modules not loaded)
    g_nmodules = 0;  run("", RET);  g_nmodules = 1;
    g_game_is_la = 1;  run("", RET);                               // Link's Awakening: off
    puts("OK");
    return 0;
}
'''

WALK_MAIN = r'''
#define F   (MAP_BASE + 0x20000)   // frame records, 0x40 apart: [0] the caller's fp, [8] the return address
#define LFP (MAP_BASE + 0x9000)    // a Lua function's x29 (info at LFP - 0x20)
#define LFP2 (MAP_BASE + 0xB000)
static char *msg1, *msg2;
static void chain(int n) {  // n frames, no call pattern in any return address
    for (int i = 0; i < 24; i++) { W64(F + 0x40 * i, i + 1 < n ? F + 0x40 * (i + 1) : 0); W64(F + 0x40 * i + 8, MAP_BASE + TEXT + 0x100); }
}
static void info(uint64_t lfp, const char *m) { W64(lfp - 0x20, 0x77); W64(lfp - 0x18, (uint64_t)(uintptr_t)m); }
static int nframes;  // frame records the production loop visited (it calls lua_abort_message once per record)
static bool counted(uint64_t ret, uint64_t lfp, ScriptAssert *sa) { nframes++; return lua_abort_message(ret, lfp, sa); }
#define lua_abort_message counted
static void walk(uint64_t fp0, char *res) {
    nframes = 0;
    struct { uint64_t x[32]; } cs = {{0}}, *c = &cs;
    c->x[29] = fp0;
@@WALK@@
    res[0] = 0;
    if (sline[0]) render(&sa, res, 200);
}
static void expect(uint64_t fp0, const char *want) {
    char res[200];
    walk(fp0, res);
    if (strcmp(res, want)) { printf("FAIL: walk got \"%s\", wanted \"%s\"\n", res, want); exit(1); }
}
int main(void) {
    guest_init();
    msg1 = (char *)(uintptr_t)(MAP_BASE + 0xA000); strcpy(msg1, "first");
    msg2 = (char *)(uintptr_t)(MAP_BASE + 0xA100); strcpy(msg2, "second");
    pattern_at(RET); pattern_at(RET2);
    logbuf[0] = 0; chain(8);  expect(F, "");                         // no Lua assertion in the chain: every frame logged
    chain(8);  W64(F + 0x40 * 3 + 8, RET); W64(F + 0x40 * 3, LFP);  // the helper's record at #3: [fp] = the Lua x29
    info(LFP, msg1);
    expect(F, "first");
    // two candidates, both on the chain (a Lua function's own x29 is the next record): the first on the stack wins, the walk stops there
    chain(8);  W64(F + 0x40 * 2 + 8, RET);  W64(F + 0x40 * 2, F + 0x40 * 3);  info(F + 0x40 * 3, msg1);
    W64(F + 0x40 * 5 + 8, RET2); W64(F + 0x40 * 5, F + 0x40 * 6); info(F + 0x40 * 6, msg2);
    expect(F, "first");  CHECK(nframes == 3);
    chain(8);  W64(F + 0x40 * 2 + 8, RET);  W64(F + 0x40 * 2, 0x7100000000ull);              // a bad first candidate
    W64(F + 0x40 * 5 + 8, RET2); W64(F + 0x40 * 5, F + 0x40 * 6); info(F + 0x40 * 6, msg2); // ends the search with its note
    expect(F, "(frame unreadable)");
    // corrupted chains: the walk stops, never reads past what is readable
    chain(8);  W64(F + 0x40 * 1, 0x1234);  W64(F + 0x40 * 4 + 8, RET); W64(F + 0x40 * 4, LFP); info(LFP, msg1);  expect(F, "");
    logbuf[0] = 0; chain(8);  W64(F + 0x40 * 1, F + 0x40 * 2 + 4);  expect(F, "");  CHECK(nframes == 2);   // misaligned fp: stops
    chain(8);  W64(F + 0x40 * 1, 0x7100000000ull);  expect(F, "");         // in the guest window, mapped by nothing
    chain(8);  W64(F + 0x40 * 1, ~0ull);  expect(F, "");                   // UINT64_MAX
    chain(8);  W64(F + 0x40 * 1, HOLE - 8);  expect(F, "");                // a record that runs into the protected page
    chain(8);  W64(F + 0x40 * 1, HOLE);  expect(F, "");                    // one in it
    chain(8);  W64(F + 0x40 * 1, MAP_BASE + MAP_SIZE);  expect(F, "");     // past the mapping
    chain(8);  W64(F + 0x40 * 1, GUEST_HI);  expect(F, "");                // past the guest window
    chain(8);  W64(F + 0x40 * 1, GUEST_LO - 8);  expect(F, "");            // before it
    logbuf[0] = 0; chain(8);  W64(F + 0x40 * 1, F + 0x40 * 1);  expect(F, "");  CHECK(nframes == 2);  // a cycle (fp does not climb): stops
    expect(0, "");  expect(~0ull, "");  expect(F + 4, "");
    puts("OK");
    return 0;
}
'''

EXPLAIN_MAIN = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
int g_game_is_la = 0;
bool plat_module_name(uint64_t pc, char *out, size_t n) { (void)pc; (void)out; (void)n; return false; }
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) { (void)pc; (void)offset; return NULL; }
// argv: <la 0|1> <script|plain> <text>: the FATAL line, as kernel.c writes it, and the dialog text
int main(int argc, char **argv) {
    if (argc < 4) return 2;
    g_game_is_la = atoi(argv[1]);
    char out[1600];
    if (!strcmp(argv[2], "late")) {  // another thread's fatal line was kept first: the script assertion is not what the dialog explains
        rt_fatal_msg("%s", argv[3]);
        rt_crash_script_assertion("a script message");
    } else if (!strcmp(argv[2], "script")) {
        rt_crash_script_assertion(argv[3]);
        rt_fatal_msg("svcBreak(reason=0, info=1, size=4) at 70083cd970 [script assertion: %s]\n", argv[3]);
    } else {
        rt_fatal_msg("%s", argv[3]);
    }
    rt_crash_explain(out, sizeof out, "log.txt");
    printf("%s", out);
    return 0;
}
'''


def build(cc, source, exe, extra=(), cwd=None, werror=True):
    r = subprocess.run(cc + ["-O1", "-g", "-Wall", "-Wextra"] + (["-Werror"] if werror else []) + ["-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-parameter",
                             "-Wno-sign-compare", "-o", str(exe), str(source), *extra], capture_output=True, text=True, cwd=cwd)
    if r.returncode:
        raise RuntimeError("compile failed:\n" + r.stdout + r.stderr)


def run_c(name, body, tmp, helper=False):
    if not sys.platform.startswith("linux"):
        raise Skip("the production plat_self_read it runs is Linux's (process_vm_readv)")
    selfread = cut(r"bool plat_self_read\(uint64_t a, void \*to, size_t n, size_t \*got\) \{.*?\n\}\n", "plat_self_read", LINUX_C)
    peek = cut(r"static bool guest_peek\(uint64_t a, void \*to, size_t n, size_t \*got\) \{.*?\n\}\n", "guest_peek")
    src = PRELUDE.replace("@@SELFREAD@@", selfread).replace("@@PEEK@@", peek) + GUEST
    if helper:
        src += cut(r"typedef struct \{ int kind; char text\[160\]; bool cut; uint64_t hash, addr; \} ScriptAssert;\n", "ScriptAssert")
        src += cut(r"static bool lua_abort_message\(.*?\n\}\n", "lua_abort_message") + HARNESS
    src += body
    if "@@WALK@@" in src:
        walk = cut(r"            ScriptAssert sa;.*?\n(?=            if \(sline\[0\]\) \{)", "the frame walk in svc_impl")
        src = src.replace("@@WALK@@", walk)
    c, exe = tmp / f"{name}.c", tmp / name
    c.write_text(src, encoding="utf-8")
    build(compilers(False), c, exe, extra=[str(ROOT / "runtime" / "diag.c"), f"-I{ROOT / 'runtime'}", "-pthread"])
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    out = (r.stdout + r.stderr).strip()
    if r.returncode == 77:
        raise Skip(out.replace("SKIPPED: ", ""))
    if r.returncode or not out.endswith("OK"):
        raise RuntimeError(f"exit {r.returncode}\n{out[-1500:]}")


PHRASES = ["doesn't fit its language", "built for another version", "unsupported version of the game",
           "no font for the game's text", "get_terminate", "uncaught C++ exception", "svcBreak", "VK_", "Vulkan",
           "out of memory", "cannot allocate", "alloc failed", "signal 11 accessing 0x10"]


def part_explain(tmp):
    cc = compilers(True)
    exe = tmp / "explain"
    (tmp / "explain.c").write_text(EXPLAIN_MAIN, encoding="utf-8")
    build(cc, tmp / "explain.c", exe, extra=[str(ROOT / "runtime" / "crash_explain.c"), f"-I{ROOT / 'runtime'}",
                                              f"-I{ROOT / 'runtime' / 'nvn'}"], werror=False)

    def explain(*args):
        r = subprocess.run([str(exe), *args], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"explain {args}: exit {r.returncode}\n{r.stderr[-600:]}")
        return r.stdout

    for la in ("0", "1"):
        # a script's message never picks the category: every phrase another explanation looks for, as the message
        for ph in PHRASES + ["x " + ph + " y" for ph in PHRASES[:3]]:
            out = explain(la, "script", ph)
            if "own script checks" not in out or f'"{ph}"' not in out or "log.txt" not in out:
                raise RuntimeError(f'script message "{ph}" (la={la}) -> {out!r}')
        for ph in ("(empty message)", "(no message)", "(frame unreadable)", "100% %s %n", ""):
            out = explain(la, "script", ph)
            if "own script checks" not in out or f'"{ph or "(no message)"}"' not in out:
                raise RuntimeError(f'script message "{ph}" (la={la}) -> {out!r}')
        # a fatal line already kept by another thread wins: no script-assertion dialog for it
        out = explain(la, "late", "unsupported version of the game")
        if "Wrong version of the game" not in out or "script checks" in out:
            raise RuntimeError(f"late script assertion (la={la}) -> {out!r}")
        # the longest message the helper gives (159 characters) is shown whole, and the dialog's own advice is not cut off
        longest = "L" * 159
        out = explain(la, "script", longest)
        if f'"{longest}"' not in out or not out.rstrip().endswith("log.txt") or "is safe." not in out:
            raise RuntimeError(f"longest script message (la={la}) -> {out!r}")
        # the existing explanations stay as they were, from the fatal line alone
        want = {"unsupported version of the game": "Wrong version of the game",
                "doesn't fit its language": "Your game files' text has been changed",
                "built for another version": "built for other game files",
                "no font for the game's text": "No font for the game's text",
                "uncaught C++ exception": "couldn't recover",
                "svcBreak(reason=0, info=1, size=4) at 70083cd970": "stopped at one of its own checks",
                "VK_ERROR_DEVICE_LOST": "Graphics driver error",
                "out of memory": "Out of memory",
                "something else": "stopped because of an error"}
        for line, head in want.items():
            out = explain(la, "plain", line)
            if head not in out or "script checks" in out:
                raise RuntimeError(f'fatal line "{line}" (la={la}) -> {out!r}')


def main():
    results = []
    with tempfile.TemporaryDirectory() as d:
        tmp = Path(d)
        parts = [("guest_peek (production, edges and a protected page)", lambda: run_c("peek", PEEK_MAIN, tmp)),
                 ("lua_abort_message (production, real memory)", lambda: run_c("helper", HELPER_MAIN, tmp, True)),
                 ("svcBreak frame walk (production loop, corrupted chains)", lambda: run_c("walk", WALK_MAIN, tmp, True)),
                 ("crash_explain.c (production, message cannot pick a category)", lambda: part_explain(tmp))]
        for name, fn in parts:
            try:
                fn()
                results.append(("PASS", name, ""))
            except Skip as e:
                results.append(("SKIPPED", name, str(e)))
            except Exception as e:  # noqa: BLE001
                results.append(("FAIL", name, str(e)))
    for status, name, why in results:
        print(f"{status}: {name}" + (f" - {why}" if why else ""))
    failed = [r for r in results if r[0] == "FAIL"]
    skipped = [r for r in results if r[0] == "SKIPPED"]
    if failed:
        print("RESULT: FAIL")
        sys.exit(1)
    if len(skipped) == len(results):
        print("RESULT: SKIPPED (nothing could run on this platform)")
    elif skipped:
        print(f"RESULT: PASS ({len(results) - len(skipped)} parts), {len(skipped)} SKIPPED")
    else:
        print("RESULT: PASS")


if __name__ == "__main__":
    main()
