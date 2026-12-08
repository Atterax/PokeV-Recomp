// Crash and service diagnostics (runtime/diag.h): formatting only.
#include "diag.h"

#include <inttypes.h>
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

// ---- results

// The results this runtime returns itself (runtime/ipc.c, kernel.c) and a few the games are known to check.
static const struct { uint32_t rc; const char *name; } k_results[] = {
    {0x0, "success"},
    {0xE401, "InvalidHandle"},
    {0xEA01, "TimedOut"},
    {0xF001, "Cancelled"},
    {0xE001, "InvalidSize"},
    {0xCE01, "NotFound"},
    {0x6C01, "OutOfResource"},
    {0xCC01, "InvalidState"},
};

static const char *module_name(uint32_t module) {
    switch (module) {
    case 1: return "Kernel";
    case 2: return "FS";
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
                       uint64_t pc, uint32_t terminate) {
    OUT_INIT(out, n);
    char a[160], r[160];
    diag_addr_str(a, sizeof a, env, pc);
    put(&o, "[break] svcBreak reason 0x%" PRIx64 " = %s, info 0x%" PRIx64 " size 0x%" PRIx64 ", at %s\n", reason,
        diag_break_kind(reason), info, size, a);
    if (size == 4 && info) {  // an abort: nn::diag::AbortImpl's info block is the failed Result
        uint32_t rc;
        if (env && env->read32 && env->read32(env->ctx, info, &rc)) {
            diag_result_str(r, sizeof r, rc);
            put(&o, "[break] the info block holds the failed result %s\n", r);
            if (!rc) put(&o, "[break] (a zero result is not an error: the game aborted on a check that is not a Result)\n");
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
    // (a result says what failed, not which check of the game raised it: that is the guest pc / call chain's job)
    put(&o, "[break] the failed check is not identified: the runtime does not see the game's assertion text; "
            "locate it from the guest addresses\n");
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
        for (int j = i; j < i + 4 && j < 31; j++) put(&o, "%s x%-2d %016" PRIx64, j == i ? " " : " ", j, x[j]);
        put(&o, "\n");
    }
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

enum { SEEN_MAX = 64 };
static struct { char iface[32]; uint32_t cmd, count; } g_seen[SEEN_MAX];
static int g_nseen;

bool diag_hle_note(const char *iface, uint32_t cmd, uint32_t *count) {
    int i = 0;
    for (; i < g_nseen; i++)
        if (g_seen[i].cmd == cmd && !strncmp(g_seen[i].iface, iface, sizeof g_seen[i].iface - 1)) break;
    if (i == g_nseen) {
        if (g_nseen == SEEN_MAX) { if (count) *count = 1; return false; }  // (table full: stay quiet)
        snprintf(g_seen[i].iface, sizeof g_seen[i].iface, "%s", iface);
        g_seen[i].cmd = cmd;
        g_nseen++;
    }
    uint32_t c = ++g_seen[i].count;
    if (count) *count = c;
    return c == 1 || c == 10 || c == 100 || c == 1000;
}

void diag_hle_reset(void) { memset(g_seen, 0, sizeof g_seen); g_nseen = 0; }

void diag_hle_line(char *out, size_t n, const char *iface, uint32_t cmd, DiagHleKind kind, uint64_t tid, uint32_t count) {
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
}
