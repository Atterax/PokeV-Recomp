# Nextendo / Scarlet-Violet online investigation findings

**Status date:** 2026-12-04  
**Purpose:** durable handoff for Claude Code/AGY and future investigation. This file summarizes user-provided test observations and prior static analysis; it is not a substitute for the original logs or generated SDK sources.

## Current status

PokeV-Recomp has advanced from launcher authentication and basic socket bring-up to the game exchanging encrypted TLS application data with the Nextendo endpoint, performing a successful UDP NAT probe/reply, and reaching BCAT synchronization. A BCAT progress-service stub caused a repeat loop and game freeze; a tested replacement now completes that job and the user's subsequent run did not freeze.

The game then displayed the ErrorViewer, closed the TCP and NAT sockets itself, and returned to offline. We have **not** confirmed Scarlet/Violet NPLN authentication, a successful gRPC method, matchmaking, room creation, P2P connectivity, Link Trade, or Union Circle.

## Confirmed implementation and test milestones

- The launcher completes Nextendo OAuth PKCE with the configured identity and `game.matchmaking` scopes, retrieves the Nextendo game token and network configuration, and can hand the session to the runtime in memory. This authenticates the Nextendo account/API flow; it does not by itself authenticate the game to Scarlet/Violet's NPLN services.
- The opt-in network path implements relevant HLE services and support for NIFM, BSD sockets, DNS redirection, TLS roots, and the game's socket calls. Offline remains the default.
- A previous AppImage omitted several needed changes. In particular, `nextendo-tls-time2` was built before the fiber hook, zero-capacity nonblocking read handling, O_NONBLOCK handling, and Linux errno mapping. Its missing ClientKeyExchange is not evidence of a regression in the newer build.
- The `nextendo-errno` AppImage included the Linux errno mapping and prior network/fiber fixes. Earlier runs showed the game reaching TCP, TLS, encrypted application-data exchange and an NCS/NAT UDP request/reply. Packet sizes do not identify gRPC methods or prove authentication.
- A prior freeze was traced to the BCAT progress stub. Violet's generated code expects `RequestSyncDeliveryCache` to return an `IDeliveryCacheProgressService`; the old generic stub returned an event instead. The game's `DeliveryCacheProgress::Update()` repeatedly polled until status 9, while the main thread waited for that job.
- The BCAT fix creates the progress service, returns a signaled event, and reports terminal status 9 with result `0x27a`. A regression test reproduced the old failure and verified completion after one poll. The Linux build and AppImage packaging completed successfully.
- AppImage from that milestone: `build/dist-nextendo-bcat-progress/PokeV-Recomp-a675f325-dirty-0a0f1411-nextendo-bcat-progress-linux-x86_64.AppImage`  
  SHA-256: `8e90d1afdaa2b20d1c81b628aae8cddbb5e3f794904b236d154239cfcad6d333`
- In the user's run of that AppImage, the game did not freeze. The supplied trace showed the BCAT progress completion, ErrorViewer applet commands, then game-initiated socket closes. The game continued rendering at 60 fps until the user closed it.

## Latest user-provided run: observed, not fully archived

The latest pasted trace includes:

- DNS redirection for NCS/NAT and another Nintendo hostname to Nextendo.
- A 16-byte UDP NAT probe and a 16-byte reply. This does not establish NAT type or P2P readiness.
- Encrypted TCP traffic on fd 4, including a later 910-byte send and server responses. The run's cumulative stage counters report 3,033 bytes sent and 3,499 received before the game closed the connection. These counts do not reveal RPC methods or response status.
- `[bcat] IServiceForGeneral cmd 10100: sync requested, ended at once (no BCAT: done, not delivered)`.
- ErrorViewer (`applet 0xe`) calls, then the game's own TCP and UDP socket closes.
- Frames continued at 60 fps; no `[hang]` was reported in the supplied excerpt. User saw “connected” briefly, followed by offline.

The on-disk `lasrecomp.log` available during the investigation was still from an earlier run (around 01:35, PID 1000402) and did not contain this latest trace. The terminal `tee` file was also empty in some runs. Do not combine the latest pasted excerpt with that stale file or with the 02:12 stack captures from the earlier freeze.

## BCAT diagnosis: facts, inferences, unknowns

### Facts

- Generated Violet 4.0.0 code treats status 9 as completion; the synchronization job does not need to read the result to end its loop.
- The runtime previously returned a generic event-like response for BCAT commands where the game expected distinct service objects.
- The corrected progress path reaches status 9 and no longer causes the observed freeze in the user's test.
- `0x27a` encodes module 122, description 1 (`2122-0001`). Its official description was not found in the game binary. The job described above checks status, not this result.
- `IDeliveryCacheStorageService` and subsequent cache enumeration/open/read behavior remain incomplete or represented by generic BCAT stubs. The exact Violet IPC contract for these calls must be confirmed before implementing them.

### Inference

The ErrorViewer may be caused by the game's subsequent attempt to read an invalid or malformed BCAT cache response. The runtime's generic storage response may claim an item/directory exists without returning a valid name or storage object. This fits the code path but is not yet proven to be the ErrorViewer's cause.

### Unknowns

- The exact error code passed to the ErrorViewer in the latest run.
- The exact client contracts and command sequence for storage enumeration, directory open, and file read in Violet 4.0.0.
- Whether the game expects an empty valid cache or a specific terminal error when no BCAT content is delivered.
- What gRPC calls or application-level statuses correspond to the encrypted exchanges.

## Prior crash/freeze hypotheses

- Fiber reinitialization was a real runtime issue and a Scarlet/Violet-specific hook was added. Earlier runs with that fix did not crash, but this does not prove it caused every prior abort.
- For the BCAT freeze run, host stacks showed the main thread in a job wait, a worker in `DeliveryCacheProgress::Update()`/`TryWait`, and a socket worker in `poll`/`bsd_handler`. No stack showed `sched_yield` or the suspected runtime busy loop. The fiber-spin hypothesis is not supported for that capture.
- The main-thread condvar wait also appeared during normal 60-fps operation, so it is not itself sufficient evidence of a deadlock.
- NIFM `IGeneralService cmd 15` is unhandled and appears to return zeroed IP configuration. No causal link to the BCAT freeze or ErrorViewer has been demonstrated.

## Authentication and feature status

- Nextendo OAuth identity/game-token acquisition and the launcher session are distinct from the game's BAAS/NPLN account authentication.
- Public reference work (including MKWMP) does not establish Scarlet/Violet's exact accepted BAAS claims, signing key rules, account-ID mapping, or NPLN authentication response. Do not infer these from another title.
- Encrypted application bytes in both directions prove transport activity, not that NPLN accepted the identity or that a gRPC RPC succeeded.
- “Connected” is a transient game UI state; it does not prove NPLN session, matchmaking, or P2P.
- No Link Trade, Union Circle, Link Battle, or Tera Raid has been completed in PokeV-Recomp.

## Recommended next steps (minimize trial and error)

1. **Static BCAT contract audit:** inspect generated Violet 4.0.0 proxies, request serializers, response readers, and the cache consumer around `f_7002686af0` and slots `0x390`–`0x3a8`. Establish exact command IDs, object types, result codes, buffer capacities, and empty-cache semantics.
2. **Narrow diagnostics:** if static analysis cannot identify the failure, log only BCAT object type/command/result and the numeric module/description passed to ErrorViewer. Decode only a proven field/offset; never dump IStorage bytes or network payloads.
3. **Implement only a contract-correct empty cache** if the game ABI confirms how to represent zero delivered directories/files. Add a local IPC regression test. Do not fake content or success.
4. **After the ErrorViewer path is understood**, map the game's NPLN/gRPC client calls through static code and safe return-code instrumentation. Do not infer RPC semantics from encrypted byte counts.
5. **Only then perform another manual game run**, using a newly identified AppImage and preserving its exact terminal capture and run timestamp. If it freezes, capture host stacks during that same run.

## Credential handling for delegated work

- Do not paste passwords, OAuth codes, access/refresh tokens, `nex_token`, signed JWTs, or private keys into Claude/AGY prompts or reports.
- If the user explicitly authorizes authenticated testing, use the PokeV-Recomp OAuth flow and existing session; do not extract browser cookies or secrets from disk. Redact returned token values before logging.
- Do not change Nextendo account/application settings or create remote sessions/lobbies affecting other users without specific authorization.

## Existing related documents

- `docs/investigations/NEXTENDO_IMPLEMENTATION_PLAN.md` — architecture and milestone plan.
- `docs/investigations/NEXTENDO_BAAS_AUTH_BLOCKER.md` — earlier BAAS authentication findings and unresolved title-specific contract. Some statements predate the later live transport/BCAT runs; read this file as historical context, not as the latest runtime state.

## Provenance and repository state

This document records findings from user-provided Claude reports, stack captures, and pasted game traces as of 2026-12-04. The latest trace was not archived as a fresh on-disk `lasrecomp.log` during this review. Before continuing, inspect current Git status and preserve all existing user changes.

At the time this file was created, the latest Claude report stated 48 pre-existing changed/untracked entries. This new Markdown file adds one untracked documentation entry. No source code, tests, saves, or settings were changed to create this record.

## Update 2026-12-04 (later): BCAT contracts, ErrorViewer path, error-code instrumentation

### Provenance

- Latest run evidence: the pasted excerpt archived by the user's client at `~/.codex/attachments/40988191-.../Pasted text.txt` (02:35), run with the `nextendo-bcat-progress` AppImage. `lasrecomp.log` on disk is still the 01:35 run (PID 1000402) and was not used for this run.

### Confirmed (generated Violet 4.0.0 code)

- GOT slots must be named from the symbol table (`syms[reloc.sym]`), not the import list: the import list is off by one entry around the bcat imports. **Superseded:** the earlier claim that `0x390`–`0x3a8` are `GetResult`/`DeliveryCacheFile`/`Enumerate` was based on the off-by-one list. Correct: `0x378` RequestSyncDeliveryCache, `0x380` Update, `0x388` GetStatus, `0x390` DeliveryCacheDirectory ctor, `0x398` DeliveryCacheFile ctor, `0x3a0` EnumerateDeliveryCacheDirectory, `0x3a8` DeliveryCacheDirectory::Open, `0x3b0` Read, `0x3f8` MountDeliveryCacheStorage, `0x408` DeliveryCacheProgress::GetResult.
- CMIF command IDs from the SDK proxies: IServiceCreator 0 CreateBcatService, 1 CreateDeliveryCacheStorageService (2 WithApplicationId); IBcatService 10100/10101 RequestSyncDeliveryCache(+WithDirectoryName), out object IDeliveryCacheProgressService; progress 0 GetEvent (handle), 1 GetImpl (0x200 out buffer: status +0, result +4); storage 0 CreateFileService, 1 CreateDirectoryService (out objects), 10 EnumerateDeliveryCacheDirectory (out int, out array of DirectoryName); directory 0 Open, 1 Read (out int, out array of entries), 2 GetCount; file 0 Open, 1 Read, 2 GetSize, 3 GetDigest.
- The sync job (`0x7002adac84`) ends on status 9. Its completion callback `0x7002adb604` then calls GetResult (the only caller, `0x7002adb630`): result 0 -> owner state `+0x58 = 2`, any other result -> state 3 with the result in `+0x70`. `0x7002adb658` (RequestSync failure) also sets state 3.
- In the latest run, ErrorViewer (`applet 0xe`, a 0x20 then a **0x14** storage) is created immediately after the 10100 line; **no** storage/directory/file BCAT command was logged in between (each would log `[bcat] IServiceForGeneral cmd N`). The cache-read hypothesis is therefore **not supported** for this run.
- `nn::err::ShowError(Result)` (SDK `0x7008182920`) and `ShowError(ErrorCode)` (`0x70081829b0`) build a 0x14-byte argument: header 0x100 at +0, the Result (u32) or ErrorCode (u32 category, u32 number) at +8.

### Inference

- Most likely chain: `0x27a` (nonzero) -> callback state 3 -> the game shows that result through ErrorViewer and returns offline. With result 0 the game would instead proceed to read the cache (Mount/Enumerate), which the runtime does not implement with the right objects yet. Not proven until the ErrorViewer code is seen.

### Change (diagnostics only, no behaviour change)

- `runtime/ipc.h`/`ipc.c`: `IpcReq.in_objs` - objects passed in (domain ids, or moved sessions) resolved for handlers.
- `runtime/services/am.c`: with `LARECOMP_NET_TRACE`, PushInData to applet 0xe logs `[am] error applet arg:` with the header and the numeric words at +8/+0xc (as Result and as ErrorCode). Nothing else of the storage.
- Test: `test_error_applet_code_log` in `tools/test_net_services.c` (the suite passes). AppImage: `build/dist-nextendo-errapplet-code/PokeV-Recomp-a675f325-dirty-d38ba5ec-nextendo-errapplet-code-linux-x86_64.AppImage`, SHA-256 `a0248b56196b741bcdc23f8c01d2b6239ce4919b1de1b052383196f07abbf39b`.

### Still unknown

- The code the ErrorViewer received (next run's `[am] error applet arg:` line). If it is `2122-0001` (0x27a), the BCAT result is the cause; the next decision is what an honest "no delivery" completion looks like (Done with success plus a contract-correct empty storage vs. another result), which needs the storage service implemented per the contracts above.
- No NPLN authentication, gRPC success, matchmaking or P2P evidence.

## Update 2026-12-04 (evening): the zeroed ErrorViewer fields were a logger layout error

Source: the user's pasted excerpt from the `nextendo-errapplet-code` AppImage run (not the older `lasrecomp.log` on disk).
It showed `[am] error applet arg: header 0x100, +8 0x0 ..., +0xc 0x0`, BCAT `cmd 10100 ... ended at once` just before
the applet, no BCAT storage/directory/file commands in between, 46 more TCP bytes received, then the game closed TCP and
UDP itself and stayed at 60 fps.

Facts (from the generated SDK/main code):
- **Superseded:** the earlier entry said `nn::err::ShowError` puts a Result at +8. That is wrong. In
  `ShowError(Result)` (SDK 0x7008182920) the 0x14-byte argument starts at sp+8; the Result is stored at sp+0x18,
  which is **+0x10** of the argument, and +5..+7 stay zero. `ShowError(ErrorCode)` (0x70081829b0) stores the
  category/number pair at **+8/+0xc** and writes 0x100 as a u16 at +5, which puts a 1 at **+6**.
  (`ShowError(Result)` sends a different 0xc-byte form with header 0x104 for module 0x8e, descriptions 100..119.)
- So the observed +8 = 0 and +0xc = 0 are what a **Result**-form argument looks like: the field the
  logger read was never the code. The logged `2000-0000` was a misreading, not a zero error.
- Violet calls `ShowError(const ErrorResultVariant&)` (PLT GOT slot 0x4b8, SDK 0x7008182a90).
  - It dispatches on the variant kind: 1 → Result form (some Results are converted to ErrorCode first); 2 → ErrorCode
    form; 0 → abort.
  - The only caller is `f_700268c320`, from the game's error-queue poller `f_7001d93a24`.
  - `f_700268c320` builds an empty variant (`ErrorResultVariant()`) and fills it with `f_700268c628`. That function
    reads a game-side error object, tagged 0xa466 or 0xc47e:
    - 0xa466: a stored 12-byte variant, copied as-is;
    - 0xc47e: a decimal value converted to an ErrorCode as `value / 10000` - `value % 10000`.
  - So the code reaches ErrorViewer through a game error queue, not straight from the BCAT callback.
- The test now drives `PushInData` through `ipc_handle_request` with real CMIF messages, in both forms the game can
  use:
  - domain object ids;
  - a moved IStorage session.

  It shows that the IStorage the logger reads is the one passed in and written through `IStorageAccessor::Write`.
  The old test called the handler directly.

Inferences:
- The run's code is a Result whose value is still unknown. Nothing yet ties it to the BCAT `0x27a`. The BCAT
  completion and the applet are adjacent in time, but the error passes through a queue whose sources were not traced.
- The cache path was not reached: no storage commands were logged before the applet.

Changed:
- `runtime/services/am.c`: the logger now follows the SDK layout. When +6 is 1 it prints `ErrorCode CCCC-NNNN`;
  otherwise it prints `Result 0x… (MMMM-DDDD)` from +0x10, and an `[am] error applet arg: storage of …` line for any
  other size. It still prints numbers only.
- `tools/test_net_services.c`: the IPC-path test (ErrorCode through a moved session, Result through a domain, with
  markers that must not appear).
- BCAT behaviour is unchanged.

Build:
- `tools/test_net_services.py` rc 0.
- AppImage `build/dist-nextendo-errapplet-layout/PokeV-Recomp-a675f325-dirty-42f4781a-nextendo-errapplet-layout-linux-x86_64.AppImage`,
  SHA-256 `68d94821ced023e0e58d1888e362083e6c30cf3d5ba89c75b5c758dd2ae0611d`.
- Packaging script copy `package_errlayout.sh` in the same folder; the original `tools/linux/package.sh` is
  untouched.

Unknowns:
- The actual Result value.
- Which game subsystem queued the error.
- What the 46 TCP bytes after the applet carry: they are encrypted, so nothing is inferred from them.

Next step: one run with this AppImage to read the `[am] error applet arg:` line. If it shows `Result 0x27a (2122-0001)`,
the BCAT completion is the probable source; any other value points at another subsystem.

## Update 2026-12-04 (latest): ErrorViewer received BCAT result 0x27a

Source: user's pasted output from the `nextendo-errapplet-layout` AppImage; the on-disk `lasrecomp.log` was not updated.

Confirmed observation:
- The first ErrorViewer storage had size `0x20` and was not the error structure.
- The next storage was `0x14` bytes and logged `header 0x100, Result 0x27a (2122-0001)` using the corrected `ShowError(Result)` offset `+0x10`.
- This is the exact nonzero result returned by the BCAT progress stub. Generated game code shows the BCAT completion callback stores a nonzero `GetResult` value as the job's error state, and the game's error-queue reader passes a Result to `ShowError`.
- The BCAT storage/directory/file path was not reached before ErrorViewer in this trace. The game did not freeze; it closed sockets and continued rendering.

Conclusion: strong evidence now connects the runtime's BCAT terminal result `0x27a` to the ErrorViewer and the return to offline. This resolves the prior uncertainty about which Result the applet displayed. It does not establish that a successful/empty BCAT cache is the correct next behavior; do not simply change the result to zero to suppress the applet. Confirm the valid no-delivery contract and implement the empty storage service only if supported by the SDK contract. NPLN authentication, gRPC success, matchmaking, and P2P remain unconfirmed.

## Update 2026-12-04 (night): BCAT result 0x27a confirmed as the ErrorViewer cause; no honest "empty success" exists

Source: the user's run of `nextendo-errapplet-layout`. It showed two applet storages: 0x20 bytes, then 0x14 bytes with
`header 0x100, Result 0x27a (2122-0001)`. That is exactly the result the BCAT progress stub returns.

Facts (generated Violet 4.0.0 code):
- **The cause.** The sync callback `0x7002adb604` stores any nonzero `GetResult` as the job's error (state 3, +0x70).
  The game's error queue then hands it to `ShowError(ErrorResultVariant)`. Only result 0 counts as success (state 2).
- **The cache reader.** Its only `MountDeliveryCacheStorage` caller is `f_7002687114`.
  - It retries while Mount returns 0x67a (2122-0003).
  - On success it reads the cache in `f_700268696c`. A nonzero result is reported through the reader's error
    callback (vtable +8).
  - `f_700268549c` → `f_70026855e8` set the reader up. Their only caller, `f_7002682cdc`, uses **mode 1** with one
    named directory.
  - In mode 1, `f_7002686af0` does three things:
    1. `DeliveryCacheDirectory::Open(name)`; any failure is returned.
    2. `Read` the entries.
    3. Sum the entry counts.
  - If the total is 0, `f_700268696c` returns the game's own **0x47a (2122-0002)**.
  - `EnumerateDeliveryCacheDirectory` is used only in mode 2, which no caller uses.
- **Superseded:** the earlier comment said 0x27a meant "no content delivered". In the SDK, 0x27a is the
  invalid-argument result: `RequestSyncDeliveryCache(…, const char*)`, its ApplicationId overload and
  `DeliveryCacheFile::Open` return it for an over-long name. The client has no "nothing delivered" result. A
  sync either succeeds (0) or fails.
- **The storage stub.** `IServiceCreator` cmd 1 still returns the generic `IServiceForGeneral` stub (event + u32 1),
  which does not follow the storage contract. It has not been reached in any run.

Inferences:
- A "successful sync with an empty cache" would not let the game continue. Its cache reader would fail on
  `Directory::Open`, whose not-found result is unverified, or with 0x47a. That would most likely be another error
  through the same reader callback.
- Continuing needs real delivery content for the named directory. This runtime has none, and fabricating it is out
  of scope. So returning 0 was not implemented, and neither was the storage service: the not-found result codes
  could not be verified.

Changed: `runtime/services/misc.c`, comment only. It now gives the correct meaning of 0x27a and records the
mode-1 requirement. No behaviour change, so no new AppImage. `tools/test_net_services.py`: rc 0.

Prior art: as before, LASRecomp (the only reference available locally) has no BCAT. Nothing was copied.

Unknowns:
- Which directory name `f_7002682cdc` passes.
- What content S/V expects there.
- Whether the error queue would show 0x47a in the same way.
- The service's real not-found results for Directory/File Open.

## Update 2026-12-04 (late night): what the BCAT cache reader wants. Read-only; no code change.

Facts (generated Violet 4.0.0 code):
- **The directory name is not a literal in the code.** It is a `const char*` passed at run time along this chain:
  1. The job's constructor `f_7001d7e9fc` (vtable 0x70044df3a0) stores its third argument at **+0x68**.
  2. It is built by two factory wrappers: `f_7001d7e5b8`, reached from `f_7001d7a65c`, and `f_7001dd08c8`, reached
     from `f_7001dce98c`. Both pass a pointer loaded from their caller's frame.
  3. The job's run function `f_70026826a8` hands +0x68 to `f_7002682cdc` → `f_700268549c` → `f_70026855e8`.
  4. `f_70026855e8` copies it with `snprintf("%s")` into a 0x40-byte field at reader+0x36c (mode 1).
  5. A search of `main`'s strings finds no game string near "bcat/deliver/raid/event/news/gift".

  Static analysis does not resolve the name. It probably comes from data or from the request; this is not
  verified.
- **What mode 1 reads** (`f_700268696c` → `f_7002686af0` to count, then `f_7002686e90` to read):
  - it opens the named directory (`DeliveryCacheDirectory::Open(const char*)`);
  - it reads every entry (`DeliveryCacheFile` Open/GetSize/Read);
  - it passes the buffers and count to the requester's success callback (vtable +0); an empty directory gives
    0x47a.

  File names are taken from the directory listing, not fixed in the reader. Validation, if any, happens in the
  requester's callback, which was not traced. Format, magic, version, checksum and signature are **unknown**.

Public sources (not verified here, nothing copied):
- Community save editors (PKHeX, GPLv3, reference only) name S/V save blocks for distributed Tera Raid events, such
  as event raid identifier, raid enemy array and fixed/lottery reward arrays. That suggests the BCAT content is
  event-raid data the game copies into the save.
- This is **game content from Nintendo's distribution service**, not account or session data. It is not proven
  that the directory read here is the raid one.

Supported route for the user's own data:
- Neither Nintendo nor the SDK offers a way to export a console's delivery cache. It lives in system storage, and
  getting it out requires system-level access beyond normal use.
- Under the rules of this investigation there is **no supported local route** to obtain the BCAT content.

Format proposal (not implemented; only if the data and contract ever become available):
- `bcat/<directory name>/<file>` under the user's data folder. The runtime would serve it read-only through an
  `IDeliveryCacheStorageService` that follows the confirmed contracts. The sync result would be 0 only when that
  directory exists and has at least one file; otherwise the current honest failure stays.
- Test: create a temporary fixture with synthetic, clearly marked test bytes (not game data). Check through the IPC
  sequence that Enumerate, Open, Read and GetSize return the fixture's sizes and counts, without logging content. A
  missing directory must keep the failure.

Recommendation: stop this stage. Moving on would need the directory name, which can be found only by tracing further
or at run time, plus the real files from the user's own console. Neither is available through a supported route.
The current behaviour stays: an honest failure, the ErrorViewer, and a return to offline without freezing.

## Update 2026-12-04 (follow-up): where the flow really stops, and the safe next tests. Read-only; no code change.

Git: 50 entries in `git status`, unchanged; no commit. Only this document was edited.

### Confirmed facts and their sources
- **The game does its own TLS.** `main` contains a statically linked OpenSSL (`SSL_read_ex`, `SSL_set_alpn_protos`,
  `SSL_CTX_new`…, strings in the `main` image). The runtime's `ssl` service is not on this path: the runtime's
  `tls_peek` sees TLS records on BSD sockets and stops at the first encrypted record, by design
  (`runtime/services/tls_peek.h`). So the runtime **cannot** see the HTTP/2 preface, SETTINGS, HEADERS or
  `grpc-status`. Nothing in the logs or harnesses shows them.
- **The gRPC methods exist only as static strings** in `main`: 8 under `/nn.npln.auth.v1.Auth/` (CreateUser,
  IssueToken, IssueAnonymousUserToken, IssuePrearrangedUserToken, RefreshToken, RefreshAnonymousUserToken,
  ListUsers, DeleteUser), 16 under `matchmaking.v1.GameSessionService`, 4 under `matchmaking.v1.Matchmaker`, plus
  gamesync, ugcstore and timber. The host template is `%s.%s.t.npln.srv.nintendo.net:443`. The IssueToken and
  CreateUser strings are referenced from `f_700011e9a4` (main_052), which looks like a method table. The call sites
  of each RPC are not mapped.
- **The BCAT sync has one caller:** `RequestSyncDeliveryCache` (PLT 0x700343f500) is called only from the job at
  `0x7002adac84` (call 0x7002adacbc). A nonzero result → state 3 → the error queue → ErrorViewer with `Result 0x27a`.
  This is proven by the in-game log from the `errapplet-layout` build.
- **Order in the user's run** (pasted excerpt, `bcat-progress` and `errapplet` builds):
  1. DNS redirect and a NAT UDP probe with its reply;
  2. TLS, then encrypted exchange on TCP (a 910-byte send; 3033 bytes sent and 3499 received in total);
  3. BCAT 10100;
  4. ErrorViewer, 46 more TCP bytes received, then the game closes TCP and UDP itself.

  **The exchange happened before BCAT.**
- **The BCAT directory name** comes from the job's +0x68, set by `f_7001d7e9fc`. Its callers `f_7001d7e5b8` and
  `f_7001dd08c8` sit behind factory wrappers (`f_7001d7a65c`, `f_7001dce98c`) that pass a pointer through. The
  origin was not resolved.

### Inferences (not proven)
- The bytes exchanged before BCAT may include a call under `Auth/` (IssueToken or similar). There is no evidence of
  which RPC ran or of its status: the HTTP/2 layer is invisible to the runtime.
- In this flow, closing the sockets looks like a **consequence** of the BCAT error, because it comes right after the
  applet. The code linking the error queue to socket closing was not traced.
- BCAT is a **proven blocker only for the flow tested** (the online connection from the menu, the one that triggers
  the sync job). Nothing proves that every online feature goes through that job: other paths (Link Trade, Union
  Circle) were not traced to `0x7002adac84`.

### Last confirmed NPLN step
- TCP and TLS to the tenant, completed by the game's own client in a harness.
- Encrypted data exchanged in both directions in a real run.
- **No gRPC method, NPLN status, authentication, matchmaking or P2P has been proven.**

### Safe next tests (no BCAT content, no tokens in logs)
1. **Statically map RPC call sites:** find who uses the `f_700011e9a4` table entries and which client calls
   IssueToken, and whether the job `0x7002adac84` comes after it in the same connection flow.
   - Proves: the order "auth → BCAT" in the code.
   - Does not prove: that the server accepted anything.
   - Needs: only the generated code.
2. **Function-hit diagnostic with a host debugger, run by the user** (gdb on the AppImage's binary; generated code
   keeps `f_<address>` names). Use breakpoints that only count or print the hit, on:
   - the RPC functions identified in test 1;
   - the job `0x7002adac84`;
   - the callback `0x7002adb604`.

   Log only the function name and the order; never registers that point to buffers.
   - Proves: which RPCs the game attempts before BCAT.
   - Does not prove: their status.
   - Risk: none to the account; the run is the same as before.
3. **Record the gRPC result code returned to the game:** locate the game's status handling, the "Deadline exceeded
   while matchmaking" string and the gRPC status → `nn::Result` conversion, and log only the numeric status.
   - Proves: whether the auth RPC got OK or an error.
   - Needs: instrumentation in generated code, which would change `GAMELIB_ID` and force every player to
     recompile. Avoid it unless the user accepts that.
4. **Local HTTP/2 harness against an endpoint we control:** proves only that the runtime's sockets carry h2, not
   compatibility with S/V. There is a high risk of mistaking it for NPLN success.

### Pending on the user
Approve (or not) test 2, run with gdb, before any instrumentation that changes `GAMELIB_ID`. Without it, the next step
is test 1 (static only).

## Update 2026-12-04 (afternoon): Auth gRPC stub mapping and gdb call-order run

Static facts (generated Violet 4.0.0 `main`):
- **The Auth stub.** `f_700011e9a4` is the constructor of the `/nn.npln.auth.v1.Auth` stub. It registers the
  methods (name pointer at the given offset; vtable through GOT `0x70046cbe68` → `0x7004389378`). Each method has
  4 entries in the vtable, and each entry reads its method at that offset:

  | Method | Offset | Entries |
  |---|---|---|
  | CreateUser | +0x28 | `700011eca4`, `ed98`, `ee8c`, `ef60` |
  | IssueToken | +0x40 | `700011f2e4`, `f3d8`, `f4cc`, `f5a0` |
  | RefreshToken | +0x58 | `700011f924`, `fa18`, `fb0c`, `fbe0` |
  | IssuePrearrangedUserToken | +0x70 | `700011ff64`, `7000120058`, `014c`, `0220` |
  | IssueAnonymousUserToken | +0x88 | `70001205a4`, `0698`, `078c`, `0860` |
  | RefreshAnonymousUserToken | +0xa0 | `7000120be4`, `0cd8`, `0dcc`, `0ea0` |
  | ListUsers | +0xb8 | `7000121224`, `1318`, `140c`, `14e0` |
  | DeleteUser | +0xd0 | `7000121864`, `1958` (only 2 of its 4 read) |

- **Who calls them.** These entries are reached through virtual calls, so a static trace does not resolve their
  callers or their order relative to the BCAT job.

gdb run (the user's AppImage run, process exited normally; logs in `/var/home/dlima/pokev-validation/gdb-order/`):
- **Breakpoints:** 35 on code addresses (lasgame.so base from `/proc/PID/maps` + `nm` offsets). Each one only prints
  a fixed label and continues; no registers, arguments or memory were read.
- **The first two attaches set no breakpoints:** gdb did not load the module's symbols
  (`order-20261204-125003.log`, `order-20261204-125244.log`).
- **The third attach** (`order-*-abs.log`) recorded, in order:
  1. `bcat.sync_job` (`f_7002adac84`), twice;
  2. `bcat.sync_done_callback` (`f_7002adb604`), once.
- **Not hit after the attach:**
  - no Auth stub entry;
  - `bcat.sync_request_failed`;
  - `bcat.cache_mount_job`;
  - `err.queue_to_ShowError` (`f_700268c320`).

Limits of this run:
- The attach came after the game had already been running for about 2-3 minutes, and the BCAT hits arrived
  right after it. Calls made **before** the attach (any `Auth` RPC included) are not observable, so "no Auth hits"
  says nothing about Auth before that point.
- The game log on disk (`~/.local/share/pokev-recomp/lasrecomp.log`) is still the 01:35 run. There is no runtime log
  for this run, and whether the ErrorViewer appeared is not recorded.
- `f_700268c320` was not hit, although the earlier static analysis puts it on the ErrorViewer path. Possible
  explanations, none verified:
  - the ErrorViewer did not appear this time;
  - it was reached by another path;
  - the game closed before the error queue was polled.

Inferences:
- The BCAT sync and its completion callback were observed in execution. The order relative to Auth is still
  **unknown**.
- Repeating the run with gdb attached **before** going online (or launched under gdb from the start) would close
  that gap, with the same label-only breakpoints.

Pending on the user:
- Report whether the ErrorViewer appeared in this run.
- If a repeat is approved: start the game, wait at the title screen until gdb has attached (labels are written to
  the log), then go online.

## Update 2026-12-04 (afternoon, second capture): no Auth stub entry before the BCAT job

Capture: `/var/home/dlima/pokev-validation/gdb-order/capture2-20261204-125637.log`.
- gdb attached when `lasgame.so` loaded, and the user waited at the title screen. The log shows
  `READY breakpoints installed` with all 38 breakpoints set (absolute addresses, label-only, no memory, register or
  argument reads) before the online attempt.

Observed calls, in full and in order:
1. `READY breakpoints installed`
2. `HIT bcat.sync_job #0 f_7002adac84`

The log then ends. There is no `exited normally` line and no further hits (no `sync_done_callback`, error queue or
`ShowError`). How the game process ended in this run is not recorded: the runtime log on disk is still the 01:35
run, and there is no terminal capture.

What this proves:
- In this run, none of the 30 virtual entries of the `/nn.npln.auth.v1.Auth` stub (`f_700011e9a4` vtable) was called
  between the title screen and the start of the BCAT sync job.

What it does not prove:
- That no Auth RPC ran before BCAT. Calls that bypass these vtable entries would not be seen: a non-virtual or
  inlined stub path, another stub instance type, or a generic channel call made from the method table.
- Anything about NPLN authentication status, gRPC success or matchmaking.
- Why the capture ended after one hit: a crash or hang of the game, the user closing it, or gdb itself being
  stopped. The previous capture (attached late) did see `sync_job` twice and `sync_done_callback` once.

Inference: the encrypted TLS exchange seen before BCAT in earlier runs is probably not an `Auth/*` RPC through
this stub. It may be another service or a lower-level call. This is unproven.

Unknowns and next steps:
- What happened at the end of this run. The user's report and a runtime log from the same run are needed.
- Which code sends the pre-BCAT TLS traffic. The next static step is to map the other stubs' constructors and
  vtables (matchmaking `GameSessionService`/`Matchmaker`, gamesync, ugcstore, timber) the same way, and add their
  entries to a label-only capture.

## Update 2026-12-04 (evening): all NPLN gRPC stubs mapped; capture2 covered only the callback API

Static facts (generated Violet 4.0.0 `main`, NSO strings and relocations):
- **81 method strings, 7 services.** There are 81 `/nn.npln.*` method strings across 7 services. Each service's names
  are referenced by exactly **one** function, its stub constructor:

  | Service | Methods | Constructor | Stub vtable | async() vtable |
  |---|---|---|---|---|
  | auth.v1.Auth | 8 | `f_700011e9a4` | 0x7004389290 | 0x7004389378 |
  | gamesync.v1.Gamesync | 11 | `f_70004866e0` | 0x70043cbad8 | 0x70043cbc08 |
  | matchmaking.v1.GameSessionService | 16 | `f_7000519a20` | 0x70043d1698 | 0x70043d1840 |
  | matchmaking.v1.Matchmaker | 4 | `f_700055c2b0` | 0x70043d3430 | 0x70043d34b8 |
  | ugcstore.v1.Ugcstore | 9 | `f_700059e0e8` | 0x70043d6608 | 0x70043d6708 |
  | timber.v1.CompetitionService | 29 | `f_7000624a6c` | 0x70043dc760 | 0x70043dca40 |
  | timber.v1.TradeBoxService | 4 | `f_70006796e0` | 0x70043dea10 | 0x70043dea98 |

  No other code references a method name, so calling a method by name outside these stubs is not supported by the
  code. A generic channel call that reuses a stub's RpcMethod object stays possible, but no such reference was
  found.
- **Stub layout.** RpcMethod n sits at stub+0x28+0x18·n, in constructor order.
  - The **stub vtable** has, per method, the synchronous call. For example, Auth CreateUser is `f_700011eb0c`, which
    jumps to `BlockingUnaryCall` with stub+0x28. It also has the `Async…Raw` / `PrepareAsync…Raw` pair (CQ API) and
    `async()`, which returns stub+0x18.
  - The **async() vtable** holds the callback API, 4 entries per method.
- **Coverage.** `capture2` set breakpoints only on the **Auth async() (callback) entries**. It did not cover:
  - Auth's synchronous calls, `IssueToken` included (`f_700011f154` for IssueToken);
  - Auth's CQ `Async`/`PrepareAsync` entries;
  - any entry of the other 6 services.

  So capture2 does **not** rule out a blocking or CQ Auth RPC before BCAT.
- **No static link to BCAT.** Each constructor is called only from a factory next to it inside the NPLN library
  (e.g. `0x700011e994`). No static reference ties them to the BCAT job `0x7002adac84` or to the TLS connection
  start.

Packet sizes: the earlier encrypted sizes (a 910-byte send; 3033 bytes out and 3499 in in total) cannot be matched
to methods. Request sizes depend on content and HTTP/2 framing, and nothing was decrypted or inferred.

Inferences:
- The pre-BCAT TLS exchange could be any of these 7 services, or traffic outside gRPC, through the synchronous or CQ
  APIs that the earlier capture did not watch.

Proposed next capture (prepared; **not** run):
- **Files:** `/var/home/dlima/pokev-validation/gdb-order/order_v3.gdb`, plus `v3_entries.json` (the label → function
  map).
- **Breakpoints:** **547**, all label-only. That is every mapped method entry of the 7 services (sync, CQ and callback;
  539) plus the 8 BCAT/error ones. Each prints `HIT <service>.<method>.<stub|async_cb> f_<addr>` and continues.
- **Offline check:** all 547 symbols exist in the player's `lasgame.so` (`nm`). 42 vtable slots were left out on
  purpose: destructors, the `async()` accessor, and entries without a stub offset.
- **Confirmation in gdb:** `watch_v2.sh`, pointed at `order_v3.gdb`, converts the names to absolute addresses (module
  base from `/proc/PID/maps`). The log must show 547 `Breakpoint N at` lines, then `READY 547 breakpoints requested`
  and an `info breakpoints` table, before the user goes online.
- **What it would distinguish:** which service and method, if any, the game calls between the title screen and
  `bcat.sync_job`. It would show no statuses or contents.

## Update 2026-12-04 (evening, capture3): `Auth/IssueToken` (CQ API) observed; BCAT not reached in this capture

Capture: `/var/home/dlima/pokev-validation/gdb-order/capture3-20261204-135816.log`, authorized by the user.
- Before the online attempt, with the game at the title screen, the log showed:
  - 547 `Breakpoint N at` lines;
  - `READY 547 breakpoints requested`;
  - the `info breakpoints` table, 547 rows;
  - 0 hits.
- Label-only breakpoints; no registers, arguments, memory or RPC status were read.

Observed, in full and in order:
1. `HIT auth.IssueToken.stub f_700011f704`, on one thread.

The log then ends with `[Switching to thread 26 …]`, an event gdb was handling, with no label after it and no
`exited` line. No BCAT, error-queue or `ShowError` hit, and no hit from any other service. How the run ended is not
recorded (no runtime log or terminal capture from this run).

Facts:
- `f_700011f704` is in Auth's stub vtable, in the IssueToken method's `Async…Raw`/`PrepareAsync…Raw` (completion
  queue) pair. The game **started** an `IssueToken` RPC through the CQ API.
  - (Supersedes the earlier sync-entry address for IssueToken, `f_700011f154`: in the generated code that function
    reads CreateUser's RpcMethod +0x28, so it is CreateUser's synchronous call. The vtable layout is two destructors,
    the 8 synchronous calls, `async()`, then a CQ pair per method; IssueToken's pair is `f_700011f674`/`f_700011f704`.)
- capture2 watched only the callback API, which is why it missed this call.
- Each method's name is referenced only by its stub, so the hit is the `/nn.npln.auth.v1.Auth/IssueToken` call
  itself, not an inference from packet sizes.

What it does not prove:
- That the RPC completed, or its status, response or acceptance by the server. NPLN authentication, matchmaking and
  P2P are still unconfirmed.
- The order relative to BCAT in this run: the job was not seen before the log ended. Together with earlier runs,
  where the TLS exchange came before BCAT, it is plausible that IssueToken is part of that pre-BCAT exchange. That is
  an inference.

Unknowns:
- Why the capture ended after one hit, here and in capture2: a crash or hang of the game, the user closing it, or gdb
  being stopped. Possibly an interaction between gdb's SIGTRAP stops and the runtime; not verified.
- What the user saw (ErrorViewer or not).
- The IssueToken result. Reading it would need a status breakpoint or instrumentation, which is outside the scope
  authorized so far.

## Update 2026-12-04 (night): IssueToken CQ path, static analysis; plan for a completion capture (not run)

User report for capture3: the game showed "communicating", then returned to offline, with no freeze or crash.

Facts (generated code):
- **Which function was hit.** `f_700011f704` is **`PrepareAsyncIssueTokenRaw`**. It and `f_700011f674` (`AsyncIssueTokenRaw`)
  both pass stub+0x40 (IssueToken's RpcMethod) to the same reader factory `f_700012c9ec`. They differ in exactly
  one instruction: the start flag (0 for f704, 1 for f674). So the game created an IssueToken call and starts it
  itself later. (This refines the capture3 entry: f704 is the PrepareAsync variant, not "Async".)
- **The IssueToken-specific factory.** `f_700012c9ec` is specific to IssueToken; CreateUser uses `f_700012877c`.
  It installs vtables taken from GOT 0x70046cbf58/f60/f68 (0x70046cbe90 is shared):

  | Vtable | Entries | What it is |
  |---|---|---|
  | 0x7004389ad0 | `cc58`, `cd40`, `cf3c`, `cf9c`, `cffc` | the reader (`ClientAsyncResponseReader`); the order matches destructors, StartCall, ReadInitialMetadata, Finish |
  | 0x7004389b08 | `d0f4` … `d888` | operation set |
  | 0x7004389b58 | `dabc` … `dfac` | operation set |

  All addresses are `0x7000…`.
- **The CQ consumer is generic.** The thread that runs `Next` and dispatches the tag is not IssueToken-specific, and
  the caller of the virtual `PrepareAsync` (vtable slot +0x70) was not resolved statically: several candidates,
  many of them calls through the gRPC core interface.

Limit, stated plainly:
- With label-only breakpoints, the capture can show whether the IssueToken operation set was **completed and
  processed** (an op-set entry hit after `Finish`).
- It **cannot** tell success from failure. The gRPC status is data. The response deserializer for
  `IssueTokenResponse` was not identified with certainty (no protobuf type names in the binary). Without it, or
  without reading the status, which is out of scope, acceptance by the server stays **unknown**.
- Returning to offline is not evidence of either outcome.

Proposed capture (prepared, **not** run): `/var/home/dlima/pokev-validation/gdb-order/order_v4.gdb`.
- **28 label-only breakpoints:**
  - PrepareAsync/AsyncRaw IssueToken;
  - the factory `f_700012c9ec`;
  - the 5 reader entries;
  - the 16 entries of the two operation-set vtables;
  - the BCAT job and its callback;
  - the error queue and `ShowError(variant)`.

  All 28 exist in the player's `lasgame.so` (`nm`).
- **Confirmation:** 28 `Breakpoint N at` lines, `READY 28 breakpoints requested` and `info breakpoints`, before going
  online.
- **When to stop:** the game back offline or the ErrorViewer, then close it normally. If nothing new arrives for
  3 minutes after the IssueToken hit, consider it not completed.
- **What it would show:** whether IssueToken's Finish was called and its operation set processed (completion), and
  the order relative to BCAT. **Not** the status, and not authentication.

## Update 2026-12-04 (night, capture4): gdb ended early again; instrument limitation identified

Capture: `/var/home/dlima/pokev-validation/gdb-order/capture4-20261204-140711.log`, authorized by the user.
- Attached to the game already open (same process as capture3).
- Confirmed before the attempt: 28 `Breakpoint N at` lines, `READY 28 breakpoints requested`, the
  `info breakpoints` table (28 rows), 0 hits.
- Label-only; nothing else was read.

Observed, in full and in order:
1. `HIT it.PrepareAsyncRaw[0] f_700011f704` (PrepareAsyncIssueTokenRaw)
2. `HIT it.reader_create[0] f_700012c9ec` (the IssueToken reader factory)

The log then ends with `[Switching to thread …]`. gdb exited with code 0, and **the game process kept running**:
when checked it was in state S, with no gdb attached.

Facts:
- In this run the game prepared an IssueToken call and created its reader.
- **Not observed:** StartCall, ReadInitialMetadata, `Finish`, any entry of the two operation sets, BCAT, the error
  queue, `ShowError`.
  - These are absent because the capture ended. That is **not** evidence that they did not happen.
- The same truncation, mid-event and with no `exited` line, happened in capture2 and capture3. The game outlives gdb,
  so the endings were gdb's, not the game crashing. This corrects the earlier unknown "crash, hang, or gdb?".

Cause (inference, consistent with all three logs):
- In `gdb -batch`, the script's final `continue` returns as soon as a breakpoint stop happens, especially with stops
  on several threads at once. gdb then finishes the script and detaches.
- Breakpoint commands that `continue` do not keep a batch session alive.

Fix for any future capture (not run):
- Use `dprintf *ADDR,"HIT <label>\n"`, which prints and continues without handing control back to the script.
- Do not end with a single `continue`: keep the session in a loop (`while 1` / `continue` / `end`), or without
  `-batch`.
- Same label-only scope.

Unknowns: whether IssueToken got as far as `Finish` and completion; its status; authentication; the order relative to
BCAT in these runs.

## Update 2026-12-04 (night): label-only capture rebuilt with `dprintf`; validated on a local test process (not the game)

Tool: `/var/home/dlima/pokev-validation/gdb-order/capture_v5.sh PID MODULE ENTRIES LOG IDLE ARM_REGEX`.
- **How it prints.** One `dprintf *ADDR,"HIT <label> <symbol>\n"` per entry: a constant format with no arguments,
  using the module base from `/proc/PID/maps` plus `nm` offsets. Labels are checked to be plain text, so no format
  directive can slip in.
- **Control flow.** It runs `gdb -batch`, then `READY N breakpoints requested`, then `info breakpoints`, then one
  `continue`. A `dprintf` does not hand control back to the script, so hits do not end the session.
- **How it ends:** either the process exits (`CAPTURE END`), or the log stays idle for IDLE seconds after a line
  matching ARM_REGEX. In that case gdb is interrupted and `-batch` detaches, and the process keeps running.
- **Entries for the game:** `entries_v5.txt`, the same 28 points already approved in `order_v4.gdb`.

Validation: a local multithreaded test program (8 threads × 50 iterations × 2 functions). Its arguments hold a fake
marker `SECRET_TOKEN_MARKER` and the value 0x5ec7e7.
- **Test 1 (repeated hits, process exits):**
  - 800/800 hits (400 + 400);
  - gdb stayed attached until the program exited, then printed `[Inferior 1 … exited normally]` and `CAPTURE END`;
  - 0 occurrences of the marker or the value.
- **Test 2 (inactivity cutoff):** the program stays alive and quiet after its hits.
  - 800 hits;
  - with IDLE=8 s the capture ended after 16 s (`IDLE 8s after arm`);
  - gdb detached and the program kept running (state S);
  - marker absent.
- **Other output** besides the labels:
  - gdb's attach banner;
  - `Dprintf N at <address>` and the `info breakpoints` table (code addresses and the fixed format);
  - `[Switching to thread … (LWP …)]` and one line with the stopped frame (e.g. `clock_nanosleep`) at attach and at
    interrupt.

  gdb itself, through ptrace, reads registers to attach, stop and resume. That cannot be avoided with gdb, and the
  script asks for none of them. The thread/frame lines are gdb's own output, not data from the game.

Not attached to the game; awaiting the user's confirmation.

## Update 2026-12-04 (night, capture5, dprintf): IssueToken prepared and its op-set vtable used, then BCAT

Capture: `/var/home/dlima/pokev-validation/gdb-order/capture5-20261204-141243.log`, authorized by the user.
- Confirmed before the attempt: `READY 28 breakpoints requested`, 28 `Dprintf` lines, the table, 0 hits.
- It ran until the game closed (`[Inferior 1 … exited normally]`, `CAPTURE END`): a complete capture, with no
  truncation this time.

Observed hits, in order:
1. `it.PrepareAsyncRaw[0]` (`f_700011f704`, PrepareAsyncIssueTokenRaw)
2. `it.reader_create[0]` (`f_700012c9ec`)
3. `it.opset_vt_b08[3]` (`d5a8`), `[6]` (`d670`), `[4]` (`d618`), `[2]` (`d35c`), `[7]` (`d888`), `[4]`, `[2]`
4. `bcat.sync_job[0]` ×2
5. `bcat.sync_done_callback[0]`

Not hit at any point:
- the reader vtable 0x7004389ad0 (`cc58`, `cd40`, `cf3c`, `cf9c`, `cffc`);
- the second op-set vtable 0x7004389b58;
- `AsyncRaw`;
- the error queue and `ShowError(variant)`.

Facts:
- An IssueToken call was prepared, and functions from the IssueToken-specific vtable 0x7004389b08 ran seven times
  **before** the BCAT job. This is the first observed order of IssueToken relative to BCAT: IssueToken first.
- The entries of 0x7004389ad0, which the earlier analysis took to be StartCall/ReadInitialMetadata/`Finish`, were not
  hit.

Limits:
- The vtable entries were labelled from layout, not proven. Which b08 slot is StartCall, `Finish`, FillOps or
  FinalizeResult is **not established**. "`Finish` was called" and "the operation set was completed" cannot be
  stated or ruled out from this capture. The earlier label of 0x7004389ad0 as the reader may be wrong.
- No status, response or authentication result can be inferred. Neither the call's progress nor the return to
  offline shows that the server accepted or refused the token.
- `ShowError` was not hit in this run. Whether the ErrorViewer appeared on screen was not reported.

## Update 2026-12-04 (night): what the capture5 hits mean (static analysis, no new run)

Capture analysed: `/var/home/dlima/pokev-validation/gdb-order/capture5-20261204-141243.log` (the dprintf run; the only
capture5 file). Other captures are not mixed in.

Vtable structure (relocations): 0x7004389ad0, 0x7004389b08 and 0x7004389b58 are **one vtable group** of the same
IssueToken-specific object. Each part starts with offset-to-top and RTTI, then its entries. 0x7004389b08 is a
gRPC `CallOpSet` operation-set vtable: after the 2 destructors, slots [2]..[7].

Slots identified from their bodies in the generated code:

| Slot | Function | Body | Name |
|---|---|---|---|
| [2] | `d35c` | checks the "interception done" flag (+0x130); if set, releases the call reference and returns; otherwise runs each operation's finish step | `FinalizeResult` |
| [3] | `d5a8` | clears +0x130, takes a call reference through the gRPC core interface (GOT 0xb08, slot +0x118), prepares the operations | `FillOps` |
| [4] | `d618` | `return this->+0xf0` | `core_cq_tag` |
| [5] | `d620` | sets per-operation "hijacked" flags (+0x8, +0x38, +0x68, +0x70, +0x99, +0x145, +0x146); not hit | `SetHijackingState` |
| [6] | `d670` | builds the operation array on the stack (0x200) and calls the core to start the batch | `ContinueFillOpsAfterInterception` |
| [7] | `d888` | sets +0x130 = 1 and hands the tag back to the completion queue through the core (interface slot +0x20) | `ContinueFinalizeResultAfterInterception` |

What the observed order means:
1. `[3] FillOps`, `[6] ContinueFillOps`, `[4] core_cq_tag`: the batch was **started** (start_batch).
2. `[2] FinalizeResult`: the completion queue **delivered the completed batch** (first pass).
3. `[7] ContinueFinalizeResult`, `[4] core_cq_tag`, `[2] FinalizeResult`: the second pass. With +0x130 set, it returns
   the tag to the application's completion-queue consumer.

All of this happened **before** `bcat.sync_job`. It is gRPC's normal two-pass finalisation.

Inferences:
- From the flags set in `SetHijackingState`, this `CallOpSet` holds about six operations. That fits the combined unary
  set (send initial metadata, send message, close, receive initial metadata, receive message, receive status), which
  is used when `ReadInitialMetadata` is not called separately. Then 0x7004389b58 (the separate finish set, not hit)
  would not be used.
- In gRPC a batch with "receive status" completes only once the call has ended. So **the IssueToken RPC very likely
  finished** (OK or error) before BCAT.
- `Finish` (in 0x7004389ad0, not hit) may have been inlined or devirtualized in the caller; not verified.

Still unknown:
- The status (OK or error) and acceptance by the server. **Authentication is not proven.**
- Which game code consumes the returned tag (the generic CQ consumer is not resolved).

The next marker that can be observed with labels only (identified, not run):
- `f_700012ad6c` is `CallOpRecvMessage<R>::FinishOp`, called from `FinalizeResult` (call 0x700012d454) and from
  0x700012dcec/0x700012a8cc, so it may be shared by response type.
- It calls `f_700012ae70` (deserialization of the response) **only** when a response message arrived and the batch
  status is ok. Otherwise it takes the "no message" branch (0x700012ae00).
- A label-only hit on `f_700012ae70` bracketed between the IssueToken `FinalizeResult` hits would mean a **response
  message was received**. In unary gRPC that normally happens only with status OK.
- It still would not prove the token's content or validity, or the NPLN session.
- Both symbols exist in `lasgame.so` (`nm`).

## Update 2026-12-04 (night, capture6): the IssueToken response message was received and deserialized

Capture: `/var/home/dlima/pokev-validation/gdb-order/capture6-20261204-141947.log`, authorized by the user.
- Confirmed before the attempt: `READY 30 breakpoints requested`, 30 `Dprintf` lines, the table, 0 hits.
- Label-only. It ran until the game closed (`exited normally`, `CAPTURE END`).

Observed hits, in order:
1. `it.PrepareAsyncRaw[0]`
2. `it.reader_create[0]`
3. `b08[3] FillOps`, `b08[6] ContinueFillOps`, `b08[4] core_cq_tag`
4. `b08[2] FinalizeResult` (first pass)
5. **`rm.FinishOp` (`f_700012ad6c`)**
6. **`rm.Deserialize` (`f_700012ae70`)**
7. `b08[7] ContinueFinalizeResult`, `b08[4]`, `b08[2] FinalizeResult` (second pass, tag back to the game)
8. `bcat.sync_job` ×2
9. `bcat.sync_done_callback`

Facts:
- The receive-message step and the deserializer ran exactly once, inside the first `FinalizeResult` pass of the
  IssueToken batch, before BCAT.
- In the code, `FinishOp` calls `f_700012ae70` only when a response message is present and the batch status passed to
  it is ok. So **the game received and processed a response message for IssueToken**.
- `ShowError` and the error queue were not hit in this run.

What it does not prove:
- That the deserialization succeeded (its return value was not read).
- That the token is valid or was accepted for later use, or that an NPLN session exists.
- That NPLN authentication, matchmaking or multiplayer work.
- In unary gRPC a response message normally comes with status OK. That is an inference; the status was not read.

Unknowns:
- What the game does with the result after the tag returns. It goes on to the BCAT sync (`0x27a` → failure),
  which earlier runs tie to the ErrorViewer and the return to offline.
- Whether, with a valid BCAT, the flow would reach matchmaking.

## Update 2026-12-04 (late night): what happens after `rm.Deserialize` (static analysis, no new run)

Facts (generated code plus host disassembly of the player's `lasgame.so`):
- **What `f_700012ae70` does.** It is the response deserializer for gRPC (`GenericDeserialize` pattern):
  1. it sets up a reader over the received buffer (`f_70001246b8`, `f_70001247e0`);
  2. it calls the generic protobuf parse `f_700042d26c` (call at guest 0x700012b064);
  3. it tests bit 0 of the result, which is a bool.
- **Its branches:**
  - **Parse true:** jumps to `L_700012b390`, which finishes and copies the status out. That block is **also**
    reached at the end of the failure path (line `goto L_700012b390` from 0x7000…b3xx), so it is a join point, not
    proof of success.
  - **Parse false:** falls through. It calls the message's virtual +0x38 (its type name) and builds a
    `Status(code 13 = INTERNAL, …)`. This is the parse-failure path. **Only** this path reaches the fall-through
    instruction.
  - **No buffer** (`L_700012af00`): builds another INTERNAL status, with a fixed 0x14-character message.
- **The caller.** `f_700012ad6c` (`CallOpRecvMessage::FinishOp`) turns the returned status into the batch's ok bool
  (`code == 0`). The application then gets the tag back through the second `FinalizeResult`.
- **The game's consumer of that tag** (generic CQ loop → game handler) was not resolved statically.
- **In the host binary** (`lasgame.so`, sha256 prefix recorded at capture time):
  - the parse is called at `f_700012ae70+0x5f5`;
  - `testb $1` / `jne` at **`+0x604`** (both outcomes pass here);
  - the fall-through at **`+0x60a`** (parse failed only).

Can labels alone show which path ran? **Yes, for the parse result only:**
- Two label-only breakpoints, `ds.parse_branch` at `f_700012ae70+0x604` and `ds.parse_failed` at `+0x60a`.
- `parse_branch` with no `parse_failed` after it means the protobuf parse returned true.
- `parse_failed` means it returned false.
- Nothing is read. The offsets are valid only for this `lasgame.so`; re-check them with `objdump` before any
  capture.

What it still would not show:
- The RPC's gRPC status (a separate receive-status operation).
- The meaning of the response fields (an application error inside the message is possible).
- Whether the token is valid or accepted, or an NPLN session.

Still the case: in the flow tested, the game goes on to the BCAT sync, the runtime ends it with `0x27a` (an honest
failure: there is no BCAT content), and the earlier runs end in the ErrorViewer and a return to offline.
**BCAT blocks this flow before any matchmaking call.** No `Matchmaker`/`GameSessionService` entry was hit in
capture3.

## Update 2026-12-04 (late night, verification): deserializer branches checked in the exact binary; Matchmaker correction

Binary: `/var/home/dlima/.local/share/pokev-recomp/extracted/lasgame.so`, SHA-256 prefix `b448d2f7d0b71942`
(checked). `f_700012ae70` starts at file offset 0x541e8f0. Disassembled with `objdump`; nothing was attached or run.

Facts (host disassembly):
- **The "no buffer" path** (guest `L_700012af00`) starts at **`+0x227`** (0x541eb17). Its only entry is the
  `je` at +0x10b (0x541e9fb, buffer pointer zero).
  - It writes the INTERNAL status (code 0xd, a 0x14-byte message) and jumps (`jmp` at 0x541ebb6) to the epilogue at
    0x541f890, which ends in `ret`.
  - It **does not** call the parser and does not pass through +0x604. In the guest code, too, it goes
    `L_700012b1ec` → `return`.
- **The parse.** It is called at `+0x5f5` (`call f_700042d26c`). The next instructions are `mov` at +0x5fa, then
  `testb $1` at +0x601, then `jne` at **`+0x604`**, which goes to +0x72b (0x541f01b, the join with the guest
  `L_700012b390`).
  - There is no jump into the 0x541eeea–0x541eef4 range from anywhere in the function. The only nearby jump target
    is 0x541eec1 (the start of the block that leads into the call).
  - So **+0x604 is reached only after the parser returns**.
- **`+0x60a`** (0x541eefa) is the `jne` fall-through: reached **only when the parse returned false**. It leads to the
  INTERNAL "parse failed" status.

What each hit would prove (label-only):

| Hit | Meaning |
|---|---|
| `+0x227` | the response had no buffer (the parser was not run) |
| `+0x604` | the parser ran and returned |
| `+0x604` with no `+0x60a` in the same pass | the protobuf parse returned true |
| `+0x60a` | the parse failed |

None of these shows the gRPC status, application errors inside the message, token validity or NPLN
authentication. The offsets are valid only for this SHA-256; re-check them before any capture.

**Correction (supersedes the previous entry's Matchmaker sentence):** "no `Matchmaker`/`GameSessionService` entry was
hit in capture3" is not evidence.
- capture3 was cut short by gdb.
- The complete captures that included IssueToken (capture5, capture6) did not watch the Matchmaker or
  GameSessionService methods.
- The flow observed reached BCAT after IssueToken. Matchmaking calls have **not** been conclusively ruled out.

Proposed minimal capture (not prepared to run; addresses must be re-checked against the SHA-256 first):

| Label | Point |
|---|---|
| `it.PrepareAsyncRaw` | `f_700011f704` |
| `it.FinalizeResult` | `f_700012d35c` |
| `rm.FinishOp` | `f_700012ad6c` |
| `rm.Deserialize` | `f_700012ae70` |
| `ds.no_buffer` | `f_700012ae70+0x227` |
| `ds.parse_returned` | `f_700012ae70+0x604` |
| `ds.parse_failed` | `f_700012ae70+0x60a` |
| `bcat.sync_job` | `f_7002adac84` |

- The script would need to accept `symbol+offset`; it still prints only the fixed label.
- Optionally add the 30 + 33 Matchmaker/GameSessionService method entries from `v3_entries.json`, to settle the
  matchmaking question in the same run.

## Update 2026-12-04 (late night): capture7 prepared and validated (not attached)

Tool: `/var/home/dlima/pokev-validation/gdb-order/capture_v7.sh`. It is `capture_v5` plus `symbol+0xOFF` entries.
It refuses to start on any of these:
- an offset outside its function (checked against the next `nm` symbol);
- a duplicate address;
- a duplicate label;
- a label that is not plain text.

Still dprintf with a constant label only.

Entries: `entries_v7.txt`, **142** in total.
- **8 core points:**

  | Label | Point |
  |---|---|
  | `it.PrepareAsyncIssueTokenRaw` | `f_700011f704` |
  | `it.FinalizeResult` | `f_700012d35c` |
  | `rm.FinishOp` | `f_700012ad6c` |
  | `rm.Deserialize` | `f_700012ae70` |
  | `ds.no_buffer` | `f_700012ae70+0x227` |
  | `ds.parse_returned` | `f_700012ae70+0x604` |
  | `ds.parse_failed` | `f_700012ae70+0x60a` |
  | `bcat.sync_job` | `f_7002adac84` |

- **134 Matchmaker/GameSessionService points:**
  - all 132 mapped method entries: GameSession 47 stub + 61 async_cb, Matchmaker 11 stub + 13 async_cb, each label
    unique (`#n`);
  - 2 vtable slots with no RpcMethod offset pattern (`f_700051a2d4`, `f_700055ca04`), labelled
    `unidentified_slot`; possibly the streaming methods.
- The "30 + 33 = 63" given in the previous entry was wrong; the full mapped set is used.
- **Left out on purpose:** destructors and the `async()` accessors.

Offline validation against `lasgame.so` (SHA-256 prefix `b448d2f7d0b71942`, checked):
- 142 entries, 142 distinct addresses, 142 distinct labels, every offset inside its function;
- `objdump` shows `+0x227` (0x541eb17), `+0x604` (0x541eef4, `jne`) and `+0x60a` (0x541eefa) as instruction starts.

Validation on a local test process (4 threads × 100 calls; a fake secret marker in the arguments):
- function entry 400, `+offset` test 400, odd branch 200, even branch 200: the branch counts are exactly right;
- marker absent from the log; `READY 4` and `CAPTURE END` present;
- an offset outside the function and a duplicate address are both refused before gdb starts ("entry validation
  failed").

How to read the result:
- A method hit means only that the method was called.
- `ds.parse_returned` with no `ds.parse_failed` after it means the protobuf parse succeeded. It is not authentication.
- A complete capture with no matchmaking hit rules out only calls through these entries, in the flow observed.

Waiting for the user's confirmation before attaching.

## Update 2026-12-04 (late night, capture7): IssueToken response parsed; no Matchmaker/GameSession entry called

Capture: `/var/home/dlima/pokev-validation/gdb-order/capture7-20261204-144321.log`, authorized by the user.
- `lasgame.so` SHA-256 prefix `b448d2f7d0b71942` was re-checked before the attach.
- The first attach attempt (log `capture7-20261204-144239`) stopped before gdb started: the label check rejected
  `#` in the labels. Nothing was attached. The labels were changed to `-n` and validated again.
- Confirmed before the attempt: 142 `Dprintf` lines, `READY 142 breakpoints requested`, the table (142 rows), 0 hits.
- Label-only. It ran until the game closed (`exited normally`, `CAPTURE END`).

Observed hits, in full and in order:
1. `it.PrepareAsyncIssueTokenRaw`
2. `it.FinalizeResult`
3. `rm.FinishOp`
4. `rm.Deserialize`
5. **`ds.parse_returned`**
6. `it.FinalizeResult`
7. `bcat.sync_job` ×2

Not hit:
- `ds.no_buffer` and `ds.parse_failed`;
- any of the 134 Matchmaker/GameSessionService entries.

Facts:
- The parser ran and returned true: the `+0x604` hit with no `+0x60a`, and the no-buffer path excluded. **The protobuf
  parse of the IssueToken response succeeded.** This is not proof of authentication: the gRPC status, application
  fields and token validity are unknown.
- In this complete run, **no Matchmaker/GameSessionService method was called through the 134 watched entries**
  between the title screen and the game closing. The flow went IssueToken → BCAT sync.
  - This rules out only those entries, in the flow observed. Other call paths are not excluded.

Inference:
- After a parsed IssueToken response, the game's next observed online step is the BCAT sync, which fails with
  `0x27a` (no content) and leads to the ErrorViewer and offline in earlier runs. Matchmaking is not reached in this
  flow, consistent with BCAT blocking it. Causality between the BCAT failure and the absence of matchmaking is not
  proven.

## Update 2026-12-04 (late night): IssueToken response type and consumer, static analysis (no run, no gdb)

Facts (`main` strings and generated code):
- **No protobuf descriptors or type names for the NPLN messages.** The only `auth` strings are the 8 method paths.
  The `nn.npln.auth.v1.*` patterns find no message name, so the response class name (e.g.
  `IssueTokenResponse`) and **its field names and numbers are not in the binary**. This is protobuf-lite, parsed
  through the generic `f_700042d26c` and the message's virtual parse.
- **Other strings:**
  - A bare `IssueToken` string at 0x7003b164e7 has no adrp/add reference in the generated code, so its use is
    unknown.
  - `access_token` and `expires_in` are referenced by `f_70001f12d0` (main_069, NPLN-library region), and
    `access_token` also by `f_70001ec394`, `f_7000aa9500` and `f_7000b4059c`. These look like JSON/OAuth-style
    fields. **No link to the IssueToken protobuf response was found.** Do not treat them as its fields.
- **The response object and its consumer are not resolved statically.**
  - The `R*` passed to `Finish` and the tag are supplied by the game code that calls `PrepareAsyncIssueTokenRaw`
    through vtable slot +0x70. That call site was not resolved: several candidates.
  - The completion queue returns the tag to a generic loop.
  - So which fields the game reads and which branches depend on them are **unknown**.
- **The gRPC status** comes from a separate receive-status operation in the same `CallOpSet`. Its finish step was not
  identified, and no conclusion about OK is drawn from the successful parse.

What the successful parse (capture7) shows: bytes arrived as the response message and the protobuf-lite parse
returned true. It does **not** show:
- the status;
- what is in the fields;
- that the game accepted the response;
- that the token is valid;
- NPLN authentication.

Is BCAT a gate for matchmaking?
- **Not proven statically.** No code path was found that links the BCAT job (`0x7002adac84`) or its callback to
  the matchmaking stubs.
- The order IssueToken → BCAT, with no matchmaking entry, is an observation of this flow only. The online-connect
  flow continues to BCAT, and BCAT's failure ends it in the ErrorViewer. Whether a successful BCAT would lead to
  matchmaking is **unknown**.

Evidence still needed before claiming NPLN authentication:
1. The IssueToken gRPC status is OK. This could be shown label-only with a breakpoint on the status-code branch in
   the receive-status finish step, if it can be identified as was done for the parser.
2. The game's own handler takes its success branch for the response.
3. A later RPC that needs the token (gamesync or matchmaking) completes with OK.

Until then: transport, TLS, an IssueToken request, and a parsed response are confirmed. Authentication is not.

## Update 2026-12-04 (night): status finish and IssueToken call site found (static only; no run, no gdb)

Binary checked: `lasgame.so` SHA-256 prefix `b448d2f7d0b71942`. Generated code: `/tmp/pokev-net-validation/gen/main`.

Facts:
- **Receive-status finish = `f_7000123ce8`** (`CallOpClientRecvStatus::FinishOp` pattern).
  - It is called by the IssueToken reader's `FinalizeResult` (`f_700012d35c`) at guest 0x700012d460, right
    after `rm.FinishOp` (0x700012d450).
  - It is shared: 156 call sites (one per `CallOpSet` instantiation).
  - It reads the received status code (+0x28 of the op) and branches on zero:
    - **zero (OK):** builds an empty `Status` (code 0, empty message and details);
    - **non-zero:** reads the error message and details and builds `Status(code, …)`.
- **Host branch, in this exact binary** (`f_7000123ce8` at file 0x5407800):

  | Point | Address | What it is |
  |---|---|---|
  | `+0xf1` | 0x54078f1 | `test %rax,%rax; je +0x153` (the zero test) |
  | `+0x153` | 0x5407953 | **status == 0 (OK)**. Only entry: that `je`. |
  | `+0xf3` | 0x54078f3 | **status != 0 (error)**. Only entry: the fall-through, no jump targets it. |

  - Early exits at +0xc2/+0xd3 (no status object / already finalized) go to +0x98f. That point is also a normal
    join after a dispatch, so it is not exclusive and must not be labelled as a path.
- **Proven call site of `PrepareAsyncIssueTokenRaw` = `f_7000107ef8`.** It is the only direct call to `f_700011f704`
  in the generated code (guest 0x7000107f60; the vtable slot is +0x70). In it:
  - it allocates 0x198 bytes through an allocator vtable and constructs it with `f_7000171f50` (likely the
    ClientContext; inferred from the size and the argument position);
  - it calls Prepare with stub = `[this+0x40]` (the slot where `f_70000fd1f8` stores the Auth stub from `NewStub`
    `f_700011e960`), context = that object, request = argument 1, CQ = `[[this+8]+0x150]`;
  - it allocates a 0x58 object whose vtable is 0x7004386a28 (via GOT 0x70046cbac0; entries 0x70000fdbc8,
    0x70000fdbf0, 0x70000fdc20, 0x70000fdc2c, 0x70000fdfb4, 0x70000fe050, …) and initialises it with
    `f_7000146ff8`. This is a **candidate** tag/completion handler, not proven.
  - Its callers are at 0x7000104e9c and 0x700010c7c8.
- **The game's consumer of the response** (which fields it reads, its success/error branches) is still **not
  resolved**. The 0x58 handler's methods are the next things to read.

Can a label-only capture tell OK from error?
- **Yes:** dprintf at `f_7000123ce8+0x153` (`st.ok`) and `+0xf3` (`st.error`). Neither the code nor any register is
  read; which instruction executes is the evidence.
- **Limit:** the function is shared by every unary gRPC call, and dprintf records neither the caller nor the
  thread. Attribution to IssueToken rests only on order: the hit falls between `rm.FinishOp` and the second
  `it.FinalizeResult`.
  - That is clean only if no other unary RPC completes in that window.
  - To check this, add the 81 method entries (the v3 set) so any concurrent RPC would show up.
  - If another RPC interleaves, the result is ambiguous and must be reported as such, not resolved by reading
    the stack.
- **What `st.ok` would show:** the gRPC status of the response batch is OK. It would **not** show the meaning of the
  response fields, token validity or authentication.

BCAT (re-stated, superseding any stronger wording earlier in this document):
- **Observed:** IssueToken (parsed) → BCAT sync, and no Matchmaker/GameSessionService entry among 134 in capture7.
  That covers only those entries and that flow. capture3's missing hits are not evidence (the capture was cut short).
- **Hypothesis, not proven:** BCAT failure (`0x27a`) blocks the flow before matchmaking. No code path between the
  BCAT callback and the matchmaking stubs has been found.

Minimum evidence before claiming NPLN authentication:
1. `st.ok` attributed to IssueToken (order clean);
2. the game's response handler taking its success branch (needs the consumer resolved);
3. a later RPC that needs the token completing OK.

## Update 2026-12-04 (night): capture8 prepared (IssueToken gRPC status branch, label-only), not attached

Binary re-checked: `lasgame.so` SHA-256 prefix `b448d2f7d0b71942`. Every offset below is an instruction start in
`objdump`.

Facts (static):
- **`f_700012d35c` (FinalizeResult) is IssueToken-only.**
  - Its only reference is the `CallOpSet` vtable slot 0x7004389b28.
  - That vtable comes from the reader factory `f_700012c9ec`, whose only callers are Auth's `AsyncIssueTokenRaw`
    (`f_700011f674`), `PrepareAsyncIssueTokenRaw` (`f_700011f704`) and the callback-API IssueToken (`f_700011f5a0`,
    via `f_700012c72c`).
  - So its single call to the shared status finish is IssueToken's own.
- **That call, in the host binary:**
  - `call f_7000123ce8` at `f_700012d35c+0x2f1` (0x5425b51);
  - the return point at `+0x2f6` (0x5425b56). No jump targets it.
- **Shared finish branches** (`f_7000123ce8`):
  - `+0xf3` (0x54078f3): status non-zero, reached only by the fall-through;
  - `+0x153` (0x5407953): status zero, reached only by the `je` at +0xf1.

Attribution:
- Proximity in time is not used.
- gdb runs all-stop, so the dprintf log is the global order of hits.
- A window `it.status_call` … `it.status_return` is **ATTRIBUTED** only if it holds exactly one `st.entry` and
  exactly one `st.ok`/`st.error`.
- If another RPC's status finish interleaves, the window shows an extra `st.entry` or branch and is
  **INCONCLUSIVE**. It is then reported as such; the stack is never read to resolve it.

Files (`/var/home/dlima/pokev-validation/gdb-order/`):
- `entries_v8.txt`, 6 points:

  | Label | Point |
  |---|---|
  | `it.PrepareAsyncIssueTokenRaw` | `f_700011f704` |
  | `it.status_call` | `f_700012d35c+0x2f1` |
  | `st.entry` | `f_7000123ce8` |
  | `st.error` | `f_7000123ce8+0xf3` |
  | `st.ok` | `f_7000123ce8+0x153` |
  | `it.status_return` | `f_700012d35c+0x2f6` |

- `attribute_v8.py`: classifies the windows from the labels alone.
- The capture tool is still `capture_v7.sh`, unchanged.

Validation on test processes (not the game):
- **With three concurrent threads** calling the shared finish: 20 windows, all correctly flagged INCONCLUSIVE.
  There was no false attribution.
- **With no concurrency:** 20 of 20 ATTRIBUTED, matching the ground truth (10 ok, 10 error, alternating).
- In both runs: the secret markers never appeared in the log; `READY` and `CAPTURE END` were present.

What an ATTRIBUTED `st.ok` would show: the IssueToken batch's gRPC status was OK. It would not show:
- the meaning of the response fields;
- the token's validity;
- the game's acceptance;
- NPLN authentication.

Waiting for explicit authorization before attaching.

## Update 2026-12-04 (night, capture8): IssueToken gRPC status branch = OK (attributed, label-only)

Capture: `/var/home/dlima/pokev-validation/gdb-order/capture8-20261204-151852.log`, authorized by the user, one
attempt.
- `lasgame.so` SHA-256 prefix `b448d2f7d0b71942` re-checked before the attach.
- Confirmed before the attempt: `READY 6 breakpoints requested`, 6 `Dprintf` lines, a 6-row table, 0 hits.
- It ran until the user closed the game (`exited normally`, `CAPTURE END`). There was no idle cutoff.

Hits, in full and in order:
1. `it.PrepareAsyncIssueTokenRaw`
2. `it.status_call`
3. `st.entry`
4. **`st.ok`**
5. `it.status_return`
6. `st.entry`
7. `st.ok`

`attribute_v8.py`: `window 1: ATTRIBUTED st.ok (st.entry st.ok)`, windows: 1.

Facts:
- The window has exactly one status-finish entry and one branch, so with gdb running all-stop there was no
  interleaving. **The gRPC status of the IssueToken response batch was OK.**
- With capture7 (the protobuf parse succeeded), the IssueToken RPC completed with OK status and a parsable response
  message.
- **The trailing `st.entry` / `st.ok`** (hits 6–7) is another unary RPC's status finish, after IssueToken's window
  had closed. Which RPC it was is unknown (no method entries were watched in this capture). It is not attributed to
  IssueToken.

Not shown:
- the meaning of the response fields (an application-level error inside an OK response remains possible);
- the token's validity for later services;
- the game's handler accepting it;
- an NPLN session, matchmaking or multiplayer.

BCAT is unchanged: the observed flow continues to the BCAT sync, which fails with `0x27a`. That BCAT gates
matchmaking remains a hypothesis.

Next minimal evidence toward NPLN authentication:
1. Resolve the game's response handler (the candidate 0x58 object, vtable 0x7004386a28) and its success/error
   branches.
2. A later RPC that needs the token completing OK. The extra `st.ok` here could be one; identifying it needs the
   method entries in a capture.

## Update 2026-12-04 (night): the "0x58 handler" candidate is a shared_ptr control block, not the consumer (static only)

Facts (generated code; GOT relocation read from `main`):
- **Vtable 0x7004386a28** (GOT 0x70046cbac0) entries:

  | Entry | Function | Role (libc++ `__shared_ptr_emplace` with an allocator) |
  |---|---|---|
  | +0x00 | `f_70000fdbc8` | destructor |
  | +0x08 | `f_70000fdbf0` | deleting destructor (both reset the vtable, then `f_7000147104` on +0x20) |
  | +0x10 | `f_70000fdc20` | `__on_zero_shared`: calls the virtual destructor of the payload at +0x20 |
  | +0x18 | (none) | |
  | +0x20 | `f_70000fdc2c` | `__on_zero_shared_weak`: frees 0x58 bytes (align 8) through the allocator held at +0x18 |

  The entries after +0x28 (`f_70000fdfb4`, `f_70000fe050`, …) belong to the next vtable in the data.
- **The construction in `f_7000107ef8`** matches `allocate_shared`: it allocates 0x58 bytes through the allocator
  vtable +0x10, stores {vtable, 0} at +0 and {0, allocator} at +0x10, then constructs the payload at +0x20 with
  `f_7000146ff8(…, 2)`.
- **So the 0x58 object is a reference-counted holder, not the IssueToken response handler.** The previous
  "candidate handler" is **refuted**.
- **The payload constructor and the other helpers are generic NPLN-client plumbing:**

  | Function | Spread |
  |---|---|
  | `f_7000146ff8` (payload constructor) | called from 17 files |
  | `f_7000147264` | 53 callers |
  | `f_7000147984` | generic |

  - The remaining callees of `f_7000107ef8` (`f_7000108460`, `f_700010828c`, `f_70001085e8`) only dispatch
    through slots +0x10 and +0x18 (allocator, release).
  - The reader's StartCall and Finish, and the completion callback, are reached through this generic async
    framework, by runtime dispatch.
- **Not resolved statically:** the game-level consumer of the IssueToken response, the fields it reads, and its
  success/error branches. Following it needs the runtime type of the `shared_ptr` payload, which static xrefs
  cannot give.

The second `st.ok` (capture8):
- It cannot be tied statically to one RPC. The status finish `f_7000123ce8` has 156 direct call sites (one per
  `CallOpSet` `FinalizeResult` instantiation), and dprintf recorded no caller.
- **Smallest label-only capture to identify it** (proposed, not prepared): dprintf on the 156 call instructions to
  `f_7000123ce8`, each labelled with its containing function, plus `st.ok`/`st.error`. Map each containing
  `FinalizeResult` statically to its method (through its `CallOpSet` vtable → reader factory → stub method, as was
  done for IssueToken). The same window rule applies: a call label, then exactly one branch, then nothing
  interleaved.
  - The return points are also needed for clean windows (156 more), or the method-entry set (81) as a
    cross-check.

Conclusions stay as before:
- IssueToken returned a parsable response with gRPC status OK.
- Unknown: the meaning of the response, the game's acceptance of it, the token's validity, an NPLN session,
  matchmaking.
- BCAT `0x27a` blocking matchmaking is a hypothesis.

Next evidence for NPLN authentication: a later token-bearing RPC completing OK. Identifying the second `st.ok`
(above) is the cheapest route, if that RPC requires the IssueToken credential. That requirement would have to be
shown separately.

## Update 2026-12-04 (night): triage of the 156 callers of the status finish `f_7000123ce8` (static only)

Method (no run, no gdb):
1. Collect the direct calls in the generated code.
2. For each containing function, read its vtable slot from the `main` relocations.
3. Take the nearest vtable base and its GOT entry.
4. Find the functions that load that GOT entry (the reader/`CallOpSet` factories).
5. Find their callers among the 547 mapped stub/async_cb method entries (`bps_all.json`).

Result saved as `/var/home/dlima/pokev-validation/gdb-order/status_finish_map.json`.

Check: for the IssueToken `FinalizeResult` `f_700012d35c` the procedure gives exactly `auth.IssueToken`, which agrees
with the earlier manual trace.

Facts:
- **156 call sites in 156 distinct functions, one call each.** Each is a `CallOpSet::FinalizeResult` instantiation,
  and each sits in exactly one vtable slot.
- **125 sites map to exactly one method:**

  | Service | Sites | Notes |
  |---|---|---|
  | mm | 42 | |
  | gamesync | 27 | 9 methods, 3 sites each; includes gamesync's own **IssueToken** and **RefreshToken** |
  | timber | 21 | 7 methods |
  | auth | 20 | CreateUser, IssueAnonymousUserToken, IssuePrearrangedUserToken, **IssueToken**, ListUsers, RefreshAnonymousUserToken, RefreshToken |
  | ugcstore | 15 | 5 methods |

  - auth.IssueToken: 3 sites (`0x700012a7d8`, `0x700012d35c`, `0x700012dc70`), one per `CallOpSet` shape.
- **31 sites are ambiguous.** Their response type is shared, so one instantiation serves several methods: Cancel*/
  Delete*/Rollback (probably an empty response), the Track*/streaming family, the Competition families. Two
  generic ones (`0x7000127ce8`, `0x7000139aac`) reach over 100 factories; they are probably the shared
  blocking-call path.

The second `st.ok` of capture8 cannot be tied to a method statically:
- That capture recorded no caller, and any of the 156 could have produced it.
- The mm-unique sites are less likely (no mm entry was hit in capture7), but capture7 and capture8 are different
  runs, so this is an inference, not an exclusion.
- No code evidence was looked for, or is claimed, that the second RPC carries the IssueToken credential.

Smallest label-only capture to identify a later status (proposed, not prepared):
- **158 points:** dprintf on the 156 call instructions to `f_7000123ce8` (label = containing function), plus
  `st.ok` (+0x153) and `st.error` (+0xf3).
- **Return points are not needed.** `f_7000123ce8` has no other caller, so every entry is preceded by its call
  label.
- **Rule:**
  - a call label followed directly by one branch label → ATTRIBUTED to that function's method (or method set,
    for the 31 ambiguous sites);
  - two call labels before a branch → INCONCLUSIVE. This also covers the early-exit path, which produces no
    branch label.
- **No smaller set exists that is still sound.** The method-entry set (547) is larger and does not show the
  status; a subset of call sites would leave unlabelled finishes that could be mis-attributed.
- For an ambiguous site, separating the methods would need their method-entry labels added.

Unchanged:
- IssueToken: a parsed response, gRPC status OK.
- **Unknown:** the response meaning, the game's acceptance, the token's validity, an NPLN session, matchmaking.
- BCAT `0x27a` as the matchmaking gate remains a hypothesis.
- **NPLN authentication is not claimed** until a later RPC shown in code to use the IssueToken credential completes
  OK.

## Update 2026-12-04 (night): capture9 prepared (status of every unary RPC, label-only), not attached

Binary: `lasgame.so` SHA-256 prefix `b448d2f7d0b71942` (re-checked).

Files (`/var/home/dlima/pokev-validation/gdb-order/`):
- **`entries_v9.txt`, 159 points:**
  - 156 call instructions to `f_7000123ce8`, one per `FinalizeResult` (all direct `call`; labels
    `c.<function>.<method>`, or `.multi` for the 31 shared ones);
  - `st.error` +0xf3 and `st.ok` +0x153;
  - **`st.exit` +0xa21**, the function's single `ret`; the only other exit is an abort trap.
- **Why `st.exit` was added** (one point, not 156 return sites): the early-exit path produces no branch label.
  Without an exit marker, one early exit leaves a call open and makes every later status inconclusive. That was
  seen in the first validation.
- `attribute_v9.py` (classifier) and `status_finish_map.json` (method mapping).
- The capture tool is still `capture_v7.sh`.

Offline checks:
- 159 entries, distinct addresses and labels, each one an instruction start;
- each `c.` point is a `call <f_7000123ce8>`;
- nothing else reaches `f_7000123ce8`: no address constant in the generated code, no relocation to it, only the
  generic dispatch-table entry.

Classifier rule: **ATTRIBUTED** only for call → one branch → exit, with no other call label inside.
- call → exit with no branch: EARLY-EXIT (no status).
- Any overlap: every status of that run is INCONCLUSIVE.
- A `.multi` call is attributed to its method set, not to one method.
- This relies on gdb all-stop serialising the hits; pending simultaneous hits appear as overlap.

Validation on a test process (two callers, an early-exit case, secret markers in the arguments):
- **Quiet:** exactly the ground truth (A: 6 OK, 3 ERROR, 3 EARLY-EXIT; B: 12 ERROR).
- **With two concurrent threads:** overlapping runs are INCONCLUSIVE (59). The attributed results are consistent
  with the callers' possible outcomes.
- In both: no secret marker in the log; `READY` and `CAPTURE END` present.

What it can reveal: the OK/error category of the gRPC status for every unary RPC completed while attached,
per method (or method set).

What it cannot reveal:
- status codes;
- response content;
- token validity, or whether a call carries the IssueToken credential;
- streaming RPCs (they do not finish through these unary `FinalizeResult`s);
- overlapping completions (INCONCLUSIVE).

Waiting for explicit authorization before attaching.

## Update 2026-12-04 (night, capture9): the second OK status is `ugcstore.GetDocument`

Capture: `/var/home/dlima/pokev-validation/gdb-order/capture9-20261204-153216.log`, authorized by the user, one
attempt. The classification is in `capture9-20261204-153216.classified.txt`.
- Confirmed before the attempt:
  - `READY 159 breakpoints requested`;
  - 159 `Dprintf` lines and a 159-row table;
  - the gdb file has 156 `c.` labels plus `st.exit`, `st.ok` and `st.error` (`entries_v9.txt`, SHA-256 prefix
    `119502f5`; classifier `7ba44ed2`).
- It ran until the user closed the game (`exited normally`, `CAPTURE END`).

Hits, in full and in order:
1. `c.700012d35c.auth.IssueToken`, `st.ok`, `st.exit`
2. `c.70005a497c.ugcstore.GetDocument`, `st.ok`, `st.exit`

Classifier output:
- `1: ATTRIBUTED OK [auth.IssueToken]`
- `2: ATTRIBUTED OK [ugcstore.GetDocument]`

There were no overlaps, early exits, errors or `.multi` sites.

Facts:
- During the whole attempt, exactly two unary gRPC calls completed through the watched `FinalizeResult`s:
  1. auth.IssueToken (status OK, as in capture8);
  2. **`/nn.npln.ugcstore.v1.UgcStore/GetDocument` (status OK)**, after IssueToken. Its call site
     `f_70005a497c` maps to that single method (not a shared instantiation).
- No other unary RPC completed (including every Matchmaker/GameSession method) through these sites in this run.
  - This covers the observed flow only.
  - Streaming RPCs are not covered.

Not shown:
- whether GetDocument carries the IssueToken credential (no static evidence was looked for or found);
- its response content;
- whether the game accepted either response;
- an NPLN session, matchmaking or multiplayer.

**NPLN authentication is still not claimed.** It would need static evidence that the GetDocument call (or
another call completing OK) sends the IssueToken credential, for example its `ClientContext` metadata or call
credentials being set from the IssueToken result.

The BCAT `0x27a` failure is unchanged; that it blocks matchmaking remains a hypothesis.

## Update 2026-12-04 (night): does ugcstore.GetDocument carry an IssueToken-derived credential? (static only)

Correction of scope:
- `f_70005a497c` is GetDocument's `FinalizeResult` (the status-finish call site), not where the call is built.
- The call is built by **`f_700056dbdc`**, the only direct caller of the `PrepareAsyncGetDocumentRaw` variant
  `f_700059e824` (call at 0x700056dc44).

Facts (generated code, `main` strings and relocations):
- **`f_700056dbdc` has the same template as IssueToken's `f_7000107ef8`:**
  - a 0x198-byte object built by `f_7000171f50` (probably the `ClientContext`);
  - stub = `[this+0x40]`;
  - CQ = `[[this+8]+0x150]`.
  - **Neither wrapper adds metadata or credentials itself.**
- **An NPLN authentication-metadata class exists:** vtable 0x7004388418 (installed by `f_700010e95c`; GOT
  0x70046cbc88).

  | Slot | Function | What it does |
  |---|---|---|
  | +0x18 | `f_700010ebc8` | adds `npln-tenant-id` and `user-agent` only (strings 0x7003b1d55c, 0x7003b9639f) |
  | +0x20 | `f_700010ec40` | adds `uid` (0x7003b825d5) from a string field of its argument; builds the literal `bearer ` (lower case, immediates) and appends a second string field (+0x20 of the same argument); adds the result as **`authorization`** (0x7003b542ca); then adds `npln-tenant-id` |
  | +0x28 | `f_700010edfc` | a predicate: true only if the method path contains `.Auth/` (0x7003b2b69c) and one of six names from a table (via GOT 0x70046cbc90): CreateUser, IssueToken, IssuePrearrangedUserToken, RefreshToken, IssueAnonymousUserToken, RefreshAnonymousUserToken (strings 0x7003ad9049…0x7003b0f310). These are the methods that obtain tokens. Comparisons go through the PLT import `f_700343c620`. |

- **This design means:** token-issuing Auth methods get no `authorization` header; other methods get
  `authorization: bearer <credential>`.
  - **Not traced:** the dispatch that picks +0x18 or +0x20 from +0x28's result. Slot +0x10 `f_7000155194`
    (848 lines) is the likely place.
  - **Not traced:** how this object is attached to the ugcstore channel or calls (an interceptor, call
    credentials or a channel argument).
- **No code was found that copies a field of the IssueToken response into the `bearer` string's source.** The
  response type has no field names in the binary (protobuf-lite), and the consumer of the response is unresolved.

Result:
- **That GetDocument uses the IssueToken credential is NOT demonstrated.**
- **Inference (moderate):**
  - the NPLN client has per-call bearer authentication;
  - it exempts exactly the token-issuing Auth methods;
  - so a non-Auth call such as GetDocument is *designed* to carry `authorization: bearer …`.
- **Unknown:**
  - whether it did on this call;
  - whether the bearer value came from this run's IssueToken (it could be another flow, such as RefreshToken,
    a cached token, or a different credential);
  - whether the server checked it.
- An OK status from GetDocument does not by itself prove an authenticated call: the server's authorization policy
  for GetDocument is unknown.

A label-only way to narrow it (proposed, not prepared):
- dprintf at `f_700010ec40` (`md.bearer`) and `f_700010ebc8` (`md.noauth`), plus the two wrappers `f_7000107ef8`
  and `f_700056dbdc`.
- `md.bearer` between `f_700056dbdc` and GetDocument's status call, with nothing interleaved, would show that the
  bearer writer ran for that call.
- It would still not show where the bearer value came from. That needs the IssueToken response consumer traced
  statically to the field at +0x20 of `f_700010ec40`'s argument.

Separate question, unchanged: BCAT `0x27a` blocking matchmaking is a hypothesis. capture9 had no BCAT marker, so
it says nothing about BCAT.

## Update 2026-12-04 (late night): the NPLN auth metadata class is a gRPC client interceptor (static only)

Facts (generated code, relocations):
- **`f_7000155194` (slot +0x10 of vtable 0x7004388418) has the shape of `Interceptor::Intercept(methods)`.** It takes
  `x1 = methods` and calls `methods->vt[+0x10](0)`, which matches `QueryInterceptionHookPoint`: 0 is
  `PRE_SEND_INITIAL_METADATA` in gRPC's enum. It ends with `methods->vt[+0x18]`, which matches `Proceed`.
  - The writers call `methods->vt[+0x48]` before adding keys; in this reading that is `GetSendInitialMetadata`.
  - The vtable slot numbers are inferred from the gRPC layout, not from symbols.
- **Choosing the writer:**
  - **`this+0x70` (a byte flag) non-zero:** at the hook it calls `this->vt[+0x18]` (`f_700010ebc8`: tenant-id and
    user-agent, **no bearer**), with the tenant string at `[this+8]+0x58`, then Proceed.
  - **Flag zero:**
    1. `f_700015dcac([this+8])` returns a credential-holder object.
    2. `holder->vt[+0x20]` is a test.
    3. If true, `holder->vt[+0x38]` returns an object. If its first 32-bit word is 0, the code calls
       `this->vt[+0x20]` = **`f_700010ec40` (bearer writer)** with `credential = object+0x50` (the `{uid, token}`
       strings) and the tenant from `[this+8]+0x58`.
    4. **Otherwise** (no usable credential) it takes a long path: it allocates objects with vtables 0x700438b770
       and 0x700438b7c0 and GOT 0x70046cc0d8/e0/e8 classes. This is probably a deferred credential fetch, not
       traced.
  - The method predicate `f_700010edfc` (+0x28) is **not** called on these paths of `f_7000155194`. Where it is
    used (probably setting the `+0x70` flag per call, or when the interceptor is created) was not found.
- **How it attaches to UGC calls:**
  - The interceptor vtable is installed only by `f_700010e95c`, which has no direct callers (it is reached
    indirectly; probably the interceptor factory's create method).
  - GetDocument's wrapper `f_700056dbdc` and IssueToken's wrapper `f_7000107ef8` share the same channel/client
    template (`[this+0x40]` stub, `[[this+8]+0x150]` CQ).
  - **Not shown:** that the ugcstore channel was created with this interceptor factory.
- **Data chain from the IssueToken response to `object+0x50`:**
  - There is **no direct-call path** from the interceptor, `f_700015dcac` or the fetch-path callbacks
    (`f_7000156184`, `f_70001561a8`) to IssueToken's wrapper or its callers (`f_7000104664`, `f_700010c2f8`) within
    5 levels.
  - Any link is through virtual dispatch and cannot be resolved by static xrefs. **The chain is not proven.**

Inferences:
- The NPLN client authenticates calls with an interceptor.
- In auth mode it writes `authorization: bearer <token>` from a credential holder when one is available.
- Otherwise it takes a fetch path, plausibly the IssueToken flow. This is not proven.

Can label-only show that the bearer writer ran for GetDocument? **Partly.**
- **Proposed points** (not prepared):

  | Label | Point |
  |---|---|
  | `g.wrap` | `f_700056dbdc` entry |
  | `g.wrap_ret` | its return |
  | `ic.intercept` | `f_7000155194` entry |
  | `md.bearer` | `f_700010ec40` entry |
  | `md.noauth` | `f_700010ebc8` entry |
  | `ic.fetch` | the no-credential branch target |

- **Rule:** inside `g.wrap … g.wrap_ret`, exactly one `md.bearer`, with no other wrapper or intercept from
  another call → the bearer writer ran for GetDocument's initial metadata. Otherwise INCONCLUSIVE.
- **Limit 1:** this holds only if the interception runs synchronously inside the wrapper (StartCall on the same
  thread), which is not verified. If the interception happens outside the window, the result is inconclusive,
  not negative.
- **Limit 2:** it would show that the client *wrote* a bearer header, **not** the value's origin, and **not** that
  the server requires or accepted it. An OK status alone does not show authentication.

Minimum evidence still missing to attribute GetDocument's bearer to the IssueToken response, both static:
1. the virtual link from the credential holder (`f_700015dcac`'s object, `vt[+0x38]`, `+0x50`) to the code that
   stores a field of the IssueToken response there;
2. that the ugcstore channel uses this interceptor.

Separately, that the server accepted the credential is not observable from the client side without reading
response content. Out of scope.

## Update 2026-12-04 (late night): interceptor creation, the per-method flag, the credential store (static only)

Facts (generated code and relocations):
- **Interceptor factory: vtable 0x70043883f0** (GOT 0x70046cba40).

  | Slot | Function | Role |
  |---|---|---|
  | +0, +8 | `f_700010e90c`, `f_700010e92c` | destructors |
  | +0x10 | `f_700010e95c` | the create-interceptor method |

  - `f_700010e95c` builds the interceptor (vtable 0x7004388418), clears `+0x70`, then calls `f_7000155168`.
  - The factory is installed only by `f_70000fac10`, called from `f_70000fc9c8`. That is the channel builder,
    reached from `f_70000fc8c0` / `f_70026bcec8`; ancestors `f_70026bc64c` ← `f_70026bc640` and `f_70026bf654`.
- **The per-method flag is proven.** `f_7000155168` sets `this+0x70 = this->vt[+0x28](rpc_info->method)`, i.e.
  `f_700010edfc` on the method path (read from `[[this+0x18]+0x10]`).
  - The six token-issuing `.Auth/` methods → flag 1 → `f_700010ebc8` (no bearer).
  - **Every other method → flag 0 → the credential/bearer path in `f_7000155194`.**
- **Channel → clients:**
  - The Auth client constructor `f_70000fd1f8` and the UGC client constructor `f_7000574de0` are the same
    template. Each copies a config/channel argument with an identical layout (three `shared_ptr`s at +0, +0x10,
    +0x20 and a byte at +0x30), then calls NewStub.
  - The channel builder (`f_70026bcec8` → `f_70000fc9c8`) and the UGC client creator (`f_70026b702c`, called from
    `f_70009e24c8` / `f_7001d75b2c`) are **not** joined by direct calls. Both return or receive the config through
    objects.
  - **So whether the UGC client was given the channel built with this factory is not proven statically.**
- **The credential store:**
  - The holder is `[ctx+0xb8]` (a `shared_ptr`), read under a lock at `ctx+0xc8` (`f_700343c340`) by
    `f_700015dcac`. `ctx` is `[interceptor+8]`.
  - It is written by `f_700015dcac` itself (a refresh inside the getter) and by `f_700015e068`, and reset by
    `f_700015db9c` / `f_700015e1bc`.
  - Direct callers of the writers: `f_700010ffc0`, `f_7000155194`, `f_700015db9c`, `f_7000462d84`,
    `f_70001104e8`.
  - The `+0x50` `{uid, token}` strings belong to the object returned by `holder->vt[+0x38]`. The class that
    implements it, and the code that fills `+0x50`, were not identified (virtual).
- **The no-credential path and the callbacks:**
  - `f_7000156184` / `f_70001561a8` are slots of vtable 0x700438b7c0 (a callback object).
  - No direct-call path within 5 levels from them, from `f_7000155194` or from the credential writers to
    IssueToken's wrapper `f_7000107ef8` or its callers `f_7000104664` / `f_700010c2f8`.
  - The reverse holds too: the IssueToken side does not reach the writers.

Answers:
- **Does the UGC channel use this interceptor?**
  - **Not proven.** The factory is installed in the shared NPLN channel builder, and the UGC and Auth clients use
    the same constructor template and config layout. That makes it likely (inference), but the instance link is
    runtime.
  - If it does, GetDocument is a non-Auth method, so the interceptor would take the bearer path (proven by the
    flag logic).
- **Who fills the credential holder?** `[ctx+0xb8]` is set by `f_700015dcac` / `f_700015e068`. Who fills the
    object's `+0x50` strings is **unknown** (virtual).
- **Is there a proven chain from IssueToken?** **No.** No direct-call link in either direction; any link goes through
  virtual dispatch or async callbacks that static xrefs do not resolve.

Is the wrapper-window capture causally valid?
- **No**, as proposed.
  - On the no-credential path the interceptor defers `Proceed` (async), so the metadata write can happen on another
    thread, outside the wrapper.
  - A sound window would be the GetDocument send batch's own `CallOpSet` `FillOps` → `ContinueFillOpsAfterInterception`
    pair. Those vtable slots are unique per instantiation, and gRPC calls `ContinueFillOps` only after the
    interceptors have proceeded.
  - Its slots are not yet identified: the start batch may be a different `CallOpSet` from the finish batch whose
    `FinalizeResult` is `f_70005a497c`.
  - Until they are identified statically, a capture would be **inconclusive by design**, so none is proposed.

Next minimal safe evidence (static):
1. Identify GetDocument's send-batch `CallOpSet` vtable and its `FillOps` / `ContinueFillOps` slots, giving a causal
   window.
2. Resolve the class behind `holder->vt[+0x38]` (the objects stored by `f_700015e068`) and the writer of its `+0x50`
   strings. That is the step that could connect to IssueToken's response.

Writing a bearer header (client side) remains distinct from the server requiring or accepting it. An OK status
proves neither.

## Update 2026-12-04 (late night): the credential provider calls IssueToken; the holder is its result (static only)

Facts (generated code, relocations; each link is a direct call, a tail call or an argument/field move read in the code):

1. **The channel builder `f_70000fac10` builds a callable** (heap object, 0x40 bytes, vtable 0x70043878a8; a libc++
   `std::function` target).
   - It is stored as a `std::function` at `sp+0xf0` (target pointer at `sp+0x110`).
   - It is passed as `x3` to `f_70000fc328` (the credential-context builder, called at 0x70000faf24).
2. **`f_70000fc328` saves `x3`** (at `sp+8` → `xr_20`) and passes it as `x2` to `f_700015e2b4` (call at 0x70000fc47c).
   - `f_700015e2b4` copies the function (`[x2+0x20]`) into a temporary and move-assigns it into the context's
     `std::function` at **`ctx+0xf0`, target pointer at `ctx+0x110`**.
   - The copy is made through the target's clone slot `f_7000104278` → `f_7000104574`, which creates the same
     callable with vtable 0x7004387900.
3. **Invoke slot +0x40 of both vtables** (`f_7000104288` / `f_7000104558`) is a real tail-call thunk to
   **`f_7000104664`(sret, functor, args…)**.
   - `f_7000104664` is a multi-branch token fetch.
   - One branch creates the Auth client (`f_70000fd1f8`) and **calls the IssueToken wrapper `f_7000107ef8`**
     (0x7000104e98) → `PrepareAsyncIssueTokenRaw`.
   - Other branches create the Auth client and call other wrappers (`f_7000105ddc`, `f_7000105cbc`,
     `f_700010a018` → `f_7000120384`); probably the other token methods, not mapped one by one.
4. **The holder get-or-create `f_700015e068`.** If `[ctx+0xb8]` is empty, it calls `[ctx+0x110]->vt[+0x40]`(sret,
   …) — the invoke slot above. The argument shape matches the thunk: x8 → x0, functor = this+0x10, 4 arguments. The
   returned `shared_ptr` is stored as the holder at **`ctx+0xb8`**.
   - So the holder is the result object of the provider's fetch. In the IssueToken branch that is the object
     `f_7000107ef8` returns: the `allocate_shared` payload built by `f_7000146ff8`.
5. **The interceptor `f_7000155194` reads that holder** through `f_700015dcac([interceptor+8])`:
   - `holder->vt[+0x20]` is a ready test;
   - `holder->vt[+0x38]` returns the result; status word 0 → **bearer from `result+0x50`**.
6. **UGC:** the UGC client creator `f_70026b702c` calls `f_70001104e8` (at 0x70026b71a0). `f_70001104e8` locks a
   weak context reference and calls `f_700015e068`, so creating the UGC client triggers or gets the credential
   holder of that context.
   - **Not proven at the instance level:** that this is the same context as the interceptor's `[this+8]`. Both
     are the credential-context type created by `f_70000fc328` inside the same channel builder that installs the
     interceptor factory, but the objects travel through runtime fields.

Answers:
- **Is there a static chain from IssueToken to the bearer?**
  - **Mostly.** Provider (IssueToken branch) → result object → holder `ctx+0xb8` → interceptor →
    `result+0x50` → `authorization: bearer`. That much is code-level.
  - **Remaining gap:** the code that writes the `{uid, token}` strings at `result+0x50` when the IssueToken response
    completes. That is the generic async plumbing's completion (`f_7000146ff8`'s payload type), still virtual and
    unresolved. Until it is found, the claim that the bearer string *is* an IssueToken response field is a strong
    inference, not a fact.
- **Does the UGC channel use the interceptor?** Likely (same builder, same context type, and the UGC creator touches
  the context's holder), but not proven per instance.
- **Who fills the holder?** `f_700015e068` stores the result of the provider callable built by the channel builder.
  That provider's IssueToken branch is the IssueToken call seen in captures 3–9.
- The provider has other branches (other token RPCs). In capture9 only IssueToken completed, consistent with the
  IssueToken branch in that run. Which branch runs is runtime state.

Not claimed:
- that the server accepted the token;
- that GetDocument was authenticated server-side;
- an NPLN session.

Capture: still none proposed. The next minimal static step is the completion writer of `result+0x50`, the virtual
slot of the `f_7000146ff8` payload that IssueToken's completion calls. Only after that would a causal label-only
capture (provider invoke → IssueToken OK → bearer writer for GetDocument's send batch) be worth preparing.

## Update 2026-12-04 (late night): who writes the bearer credential at `result+0x50` (static only)

**Correction (supersedes a sentence in the previous entry).** The previous entry said "In capture9 only IssueToken
completed, consistent with the IssueToken branch in that run". That is wrong as written.
- `capture9-20261204-153216.classified.txt` records two completed unary RPCs, both with gRPC status OK, in this order:
  1. `/nn.npln.auth.v1.Auth/IssueToken`;
  2. `/nn.npln.ugcstore.v1.UgcStore/GetDocument`.
- What was meant: of the provider's token methods, only IssueToken completed in that run.

Facts (generated code; each step is a direct call, a field move or a constant read in the code):
- **`f_7000146ff8` is generic plumbing.**
  - It builds a task-group object (vtable via GOT 0x70046cc0c8) with a list of 0x40-byte child nodes (GOT
    0x70046cc0c0) holding `shared_ptr`s.
  - It does not touch response fields, so it is **not** the writer.
- **The writer is a continuation built in the IssueToken branch of the provider `f_7000104664`.**
  - Right after the IssueToken wrapper call (0x7000104e98), the same branch allocates a `shared_ptr` object (control
    block vtable 0x7004387dc8, payload vtable 0x7004387e00) with a sub-object at +0x50 whose vtable is **0x7004387e30**.
  - These three vtables are created nowhere else; the other references are the classes' own methods.
  - The sub-object's slot +0x20 is **`f_700010986c`** (305 lines), the continuation body.
- **`f_700010986c`:**
  1. Copies the stored call result (`task+0x50`) with `f_700011595c`.
  2. Tests the status word at `copy+0x20`.
     - **Non-zero:** it builds an error object with `f_7000109d4c` (code plus message).
     - **Zero:** it takes the message pointer from the result (`copy+0x80`), or a default instance (GOT 0x70046cbb58),
       the protobuf sub-message getter pattern, and copies the message with `f_700011b394` into a local.
  3. It reads the message's string fields at **+0x10, +0x18, +0x20** and a sub-message at +0x28 (default via GOT
     0x70046cbb60; its +0x10 field).
  4. It calls **`f_7000101264(out, f_7000166fc0(field+0x10), field+0x18, field+0x20, &sub+0x10)`**, which copies
     the three strings into `out+0x00`, `out+0x20` and `out+0x40` (each with a length and an allocator) and the
     last value into `out+0x60`.
     - `f_7000166fc0` transforms field +0x10 before it is copied; what the transform is was not analysed.
  5. It calls **`f_7000109d4c(dst, status, out)`**: status code → `dst+0`, message → `dst+8`, has-value flag →
     `dst+0x28`, then **`f_7000100584(dst+0x50, out)`** copy-constructs the credential at `dst+0x50` (strings at
     +0 and +0x20, …).
  6. It calls `f_7000100f9c(promise, dst)`, which publishes the result.
- **The interceptor `f_7000155194`** reads exactly this shape: `holder->vt[+0x38]` result, `result+0 == 0`, then
  `f_700010ec40(credential = result+0x50)`, which writes `uid` from `credential+0` and `authorization: bearer` +
  `credential+0x20`.
- So, by field layout:
  - **uid = transform(response field at +0x10)**;
  - **bearer token = response field at +0x18** of the message delivered by the call the continuation waits on.
- The same `+0x00` / `+0x20` positions appear in the writer (`f_7000101264` / `f_7000100584`) and the reader
  (`f_700010ec40`).

Not fully proven:
- That the message `f_700010986c` copies is the **IssueTokenResponse** object filled by IssueToken's
  `CallOpRecvMessage`.
  - The continuation is constructed in the IssueToken branch, right after the call, and captures a future from that
    branch (`[sp+0x108]` → `f_70005c4058(task+0x50, …)`).
  - The data move from the wrapper's return slot (`sp+0x28`) to `sp+0x108`, and the type of `f_700011b394`, were not
    traced step by step.
  - **Strong inference, not a code-level proof.**
- That the holder the interceptor reads at runtime is this promise's result, and that the UGC channel's interceptor
  shares that context. The link between the UGC client and the interceptor instance is still not proven, and was
  not re-evaluated further here: the objects are passed through runtime fields.

Conclusion:
- **Proven at the code level:** the bearer credential written by the interceptor is produced by a continuation in
  the provider's IssueToken branch, from string fields of a protobuf response message (token = field at +0x18).
- **Inference:** that message is IssueToken's response. Two links are missing: the future's identity, and the
  message type.
- **Not shown, and out of reach from the client side:** that the server accepted the token, that GetDocument was
  authenticated server-side, or an NPLN session.

## Update 2026-12-04 (late night): the continuation consumes the IssueToken wrapper's future (static only)

**capture9, restated as the record of reference:** two completed unary RPCs, in this order, both with gRPC status OK:
1. `/nn.npln.auth.v1.Auth/IssueToken`;
2. `/nn.npln.ugcstore.v1.UgcStore/GetDocument`.

(`capture9-20261204-153216.classified.txt`.) Any earlier wording implying a single RPC is superseded.

**Correction to the previous entry:** `sp+0x108` is **not** the future.
- It is the second word of the request argument (`sp+0x100`), released right after the call.

Facts (generated code, `f_7000104664` IssueToken branch and `f_700010986c`):
- **Future move, proven:**
  1. The IssueToken wrapper `f_7000107ef8` returns its result in `sp+0x28`/`0x30` (sret `x8 = sp+0x28`; call at
     0x7000104e98).
  2. At `L_7000104ed4` the pair is moved to `sp+0x10`/`0x18`, and `sp+0x28` is zeroed.
  3. After building the continuation object, the code stores it at **`task+0x118`/`+0x120`**: ptr = old `[sp+0x28]`,
     ctrl = old `[sp+0x30]`.
  4. `task+0x118` is **`+0xc8` of the `0x7004387e30` sub-object** at `task+0x50`.
  5. `f_700010986c` (that sub-object's slot +0x20) loads `[this+0xc8]`, moves it out (zeroes `this+0xc8`/`+0xd0`)
     and calls its `vt[+0x30]` into `sp+0x158`. It then copies `sp+0x158+0x50` (`f_700011595c`), the result object
     whose status, message and fields feed the credential.
  - **The continuation therefore consumes exactly the future returned by the IssueToken wrapper.**
- **Message type (type-level evidence):**
  - `f_700011b394` (the message copy in `f_700010986c`) installs the message vtable via GOT **0x70046cbe38**.
  - The result type's destructor `f_7000115a14` also references that GOT, and `f_700010986c` uses it on its copy.
  - From `f_7000107ef8`, the direct-call path `f_7000108460` → `f_70001085e8` → `f_70001087c4` → **`f_7000115a14`**
    exists. `f_70001085e8` builds the wrapper's promise/state types (GOTs 0x70046cbbd8…0xbf0), and their
    destructor `f_70001087c4` destroys an embedded result of that same type.
  - The default instance used by `f_700010986c` (GOT 0x70046cbb58) is also referenced by `f_700010c2f8`, the other
    direct caller of the IssueToken wrapper.
  - So the result type the IssueToken wrapper produces and the one the continuation reads are the **same template
    instantiation** (message vtable GOT 0xe38).
  - Because `PrepareAsyncIssueTokenRaw`'s response type is fixed by its stub signature, this type is
    IssueToken's response type, unless the wrapper converts the message. No conversion was seen on the path.
  - Not checked one by one: the reader's response allocation, and where the wrapper's completion stores the
    `CallOpRecvMessage` target into that result.

Answers:
- **Can the response be identified as IssueToken's?**
  - **Yes for the data flow:** the continuation consumes the future the IssueToken wrapper returns.
  - **The message type is consistent at the type level.**
  - Remaining small gap: the in-wrapper completion step that places the received message into the result. Not read
    instruction by instruction.
- **Does the bearer reach the UGC instance?**
  - **Not proven.** No new instance-level link was found from this channel builder's context to the UGC client
    object or to the context the GetDocument call's interceptor used.
  - Layout identity and the UGC creator calling `f_70001104e8` / `f_700015e068` on *a* context are not instance
    identity.
- **Does GetDocument require authorization?**
  - **Unknown.** No server documentation is available here, and no repository docs cover the NPLN UgcStore policy.
  - Client-side only: the interceptor's predicate exempts just the six token-issuing Auth methods. The *client*
    is designed to send `authorization: bearer` on GetDocument, which says nothing about the server's
    requirement.
  - An OK status does not show that authorization was required or checked.

Not concluded:
- that the server accepted the token;
- that GetDocument was authenticated;
- that an NPLN session exists.

## Update 2026-12-04 (late night): server-side audit of `NextendoNetwork/pokemon-scarlet-violet`: repository not available

Read-only attempt. Nothing was copied, no credentials were used, no game service was contacted (only GitHub, for reading).

Facts:
- **The repository is not available publicly.**
  - `git clone https://github.com/NextendoNetwork/pokemon-scarlet-violet` → "Repository not found".
  - `gh repo list NextendoNetwork` shows 13 public repositories, none for Scarlet/Violet: Nextendo-App-Android,
    Nextendo-App-Ios, nextendo-nex, nextendo-site, nextendo-nncs, .github, nextendo-account, baas-jwks,
    nextendo-dashboard, sni-router, nx-scsi, nx-dauth, nextendo-docs.
  - It is private, renamed or nonexistent.
- **No public code in the organisation for the methods in question.**
  - `gh search code` over the organisation finds no `ugcstore` and no `IssueToken`.
  - The only `npln` hits are in `nextendo-account`:
    - `npln_friends.go`: a friend-graph bridge "to the npln-s3 server (Splatoon 3 / NPLN)";
    - `main.go`: the internal route `/internal/npln-friends`.
  - The NPLN server itself (`npln-s3`) is referenced but not published.

Answers (all from the server side):

| # | Question | Answer |
|---|---|---|
| 1 | Does GetDocument require authorization (handler, interceptor)? | **Unknown.** No code available. |
| 2 | How is the bearer validated? | **Unknown.** `baas-jwks` publicly serves a JWK set "for BAAS id_token verification", but nothing available connects it to NPLN bearer validation. Not inferred. |
| 3 | What does IssueToken issue? | **Unknown.** |
| 4 | Is IssueToken's token the credential GetDocument's middleware uses? | **Unknown.** |
| 5 | Can GetDocument succeed without authentication? | **Unknown.** |
| 6 | Does the repository show that BCAT `0x27a` blocks matchmaking? | **Unknown.** It remains client-side behaviour observed in PokeV (the flow reaches BCAT, the failure leads to the ErrorViewer), and it remains a hypothesis that it blocks matchmaking. |

Comparison with PokeV's evidence:
- Unchanged. IssueToken, then GetDocument, both gRPC OK; IssueToken's response parsed.
- Client side: the provider → continuation → holder → interceptor chain makes the client *designed* to send a bearer
  derived from the IssueToken response on GetDocument. The per-instance UGC link is not proven.
- **GetDocument's OK status does not show that the call was authenticated.** Without server code, nothing shows
  that the server requires, validates or accepted the bearer.

To continue this question: the actual repository URL, or access to it, is needed, or an explicit decision to audit
other public repositories (for example `nextendo-docs`) instead.

## Update 2026-12-04 (night): read-only audit of public `nextendo-docs` and `nextendo-account`

Sources:
- `NextendoNetwork/nextendo-docs` @ d34c759 (2026-09-22);
- `NextendoNetwork/nextendo-account` @ 61845fa (2026-10-12).

Both are PolyForm Shield 1.0.0. They were read in a scratch clone; nothing was copied or adapted. No game endpoint was
contacted and no credentials were used. `pokemon-scarlet-violet` is treated as inaccessible; its content is not
presumed.

Facts:
- **BCAT (question 1).**
  - The docs say only that `nextendo-account` "serves the BCAT schedule/data cache some titles download":
    - `ARCHITECTURE.md` § nextendo-account;
    - `README.md` table.
  - The online flow they describe (`ARCHITECTURE.md` § "What happens when a game goes online") is NEX-based:
    dauth → `nx2.` account token → NEX `LoginEx` / Kerberos ticket → secure server + matchmaking → NAT check
    → P2P. **It has no BCAT step, and no NPLN step.**
  - Implementation, `main.go` `(*server).bcat`:
    - `GET /api/bcat/<titleId>` streams `bcat_store/<titleId>.zip` (a "BCAT seed bundle", per-title schedule),
      or returns 204 when there is none;
    - `GET /api/bcat/<titleId>/cache` returns an "NXBC" bundle built by `bcat_cache.go` `buildBcatBundle`, a
      verbatim relay of a dumped delivery-cache tree with path checks (`safeBcatPath`), signed with Ed25519 and
      SHA-256 (`signing.go`, `signBlob`);
    - the comments say the bundle is written into the game's delivery-cache save by "the Nextendo homebrew"
      / emulator (`bcat-seed/`). The examples are all Splatoon 2.
    - The route comment says "No auth: the schedule is public … (The account gating for actually PLAYING online is
      enforced elsewhere.)"
  - Not described anywhere: scheduling cadence, the BCAT protocol endpoints the console itself uses (the
    `bcat-*` / `nebulas` hosts), or a client-side expected flow beyond "download into the save".
- **Does `nextendo-account` implement BCAT (question 2)?**
  - It does not implement the console's BCAT protocol. It exposes the files over its own HTTP API, consumed by
    Nextendo's emulator or homebrew, which writes them into the delivery-cache save.
  - `games.go` lists Pokémon Violet (`01008f6008c5e000`) as catalogue metadata only. No BCAT cache for it is
    referenced in code (bundles are data files in `bcat_store/`, not in the repository).
- **Token types (question 3), kept separate:**
  - **`nx2.` NEX login token:** `main.go` `signNexToken` / `verifyNexToken`. HMAC over pid, username and expiry.
    The game servers verify it in `LoginEx` (`ARCHITECTURE.md`; `DEPLOYMENT.md` "the game servers will reject the
    account's `nx2.` tokens" if secrets differ).
  - **Web session token** and **OAuth access token** (`oauth.go`, `Bearer` on `/api/oauth/userinfo`,
    `accountFromBearer`): the website and third-party apps. Some `/api/*` routes accept "Bearer session OR nex
    token" (for example `/api/cache/`).
  - **BAAS ids:** `deriveID(sessionSecret,"baas",pid)` synthetic ids served to consoles. `npln_friends.go`
    reuses that as the "NPLN/BAAS account id" and derives an NPLN user id `u-<base32>` from the PID.
    **No BAAS id_token issuance or verification is in this repository.**
  - **Device and app tokens:** attributed to `nx-dauth` ("self-signs every token"). Not audited.
  - **"Game token":** not mentioned.
  - **NPLN tokens:** nothing in these repositories issues or validates one.
    - `npln_friends.go` `internalNplnFriends` (`/internal/npln-friends`) serves identity and friends to
      `npln-s3`, server-to-server, gated by `internalOnly` (source address plus internal key), "no session token".
    - The comment says every NPLN service ("auth, friends, presence, cloud-save") agrees on identity derived from
      the PID. That is a statement about identity, not about token validation.
- **GetDocument authentication (question 4):** no public evidence. `ugcstore`, `UgcStore`, `GetDocument`, Scarlet/
  Violet NPLN and `0x27a` do not occur in either repository. **The answer depends on the unpublished NPLN server
  (`npln-s3`, or whatever serves Violet).**

Inferences:
- Nextendo's documented BCAT delivery is out-of-band: files are written into the save by its emulator or homebrew.
  That fits a design where the console's own BCAT sync is not served, but nothing here says how
  Violet's BCAT sync (and its `0x27a` failure in PokeV) is meant to be satisfied.
- The NPLN server derives identity from the same PID-based ids, so an NPLN bearer *could* be self-issued by
  `npln-s3`. This is not shown; it is speculation and not a finding.

Unknowns:
- the NPLN token format and validation;
- whether IssueToken's token is what UgcStore checks;
- whether GetDocument requires, validates or ignores authorization;
- whether a permissive path exists;
- whether a BCAT failure blocks Violet's matchmaking.

The public sources give **no causal evidence** linking BCAT to matchmaking. They do not mention matchmaking for
NPLN at all.

PokeV status (question 5), unchanged:
- confirmed: `Auth/IssueToken` then `UgcStore/GetDocument`, both gRPC OK; IssueToken's response parsed.
- not proven:
  - that GetDocument carried the bearer (the per-instance UGC → interceptor link is open);
  - that the server required, validated or accepted it;
  - that an NPLN session exists.
- **GetDocument's OK status does not show that the call was authenticated.**

## Update 2026-12-04 (night): UGC channel ↔ NPLN metadata interceptor, per-instance link (static only)

Binary confirmed: `lasgame.so` SHA-256 prefix `b448d2f7d0b71942`, same build as all prior entries. Generated C in
`/tmp/pokev-net-validation/gen/main`. No build mixing.

Scope: trace the config/channel object from the channel builder `f_70000fac10` to the UGC client creator
`f_70026b702c` and the `GetDocument` wrapper `f_700056dbdc`, to decide whether the UGC call uses the interceptor
instance that holds the `IssueToken`-derived credential.

Facts (direct calls, field offsets and GOT reads in the generated code):
- **One setup site builds both the UGC client and the token plumbing from the same object.**
  - `f_7001d75b2c` constructs a context object (call it CTX) on its frame, then:
    - calls the UGC client creator `f_70026b702c` with `x2` pointing into CTX (`CTX+0x48`/`+0x40` region), at
      `0x7001d75c38`;
    - immediately after, when `[x2]` is non-null, calls `f_70026b7148` at `0x7001d75c54`, which calls
      `f_70001104e8(CTX+0x88)` → `f_700015e068`, the credential get-or-create.
  - So the same CTX feeds the UGC client and the credential store. This is the first-party setup, not two unrelated
    objects.
- **The UGC client creator copies pointers out of its argument.**
  - `f_70026b702c` reads `[x1]` (a list), takes element `[0]`, and from `elem→[0]+0x238` builds stub objects
    (GOT `0x70046cf000+0x3b0/0x3b8/0x3c0/0x3c8`). It then calls `f_7000574de0` to copy a set of `shared_ptr`
    fields (offsets +0x08…+0x50) from a source struct into the UGC client object.
  - `f_7000574de0` copies the channel/stub `shared_ptr`s verbatim (strong-ref bumps, the `ldx/stx` refcount loops);
    it does not rebuild them. So the UGC client holds the **same** channel `shared_ptr`s that were in the source
    struct.
- **The channel builder that installs the interceptor is on the channel-creation path.**
  - `f_70026bc64c` → `f_70026bcec8` (builds a channel-options struct, then) → `f_70000fc9c8` → `f_70000fac10`.
  - `f_70000fac10` is the builder that (prior entries) installs the metadata interceptor (factory vtable
    `0x70043883f0`) and wires the credential provider via `f_70000fc328` / `f_700015e2b4`.
  - `f_70000fc9c8` returns the built channel object (its sret, `xr_19+0x00`), which the caller stores.

Where the chain is lost (unresolved virtual dispatch / runtime-field indirection):
- **The channel `shared_ptr` the UGC client copies (via `f_7000574de0`) is loaded from a runtime field of the
  source struct, not from a constant.** I could not statically equate that pointer with the specific channel object
  `f_70000fc9c8`/`f_70000fac10` returns. The producer and the consumer are different call sites that both move a
  pointer through memory; nothing in the static code pins them to the same allocation.
- **CTX+0x238 → stub → `vt[+0x10]` dispatch:** `f_70026b702c` reaches the stub through two `rt_dispatch` virtual
  calls (`[x8]+0x10`). The concrete target depends on the runtime vtable of whatever `[x2]`'s list holds.
  Candidates are the channel/stub classes built on this path, but the binding is not static.
- **The interceptor the GetDocument call actually runs is selected at call time.** The `GetDocument` wrapper
  `f_700056dbdc` dispatches through the stub/channel `shared_ptr`; which interceptor instance sits on that channel
  is a property of the channel object constructed at runtime, reached only through the indirections above.
- Net: the setup proves **a** CTX that owns both a UGC client and a credential store, and a channel path that
  installs an interceptor bound to that credential provider. It does **not** statically prove that the channel
  `shared_ptr` inside the UGC client is the channel `f_70000fac10` built for that same CTX. Same first-party setup,
  not proven-identical instance.

Answers:
1. **Does the GetDocument channel use the interceptor?**
   - The UGC client is built with channel `shared_ptr`s copied verbatim, and the channel-construction path for this
     client installs the metadata interceptor. **Inference (strong): yes, the UGC channel carries an interceptor of
     that class.** Not a hard proof, because the stub dispatch is virtual.
2. **Is it the same credential-context / interceptor instance the UGC client uses?**
   - **Not proven.** One setup (`f_7001d75b2c`) owns both the UGC client and the credential store (same CTX), and
     the interceptor is wired to that provider. But the channel `shared_ptr` handed to the UGC client is moved
     through a runtime field; static code does not equate it to the channel object the builder returns. Identical
     type and shared setup are **not** instance identity.
3. **Can the IssueToken-derived bearer be attributed to the observed GetDocument call?**
   - **Not from static evidence alone.** The provider→continuation→holder→interceptor chain is strong, and the same
     CTX owns the UGC client; but the per-instance link (holder the interceptor reads == holder CTX filled, on the
     channel the UGC call used) passes through unresolved virtual dispatch. So: plausible and well-supported, not
     proven.
4. **Smallest extra evidence without the NPLN server:**
   - A **label-only, causal** observation that, in one `GetDocument` RPC, the interceptor's `Intercept`
     (`f_7000155194`) and its bearer writer (`f_700010ec40`) run **between** the UGC call-start and that call's
     completion, keyed to the UGC method path — i.e. ordering, not values.
   - Caveat (per the task): a wrapper-entry window does **not** suffice, because gRPC `Proceed` can defer the
     interceptor past the wrapper's return; the window must bracket the interceptor's own execution, and must
     disambiguate which channel (UGC vs Auth) ran it. Whether label-only points can do that reliably under
     concurrency (≈150 guest threads, shared interceptor class) is **not yet established** — so no capture is
     proposed here.

Not claimed: NPLN authentication, token acceptance, an NPLN session, matchmaking or multiplayer. gRPC OK statuses
remain insufficient for any of these.

## Update 2026-12-04 (night): identity check v10 prepared (not run; awaiting authorization)

Binary: `lasgame.so` SHA-256 prefix `b448d2f7d0b71942` (unchanged). All 11 anchor symbols exist in it.

Static facts used by the design:
- **Interceptor factory create `f_700010e95c(factory, rpc_info)`:**
  - allocates the 0x78-byte interceptor;
  - stores `ctx` (locked from the factory's `weak_ptr` at `factory+0x08`/`+0x10`) at `+0x08`, `rpc_info` at `+0x18`;
  - calls `f_7000155168(interceptor)` (at `0x700010ea2c`), which sets the `+0x70` predicate flag.
- **`Intercept` `f_7000155194`:**
  - passes `[this+0x08]` (the ctx) to the credential getter `f_700015dcac` (call at `0x700015521c`);
  - on status 0 dispatches `this->vt[+0x20]` = bearer writer `f_700010ec40` with `x0 = this` (`0x7000155718`).
  - Correction: the dispatch at `0x700015522c` is on the holder, not the bearer writer.
- **GetDocument wrapper `f_700056dbdc`:**
  - heap-allocates the 0x198-byte ClientContext (`f_7000171f50`);
  - passes it as `x1` to PrepareAsync `f_700059e824` (its only direct caller).
  - gRPC keeps `ClientRpcInfo` inside `ClientContext`, so an interceptor whose `rpc_info` lies in
    `[cctx, cctx+0x198)` was created for that call. This identifies the call by object containment, not by a time
    window.
- **Credential context:** `f_700015dcac` / `f_700015e068` invoke the provider through `[ctx+0x110]->vt[+0x40]`
  synchronously, so an IssueToken wrapper entry nested inside them on the same thread ran under that `ctx`.
- **UGC setup:** `f_7001d75b2c` constructs the UGC client (`f_7000574de0`, `x0 = client`) and then locks its
  credential context (`f_700015e068`, `x0 = ctx`).
- **The guest code runs as host x86-64.** Guest `xN` at a host function's entry is `((uint64_t*)$rdi)[N]` (`Cpu.x[]`
  at offset 0, `runtime/cpu.h`).

Design (`/var/home/dlima/pokev-validation/gdb-order/identity_v10.{py,sh}`):
- **Reads:** only guest `x0` / `x1` at 11 function entries. No guest memory, metadata, tokens, payloads or status.
- **Correlation:** per-thread call nesting (gdb FinishBreakpoints) and pointer identity. No time windows.
- **Log:** a regex whitelist enforces "label=true|false|unknown" lines only. gdb's own output goes to `/dev/null`.
- **Outputs:**
  - `getdoc_seen`, `getdoc_interceptor_created`, `getdoc_create_nested_in_prepare`, `getdoc_intercept_ran`,
    `getdoc_bearer_writer_entered`, `getdoc_context_seen`;
  - `same_ugc_client_as_setup`, `same_context_as_ugc_setup`, `issuetoken_under_same_context`;
  - `nesting_lost`.
- **Local validation:** a fake-symbol harness (`t10.c`, no game code) gave
  - all `true` in the matching scenario;
  - `same_context_as_ugc_setup=false` in the mismatching scenario;
  - 0 whitelist violations and no hex-like content in either log.

Limits:
- **Channel identity:** the channel object pointer is not compared (it would need a memory read). The
  interceptor's tie to the GetDocument call is by `rpc_info` containment instead.
- **Timing:** if the UGC setup runs before gdb attaches, the two setup comparisons report `unknown`, and the run is
  inconclusive on those.
- **Pass condition:** `nesting_lost=true`, or a `false` / `unknown` on `getdoc_interceptor_created` or
  `getdoc_context_seen`, makes the run inconclusive. No widening of scope.

## Update 2026-12-04 (night): identity check v10, single authorized run: INCONCLUSIVE

Run: `identity10-20261204-163056.log`.
- The hash of the mapped `lasgame.so` was checked before attaching (`b448d2f7d0b71942`).
- `READY breakpoints=11/11` was confirmed before the single online attempt.
- Whitelist: 0 violations, nothing hex-like. `CAPTURE END` appears twice (the exit hook and the final command),
  which is harmless.

Log (booleans only):
- `getdoc_seen`, `getdoc_interceptor_created`, `getdoc_create_nested_in_prepare`, `getdoc_intercept_ran`,
  `getdoc_bearer_writer_entered`, `getdoc_context_seen` = **true**
- `same_ugc_client_as_setup` = **unknown**, `same_context_as_ugc_setup` = **unknown**
- `issuetoken_under_same_context` = **false**
- `nesting_lost` = false

Classification: **inconclusive**, per the pre-agreed rule (an essential comparison is `unknown`). Stopped; not
repeated, scope not widened.

Facts from this run (client side, this run only):
- An interceptor of the NPLN metadata class was created **for the first GetDocument call**. Its `rpc_info` lay
  inside that call's ClientContext, and it was created synchronously inside PrepareAsync.
- `Intercept` ran on that interceptor instance and consulted a credential context.
- The bearer writer `f_700010ec40` was entered **on that same instance**, so the client-side credential result
  branch it requires was taken.
- → **The GetDocument call went through the bearer-writing path of the interceptor.** Header values were not
  observed, and this says nothing about the server.

Not established:
- **Whether that context is the UGC setup's.** No `f_7001d75b2c` setup pairing was recorded during the attach.
  The setup ran before the attach, or this client was built elsewhere. Unknown.
- **Whether IssueToken ran under that context.** `false` means only that no IssueToken wrapper entry was seen
  nested inside a `f_700015e068` / `f_700015dcac` call for that context while attached.
  - Possible reasons, not distinguished: the credential was obtained before the attach; IssueToken was reached
    through the wrapper's other caller (`f_700010c2f8`, call at `0x700010c7c4`) or an async path outside that
    nesting; or a different context.
  - It is **not** evidence that the bearer came from somewhere else.

Not concluded: server acceptance of the bearer, an NPLN session, matchmaking or multiplayer.

## Update 2026-12-04 (night): identity check v11 (early attach): NOT RUN, aborted before the online attempt

Goal: repeat v10's comparisons with gdb attached **before** `lasgame.so` loads, so the UGC setup (`f_7001d75b2c`) is
observed.

Preparation (facts):
- `lasgame.so` SHA-256 prefix `b448d2f7d0b71942`.
- The start screen and the game are one process (`runtime/main.c`); `lasgame.so` is `dlopen`ed after it
  (`runtime/gamelib.c`). The AppImage's `AppRun` `exec`s `usr/bin/PokeV-Recomp`, so the target is that process.
- `identity_v11.{py,sh}`:
  - v10's hooks and comparisons, unchanged;
  - attaches at the start screen and installs the hooks from gdb's `new_objfile` event after a hash check;
  - refuses a late attach;
  - adds a status file `setup_seen_yet=true|false`.
- The harness that `dlopen`s a fake `lasgame.so` passed four cases, all with 0 whitelist violations and nothing
  hex-like:

  | Case | Result |
  |---|---|
  | match | all true |
  | mismatch | `same_context=false` |
  | wrong hash | refused |
  | late attach | refused |

Run (`identity11-20261204-163811.log`):
- `attached_before_gamelib=true`: attached at the start screen, as designed.
- After the game reached the title screen, the log had **no** `gamelib_hash_ok` / `READY` line.
  - `lasgame.so` was mapped (`extracted/lasgame.so`) and the process was traced, so the load-time install did not
    happen.
  - Cause not determined. gdb's output was sent to `/dev/null` by design, so a handler error would not be visible.
    Not investigated further, to stay in scope.
- **The online attempt was stopped before it happened.** gdb was interrupted and exited cleanly; the log ends
  `CAPTURE END` with no comparison lines; the game was left running, untraced.

Classification: **not run / no data.**
- No hooks were active while `lasgame.so` ran, so `setup_seen_yet=false` carries no information.
- Per the instructions, no late capture was made instead, and nothing was repeated.

Open question, unchanged: whether GetDocument's interceptor uses the UGC setup's credential context.
- A further attempt would need the load-time install fixed and validated against the real binary first.
- One possible approach: report a handler failure as a whitelisted boolean instead of discarding gdb's output.

## Update 2026-12-04 (night): identity check v12, load-time install validated in the real process (no online attempt)

Fix for v11:
- `identity_v12.{py,sh}` keeps v10's hooks and comparisons. The install step changed:
  - triggers: gdb's `new_objfile` event plus a `catch load lasgame` fallback;
  - file check by inode against the file the launcher hash-checked;
  - failures become whitelisted `install_ok=false` + `install_fail_<class>=true`.
- gdb's own output is reduced by `gdbout_classify.py` to fixed `gdb_<class>=true` lines, instead of being discarded.
- The harness passed match, mismatch, different file, late attach and SIGINT end, all with 0 violations and nothing
  hex-like.

Controlled real-game validation (`identity12-validate-20261204-164536.log`), with no online attempt:
- `attached_before_gamelib=true`: attached at the start screen.
- At the load: `install_via_catch_load=true`, `gamelib_hash_ok=true`, `install_ok=true`, `READY breakpoints=11/11`.
- At the title screen: `setup_seen_yet=false`. The hooks were active and the UGC setup had not run.
- gdb output classes: `gdb_other_output` only (no Python error, no warning class).

Cause of v11's failure:
- In the real process, the library was caught by the `catch load` fallback, not by `new_objfile`.
- v11 relied only on `new_objfile`, which evidently did not install there. Consistent with that: no `new_objfile`
  install was logged here before the catch-load one.
- Why `new_objfile` does not fire usefully for this `dlopen` in the AppImage process (it did in the harness and
  offline) is not determined.

## Update 2026-12-04 (night): identity check v12, single authorized online attempt: INCONCLUSIVE

Same session as the validation (`identity12-validate-20261204-164536.log`):
- hooks active since the load (`install_ok=true`, `READY 11/11`);
- setup not run before going online (`setup_seen_yet=false` at the title screen).
- One online attempt.

Results:
- **GetDocument side, true:** `getdoc_seen`, `getdoc_interceptor_created`, `getdoc_create_nested_in_prepare`,
  `getdoc_intercept_ran`, `getdoc_bearer_writer_entered`, `getdoc_context_seen`.
- **Setup side:**
  - `setup_seen_yet` = **true**: `f_7001d75b2c` ran during the capture.
  - `same_ugc_client_as_setup` = **unknown**, `same_context_as_ugc_setup` = **unknown**.
- `issuetoken_under_same_context` = **false**.
- `nesting_lost` = false. Whitelist: 0 violations, nothing hex-like.

Classification: **inconclusive** (essential comparisons `unknown`). Stopped; not repeated, scope not widened.

Facts:
- **This run reproduces the v10 result** with hooks active from the load: GetDocument's own interceptor was created
  for that call, Intercept ran on it, and the bearer writer was entered on that instance.
- **The setup ran while hooked, but produced no (client, context) pair.** In the script a pair is recorded only when,
  inside one `f_7001d75b2c` call on one thread, both the UGC constructor `f_7000574de0` and the get-or-create
  `f_700015e068` are entered.
  - Static code allows this to be skipped. `f_7001d75b2c` calls `f_70026b7148` only when its argument's first word is
    non-null.
  - `f_70026b7148` calls `f_70001104e8` → `f_700015e068` only when its cached field at `+0x48` / `+0x50` is empty;
    otherwise it returns the cached value.
  - So the setup can run without locking the credential context in that call. Which branch was taken was not
    observed (no values read). That a constructor entry was missing instead is not excluded.
- **`issuetoken_under_same_context=false`:** no IssueToken wrapper entry was seen nested in a credential fetch for
  the context GetDocument's interceptor used, during this hooked session.
  - Causes not distinguished: an async or other-caller path to IssueToken (for example `f_700010c2f8`), or a
    different context.
  - Not evidence that the bearer came from elsewhere.

Conclusion: GetDocument's interceptor reaching the bearer writer is now shown twice (v10 and v12). Instance
identity with the UGC setup's credential context, and IssueToken under that context, are **still unproven**: the
design's pairing assumption (credential lock nested inside the setup) does not hold on the observed path. Nothing
about server acceptance, an NPLN session, matchmaking or multiplayer.

## Update 2026-12-04 (night): static assessment, pairing on the credential object instead of the context

Housekeeping:
- After the v12 capture, no capture process remained: the waiter, launcher, classifier, gdb and both monitors had
  exited on their own when the capture ended. Nothing was killed.
- The game had been closed by the player, so there was no traced process.

Facts (generated code):
- The IssueToken continuation `f_700010986c` publishes its result with **`f_7000100f9c(state, src)`**, a direct
  call:
  - status → `state+0x58`;
  - the credential is copy-constructed by **`f_7000100584(x0 = state+0xa8, x1 = src+0x50)`** (call at
    `0x7000101034`).
- In Intercept, the holder's `vt[+0x38]` returns the result object. The bearer writer is dispatched (at
  `0x7000155718`) with **`x0 = interceptor`, `x2 = result+0x50`**.
- With the result object at `state+0x58`, `result+0x50` = `state+0xa8`: exactly the destination of the copy above.
- The continuation class (vtable `0x7004387e30`) is created only in the provider's IssueToken branch (earlier
  entry).

Proposed pairing (call-specific, no timing window, no setup branch):
- **C** = `x0` of `f_7000100584` entered inside `f_7000100f9c` inside `f_700010986c`, on the same thread.
  These are direct synchronous calls.
- **B** = `x2` of `f_700010ec40` when its `x0` is the interceptor created for the first GetDocument call (v10's
  containment chain, unchanged).
- Output: `bearer_credential_from_issuetoken_continuation = (B ∈ C)`.
- **Scope change:** this reads `x2` at one entry, beyond the `x0`/`x1` authorized so far. It needs explicit
  authorization.

What it would prove, if `true`:
- The credential object the bearer writer used for that GetDocument call is the object published by the
  IssueToken-branch continuation.
- That decides "IssueToken's credential vs another source". Other token methods' continuations and any other
  writer would publish different objects, so the result would be `false`.
- The context question becomes unnecessary: the interceptor reached that object through its own context's holder.

What it would leave unknown:
- **Earlier IssueToken entry:** that the continuation's message is the Auth/IssueToken RPC's response. Statically
  strong, but the wrapper's internal completion step was not read instruction by instruction.
- **Address reuse:** a freed and reused credential address would be a false positive in principle. A guard is to
  require that the continuation's publish has no later destructor on that object; that adds hooks, and is not
  proposed yet.
- **Server side:** server acceptance, NPLN authentication, an NPLN session, matchmaking and multiplayer.

Recommendation: if this line continues, one later, separately authorized capture.
- Mechanics: v12's early attach and load-time install.
- Hooks: v10's GetDocument chain (create, init, Intercept, bearer writer) plus 3 nesting hooks (`f_700010986c`,
  `f_7000100f9c`, `f_7000100584`). The setup comparisons are dropped.
- Reads: `x0`/`x1` as before, plus `x2` at `f_700010ec40`.
- Output: booleans only.
- Otherwise, stopping here is reasonable: the client-side bearer path for GetDocument is already shown twice.

## Update 2026-12-04 (night): credential-object check v13 prepared (not run; awaiting authorization)

**Correction to the previous entry's housekeeping note.** Two capture monitors *were* still running:
- the v11 monitor (task `b4dexrjjr`) and the v12 monitor (task `bjgcdsf0g`);
- their end condition (`pgrep -f id1N_wait.sh`) matched their own command line, so they never exited;
- they were identified by their command lines (`id11_paths` / `id12_paths`) and stopped. No other process was
  touched; no capture process or gdb remains.

Static checks (binary `b448d2f7d0b71942`):
- **The bearer writer correlation stays specific.**
  - `f_700010ec40` has no direct callers: it is reached only via the interceptor vtable, from Intercept, with
    `x0 = this` and `x2 = result+0x50` (`0x7000155718`).
  - `f_700010986c` is likewise vtable-only.
- **The publish step is shared.** `f_7000100f9c` has 10 direct callers (continuations of several token paths,
  including `f_700010c2f8`, the IssueToken wrapper's other caller).
  - C is restricted to `f_7000100584` entered inside `f_7000100f9c` inside `f_700010986c` on one thread.
  - A credential that the IssueToken path published through `f_700010c2f8` would therefore read **false** (a false
    negative).
- **Lifetime and reuse.** The credential lives at `state+0xa8` of a promise shared state, which the context's holder
  owns through a shared pointer. Intercept keeps a reference while calling the bearer writer, so the object is
  alive at B.
  - A false positive remains possible in principle: the holder replaced, the old state freed, and a new state at the
    same address published through another path, so a stale C matches B.
  - **This cannot be excluded within the authorized reads.** Excluding it would mean reading `x0` at
    `f_7000100584` entries outside the IssueToken nesting.

Design (`/var/home/dlima/pokev-validation/gdb-order/identity_v13.{py,sh}`): v12's install machinery (early attach,
catch-load / new_objfile install, inode check, classified gdb output). **8 hooks**:

| Function | Read | Use |
|---|---|---|
| `f_700056dbdc` | — | nesting |
| `f_700059e824` | x1 | ClientContext |
| `f_700010e95c` | x1 | containment |
| `f_7000155168` | x0 | interceptor |
| `f_700010986c` | — | nesting |
| `f_7000100f9c` | — | nesting |
| `f_7000100584` | x0 | C |
| `f_700010ec40` | x0, **x2** | interceptor match, B |

- Output: `bearer_credential_from_issuetoken_continuation=true|false|unknown`, evaluated at the first bearer-writer
  entry for GetDocument's interceptor.
- `unknown`: that entry never happened, or nesting was lost.
- Plus the fixed install labels. No setup comparisons, no status file.

Harness (`dpt/t13`, fake library, no game code). All 0 whitelist violations, nothing hex-like; `READY 8/8`:

| Case | Result |
|---|---|
| matching | `true` |
| divergent object | `false` |
| decoy copy inside the continuation but outside the publish | `false` |
| bearer writer never reached | `unknown` |

The harness installs via `new_objfile`. The real game installed via `catch_load` in v12.

## Update 2026-12-04 (later): identity check v13 log found on disk (real-game capture, setup incompletely recorded)

Source: `/var/home/dlima/pokev-validation/gdb-order/identity13-20261204-165641.log` (202 bytes, mtime 16:57:46). The previous entry ("v13 prepared, not run") was written before this file existed or without seeing it. That statement is **superseded**. No entry in this document records the user's authorization, the online attempt, or the run conditions for v13.

Logged booleans, verbatim:
- `gdb_other_output=true`, `attached_before_gamelib=true`, `install_via_catch_load=true`;
- `gamelib_hash_ok=true` (the script refuses to run unless the module's SHA-256 prefix is `b448d2f7d0b71942`);
- `install_ok=true`, `READY breakpoints=8/8`;
- **`bearer_credential_from_issuetoken_continuation=true`**;
- `CAPTURE END`.

Why it's labelled a real-game capture:
- `install_via_catch_load` is the real-process path; the `dpt/t13` harness installed via `new_objfile`.
- The harness wrote to a scratchpad (`t13.log`), not to `gdb-order/`.
- The hash check passed against the real `lasgame.so`.

Meaning (client side only):
- At the first bearer-writer entry for GetDocument's interceptor, the credential object passed as `x2` was one that the IssueToken-branch continuation (`f_700010986c` → `f_7000100f9c` → `f_7000100584`) had published.

Caveats carried forward from v13's design:
- **Address reuse.** A freed and reused credential address could give a false positive; it can't be excluded within the reads v13 made.
- The continuation's message being the Auth/IssueToken response is statically strong but not instruction-verified.
- **No server-side meaning.** This is not evidence that Nextendo accepted the bearer. It doesn't show NPLN authentication, a session, matchmaking or multiplayer.

## Update 2026-12-04 (later): static trace of the BCAT job's directory name (`+0x68`). Static only; no run, no gdb.

Inputs:
- Binary `lasgame.so` SHA-256 `b448d2f7…35ff0` (verified).
- Violet NSO `exefs/main` SHA-256 `f05bd7fe…50a4`, identical in `~/.local/share/pokev-recomp/extracted/exefs/main` and `pokev-validation/data/extracted/exefs/main`. `main.npdm` ACI0 program ID `01008F6008C5E000`; `lasgame.so.id` `65ac11c64c56a0bb-709BFD6611529864`.
- Generated C: `/var/home/dlima/Projects/PokeV-Recomp/generated/main` (the active checkout has no `generated/`). Its guest addresses match the NSO: the literal targets below decode to sensible strings, and `lasgame.so` embeds the same page constants (`0x7003b56000` ×7, `0x7003b7e000` ×18, `0x7003b0a000` ×5).
- Strings were read from the NSO's ro segment (memory offset `0x3440000`) by memory offset.

**Common step (confirmed):**
- `f_7001d7e9fc(x0 = job, x1, x2)` stores `x1, x2` with one `stp` at `job+0x60` / `+0x68` (`main_731.c`, the `ST64(ea=xr_21+96 …)` pair). So **`+0x68` = its `x2`**.
- Both factory inner functions do the same thing: `x1 = *x1_in` and `x2 = *x2_in`, loaded just before the call (`f_7001d7e5b8`: call at `0x7001d7e63c`, return `0x7001d7e640`; `f_7001dd08c8`: return `0x7001dd0950`).

**Path 1 (confirmed through to literals):** `f_7001d76e6c` → `f_7001d78e6c` → `f_7001d7a65c` → `f_7001d7e5b8` → `f_7001d7e9fc`

1. `f_7001d78e6c` saves its incoming `x3, x2` with `stp` at `[x29-16]` / `[x29-8]`. Before calling `f_7001d7a65c` (return `0x7001d78f00`) it sets `x1 = x29-8` and `x2 = x29-16`. `f_7001d7a65c` forwards `x1`/`x2` unchanged.
2. **So the job's `+0x68` name = `f_7001d78e6c`'s 4th argument, `x3`.**
3. `f_7001d78e6c` has exactly three direct callers, all in `f_7001d76e6c` (`main_730.c`), each loading `x3` from a literal address:

| Call (return address) | `x3` | String in NSO ro |
|---|---|---|
| `0x7001d76f34` | `0x7003b56eb2` | **`raid`** |
| `0x7001d76fec` | `0x7003b7e349` | **`stadium`** |
| `0x7001d77218` | `0x7003b0aff5` | **`encountOutbreak`** |

In all three calls, `x2` (stored at `+0x60`) is loaded from `[x19+0x208]`. Its meaning wasn't traced.

**Path 2 (stops at runtime data):** `f_7001dcd6f0` → `f_7001dcd9d0` → `f_7001dce98c` → `f_7001dd08c8` → `f_7001d7e9fc`

1. `f_7001dcd9d0` has the same `stp x3, x2, [x29-16]` shape, so the name is its `x3` (return `0x7001dcda64`).
2. Its only direct caller is `f_7001dcd6f0` (return `0x7001dcd7f0`), which passes `x3 = this+8`.
3. `this+8` is a 0x40-byte buffer filled at `0x7001dcd77c` by `f_700343c6c0(this+8, 0x40, "%s" @0x7003af359a, x3 = xr_20)`, where `xr_20` = `f_7001dcd6f0`'s incoming `x1`.
4. `f_7001dcd6f0` has **no direct callers**. Its only reference is a relative relocation, `R_AARCH64_RELATIVE` (info `0x403`), putting it in the slot at `0x70046d6468`. That slot is read only by `f_7001b8b320` (load at `0x7001b8b370`). That function passes it as a callback (`x1`) to `f_7001b8b3f0` (return `0x7001b8b38c`).
5. `f_7001b8b320` is itself reached only through the data slot `0x700442fd40`.
6. **So on path 2 the name is the callback's runtime argument.** The trace stops at indirect dispatch: the invoker and its string were not identified statically.

**Other entry:** the `musttail … f_7001dd08c8` at `main_739.c:5271` follows a call to `f_700343e5c0` (taking an assertion-style string/line argument) at the end of `f_7001dd07b0`. Inference: it is the generator's fall-through after a no-return call, not a real caller. Unverified.

**Facts:**
- One family of BCAT sync jobs is constructed with one of three literal directory names: `raid`, `stadium` or `encountOutbreak`.
- A second family takes the name from a runtime callback argument, copied with `"%s"` into a 0x40-byte buffer.

**Inferences:**
- The names look like per-feature BCAT folders (Tera Raid events, Battle Stadium, mass-outbreak events). That reading is from the names only.
- The tested online-menu flow's job could come from either path. Its `0x27a` stop says nothing about which.

**Unknowns:**
- Which call site, and which of the three literals (or which callback string), the tested online-menu flow used.
- The meaning of `+0x60` (`[x19+0x208]`).
- The invoker of the `f_7001dcd6f0` callback.
- Whether Link Trade or Union Circle construct any of these jobs.

Next safe step (static only):
1. Read the branch conditions in `f_7001d76e6c` that select each of the three call sites.
2. Find what dispatches through `0x700442fd40` (the slot holding `f_7001b8b320`): its vtable/typeinfo, and its callers' string sources.

The runtime alternative, a label-only gdb hit on the three return addresses `0x7001d76f34` / `0x7001d76fec` / `0x7001d77218` plus `0x7001dcd7f0`, would answer "which path" in one online attempt. It needs separate authorization.

No source or runtime code changed; documentation only.

## Update 2026-12-04 (latest): which BCAT job the 0x27a flow ran. Static only; no run, no gdb.

Inputs re-verified:
- `lasgame.so` SHA-256 prefix `b448d2f7d0b71942`; `lasgame.so.id` `65ac11c64c56a0bb-709BFD6611529864`.
- NSO `exefs/main` `f05bd7fe…` (Violet `01008F6008C5E000`).
- Generated C: `/var/home/dlima/Projects/PokeV-Recomp/generated/main`.
- Strings decoded from the NSO ro segment. "Slot" = a `R_AARCH64_RELATIVE` (info `0x403`) data word whose addend is the function.

### Main result: the job that fails with 0x27a is the unnamed sync job, not a directory reader

Confirmed chain (direct calls unless marked):
- `f_7001d76e6c` → `f_7001d78dec` (return `0x7001d76ef4`; label argument `"Bcat Sync"` @`0x7003ae29e8`; `x1 = [x0+0x208]`)
- → `f_7001d7a464` (return `0x7001d78e44`)
- → `f_7001d7cd5c` (`0x7001d7a4c4`) → `f_7001d7cff4` (`0x7001d7cd7c`) → `f_7001d7d4f0` (`0x7001d7d070`)
- `f_7001d7d4f0` installs **vtable `0x70044dfb50`**.

Slots of that vtable:
- `+0x68` (`0x70044dfbb8`) = `f_7002687b9c` (indirect only) → `f_7002684f94` (direct call, `main_862.c:22230`) → `f_7002685024` (`0x7002684fbc`). That function constructs a 0x290-byte object with **vtable `0x70044df700`**, whose slot `0x70044df710` is **`f_7002adac84`**: the BCAT sync job that calls `RequestSyncDeliveryCache` (PLT `0x700343f500`; cmd 10100, no directory name).
- `+0x70` (`0x70044dfbc0`) = **`f_7002adb604`**: the completion callback that stores a nonzero `GetResult` (`0x27a`) as the job error that reaches the ErrorViewer.

Consequences:
- The failing step is the `Bcat Sync` task. It carries **no directory name**. The +0x68 name belongs to the separate `BcatLoad …` reader jobs (`f_7001d7e9fc` → reader `f_7002682cdc`), which run only after a sync.
- **So the 0x27a failure doesn't depend on which name was used.** The earlier question "which job name did the tested flow use" is superseded as the cause of the ErrorViewer. It still matters for what a successful sync must then provide.
- `f_7001d7e9fc` (reader-job constructor) is distinct from the sync job's constructor `f_7002685024`. `f_7002adb604` is only in the `0x70044dfb50` vtable.

### Path 1: `f_7001d76e6c` builds one pipeline (sync, then three feature loaders)

- `f_7001d76e6c` is reached only through the data slot `0x70046d5fa0` (indirect).
- **Gate:** `LD32 [x0+0x200]`; when it equals 1 the function returns at once (`if (a_ != 1) goto L_7001d76ebc`, otherwise the epilogue at `L_7001d76e98`/`e9c`). **Superseded wording:** the earlier task note said the routine is gated *on* `== 1`. The code skips the work when the field is 1 and proceeds when it is anything else.
- Then, in order, each call with the label string it passes (`x9` → a stack argument):

| Return address | Callee | Label | Directory (x3) |
|---|---|---|---|
| `0x7001d76ef4` | `f_7001d78dec` | `Bcat Sync` | — |
| `0x7001d76f34` | `f_7001d78e6c` | `BcatLoad Raid` (`0x7003b71168`) | `raid` |
| `0x7001d76f70` | `f_7001d79660` | `Parse Raid` | — |
| `0x7001d76fac` | `f_7001d79724` | `Recover Raid` | — |
| `0x7001d76fec` | `f_7001d78e6c` | `BcatLoad Stadium` (`0x7003b9f6ce`) | `stadium` |
| `0x7001d77024` | `f_7001d79b98` | `Parse Stadium` | — |
| … branches | | `Recover Stadium` (`0x7003b20624`) | |
| `0x7001d77218` | `f_7001d78e6c` | `BcatLoad EncountOutbreak` (`0x7003adba8d`) | `encountOutbreak` |

- From the gate through the Stadium loader there is no branch: the Raid and Stadium sync/load jobs are constructed whenever the gate passes.
- `encountOutbreak` is reached at `L_7001d771c8` only after a chain of conditional branches starting at `0x7001d77068` (`xr_20`/`xr_21` tests, an atomic-looking retry loop at `L_7001d770b4`/`L_7001d770f8`, and exits to `L_7001d78a20`, `L_7001d789f8`, `L_7001d786b8`, `L_7001d786d0`, `L_7001d77c14`, `L_7001d78098`). Their meaning wasn't decoded.
- **Inference:** this is task-graph construction (one sync with dependent load → parse → recover chains). Construction isn't execution: whether a loader runs depends on the sync's result.
- `[x0+0x208]` (`x19+0x208`) is passed as `x1` to `Bcat Sync` and as `x2` (the job's `+0x60`) to every `BcatLoad`. **Inference:** a shared owner/context pointer. Its type wasn't identified.

### Path 2: runtime-named loaders, also with their own sync

- `f_7001dcd6f0` (slot `0x70046d6468`) calls `f_7001d78dec` at `0x7001dcd7b4` and then the runtime-named loader `f_7001dcd9d0` at `0x7001dcd7f0`.
- `f_7001dcef48` (slot `0x70046d6470`) likewise:
  - calls `f_7001d78dec` at `0x7001dcf00c` with label **`BcatSync`** (`0x7003b9f776`, no space, distinct from path 1's `Bcat Sync`);
  - `snprintf("%s")` at `0x7001dcefd4`.
- Both are registered as callbacks:
  - `f_7001dcd6f0` by `f_7001b8b320` (loads slot `0x70046d6468` at `0x7001b8b370`, passes it to `f_7001b8b3f0`);
  - `f_7001dcef48` by `f_7001b8b430` (loads `0x70046d6470`).
- `f_7001b8b320` and `f_7001b8b430` are only reachable through slots `0x700442fd40` / `0x700442fd50`. No generated code loads those slots directly, so they are virtual methods of an object whose type wasn't identified (no typeinfo found by the relocation scan).
- **Unresolved link:** the invoker of those virtuals, and so the callback's string argument.

### Facts, inferences, unknowns

**Facts:**
- Both paths construct a sync task through `f_7001d78dec` → vtable `0x70044dfb50` → sync job `f_7002adac84` with callback `f_7002adb604`.
- The 0x27a error is produced by that sync (cmd 10100, no directory), before any reader runs.
- Path 1 always constructs Raid and Stadium loaders after its gate; EncountOutbreak conditionally.

**Inferences:**
- If the sync later succeeds, path 1 would need delivery-cache directories `raid` and `stadium` (and maybe `encountOutbreak`) to hold content. Each reader fails with `0x47a` on an empty directory, per the earlier reader analysis.
- The labels are task names. This doesn't connect any of them to "online menu".

**Unknowns:**
- Whether the tested flow's sync was created by path 1 (`0x7001d76ef4`), path 2a (`0x7001dcd7b4`) or path 2b (`0x7001dcf00c`).
- The meaning of the `[x0+0x200]` gate and `[x0+0x208]`.
- The decision chain before `encountOutbreak`.
- The path-2 callback invoker and string.

### Smallest observation that would settle it (prepared only; NOT run; needs explicit authorization)

Label-only gdb on `lasgame.so` (hash check `b448d2f7d0b71942`, v12-style load-time install). Breakpoints on function entries; no register or memory reads:

| # | Breakpoint | Label |
|---|---|---|
| 1 | `f_7001d76e6c` | `p1.enter` |
| 2 | `L_7001d76ebc` (only if the generated label is addressable; otherwise skip) | `p1.gate_passed` |
| 3 | `f_7001dcd6f0` | `p2a.enter` |
| 4 | `f_7001dcef48` | `p2b.enter` |
| 5 | `f_7001d78dec` | `sync.factory` |
| 6 | `f_7001d78e6c` | `p1.load_factory` (ordinal within one `p1.enter` on one thread: 1st = raid, 2nd = stadium, 3rd = encountOutbreak, fixed by code order) |
| 7 | `f_7001dcd9d0` | `p2.load_factory` |
| 8 | `f_7002adac84` | `sync.run` |
| 9 | `f_7002adb604` | `sync.done` |
| 10 | `f_7002682cdc` | `reader.run` |

How to read the patterns:

| Pattern | Conclusion |
|---|---|
| `p1.enter` → `sync.factory` → `p1.load_factory` ×2 or ×3 → `sync.run` → `sync.done`, no `reader.run` | The tested sync is path 1's. Raid and Stadium (and Outbreak, if ×3) loaders were constructed, and none ran because the sync failed. |
| `p2a.enter` or `p2b.enter` before `sync.factory` | That path built the sync. Its directory name stays unknown (runtime string), but it's still irrelevant to the 0x27a error. |
| Both paths | Multiple syncs. Attribute by order only if single-threaded nesting holds. |

Limits:
- Ordinal attribution assumes one `f_7001d76e6c` invocation at a time on one thread. Concurrent entries on other threads would need thread-ID nesting (as v12 did).
- A function-entry hit shows construction, not success.
- Breakpoint 2 depends on the symbol existing in `lasgame.so` and may be dropped.

No code changed; documentation only.

## Update 2026-12-04 (latest): can Nextendo's BCAT package back a correct sync? Static research only

No HTTP request, no package fetched, no run, no gdb, no code change. Git: active checkout `a675f325`, 50 entries; report checkout 15 entries; both unchanged.

### 1. What PokeV does now (`runtime/services/misc.c`, active checkout, uncommitted)

**Fact.** Current behaviour, per IPC command:
- `bcat:u/s/a/m` → `IServiceCreator`. Cmds 0, 1 **and 2** all return the same `IServiceForGeneral` object.
- `IServiceForGeneral` cmd 10100 / 10101 → `IDeliveryCacheProgressService`:
  - cmd 0 `GetEvent` returns a signalled event;
  - cmd 1 `GetImpl` writes status 9 (Done) and result `BCAT_RESULT_NO_SYNC` = `0x27a` at +0/+4 of the 0x200 buffer.
- Every other `IServiceForGeneral` cmd returns an event plus u32 1 (a generic stub).

Consequences:
- Cmd 1 (`CreateDeliveryCacheStorageService`) gets the wrong interface, so storage, directory and file services don't exist.
- The `0x27a` is PokeV's deliberate, honest failure. The game doesn't cause it.

### 2. The BCAT client contract Violet 4.0.0 uses

**Fact: imports.** Strings in `main` show the game imports:
- `nn::bcat::Initialize`;
- `RequestSyncDeliveryCache(DeliveryCacheProgress*)` (no directory, no app ID) and `DeliveryCacheProgress::Update`;
- `MountDeliveryCacheStorage()` / `UnmountDeliveryCacheStorage()`;
- `EnumerateDeliveryCacheDirectory`;
- `DeliveryCacheDirectory::{Open(const char*), Open(DirectoryName), Read, Close}`;
- `DeliveryCacheFile::{Open(const char*), Read, GetSize, Close}`.

**Fact: SDK addresses** (sdk NSO dynsym, base `0x7008000000`):

| Function | Address |
|---|---|
| `MountDeliveryCacheStorage()` | `0x70080a3770` |
| `EnumerateDeliveryCacheDirectory` | `0x70080a3970` |
| `RequestSyncDeliveryCache(Progress*)` | `0x70080a3ab0` |
| `DeliveryCacheDirectory::Open(const char*)` | `0x70080a57dc` |
| `DeliveryCacheDirectory::Read` | `0x70080a5be8` |
| `DeliveryCacheDirectory::GetCount` | `0x70080a5d24` |
| `DeliveryCacheFile::Open(const char*)` | `0x70080a6080` |
| `DeliveryCacheFile::Read` | `0x70080a6530` |
| `DeliveryCacheFile::GetSize` | `0x70080a6678` |
| `DeliveryCacheProgress::Update` | `0x70080a6980` |

**Fact: method slots.** In the generated SDK:
- `DeliveryCacheFile::Read` and `DeliveryCacheDirectory::Read` dispatch through proxy vtable `+0x28`;
- `GetSize` and `GetCount` dispatch through `+0x30`.

**Inference.** If the proxy's method list starts at `+0x20`, these are method indices 1 and 2. That matches the interface layout below. The command IDs inside the proxies weren't read instruction by instruction.

**Contract.** Cmd IDs and signatures come from Lichii `src/core/hle/service/bcat/*` @`50f18701024a`, cross-checked by the SDK facts above. Already confirmed in-game earlier: 10100 → progress object; progress cmd 1 with a 0x200-byte out buffer, status at +0 and result at +4.

| Interface | Cmd | Method | In | Out |
|---|---|---|---|---|
| `IServiceCreator` (`bcat:u`) | 0 | CreateBcatService | pid | `IBcatService` |
| | 1 | CreateDeliveryCacheStorageService | pid | `IDeliveryCacheStorageService` |
| `IBcatService` | 10100 | RequestSyncDeliveryCache | — | `IDeliveryCacheProgressService` |
| | 10101 | …WithDirectoryName | DirectoryName[0x20] | same |
| `IDeliveryCacheProgressService` | 0 | GetEvent | — | copy handle |
| | 1 | GetImpl | — | `DeliveryCacheProgressImpl`, 0x200 bytes (HipcPointer): status s32 +0, result +4, sizes |
| `IDeliveryCacheStorageService` | 0 | CreateFileService | — | `IDeliveryCacheFileService` |
| | 1 | CreateDirectoryService | — | `IDeliveryCacheDirectoryService` |
| | 10 | EnumerateDeliveryCacheDirectory | — | s32 count; DirectoryName[] (MapAlias) |
| `IDeliveryCacheDirectoryService` | 0 | Open | DirectoryName[0x20] | — |
| | 1 | Read | — | s32 count; entries[] (MapAlias), each `{FileName[0x20], u64 size, digest[0x10]}` = 0x40 bytes |
| | 2 | GetCount | — | s32 |
| `IDeliveryCacheFileService` | 0 | Open | DirectoryName[0x20], FileName[0x20] | — |
| | 1 | Read | u64 offset | u64 bytes; buffer (MapAlias) |
| | 2 | GetSize | — | u64 |
| | 3 | GetDigest | — | digest[0x10] |

Results (module 122, from Lichii `bcat_result.h`):

| Result | Value | Meaning |
|---|---|---|
| InvalidArgument | `0x27a` (2122-0001) | |
| FailedOpenEntity | `0x47a` (2122-0002) | |
| EntityAlreadyOpen | `0xc7a` | |
| NoOpenEntry | `0xe7a` | the same value appears in the SDK's `DeliveryCacheFile::Read` (`xr_23 = 0xe7a`) |

Name rules (Lichii and its doc):
- directory names `[A-Za-z0-9_-]`, file names `[A-Za-z0-9_.]`;
- 1–31 characters, no trailing `.`.

**Minimum sequence for Violet**, from the earlier reader analysis plus the table above:
1. `CreateBcatService` → 10100 → progress `GetEvent` / `GetImpl` until status 9; the sync job reads the result.
2. `CreateDeliveryCacheStorageService` (`MountDeliveryCacheStorage`; the game retries on `0x67a`).
3. For each loader:
   - `CreateDirectoryService` → `Open(dir)` → `Read` (the loader sums the counts; zero → the game's own `0x47a`);
   - `CreateFileService` → `Open(dir, file)` → `GetSize` → `Read(offset)`.
4. `EnumerateDeliveryCacheDirectory` is used only by reader mode 2, which no caller uses (earlier finding).

### 3. Nextendo's route and Lichii's client (pinned)

**`NextendoNetwork/nextendo-account` @`61845fa2742f`, `main.go`** (PolyForm Shield 1.0.0):
- `GET /api/bcat/<titleId>` streams `bcat_store/<titleId>.zip` as `application/zip`, or **204** if there's none.
- **No authentication** ("the schedule is public, non-sensitive config").
- `reTitleID = ^[0-9a-fA-F]{16}$`, applied on the `/cache` sub-route.
- `GET /api/bcat/<id>/cache` returns a different `NXBC` bundle for the homebrew, with `X-Nextendo-SHA256` and an Ed25519 `X-Nextendo-Signature`. The plain zip route sets no signature header.
- **Caveat:** this is the public source. The deployed server may differ.

**`zortos293/Lichii` @`50f18701024a`** (GPL-3.0-or-later; files carry Eden/Citron notices):
- `docs/nx2/nextendo-bcat.md` (commits `86b6897e80ac`…`87fc9409230e`).
- `src/core/hle/service/bcat/backend/nextendo.cpp`:
  - `GET https://nextendo.network/api/bcat/<016x lowercase>` with `User-Agent: Lichii/<ver>` and `X-Nextendo-Client-Id`;
  - no account token, no redirects, a 15 s deadline shared with the fallback;
  - counted against the client-wide budget of **15 requests per minute** (`src/common/nextendo.h:58`, `RequestsPerMinute`).
- Status handling:
  - 200 → validate, then install if the SHA-256 changed or the cache is empty;
  - 204 → keep the local cache;
  - anything else or unreachable → keep the local cache and boot anyway.
- **Scarlet → Violet fallback.** If `0100A3D008C5C000` gets 204 or 404, Lichii fetches `01008F6008C5E000` ("Scarlet and Violet share one event package, published under Violet's title ID") and installs it into Scarlet's folder.
- Validation, all in-memory before install:
  - ZIP with stored or deflate only; no symlinks, encryption or split archives;
  - entries exactly `<dir>/<file>`;
  - name rules as above; no case-only collisions;
  - at most 512 entries; download at most 32 MiB and unpacked total at most 32 MiB;
  - CRC-32 checked; the package must not be empty.
- Install: atomic stage/rename into `<nand>/system/save/bcat/<TITLE ID>/<dir>/<file>`, with `.nextendo_bcat_hash` stored alongside.
- How the game sees it: Lichii's `bcat:*` storage, directory and file services read that folder, with MD5 digests.
- **Sync result:** `NullBcatBackend::Synchronize` / `SynchronizeDirectory` → `FinishDownload(ResultSuccess)`, *regardless of whether a package was installed* (`backend/backend.cpp:92-100`).

**Inference.** On a 204, Lichii reports a successful sync and serves an empty or old cache. For Violet that would move the failure to the reader's `0x47a`. PokeV shouldn't copy that behaviour (see the design).

### 4. Reconciling with Violet's readers

**Facts:**
- Path 1 constructs loaders for `raid` and `stadium` unconditionally after its gate, and for `encountOutbreak` conditionally.
- Path 2's directory name comes from a runtime callback.
- Each loader needs its directory to open and hold at least one file.

**Unknowns:**
- The package's actual directories and files, since it hasn't been fetched.
- Whether the server currently serves Violet, and what it serves for Scarlet.
- Which construction path the tested flow used.

So: a package that contains `raid/` and `stadium/` with files would satisfy path 1's always-built loaders. One that lacks either would leave that loader failing with the game's own `0x47a`. Nothing here assumes the menu flow reads a particular directory.

### 5. Proposed design (not implemented)

1. **Package source, outside the game:**
   - The launcher fetches the package (opt-in, Nextendo enabled, at most one request per launch per title, Scarlet → Violet fallback only on 204/404). Or the user imports a `.zip`.
   - It validates with the same rules as §3, implemented independently in PokeV (no Lichii code).
   - It installs atomically into `<data root>/bcat/<TITLE ID>/` with a SHA-256 marker and a `meta` record (source, title used, timestamp).
   - It's never fetched by the runtime during play and never sent through the game's redirected network.
2. **Runtime state, once per boot:** `bcat_cache_ready(title)` = a validated install exists, with ≥ 1 directory and ≥ 1 file. Directory listings and sizes are loaded at boot. Files are read on demand from disk.
3. **Sync (10100 / 10101):**
   - **Ready** → Done (9), result **0**, sizes filled in.
   - **Not ready** → Done (9) with the current honest failure `0x27a`, unchanged.
   - 10101 with a directory that's absent → the same honest failure. Its exact SDK result is still to be confirmed.
4. **Storage (`IServiceCreator` cmd 1)** returns a real `IDeliveryCacheStorageService` (0 / 1 / 10 as in the contract table), plus directory service (0 / 1 / 2) and file service (0 / 1 / 2 / 3), with these results:
   - InvalidArgument for bad names;
   - FailedOpenEntity for a missing directory or file;
   - EntityAlreadyOpen / NoOpenEntry for open-state errors.
   - Reads are clamped to file size; MD5 digests are computed at boot or on demand.
   - When not ready, storage still exists but every open fails with FailedOpenEntity, so the game's own errors stay honest.
5. **Unchanged:** offline default (no fetch, current behaviour); no fabricated directories or files; logs record counts, sizes and hash prefixes only, never file contents.

### 6. Offline regression-test plan (to write later; not run now)

Use a pure-C package validator plus an IPC harness in the style of `tools/test_net_services.c`, with synthetic zips built in the test.

Validator:
- valid stored and deflate entries;
- root-level entry, nested depth, bad characters, a 32-character name, trailing `.`;
- case-collision;
- symlink bit, encrypted flag, unsupported method;
- CRC mismatch, truncated or split archive;
- more than 512 entries, more than 32 MiB;
- an empty zip;
- install interrupted between renames, then recovered.

IPC sequence:
- **not ready:** 10100 → status 9 / `0x27a`, event signalled; storage opens return FailedOpenEntity;
- **ready:** 10100 → 9 / 0; cmd 1 storage → directory Open(`raid`) → Read returns the right count and 0x40-byte entries; Open of a missing directory → `0x47a`; file Open → GetSize → Read at offsets 0, mid and EOF; GetDigest = MD5;
- state errors: double Open → `0xc7a`; Read before Open → `0xe7a`;
- 10101 with a valid or missing name;
- name validation on 0x20-byte fields with and without NUL;
- the earlier regression (progress object, not an event) still passes.

### Remaining blocker and the one external request (NOT made; awaiting approval)

**Blocker:** whether Nextendo serves a Violet package today, and whether it contains `raid/` and `stadium/` (and `encountOutbreak/`) with files.

**Proposed request:**
- `GET https://nextendo.network/api/bcat/01008f6008c5e000`, one request, no cookies, no `Authorization`, no `X-Nextendo-Client-Id`, `User-Agent: PokeV-Recomp-research`, no redirects.
- Record only the HTTP status, Content-Length, SHA-256 and the zip's central-directory names and sizes. Don't extract or inspect file contents.
- **Data exposure:** the source IP and the Violet title ID to nextendo.network, the same as any Lichii user at boot. No account data.
- **Budget:** one request. Lichii's client limit is 15 per minute, which is self-imposed; the server-side rate limit wasn't found in the public source.
- Scarlet (`0100a3d008c5c000`) isn't needed, given Lichii's documented fallback; that would be a second, separately approved request.

## Update 2026-12-04 (latest): the authorized Violet BCAT GET, and the static trace of which path reads it

### The single authorized request (performed by the user's approved run; metadata only)

`GET https://nextendo.network/api/bcat/01008f6008c5e000`, unauthenticated, one request:
- **HTTP 200**; Content-Length = bytes received = **16,390**.
- SHA-256 `670f1a3b208ad8a615c67ae93fe55c057bee5cb7d15856b5919dfc344205f46c`.
- A valid ZIP central directory listing **6 files: 5 under `raid/`, 1 under `normal/`**. No `stadium/`, no `encountOutbreak/`.
- The ZIP wasn't saved, extracted or read. CRCs and contents are unchecked. **No claim is made that any file is valid game content.**
- No further request is authorized.

### Static trace

Inputs re-verified:
- `lasgame.so` `b448d2f7d0b71942`; `exefs/main` `f05bd7fedaf6f0ba`; build `65ac11c64c56a0bb-709BFD6611529864`.
- Relocations: all 279,578 `R_AARCH64_RELATIVE` entries parsed from the NSO's `.dynamic` / `RELA` (via MOD0).

**Fact: all three construction paths are Lua C bindings.** Each callback is registered by a function listed in a `luaL_Reg`-style `{name, function}` table, with hashed names and a `__gc` entry in the same table:

| Path | Callback | Registered by (loads callback slot) | That registrar's table entry | Lua name |
|---|---|---|---|---|
| 1 | `f_7001d76e6c` (slot `0x70046d5fa0`) | `f_7001b3bb60` (load at `main_703.c:4837`, passed to `f_7001b3bc9c` at return `0x7001b3bba8`) | `0x700442c270`, name `0x700442c268` | **`f21EAE526`** |
| 2a | `f_7001dcd6f0` (slot `0x70046d6468`) | `f_7001b8b320` (load `0x7001b8b370`, to `f_7001b8b3f0`) | `0x700442fd40`, name `0x700442fd38` | **`f938E6878`** |
| 2b | `f_7001dcef48` (slot `0x70046d6470`) | `f_7001b8b430` | `0x700442fd50`, name `0x700442fd48` | **`f5DA1B7CE`** |

- The `0x700442fcc0–fd88` table holds pairs like `fABB75667`, `__gc`, `f938E6878` → `f_7001b8b320`, `f5DA1B7CE` → `f_7001b8b430`, `f2E8E97DA` → `f_7001b8b500`, and so on.
- **Superseded:** the earlier note called `0x700442fd40/50` "vtable slots". They are Lua registration-table entries.

**Consequences:**
- Which BCAT pipeline runs, and when, is decided by **game Lua scripts** calling `f21EAE526`, `f938E6878` or `f5DA1B7CE`. The game's C++ doesn't decide it.
- For paths 2a and 2b, the directory name copied with `"%s"` reaches the callback as its `x1`. The registrars build the callback with a value from `f_7001b8b240(L, 1)`. **Inference:** that's the Lua call's first argument, so the name is a script-supplied string.
- `f_7001b3bb60` / `f_7001b8b320` end with `f_7000b419e0(L, bool)` and return 1. **Inference:** they return a boolean to Lua.

**`normal`:**
- The only exact `"normal"` literal in `main` is at `0x7003b31ffa`.
- Its only code reference is in `f_7002045c4c` (load at `main_778.c:11054`, length 6). That function also uses `loop`, `decide` and `catch`, plus refcount assertions. It has no direct callers and no relocation slot.
- `color_normal` and `binormal` are unrelated suffix matches.
- **Nothing ties `"normal"` in code to any BCAT path.**
- **Inference:** if `normal/` is read, its name comes from a script argument on path 2a or 2b. That's not proven.

**Scripts are not readable here.** A plaintext search of the 9.9 GB `romfs.bin` for `f938E6878`, `f5DA1B7CE` and `BcatSync` found nothing (`grep -a`, 0 hits). The script data is probably inside the game's compressed archives, which this task didn't unpack.

### Comparing the package to the known readers

| Reader | Dir needed | Package index | Verdict (index only) |
|---|---|---|---|
| Path 1 Raid loader (always built after the gate) | `raid` | 5 files | directory present with files |
| Path 1 Stadium loader (always built after the gate) | `stadium` | **absent** | **would fail** (the reader needs the directory to open and hold ≥ 1 file; expect the game's own `0x47a` / open failure) |
| Path 1 EncountOutbreak loader (conditional) | `encountOutbreak` | absent | would fail *if* built |
| Path 2a / 2b loader | runtime (Lua) string | — | unknown; `normal` would be present *if* that is the string |

- **Conditional implication:** if the tested flow uses path 1 and its Stadium loader runs after a successful sync, this package doesn't satisfy it.
  - Whether the loader's failure is fatal to the online flow is unknown. Path 1 builds Parse/Recover stages, and "Recover" suggests a fallback, but that's a label, not evidence.
- If the flow uses path 2a/2b with the string `normal` (or `raid`), the package index has that directory. That says nothing about file validity.

### Facts / inferences / unknowns

**Facts:**
- The GET metadata above.
- All three paths are Lua-registered C functions (`f21EAE526`, `f938E6878`, `f5DA1B7CE`).
- The only `"normal"` literal in code is unrelated to BCAT by any static link.
- The package has no `stadium/` or `encountOutbreak/`.

**Inferences:**
- The path-2 names are Lua arguments.
- The Nextendo package is shaped for a script-named reader (`normal`) plus `raid`.

**Unknowns:**
- Which Lua binding the tested menu flow calls.
- The path-2 string values.
- Whether the Stadium loader's failure is fatal.
- The file contents.

**Static analysis can't identify the tested path.** The selection is in Lua script data that isn't readable without unpacking game archives.

### Smallest next observation (NOT prepared, NOT run; needs explicit approval)

Label-only gdb, v12-style load-time install, hash check `b448d2f7d0b71942`. **Four function-entry breakpoints, no register or memory reads:**

| Breakpoint | Label |
|---|---|
| `f_7001d76e6c` | `p1.cb` |
| `f_7001dcd6f0` | `p2a.cb` |
| `f_7001dcef48` | `p2b.cb` |
| `f_7002adac84` | `sync.run` |

Interpretation:
- The callback label(s) seen before the `sync.run` that precedes the ErrorViewer identify the path.
- `p1.cb` only → path 1, so `stadium` would be required after a successful sync.
- `p2a.cb` / `p2b.cb` only → a script-named reader; its name stays unknown without reading `x1`.

Limits:
- Several callbacks can fire (scripts may set up more than one pipeline). Attribution is by order only, and several syncs may be pending.
- gdb all-stop serialises the hits but doesn't link a callback to a particular `sync.run`.
- An entry hit shows a pipeline was built, not that it ran to completion.
- **It wouldn't reveal the path-2 directory name.** That needs one extra, separately authorized read: the `"%s"` source string at `f_7001dcd6f0` / `f_7001dcef48`, logged only if it equals one of the fixed set `{raid, normal, stadium, encountOutbreak}`, otherwise logged as `other`.

No code changed; documentation only.

## Update 2026-12-04 (latest): path capture v14, single authorized run: path 1 built the sync

Run: `/var/home/dlima/pokev-validation/gdb-order/path14-20261204-181846.log`. Scripts `path_v14.{py,sh}` in the same folder.
- Four function-entry breakpoints, label only. No register or memory reads; no directory-name check.
- Install: `attached_before_gamelib=true`, `install_via_catch_load=true`, `gamelib_hash_ok=true`, `install_ok=true`, `READY breakpoints=4/4`. Readiness was confirmed to the user before the online attempt.
- One online attempt; the game exited normally (`CAPTURE END`). No capture process remains.

Hits, in full and in order:
1. `HIT p1.cb`
2. `HIT sync.run`
3. `HIT sync.run`

**Facts (this run):**
- The Lua-registered path-1 callback `f_7001d76e6c` (binding `f21EAE526`) ran **once**.
- The path-2 callbacks `f_7001dcd6f0` (2a) and `f_7001dcef48` (2b) **did not run**.
- The sync job's run function `f_7002adac84` was entered **twice**, both times after `p1.cb`. That matches capture7's `bcat.sync_job` ×2.

**Association (static + this run):**
- Sync jobs are constructed only by `f_7002685024`, reached only through the `Bcat Sync` task class (vtable `0x70044dfb50`). That class is created only by `f_7001d78dec`, whose only callers are paths 1, 2a and 2b.
- gdb attached before `lasgame.so` loaded, so nothing ran unobserved earlier.
- Paths 2a and 2b didn't run, so **both `sync.run` entries belong to syncs built by path 1's pipeline.** There's one pipeline-building callback in this run, so there's no ambiguity between pipelines.
- **Still ambiguous within path 1:** whether the two entries are one sync job entered twice (e.g. a state-machine re-entry) or two job instances. These breakpoints can't tell. Either way the result is set by PokeV's handler (`0x27a`).

**Consequences:**
- The tested online-menu flow uses **path 1**.
- After a successful sync, that pipeline always builds Raid and Stadium loaders, and EncountOutbreak conditionally.
- The Nextendo Violet package index (`raid/` with 5 files, `normal/` with 1, no `stadium/`) would satisfy the Raid loader's directory requirement but **not the Stadium loader's**. Whether a failed Stadium load ends the online flow is unknown.
- `normal/` isn't used by this flow's readers.

**Not shown:**
- whether either loader runs (the sync still fails with `0x27a`);
- file validity;
- authentication, matchmaking, P2P or multiplayer.

## Update 2026-12-04 (latest): does a missing `stadium/` stop path 1 after a successful sync? Static only: UNDETERMINED

Inputs: `lasgame.so` `b448d2f7d0b71942`, build `65ac11c64c56a0bb-709BFD6611529864`; generated C `Projects/PokeV-Recomp/generated/main`. No run, gdb, server contact or code change.

**Conclusion:** static analysis can't establish what path 1 does when the Stadium load fails. The recovery step is a generic **`RecoverThen`** combinator whose behaviour depends on a type-erased closure. There is no Stadium-specific handler that can be read directly.

**Facts:**
- **Recover Stadium is a named task.** In `f_7001d76e6c`, at `L_7001d77078` (≈`0x7001d77078`–`0x7001d77158`), the task descriptor is built as:
  - hash `0x40a003442ce22664`, name `"Recover Stadium"` (`0x7003b20624`), length `0xf`, stored at `[x29-232]` / `[x29-216]`;
  - two type-erased callables: `[x29-144] = {0x70009e9880, 0x70009eb464}` and `[x29-128] = {0x70009f6630, 0x70009f6708}`;
  - passed to `f_70014d1ba8` (return `0x7001d77158`).
- **`f_70009e9880`** (2,015 lines) is a generic combinator. Its only decoded string is **`"RecoverThen"`** (`0x7003b7e351`), and it builds further tasks through `f_70014d1ba8` (×3).
  - **`f_70009f6630` / `f_70009f6708`** are closure copy/destroy helpers: refcount `ldx16`/`stx16` on `+0x1a`, a handle copy, and a release via vtable. They aren't recovery logic.
  - **`f_70009eb464`** is a manager/trampoline (tail `rt_dispatch` through `x1`).
- **Superseded: "EncountOutbreak is conditional."** The branches between the Stadium loader and the EncountOutbreak loader (`0x7001d77068`–`0x7001d771c8`) are shared-pointer refcount increment/decrement loops. Their only other exits (`L_7001d78a20`, `L_7001d78a40`, `L_7001d789f8`) call the assertion handlers `f_700343cf90` / `f_700343e5c0` with file/line strings. So **the EncountOutbreak loader is constructed whenever the gate passes**, apart from assertion failures, just like Raid and Stadium.
- **No evidence ties BCAT to matchmaking.** Nothing found shows the online-menu flow waiting on the Raid / Stadium / EncountOutbreak task results before later online work. That dependency is neither shown nor ruled out.

**Inferences:**
- "Load → Parse → RecoverThen" per feature suggests a load failure is meant to be handled (recovered) instead of surfaced. That's a label-level reading, not proof.
- Without `stadium/` and `encountOutbreak/` directories, both of those loaders would fail at `DeliveryCacheDirectory::Open`. What their RecoverThen does next is unknown.

**Unknowns:**
- The RecoverThen closure's behaviour: swallow and default, retry, or propagate to the job error, and so to the ErrorViewer.
- Whether the menu flow waits for these tasks.
- File validity.

**Why the capture route doesn't work yet:**
- Any runtime observation of the loaders needs the sync to **succeed**. PokeV's handler currently always returns `0x27a`, and the storage service doesn't exist. So no label-only capture on the current build can reach the Stadium loader.
- Observing it needs a runtime change first (the content-backed sync and storage design), which is outside this task.

**Smallest next steps (neither authorized nor prepared):**
1. **Static, cheaper:** decode `f_70009e9880`'s control flow at the point where it inspects the preceding task's result: does the error branch call the recover closure and then complete with success? About 2,000 lines, but self-contained.
2. **Runtime, after an authorized code change:** with a package-backed sync, use label-only breakpoints on:
   - the reader `f_7002682cdc`;
   - the reader-error callback path (vtable +8 of the reader's callback, to be resolved);
   - the RecoverThen invoke `f_70009e9880`;
   - the job-error callback `f_7002adb604`;
   - the ErrorViewer launch.

   That would show whether the missing `stadium/` leads to recovery or to the ErrorViewer. It wouldn't prove later matchmaking.

## Update 2026-12-04 (latest): RecoverThen decode attempt, static only: still UNDETERMINED

Inputs re-verified: `lasgame.so` `b448d2f7d0b71942`, build `709BFD66`. No run, gdb, server contact or code change.

**Facts (instruction level, `f_70009e9880`):**
- **Entry:**
  - `x0` = the continuation's closure storage (`xr_20`); `xr_23 = [x0]` is the continuation state object.
  - `x1` points to an incoming handle: `xr_19 = [x1]`, then `[x1] = 0`, so ownership is moved in.
  - That handle is reference-counted (`+0x30` → control block, count at `+0x1a`).
  - **Inference:** this is the prior task's result/future.
- **Main sequence:**
  1. Builds a further task via `f_70014d1ba8` (return `0x70009e9aa8`).
  2. Calls `f_700167de7c(sp+0x40, sp+0x30)` (return `0x70009e9b64`).
  3. Tests the **byte `[state+0x140]`**:
     - If it's non-zero (`L_70009ea520`), it makes a virtual call `[[obj-0x28]+0x78]` on the object at `[sp+0x40]+0x10`, then rejoins.
     - Either way it continues to `f_700144631c(state+0x130, sp+0x40)` (return `0x70009e9b78`).
  - The same `+0x140` test / `+0x130` call pattern repeats at rec lines 412–416 and 613–616: **three repetitions**, consistent with three chained stages.
- **`f_700167de7c` (282 lines) and `f_700144631c` (229 lines)** are generic synchronisation/handle helpers: lock `f_7000b44204`, assertion handlers `f_700343e5c0` / `f_700343cf10/20`, and `f_7000b44438`. They aren't BCAT- or error-specific.
- **Not in this function:**
  - no comparison of a result code with a constant;
  - no reference to the BCAT job-error callback `f_7002adb604`;
  - no ErrorViewer symbol.
- **The failure decision isn't made here.** Whatever happens on failure goes through indirect calls (`rt_dispatch` via vtable `+0x78`, and the closure's own invoker). Their targets are runtime objects.

**Missing link (exact):**
- The concrete type of the object whose vtable `+0x78` slot is called at `0x70009ea540` (and its two siblings `0x70009ea564` / `0x70009ea588`).
- The meaning of `[state+0x140]` (set vs. clear on error).
- Without both, static analysis can't say whether a failed Stadium/EncountOutbreak load is swallowed, retried or propagated.
- **Online flow:** no code link was found from these loader / recover tasks' results to later online work (or matchmaking). That dependency is neither shown nor excluded.

**Smallest next step options:**
1. **Static, bounded:** find every store of a non-zero byte to `+0x140` of this continuation-state type (search writers of `0x140` alongside `0x130` helpers), and resolve which vtables have `+0x78` entries reachable from `f_70014d1ba8`'s task objects. A few hours of tracing, no runtime needed.
2. **Runtime:** this requires package-backed sync first, which needs separate authorization. Not proposed for preparation now.

## Update 2026-12-04 (latest): RecoverThen `+0x140` / `+0x78` links, static only: still UNRESOLVED

Re-verified `lasgame.so` `b448d2f7d0b71942`, build `709BFD66`. No run, gdb, server contact or code change.

**Facts:**
- **Search scope.** I looked for byte stores to `+0x140` (`ST8(base+0x140)`) inside the files that call `f_700144631c`, the helper `f_70009e9880` calls on `state+0x130`.
  - That helper has **254 call sites**, so it's generic, not BCAT-specific.
- **Zero writes:**
  - Two constructors in the BCAT area write `+0x140 = 0` with an identical field layout:
    - `f_7001d7ef70` (`main_731.c:7573`);
    - `f_70026d6720` (`main_866.c:5925`).
  - Both set `+0xd0 = 0` (byte), `+0x120 = 0` (u32), `+0x138 = 0`, `+0x140 = 0` (byte) and `+0x110 = 0x1fffffffffffffff`, and initialise `+0xe0` / `+0x100` from `[obj+8]`.
  - **Inference:** this is the same state class (or a template sharing its layout) as `f_70009e9880`'s `xr_23`. It isn't proven that either instance *is* the object `f_70009e9880` receives.
- **Non-zero writes in that set:** `f_7000a55700`, `f_700185d428`, `f_7002b32bdc`. None of them has a base shown to be this state object, so by the evidence rule they aren't relevant.
- **Not covered by the search:**
  - stores through other forms (e.g. pair stores, a different base plus a computed offset);
  - stores in functions that don't call `f_700144631c`.
- **The `+0x78` call sites** (return addresses `0x70009ea540`, `0x70009ea564`, `0x70009ea588`, all inside `f_70009e9880`): the object is `[[sp+0x40]+0x10] - 0x28`, where `[sp+0x40]` is written by the generic helper `f_700167de7c` from a runtime handle.
  - No static construction site ties that handle to a specific vtable, so **the target isn't statically identifiable from this function**.
  - The Stadium, Raid and EncountOutbreak instances all pass through the same generic code, so **they can't be told apart here**.

**Missing links (precise):**
- The construction site of the state passed as `[x0]` to `f_70009e9880` for "Recover Stadium". It's created inside `f_70014d1ba8`'s generic task machinery, not in `f_7001d76e6c`.
- The writer that sets `+0x140` non-zero on that object.
- The dynamic type of the `+0x78` receiver.

**Smallest next step:**
- **Static:** fully decode `f_70014d1ba8` (the task-creation entry) to the allocation of the continuation state, then search all writers of that class (by vtable, if it has one).
- **Runtime:** still blocked; it needs the loaders to run, i.e. package-backed sync, which isn't authorized.

## Update 2026-12-04 (latest): task object behind `f_70014d1ba8` identified; `+0x140` / `+0x78` partly resolved

Re-verified `lasgame.so` `b448d2f7d0b71942`, build `709BFD66`. Static only.

### Facts

**Allocation and construction (`f_70014d1ba8` → `f_70014d1d0c` → `f_70014d1e9c`):**
- `f_70014d1d0c` asks the allocator for **0x150 bytes, alignment 0x10**: a virtual call `[[alloc]+0x10]` with `x1 = 0x150`, `x2 = 0x10`, return `0x70014d1d88`.
- It then calls the constructor `f_70014d1e9c(obj, desc, …)` (return `0x70014d1dc8`). `f_70014d1ba8` stores the object in its out-handle (`[x8]`) and calls `f_70014d209c` (return `0x70014d1c3c`).

**What the constructor writes:**
- The final vtables are **primary `0x7004452090` at +0**, `0x7004452138` at +0x20 and `0x7004452188` at +0x28. That's after earlier base vtables `0x70044521e0` and the `0x70046d8c78` table.
- `+0x48 = 0` (u32), `+0xd0 = 0`, `+0x120 = 0`, `+0x138 = 0`, **`+0x140 = 0`** (byte), `+0x110 = 0x1fffffffffffffff`.
- **The descriptor's callable is moved into the object:**
  - `obj+0x50..0x68` ← descriptor words `+0x00..+0x18`. For "Recover Stadium" that's `{f_70009e9880, f_70009eb464, f_70009f6630, f_70009f6708}`.
  - Then the descriptor's copy helper (`[desc+0x10]` = `f_70009f6630`) is called with `(desc+0x20, obj+0x70)` (return `0x70014d1fc4`). That copies the captured, reference-counted handle into `obj+0x70`.
- **Superseded:** the previous entry treated `f_7001d7ef70` / `f_70026d6720` as candidate constructors by layout only. The proven constructor of this object is `f_70014d1e9c`.

**Primary vtable `0x7004452090` (from relocations):**

| Slot | Target | Behaviour |
|---|---|---|
| +0x00 | `f_7001d7d548` | destructor; rewrites the same vtables |
| +0x68 | `f_70009e3784` | returns `[obj+0x48]` |
| +0x70 | `f_70009e378c` | returns `[obj+0x48] == 0` |
| **+0x78** | **`f_70009e379c`** | see below |
| +0x88 | `f_70014d209c` | the scheduling routine `f_70014d1ba8` calls after construction |

**`f_70009e379c` (slot +0x78), complete body:**
1. If `[obj+0x48] != 0`, return.
2. Otherwise write **`[obj+0x140] = 1`**, load `[obj+0x130]`, and if `[[obj+0x130]+0x10]` is non-null, tail-call the **same slot +0x78** on `[[obj+0x130]+0x10] - 0x28`.
- It's a flag that's set and forwarded down a chain linked through `+0x130`. It **doesn't read any result code, retry, recover, or call the BCAT job-error callback `f_7002adb604`**.
- This is the only write of a non-zero value to `+0x140` found for an object proven to be of this class.

**The `f_70009e9880` call sites:**
- `0x70009ea540`, `0x70009ea564` and `0x70009ea588` call `[[o]+0x78]` with `o = [[sp+0x40]+0x10] - 0x28`. That's the same `ptr - 0x28` convention as `f_70009e379c`'s own chain step.
- `f_70009e9880` also reads `[state+0x140]` and calls `f_700144631c(state+0x130, …)`, the same fields this class owns.

### Inferences (strong, not proven)
- `f_70009e9880`'s `xr_23 = [x0]`: `x0` is the closure storage at `obj+0x70`, so `xr_23` is the **captured handle**. That's the task object passed at `[x29-112]` in `f_7001d76e6c`, i.e. the preceding task in the chain.
  - Its `+0x140` / `+0x130` / `+0x78` usage matches this class.
  - Proof needs that preceding task to have been created through `f_70014d1ba8` too. Likely, since every stage in `f_7001d76e6c` uses it, but not traced instance by instance.
- So `+0x140` is a **propagated chain flag**, set on not-yet-completed tasks (`+0x48 == 0`). That's consistent with cancellation or abandonment propagation. It isn't a success/failure marker.

### Unknowns
- **What the values of `+0x48` mean.** Writers in task-machinery and BCAT code: `f_70014d3570`, `f_70014de264`, `f_7001d80e28`, `f_7001d8152c`, `f_7001d816f0`, `f_7001d83db8`, plus five `stl32` stores in `f_70014d209c`. None is decoded yet. A failed task's `+0x48` value, and therefore what RecoverThen does with it, stays unresolved.
- **Distinguishing Stadium from Raid and EncountOutbreak:** the class, vtables and `f_70009e9880` are shared. The only per-instance difference established is the descriptor content (name, hash, captured handle). **Statically, nothing distinguishes the Stadium instance's failure handling.**
- **No link from these tasks to later online work or matchmaking** was found.

### Next static step
Decode the `+0x48` writers. Start with the five `stl32` sites in `f_70014d209c` (the vtable +0x88 routine), then the BCAT-area `f_7001d80e28` / `f_7001d8152c` / `f_7001d816f0` / `f_7001d83db8`. Map each stored value to success vs failure, then re-read `f_70009e9880`'s branch on the predecessor's state.

## Update 2026-12-04 (latest): task status word `+0x48`, writers decoded; recover/propagate still open

Re-verified `lasgame.so` `b448d2f7d0b71942`, build `709BFD66`. Static only.

**Correction:** the previous entry's `+0x48` writer list was built with `awk NR`, which counts lines across files, so its line numbers were wrong. Re-checked per function.

### Facts

**Writers ruled out:**
- **The five `stl32` sites in `f_70014d209c`** (returns `0x70014d2508/252c/2550/2574/2598`) store `0xfffffffe` to **`+0x1c` of a reference-count control block** (the base is `[handle+0x10]`'s owner; same pattern as the `+0x1a` counters). They aren't writes to the task's `+0x48`. **Not relevant.**
- **`f_70014d3570`** stores a computed `0/1` (`[x8+x9] != 0`), and has 2 callers in `main_590` / `main_795`.
- **`f_70014de264`** stores the high half of `f_70014df1d0`'s return and is slot `0x70044836d0` of another vtable.
- No relocation or construction link ties either base to the `0x7004452090` task class. **Not shown relevant.**

**The BCAT-area writers** (same field set as the `f_70014d1e9c` constructor: `+0x48`, `+0xd0`, `+0xe0`):

| Writer | Stores at `+0x48` | Also does |
|---|---|---|
| `f_7001d80e28` | **1** | first stores a 10-byte value (`u64` + `u16`) into the task's result slot |
| `f_7001d8152c` | **2** | first clears `+0xd0` and calls `f_7001d81578(task+0xe0, payload)` |
| `f_7001d816f0` | **3** | — |
| `f_7001d83db8` | **3** | generic template instance, 426 callers |

- `f_70009e3784` (vtable +0x68) returns this word.
- `f_70009e379c` (vtable +0x78) only acts when it's 0, so **0 = not yet completed** (fact from code).

**Which branch sets each status:** the reader's coroutine **`f_70026826a8`** (the twin `f_700268745c` is identical in shape) is the only BCAT caller that sets all three.
- Its state word is `[co+0x58]`. Jump table `0x7003c688f0`, bytes `[0,106,124,64,96]`, base `0x7002682714`.

| Coroutine state | Target | Action |
|---|---|---|
| 0 | `0x7002682714` | runs the directory reader `f_7002682cdc` (return `0x70026827e0`) and stores its return in `[co+0x70]`. Next state: **3 if the return is all-ones (`adds x8,#1` → EQ)**, otherwise **1**. |
| 1 | `0x70026828bc` | reads the next task's `+0x140` and `[co+0xa4]`; may call `f_7002682d68` / `f_7002682d78` (waiting / abandon handling) |
| 2 | `0x7002682904` | **task status 1** via `f_7001d80e28`, value from `co+0x80` |
| 3 | `0x7002682814` | **task status 2** via `f_7001d8152c`, payload built by `f_7002682dc4(co+0xa0)` |
| 4 | `0x7002682894` | **task status 3** via `f_7001d816f0`, no payload |

- `f_70009e9880` (RecoverThen) **never loads `+0x48` directly**. It only reaches the previous task's state through the generic helpers `f_700167de7c` / `f_700144631c`. No compare of status values was found in its body (its only `0x48` loads are `sp+0x48` locals).

### Inferences (not proven)
- 1 = completed with a value.
- 2 = completed through the reader's all-ones-return path, with a payload from `co+0xa0` stored at `task+0xe0` (looks like an error/exception object).
- 3 = abandoned or cancelled (no payload; reached from state 4).
- These labels come from the data flow, not from names. The *meaning* of the payload at `+0xa0` / `+0xe0` isn't decoded.

### Unknowns, i.e. the exact missing links
1. **Does a missing directory make `f_7002682cdc` return all-ones?** Its 39-line body calls `f_7002685618`, `f_700268549c`, `f_700268570c` and `f_7002682500`. The return value comes from one of those and isn't decoded.
2. **How `f_70009e9880` turns the previous task's status 2 + `+0xe0` payload into its own outcome.** That happens inside `f_700167de7c` / `f_700144631c`, which I haven't decoded for this field.
3. **The previous-task identity** (captured handle) is still a strong inference.
4. **Whether a failure reaches `f_7002adb604` / the ErrorViewer.** No path found.

Swallow, retry and propagate therefore all remain open. No link to matchmaking was found.

### Next static step
Decode `f_700268570c` / `f_700268549c` to see when the reader returns all-ones (directory open vs. enumeration vs. file errors). Then decode `f_700167de7c`'s read of the previous task's `+0x48` / `+0xe0`, to see whether RecoverThen consumes status 2 and completes with status 1 (recover) or re-raises it.

## Update 2026-12-04 (latest): the reader's `-1` is not a missing-directory result

Re-verified `lasgame.so` `b448d2f7d0b71942`, build `709BFD66`. Static only.

### Facts

**`f_7002682cdc`** (39 lines; called by coroutine state 0 at `0x70026827e0`):
- Its return value is exactly `f_700268549c`'s return (`xr_19 = x0` after `0x7002682d3c`, returned unchanged).
- `f_700268570c` (handle release) and `f_7002682500` don't change it.

**`f_700268549c`** returns:
- **`0xffffffffffffffff`** (`L_7002685544`) **only** when:
  - (a) `[arg0+0x28] == 0`, or
  - (b) `f_7002685560(...)` returns 0;
- **otherwise `[obj+0x8]`** of the object `f_7002685560` returned.

On the success path it also calls `f_70026855e8`, `f_7002685618`, `f_70026856a8`.

**`f_7002685560`** returns 0 only when **`[[x0+0x20]+0x28] > 9`**: a count compared with 9, i.e. 10 or more entries already queued. Otherwise it registers a new entry (`f_70026858e0`, `f_70026852ac`, `f_70026853e8`) and returns non-zero.
- **None of these functions opens, enumerates or reads a delivery-cache directory**, and none calls into the BCAT storage/directory service.

### Consequence (fact from the control flow above)
- The coroutine's `-1` → state 3 → **task status 2** path means "the request couldn't be queued": no request target (`[+0x28] == 0`), or the queue is full (≥10).
- **A missing `stadium/` or `encountOutbreak/` directory does not produce `-1` at this point.**
- The earlier inference "status 2 = reader error" is narrowed: status 2 is set on this enqueue failure. Whether the asynchronous completion can also lead to state 3 isn't shown.

### Inference
- `f_7002682cdc` returns a **request ID**, and the actual directory read happens asynchronously.
- Its outcome reaches the coroutine later: state 1 waits, then state 2 sets **task status 1** with the value at `co+0x80`, or state 4 sets **status 3**.
- So a missing directory would most likely complete the request with status 1, carrying an error/empty value in `co+0x80`, or end at status 3. Not proven.

### Unknowns
- Which code services the queued request, and what it writes to `co+0x80` / `co+0xa0`, or which state it chooses, when the directory doesn't exist.
- `f_700167de7c` / `f_700144631c` (how RecoverThen reads the previous task's status and payload) are still not decoded for this purpose.
- Previous-task identity: still a strong inference.
- No path to `f_7002adb604`, the ErrorViewer or matchmaking was found.

### Next static step
Find the consumer of the queue that `f_70026852ac` / `f_70026853e8` fill (the object at `[x0+0x20]`), follow it to the `DeliveryCacheDirectory` open, and trace its failure result back to `co+0x80` / `+0xa0` and the coroutine state it sets.

## Update 2026-12-04 (latest): the missing-directory path, resolved to task status 2 with the result code

Re-verified `lasgame.so` `b448d2f7d0b71942`, build `709BFD66`. Static only.

### Facts

**The queue consumer** (from the earlier entry in this file, "The cache reader"):
- `f_7002687114` is the only `MountDeliveryCacheStorage` caller; it retries on `0x67a`.
- It runs mode-1 reads through `f_700268696c` → `f_7002686af0`, which does `DeliveryCacheDirectory::Open(name)` and returns any failure. An empty directory gives `0x47a`.
- **A non-zero result goes to the requester's callback at vtable +8; success goes to +0.**

**The requester callback object is the reader coroutine itself:**
- `f_70026826a8` (state 0) calls `f_7002682b9c(sp+0x10, co)` (return `0x70026827cc`) and passes `sp+0x10` as `x2` to `f_7002682cdc`.
- `f_7002682b9c` stores **`co+0x50`** in the callback handle's `+0x10` (`x8 = xr_20 + 0x50`, `ST64(xr_19+0x10)`), plus a reference to `co` and `+0x18 = 0`.

**Vtable of the sub-object at `co+0x50`:** the coroutine class's destructor `f_70026820e8` writes `[co] = 0x70044df3a0`, `[co+0x20] = +0x98`, `[co+0x28] = +0xe8`, **`[co+0x50] = 0x70044df4e0`**. From relocations:

| Slot | Target | Body |
|---|---|---|
| +0x00 | `f_7002ada8ac` | `x0 -= 0x50`; tail-call `f_7002683480(co)` (success) |
| **+0x08** | **`f_7002ada8c8`** | `[co+0x58] = 3` (coroutine state); `[co+0xa0] = u32 [x2]` (**the result code**) |
| +0x10 | `f_7002ada8e8` | `[co+0x58] = 4` |

**Result:** a **failed `DeliveryCacheDirectory::Open` (missing `stadium/` / `encountOutbreak/`), or an empty directory (`0x47a`), goes to the error slot +8.**
- It sets coroutine **state 3** with the **result code at `co+0xa0`**.
- On the next run, state 3 (`0x7002682814`) calls `f_7001d8152c` with a payload built by `f_7002682dc4(co+0xa0)`. That sets the **task status `+0x48 = 2`**, payload at task `+0xe0`.
- So status 2 covers both the enqueue failure (`-1`) and the read failure (result code); in the second case the payload carries the code.
- *(Base caveat:* `f_7001d8152c`'s `x0` is `[[co+0x78]…+0x40]`-style task storage. That it's an `f_70014d1e9c` task is still inferred from the matching `+0x48` / `+0xd0` / `+0xe0` field use, not proven.)*

**RecoverThen helpers:**
- `f_700167de7c` and `f_700144631c` **never read `+0x48` or `+0xe0`**. Their only compares are reference-count decrements (`subs32 …, #1`).
- So **`f_70009e9880` doesn't receive the previous task's status through them.** The status-2 consumer is elsewhere, most likely in the task executor that decides whether and how to invoke the continuation (the `+0x50` callable). That's unresolved.

### Inferences
- The `+0x08` and `+0x10` slots are the error and cancel callbacks, by the earlier reader trace (non-zero result → +8). The "cancel" reading of state 4 / status 3 is inferred.

### Unknowns, i.e. the exact missing link
- **Which code reads a task's `+0x48 == 2` / `+0xe0` payload and invokes or skips the continuation callable at `+0x50`.** Candidates are the task vtable slots not yet decoded: `+0x10` `f_7001d7da14`, `+0x80` `f_70009e37d0`, `+0x88` `f_70014d209c`.
- So recover, retry or propagate is **still unresolved** for status 2.
- The previous-task identity remains an inference.
- No link to `f_7002adb604`, the ErrorViewer or matchmaking was found.

### Next static step
Find the reads of task `+0x48` (an `LD32` with offset `0x48` on an object of the `0x7004452090` class) in `f_70009e37d0`, `f_7001d7da14`, `f_70014d209c` and their callees, and the read of `+0xe0`. That's where status 2 is turned into running RecoverThen's callable, or skipping or re-raising it.

## Update 2026-12-04 (latest): how status 2 is consumed; the scheduler and RecoverThen don't branch on it

Re-verified `lasgame.so` `b448d2f7d0b71942`, build `709BFD66`. Static only. (The user's brief arrived truncated after "Do"; the standing rules were applied: no package-backed sync without authorization.)

### Facts

**`f_7001d8152c` (writes status 2), full body:**
- If `[task+0x48] != 0`, return unchanged: **only the first completion is recorded**.
- Otherwise:
  1. `+0xd0 = 0`;
  2. `f_7001d81578(task+0xe0, payload)` stores the payload (it dispatches through the payload's own copy vtable at `0x7001d815f4/1608/1624`);
  3. `+0x48 = 2`;
  4. **tail-calls `f_7001d80f78(task)`**.
- `f_7001d80f78` (194 lines) is a completion/wake routine: it calls `f_7001d80824`, `f_7001d81230`, `f_7001d79c5c`/`9dbc`/`9e4c`/`9f5c`, `f_7001d812a0`, `f_7001d7f6b0`, `f_7001d7a01c`.
- It **doesn't read `+0x130`, `+0x140` or `+0x48`** and doesn't call `f_7002adb604`.

**Scheduler `f_70014d209c` (task vtable +0x88):**
- Its only `+0x48` read is at entry, on **its own task** (`x0`): if non-zero → `L_70014d2428` (no run).
- It then requires `[task+0x50]` (the stored callable) to be non-null, and reads **`+0x4c`**:
  - `0` → path at `0x70014d20ec`;
  - `1` → path at `0x70014d21cc`;
  - anything else → `L_70014d2428`.
- Both paths obtain a handle via `f_70014d2dfc(…, [task+8])` and call **`f_70013740ac(task+0x50, handle)`** (return `0x70014d2164`), i.e. they hand the stored callable over for invocation.
- In the portion read, there's **no read of another (previous) task's `+0x48` or `+0xe0`**.

**RecoverThen `f_70009e9880`:**
- **Zero references to `+0xe0`.** No 32-bit `+0x48` load, no `+0x4c`.
- It registers further work on the captured task's `+0x130` list through `f_700144631c` (unless that task's `+0x140` is set).

**No status-2 comparisons in the task-machinery files:** compares of a loaded `+0x48` against 2 exist in the binary (`main_037`, `main_069`, `main_081`, `main_1068`, `main_1191`, `main_1258`, `main_1358`, `main_1364`, `main_1365`), but **none in `main_258` / `main_590` / `main_731`**. None is linked to this class.

### Inferences
- At the scheduler and RecoverThen layers, the stored continuation is dispatched **without checking the previous task's status**. Status 2 doesn't by itself skip or retry the continuation.
- The payload at `+0xe0` must be read by whatever *consumes the result* of the chain (a later stage, or the job's awaiter), possibly through a jump-table switch rather than a literal compare with 2. Not found.

### Unknowns (exact)
- **Who reads `task+0xe0` / switches on `+0x48` for this class.** The search for literal `== 2` compares misses jump-table switches and accesses through computed offsets.
- **The callable `RecoverThen` creates via `f_70014d1ba8`** (return `0x70009e9aa8`): its descriptor's invoker isn't decoded. That's where any "recover" behaviour would live.
- Previous-task identity: still inferred. The object `f_7001d8152c` writes is still inferred to be an `f_70014d1e9c` task (shared field protocol plus tail-call to the class's completion routine), not proven by a constructor link.
- Enqueue failure vs. open/read failure: both reach `f_7001d8152c`. Only the payload source distinguishes them (`co+0xa0` result code vs. the enqueue path's unset `+0xa0`).
- **No path to `f_7002adb604`, the ErrorViewer or matchmaking** was found.

### Next static step
Decode the descriptor `f_70009e9880` passes to `f_70014d1ba8` at `0x70009e9aa8` (its `[sp+…]` invoker/manager words, as was done for "Recover Stadium"). Then search that invoker for `+0xe0` / `+0x48` reads. That's the remaining place where a status-2 predecessor would be inspected.

## Update 2026-12-04 (latest): the callable RecoverThen creates at `0x70009e9aa8`

Re-verified `lasgame.so` `b448d2f7d0b71942`, build `709BFD66`. Static only.

### Facts

**Descriptor passed to `f_70014d1ba8`** (`x2 = sp+0x40`, set up at `L_70009e9a5c`):

| Word | Value |
|---|---|
| +0x00 (invoker) | **`f_70009eb4dc`** |
| +0x08 | `f_70009ec040` |
| +0x10 (copy) | `f_70009ed618` |
| +0x18 (destroy) | `f_70009ed784` |

Captured words (moved by the copy helper into the new task's `+0x70`):
- `sp+0x60` = `xr_21`;
- `sp+0x68` = `xr_19` (the **incoming handle** `f_70009e9880` took from `[x1]` at entry);
- `sp+0x70` = `xr_26`;
- `sp+0x78` = `xr_25`;
- `sp+0x80` = `0xb`;
- `sp+0x88` = 0.

(`xr_25` was set to `0x7003b7e351` "RecoverThen" at entry, so `{0x7003b7e351, 0xb}` is a string view: the label.)

**`f_70009eb4dc`** (809 lines):
- **No 32-bit read of `+0x48`, no `+0x4c`, no `+0xe0`** on any object. Its two `0x48` hits are `sp+0x48` locals.
- Indirect calls: 15 through slot `+0x0` (callable invocations), 2 through `+0x18`, 1 through `+0x50`, 1 through `+0xe8` (at `0x70009ec020`).
- Direct callees: `f_7001649d60` (×2), **`f_7001649fb8`** (return `0x70009ebb6c`), `f_70009ec120`, allocators and asserts.

**`f_7001649fb8(task, item)`** is the only status reader on this path:
1. Appends `item` to a container held in the task at `+0xf0..+0x100` (allocator at `+0x108`, cap at `+0x110`; growth via `[[+0x108]+0x10]`, `f_700164a240`, `f_700164aea4`).
2. **Reads `[task+0x48]`** and computes `status - 1`:
   - if **`≤ 2`, i.e. status ∈ {1, 2, 3}**, it tail-calls the immediate-fire path (`L_700164a0bc`);
   - **status 0** → return. The item stays queued until completion.
- **Statuses 1, 2 and 3 take the same branch.** This code doesn't tell a failure apart from a success.

**Correction / caveat on the earlier "payload at `+0xe0`" claim:**
- The constructor `f_70014d1e9c` initialises `+0xe0` and `+0x100` from the allocator (`[obj+8]`), with `+0x110 = 0x1fffffffffffffff`.
- `f_7001649fb8` uses `+0xf0..+0x110` as a growable container.
- So **`+0xe0` is the start of an allocator-backed container, not necessarily a plain payload field**.
- `f_7001d8152c`'s `f_7001d81578(task+0xe0, payload)` stores or installs the payload *through* that structure. Its exact layout is unverified.

### Inferences
- RecoverThen's created continuation **registers on a task and fires once it's complete, whether the status is 1, 2 or 3**.
- Any difference between success and failure must happen inside the **callable invoked through slot `+0x0`** (the user-supplied recover/then function) or the `+0xe8` virtual call. Those targets come from captured runtime data and aren't static.
- That fits a "then/recover" combinator that always runs its next step and lets the callable inspect the result. But **whether it swallows, retries or re-raises a directory failure isn't shown**.

### Unknowns (exact)
- The dynamic targets of the slot-`+0x0` invocations in `f_70009eb4dc`. They come from the captured callable words (`sp+0x60..`) and ultimately from the Stadium/EncountOutbreak descriptors built in `f_7001d76e6c`. Those descriptors' *own* invoker for the recover function wasn't separately isolated.
- **The identity of the task passed to `f_7001649fb8`** (`x0 = [[xr_20]]` from the capture) relative to the reader task: still unproven.
- The `+0xe8` receiver at `0x70009ec020`.
- No link to `f_7002adb604`, the ErrorViewer or matchmaking.

### Conclusion for this step
- Static analysis reaches the point where the outcome depends on **type-erased callables chosen at runtime**. The scheduler, RecoverThen and its continuation treat all completed statuses alike.
- Resolving recover vs. propagate needs the concrete callable identity (the captured invoker words) for the Stadium chain. That can be found statically only by fully decoding `f_7001d76e6c`'s "Recover Stadium" closure contents (`[x29-112]` handle and its own callable), or observed at runtime.
- The runtime route needs package-backed sync (not authorized).

---

## 2026-12-04 (latest) — SuperWonders NPLN patch decode vs. Violet 4.0.0

Scope: bounded, read-only comparison of SuperWonders' three `tools/gamebuild.py` instruction
replacements against Violet 4.0.0. No fetch, no build, no runtime. SuperWonders sources are NOT
checked out locally (only referenced in prior transcript logs), so SuperWonders function/CFG
context was not read; only the instruction bytes supplied in the brief were decoded.

### FACTS — instruction decode (little-endian words)
- Site 1, NSO off 11545508: `C10D0054` = `0x54000DC1` = **B.NE #+0x1B8** → `1F2003D5` = **NOP**.
  Removes a conditional branch; execution falls through unconditionally.
- Site 2, NSO off 11545788: `00040035` = `0x35000400` = **CBNZ W0, #+0x80** → `1F2003D5` = **NOP**.
  Removes a "branch if W0 != 0" test; a nonzero W0 (typically an error/result code) is ignored,
  fall-through taken as if W0 == 0.
- Site 3, NSO off 11548200: `AAE24039` = `0x3940E2AA` = **LDRB W10, [X21, #56]** → `2A008052`
  = `0x5280002A` = **MOVZ W10, #1**. Replaces loading a byte field at [X21+0x38] with a hard W10 = 1.
- Shape (INFERENCE): all three force a "proceed / success" outcome — skip a check, ignore a
  nonzero result, force a status byte to 1. Consistent with neutralizing a gate. Whether the three
  form one guard sequence or independent checks is UNKNOWN without the SuperWonders disassembly.

### FACTS — build-ID targeting
- SuperWonders patch match condition: NSO build ID == `FF773E90972D544EB79406EAA65396D53C43EFB9`.
- Violet 4.0.0 NSO (`exefs/main`, NSO0) build ID = `709BFD6611529864 0155FCC4979DBA15 1C7CC79A`
  (matches `lasgame.so.id` = `65ac11c64c56a0bb-709BFD6611529864`).
- These differ entirely. The patch's own guard would never match Violet's binary; its NSO offsets
  and original-instruction bytes do not map into Violet 4.0.0. So the patch does not apply to
  Violet, and no address/byte/offset transfers.

### Violet comparison (evidence-based)
- No Violet code examined this session demonstrates that a single flag-byte / single conditional
  branch gates matchmaking. The traced Violet online-menu path routes a missing-directory failure
  (`DeliveryCacheDirectory::Open`) into task status 2, consumed by a then/recover continuation
  (`RecoverThen` → `f_70009eb4dc` → `f_7001649fb8`) that treats statuses 1/2/3 alike; the
  recover-vs-propagate decision lies behind runtime type-erased callables (see prior entries).
- Therefore there is NO evidence that a SuperWonders-style 3-instruction patch has an analogous
  single-site effect in Violet. A SuperWonders-shaped guard was not located in Violet, and the
  NPLN label on the SuperWonders patch is not evidence of a Violet dependency.

### UNKNOWNS
- SuperWonders function identity / control-flow purpose of each site (needs the repo; not local).
- The exact NSO→text offset adjustment in `tools/gamebuild.py` (needs the script). Immaterial to the
  decode; relevant only to locating the sites in a build, which does not apply to Violet given the
  build-ID mismatch.
- Which game/version build ID `FF773E90…` corresponds to (not Violet 4.0.0).

### Conclusion
The three patches are fully decoded and all force a proceed/success outcome, but they are gated on a
build ID that is not Violet 4.0.0, so nothing transfers to Violet, and no comparable single-site
Violet guard is supported by evidence. Reading SuperWonders' function context and any byte-accurate
comparison would require fetching the GitHub repo — not done; the standing "no HTTP request /
download without separate approval" constraint applies.

---

## 2026-12-04 (latest) — Stadium reader → BcatLoad Stadium task link (proven) and Parse forwarding

Static only. `lasgame.so` sha256 prefix `b448d2f7d0b71942`, NSO build `709BFD6611529864` (re-verified).
Supersedes the earlier "reader-to-task identity unproven" caveat for the Stadium chain.

### FACTS — task/handle mechanics
- Task creator used by BcatLoad: `f_7001d7a920 → f_7001d7e6f8 → f_7001d7ea68` (alloc 0x150) → ctor `f_7001d7ef70`
  (`+0x48 = 0`, vtable page `0x7004452000`, descriptor → `+0x50`, captures → `+0x70`); run by `f_7001d7e738`.
- Scheduler handle: `f_70014d209c(T)` stores T at `sp+0x40`, `f_70014d2dfc(dst, alloc, &T)` allocates 0x50 bytes,
  ctor `f_70014d3048` stores **`[H+0x40] = T`**; the task callable is invoked with `x1 = &H`.
- Three-handler object (0x1d0, built by `f_7001d80b9c(obj, alloc, d1, d2, d3)`): d1 → `+0x50`/caps `+0x70`,
  d2 → `+0xd0`/`+0xf0`, d3 → `+0x150`/`+0x170`. Fired by `f_7001d81230(task, &item)` on the completed task's `+0x48`:
  status 1 → `+0x50` (arg `task+0xd8`), **status 2 → `+0xd0` (arg `task+0xe0`)**, status 3 / `+0x140` → `+0x150`.

### FACTS — the chain (BcatLoad Stadium)
1. `f_7001d78e6c` builds the reader (`f_7001d7a65c → f_7001d7e5b8 → f_7001d7e9fc`, vtable `0x70044df3a0`), copies its
   handle to `sp+0x48`, builds descriptor `{f_7001d80158, f_7001d80468, f_7001d82c4c, f_7001d82d54}` (`f_7001d7a7e0`,
   reader handle at captures `+0x28`) and creates **T_load** with it (`f_7001d7a920`, out = caller's `x8`, i.e. the
   "BcatLoad Stadium" handle at `f_7001d76e6c` `sp+0x118`).
   The indirect calls at `0x7001d78fb4` (label object vt+0x18, ref-add) and `0x7001d7900c` (temporary descriptor
   destroy) are housekeeping, not the link.
2. T_load runs `f_7001d80158 → f_7001d8018c(caps, &H)`; `f_7001d80510` builds handler object **O** with
   d1 `{f_7001d80df4→f_7001d80e28 (status 1)}`, d2 `{f_7001d813c4→f_7001d8152c (status 2)}`,
   d3 `{f_7001d816dc→f_7001d816f0 (status 3)}`, each targeting `[[cap]+0x40]` where cap = copies of H
   (`f_7001d7ed84`), so **O writes into T_load**.
3. `f_7001d8018c` packs {reader handle, O, H} and registers the continuation on its predecessor task (`caps+0`) via
   `f_7001649fb8` at `0x7001d802f4`. Continuation invoker `f_7001d81d54 → f_7001d81d58` creates **T2**
   (`f_7001d7a920`, descriptor `f_7001d82190` = `{f_7001d822e8, …}` capturing the reader handle) and registers O on
   T2 via `f_7001d82250` at `0x7001d81eec`.
4. T2 runs `f_7001d822e8 → f_7001d8231c`: `obj->vtable[+0x68](obj, &H2)` at `0x7001d82354`; relocation
   `0x70044df408` (= `0x70044df3a0 + 0x68`) → **`f_70026826a8`** (reader). Resume arg x1 = &H2, `[H2+0x40] = T2`.
5. Reader failure (state 3): `x20 = [x21] = H2`, `f_7002682dc4(sp, co+0xa0)`, then
   **`f_7001d8152c([H2+0x40] = T2, err)` at `0x7002682838` → T2 status 2**, payload at `T2+0xe0`.
6. T2 completion fires O via `f_7001d81230`: status 2 → `f_7001d813c4(…, T2+0xe0)` → `f_70018db778` (copy) →
   **`f_7001d8152c(T_load, err)` → T_load status 2.**
=> A directory-open failure in the Stadium reader completes **the BcatLoad Stadium task** with status 2 and the
   reader's result code as payload.

### FACTS — Parse Stadium
- Parse's handler object (`f_7001d90ec8 → f_7001d80b9c`): d1 `f_7001d919a4`, d2 **`f_7001d91f30`**, d3
  `f_7001d92098 → f_7001d83db8` (status 3). Registered on T_load (Parse capture[0]) by `f_7001d82250`.
- Status 2 on T_load → `f_7001d91f30`: `f_70018db778(tmp, T_load+0xe0)`, then `f_700183d1ec([[cap]+0x40], &tmp)`:
  if target `+0x48 == 0`, clear `+0xd0`, `f_7001d81578(+0xe0, err)`, **`+0x48 = 2`**, notify `f_700164a3b8`.
  Parse's handle copies come from its invoker's x1 (same scheduler pattern, `0x7001d90818..0x7001d90890`).
=> On a load error, Parse forwards **status 2 with the same error payload** to the Parse Stadium task; the
   status-1 handler (where parsing would happen) is not taken.

### INFERENCES
- K-closure field offsets (+8 reader handle, +0x10 O, +0x18 H) are taken from `f_7001d8018c`'s struct at `sp+0x10`
  and match their use in `f_7001d81d58`; the copy through `f_7001d808e4/f_7001d809a8` was not traced instruction by
  instruction.
- `f_70018db778` copies the error object (93 lines, not decoded); no evidence it changes the code.
- The weak-self reading of `f_7000b43ef0`/`f_7001d79c5c` (Parse ← T_load, Recover ← Parse) remains an interpretation;
  the pointer flow from the task objects is proven.

### UNKNOWNS
- What `RecoverThen` (`f_70009e9880`, "Recover Stadium") does with a Parse task in status 2: still behind the slot +0
  calls in `f_70009eb4dc`. Not resolved here.
- If BcatLoad Stadium's predecessor (`f_7001d76e6c` `sp+0x110`, the "Recover Raid" output) fails, the continuation's
  error closure `f_7001d82924 → f_7001d8152c` appears to fail T_load without starting the reader (not fully traced).
- No dependency of later online work or matchmaking on this result has been shown.

---

## 2026-12-04 (latest) — "Recover Stadium" on a failed Parse Stadium (status 2)

Static only. `lasgame.so` `b448d2f7d0b71942`, build `709BFD6611529864` (re-verified).

### FACTS — closure and continuation
- `0x7001d77158`: T_rec ("Recover Stadium", out `f_7001d76e6c` `sp+0x128`) with descriptor
  `{f_70009e9880, f_70009eb464, f_70009f6630, f_70009f6708}`; captures `[x29-0x70]` (Parse-derived handle),
  `[x29-0x68]` (owner). `f_70009eb464` only releases capture[0].
- `f_70009e9880` runs as T_rec's callable (`x1 = &H_rec`, `[H_rec+0x40] = T_rec` by the scheduler mechanism). At
  `0x70009e9aa8` it creates **T_cont** (out `sp+0`) with descriptor `{f_70009eb4dc, f_70009ec040, f_70009ed618,
  f_70009ed784}`; captures `sp+0x60` = handle locked from capture[0]+0x30 (Parse task, weak-self = inference),
  `sp+0x68` = H_rec, label "RecoverThen". It then stores a reference in `T_cont+0x130` (`f_700167de7c` /
  `f_700144631c`), the slot the cancel path `f_70009e379c` uses.
- T_cont runs `f_70009eb4dc(caps, &H_cont)` (`xr_19 = [x1] = H_cont`). It allocates a 0x1d0 handler object (vtable
  `0x70044527e0`) and builds it with `f_7001649d60`, whose layout was checked directly: x2 → `+0x50`/`+0x70`,
  x3 → `+0xd0`/`+0xf0`, x4 → `+0x150`/`+0x170`. It registers it on caps[0] (the Parse task) via `f_7001649fb8` at
  `0x70009ebb6c`.
- Normal path (H_cont non-null, build at `0x70009ebac4`): x2 status-1 `{f_70009ec8f0, f_70009ecf3c, f_70009ecf40,
  f_70009ed100}` (its captures include a copy of H_rec, `xr_20+8`); **x3 status-2 `{f_70009ed20c, f_70009ed374,
  f_70009ed3ec, f_70009ed4ac}`, capture = H_cont (`xr_25+0x20 = xr_19`)**; x4 status-3. The null-H build at
  `0x70009eb6ac` uses status-2 `f_70009ec4e4`, which has the same body.
- Firing: on completion `f_700164a3b8 → f_700164ab14` builds a callable whose invoker comes from slot `0x70046da970`,
  which relocates to **`f_70009e47d4`**: status 1 → `+0x50` (`task+0xd8`), **status 2 → `+0xd0` (`task+0xe0`)**,
  status 3 / `+0x140` → `+0x150`.
- `f_70009ed20c` (and `f_70009ec4e4`): `f_70018db778(tmp, err)` → **`f_700183d1ec([H_cont+0x40] = T_cont, &tmp)`**
  (if T_cont is pending: store the error, `+0x48 = 2`, notify), then save/restore the TLS error context
  (`tpidr+0x30`).
=> Parse Stadium status 2 → **T_cont status 2 with the same error**. It is not converted to success, not retried and
   no other loader is started. Within RecoverThen it is **propagated**.

### FACTS — graph consumer
- `f_7001d76e6c` loads `[sp+0x128]` (T_rec) into `x0` for `f_7001d78e6c` "BcatLoad EncountOutbreak"
  (`0x7001d77218`), so T_rec is the EncountOutbreak load's predecessor. Its follow-up step is registered on that
  task (`f_7001649fb8` at `0x7001d802f4`, as in the Stadium chain).

### UNKNOWNS (the boundary)
- **How T_rec itself completes on this path.** H_rec appears only in the status-1 descriptor's captures. No static
  call path from `f_70009ec8f0` (status 1) reaches any known status writer (`f_7001d80e28`, `f_7001d8152c`,
  `f_700183d1ec`, `f_7001d816f0`, `f_7001d83db8`); it ends in indirect calls. From `f_70009e9880` the only static
  paths to a writer are status 2 (`f_70009ec4e4 → f_700183d1ec`) and status 3 (`f_70009ec794 → f_7001d83db8`),
  both aimed at H_cont. The scheduler (`f_70014d209c`) does not write `+0x48`. So whether T_rec ends with
  status 2, ends some other way, or stays pending — and therefore whether EncountOutbreak/LoadFailure ever run —
  is not statically established.
- The `T_cont+0x130` link points to an object derived from the closure's capture via `f_7000b43ef0`; its exact
  identity was not proven.
- No dependency of matchmaking or later online work on this result is demonstrated.
