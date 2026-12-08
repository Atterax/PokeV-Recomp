# Nextendo NPLN integration: implementation plan

## Prior-art review

The required reference repositories were reviewed before feature work.

| Project | Finding relevant to PokeV-Recomp | Reuse and license notes |
|---|---|---|
| [Witch-Time](https://github.com/Zexyen/Witch-Time) | Native recompilation and launcher precedent; no documented Nextendo or online implementation found in the reviewed README. | GPL-3.0; do not copy into the MIT project without a compatibility review. |
| [SavageWindRecomp](https://github.com/Revivedx/SavageWindRecomp) | Native recompilation; its [online-mode issue](https://github.com/Revivedx/SavageWindRecomp/issues/294) is a feature request, not a demonstrated implementation. | MIT for project code; inspect third-party licenses before any reuse. |
| [Super Odyssey PC Recomp](https://github.com/Simon3Sarkis/super-odyssey-pc-recomp) | Its [README](https://github.com/Simon3Sarkis/super-odyssey-pc-recomp/blob/main/README.md) lists Nintendo-server-dependent functions as unavailable. | MIT for project code, excluding Nintendo and third-party materials. |
| [LASRecomp](https://github.com/peiikai/LASRecomp) | Closest architectural precedent for PokeV's native launcher, cross-platform runtime, and HLE service model; no confirmed Nextendo integration found in reviewed docs. | MIT for project code, excluding Nintendo and third-party materials. |

The adjacent [MKWMP Nextendo API contract](https://github.com/anarqz/mkwmp/blob/main/docs/contracts/NEXTENDO_API.md) documents OAuth PKCE, token refresh, game-token retrieval, network configuration, and account-to-game token flow. Its implementation is GPL-3.0-or-later; use the published protocol contract and independently implement PokeV-compatible code. The [Nextendo Scarlet/Violet server](https://github.com/NextendoNetwork/pokemon-scarlet-violet) is an NPLN service using gRPC over HTTP/2 and reports successful two-player Union Circle, Link Trade, Surprise Trade, and Link Battle tests. This is backend evidence, not proof that PokeV's client authentication and transport are already compatible.

The public Lichii client implementation demonstrates additional emulator-side work: SV gamesync routing, NPLN ALPN negotiation, DNS/SNI host tracking, and construction of a BAAS id token carrying the Nextendo game token. Lichii's relevant changes carry GPL-3.0-or-later and GPL-2.0-or-later notices, so this plan does not copy those source files. The mechanism must be reimplemented from protocol behavior and confirmed against Nextendo's supported-client contract.

## Current PokeV state

The checkout contains in-progress native `nifm`, `bsd`, `sfdnsres`, `nsd`, `ssl`, shared socket/TLS support, and a launcher-owned Nextendo OAuth PKCE flow. The flow uses a loopback callback, validates state, exchanges the code over verified HTTPS, fetches profile/game-token/network-config data, and keeps credentials in process memory. The launcher shows account status without displaying tokens. Network use remains opt-in and offline remains the default. These files have not yet been built or exercised against the live Nextendo service in this implementation pass.

`acc:u0` still has only a local placeholder account and deliberately returns `ACC_ERR_NO_TOKEN`; OAuth success does not authenticate the game. `nextendo_id_token` remains fail-closed because Scarlet/Violet's BAAS wrapper claims/signature behavior and the accepted signing key are not validated. The shared redirect rule targets one configured hostname and does not model separate NPLN server and NAT/gamesync routing. TLS ALPN and complete NPLN compatibility still need implementation and review.

## Proposed sequence

1. Build and verify the current launcher-owned OAuth flow against the official service: PKCE, loopback callback, state validation, endpoint schemas, and safe failure/timeout behavior. Keep all credentials in memory for this milestone; do not persist access, refresh, or game tokens.
2. Validate the returned network configuration and CA chain, then add a runtime-only configuration handoff. Preserve TLS verification and keep game networking disabled until the user explicitly opts in.
3. Confirm Scarlet/Violet's BAAS `id_token` wrapper claims, signing algorithm/key, and account identity mapping through an official contract or controlled supported-client observation. Then implement token construction from the actual PID and server-issued Nextendo game token; keep `acc` failing closed until this is proven.
4. Implement title-scoped NPLN routing: preserve original SNI, negotiate the required ALPN, route the gamesync connection as required for SV, and distinguish regular server host from NAT host. Do not globally redirect unrelated traffic.
5. Connect the authenticated runtime identity to the required Switch account services without inventing a Nintendo UID or conflating it with the Nextendo PID. Preserve offline behavior and coherent auth/network error handling.
6. Add integration validation for callback errors, token expiry/refresh requirements, malformed configuration, CA rejection, no token leakage, offline boot, Linux/Windows builds, and macOS where available. Then proceed to a two-user Link Trade validation.

## Boundaries and validation criteria

The first online milestone is authenticated reachability and service discovery; it is not Link Trade completion. Link Trade requires observing the real game IPC sequence, the actual service endpoints, server authentication and matchmaking calls, and successful two-player validation. Union Circle then adds room lifecycle and peer traffic. Do not claim either feature works from OAuth success alone.

Required validation before claiming the first milestone: PKCE success, invalid state rejection, callback timeout, denied/cancelled login, refresh-token rotation and expiry, malformed or missing NPLN config, CA rejection, no token leakage in logs, offline boot with no external traffic, Windows/Linux builds, and macOS compile/runtime review where available. End-to-end game validation requires a save with Poké Portal unlocked and a second authorized Nextendo user.

## Open protocol question

The official [Nextendo developer guide](https://wiki.nextendo.network/developers) confirms PKCE public applications, literal loopback IP `127.0.0.1`, `/api/oauth/authorize`, `/api/oauth/token`, and `game.matchmaking` for `/api/nex-token`. The pasted authorization URL is only a template: its `YOUR_CODE_CHALLENGE` must be generated from a fresh verifier, and the documented authorization path includes `/api`. OAuth access tokens are not game tokens; the server-issued `nex_token` must be placed in the BAAS id token's `nnex` claim. The guide says the game token is signed by the account service and is checked for signature, expiry, and PID. Ryujinx-Nextendo documents a runtime-supplied RSA BAAS signing key with a throwaway-key fallback; Lichii's public code says its NEX flow uses an ephemeral RSA key and identifies different title requirements. These are adjacent client references, not proof of SV NPLN behavior. Do not copy GPL code. Confirm through the documented client contract or a controlled SV login whether the BAAS wrapper signature/key and device claims are checked for this title; meanwhile never claim successful auth without the real account PID and game token.
