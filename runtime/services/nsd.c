// nsd:u / nsd:a (Network Service Delivery: environment & FQDN resolution).
// Opt-in via net_is_enabled(): when disabled, returns NSD offline error.
// Uses net_redirect_hostname() as the single redirect rule shared with sfdnsres and ssl.
#include <stdio.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "net_common.h"

#define NSD_ERR_OFFLINE MAKE_RESULT(131, 6)
// (no data to give: a locally chosen code, sf's "unknown command" as remembered - unverified; see cmd 10 below)
#define NSD_ERR_NOT_IMPLEMENTED MAKE_RESULT(10, 221)
#define NSD_ENVIRONMENT_IDENTIFIER "lp1"  // the retail environment: every redirected host is *.lp1.* (net_common.c)

/* Out buffers of a fixed size (SDK 709BFD66...: Hipc2ClientCoreProcessor<BufferArgumentInfo<0, 0x16, N>>, i.e. out +
 * auto-select, no raw output): GetSettingName is N = 0x100, GetEnvironmentIdentifier N = 8. A short buffer is the
 * caller's error, not ours to truncate into. */
static IpcBuf *nsd_fixed_out(IpcReq *req, uint64_t need) {
    IpcBuf *b = out_buf(req, 0);
    return b && b->addr && b->size >= need ? b : NULL;
}

static void nsd_resolve(IpcReq *req, IpcResp *resp) {
    if (!net_is_enabled()) {
        resp->result = NSD_ERR_OFFLINE;
        return;
    }
    IpcBuf *inb = in_buf(req, 0);
    IpcBuf *outb = out_buf(req, 0);
    if (!inb || !outb || !inb->addr || !outb->addr || !outb->size) {
        resp->result = MAKE_RESULT(131, 1);
        return;
    }
    char host[256] = {0};
    size_t n = inb->size < sizeof host - 1 ? inb->size : sizeof host - 1;
    memcpy(host, (const void *)(uintptr_t)inb->addr, n);
    host[n] = 0;

    char resolved[256] = {0};
    bool redir = net_redirect_hostname(host, resolved, sizeof resolved);
    if (net_trace_enabled()) LOG("[nsd] Resolve '%s' -> '%s' (redirected=%d)\n", host, resolved, redir);

    snprintf((char *)(uintptr_t)outb->addr, outb->size, "%s", resolved);
    OUT(uint32_t, 0) = 0;
    resp_size(resp, 4);
}

static void nsd_handler(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (net_trace_enabled()) LOG("[nsd] %s cmd %u (enabled=%d)\n", s->name, req->cmd, net_is_enabled());
    switch (req->cmd) {
    case 10:  // GetSettingName -> buffer<0x100, 0x16>. Not GetEnvironmentIdentifier (this was labelled so until
              // 2026-12-03; the SDK's proxy sends 10 for GetSettingName). Violet 4.0.0 does not import
              // nn::nsd::GetSettingName, and what a console answers is not known here: an error, not an invented name.
        if (!net_is_enabled()) resp->result = NSD_ERR_OFFLINE;
        else {
            LOG("[nsd] %s GetSettingName (cmd 10): not implemented, no data returned\n", s->name);
            resp->result = NSD_ERR_NOT_IMPLEMENTED;
        }
        break;
    case 11: {  // GetEnvironmentIdentifier -> buffer<8, 0x16>: "lp1" and its terminator, zero-padded to 8 bytes
        // (gRPC builds the NPLN host names from it - Violet's nn::nsd::GetEnvironmentIdentifier callers)
        if (!net_is_enabled()) { resp->result = NSD_ERR_OFFLINE; break; }
        IpcBuf *b = nsd_fixed_out(req, 8);
        if (!b) { resp->result = MAKE_RESULT(131, 1); break; }
        char id[8] = {0};
        memcpy(id, NSD_ENVIRONMENT_IDENTIFIER, sizeof NSD_ENVIRONMENT_IDENTIFIER);
        memcpy((void *)(uintptr_t)b->addr, id, sizeof id);
        break;
    }
    case 20: // Resolve
    case 21: // ResolveEx
        nsd_resolve(req, resp);
        break;
    default:
        if (!net_is_enabled()) resp->result = NSD_ERR_OFFLINE;
        else resp_size(resp, 0x10);
        break;
    }
}

SERVICE("nsd:u", nsd_u) { nsd_handler(s, req, resp); }
SERVICE("nsd:a", nsd_a) { nsd_handler(s, req, resp); }
