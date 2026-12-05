// ldn:u - local wireless communication (nn::ldn). Minimal HLE implementation for Pokémon Scarlet & Violet:
// provides the IUserServiceCreator factory (cmd 0) and IUserLocalCommunicationService lifecycle (GetState,
// AttachStateChangeEvent, Initialize, Finalize, Initialize2) so nn::ldn::Initialize() succeeds without
// crashing on a null service pointer, while rejecting active Local Wireless operations with controlled
// module-203 LDN errors (no fake networks, lobbies, or peers).
#include <stdlib.h>

#include "../hle.h"
#include "../ipc.h"

enum {
    LDN_STATE_NONE = 0,
    LDN_STATE_INITIALIZED = 1,
};

// Horizon OS ErrorModule::LDN (203 = 0xCB, error prefix 2203-xxxx).
#define LDN_RESULT(desc) (203u | ((uint32_t)(desc) << 9))
#define LDN_RESULT_DISABLED LDN_RESULT(22)   // 0x2CCB: local wireless disabled / unavailable
#define LDN_RESULT_BAD_STATE LDN_RESULT(32)  // 0x40CB: operation invalid in current LDN state

typedef struct {
    uint32_t state;
    uint32_t version;
} LdnUserState;

// Single static unsignaled KEvent backing AttachStateChangeEvent (cmd 100).
// runtime/kernel.c's handle_close() clears the handle slot and decrements refs without freeing KObject;
// using a pinned static KEvent (refs initialized to 1) guarantees zero heap leaks across repeated
// Initialize/Finalize cycles, zero leaked writable handles, and zero use-after-free if the guest keeps
// readable event handles open after closing IUserLocalCommunicationService.
static KEvent g_ldn_state_event = {
    .type = KOBJ_EVENT,
    .refs = 1,
    .signaled = false,
};

static void ldn_user_on_close(Service *s) {
    if (!s || !s->state) return;
    LdnUserState *st = (LdnUserState *)s->state;
    st->state = LDN_STATE_NONE;
    free(st);
    s->state = NULL;
}

static void ldn_user_handler(Service *s, IpcReq *req, IpcResp *resp) {
    LdnUserState *st = (LdnUserState *)s->state;
    if (!st) {
        resp->result = LDN_RESULT_BAD_STATE;
        return;
    }

    switch (req->cmd) {
    case 0:  // GetState
        OUT(uint32_t, 0) = st->state;
        resp_size(resp, 4);
        break;
    case 100: {  // AttachStateChangeEvent (SDK aborts if result != 0 or handle == 0)
        uint32_t h = kernel_new_handle(&g_ldn_state_event);
        if (!h) {
            resp->result = LDN_RESULT_DISABLED;
            LOG("[ldn] IUserLocalCommunicationService AttachStateChangeEvent failed (no handle)\n");
            break;
        }
        resp->copy_handles[resp->ncopy++] = h;
        LOG("[ldn] IUserLocalCommunicationService AttachStateChangeEvent -> handle %x\n", h);
        break;
    }
    case 400:  // Initialize
        st->state = LDN_STATE_INITIALIZED;
        LOG("[ldn] IUserLocalCommunicationService Initialize -> state=%u\n", st->state);
        break;
    case 401:  // Finalize (Violet 4.0.0 SDK: nn::ldn::Finalize -> cmd 401)
        st->state = LDN_STATE_NONE;
        LOG("[ldn] IUserLocalCommunicationService Finalize -> state=%u\n", st->state);
        break;
    case 402: {  // Initialize2 (Violet 4.0.0 SDK: nn::ldn::Initialize -> cmd 402)
        uint32_t ver = (req->data && req->data_size >= 4) ? IN(uint32_t, 0) : 0;
        st->version = ver;
        st->state = LDN_STATE_INITIALIZED;
        LOG("[ldn] IUserLocalCommunicationService Initialize2(version=%u) -> state=%u\n", ver, st->state);
        break;
    }
    // Unsupported active Local Wireless operations: never fabricate scans, rooms, or peers.
    case 102:  // Scan
    case 103:  // ScanPrivate
    case 200:  // OpenAccessPoint
    case 202:  // CreateNetwork
    case 203:  // CreateNetworkPrivate
    case 300:  // OpenStation
    case 302:  // Connect
    case 303:  // ConnectPrivate
        resp->result = LDN_RESULT_DISABLED;
        LOG("[ldn] IUserLocalCommunicationService cmd %u unsupported -> 0x%x (disabled)\n", req->cmd, resp->result);
        break;
    // Operations invalid when no AccessPoint / Station session is active.
    case 1:    // GetNetworkInfo
    case 2:    // GetIpv4Address
    case 3:    // GetDisconnectReason
    case 4:    // GetSecurityParameter
    case 5:    // GetNetworkConfig
    case 101:  // GetNetworkInfoLatestUpdate
    case 201:  // CloseAccessPoint
    case 204:  // DestroyNetwork
    case 301:  // CloseStation
    case 304:  // Disconnect
        resp->result = LDN_RESULT_BAD_STATE;
        LOG("[ldn] IUserLocalCommunicationService cmd %u -> 0x%x (bad state=%u)\n", req->cmd, resp->result, st->state);
        break;
    default:  // Includes unhandled cmds such as 104/105 (not imported by Violet 4.0.0)
        resp->result = LDN_RESULT_DISABLED;
        LOG("[ldn] IUserLocalCommunicationService unhandled cmd %u -> 0x%x\n", req->cmd, resp->result);
        break;
    }
}

SERVICE("ldn:u", ldn_u_handler) {
    (void)s;
    if (req->cmd == 0) {  // CreateUserLocalCommunicationService
        LdnUserState *st = calloc(1, sizeof *st);
        if (!st) {
            resp->result = LDN_RESULT_DISABLED;
            return;
        }
        Service *child = service_new("IUserLocalCommunicationService", ldn_user_handler, st);
        if (!child) {
            free(st);
            resp->result = LDN_RESULT_DISABLED;
            return;
        }
        child->on_close = ldn_user_on_close;
        ipc_return_object(resp, child);
        LOG("[ldn] ldn:u CreateUserLocalCommunicationService -> ok\n");
        return;
    }
    resp->result = LDN_RESULT_DISABLED;
    LOG("[ldn] ldn:u unhandled cmd %u -> 0x%x\n", req->cmd, resp->result);
}
