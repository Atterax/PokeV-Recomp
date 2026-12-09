// Crash and service diagnostics (runtime/diag.h): formatting only.
#include "diag.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

// snprintf appender: never overruns, keeps the text so far when the buffer is full
typedef struct { char *p; size_t n, len; } Out;
static void put(Out *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(Out *o, const char *fmt, ...) {
    if (o->len + 1 >= o->n) return;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int w = vsnprintf(o->p + o->len, o->n - o->len, fmt, ap);
    __builtin_va_end(ap);
    if (w < 0) return;
    o->len = (size_t)w >= o->n - o->len ? o->n - 1 : o->len + (size_t)w;
}
#define OUT_INIT(buf, size) Out o = {(buf), (size), 0}; if ((size)) (buf)[0] = 0

// ---- guest window

bool diag_range_ok(const DiagWindow *w, uint64_t addr, uint64_t len, uint64_t align) {
    if (!w || w->hi <= w->lo) return false;
    if (align > 1 && (addr & (align - 1))) return false;
    if (addr < w->lo || addr >= w->hi) return false;
    // (subtraction only: hi - addr is positive here, so nothing wraps; addr + len could)
    return len <= w->hi - addr;
}

bool diag_window_read64(const DiagWindow *w, uint64_t addr, uint64_t *out) {
    if (!diag_range_ok(w, addr, sizeof *out, sizeof *out)) return false;
    memcpy(out, (const void *)(uintptr_t)addr, sizeof *out);
    return true;
}

bool diag_window_read32(const DiagWindow *w, uint64_t addr, uint32_t *out) {
    if (!diag_range_ok(w, addr, sizeof *out, sizeof *out)) return false;
    memcpy(out, (const void *)(uintptr_t)addr, sizeof *out);
    return true;
}

// ---- host backtrace frames

DiagFrameKind diag_frame_kind(uint64_t image_base, uint64_t game_base, bool has_symbol) {
    if (image_base && game_base && image_base == game_base) return DIAG_FRAME_GAME;
    return has_symbol ? DIAG_FRAME_HOST_SYMBOL : DIAG_FRAME_HOST;
}

// ---- results

// Names are added only for results with a source; every other result stays numeric. Sources:
//  - 0: NOT from an external source (the switchbrew page has no row saying 0 is success). It is the runtime's own
//    convention: R_OK is 0 (runtime/kernel.c: #define R_OK 0), the value every SVC here returns on success. Shown as
//    "success" for that reason only.
//  - 0xE401 InvalidHandle (module 1, desc 114) and 0xEA01 TimedOut (module 1, desc 117): switchbrew.org/wiki/Error_codes
//    (Result Errors table, revision oldid=14808, read 2026-12-07).
// (Not listed: 0xCC01 is desc 102, "InvalidAddress" on that page - not "InvalidState", which an earlier version of this
// table had; the other names it had did not match the page and were removed.)
static const struct { uint32_t rc; const char *name; } k_results[] = {
    {0x0, "success"},
    {0xE401, "InvalidHandle"},
    {0xEA01, "TimedOut"},
};

// The modules' names as that page's Modules table gives them (module 1 is "Svc": the kernel's SVC results).
static const char *module_name(uint32_t module) {
    switch (module) {
    case 1: return "Svc";
    case 2: return "Fs";
    default: return NULL;
    }
}

void diag_result_str(char *out, size_t n, uint32_t rc) {
    OUT_INIT(out, n);
    uint32_t module = rc & 0x1FF, desc = (rc >> 9) & 0x1FFF;
    put(&o, "0x%x (2%03u-%04u, module %u desc %u", rc, module, desc, module, desc);
    const char *mn = module_name(module);
    if (mn) put(&o, " %s", mn);
    put(&o, ")");
    for (unsigned i = 0; i < sizeof k_results / sizeof *k_results; i++)
        if (k_results[i].rc == rc) { put(&o, " = %s", k_results[i].name); break; }
}

// ---- svcBreak

const char *diag_break_kind(uint64_t reason) {
    static char unknown[24];
    switch (reason & 0xFF) {
    case 0: return "Panic";
    case 1: return "Assert";
    case 2: return "User";
    case 3: return "PreLoadDll";
    case 4: return "PostLoadDll";
    case 5: return "PreUnloadDll";
    case 6: return "PostUnloadDll";
    case 7: return "CppException";
    default: snprintf(unknown, sizeof unknown, "unknown(%u)", (unsigned)(reason & 0xFF)); return unknown;
    }
}

void diag_addr_str(char *out, size_t n, const DiagEnv *env, uint64_t addr) {
    OUT_INIT(out, n);
    const char *mod = NULL;
    uint64_t moff = 0, soff = 0;
    bool in_mod = env && env->module && env->module(env->ctx, addr, &mod, &moff);
    const char *sym = env && env->symbol ? env->symbol(env->ctx, addr, &soff) : NULL;
    if (in_mod) put(&o, "%s+0x%" PRIx64, mod, moff);
    else put(&o, "0x%" PRIx64 " (outside every module)", addr);
    if (in_mod && sym) put(&o, " (%s+0x%" PRIx64 ")", sym, soff);
}

void diag_break_report(char *out, size_t n, const DiagEnv *env, uint64_t reason, uint64_t info, uint64_t size,
                       uint64_t pc, uint32_t terminate, const char *script) {
    OUT_INIT(out, n);
    char a[160], r[160];
    diag_addr_str(a, sizeof a, env, pc);
    put(&o, "[break] svcBreak reason 0x%" PRIx64 " = %s, info 0x%" PRIx64 " size 0x%" PRIx64 ", at %s\n", reason,
        diag_break_kind(reason), info, size, a);
    if (size == 4 && info) {  // an abort: nn::diag::AbortImpl's info block is the failed Result
        uint32_t rc;
        if (env && env->read32 && env->read32(env->ctx, info, &rc)) {
            diag_result_str(r, sizeof r, rc);
            put(&o, "[break] the info block reads as result %s\n", r);
            if (!rc) put(&o, "[break] 0 is Success; the info block may not contain a Result for this break.\n");
        } else {
            put(&o, "[break] the info block at 0x%" PRIx64 " could not be read\n", info);
        }
    } else if (size == 4) {
        put(&o, "[break] no info block (info is 0)\n");
    } else {
        put(&o, "[break] the info block (size 0x%" PRIx64 ") has no known layout: not decoded\n", size);
    }
    if (terminate != 0xFFFFFFFFu) {
        diag_result_str(r, sizeof r, terminate);
        put(&o, "[break] the game last called IApplicationFunctions::SetTerminateResult(%s)\n", r);
    }
    // (a result says what failed, not which check of the game raised it: that is the guest pc / call chain's job -
    // except for a script's own assertion, whose message kernel.c finds: then that line says it)
    if (script && *script) put(&o, "%s", script);
    else put(&o, "[break] the failed check is not identified: the runtime does not see the game's assertion text; "
                 "locate it from the guest addresses\n");
}

void diag_script_assert_str(char *out, size_t n, int kind, const char *text, bool cut, uint64_t hash, uint64_t addr) {
    OUT_INIT(out, n);
    put(&o, "[break] script assertion (a Lua function called Abort; arg 1 was true): ");
    switch (kind) {
    case DIAG_SCRIPT_TEXT:
        put(&o, "message \"");
        for (const char *q = text; q && *q; q++) put(&o, "%c", (unsigned char)*q < 0x20 || (unsigned char)*q >= 0x7f ? '?' : *q);
        put(&o, "%s\", message hash %016" PRIx64 ", message at 0x%" PRIx64 "\n", cut ? "..." : "", hash, addr);
        break;
    case DIAG_SCRIPT_NOPTR: put(&o, "no message (NULL pointer), message hash %016" PRIx64 "\n", hash); break;
    case DIAG_SCRIPT_BADPTR:
        put(&o, "message pointer 0x%" PRIx64 " is not readable, message hash %016" PRIx64 "\n", addr, hash); break;
    default: put(&o, "the Lua function's frame (0x%" PRIx64 ") is not readable\n", addr); break;
    }
}

void diag_guest_frames(char *out, size_t n, const DiagEnv *env, uint64_t pc, uint64_t lr, uint64_t fp, int max_frames) {
    OUT_INIT(out, n);
    char a[160];
    int i = 0;
    if (pc) { diag_addr_str(a, sizeof a, env, pc); put(&o, "  guest pc  %s\n", a); }
    if (lr) { diag_addr_str(a, sizeof a, env, lr); put(&o, "  guest lr  %s\n", a); }
    const char *why = NULL;
    uint64_t prev = 0;
    for (; i < max_frames; i++) {
        uint64_t next, ret;
        if (!fp || (fp & 7)) { why = fp ? "frame pointer is misaligned" : NULL; break; }
        if (fp <= prev) { why = "frame pointer does not climb"; break; }
        if (!env || !env->read64 || !env->read64(env->ctx, fp, &next) || !env->read64(env->ctx, fp + 8, &ret)) {
            why = "stack memory not readable"; break;
        }
        if (!ret) break;
        diag_addr_str(a, sizeof a, env, ret);
        put(&o, "  guest #%d  %s\n", i, a);
        prev = fp;
        fp = next;
    }
    if (why) put(&o, "  (guest stack walk stopped: %s)\n", why);
    else if (i == max_frames) put(&o, "  (guest stack walk stopped at %d frames)\n", max_frames);
    if (!i && !why) put(&o, "  (no guest frames: frame pointer chain is empty)\n");
}

void diag_regs_str(char *out, size_t n, const uint64_t x[32], uint64_t sp, uint64_t pc) {
    OUT_INIT(out, n);
    put(&o, "guest: sp=%" PRIx64 " lr=%" PRIx64, sp, x[30]);  // (the line's old form; pc only when it is known)
    if (pc) put(&o, " pc=%" PRIx64, pc);
    put(&o, "\n");
    for (int i = 0; i < 31; i += 4) {
        for (int j = i; j < i + 4 && j < 31; j++) put(&o, " x%-2d %016" PRIx64, j, x[j]);
        put(&o, "\n");
    }
    put(&o, "  (as in the Cpu struct: x19-x28 can be stale inside a recompiled function, which keeps them in locals;\n"
            "   x29/x30 are not promoted, but are as last stored)\n");
}

void diag_thread_str(char *out, size_t n, const DiagEnv *env, uint64_t id, uint32_t handle, uint64_t entry,
                     const char *last_svc, uint32_t last_cmd) {
    OUT_INIT(out, n);
    if (!id && !handle) { put(&o, "no guest thread (host thread)"); return; }
    char a[160];
    put(&o, "thread id %" PRIu64 " handle 0x%x", id, handle);
    if (entry) { diag_addr_str(a, sizeof a, env, entry); put(&o, " entry %s", a); }
    else put(&o, " entry unknown");
    put(&o, " (name not tracked)");
    if (last_svc && *last_svc) put(&o, ", last IPC %s cmd %u", last_svc, last_cmd);
    else put(&o, ", no IPC yet");
}

// ---- unhandled service commands

// Names are the public ones (switchbrew / libnx). Only commands that were checked are listed.
static const struct { const char *iface; uint32_t cmd; const char *name; DiagHleKind kind; } k_am[] = {
    {"IApplicationFunctions", 22, "SetTerminateResult", DIAG_HLE_IGNORED},
    {"IApplicationFunctions", 66, "InitializeGamePlayRecording", DIAG_HLE_IGNORED},
    {"IApplicationFunctions", 67, "SetGamePlayRecordingState", DIAG_HLE_IGNORED},
    {"IApplicationFunctions", 90, "EnableApplicationCrashReport", DIAG_HLE_IGNORED},
};

const char *diag_am_cmd_name(const char *iface, uint32_t cmd) {
    for (unsigned i = 0; i < sizeof k_am / sizeof *k_am; i++)
        if (k_am[i].cmd == cmd && !strcmp(k_am[i].iface, iface)) return k_am[i].name;
    return NULL;
}

DiagHleKind diag_am_cmd_kind(const char *iface, uint32_t cmd) {
    for (unsigned i = 0; i < sizeof k_am / sizeof *k_am; i++)
        if (k_am[i].cmd == cmd && !strcmp(k_am[i].iface, iface)) return k_am[i].kind;
    return DIAG_HLE_UNHANDLED;
}

// (Slot DIAG_HLE_SEEN - 1 is the shared overflow slot: every command past the table counts there.)
static struct { char iface[32]; uint32_t cmd, count; } g_seen[DIAG_HLE_SEEN];
static int g_nseen;  // real entries, at most DIAG_HLE_SEEN - 1
static pthread_mutex_t g_seen_lock = PTHREAD_MUTEX_INITIALIZER;  // (its own: never the kernel's lock)

bool diag_hle_note(const char *iface, uint32_t cmd, uint32_t *count, bool *shared) {
    bool is_shared = false;
    pthread_mutex_lock(&g_seen_lock);
    int i = 0;
    for (; i < g_nseen; i++)
        if (g_seen[i].cmd == cmd && !strncmp(g_seen[i].iface, iface, sizeof g_seen[i].iface - 1)) break;
    if (i == g_nseen) {
        if (g_nseen < DIAG_HLE_SEEN - 1) {
            snprintf(g_seen[i].iface, sizeof g_seen[i].iface, "%s", iface);
            g_seen[i].cmd = cmd;
            g_nseen++;
        } else {
            i = DIAG_HLE_SEEN - 1;
            is_shared = true;
        }
    }
    uint32_t c = g_seen[i].count;
    if (c != UINT32_MAX) g_seen[i].count = ++c;  // (stops: a wrapped count would log "the first one" again)
    pthread_mutex_unlock(&g_seen_lock);
    if (count) *count = c;
    if (shared) *shared = is_shared;
    return c == 1 || c == 10 || c == 100 || c == 1000;
}

void diag_hle_reset(void) {
    pthread_mutex_lock(&g_seen_lock);
    memset(g_seen, 0, sizeof g_seen);
    g_nseen = 0;
    pthread_mutex_unlock(&g_seen_lock);
}

void diag_hle_line(char *out, size_t n, const char *iface, uint32_t cmd, DiagHleKind kind, uint64_t tid, uint32_t count,
                   bool shared) {
    OUT_INIT(out, n);
    const char *name = diag_am_cmd_name(iface, cmd);
    put(&o, "%s cmd %u", iface, cmd);
    if (name) put(&o, " (%s)", name);
    switch (kind) {
    case DIAG_HLE_IGNORED: put(&o, " ignored on purpose, answered ok"); break;
    case DIAG_HLE_UNHANDLED: put(&o, " (unhandled, ok): no handler, answered ok"); break;
    case DIAG_HLE_FAILED: put(&o, " failed: answered with an error"); break;
    }
    put(&o, ", tid %" PRIu64, tid);
    if (count > 1) put(&o, ", %u times so far", count);
    if (shared) put(&o, " (the count is shared with every other command past the table's %d)", DIAG_HLE_SEEN - 1);
}
