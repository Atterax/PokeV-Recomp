// nifm:u / nifm:s / nifm:a (Network Interface Manager).
// Opt-in via net_is_enabled(): when disabled, reports offline state and coherent network errors.
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "net_common.h"

#ifdef _WIN32
#include <iphlpapi.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif

#define NIFM_ERR_NO_INTERNET MAKE_RESULT(110, 280)
#define NIFM_ERR_CANCELLED   MAKE_RESULT(110, 281)

typedef struct {
    uint8_t ip_is_automatic;
    uint32_t ip;       // network byte order (in_addr.s_addr)
    uint32_t mask;     // network byte order
    uint32_t gateway;  // network byte order
    uint8_t dns_is_automatic;
    uint32_t dns1;     // network byte order
    uint32_t dns2;     // network byte order (0 allowed when host has a single DNS)
} NifmIpConfigInfo;

typedef struct {
    const char *name;
    uint32_t flags;
    uint32_t ip;       // network byte order
    uint32_t mask;     // network byte order
} NifmIfAddr;

#ifdef NEXTENDO_AUTH_TESTING
#define NIFM_TESTABLE
#else
#define NIFM_TESTABLE static
#endif

// Reject unspecified (0/8), loopback (127/8), link-local APIPA (169.254/16), and multicast/reserved (>= 224/4).
static bool nifm_ipv4_is_usable(uint32_t ip_be) {
    uint32_t h = ntohl(ip_be);
    uint32_t first = h >> 24;
    if (first == 0 || first == 127 || first >= 224) return false;
    if ((h >> 16) == 0xA9FEu) return false;
    return true;
}

// Gateway/DNS addresses cannot be unspecified, loopback, or multicast/reserved (link-local gateways are allowed).
static bool nifm_ipv4_peer_is_usable(uint32_t ip_be) {
    uint32_t h = ntohl(ip_be);
    uint32_t first = h >> 24;
    return first != 0 && first != 127 && first < 224;
}

// Contiguous non-zero CIDR netmask (leading 1 bits followed by trailing 0 bits).
static bool nifm_ipv4_mask_is_valid(uint32_t mask_be) {
    uint32_t h = ntohl(mask_be);
    if (h == 0) return false;
    uint32_t inv = ~h;
    return (inv & (inv + 1u)) == 0;
}

NIFM_TESTABLE bool nifm_ip_config_is_valid(const NifmIpConfigInfo *cfg) {
    if (!cfg) return false;
    if (!nifm_ipv4_is_usable(cfg->ip)) return false;
    if (!nifm_ipv4_mask_is_valid(cfg->mask)) return false;
    if (!nifm_ipv4_peer_is_usable(cfg->gateway)) return false;
    if (!nifm_ipv4_peer_is_usable(cfg->dns1)) return false;
    if (cfg->dns2 != 0 && !nifm_ipv4_peer_is_usable(cfg->dns2)) return false;
    return true;
}

// Parse Linux /proc/net/route text to find the best active default IPv4 route (lowest metric, RTF_UP|RTF_GATEWAY).
NIFM_TESTABLE bool nifm_parse_proc_route_text(const char *text, char *out_iface, size_t iface_sz, uint32_t *out_gw) {
    if (!text || !out_iface || iface_sz == 0 || !out_gw) return false;
    bool found = false;
    unsigned long best_metric = ULONG_MAX;
    char best_iface[64] = {0};
    uint32_t best_gw = 0;

    const char *p = text;
    bool first_line = true;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (!first_line && len > 0) {
            char line[256];
            if (len >= sizeof line) len = sizeof(line) - 1;
            memcpy(line, p, len);
            line[len] = '\0';

            char iface[64];
            unsigned long dest = 0, gw = 0, flags = 0, refcnt = 0, use = 0, metric = 0, mask = 0;
            if (sscanf(line, "%63s %lx %lx %lx %lu %lu %lu %lx",
                       iface, &dest, &gw, &flags, &refcnt, &use, &metric, &mask) == 8) {
                // RTF_UP (0x1) | RTF_GATEWAY (0x2), default route Destination=0 Mask=0.
                // /proc/net/route prints __be32 as a host-order hex integer, so (uint32_t)gw is in_addr.s_addr.
                if (dest == 0 && mask == 0 && (flags & 0x3ul) == 0x3ul) {
                    uint32_t gw_be = (uint32_t)gw;
                    if (nifm_ipv4_peer_is_usable(gw_be) && (!found || metric < best_metric)) {
                        found = true;
                        best_metric = metric;
                        best_gw = gw_be;
                        snprintf(best_iface, sizeof best_iface, "%s", iface);
                    }
                }
            }
        }
        first_line = false;
        if (!nl) break;
        p = nl + 1;
    }
    if (!found) return false;
    snprintf(out_iface, iface_sz, "%s", best_iface);
    *out_gw = best_gw;
    return true;
}

// Select the usable IPv4 address + subnet mask on the routed interface (preferring the gateway's subnet).
NIFM_TESTABLE bool nifm_select_iface_ipv4(const NifmIfAddr *addrs, size_t naddrs, const char *route_iface,
                                          uint32_t gateway, uint32_t *out_ip, uint32_t *out_mask) {
    if (!addrs || naddrs == 0 || !route_iface || !route_iface[0] || !out_ip || !out_mask) return false;
    if (!nifm_ipv4_peer_is_usable(gateway)) return false;

    bool have_fallback = false;
    uint32_t fb_ip = 0, fb_mask = 0;
#ifndef _WIN32
    const uint32_t need_flags = IFF_UP | IFF_RUNNING;
    const uint32_t bad_flags = IFF_LOOPBACK;
#else
    const uint32_t need_flags = 0x1u | 0x40u;
    const uint32_t bad_flags = 0x8u;
#endif

    for (size_t i = 0; i < naddrs; i++) {
        const NifmIfAddr *a = &addrs[i];
        if (!a->name || strcmp(a->name, route_iface) != 0) continue;
        if ((a->flags & need_flags) != need_flags || (a->flags & bad_flags) != 0) continue;
        if (!nifm_ipv4_is_usable(a->ip) || !nifm_ipv4_mask_is_valid(a->mask)) continue;
        if ((a->ip & a->mask) == (gateway & a->mask)) {
            *out_ip = a->ip;
            *out_mask = a->mask;
            return true;
        }
        if (!have_fallback) {
            have_fallback = true;
            fb_ip = a->ip;
            fb_mask = a->mask;
        }
    }
    if (!have_fallback) return false;
    *out_ip = fb_ip;
    *out_mask = fb_mask;
    return true;
}

// Parse resolv.conf-style text for up to two unique non-loopback IPv4 nameservers (skips 127.0.0.53 stubs & IPv6).
NIFM_TESTABLE int nifm_parse_resolv_text(const char *text, uint32_t *out_dns1, uint32_t *out_dns2) {
    if (!text || !out_dns1 || !out_dns2) return 0;
    *out_dns1 = 0;
    *out_dns2 = 0;
    int count = 0;
    const char *p = text;
    while (*p && count < 2) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        const char *s = p, *end = p + len;
        while (s < end && (*s == ' ' || *s == '\t')) s++;
        if (s < end && *s != '#' && *s != ';') {
            static const char kw[] = "nameserver";
            size_t kwlen = sizeof(kw) - 1;
            if ((size_t)(end - s) > kwlen && memcmp(s, kw, kwlen) == 0 &&
                (s[kwlen] == ' ' || s[kwlen] == '\t')) {
                s += kwlen;
                while (s < end && (*s == ' ' || *s == '\t')) s++;
                const char *tok = s;
                while (s < end && !isspace((unsigned char)*s) && *s != '#' && *s != ';') s++;
                size_t tlen = (size_t)(s - tok);
                if (tlen > 0 && tlen < 64) {
                    char buf[64];
                    memcpy(buf, tok, tlen);
                    buf[tlen] = '\0';
                    struct in_addr ia;
                    if (inet_pton(AF_INET, buf, &ia) == 1 && nifm_ipv4_peer_is_usable(ia.s_addr)) {
                        if (count == 0) {
                            *out_dns1 = ia.s_addr;
                            count = 1;
                        } else if (ia.s_addr != *out_dns1) {
                            *out_dns2 = ia.s_addr;
                            count = 2;
                        }
                    }
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return count;
}

#ifndef _WIN32
static char *nifm_read_small_file(const char *path, size_t max_bytes) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    for (;;) {
        if (len + 1 >= cap) {
            if (cap >= max_bytes) break;
            size_t ncap = cap * 2;
            if (ncap > max_bytes) ncap = max_bytes;
            char *nb = realloc(buf, ncap);
            if (!nb) {
                free(buf);
                fclose(f);
                return NULL;
            }
            buf = nb;
            cap = ncap;
        }
        size_t n = fread(buf + len, 1, cap - len - 1, f);
        len += n;
        if (n == 0) break;
    }
    fclose(f);
    buf[len] = '\0';
    return buf;
}
#endif

static bool nifm_query_host_ip_config_os(NifmIpConfigInfo *out) {
    memset(out, 0, sizeof *out);
#ifdef _WIN32
    // Load iphlpapi.dll dynamically so Windows builds do not require extra link libraries.
    typedef ULONG (WINAPI *GetAdaptersAddressesFn)(ULONG, ULONG, PVOID, PIP_ADAPTER_ADDRESSES, PULONG);
    HMODULE hmod = LoadLibraryA("iphlpapi.dll");
    if (!hmod) return false;
    GetAdaptersAddressesFn pGetAdapters =
        (GetAdaptersAddressesFn)(void *)GetProcAddress(hmod, "GetAdaptersAddresses");
    if (!pGetAdapters) {
        FreeLibrary(hmod);
        return false;
    }
    ULONG flags = GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_INCLUDE_PREFIX;
    ULONG buf_sz = 16384;
    PIP_ADAPTER_ADDRESSES addrs = NULL;
    ULONG ret = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 3 && ret == ERROR_BUFFER_OVERFLOW; tries++) {
        free(addrs);
        addrs = (PIP_ADAPTER_ADDRESSES)malloc(buf_sz);
        if (!addrs) {
            FreeLibrary(hmod);
            return false;
        }
        ret = pGetAdapters(AF_INET, flags, NULL, addrs, &buf_sz);
    }
    bool ok = false;
    if (ret == NO_ERROR) {
        for (PIP_ADAPTER_ADDRESSES aa = addrs; aa && !ok; aa = aa->Next) {
            if (aa->OperStatus != IfOperStatusUp || aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            uint32_t gw = 0;
            for (PIP_ADAPTER_GATEWAY_ADDRESS_LH g = aa->FirstGatewayAddress; g; g = g->Next) {
                if (g->Address.lpSockaddr && g->Address.lpSockaddr->sa_family == AF_INET) {
                    uint32_t cand = ((const struct sockaddr_in *)g->Address.lpSockaddr)->sin_addr.s_addr;
                    if (nifm_ipv4_peer_is_usable(cand)) { gw = cand; break; }
                }
            }
            if (!gw) continue;

            uint32_t ip = 0, mask = 0;
            uint32_t fb_ip = 0, fb_mask = 0;
            for (PIP_ADAPTER_UNICAST_ADDRESS u = aa->FirstUnicastAddress; u; u = u->Next) {
                if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
                uint32_t cand_ip = ((const struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr;
                if (!nifm_ipv4_is_usable(cand_ip)) continue;
                uint8_t plen = u->OnLinkPrefixLength;
                if (plen == 0 || plen > 32) continue;
                uint32_t cand_mask = htonl(plen == 32 ? 0xffffffffu : (~0u << (32u - plen)));
                if ((cand_ip & cand_mask) == (gw & cand_mask)) {
                    ip = cand_ip;
                    mask = cand_mask;
                    break;
                }
                if (!fb_ip) { fb_ip = cand_ip; fb_mask = cand_mask; }
            }
            if (!ip && fb_ip) { ip = fb_ip; mask = fb_mask; }
            if (!ip || !mask) continue;

            uint32_t dns1 = 0, dns2 = 0;
            for (PIP_ADAPTER_DNS_SERVER_ADDRESS d = aa->FirstDnsServerAddress; d && !dns2; d = d->Next) {
                if (!d->Address.lpSockaddr || d->Address.lpSockaddr->sa_family != AF_INET) continue;
                uint32_t cand = ((const struct sockaddr_in *)d->Address.lpSockaddr)->sin_addr.s_addr;
                if (!nifm_ipv4_peer_is_usable(cand)) continue;
                if (!dns1) dns1 = cand;
                else if (cand != dns1) dns2 = cand;
            }
            if (!dns1) dns1 = gw;

            out->ip_is_automatic = 1;
            out->ip = ip;
            out->mask = mask;
            out->gateway = gw;
            out->dns_is_automatic = 1;
            out->dns1 = dns1;
            out->dns2 = dns2;
            ok = nifm_ip_config_is_valid(out);
        }
    }
    free(addrs);
    FreeLibrary(hmod);
    return ok;
#elif defined(__linux__)
    char *route_txt = nifm_read_small_file("/proc/net/route", 65536);
    if (!route_txt) return false;
    char route_iface[64] = {0};
    uint32_t gw = 0;
    bool has_route = nifm_parse_proc_route_text(route_txt, route_iface, sizeof route_iface, &gw);
    free(route_txt);
    if (!has_route) return false;

    struct ifaddrs *iflist = NULL;
    if (getifaddrs(&iflist) != 0 || !iflist) return false;
    size_t n = 0;
    for (struct ifaddrs *it = iflist; it; it = it->ifa_next) {
        if (it->ifa_name && it->ifa_addr && it->ifa_netmask &&
            it->ifa_addr->sa_family == AF_INET && it->ifa_netmask->sa_family == AF_INET) {
            n++;
        }
    }
    NifmIfAddr *list = n ? (NifmIfAddr *)calloc(n, sizeof *list) : NULL;
    bool has_ip = false;
    uint32_t ip = 0, mask = 0;
    if (list) {
        size_t k = 0;
        for (struct ifaddrs *it = iflist; it && k < n; it = it->ifa_next) {
            if (it->ifa_name && it->ifa_addr && it->ifa_netmask &&
                it->ifa_addr->sa_family == AF_INET && it->ifa_netmask->sa_family == AF_INET) {
                list[k].name = it->ifa_name;
                list[k].flags = it->ifa_flags;
                list[k].ip = ((const struct sockaddr_in *)it->ifa_addr)->sin_addr.s_addr;
                list[k].mask = ((const struct sockaddr_in *)it->ifa_netmask)->sin_addr.s_addr;
                k++;
            }
        }
        has_ip = nifm_select_iface_ipv4(list, k, route_iface, gw, &ip, &mask);
        free(list);
    }
    freeifaddrs(iflist);
    if (!has_ip) return false;

    uint32_t dns1 = 0, dns2 = 0;
    int ndns = 0;
    char *resolv_txt = nifm_read_small_file("/etc/resolv.conf", 16384);
    if (resolv_txt) {
        ndns = nifm_parse_resolv_text(resolv_txt, &dns1, &dns2);
        free(resolv_txt);
    }
    // systemd-resolved hosts point /etc/resolv.conf to 127.0.0.53; read the real upstream list when needed.
    if (ndns == 0) {
        char *sd_txt = nifm_read_small_file("/run/systemd/resolve/resolv.conf", 16384);
        if (sd_txt) {
            ndns = nifm_parse_resolv_text(sd_txt, &dns1, &dns2);
            free(sd_txt);
        }
    }
    // If only a local stub resolver exists without an upstream file, fall back to the active LAN gateway.
    if (ndns == 0) dns1 = gw;

    out->ip_is_automatic = 1;
    out->ip = ip;
    out->mask = mask;
    out->gateway = gw;
    out->dns_is_automatic = 1;
    out->dns1 = dns1;
    out->dns2 = dns2;
    return nifm_ip_config_is_valid(out);
#else
    // Other POSIX (macOS/BSD): pick first active non-loopback IPv4 interface + /etc/resolv.conf DNS.
    struct ifaddrs *iflist = NULL;
    if (getifaddrs(&iflist) != 0 || !iflist) return false;
    uint32_t ip = 0, mask = 0;
    for (struct ifaddrs *it = iflist; it; it = it->ifa_next) {
        if (!it->ifa_addr || !it->ifa_netmask || it->ifa_addr->sa_family != AF_INET ||
            it->ifa_netmask->sa_family != AF_INET)
            continue;
        if ((it->ifa_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING) || (it->ifa_flags & IFF_LOOPBACK))
            continue;
        uint32_t cip = ((const struct sockaddr_in *)it->ifa_addr)->sin_addr.s_addr;
        uint32_t cmask = ((const struct sockaddr_in *)it->ifa_netmask)->sin_addr.s_addr;
        if (nifm_ipv4_is_usable(cip) && nifm_ipv4_mask_is_valid(cmask)) {
            ip = cip;
            mask = cmask;
            break;
        }
    }
    freeifaddrs(iflist);
    if (!ip || !mask) return false;

    uint32_t dns1 = 0, dns2 = 0;
    char *resolv_txt = nifm_read_small_file("/etc/resolv.conf", 16384);
    if (resolv_txt) {
        nifm_parse_resolv_text(resolv_txt, &dns1, &dns2);
        free(resolv_txt);
    }
    // Derive gateway only if DNS is on the same subnet; otherwise fail instead of fabricating an address.
    uint32_t gw = (dns1 && ((dns1 & mask) == (ip & mask))) ? dns1 : 0;
    out->ip_is_automatic = 1;
    out->ip = ip;
    out->mask = mask;
    out->gateway = gw;
    out->dns_is_automatic = 1;
    out->dns1 = dns1;
    out->dns2 = dns2;
    return nifm_ip_config_is_valid(out);
#endif
}

#ifdef NEXTENDO_AUTH_TESTING
typedef bool (*NifmIpConfigProviderFn)(NifmIpConfigInfo *out);
static NifmIpConfigProviderFn g_nifm_ip_config_provider = NULL;
void nifm_set_ip_config_provider_for_test(NifmIpConfigProviderFn fn) { g_nifm_ip_config_provider = fn; }
#endif

static bool nifm_get_host_ip_config(NifmIpConfigInfo *out) {
#ifdef NEXTENDO_AUTH_TESTING
    if (g_nifm_ip_config_provider) return g_nifm_ip_config_provider(out);
#endif
    return nifm_query_host_ip_config_os(out);
}

enum {
    NIFM_REQ_NOT_SUBMITTED = 0,
    NIFM_REQ_ERROR = 1,
    NIFM_REQ_PENDING = 2,
    NIFM_REQ_SUCCEEDED = 3,
};

typedef struct {
    uint32_t state;
    uint32_t ev0_w, ev0_r;
    uint32_t ev1_w, ev1_r;
    KEvent *ev0, *ev1;
} NifmRequest;

static void nifm_request_close(Service *s) {
    free(s->state);
    s->state = NULL;
}

static void nifm_signal_req(NifmRequest *r) {
    pthread_mutex_lock(&g_klock);
    if (r->ev0) kernel_signal(r->ev0);
    pthread_mutex_unlock(&g_klock);
}

static void nifm_request(Service *s, IpcReq *req, IpcResp *resp) {
    NifmRequest *r = (NifmRequest *)s->state;
    if (net_trace_enabled()) LOG("[nifm] IRequest cmd %u (enabled=%d)\n", req->cmd, net_is_enabled());
    switch (req->cmd) {
    case 0:  // GetRequestState
        OUT(uint32_t, 0) = r->state;
        resp_size(resp, 4);
        break;
    case 1:  // GetResult
        resp->result = (r->state == NIFM_REQ_SUCCEEDED && net_is_enabled()) ? 0 : NIFM_ERR_NO_INTERNET;
        break;
    case 2:  // GetSystemEventReadableHandles
        resp->copy_handles[resp->ncopy++] = r->ev0_r;
        resp->copy_handles[resp->ncopy++] = r->ev1_r;
        break;
    case 3:  // Cancel
        r->state = NIFM_REQ_ERROR;
        nifm_signal_req(r);
        break;
    case 4:  // Submit
        r->state = net_is_enabled() ? NIFM_REQ_SUCCEEDED : NIFM_REQ_ERROR;
        nifm_signal_req(r);
        break;
    case 5:  // SetRequirement
    case 6:  // SetRequirementPreset
    case 11: // SetConnectionConfirmationOption
    case 12: // SetPersistent
        break;
    case 21: // GetAppletInfo: no library applet to launch (return error instead of ok+zeros)
        resp->result = NIFM_ERR_NO_INTERNET;
        break;
    default:
        LOG("[nifm] IRequest unhandled cmd %u\n", req->cmd);
        resp_size(resp, 0x10);
        break;
    }
}

static Service *new_nifm_request(void) {
    NifmRequest *r = calloc(1, sizeof *r);
    r->state = NIFM_REQ_NOT_SUBMITTED;
    r->ev0 = kernel_create_event_pair(&r->ev0_w, &r->ev0_r);
    r->ev1 = kernel_create_event_pair(&r->ev1_w, &r->ev1_r);
    Service *s = service_new("nifm:IRequest", nifm_request, r);
    s->on_close = nifm_request_close;
    return s;
}

static void nifm_scan_request(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (net_trace_enabled()) LOG("[nifm] IScanRequest cmd %u (enabled=%d)\n", req->cmd, net_is_enabled());
    switch (req->cmd) {
    case 0:  // Submit
        if (!net_is_enabled()) resp->result = NIFM_ERR_NO_INTERNET;
        break;
    case 1:  // IsProcessing
        OUT(uint8_t, 0) = 0;
        resp_size(resp, 1);
        break;
    case 2:  // GetResult
        resp->result = net_is_enabled() ? 0 : NIFM_ERR_NO_INTERNET;
        break;
    case 3: {  // GetSystemEventReadableHandle
        uint32_t w, r;
        KEvent *ev = kernel_create_event_pair(&w, &r);
        pthread_mutex_lock(&g_klock);
        kernel_signal(ev);
        pthread_mutex_unlock(&g_klock);
        resp->copy_handles[resp->ncopy++] = r;
        break;
    }
    default:
        resp_size(resp, 0x10);
        break;
    }
}

static void nifm_general(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    bool on = net_is_enabled();
    if (net_trace_enabled()) LOG("[nifm] IGeneralService cmd %u (enabled=%d)\n", req->cmd, on);
    switch (req->cmd) {
    case 1:  // GetClientId
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    case 2:  // CreateScanRequest
        ipc_return_object(resp, service_new("nifm:IScanRequest", nifm_scan_request, NULL));
        break;
    case 4:  // CreateRequest(s32 requirement preset)
        ipc_return_object(resp, new_nifm_request());
        break;
    case 5: {  // GetCurrentNetworkProfile (0x17c bytes in out_buf)
        if (!on) { resp->result = NIFM_ERR_NO_INTERNET; break; }
        IpcBuf *b = out_buf(req, 0);
        if (b && b->addr && b->size) memset((void *)(uintptr_t)b->addr, 0, b->size);
        break;
    }
    case 15: {  // GetCurrentIpConfigInfo -> Out<IpAddressSetting (13 B)> + Out<DnsSetting (9 B)> = 22 B raw
        if (!on) {
            resp->result = NIFM_ERR_NO_INTERNET;
            break;
        }
        NifmIpConfigInfo cfg;
        memset(&cfg, 0, sizeof cfg);
        if (!nifm_get_host_ip_config(&cfg) || !nifm_ip_config_is_valid(&cfg)) {
            if (net_trace_enabled()) LOG("[nifm] GetCurrentIpConfigInfo: no valid host IPv4 config\n");
            resp->result = NIFM_ERR_NO_INTERNET;
            break;
        }
        // Exact CMIF raw layout verified in Violet 4.0.0 sdk (f_700835fb14 / f_7008362090):
        //   [0]      IpAddressSetting.is_automatic (u8)
        //   [1..4]   IpAddressSetting.current_ip   (in_addr, network byte order)
        //   [5..8]   IpAddressSetting.subnet_mask  (in_addr, network byte order)
        //   [9..12]  IpAddressSetting.gateway      (in_addr, network byte order)
        //   [13]     DnsSetting.is_automatic       (u8)
        //   [14..17] DnsSetting.dns1               (in_addr, network byte order)
        //   [18..21] DnsSetting.dns2               (in_addr, network byte order)
        resp->data[0] = cfg.ip_is_automatic ? 1 : 0;
        memcpy(resp->data + 1, &cfg.ip, 4);
        memcpy(resp->data + 5, &cfg.mask, 4);
        memcpy(resp->data + 9, &cfg.gateway, 4);
        resp->data[13] = cfg.dns_is_automatic ? 1 : 0;
        memcpy(resp->data + 14, &cfg.dns1, 4);
        memcpy(resp->data + 18, &cfg.dns2, 4);
        resp_size(resp, 22);
        if (net_trace_enabled()) {
            LOG("[nifm] GetCurrentIpConfigInfo: ok (22 bytes, dns2=%d)\n", cfg.dns2 != 0 ? 1 : 0);
        }
        break;
    }
    case 18:  // GetCurrentIpAddress -> u32 IPv4
        if (!on) {
            resp->result = NIFM_ERR_NO_INTERNET;
        } else {
            OUT(uint32_t, 0) = htonl(0x7F000001u);  // 127.0.0.1 fallback if not queried
            resp_size(resp, 4);
        }
        break;
    case 21:  // GetInternetConnectionStatus -> {u8 type, u8 wifi_strength, u8 state}
        OUT(uint8_t, 0) = on ? 2 : 0;  // 2 = Ethernet, 0 = None
        OUT(uint8_t, 1) = on ? 3 : 0;  // strength
        OUT(uint8_t, 2) = on ? 2 : 0;  // 2 = Connected (Internet), 0 = Offline
        resp_size(resp, 4);
        break;
    case 26:  // IsAnyInternetRequestAccepted(ClientId)
        OUT(uint8_t, 0) = on ? 1 : 0;
        resp_size(resp, 1);
        break;
    case 28:  // IsEthernetCommunicationEnabled
        OUT(uint8_t, 0) = on ? 1 : 0;
        resp_size(resp, 1);
        break;
    case 34:  // IsAnyForegroundRequestAccepted
        OUT(uint8_t, 0) = on ? 1 : 0;
        resp_size(resp, 1);
        break;
    default:
        LOG("[nifm] IGeneralService unhandled cmd %u (enabled=%d)\n", req->cmd, on);
        resp_size(resp, 0x10);
        break;
    }
}

static void nifm_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (net_trace_enabled()) LOG("[nifm] %s cmd %u\n", s->name, req->cmd);
    if (req->cmd == 4 || req->cmd == 5) {  // CreateGeneralServiceOld / CreateGeneralService
        ipc_return_object(resp, service_new("nifm:IGeneralService", nifm_general, NULL));
    } else {
        LOG("[nifm] %s unhandled cmd %u\n", s->name, req->cmd);
        resp_size(resp, 0x10);
    }
}

SERVICE("nifm:u", nifm_u) { nifm_root(s, req, resp); }
SERVICE("nifm:s", nifm_s) { nifm_root(s, req, resp); }
SERVICE("nifm:a", nifm_a) { nifm_root(s, req, resp); }
