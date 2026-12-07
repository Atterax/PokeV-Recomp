// Shared network configuration, hostname redirect rules, and Switch (FreeBSD) <-> host socket/errno translation.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET net_sock_t;
#define NET_BAD_SOCK INVALID_SOCKET
#define net_sock_close closesocket
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int net_sock_t;
#define NET_BAD_SOCK (-1)
#define net_sock_close close
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Opt-in multiplayer gate and configuration (single source of truth across bsd/nifm/sfdnsres/nsd/ssl).
bool net_is_enabled(void);
void net_set_enabled(bool enabled);
// Synchronized commit gate for filesystem swaps that must not race with turning net_enabled OFF.
// net_commit_begin() returns true with the internal state lock held iff net_is_enabled() is true;
// caller MUST call net_commit_end() promptly after the atomic swap.
bool net_commit_begin(void);
void net_commit_end(void);
bool net_trace_enabled(void);
const char *net_redirect_target(void);
const char *net_ca_path(void);

// Single canonical hostname redirect rule used by sfdnsres, nsd, and ssl SNI/verification.
// Redirects only configured Nintendo/NPLN domains when net_is_enabled() and net_redirect_target() is non-empty.
// Returns true if `host` was rewritten to `out`.
bool net_redirect_hostname(const char *host, char *out, size_t out_sz);

// One-time host socket subsystem init (WSAStartup on Windows; no-op elsewhere).
void net_platform_init(void);

// Switch (FreeBSD ABI) socket constants
enum {
    BSD_AF_UNSPEC = 0,
    BSD_AF_INET = 2,
    BSD_AF_INET6 = 28,

    BSD_SOCK_STREAM = 1,
    BSD_SOCK_DGRAM = 2,
    BSD_SOCK_RAW = 3,

    BSD_IPPROTO_IP = 0,
    BSD_IPPROTO_TCP = 6,
    BSD_IPPROTO_UDP = 17,
    BSD_IPPROTO_IPV6 = 41,

    BSD_SOL_SOCKET = 0xffff,
    BSD_SO_DEBUG = 0x0001,
    BSD_SO_REUSEADDR = 0x0004,
    BSD_SO_KEEPALIVE = 0x0008,
    BSD_SO_DONTROUTE = 0x0010,
    BSD_SO_BROADCAST = 0x0020,
    BSD_SO_LINGER = 0x0080,
    BSD_SO_OOBINLINE = 0x0100,
    BSD_SO_REUSEPORT = 0x0200,
    BSD_SO_SNDBUF = 0x1001,
    BSD_SO_RCVBUF = 0x1002,
    BSD_SO_SNDTIMEO = 0x1005,
    BSD_SO_RCVTIMEO = 0x1006,
    BSD_SO_ERROR = 0x1007,
    BSD_SO_TYPE = 0x1008,

    BSD_TCP_NODELAY = 1,
    BSD_IPV6_V6ONLY = 27,

    BSD_F_GETFL = 3,
    BSD_F_SETFL = 4,
    BSD_O_NONBLOCK = 0x0004,
    // nn::socket's own fcntl flags, as Scarlet/Violet's gRPC passes them (nnsocketFcntl; F_GETFL, then | or & ~ 0x800,
    // then F_SETFL; its helper f_70000d9ae0 sets 0x802 / 0x2): Linux's numbering (O_NONBLOCK 04000, O_RDWR 2), not
    // FreeBSD's 4. bsd.c's socket Fcntl reads both; F_GETFL answers in these.
    NN_SOCKET_O_RDWR = 0x0002,
    NN_SOCKET_O_NONBLOCK = 0x0800,
    BSD_FIONBIO = 0x8004667e,
    BSD_FIONREAD = 0x4004667f,

    BSD_SHUT_RD = 0,
    BSD_SHUT_WR = 1,
    BSD_SHUT_RDWR = 2,

    BSD_MSG_OOB = 0x1,
    BSD_MSG_PEEK = 0x2,
    BSD_MSG_DONTROUTE = 0x4,
    BSD_MSG_DONTWAIT = 0x80,
};

// bsd:u errno values: Linux's numbering, not FreeBSD's. The SDK stores the errno bsd:u answers as it is (Scarlet/Violet
// 4.0.0's nn::socket::detail::Connect, 0x70083bd710: the response's errno straight into __errno_location) and the game
// compares raw numbers: after nnsocketConnect 0x70000c6848 waits only on 11 (EAGAIN) and 115 (EINPROGRESS), anything
// else closes the socket. With FreeBSD's 35 / 36 here every nonblocking connect of its gRPC was closed at once (2026-12-04:
// "in progress", then "closed by the game (sent 0 bytes)"), and a nonblocking read with nothing there would have read
// as a failure too. (Socket options and their levels stay FreeBSD's - SOL_SOCKET 0xffff, SO_ERROR 0x1007, as the game
// passes them; the fcntl flags are Linux's: net_common.h NN_SOCKET_O_*.) EINTR, EINVAL... are the same in both.
// tools/test_net_services.c test_nonblocking_connect checks the literal numbers.
enum {
    BSD_OK = 0,
    BSD_EPERM = 1,
    BSD_ENOENT = 2,
    BSD_EINTR = 4,
    BSD_EIO = 5,
    BSD_EBADF = 9,
    BSD_EAGAIN = 11,
    BSD_EWOULDBLOCK = 11,
    BSD_ENOMEM = 12,
    BSD_EACCES = 13,
    BSD_EFAULT = 14,
    BSD_EINVAL = 22,
    BSD_EMFILE = 24,
    BSD_EPIPE = 32,
    BSD_ENOSYS = 38,
    BSD_ENOTSOCK = 88,
    BSD_EMSGSIZE = 90,
    BSD_EPROTOTYPE = 91,
    BSD_ENOPROTOOPT = 92,
    BSD_EPROTONOSUPPORT = 93,
    BSD_EOPNOTSUPP = 95,
    BSD_EAFNOSUPPORT = 97,
    BSD_EADDRINUSE = 98,
    BSD_EADDRNOTAVAIL = 99,
    BSD_ENETDOWN = 100,
    BSD_ENETUNREACH = 101,
    BSD_ECONNABORTED = 103,
    BSD_ECONNRESET = 104,
    BSD_ENOBUFS = 105,
    BSD_EISCONN = 106,
    BSD_ENOTCONN = 107,
    BSD_ESHUTDOWN = 108,
    BSD_ETIMEDOUT = 110,
    BSD_ECONNREFUSED = 111,
    BSD_EHOSTDOWN = 112,
    BSD_EHOSTUNREACH = 113,
    BSD_EALREADY = 114,
    BSD_EINPROGRESS = 115,
};

// Switch sockaddr structures (FreeBSD layout with sin_len / sin6_len)
typedef struct __attribute__((packed)) {
    uint8_t sin_len;
    uint8_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t sin_zero[8];
} BsdSockAddrIn;

typedef struct __attribute__((packed)) {
    uint8_t sin6_len;
    uint8_t sin6_family;
    uint16_t sin6_port;
    uint32_t sin6_flowinfo;
    uint8_t sin6_addr[16];
    uint32_t sin6_scope_id;
} BsdSockAddrIn6;

int net_last_bsd_errno(bool is_connect);
int net_host_err_to_bsd(int err, bool is_connect);
int net_bsd_domain_to_host(int domain);
int net_bsd_type_to_host(int type);
int net_bsd_sockaddr_to_host(const void *bsd_addr, size_t bsd_len, struct sockaddr_storage *out, socklen_t *out_len);
int net_host_sockaddr_to_bsd(const struct sockaddr *sa, socklen_t sa_len, void *out, size_t out_cap, uint32_t *out_len);

// Look up the host socket for a guest BSD file descriptor (returns NET_BAD_SOCK if invalid).
net_sock_t net_bsd_get_host_socket(int32_t bsd_fd);
bool net_bsd_is_nonblocking(int32_t bsd_fd);
int net_bsd_set_nonblocking(int32_t bsd_fd, bool nonblocking);
// Shut down all active guest BSD network sockets (e.g. when Nextendo Online is disabled).
void net_bsd_shutdown_all(void);

#ifdef __cplusplus
}
#endif
