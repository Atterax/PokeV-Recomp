# Nextendo BAAS authentication blocker for Scarlet/Violet

## Result

This milestone is blocker-only. PokeV-Recomp must not build or return a game
`id_token` until the Scarlet/Violet BAAS wrapper contract is verified. The
launcher OAuth session is valid account/API authentication, but it is not the
credential consumed by the game. The current runtime therefore continues to
fail closed with `ACC_ERR_NO_TOKEN` and now logs the missing prerequisites when
network tracing is enabled.

## Confirmed evidence

- The official [Nextendo developer guide](https://wiki.nextendo.network/developers)
  documents OAuth PKCE, then `GET /api/nex-token` with the OAuth access token.
  It says the game token is distinct from the OAuth token and must be placed
  in the `nnex` claim of a BAAS `id_token`; the game server checks signature,
  expiry, and PID.
- The official [Ryujinx-Nextendo README](https://github.com/NextendoNetwork/Ryujinx-Nextendo/blob/main/README.md)
  says the emulator signs BAAS `id_token`s locally using an RSA key supplied
  at runtime. It documents a throwaway-key fallback. This describes that
  emulator's implementation; it does not establish that Scarlet/Violet accepts
  the same key source, header, claims, or fallback.
- The official [Nextendo `baas-jwks` README](https://github.com/NextendoNetwork/baas-jwks)
  says some titles fetch a JWK set using the token's `jku` URL and verify an
  RS256 signature. “Some titles” does not identify Scarlet/Violet or define
  its complete token contract.
- In PokeV, `runtime/services/nextendo_auth.c` obtains the OAuth account,
  `nex_token`, and network configuration in the launcher process. No verified
  code transfers that session into `acc:u0` or constructs the game's BAAS
  token. `runtime/services/nextendo_id_token.c` deliberately returns
  `NEXTENDO_ID_TOKEN_UNAVAILABLE_TRUST_CONFIG` rather than producing a token.
- The supplied runtime log shows `nifm`, `bsd` registration/monitoring, and
  `ssl` initialization, followed by `acc:IManagerForApplication::EnsureIdTokenCacheAsync`
  returning `0xca7c` (`ACC_ERR_NO_TOKEN`) and the ErrorViewer applet flow.
  There are no socket, DNS, or NPLN connection entries after that point. The
  run does not demonstrate server reachability or multiplayer compatibility.
- `runtime/services/acc.c` has a local placeholder UID and previously returned
  a hard-coded account ID in online mode. A Nextendo PID is not proven to be a
  Switch account UID. The online `GetAccountId` path now returns
  `ACC_ERR_NO_TOKEN` instead of presenting that fabricated value as an
  authenticated account ID. Offline local-account behavior is unchanged.

## Unknowns that block token generation

The public material reviewed here does not establish for Scarlet/Violet 4.0.0:

1. The complete BAAS `id_token` header and claim set, including issuer,
   audience, subject, account/device claims, and any title-specific fields.
2. The accepted signing algorithm/key relationship and how the game obtains
   or trusts the corresponding public key/JWK for this title.
3. Whether the title requires a Nintendo Switch UID, and how a Nextendo PID
   is safely associated with that UID. These identifiers must not be assumed
   interchangeable.
4. Whether the account/game-token service accepts the token produced by the
   documented emulator flow for Scarlet/Violet specifically.

Do not treat the emulator's throwaway-key option as proof that a random key is
accepted by Scarlet/Violet. Do not return a successful `acc` result when token
creation is unavailable.

## Minimal next experiment

Ask a Nextendo developer/administrator for the Scarlet/Violet BAAS client
contract, specifically the exact wrapper header/claims, signing algorithm and
key/JWK discovery rules, and account-ID mapping expected by game version
4.0.0. If that contract is not published, request a controlled comparison
using an authorized supported client and the same game version: have the
maintainer confirm the accepted token structure and whether the backend accepts
the resulting NEX login. Do not collect or share OAuth codes, access/refresh
tokens, `nex_token`s, signed JWTs, private keys, or game payloads. A yes/no
server-side acceptance result plus a sanitized claim-name/schema description
is sufficient to decide whether an independent PokeV implementation is
possible.

Once that evidence exists, the next implementation can pass the real PID and
server-issued `nex_token` from the in-memory launcher session into the runtime,
construct only the documented BAAS token, and wire it to `acc` without storing
credentials on disk. Until then, the runtime returns the existing no-token
error and does not attempt DNS, sockets, or NPLN matchmaking.

## Source audit, 2026-12-03

Sources were cloned read-only into a scratch directory; nothing was copied into PokeV.

| Source | State | License |
|---|---|---|
| `NextendoNetwork/pokemon-scarlet-violet` | **Not reachable**: `git clone` returns "repository not found" and it is absent from `gh repo list NextendoNetwork`. Private or removed. SV hosts, NPLN/gRPC services, claim checks and README status could not be verified. | unknown |
| `NextendoNetwork/Ryujinx-Nextendo` | **Not reachable** (same). The client patches could not be classified. | unknown |
| `nextendo-account` @61845fa, `nx-dauth` @5ce9901, `sni-router` @ea2976c, `baas-jwks` @fe14146, `nextendo-docs` @d34c759 | Public, read. | PolyForm Shield 1.0.0 (source-available, not MIT-compatible: protocol facts only, no code) |

What the public code establishes (the generic NEX path; SV's NPLN path is still unverified):

- `nex_token` (`/api/nex-token`, OAuth login) is an `nx2.<b64 "pid.username.expiry">.<HMAC-SHA256>` token
  signed with the account server's secret, valid 30 days. Only the server can mint or check it.
- The BAAS `id_token` that carries it is **minted by the client**: Ryujinx's `ManagerServer.GenerateIdToken()`
  signs RS256 with a fixed RSA key (`NEXTENDO_BAAS_SIGNING_KEY`, given to the emulator at runtime). For titles
  that verify locally (Splatoon 2), `baas-jwks` serves the matching public JWK at the token's `jku`, so the key
  must be Nextendo's deployment key, not a random one.
- The client also DNS-redirects Nintendo hostnames (`*.baas.nintendo.com`, `dcert/acert-lp1.ndas...`) to
  Nextendo and trusts Nextendo's CA in its system-ssl layer. `nx-dauth` self-signs the device/application tokens.
- NPLN identity is derived server-side from the PID (`npln_friends.go`: `u-<base32>` user id, BAAS account hex).
  That code serves Splatoon 3 (`npln-s3`); nothing public names Scarlet/Violet.

Diagnosis of `0xca7c`: it is not a protocol failure. `acc.c` `IManagerForApplication` cmd 2 returns
`ACC_ERR_NO_TOKEN` unconditionally when networking is on, because no `id_token` builder exists
(`nextendo_id_token_get` fails closed). No DNS/socket traffic follows because the game stops at the
account step.

Service status for a first handshake: `nifm`, `bsd`, `sfdnsres`, `nsd`, `ssl` (CA, SNI, ALPN `h2`) are
implemented and pass `tools/test_net_services.py` (offline defaults, TCP/UDP loopback, DNS/NSD redirect,
TLS) on Linux. `acc` id-token, `dauth` and any HTTP/2/gRPC/NPLN client logic are absent.

Why nothing more was implemented: the next stage needs a client-minted, client-signed `id_token`. Doing
that requires (1) Nextendo's BAAS signing key, which PokeV does not have and must not invent, (2) the SV
claim set and verification rules, which live in the private repositories, and (3) the user's explicit
decision that client-side minting under Nextendo's design is acceptable (it conflicts with this task's
"never fabricate an id_token/signature" rule as written). Ask Nextendo for: access to the SV server and
Ryujinx-Nextendo sources (or their claim schema), how third-party clients receive the signing key, and
whether SV's NPLN server checks the BAAS signature or only the `nnex` HMAC.

### Follow-up, 2026-12-03 (same day)

- Re-checked: `github.com/NextendoNetwork/pokemon-scarlet-violet`, `.../Ryujinx-Nextendo` and the API URL all
  return HTTP 404 unauthenticated and via `gh`. Their README, client patches and protobufs remain unread; this
  does not show that any flow is absent.
- Launcher credential lifetime: `nextendo_auth.c` keeps access/refresh/`nex_token` in launcher memory only
  (cleared with `nextendo_auth_secure_clear`); `settings_save` stores no token. `nextendo_id_token_set_identity`
  has **no caller**, so the runtime never receives the session.
- Failure handling is complete, not a hang: the `acc` async context signals its event, reports `HasDone=1`
  and `GetResult=0xca7c`; the game then creates the Error applet, whose accessor (`am.c`) reports completion.
  No `play.log` exists on this machine, so a later freeze, if any, has no trace to attribute.
- `tools/test_net_services.c` now also asserts the online path's async completion (event, `HasDone`) and that
  `GetAccountId` / `LoadIdTokenCache` fail with `0xca7c` instead of returning invented values.

## MKWMP v1.5.0 review and session handoff, 2026-12-03

Reference: [anarqz/mkwmp v1.5.0](https://github.com/anarqz/mkwmp/tree/v1.5.0) (commit `ddec7798`), GPL-3.0. Read
for protocol facts only; **no MKWMP code was copied or adapted** (PokeV is MIT).

| Part | MKWMP source | Applies to PokeV? |
|---|---|---|
| Nextendo API contract | `docs/contracts/NEXTENDO_API.md` §1 | Yes: PKCE S256, scopes `identity friends presence game.matchmaking`, `POST /api/oauth/token` (refresh rotates, keep newest), **`POST /api/nex-token`** (Bearer access; 403 = `game.matchmaking` missing; `{nex_token:"nx2…", pid, expires_in}`), `GET /api/developers/network-config` → `{server_host, nat_host, npln, ca_pem}`, `GET /api/online-status` (Bearer nx2). |
| Launcher storage / handoff | `launcher/src/Mkwmp.Core/Net/{NextendoApi,NextendoVault,LocalApi}.cs`, `Launcher.Nextendo.cs`; contract §2, §4 | Pattern only. MKWMP is two processes, so it serves `GET /local/v1/nextendo/session` on loopback behind a 64-hex bearer (constant-time compare) and keeps the refresh token under DPAPI. PokeV's launcher and game are **one process** (`main.c`: `launcher_run` → `boot`), so the handoff is an in-memory call with no endpoint. The renew rules carry over: game token with ≥ 1 h left, refreshed again at each token load. |
| Mod: account token | `native/probe/src/nextendo.{h,c}` (`nextendo_jwt`); contract §5 | **No (Mario Kart World-specific).** It builds `b64url({"alg":"RS256","typ":"JWT"}).b64url(claims).b64url(64 random bytes)`, with MKW's `iss` (`https://e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com`), `aud` `ed9e2f05d286f7b8`, `tv:"1.8.0"`, `exp` = iat + 3 h, and `nnex`. Its comments say "only nnex is trusted" and "the server reads nnex and tv". Those are MKW's title values and MKW's server. Scarlet/Violet's `iss`/`aud`/`tv` and whether SV's NPLN server checks the signature are still unknown, so PokeV builds no token. |
| Mod: account id, DNS, TLS, UDP | `nextendo.c` (`nextendo_account_id`, `nextendo_classify`), `npln.c`, contract §5 | Generic NPLN rules: `nncs2-*.n.n.srv.nintendo.net` → nat_host, other Nintendo domains → server_host, everything else → real DNS, original SNI kept, the CA from network-config trusted. Not wired yet: PokeV's `net_redirect_hostname` still uses one configured host. MKW hooks `GetNetworkServiceAccountId`, which is derived from the pid. SV's equivalent is unverified. |

What changed in PokeV: `nextendo_auth.c` now calls `POST /api/nex-token` (falling back to GET only on 404/405)
and stores its `expires_in`. A 403 explains the missing `game.matchmaking` scope. The module refreshes
(refresh_token grant, rotation) and publishes PID/username/game token/expiry to `nextendo_id_token.c` before
each boot when `net_enabled = 1`. The OAuth tokens are never handed over. `acc:u0` renews through it when under
1 h is left, logs only `session none|ready|expired`, and **still returns `0xca7c`**, because no verified SV
id_token can be built. Tests: `tools/test_net_services.py` (store, shape/expiry checks, refresh
success/failure/refusal, async completion, log redaction, offline unchanged).

## Candidate harness (opt-in), 2026-12-03

Baseline trace (real run, values withheld): `publish to runtime: ok` → `acc IManagerForApplication cmd 2` →
`session ready` → `IAsyncContext GetResult 0xca7c` → Error applet (0xe). No `LoadIdTokenCache`, DNS, socket or TLS.

New public evidence (read-only; no code copied):
- `NextendoNetwork/nextendo-nex` @26ca7c9 `authbinding.go`: the server **decodes the JWT payload without verifying the
  signature** and reads `nnex` (and `tv`). This is the NEX side; the SV NPLN server is still private (404).
- `NextendoNetwork/sni-router` @ea2976c: routing is by the **original Nintendo SNI**, passthrough, no TLS termination.
- `nextendo-account` `npln_friends.go`: NPLN identities (BAAS hex id, `u-<base32>`) are derived **server-side** from the PID.
- Scarlet/Violet 4.0.0 `main` (strings): `nn::npln::NsaIdTokenRetriever` calls `EnsureNetworkServiceAccountIdTokenCacheAsync`,
  `LoadNetworkServiceAccountIdTokenCache`, `GetNetworkServiceAccountId`, then `/nn.npln.auth.v1.Auth/IssueToken` (also
  `RefreshToken`, `IssuePrearrangedUserToken`, ...). Hosts are `%s.%s.t.npln.srv.nintendo.net:443` and
  `nncs1-/nncs2-%.n.n.srv.nintendo.net:10025`. Config comes from `_npln:/npln_config.json` and the `npln-tenant-id`
  header. The game bundles gRPC C-core and its own TLS library strings. No `baas.nintendo.com` issuer or `aud` appears.

| # | Hypothesis | Evidence | Confidence | Falsifiable observation | Safe test |
|---|---|---|---|---|---|
| H1 | The game needs only *some* id_token from acc to start NPLN traffic | SV uses the same `NsaIdTokenRetriever` flow as MKW; MKWMP's mod passes this step with a client-made JWT | high | With a candidate, the trace shows `LoadIdTokenCache`, then `sfdnsres`/`bsd`/`ssl` lines instead of the Error applet | either profile, 1 run |
| H2 | Nextendo's NPLN auth trusts `nnex` and ignores the signature | MKWMP comments; nextendo-nex decodes unverified | medium (NEX proof, NPLN assumed) | `IssueToken` returns OK vs. an auth error | `mkwmp-envelope`, 1 run |
| H3 | Only `nnex` (+ `tv`) are read; iss/aud/sub/sn are not needed | nextendo-nex reads nnex/tv only | medium-low | `nnex-tv` gets the same answer as `mkwmp-envelope` | `nnex-tv`, 1 run, only after H2 |
| H4 | `tv` must be the installed version, "4.0.0" | nextendo-nex: "installed title-update version"; the version comes from the build-id table | medium | a version-refused error (MKW: 2321-3072) | covered by H2 |
| H5 | DNS → network-config hosts with the original SNI + network-config CA is enough to reach the NPLN service | MKWMP §5; sni-router | medium | a TLS handshake succeeds with the original name verified against the Nextendo CA | covered by H1/H2 |
| H6 | The game's TLS uses nn::ssl (our `ssl.c`), not its own library over raw sockets | unknown: TLS-library strings in `main` point both ways | unknown | the trace shows `[ssl] ISslService cmd 0/2` vs. only `[bsd]` connect/send | covered by H1 |

Unresolved (marked, not filled): SV's own `iss`/`aud`/`sn`. The `mkwmp-envelope` profile uses MKW's values,
labelled unverified. Not implemented by analogy: nn::ssl built-in certificate serving and matchmaking.
