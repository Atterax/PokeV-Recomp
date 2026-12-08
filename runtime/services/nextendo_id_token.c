/* The runtime's copy of the authenticated Nextendo session (PID, username, the server-issued game token and its
 * expiry), handed over in-process by the launcher (nextendo_auth_publish_to_runtime) and read by acc:u0. It never
 * invents a PID or token and never builds a BAAS id_token: that contract is unverified for Scarlet/Violet
 * (docs/investigations/NEXTENDO_BAAS_AUTH_BLOCKER.md). Nothing here logs a token.
 */
#include "nextendo_id_token.h"

#include <pthread.h>
#include <string.h>
#include <time.h>

#define USERNAME_CAP 256
#define DEVICE_CAP 256
#define NEX_TOKEN_CAP 8192
#define TITLE_VERSION_CAP 128

typedef struct StoredIdentity {
    uint64_t pid;
    char username[USERNAME_CAP];
    char device_identity[DEVICE_CAP];
    char nex_token[NEX_TOKEN_CAP];
    uint64_t expires_at;
    char title_version[TITLE_VERSION_CAP];
    int present;
} StoredIdentity;

static pthread_mutex_t g_identity_lock = PTHREAD_MUTEX_INITIALIZER;
static StoredIdentity g_identity;
static NextendoRefreshFn g_refresher;
static const char *g_last_reject = "none";  // (generic: which check failed, never the value)

static void secure_clear(void *memory, size_t size) {
    volatile unsigned char *p = (volatile unsigned char *)memory;
    while (size--) *p++ = 0;
}

static int copy_checked(char *dst, size_t capacity, const char *src) {
    size_t length;
    if (!src || !src[0]) return 0;
    length = strlen(src);
    if (length >= capacity) return 0;
    memcpy(dst, src, length + 1);
    return 1;
}

static int copy_optional(char *dst, size_t capacity, const char *src) {
    if (!src) { dst[0] = 0; return 1; }
    return copy_checked(dst, capacity, src);
}

/* "nx2.<a>.<b>" with non-empty base64/base64url parts: what /api/nex-token returns (MKWMP's contract, and the
 * public nextendo-account source: "nx2.<b64 pid.username.expiry>.<HMAC>"). Only the shape is checked here; only the
 * server can check the MAC. The shape also guarantees the token can sit in a JSON string unescaped. */
static int nex_token_shape_ok(const char *t) {
    int parts = 1;
    size_t run = 0;
    if (!t || strncmp(t, "nx2.", 4)) return 0;
    for (t += 4; *t; t++) {
        unsigned char c = (unsigned char)*t;
        if (c == '.') {
            if (!run) return 0;
            parts++, run = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
              c == '+' || c == '/' || c == '='))
            return 0;
        run++;
    }
    return parts == 2 && run > 0;
}

NextendoIdTokenResult nextendo_id_token_set_identity_at(const NextendoIdTokenIdentity *identity, uint64_t now) {
    StoredIdentity replacement;
    const char *why = !identity ? "no identity" : identity->pid == 0 ? "pid missing"
                    : identity->nex_token_expires_at <= now ? "game token already expired"
                    : !nex_token_shape_ok(identity->nex_token) ? "game token malformed"
                    : !identity->account_username || !identity->account_username[0] ? "username missing" : NULL;
    if (why) {
        g_last_reject = why;
        return NEXTENDO_ID_TOKEN_INVALID_ARGUMENT;
    }

    memset(&replacement, 0, sizeof replacement);
    replacement.pid = identity->pid;
    replacement.expires_at = identity->nex_token_expires_at;
    if (!copy_checked(replacement.username, sizeof replacement.username, identity->account_username) ||
        !copy_optional(replacement.device_identity, sizeof replacement.device_identity, identity->device_identity) ||
        !copy_checked(replacement.nex_token, sizeof replacement.nex_token, identity->nex_token) ||
        !copy_optional(replacement.title_version, sizeof replacement.title_version, identity->title_version)) {
        secure_clear(&replacement, sizeof replacement);
        g_last_reject = "a field is too long";
        return NEXTENDO_ID_TOKEN_INVALID_ARGUMENT;
    }
    replacement.present = 1;
    g_last_reject = "none";

    pthread_mutex_lock(&g_identity_lock);
    secure_clear(&g_identity, sizeof g_identity);
    memcpy(&g_identity, &replacement, sizeof g_identity);
    pthread_mutex_unlock(&g_identity_lock);
    secure_clear(&replacement, sizeof replacement);
    return NEXTENDO_ID_TOKEN_OK;
}

NextendoIdTokenResult nextendo_id_token_set_identity(const NextendoIdTokenIdentity *identity) {
    return nextendo_id_token_set_identity_at(identity, (uint64_t)time(NULL));
}

void nextendo_id_token_clear(void) {
    pthread_mutex_lock(&g_identity_lock);
    secure_clear(&g_identity, sizeof g_identity);
    pthread_mutex_unlock(&g_identity_lock);
}

static NextendoSessionState state_locked(uint64_t now) {
    if (!g_identity.present) return NEXTENDO_SESSION_NONE;
    return g_identity.expires_at > now ? NEXTENDO_SESSION_READY : NEXTENDO_SESSION_EXPIRED;
}

NextendoSessionState nextendo_id_token_state(uint64_t now) {
    pthread_mutex_lock(&g_identity_lock);
    NextendoSessionState s = state_locked(now);
    pthread_mutex_unlock(&g_identity_lock);
    return s;
}

uint64_t nextendo_id_token_pid(void) {
    pthread_mutex_lock(&g_identity_lock);
    uint64_t pid = g_identity.present ? g_identity.pid : 0;
    pthread_mutex_unlock(&g_identity_lock);
    return pid;
}

void nextendo_id_token_set_refresher(NextendoRefreshFn fn) {
    pthread_mutex_lock(&g_identity_lock);
    g_refresher = fn;
    pthread_mutex_unlock(&g_identity_lock);
}

NextendoSessionState nextendo_id_token_ensure_fresh(uint64_t now, uint64_t margin) {
    pthread_mutex_lock(&g_identity_lock);
    // (empty counts too: acc pulls the launcher's session itself, so a handoff missed before boot - online switched on
    // later, a renewal that failed then - is not final; with no linked account the refresher returns at once, no network)
    int stale = !g_identity.present || g_identity.expires_at <= now + margin;
    NextendoRefreshFn fn = g_refresher;
    pthread_mutex_unlock(&g_identity_lock);
    // (the refresher does HTTPS and takes the identity lock itself through set_identity/clear: called unlocked. A
    // failure keeps the old token while it has time - MKWMP's rule for an unreachable service)
    if (stale && fn) fn();
    return nextendo_id_token_state(now);
}

int nextendo_id_token_copy_session(uint64_t now, uint64_t *pid_out, char *nex_out, size_t nex_cap) {
    int ok = 0;
    if (!pid_out || !nex_out || !nex_cap) return 0;
    nex_out[0] = 0;
    pthread_mutex_lock(&g_identity_lock);
    if (state_locked(now) == NEXTENDO_SESSION_READY && strlen(g_identity.nex_token) < nex_cap) {
        *pid_out = g_identity.pid;
        memcpy(nex_out, g_identity.nex_token, strlen(g_identity.nex_token) + 1);
        ok = 1;
    }
    pthread_mutex_unlock(&g_identity_lock);
    return ok;
}

const char *nextendo_id_token_last_reject(void) { return g_last_reject; }

const char *nextendo_session_state_name(NextendoSessionState state) {
    switch (state) {
    case NEXTENDO_SESSION_NONE: return "none";
    case NEXTENDO_SESSION_READY: return "ready";
    case NEXTENDO_SESSION_EXPIRED: return "expired";
    default: return "unknown";
    }
}

NextendoIdTokenResult nextendo_id_token_get(char *out, size_t out_capacity, size_t *required_size) {
    NextendoSessionState state;
    if (required_size) *required_size = 0;
    if (out && out_capacity) out[0] = '\0';
    if (!required_size || (!out && out_capacity != 0)) return NEXTENDO_ID_TOKEN_INVALID_ARGUMENT;

    state = nextendo_id_token_state((uint64_t)time(NULL));
    if (state == NEXTENDO_SESSION_NONE) return NEXTENDO_ID_TOKEN_NO_SESSION;
    if (state == NEXTENDO_SESSION_EXPIRED) return NEXTENDO_ID_TOKEN_EXPIRED;

#ifndef HAVE_OPENSSL
    return NEXTENDO_ID_TOKEN_UNAVAILABLE_OPENSSL;
#else
    return NEXTENDO_ID_TOKEN_UNAVAILABLE_TRUST_CONFIG;
#endif
}

const char *nextendo_id_token_result_string(NextendoIdTokenResult result) {
    switch (result) {
    case NEXTENDO_ID_TOKEN_OK:
        return "ok";
    case NEXTENDO_ID_TOKEN_INVALID_ARGUMENT:
        return "identity or output arguments are missing or invalid";
    case NEXTENDO_ID_TOKEN_UNAVAILABLE_OPENSSL:
        return "OpenSSL support is not enabled in this build";
    case NEXTENDO_ID_TOKEN_UNAVAILABLE_TRUST_CONFIG:
        return "session held; Scarlet/Violet BAAS id_token header/claims/signing are not established, so none is built";
    case NEXTENDO_ID_TOKEN_BUFFER_TOO_SMALL:
        return "output buffer is too small";
    case NEXTENDO_ID_TOKEN_NO_SESSION:
        return "no Nextendo session was handed to the runtime";
    case NEXTENDO_ID_TOKEN_EXPIRED:
        return "the Nextendo game token has expired and could not be refreshed";
    default:
        return "unknown id_token result";
    }
}
