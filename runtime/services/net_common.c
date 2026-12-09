// Shared network configuration, hostname redirect rules, and Switch (FreeBSD) <-> host socket/errno translation.
#include "net_common.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../settings.h"
#include "nextendo_experiment.h"

static pthread_mutex_t g_net_state_lock = PTHREAD_MUTEX_INITIALIZER;

bool net_is_enabled(void) {
    const char *e = getenv("LARECOMP_NET_ENABLED");
    if (e && *e) return atoi(e) != 0;
    return __atomic_load_n(&g_settings.net_enabled, __ATOMIC_ACQUIRE);
}

void net_set_enabled(bool enabled) {
    pthread_mutex_lock(&g_net_state_lock);
    __atomic_store_n(&g_settings.net_enabled, enabled, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_net_state_lock);
}

bool net_commit_begin(void) {
    pthread_mutex_lock(&g_net_state_lock);
    if (!net_is_enabled()) {
        pthread_mutex_unlock(&g_net_state_lock);
        return false;
    }
    return true;
}

void net_commit_end(void) {
    pthread_mutex_unlock(&g_net_state_lock);
}

bool net_trace_enabled(void) {
    const char *e = getenv("LARECOMP_NET_TRACE");
    return e && *e && atoi(e) != 0;
}

const char *net_redirect_target(void) {
    const char *e = getenv("LARECOMP_NET_REDIRECT_HOST");
    if (e && *e) return e;
    return g_settings.net_redirect_host;
}

const char *net_ca_path(void) {
    const char *e = getenv("LARECOMP_NET_CA_FILE");
    if (e && *e) return e;
    return g_settings.net_ca_file;
}

static bool ends_with_ci(const char *s, const char *suffix) {
    size_t sl = strlen(s), sufl = strlen(suffix);
    if (sl < sufl) return false;
    const char *p = s + (sl - sufl);
    for (size_t i = 0; i < sufl; i++) {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)suffix[i])) return false;
    }
    return true;
}

static bool is_redirectable_nintendo_host(const char *host) {
    if (!host || !*host) return false;
    static const char *const suffixes[] = {
        ".npln.nintendo.net",
        ".baas.nintendo.com",
        ".dauth.nintendo.net",
        ".dragons.nintendo.net",
        ".nintendo.net",
        ".nintendowifi.net",
    };
    for (size_t i = 0; i < sizeof suffixes / sizeof *suffixes; i++) {
        if (ends_with_ci(host, suffixes[i])) return true;
        // exact match without leading dot
        if (!strcasecmp(host, suffixes[i] + 1)) return true;
    }
    return false;
}

bool net_redirect_hostname(const char *host, char *out, size_t out_sz) {
    if (!out || !out_sz) return false;
    if (!host || !*host) {
        out[0] = 0;
        return false;
    }
    // (LARECOMP_NEXTENDO_EXPERIMENT: the launcher's network-config hosts, nncs2-* to the NAT host - set only then)
    if (net_is_enabled() && nxe_network_active() && nxe_redirect(host, out, out_sz)) return true;
    if (net_is_enabled()) {
        const char *target = net_redirect_target();
        if (target && *target && is_redirectable_nintendo_host(host)) {
            snprintf(out, out_sz, "%s", target);
            return true;
        }
    }
    snprintf(out, out_sz, "%s", host);
    return false;
}

void net_platform_init(void) {
#ifdef _WIN32
    static int inited = 0;
    if (!inited) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        inited = 1;
    }
#endif
}

int net_host_err_to_bsd(int err, bool is_connect) {
    if (err == 0) return BSD_OK;
#ifdef _WIN32
    switch (err) {
    case WSAEINTR: return BSD_EINTR;
    case WSAEBADF: return BSD_EBADF;
    case WSAEACCES: return BSD_EACCES;
    case WSAEFAULT: return BSD_EFAULT;
    case WSAEINVAL: return BSD_EINVAL;
    case WSAEMFILE: return BSD_EMFILE;
    case WSAEWOULDBLOCK: return is_connect ? BSD_EINPROGRESS : BSD_EWOULDBLOCK;
    case WSAEINPROGRESS: return BSD_EINPROGRESS;
    case WSAEALREADY: return BSD_EALREADY;
    case WSAENOTSOCK: return BSD_ENOTSOCK;
    case WSAEMSGSIZE: return BSD_EMSGSIZE;
    case WSAEPROTOTYPE: return BSD_EPROTOTYPE;
    case WSAENOPROTOOPT: return BSD_ENOPROTOOPT;
    case WSAEPROTONOSUPPORT: return BSD_EPROTONOSUPPORT;
    case WSAEOPNOTSUPP: return BSD_EOPNOTSUPP;
    case WSAEAFNOSUPPORT: return BSD_EAFNOSUPPORT;
    case WSAEADDRINUSE: return BSD_EADDRINUSE;
    case WSAEADDRNOTAVAIL: return BSD_EADDRNOTAVAIL;
    case WSAENETDOWN: return BSD_ENETDOWN;
    case WSAENETUNREACH: return BSD_ENETUNREACH;
    case WSAECONNABORTED: return BSD_ECONNABORTED;
    case WSAECONNRESET: return BSD_ECONNRESET;
    case WSAENOBUFS: return BSD_ENOBUFS;
    case WSAEISCONN: return BSD_EISCONN;
    case WSAENOTCONN: return BSD_ENOTCONN;
    case WSAESHUTDOWN: return BSD_ESHUTDOWN;
    case WSAETIMEDOUT: return BSD_ETIMEDOUT;
    case WSAECONNREFUSED: return BSD_ECONNREFUSED;
    case WSAEHOSTDOWN: return BSD_EHOSTDOWN;
    case WSAEHOSTUNREACH: return BSD_EHOSTUNREACH;
    default: return BSD_EINVAL;
    }
#else
    (void)is_connect;
    switch (err) {
    case EPERM: return BSD_EPERM;
    case ENOENT: return BSD_ENOENT;
    case EINTR: return BSD_EINTR;
    case EIO: return BSD_EIO;
    case EBADF: return BSD_EBADF;
    case ENOMEM: return BSD_ENOMEM;
    case EACCES: return BSD_EACCES;
    case EFAULT: return BSD_EFAULT;
    case EINVAL: return BSD_EINVAL;
    case EMFILE: return BSD_EMFILE;
    case EPIPE: return BSD_EPIPE;
#if EAGAIN != EWOULDBLOCK
    case EWOULDBLOCK:
#endif
    case EAGAIN: return BSD_EAGAIN;
    case EINPROGRESS: return BSD_EINPROGRESS;
    case EALREADY: return BSD_EALREADY;
    case ENOTSOCK: return BSD_ENOTSOCK;
    case EMSGSIZE: return BSD_EMSGSIZE;
    case EPROTOTYPE: return BSD_EPROTOTYPE;
    case ENOPROTOOPT: return BSD_ENOPROTOOPT;
    case EPROTONOSUPPORT: return BSD_EPROTONOSUPPORT;
    case EOPNOTSUPP: return BSD_EOPNOTSUPP;
    case EAFNOSUPPORT: return BSD_EAFNOSUPPORT;
    case EADDRINUSE: return BSD_EADDRINUSE;
    case EADDRNOTAVAIL: return BSD_EADDRNOTAVAIL;
    case ENETDOWN: return BSD_ENETDOWN;
    case ENETUNREACH: return BSD_ENETUNREACH;
    case ECONNABORTED: return BSD_ECONNABORTED;
    case ECONNRESET: return BSD_ECONNRESET;
    case ENOBUFS: return BSD_ENOBUFS;
    case EISCONN: return BSD_EISCONN;
    case ENOTCONN: return BSD_ENOTCONN;
    case ESHUTDOWN: return BSD_ESHUTDOWN;
    case ETIMEDOUT: return BSD_ETIMEDOUT;
    case ECONNREFUSED: return BSD_ECONNREFUSED;
    case EHOSTDOWN: return BSD_EHOSTDOWN;
    case EHOSTUNREACH: return BSD_EHOSTUNREACH;
    case ENOSYS: return BSD_ENOSYS;
    default: return BSD_EINVAL;
    }
#endif
}

int net_last_bsd_errno(bool is_connect) {
#ifdef _WIN32
    return net_host_err_to_bsd(WSAGetLastError(), is_connect);
#else
    return net_host_err_to_bsd(errno, is_connect);
#endif
}

int net_bsd_domain_to_host(int domain) {
    switch (domain) {
    case BSD_AF_UNSPEC: return AF_UNSPEC;
    case BSD_AF_INET: return AF_INET;
    case BSD_AF_INET6: return AF_INET6;
    default: return -1;
    }
}

int net_bsd_type_to_host(int type) {
    switch (type & 0xf) {
    case BSD_SOCK_STREAM: return SOCK_STREAM;
    case BSD_SOCK_DGRAM: return SOCK_DGRAM;
    case BSD_SOCK_RAW: return SOCK_RAW;
    default: return -1;
    }
}

int net_bsd_sockaddr_to_host(const void *bsd_addr, size_t bsd_len, struct sockaddr_storage *out, socklen_t *out_len) {
    if (!bsd_addr || bsd_len < 2 || !out || !out_len) return -1;
    memset(out, 0, sizeof *out);
    const uint8_t *raw = (const uint8_t *)bsd_addr;
    uint8_t fam = raw[1];
    if (fam == BSD_AF_INET && bsd_len >= sizeof(BsdSockAddrIn)) {
        const BsdSockAddrIn *in = (const BsdSockAddrIn *)bsd_addr;
        struct sockaddr_in *dst = (struct sockaddr_in *)out;
        dst->sin_family = AF_INET;
        dst->sin_port = in->sin_port;
        dst->sin_addr.s_addr = in->sin_addr;
        *out_len = sizeof *dst;
        return 0;
    }
    if (fam == BSD_AF_INET6 && bsd_len >= sizeof(BsdSockAddrIn6)) {
        const BsdSockAddrIn6 *in6 = (const BsdSockAddrIn6 *)bsd_addr;
        struct sockaddr_in6 *dst6 = (struct sockaddr_in6 *)out;
        dst6->sin6_family = AF_INET6;
        dst6->sin6_port = in6->sin6_port;
        dst6->sin6_flowinfo = in6->sin6_flowinfo;
        memcpy(&dst6->sin6_addr, in6->sin6_addr, 16);
        dst6->sin6_scope_id = in6->sin6_scope_id;
        *out_len = sizeof *dst6;
        return 0;
    }
    return -1;
}

int net_host_sockaddr_to_bsd(const struct sockaddr *sa, socklen_t sa_len, void *out, size_t out_cap, uint32_t *out_len) {
    if (!sa || !out || !out_len) return -1;
    if (sa->sa_family == AF_INET && sa_len >= (socklen_t)sizeof(struct sockaddr_in)) {
        if (out_cap < sizeof(BsdSockAddrIn)) return -1;
        const struct sockaddr_in *src = (const struct sockaddr_in *)sa;
        BsdSockAddrIn *dst = (BsdSockAddrIn *)out;
        memset(dst, 0, sizeof *dst);
        dst->sin_len = sizeof *dst;
        dst->sin_family = BSD_AF_INET;
        dst->sin_port = src->sin_port;
        dst->sin_addr = src->sin_addr.s_addr;
        *out_len = sizeof *dst;
        return 0;
    }
    if (sa->sa_family == AF_INET6 && sa_len >= (socklen_t)sizeof(struct sockaddr_in6)) {
        if (out_cap < sizeof(BsdSockAddrIn6)) return -1;
        const struct sockaddr_in6 *src6 = (const struct sockaddr_in6 *)sa;
        BsdSockAddrIn6 *dst6 = (BsdSockAddrIn6 *)out;
        memset(dst6, 0, sizeof *dst6);
        dst6->sin6_len = sizeof *dst6;
        dst6->sin6_family = BSD_AF_INET6;
        dst6->sin6_port = src6->sin6_port;
        dst6->sin6_flowinfo = src6->sin6_flowinfo;
        memcpy(dst6->sin6_addr, &src6->sin6_addr, 16);
        dst6->sin6_scope_id = src6->sin6_scope_id;
        *out_len = sizeof *dst6;
        return 0;
    }
    return -1;
}

// ---- npln-reference (nextendo_experiment.h): which redirected service an address belongs to, for the stage
// diagnostics in bsd.c, and the "lost address" fallback. Addresses and classes only - never a host name in the log.
#include <pthread.h>
#include <strings.h>

NxeHostClass nxe_host_class(const char *host) {
    if (!host || !*host) return NXE_HOST_OTHER;
    if (!strncasecmp(host, "nncs1-", 6) || !strncasecmp(host, "nncs2-", 6)) return NXE_HOST_NCS;
    if (ends_with_ci(host, ".npln.srv.nintendo.net")) return NXE_HOST_NPLN;
    return is_redirectable_nintendo_host(host) ? NXE_HOST_NINTENDO : NXE_HOST_OTHER;
}

const char *nxe_host_class_name(NxeHostClass c) {
    switch (c) {
    case NXE_HOST_NPLN: return "npln-tenant";
    case NXE_HOST_NCS: return "ncs-nat";
    case NXE_HOST_NINTENDO: return "other-nintendo";
    default: return "unknown";
    }
}

typedef struct { NxeHostClass c; int family; uint8_t a[16]; } NxeAddr;
static NxeAddr g_addrs[16];
static int g_naddr, g_next;
static NxeAddr g_npln;  // the last NPLN tenant address (for the lost-address fallback)
// (NNCS table: diagnostics only - the NAT-check summary in bsd.c. Two limits, both on purpose. A datagram is attributed by
// its (family, IP, port) alone, so two servers resolved to the same IP and port (nncs1-* and nncs2-* pointed at one host)
// can't be told apart: the later registration wins and the summary shows the traffic under it. Distinct ports on one IP
// stay distinct. And the table is not cleared by the in-place reboot, like g_addrs above: the next GetAddrInfo of the
// nncs hosts overwrites its entries, and a stale one only labels datagrams to an address the game resolved before.)
typedef struct { NxeNncsServer srv; int family; uint16_t port; uint8_t a[16]; } NxeNncsAddr;
static NxeNncsAddr g_nncs_addrs[16];
static int g_nnncs, g_nncs_next;
static pthread_mutex_t g_addr_lock = PTHREAD_MUTEX_INITIALIZER;

static int addr_port_of(const void *sa, size_t len, int *family, uint16_t *port, uint8_t a[16]) {
    const struct sockaddr *s = (const struct sockaddr *)sa;
    if (!sa || len < sizeof(struct sockaddr)) return 0;
    memset(a, 0, 16);
    if (s->sa_family == AF_INET && len >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)sa;
        memcpy(a, &sin->sin_addr, 4);
        *family = AF_INET;
        if (port) *port = ntohs(sin->sin_port);
        return 1;
    }
    if (s->sa_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)sa;
        const uint8_t *b = (const uint8_t *)&sin6->sin6_addr;
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (port) *port = ntohs(sin6->sin6_port);
        if (!memcmp(b, mapped, 12)) { memcpy(a, b + 12, 4); *family = AF_INET; return 1; }  // (v4-mapped: compare as v4)
        memcpy(a, b, 16);
        *family = AF_INET6;
        return 1;
    }
    return 0;
}

static int addr_of(const void *sa, size_t len, int *family, uint8_t a[16]) {
    return addr_port_of(sa, len, family, NULL, a);
}

NxeNncsServer nxe_nncs_server(const char *host) {
    if (!host || !*host) return NXE_NNCS_NONE;
    if (!strncasecmp(host, "nncs1-", 6)) return NXE_NNCS_1;
    if (!strncasecmp(host, "nncs2-", 6)) return NXE_NNCS_2;
    return NXE_NNCS_NONE;
}

void nxe_note_nncs_resolved(NxeNncsServer srv, const void *sa, size_t len) {
    NxeNncsAddr e = {srv, 0, 0, {0}};
    if (srv == NXE_NNCS_NONE || !addr_port_of(sa, len, &e.family, &e.port, e.a)) return;
    pthread_mutex_lock(&g_addr_lock);
    int i;
    for (i = 0; i < g_nnncs; i++)
        if (g_nncs_addrs[i].family == e.family && g_nncs_addrs[i].port == e.port &&
            !memcmp(g_nncs_addrs[i].a, e.a, 16)) break;
    if (i == g_nnncs) {
        i = g_nnncs < (int)(sizeof g_nncs_addrs / sizeof *g_nncs_addrs)
                ? g_nnncs++
                : g_nncs_next++ % (int)(sizeof g_nncs_addrs / sizeof *g_nncs_addrs);
    }
    g_nncs_addrs[i] = e;
    pthread_mutex_unlock(&g_addr_lock);
}

NxeNncsServer nxe_nncs_of(const void *sa, size_t len) {
    int family = 0;
    uint16_t port = 0;
    uint8_t a[16];
    if (!addr_port_of(sa, len, &family, &port, a)) return NXE_NNCS_NONE;
    NxeNncsServer exact = NXE_NNCS_NONE, wild = NXE_NNCS_NONE;
    pthread_mutex_lock(&g_addr_lock);
    for (int i = 0; i < g_nnncs; i++) {
        if (g_nncs_addrs[i].family != family || memcmp(g_nncs_addrs[i].a, a, 16) != 0) continue;
        if (port && g_nncs_addrs[i].port == port) { exact = g_nncs_addrs[i].srv; break; }
        if (g_nncs_addrs[i].port == 0) wild = g_nncs_addrs[i].srv;
    }
    pthread_mutex_unlock(&g_addr_lock);
    return exact != NXE_NNCS_NONE ? exact : wild;
}

void nxe_nncs_reset(void) {
    pthread_mutex_lock(&g_addr_lock);
    g_nnncs = 0;
    g_nncs_next = 0;
    memset(g_nncs_addrs, 0, sizeof g_nncs_addrs);
    pthread_mutex_unlock(&g_addr_lock);
}

void nxe_note_resolved(NxeHostClass c, const void *sa, size_t len) {
    NxeAddr e = {c, 0, {0}};
    if (c == NXE_HOST_OTHER || !addr_of(sa, len, &e.family, e.a)) return;
    pthread_mutex_lock(&g_addr_lock);
    int i;
    for (i = 0; i < g_naddr; i++)
        if (g_addrs[i].family == e.family && !memcmp(g_addrs[i].a, e.a, 16)) break;
    if (i == g_naddr) {  // (a small ring: new addresses replace the oldest)
        i = g_naddr < (int)(sizeof g_addrs / sizeof *g_addrs) ? g_naddr++ : g_next++ % (int)(sizeof g_addrs / sizeof *g_addrs);
    }
    g_addrs[i] = e;
    if (c == NXE_HOST_NPLN) g_npln = e;
    pthread_mutex_unlock(&g_addr_lock);
}

NxeHostClass nxe_class_of(const void *sa, size_t len) {
    NxeAddr e = {0, 0, {0}};
    NxeHostClass c = NXE_HOST_OTHER;
    if (!addr_of(sa, len, &e.family, e.a)) return c;
    pthread_mutex_lock(&g_addr_lock);
    for (int i = 0; i < g_naddr; i++)
        if (g_addrs[i].family == e.family && !memcmp(g_addrs[i].a, e.a, 16)) { c = g_addrs[i].c; break; }
    pthread_mutex_unlock(&g_addr_lock);
    return c;
}

int nxe_fix_lost_address(void *sa, size_t len) {
    static const uint8_t zero[16] = {0};
    NxeAddr e = {0, 0, {0}};
    struct sockaddr *s = (struct sockaddr *)sa;
    if (nxe_profile() != NXE_NPLN_REFERENCE || !net_is_enabled() || !addr_of(sa, len, &e.family, e.a)) return 0;
    if (memcmp(e.a, zero, 16)) return 0;  // (a real address: untouched)
    uint16_t port = s->sa_family == AF_INET ? ntohs(((struct sockaddr_in *)sa)->sin_port)
                                            : ntohs(((struct sockaddr_in6 *)sa)->sin6_port);
    if (port != 443) return 0;  // (only the gRPC tenant connect; a peer's port is never rerouted)
    pthread_mutex_lock(&g_addr_lock);
    NxeAddr t = g_npln;
    pthread_mutex_unlock(&g_addr_lock);
    if (t.c != NXE_HOST_NPLN) return 0;
    if (s->sa_family == AF_INET) {
        if (t.family != AF_INET) return 0;
        memcpy(&((struct sockaddr_in *)sa)->sin_addr, t.a, 4);
    } else {
        uint8_t *b = (uint8_t *)&((struct sockaddr_in6 *)sa)->sin6_addr;
        if (t.family == AF_INET) { memset(b, 0, 10); b[10] = b[11] = 0xff; memcpy(b + 12, t.a, 4); }
        else memcpy(b, t.a, 16);
    }
    return 1;
}
