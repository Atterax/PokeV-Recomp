// acc:u0 (one local user) and the preselected-user launch parameter.
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "net_common.h"
#include "nextendo_id_token.h"
#include "nextendo_experiment.h"

#include <time.h>

#define ACC_ERR_OFFLINE MAKE_RESULT(124, 300)
#define ACC_ERR_NO_TOKEN MAKE_RESULT(124, 101)

const uint8_t g_user_id[16] = {0x4c, 0x41, 0x52, 0x65, 0x63, 0x6f, 0x6d, 0x70, 0x01, 0, 0, 0, 0, 0, 0, 0x01};

static void write_uid_list(IpcReq *req) {
    IpcBuf *c = out_buf(req, 0);
    if (!c) return;
    memset((void *)(uintptr_t)c->addr, 0, c->size);
    if (c->size >= 16) memcpy((void *)(uintptr_t)c->addr, g_user_id, 16);
}

static void profile(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 1: {  // Get / GetBase -> ProfileBase {uid, u64 timestamp, nickname[0x21]}
        memset(resp->data, 0, 0x38);
        memcpy(resp->data, g_user_id, 16);
        *(uint64_t *)(resp->data + 16) = 1600000000;
        strcpy((char *)resp->data + 24, "Link");
        resp_size(resp, 0x38);
        if (req->cmd == 0 && out_buf(req, 0)) memset((void *)(uintptr_t)out_buf(req, 0)->addr, 0, out_buf(req, 0)->size);
        break;
    }
    case 10: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetImageSize
    case 11: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // LoadImage
    default: LOG("[acc] IProfile cmd %u (ok)\n", req->cmd);
    }
}

static void async_ctx(Service *s, IpcReq *req, IpcResp *resp) {
    uint32_t err = (uint32_t)(uintptr_t)s->state;
    if (net_trace_enabled()) LOG("[acc] IAsyncContext cmd %u (res=0x%x)\n", req->cmd, err);
    switch (req->cmd) {
    case 0: {  // GetSystemEvent
        uint32_t w, r;
        KEvent *ev = kernel_create_event_pair(&w, &r);
        pthread_mutex_lock(&g_klock);
        kernel_signal(ev);
        pthread_mutex_unlock(&g_klock);
        resp->copy_handles[resp->ncopy++] = r;
        break;
    }
    case 1: break;  // Cancel
    case 2: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;  // HasDone
    case 3: resp->result = err; break;  // GetResult
    default: resp_size(resp, 0x10); break;
    }
}


// ---- LARECOMP_NEXTENDO_EXPERIMENT=<profile> only (runtime/services/nextendo_experiment.h): a candidate envelope around
// the real session's game token. Logs the profile, the stage and a generic result; never the token, claims or PID.
#ifdef HAVE_OPENSSL
#include <openssl/rand.h>
#endif
static size_t nxe_candidate(NxeProfile p, char *out, size_t cap) {
    NxeInput in;
    char nex[8192];
    size_t len = 0;
    memset(&in, 0, sizeof in);
#ifdef HAVE_OPENSSL
    if (nextendo_id_token_copy_session((uint64_t)time(NULL), &in.pid, nex, sizeof nex) &&
        RAND_bytes(in.jti, sizeof in.jti) == 1 && RAND_bytes(in.sig, sizeof in.sig) == 1) {
        in.nex_token = nex;
        in.title_version = nxe_title_version();
        in.iat = (int64_t)time(NULL);
        if (p == NXE_NPLN_REFERENCE) {  // RS256 with the in-memory key; no random filler signature
            NxeSignedInput si = {nex, in.title_version, nxe_title_is_scarlet(), in.iat};
            len = nxe_build_signed(&si, out, cap);
        } else {
            len = nxe_build(p, &in, out, cap);
        }
    }
#else
    (void)p, (void)out, (void)cap;
#endif
    volatile char *v = nex;
    for (size_t i = 0; i < sizeof nex; i++) v[i] = 0;
    volatile uint8_t *vi = (volatile uint8_t *)&in;
    for (size_t i = 0; i < sizeof in; i++) vi[i] = 0;
    return len;
}

// LARECOMP_NEXTENDO_EXPERIMENT=mkwmp-envelope only - a diagnostic: IManagerForApplication cmd 170
// (LoadNetworkServiceLicenseKindAsync) answered with a real async context (event signalled, HasDone 1) whose GetResult
// is an error, and whose GetNetworkServiceLicenseKind (cmd 100) is an error too: no licence is pretended. Without it the
// default branch answered success with no object and the SDK's AsyncNetworkServiceLicenseInfoContext kept a null
// object, which AsyncContext::HasDone dereferenced (the crash at f_7008004a70: sdk 0x4a70).
static void license_ctx(Service *s, IpcReq *req, IpcResp *resp) {
    if (net_trace_enabled()) LOG("[acc] IAsyncNetworkServiceLicenseKindContext cmd %u (res=0x%x)\n", req->cmd, ACC_ERR_NO_TOKEN);
    if (req->cmd == 100) {  // GetNetworkServiceLicenseKind: no licence value is made up
        resp->result = ACC_ERR_NO_TOKEN;
        return;
    }
    async_ctx(s, req, resp);  // 0 GetSystemEvent, 1 Cancel, 2 HasDone, 3 GetResult (the error in s->state)
}

// LARECOMP_NEXTENDO_EXPERIMENT=npln-reference only: cmd 170's context completes with success and
// GetNetworkServiceLicenseKind (cmd 100) answers 1 = Subscribed. This is what Nextendo's reference client answers
// (Ryujinx-Nextendo v1.10.7 ManagerServer.LoadNetworkServiceLicenseKindAsync; the Citron fork logs the same) so the game
// goes on to NPLN; it is a local answer, not a Nintendo Switch Online check, and no service verifies a subscription.
static void license_ctx_reference(Service *s, IpcReq *req, IpcResp *resp) {
    if (req->cmd == 100) {  // GetNetworkServiceLicenseKind -> u32 kind (0 NoSubscription, 1 Subscribed)
        LOG("[nextendo-npln] stage license-kind: Subscribed (the reference client's local answer, not a Nintendo check)\n");
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        return;
    }
    if (net_trace_enabled()) LOG("[acc] IAsyncNetworkServiceLicenseKindContext cmd %u (reference profile)\n", req->cmd);
    async_ctx(s, req, resp);  // 0 GetSystemEvent (signalled), 1 Cancel, 2 HasDone 1, 3 GetResult 0
}

static void manager(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    bool on = net_is_enabled();
    if (net_trace_enabled()) LOG("[acc] IManagerForApplication cmd %u (enabled=%d)\n", req->cmd, on);
    switch (req->cmd) {
    case 0:  // CheckAvailability
        if (!on) resp->result = ACC_ERR_OFFLINE;
        break;
    case 1:  // GetAccountId
        if (!on) { resp->result = ACC_ERR_OFFLINE; break; }
        if (nxe_profile() != NXE_OFF) {  // (experiment: an id per real PID; hypothesis, see nextendo_experiment.h)
            NextendoSessionState st = nextendo_id_token_ensure_fresh((uint64_t)time(NULL), 3600);
            uint64_t pid = st == NEXTENDO_SESSION_READY ? nextendo_id_token_pid() : 0;
            LOG("[nextendo-exp] profile %s: stage account-id: %s\n", nxe_profile_name(nxe_profile()), pid ? "ok" : "no session");
            if (pid) { OUT(uint64_t, 0) = nxe_account_id(pid); resp_size(resp, 8); break; }
            resp->result = ACC_ERR_NO_TOKEN;
            break;
        }
        // The Nextendo PID is not a Switch account UID. Until PokeV has a
        // verified mapping and a valid BAAS id_token, never hand the game a
        // made-up account identifier on the online path.
        if (net_trace_enabled()) {
            LOG("[acc] GetAccountId unavailable: Nextendo PID-to-Switch UID mapping is unverified\n");
        }
        resp->result = ACC_ERR_NO_TOKEN;
        break;
    case 2:    // EnsureIdTokenCacheAsync
    case 3: {  // LoadIdTokenCache
        if (!on) {
            if (req->cmd == 2) ipc_return_object(resp, service_new("acc:IAsyncContext", async_ctx, (void *)(uintptr_t)ACC_ERR_OFFLINE));
            else resp->result = ACC_ERR_OFFLINE;
            break;
        }
        // The launcher's Nextendo session (runtime/services/nextendo_id_token.c), renewed here when its game token has
        // under an hour left (MKWMP asks its launcher at each token load for the same reason). Even a ready session
        // yields no token: the Scarlet/Violet BAAS id_token contract is unverified and none is ever made up
        // (docs/investigations/NEXTENDO_BAAS_AUTH_BLOCKER.md). The result stays ACC_ERR_NO_TOKEN, so the game takes its
        // own error path; the async context below completes at once (event signalled, HasDone 1). Never logs a token.
        NextendoSessionState st = nextendo_id_token_ensure_fresh((uint64_t)time(NULL), 3600);
        NxeProfile xp = nxe_profile();
        if (xp != NXE_OFF) {  // opt-in candidate (nextendo_experiment.h); any failure keeps 0xca7c
            if (net_trace_enabled())
                LOG("[acc] id token: session %s (profile %s; last handoff check: %s)\n",
                    nextendo_session_state_name(st), nxe_profile_name(xp), nextendo_id_token_last_reject());
            static char jwt[16384];
            static pthread_mutex_t jl = PTHREAD_MUTEX_INITIALIZER;
            pthread_mutex_lock(&jl);
            size_t len = st == NEXTENDO_SESSION_READY ? nxe_candidate(xp, jwt, sizeof jwt) : 0;
            uint32_t rc = len ? 0 : ACC_ERR_NO_TOKEN;
            const char *what = !len ? (st != NEXTENDO_SESSION_READY ? "no session" : !nxe_title_version() ? "title version unknown" : "candidate not built")
                                    : "candidate built";
            if (req->cmd == 3 && len) {
                IpcBuf *b = out_buf(req, 0);
                if (!b || !b->addr || b->size < len) rc = ACC_ERR_NO_TOKEN, what = "game buffer too small";
                else {
                    memcpy((void *)(uintptr_t)b->addr, jwt, len);
                    if (b->size > len) ((char *)(uintptr_t)b->addr)[len] = 0;
                    OUT(uint32_t, 0) = (uint32_t)len;
                    resp_size(resp, 4);
                    what = "token handed to the game";
                }
            }
            volatile char *vj = jwt;
            for (size_t i = 0; i < len; i++) vj[i] = 0;
            pthread_mutex_unlock(&jl);
            LOG("[nextendo-exp] profile %s: stage %s: %s (result 0x%x; network request by acc: none)\n", nxe_profile_name(xp),
                req->cmd == 2 ? "ensure-id-token" : "load-id-token", what, rc);
            if (req->cmd == 2) ipc_return_object(resp, service_new("acc:IAsyncContext", async_ctx, (void *)(uintptr_t)rc));
            else resp->result = rc;
            break;
        }
        size_t need = 0;
        NextendoIdTokenResult tr = nextendo_id_token_get(NULL, 0, &need);
        if (net_trace_enabled())
            LOG("[acc] id token: session %s; %s (last handoff check: %s)\n", nextendo_session_state_name(st),
                nextendo_id_token_result_string(tr), nextendo_id_token_last_reject());
        if (req->cmd == 2) ipc_return_object(resp, service_new("acc:IAsyncContext", async_ctx, (void *)(uintptr_t)ACC_ERR_NO_TOKEN));
        else resp->result = ACC_ERR_NO_TOKEN;
        break;
    }
    case 170:  // LoadNetworkServiceLicenseKindAsync: the two opt-in answers above; otherwise unchanged
        if (on && nxe_profile() == NXE_NPLN_REFERENCE) {
            LOG("[nextendo-npln] stage license-kind: async context completed (result 0)\n");
            ipc_return_object(resp, service_new("acc:IAsyncNetworkServiceLicenseKindContext", license_ctx_reference,
                                                (void *)(uintptr_t)0));
            break;
        }
        if (on && nxe_profile() == NXE_MKWMP_ENVELOPE) {
            LOG("[nextendo-exp] profile mkwmp-envelope: stage license-kind: async context with error 0x%x (no licence simulated)\n",
                ACC_ERR_NO_TOKEN);
            ipc_return_object(resp, service_new("acc:IAsyncNetworkServiceLicenseKindContext", license_ctx,
                                                (void *)(uintptr_t)ACC_ERR_NO_TOKEN));
            break;
        }
        LOG("[acc] IManagerForApplication cmd %u (ok)\n", req->cmd);
        resp_size(resp, 0x10);  // (unchanged otherwise)
        break;
    default: LOG("[acc] IManagerForApplication cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

SERVICE("acc:u0", acc_u0) {
    (void)s;
    switch (req->cmd) {
    case 0: OUT(int32_t, 0) = 1; resp_size(resp, 4); break;  // GetUserCount
    case 1: OUT(uint8_t, 0) = !memcmp(req->data, g_user_id, 16); resp_size(resp, 1); break;
    case 2: case 3: case 141: write_uid_list(req); break;  // ListAllUsers / ListOpenUsers / ListQualifiedUsers
    case 4: case 51: memcpy(resp->data, g_user_id, 16); resp_size(resp, 16); break;  // GetLastOpenedUser
    case 5: ipc_return_object(resp, service_new("IProfile", profile, NULL)); break;
    case 50: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 100: case 140: break;  // InitializeApplicationInfo
    case 101: ipc_return_object(resp, service_new("IManagerForApplication", manager, NULL)); break;
    case 150: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // IsUserAccountSwitchLocked
    default: LOG("[acc] acc:u0 cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}
