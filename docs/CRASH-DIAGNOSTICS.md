# Crash diagnostics: what a log contains and how to read it

Code: `runtime/diag.c` / `diag.h` (formatting only, no kernel or platform calls), fed by `runtime/kernel.c` (svcBreak),
`runtime/dispatch.c` (`rt_fatal_trace`, the guest view `rt_diag_env`), `runtime/services/am.c`, `runtime/ipc.c`.
Tests: `python3 tools/test_diag.py` (any C compiler; `CC=` to choose).

## What a guest `svcBreak` now logs

```
[kernel] abort on result 0x0 (2000-0)            <- unchanged (scripts read it)
[break] svcBreak reason 0x0 = Panic, info 0x... size 0x4, at main+0x1234 (func+0x10)
[break] the info block holds the failed result 0xcc74 (2116-0102, module 116 desc 102)
[break] the game last called IApplicationFunctions::SetTerminateResult(0x...)   <- only if it did
[break] the failed check is not identified: ...
[break] thread id 7 handle 0xd001 entry main+0x4d0 (name not tracked), last IPC IApplicationFunctions cmd 22
  guest pc  main+0x1234 ...
  guest lr  main+0x...
  guest #0  main+0x...      <- frame-pointer chain, up to 24 frames
FATAL: svcBreak(reason=0, info=..., size=4) at 700... <- unchanged (runtime/crash_explain.c matches "svcBreak")
host backtrace (guest functions are f_<addr>): ...
[crash] <thread line>
guest: sp=.. lr=..   then x0..x30
  <guest frames again>
```

Other fatal stops (`no function at`, `brk`, `undefined instruction`, signals) get the thread line, registers and,
except after a fault, the guest call chain. After a fault the walk is skipped on purpose: it reads guest stack memory and
a bad frame pointer would fault again inside the handler.

## Reading it

- **Guest addresses** are shown as `module+offset` (`main`, `sdk`, ...; the offset is into the NSO as loaded at
  its base, so it matches the generator's addresses once the module base is added) plus `(symbol+off)` when a function
  symbol *whose size covers the address* exists. Z-A's `main` is stripped, so usually there is no symbol: the line then
  has only `module+offset`. That is deliberate: the nearest earlier symbol would name the wrong function.
  Look the address up in `generated/` (`f_<addr>`) or in a disassembly.
- **Result codes** print as `0xHEX (2XXX-YYYY, module M desc D)`; a name (`= InvalidHandle`, `Kernel`, `FS`) appears
  only for the few values `runtime/diag.c` lists. No name means unknown, not "nothing".
- **Break reasons** (`x0 & 0xFF`): Panic, Assert, User, PreLoadDll, PostLoadDll, PreUnloadDll, PostUnloadDll,
  CppException. Bit 31 is a notification (logged, not fatal, as before).
- **What the runtime cannot tell you**: which assertion fired. nn::diag's message text is not passed to `svcBreak`.
  Only an abort's `Result` (size-4 info block) is decoded; any other info block is reported as not decoded. The guest pc
  and call chain are the way to the check. A result of `0x0` means the check was not a failed Result.
- **Thread**: id, handle and entry function. The guest thread's *name* is kept in guest memory by nn::os and is not
  tracked by the runtime, so the line says so. "last IPC" is the last service request that thread sent, a clue to
  what it was doing, **not** a cause.

## Service commands that nothing implements

`[am] <interface> cmd N ...` lines come in three kinds (`DiagHleKind`):

| text | meaning |
|------|---------|
| `ignored on purpose, answered ok` | on the list in `runtime/diag.c` (`k_am`): known to be harmless to skip |
| `(unhandled, ok): no handler, answered ok` | not implemented, answered with success as before; not on the list |
| `failed: answered with an error` | the runtime answered with an error result |

Behaviour is unchanged: every command is answered exactly as before. A repeating command is logged at its 1st,
10th, 100th and 1000th call only. Command names (`SetTerminateResult`, ...) are shown only for commands in `k_am`;
add a name there only once checked against switchbrew / libnx. `IApplicationFunctions::SetTerminateResult`'s argument
is also stored so a later svcBreak report can quote it (the call is still answered ok).

## Platforms

| | Linux | Windows | macOS |
|---|---|---|---|
| guest report (`[break]`, frames, registers, thread) | same | same | same (portable code) |
| host backtrace | `backtrace` + `dladdr` (exported symbols; offsets for `addr2line`) | `RtlCaptureStackBackTrace` | `backtrace` + `dladdr` |
| recompiled guest functions named `f_<addr>` in the host backtrace | yes | yes | yes (before: raw `backtrace_symbols` lines, none named) |
| non-exported host functions | `PokeV-Recomp+offset` | `PokeV-Recomp+offset` | `(no symbol)` |

The macOS backtrace change was written without a macOS build available: check it on a Mac before relying on it.

## Using it on a user report

1. Find `[break]`/`FATAL`; note the module+offset of `pc` and the frames.
2. Find the generated function (`f_<addr>`, addr = module base + offset) and its callers up the chain.
3. `last IPC` and the terminate result say what the thread did last; they do not prove a cause.
4. Anything the report calls "not identified / not readable / not tracked" is a limit of the runtime, not a finding.
