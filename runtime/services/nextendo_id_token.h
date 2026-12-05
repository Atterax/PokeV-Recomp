#ifndef POKEV_NEXTENDO_ID_TOKEN_H
#define POKEV_NEXTENDO_ID_TOKEN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum NextendoIdTokenResult {
    NEXTENDO_ID_TOKEN_OK = 0,
    NEXTENDO_ID_TOKEN_INVALID_ARGUMENT,
    NEXTENDO_ID_TOKEN_UNAVAILABLE_OPENSSL,
    NEXTENDO_ID_TOKEN_UNAVAILABLE_TRUST_CONFIG,
    NEXTENDO_ID_TOKEN_BUFFER_TOO_SMALL,
    NEXTENDO_ID_TOKEN_NO_SESSION,
    NEXTENDO_ID_TOKEN_EXPIRED
} NextendoIdTokenResult;

/* What the runtime holds for the game (acc:u0). The launcher and the game run in one process (runtime/main.c:
 * launcher_run, then boot), so the handoff is a function call: no local endpoint, file or command line carries
 * the session. */
typedef enum NextendoSessionState {
    NEXTENDO_SESSION_NONE = 0,  // never linked, signed out, offline, or a refresh was refused
    NEXTENDO_SESSION_READY,     // a server-issued game token with time left
    NEXTENDO_SESSION_EXPIRED    // the game token's expiry has passed and no refresh succeeded
} NextendoSessionState;

/* These are values returned by the authenticated Nextendo account flow and
 * the running title. They are never synthesized by this module. */
typedef struct NextendoIdTokenIdentity {
    uint64_t pid;
    const char *account_username;
    const char *device_identity;   // optional (NULL): no verified source exists for it yet
    const char *nex_token;         // POST /api/nex-token's "nx2.<payload>.<mac>", as the server sent it
    uint64_t nex_token_expires_at; // Unix seconds, from that answer's expires_in; required
    const char *title_version;     // optional (NULL)
} NextendoIdTokenIdentity;

/* Replaces the in-memory identity snapshot. PID 0, an empty username, a token not shaped "nx2.<a>.<b>" (printable,
 * no quotes/backslashes/spaces) or an expiry not after `now` are invalid and leave the old snapshot untouched.
 * The input strings are copied; callers may release them after this returns. */
NextendoIdTokenResult nextendo_id_token_set_identity_at(const NextendoIdTokenIdentity *identity, uint64_t now);
NextendoIdTokenResult nextendo_id_token_set_identity(const NextendoIdTokenIdentity *identity);

/* Clears the stored identity and sensitive token bytes. Safe to call repeatedly. */
void nextendo_id_token_clear(void);

/* The state at `now` (Unix seconds). No secret leaves the module. */
NextendoSessionState nextendo_id_token_state(uint64_t now);
uint64_t nextendo_id_token_pid(void);  // 0 without a session
const char *nextendo_session_state_name(NextendoSessionState state);
/* Which check the last refused set_identity failed ("none" after a good one): generic text, no account data. */
const char *nextendo_id_token_last_reject(void);

/* The launcher's refresh (refresh-token grant + a new game token), installed by nextendo_auth.c. Returns 1 when it
 * published a new identity, 0 when it could not (network failure: the old one stays while it has time; refusal or
 * revoked consent: the refresher clears it). NULL (the default, and in tests): no refresh. */
typedef int (*NextendoRefreshFn)(void);
void nextendo_id_token_set_refresher(NextendoRefreshFn fn);

/* The state, after asking the refresher when there is no session or its token has less than `margin` seconds left. */
NextendoSessionState nextendo_id_token_ensure_fresh(uint64_t now, uint64_t margin);

/* Writes no bytes on failure; `required_size` is set to 0 on every failure. NO_SESSION / EXPIRED when there is
 * nothing usable; otherwise still UNAVAILABLE_*: the Scarlet/Violet BAAS id_token contract (header, claims - MKWMP's
 * iss/aud/tv are Mario Kart World's - and whether the signature is checked) is not established, so this module never
 * builds one. See docs/investigations/NEXTENDO_BAAS_AUTH_BLOCKER.md. */
NextendoIdTokenResult nextendo_id_token_get(char *out, size_t out_capacity, size_t *required_size);

/* The experiment harness only (nextendo_experiment.h): the real PID and server-issued game token, when READY at `now`.
 * 1 on success; the caller must clear `nex_out`. */
int nextendo_id_token_copy_session(uint64_t now, uint64_t *pid_out, char *nex_out, size_t nex_cap);

/* Stable, non-secret explanation suitable for diagnostics/UI. */
const char *nextendo_id_token_result_string(NextendoIdTokenResult result);

#ifdef __cplusplus
}
#endif

#endif
