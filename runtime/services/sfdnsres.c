// sfdnsres (Horizon OS DNS resolver service).
// Opt-in via net_is_enabled(): when disabled, returns DNS failure without host resolution.
// Uses net_redirect_hostname() as the single redirect rule shared with nsd and ssl.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "net_common.h"
#include "nextendo_experiment.h"

#define SFDNS_MAGIC_BE 0xCAFEBEEFu  // htonl(0xBEEFCAFE) on little-endian
#define SFDNS_EAI_FAIL (-4)
#define SFDNS_EAI_NONAME (-2)

static uint32_t g_next_cancel_handle = 1;

static inline uint32_t be32(uint32_t v) { return htonl(v); }
static inline uint32_t rd_be32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return ntohl(v);
}

/* The address inside an entry, as the SDK's DNSSerializer reads it (SDK 709BFD66...: FromBuffer<SockAddrIn> at
 * 0x70083b9d0c, FromBuffer<sockaddr_in> 0x70083b9dd8, FromBuffer<sockaddr_in6> 0x70083ba588; ToBuffer<SockAddrIn>
 * 0x70083b9b34 is the mirror): no sin_len byte; each field through InternalHton (u16/u32 big-endian) of its in-memory
 * value. sin_port / sin_addr / the IPv6 port sit in memory in network order already, so on the wire their bytes come
 * out reversed - the reader's Ntoh puts them back. IPv4, 16 bytes: u16 family, u16 port, u32 address, 8 zero bytes.
 * IPv6, 28: u16 family, u16 port, u32 flowinfo, the 16 address bytes as they are, u32 scope id. (The raw BSD sockaddr
 * written here until 2026-12-03 began with sin_len, which the reader took for the family's high byte: the port and
 * the address came out shifted and swapped.) Returns the bytes written, 0 for a family the reader has no form for. */
static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void put_be32(uint8_t *p, uint32_t v) { uint32_t b = htonl(v); memcpy(p, &b, 4); }
static uint32_t serialize_sockaddr(const struct sockaddr *sa, socklen_t len, uint8_t *out) {
    if (sa->sa_family == AF_INET && len >= (socklen_t)sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)sa;
        uint16_t port_mem;  // (the in-memory value: network-order bytes read as a host u16)
        uint32_t addr_mem;
        memcpy(&port_mem, &in->sin_port, 2);
        memcpy(&addr_mem, &in->sin_addr.s_addr, 4);
        memset(out, 0, 16);
        put_be16(out, BSD_AF_INET);
        put_be16(out + 2, port_mem);
        put_be32(out + 4, addr_mem);
        return 16;
    }
    if (sa->sa_family == AF_INET6 && len >= (socklen_t)sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)sa;
        uint16_t port_mem;
        uint32_t flow_mem, scope_mem;
        memcpy(&port_mem, &in6->sin6_port, 2);
        memcpy(&flow_mem, &in6->sin6_flowinfo, 4);
        memcpy(&scope_mem, &in6->sin6_scope_id, 4);
        put_be16(out, BSD_AF_INET6);
        put_be16(out + 2, port_mem);
        put_be32(out + 4, flow_mem);
        memcpy(out + 8, &in6->sin6_addr, 16);
        put_be32(out + 24, scope_mem);
        return 28;
    }
    return 0;
}

// Entries: u32 0xBEEFCAFE, flags, family, socktype, protocol, addrlen (all big-endian), the address (above), the
// canonical name with its NUL (a lone NUL for none); a u32 0 ends the list (FromBufferInternal<AddrInfo>,
// 0x70083b7e4c). *count gets the entries written.
static size_t serialize_addrinfo_list(const struct addrinfo *res, uint8_t *out, size_t cap, int *count) {
    size_t pos = 0;
    *count = 0;
    for (const struct addrinfo *a = res; a; a = a->ai_next) {
        uint8_t sa_buf[28];
        uint32_t sa_len = a->ai_addr ? serialize_sockaddr(a->ai_addr, (socklen_t)a->ai_addrlen, sa_buf) : 0;
        if (!sa_len) continue;
        size_t canon_len = a->ai_canonname ? strlen(a->ai_canonname) + 1 : 1;
        size_t entry_sz = 24 + sa_len + canon_len;
        if (pos + entry_sz + 4 > cap) break;

        uint32_t hdr[6] = {
            be32(0xBEEFCAFEu),
            be32((uint32_t)a->ai_flags),
            be32((uint32_t)(a->ai_family == AF_INET6 ? BSD_AF_INET6 : BSD_AF_INET)),
            be32((uint32_t)(a->ai_socktype == SOCK_DGRAM ? BSD_SOCK_DGRAM :
                            a->ai_socktype == SOCK_RAW ? BSD_SOCK_RAW : BSD_SOCK_STREAM)),
            be32((uint32_t)a->ai_protocol),
            be32(sa_len),
        };
        memcpy(out + pos, hdr, 24);
        pos += 24;
        memcpy(out + pos, sa_buf, sa_len);
        pos += sa_len;
        if (a->ai_canonname) {
            memcpy(out + pos, a->ai_canonname, canon_len);
        } else {
            out[pos] = 0;
        }
        pos += canon_len;
        (*count)++;
    }
    if (pos + 4 <= cap) {
        memset(out + pos, 0, 4);
        pos += 4;
    }
    return pos;
}

// Serialized hostent (HOS DNSSerializer::ToBuffer<hostent> / libnx _resolverDeserializeHostent, IPv4 only):
// h_name\0, u32 BE alias_count (0), u16 BE h_addrtype (BSD_AF_INET=2), u16 BE h_length (4),
// u32 BE addr_count, then addr_count * 4-byte IPv4 addresses via put_be32(in-memory s_addr) so SDK's ntohl restores them.
static size_t serialize_hostent_ipv4(const char *host_name, const struct addrinfo *res, uint8_t *out, size_t cap,
                                     int *count, bool *overflow) {
    *count = 0;
    *overflow = false;
    uint32_t addrs[32];
    int naddr = 0;
    const char *canon = NULL;
    for (const struct addrinfo *a = res; a && naddr < 32; a = a->ai_next) {
        if (!canon && a->ai_canonname && a->ai_canonname[0]) canon = a->ai_canonname;
        if (a->ai_family != AF_INET || !a->ai_addr || a->ai_addrlen < (socklen_t)sizeof(struct sockaddr_in)) continue;
        uint32_t addr_mem;
        memcpy(&addr_mem, &((const struct sockaddr_in *)a->ai_addr)->sin_addr.s_addr, 4);
        bool dup = false;
        for (int i = 0; i < naddr; i++)
            if (addrs[i] == addr_mem) { dup = true; break; }
        if (!dup) addrs[naddr++] = addr_mem;
    }
    if (!naddr) return 0;
    const char *name = canon ? canon : (host_name ? host_name : "");
    size_t name_len = strlen(name) + 1;
    size_t need = name_len + 4 + 2 + 2 + 4 + (size_t)naddr * 4;
    if (!out || need > cap) {
        *overflow = true;
        return 0;
    }
    size_t pos = 0;
    memcpy(out + pos, name, name_len);
    pos += name_len;
    put_be32(out + pos, 0);               // h_aliases count = 0
    pos += 4;
    put_be16(out + pos, BSD_AF_INET);     // h_addrtype = AF_INET
    pos += 2;
    put_be16(out + pos, 4);               // h_length = 4
    pos += 2;
    put_be32(out + pos, (uint32_t)naddr); // h_addr_list count
    pos += 4;
    for (int i = 0; i < naddr; i++) {
        put_be32(out + pos, addrs[i]);
        pos += 4;
    }
    *count = naddr;
    return pos;
}

/* The raw answer of the two requests differs (the processors' template arguments in SDK 709BFD66...):
 * - cmd 12 GetAddrInfoRequestWithOptions (proxy 0x70083cb990, read by nn::socket::resolver::GetAddrInfo at
 *   0x70083ca430): 16 bytes - u32 serialized size +0, i32 GAI error +4 (non-zero: the call fails with it), i32 h_errno
 *   +8 (resolver::tls::Client::InternalHostErrno), i32 errno +12 (__errno_location). A size of 0 with GAI 0 reads as
 *   success with no list - what the 12-byte cmd 6 layout here gave it until 2026-12-03 (size at +8, 0 at +0): the
 *   tenant resolved on the host and the game never opened a socket.
 * - cmd 6 GetAddrInfoRequest (proxy 0x70083cb7a4): 12 bytes, three outs in the order errno +0, GAI error +4, size
 *   +8 (the proxy's parameter order; the names from switchbrew - nothing in this SDK calls cmd 6 to show them). */
#define SFDNS_HOST_NOT_FOUND 1  // h_errno
#define SFDNS_NO_RECOVERY 3
static void dns_answer(IpcResp *resp, bool with_options, uint32_t size, int32_t gai, int32_t herr, int32_t err) {
    if (with_options) {
        OUT(uint32_t, 0) = size;
        OUT(int32_t, 4) = gai;
        OUT(int32_t, 8) = herr;
        OUT(int32_t, 12) = err;
        resp_size(resp, 16);
    } else {
        OUT(int32_t, 0) = err;
        OUT(int32_t, 4) = gai;
        OUT(uint32_t, 8) = size;
        resp_size(resp, 12);
    }
}

static void handle_getaddrinfo(IpcReq *req, IpcResp *resp, bool with_options) {
    if (!net_is_enabled()) {
        dns_answer(resp, with_options, 0, SFDNS_EAI_FAIL, SFDNS_NO_RECOVERY, BSD_ENETDOWN);
        return;
    }
    net_platform_init();

    const char *node = (req->na > 0 && req->a[0].addr && req->a[0].size) ? (const char *)(uintptr_t)req->a[0].addr : NULL;
    const char *service = (req->na > 1 && req->a[1].addr && req->a[1].size) ? (const char *)(uintptr_t)req->a[1].addr : NULL;
    const IpcBuf *hints_buf = (req->na > 2 && req->a[2].addr && req->a[2].size >= 24) ? &req->a[2] : NULL;
    IpcBuf *outb = out_buf(req, 0);

    char node_copy[256] = {0};
    char service_copy[64] = {0};
    if (node && *node) {
        size_t n = strnlen(node, sizeof node_copy - 1);
        memcpy(node_copy, node, n);
        node_copy[n] = 0;
    }
    if (service && *service) {
        size_t n = strnlen(service, sizeof service_copy - 1);
        memcpy(service_copy, service, n);
        service_copy[n] = 0;
    }

    char resolved_host[256] = {0};
    bool redirected = false;
    if (node_copy[0]) redirected = net_redirect_hostname(node_copy, resolved_host, sizeof resolved_host);

    if (net_trace_enabled()) {
        LOG("[sfdnsres] GetAddrInfo node='%s' -> '%s' (redirected=%d) svc='%s'\n",
            node_copy, resolved_host, redirected, service_copy);
    }

    struct addrinfo hints = {0};
    if (hints_buf) {
        const uint8_t *h = (const uint8_t *)(uintptr_t)hints_buf->addr;
        if (rd_be32(h) == 0xBEEFCAFEu) {
            hints.ai_flags = (int)rd_be32(h + 4);
            int fam = (int)rd_be32(h + 8);
            hints.ai_family = (fam == BSD_AF_INET) ? AF_INET : (fam == BSD_AF_INET6) ? AF_INET6 : AF_UNSPEC;
            int st = (int)rd_be32(h + 12);
            hints.ai_socktype = (st == BSD_SOCK_STREAM) ? SOCK_STREAM : (st == BSD_SOCK_DGRAM) ? SOCK_DGRAM : 0;
            hints.ai_protocol = (int)rd_be32(h + 16);
        }
    }

    struct addrinfo *res = NULL;
    int gai_err = getaddrinfo(resolved_host[0] ? resolved_host : NULL,
                              service_copy[0] ? service_copy : NULL,
                              hints_buf ? &hints : NULL, &res);
    // npln-reference (nextendo_experiment.h): the stage, by class only, and each address the redirected host resolved to
    NxeHostClass hc = nxe_profile() == NXE_NPLN_REFERENCE ? nxe_host_class(node_copy) : NXE_HOST_OTHER;
    NxeNncsServer nncs = nxe_profile() == NXE_NPLN_REFERENCE ? nxe_nncs_server(node_copy) : NXE_NNCS_NONE;
    if (hc != NXE_HOST_OTHER) {
        LOG("[npln-stage] dns %s: %s%s\n", nxe_host_class_name(hc), gai_err == 0 && res ? "resolved" : "failed",
            gai_err == 0 && res ? (redirected ? " (redirected to the Nextendo address)" : " (NOT redirected)") : "");
        for (struct addrinfo *ai = gai_err == 0 ? res : NULL; ai && redirected; ai = ai->ai_next) {
            nxe_note_resolved(hc, ai->ai_addr, ai->ai_addrlen);
            if (nncs != NXE_NNCS_NONE) nxe_note_nncs_resolved(nncs, ai->ai_addr, ai->ai_addrlen);
        }
    }
    if (gai_err != 0 || !res) {
        if (res) freeaddrinfo(res);
        dns_answer(resp, with_options, 0, SFDNS_EAI_NONAME, SFDNS_HOST_NOT_FOUND, BSD_ENOENT);
        return;
    }

    uint32_t written = 0;
    int entries = 0;
    if (outb && outb->addr && outb->size) {
        written = (uint32_t)serialize_addrinfo_list(res, (uint8_t *)(uintptr_t)outb->addr, outb->size, &entries);
    }
    freeaddrinfo(res);
    if (net_trace_enabled()) LOG("[sfdnsres] GetAddrInfo answer: %d address(es), %u bytes\n", entries, written);
    // cmd 12: no address in the answer (none usable, or no room) is a failure, not an empty success
    if (with_options && !entries) {
        dns_answer(resp, true, 0, SFDNS_EAI_NONAME, SFDNS_HOST_NOT_FOUND, BSD_ENOENT);
        return;
    }
    dns_answer(resp, with_options, written, 0, 0, 0);
}

// cmd 10 GetHostByNameRequestWithOptions (HOS 5.0.0+, Atmosphere sfdnsres_shim.c):
//   InRaw:  u32 options_version (+0), u32 num_options (+4), u64 process_id (+8)
//   OutRaw: u32 size (+0), s32 h_errno (+4), s32 errno (+8)  [12 bytes]
// cmd 2 GetHostByNameRequest (legacy):
//   InRaw:  u32 use_nsd (+0), u32 cancel_handle (+4), u64 pid_placeholder (+8)
//   OutRaw: s32 h_errno (+0), s32 errno (+4), u32 size (+8)  [12 bytes]
static void hostent_answer(IpcResp *resp, bool with_options, uint32_t size, int32_t herr, int32_t err) {
    if (with_options) {
        OUT(uint32_t, 0) = size;
        OUT(int32_t, 4) = herr;
        OUT(int32_t, 8) = err;
    } else {
        OUT(int32_t, 0) = herr;
        OUT(int32_t, 4) = err;
        OUT(uint32_t, 8) = size;
    }
    resp_size(resp, 12);
}

static void handle_gethostbyname(IpcReq *req, IpcResp *resp, bool with_options) {
    if (!net_is_enabled()) {
        hostent_answer(resp, with_options, 0, SFDNS_NO_RECOVERY, BSD_ENETDOWN);
        return;
    }
    net_platform_init();

    IpcBuf *nb = in_buf(req, 0);
    IpcBuf *ob = out_buf(req, 0);
    if (!nb || !nb->addr || !nb->size) {
        hostent_answer(resp, with_options, 0, SFDNS_HOST_NOT_FOUND, BSD_EINVAL);
        return;
    }

    const char *raw = (const char *)(uintptr_t)nb->addr;
    size_t scan = nb->size < 256 ? (size_t)nb->size : 256;
    size_t n = strnlen(raw, scan);
    if (n == 0 || n >= 256) {  // empty or >255-byte hostname
        hostent_answer(resp, with_options, 0, SFDNS_HOST_NOT_FOUND, BSD_EINVAL);
        return;
    }
    char node_copy[256];
    memcpy(node_copy, raw, n);
    node_copy[n] = '\0';

    char resolved_host[256] = {0};
    bool redirected = net_redirect_hostname(node_copy, resolved_host, sizeof resolved_host);

    if (net_trace_enabled()) {
        uint32_t w0 = 0, w1 = 0;
        if (req->data && req->data_size >= 4) memcpy(&w0, req->data, 4);
        if (req->data && req->data_size >= 8) memcpy(&w1, req->data + 4, 4);
        IpcBuf *optb = with_options ? in_buf(req, 1) : NULL;
        LOG("[sfdnsres] GetHostByName%s node='%s' -> '%s' (redirected=%d, %s=%u, %s=%u, opt_len=%llu, out_cap=%llu)\n",
            with_options ? "WithOptions" : "", node_copy, resolved_host, redirected,
            with_options ? "opt_ver" : "use_nsd", w0, with_options ? "num_opt" : "cancel", w1,
            (unsigned long long)(optb ? optb->size : 0), (unsigned long long)(ob ? ob->size : 0));
    }

    struct addrinfo hints = {0};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    int gai_err = getaddrinfo(resolved_host[0] ? resolved_host : NULL, NULL, &hints, &res);

    NxeHostClass hc = nxe_profile() == NXE_NPLN_REFERENCE ? nxe_host_class(node_copy) : NXE_HOST_OTHER;
    // (the same NNCS registration as handle_getaddrinfo above, so the NAT-check summary in bsd.c also attributes the
    // datagrams of a game that resolves nncs1-*/nncs2-* through GetHostByName. IPv4 only here, like the lookup itself)
    NxeNncsServer nncs = nxe_profile() == NXE_NPLN_REFERENCE ? nxe_nncs_server(node_copy) : NXE_NNCS_NONE;
    if (hc != NXE_HOST_OTHER) {
        LOG("[npln-stage] dns %s: %s%s\n", nxe_host_class_name(hc), gai_err == 0 && res ? "resolved" : "failed",
            gai_err == 0 && res ? (redirected ? " (redirected to the Nextendo address)" : " (NOT redirected)") : "");
        for (struct addrinfo *ai = gai_err == 0 ? res : NULL; ai && redirected; ai = ai->ai_next) {
            nxe_note_resolved(hc, ai->ai_addr, ai->ai_addrlen);
            if (nncs != NXE_NNCS_NONE) nxe_note_nncs_resolved(nncs, ai->ai_addr, ai->ai_addrlen);
        }
    }

    if (gai_err != 0 || !res) {
        if (res) freeaddrinfo(res);
        hostent_answer(resp, with_options, 0, SFDNS_HOST_NOT_FOUND, BSD_ENOENT);
        return;
    }

    int count = 0;
    bool overflow = false;
    uint32_t written = (ob && ob->addr && ob->size)
                           ? (uint32_t)serialize_hostent_ipv4(node_copy, res, (uint8_t *)(uintptr_t)ob->addr, ob->size,
                                                              &count, &overflow)
                           : (overflow = true, 0u);
    freeaddrinfo(res);

    if (net_trace_enabled()) {
        LOG("[sfdnsres] GetHostByName%s answer: %d IPv4(s), %u bytes%s\n",
            with_options ? "WithOptions" : "", count, written, overflow ? " (buffer too small)" : "");
    }
    if (overflow) {
        hostent_answer(resp, with_options, 0, SFDNS_NO_RECOVERY, BSD_ENOBUFS);
        return;
    }
    if (!count || !written) {
        hostent_answer(resp, with_options, 0, SFDNS_HOST_NOT_FOUND, BSD_ENOENT);
        return;
    }
    hostent_answer(resp, with_options, written, 0, 0);
}

SERVICE("sfdnsres", sfdnsres) {
    (void)s;
    if (net_trace_enabled()) LOG("[sfdnsres] cmd %u (enabled=%d)\n", req->cmd, net_is_enabled());
    switch (req->cmd) {
    case 0:  // SetDnsAddressesPrivate
    case 1:  // GetDnsAddressPrivate
        resp_size(resp, 0x10);
        break;
    case 2:  // GetHostByNameRequest
        handle_gethostbyname(req, resp, false);
        break;
    case 6:  // GetAddrInfoRequest
        handle_getaddrinfo(req, resp, false);
        break;
    case 10: // GetHostByNameRequestWithOptions
        handle_gethostbyname(req, resp, true);
        break;
    case 12: // GetAddrInfoRequestWithOptions
        handle_getaddrinfo(req, resp, true);
        break;
    case 8:  // GetCancelHandleRequest
        OUT(uint32_t, 0) = __sync_fetch_and_add(&g_next_cancel_handle, 1);
        resp_size(resp, 4);
        break;
    case 9:  // CancelRequest
        break;
    case 4:  // GetHostStringErrorRequest
    case 5: { // GetGaiStringErrorRequest
        IpcBuf *b = out_buf(req, 0);
        if (b && b->addr && b->size) snprintf((char *)(uintptr_t)b->addr, b->size, "DNS error");
        break;
    }
    default:
        LOG("[sfdnsres] unhandled cmd %u\n", req->cmd);
        OUT(int32_t, 0) = net_is_enabled() ? 0 : BSD_ENETDOWN;
        OUT(int32_t, 4) = net_is_enabled() ? 0 : SFDNS_EAI_FAIL;
        resp_size(resp, 8);
        break;
    }
}
