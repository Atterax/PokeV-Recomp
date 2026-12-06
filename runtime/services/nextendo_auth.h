#ifndef POKEV_NEXTENDO_AUTH_H
#define POKEV_NEXTENDO_AUTH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NEXTENDO_AUTH_URL_CAP 4096
#define NEXTENDO_AUTH_USERNAME_CAP 256
#define NEXTENDO_AUTH_TOKEN_CAP 8192
#define NEXTENDO_AUTH_HOST_CAP 256
#define NEXTENDO_AUTH_CA_CAP 32768
#define NEXTENDO_AUTH_NPLN_JSON_CAP 8192

typedef enum NextendoAuthStatus {
    NEXTENDO_AUTH_IDLE = 0,
    NEXTENDO_AUTH_WAITING_CALLBACK,
    NEXTENDO_AUTH_EXCHANGING,
    NEXTENDO_AUTH_FETCHING_PROFILE,
    NEXTENDO_AUTH_READY,
    NEXTENDO_AUTH_CANCELLED,
    NEXTENDO_AUTH_FAILED
} NextendoAuthStatus;

typedef struct NextendoAuthSnapshot {
    NextendoAuthStatus status;
    char error[256]; /* Stable, non-secret diagnostic; contains no user data. */
} NextendoAuthSnapshot;

/* Secrets stay in this process. Treat every member as sensitive and clear the
 * caller's copy with nextendo_auth_secure_clear() when finished. */
typedef struct NextendoAuthSession {
    uint64_t pid;
    char username[NEXTENDO_AUTH_USERNAME_CAP];
    char access_token[NEXTENDO_AUTH_TOKEN_CAP];
    char refresh_token[NEXTENDO_AUTH_TOKEN_CAP];
    char nex_token[NEXTENDO_AUTH_TOKEN_CAP];
    uint64_t access_expires_at; /* Unix seconds. */
    uint64_t nex_expires_at;    /* Unix seconds, from /api/nex-token's expires_in. */
    char server_host[NEXTENDO_AUTH_HOST_CAP];
    char nat_host[NEXTENDO_AUTH_HOST_CAP];
    char ca_pem[NEXTENDO_AUTH_CA_CAP];
    char npln_json[NEXTENDO_AUTH_NPLN_JSON_CAP];
    int config_valid;
} NextendoAuthSession;

/* Starts an authorization-code + PKCE S256 flow. On success, `url_out` holds
 * the URL to open in the user's browser. The module listens only on loopback
 * and accepts one callback, with a 180 second deadline. */
int nextendo_auth_begin(char *url_out, size_t url_capacity);
void nextendo_auth_get_status(NextendoAuthSnapshot *out);
int nextendo_auth_copy_session(NextendoAuthSession *out);
int nextendo_auth_copy_config(NextendoAuthSession *out);
void nextendo_auth_cancel(void);
void nextendo_auth_signout(void);
void nextendo_auth_secure_clear(void *memory, size_t size);

/* Hands the linked session (PID, username, game token and its expiry; never the OAuth tokens) to the runtime's store
 * (nextendo_id_token.h) and installs nextendo_auth_refresh as its refresher. Returns 1 when a session was handed
 * over; 0 clears the store (not linked, or the game token could not be renewed). Same process: no IPC. */
int nextendo_auth_publish_to_runtime(void);

/* Renews the game token when it has under an hour left (POST /api/nex-token, after a refresh_token grant when the
 * access token has expired; the refresh token rotates and the newest is kept) and republishes it. 1 on success.
 * A refusal (invalid_grant, 401/403: revoked consent or missing game.matchmaking) signs the account out of this run
 * and clears the runtime store; a network failure leaves both as they were. */
int nextendo_auth_refresh(void);

/* Installs the refresher only (no network, nothing handed over): acc then pulls the session when it first needs one. */
void nextendo_auth_attach_runtime(void);
/* One line on stderr: the launcher's sign-in status and a generic reason (no PID, name or token). */
void nextendo_auth_log_status(const char *where);

/* Reason why the launcher must block starting the game while Nextendo Online is enabled. */
typedef enum NextendoLaunchBlock {
    NEXTENDO_LAUNCH_ALLOWED = 0,
    NEXTENDO_LAUNCH_AUTH_IN_PROGRESS = 1,     /* OAuth callback, token exchange, or profile fetch running */
    NEXTENDO_LAUNCH_SIGNIN_REQUIRED = 2,      /* idle, cancelled, or failed while Online is ON */
    NEXTENDO_LAUNCH_PROFILE_INCOMPATIBLE = 3, /* READY, but effective profile is not npln-reference (e.g. env=off) */
    NEXTENDO_LAUNCH_CONFIG_INCOMPLETE = 4     /* READY, but session/hosts/CA required for boot are incomplete */
} NextendoLaunchBlock;

/* Pure decision helper (unit-testable without global state). Offline (net_enabled == 0) is always allowed. */
NextendoLaunchBlock nextendo_auth_launch_block_reason(int net_enabled,
                                                      NextendoAuthStatus status,
                                                      int profile_compatible,
                                                      int session_complete);
/* Live launcher gate: evaluates net_is_enabled(), nxe_profile(), auth status, and session/CA completeness. */
NextendoLaunchBlock nextendo_auth_check_launch_gate(void);

#ifdef __cplusplus
}
#endif
#endif
