// Crash and service diagnostics: pure formatting, no kernel or platform dependencies (tools/test_diag.c tests it
// with fake memory and symbols). The callers (runtime/kernel.c svcBreak, runtime/dispatch.c rt_fatal_trace,
// runtime/services/am.c) gather the facts and log what these produce. Nothing here runs during normal play except
// diag_hle_note (a small table lookup, once per distinct unhandled command).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// A window of guest addresses [lo, hi): the only place diagnostics read from. Checking an address is pure arithmetic
// that cannot wrap (an address near UINT64_MAX, or a length that runs past hi, is rejected). Being inside the window
// does not make a page readable: the callers read only outside signal handlers, where the platform's own fault
// handling (Windows: lazy commit) applies, and rt_diag_env refuses every read while a fault report is running.
typedef struct DiagWindow { uint64_t lo, hi; } DiagWindow;
bool diag_range_ok(const DiagWindow *w, uint64_t addr, uint64_t len, uint64_t align);  // [addr, addr+len) inside, aligned
bool diag_window_read64(const DiagWindow *w, uint64_t addr, uint64_t *out);  // false: rejected, nothing was dereferenced
bool diag_window_read32(const DiagWindow *w, uint64_t addr, uint32_t *out);

// What the formatter may ask the host. Any member may be NULL: that fact is then reported as unavailable, never guessed.
typedef struct DiagEnv {
    bool (*read64)(void *ctx, uint64_t addr, uint64_t *out);   // guest memory (false: not mapped / not readable)
    bool (*read32)(void *ctx, uint64_t addr, uint32_t *out);
    // The guest module holding addr ("main", "sdk", ...) and addr's offset in it; false outside every module.
    bool (*module)(void *ctx, uint64_t addr, const char **name, uint64_t *offset);
    // The function symbol at or before addr (NULL: none, e.g. a stripped module); offset from its start.
    const char *(*symbol)(void *ctx, uint64_t addr, uint64_t *offset);
    void *ctx;
} DiagEnv;

// "0xcc74 (2116-0102, module 116 desc 102)". The 2XXX-YYYY form is the Switch's error code display (2000 + module,
// description). A name is added only for the few results with a source (runtime/diag.c k_results): every other
// result stays numeric.
void diag_result_str(char *out, size_t n, uint32_t rc);

// The break reason's kind (svcBreak's x0 & 0xFF, bit 31 = notification only): "Panic", "Assert", "User", ...
// Unknown kinds say so with their number.
const char *diag_break_kind(uint64_t reason);

// "main+0x1234 (func+0x10)" / "main+0x1234" (no symbol) / "0x1234 (outside every module)".
// (The function symbol comes from the module's dynamic symbol table only: a function it does not list has none.)
void diag_addr_str(char *out, size_t n, const DiagEnv *env, uint64_t addr);

// The svcBreak report as lines (each ends in \n; the buffer holds all of them): what was asked, what the info block
// says (an abort's failed Result when it can be read), and a note on what could not be determined. `terminate`:
// IApplicationFunctions::SetTerminateResult's last value (0xffffffff: never set).
void diag_break_report(char *out, size_t n, const DiagEnv *env, uint64_t reason, uint64_t info, uint64_t size,
                       uint64_t pc, uint32_t terminate, const char *script);

// A game script's own assertion (Pokémon Scarlet / Violet: a Lua C function called the Abort helper; kernel.c
// lua_abort_message finds it). kind: DIAG_SCRIPT_TEXT (text is the script's message, possibly empty), _NOPTR (the message
// pointer is NULL), _BADPTR (it is not readable), _NOFRAME (the Lua function's frame is not readable). Gives one
// "[break] script assertion ..." line (with its \n) for diag_break_report's `script` (NULL there: no assertion found, the
// "failed check is not identified" note stays). The text is the game's: control characters are shown as '?'.
enum { DIAG_SCRIPT_TEXT = 0, DIAG_SCRIPT_NOPTR, DIAG_SCRIPT_BADPTR, DIAG_SCRIPT_NOFRAME };
void diag_script_assert_str(char *out, size_t n, int kind, const char *text, bool cut, uint64_t hash, uint64_t addr);

// The guest's call chain by frame records ([fp] = caller's fp, [fp + 8] = return address), at most max_frames
// ("  guest #0 main+0x1234 ..." per line). pc and lr come first when non-zero. Stops at an unreadable or
// non-increasing frame; says why when it stops early.
void diag_guest_frames(char *out, size_t n, const DiagEnv *env, uint64_t pc, uint64_t lr, uint64_t fp, int max_frames);

// "guest: sp=.. lr=.. [pc=..]", x0..x30 four per line, then a note: the values are those in the Cpu struct, and
// recompiled functions keep x19..x28 in C locals (tools/regpromote.py), so inside one they can be stale. x29 and x30
// are not promoted: they are as the code last stored them. (pc 0: not known, left out.)
void diag_regs_str(char *out, size_t n, const uint64_t x[32], uint64_t sp, uint64_t pc);

// "thread id 7 handle 0xd001 entry main+0x4d0 (name not tracked), last IPC IApplicationFunctions cmd 22".
// last_svc is the name of the service the thread last sent a request to (kernel_note_ipc).
// Empty strings / zeroes are reported as unknown.
void diag_thread_str(char *out, size_t n, const DiagEnv *env, uint64_t id, uint32_t handle, uint64_t entry,
                     const char *last_svc, uint32_t last_cmd);

// Which image a host backtrace frame is in, so a recompiled guest function (named f_<addr>) is never confused with
// the runtime or a system library. image_base: the base of the image holding the frame's pc (0: unknown, the
// platform's lookup failed); game_base: the base of the image holding the recompiled game code (0: unknown, the
// game library is not loaded yet). An unknown base never matches anything - two zeros are not "the same image".
typedef enum { DIAG_FRAME_GAME, DIAG_FRAME_HOST_SYMBOL, DIAG_FRAME_HOST } DiagFrameKind;
DiagFrameKind diag_frame_kind(uint64_t image_base, uint64_t game_base, bool has_symbol);

// A service command nothing in the runtime implements. IGNORED: on the list of commands known to be harmless to skip
// (telemetry, recording, crash-report switches); UNHANDLED: not on it (answered with success, as before).
// FAILED: the runtime answered with an error result.
typedef enum { DIAG_HLE_IGNORED, DIAG_HLE_UNHANDLED, DIAG_HLE_FAILED } DiagHleKind;

// The command's public name ("SetTerminateResult"), or NULL when it is not known: names are never invented.
const char *diag_am_cmd_name(const char *iface, uint32_t cmd);
DiagHleKind diag_am_cmd_kind(const char *iface, uint32_t cmd);

// Count one occurrence of (iface, cmd). Returns true when it should be logged: the first time, then at the 10th,
// 100th and 1000th (a repeating command must not flood the log); *count is the total so far (it stops at UINT32_MAX).
// Thread-safe (its own mutex: any guest thread may call). The table holds DIAG_HLE_SEEN commands; the ones past it
// share one counter and *shared is set, so a new command is still logged (with a count of the shared total) and
// the table filling up never silences the diagnostics.
enum { DIAG_HLE_SEEN = 64 };
bool diag_hle_note(const char *iface, uint32_t cmd, uint32_t *count, bool *shared);
void diag_hle_reset(void);  // (tests)

// "IApplicationFunctions cmd 22 (SetTerminateResult) ignored: ..., tid 7, 3 times so far" - the line's text, no prefix.
void diag_hle_line(char *out, size_t n, const char *iface, uint32_t cmd, DiagHleKind kind, uint64_t tid, uint32_t count,
                   bool shared);
