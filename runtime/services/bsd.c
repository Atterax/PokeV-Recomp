// bsd:u / bsd:s / bsdcfg (Horizon OS FreeBSD-ABI socket service).
// Opt-in via net_is_enabled(): when disabled, Socket() fails with BSD_ENETDOWN and opens no host sockets.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../ipc.h"
#include "tls_peek.h"
#include "net_common.h"
#include "nextendo_experiment.h"

#ifdef _WIN32
#define host_poll WSAPoll
typedef WSAPOLLFD host_pollfd_t;
#else
#include <sys/ioctl.h>
#define host_poll poll
typedef struct pollfd host_pollfd_t;
#endif

#define MAX_BSD_FDS 1024
#define FIRST_BSD_FD 3

/* EventFd (cmd 31): a counter object, not a socket. Its contract, from SDK 709BFD66... and Violet 4.0.0's gRPC:
 * - nn::socket::detail::EventFd(u64 initval, int flags) is IClient slot 0x118 = cmd 31 (Read 25, Write 24 and Close 26
 *   sit at 0xe8/0xe0/0xf0 of the same table); it answers (i32 fd, i32 errno) like Socket. Its 16 raw bytes are
 *   u32 flags at +0 and u64 initval at +8 (the proxy at 0x70083c261c: InRawArgumentInfo<8,8,8>, <4,4,0>) - read the
 *   other way round until 2026-12-03, which made EventFd(0, 6) a blocking fd with a count of 6.
 * - EventFdRead/EventFdWrite are Read (25) / Write (24) of exactly 8 bytes (anything else is -1 to the caller).
 * - the game's gRPC (wakeup_fd_eventfd.cc) probes with EventFd(0, 0) + Close, then makes its wakeup fd with
 *   EventFd(0, 6) - upstream's eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC) - and polls it with its sockets (cmd 6).
 *   Flags: 4 non-blocking (matches BSD_O_NONBLOCK), 2 close-on-exec (meaningless here), 1 semaphore (Linux's
 *   EFD_SEMAPHORE meaning: assumed, nothing in Violet uses it); any other bit is EINVAL.
 * The count lives here, under its own lock. A pair of connected host sockets exists only so a host poll can wake:
 * `rd` holds one byte while the count is non-zero (Poll/Select put `rd` in the host poll, then read the count itself).
 * Blocking reads/writes wait on `cond`; Close and the reset wake them with EBADF, so no guest thread stays parked on
 * a descriptor that is gone. No eventfd(2): Windows has none, and WSAPoll takes only sockets. */
#define BSD_EFD_SEMAPHORE 0x1
#define BSD_EFD_CLOEXEC 0x2
#define BSD_EFD_NONBLOCK 0x4
#define EVFD_MAX UINT64_C(0xfffffffffffffffe)

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    uint64_t count;
    bool semaphore, closed, signaled;
    net_sock_t rd, wr;
} BsdEventFd;

typedef struct {
    net_sock_t sock;
    BsdEventFd *ev;  // an EventFd (sock is then NET_BAD_SOCK)
    int refs;
    int domain;
    int type;
    int proto;
    bool nonblocking;
    // npln-reference stage diagnostics (nextendo_experiment.h): the redirected service this socket talks to, and byte
    // counts - never the bytes. A first reply on the tenant socket is "data received", not a TLS or gRPC success.
    uint8_t nxe_class;
    bool nxe_rx_seen, nxe_tx_seen;
    TlsPeek *tlsp;  // LARECOMP_NET_TLS_TRACE=1: the handshake's structure (tls_peek.c), Nextendo/NPLN sockets only
    uint64_t tt_first_ms, tt_prev_ms;  // LARECOMP_NET_TLS_TRACE=1: [tls-time]'s clock (tls_time below)
    // ... and what happened on this socket between two [tls-time] lines (atomics: polls run on other threads): Polls
    // that included it, those that answered it ready, those that also waited on an EventFd (gRPC's wakeup), the ms
    // spent in them, the longest timeout asked, and reads that found nothing (EAGAIN)
    uint32_t tt_polls, tt_ready, tt_with_ev, tt_eagain;
    uint64_t tt_poll_ms;
    int32_t tt_max_timeout;
    uint64_t nxe_rx, nxe_tx;
    uint64_t nxe_nncs1_tx, nxe_nncs1_rx;  // UDP datagrams sent/received for NNCS1 (nncs1-*)
    uint64_t nxe_nncs2_tx, nxe_nncs2_rx;  // UDP datagrams sent/received for NNCS2 (nncs2-*)
} BsdSocket;
static uint64_t tls_time_ms(void);
static void tls_time_poll(BsdSocket *bs, bool ready, bool with_ev, uint64_t ms, int32_t timeout);

static pthread_mutex_t g_bsd_lock = PTHREAD_MUTEX_INITIALIZER;
static BsdSocket *g_fds[MAX_BSD_FDS];

static void evfd_free(BsdEventFd *ev) {
    if (!ev) return;
    if (ev->rd != NET_BAD_SOCK) net_sock_close(ev->rd);
    if (ev->wr != NET_BAD_SOCK) net_sock_close(ev->wr);
    pthread_cond_destroy(&ev->cond);
    pthread_mutex_destroy(&ev->lock);
    free(ev);
}

// The descriptor is gone (Close, the reset): waiting reads/writes get EBADF, and a Poll/Select asleep on it wakes with
// POLLNVAL (the wake byte goes out whatever the count). The object lives on until its last reference.
static void evfd_mark_closed(BsdEventFd *ev) {
    if (!ev) return;
    pthread_mutex_lock(&ev->lock);
    ev->closed = true;
    char b = 1;
    if (!ev->signaled && ev->wr != NET_BAD_SOCK && send(ev->wr, &b, 1, 0) == 1) ev->signaled = true;
    pthread_cond_broadcast(&ev->cond);
    pthread_mutex_unlock(&ev->lock);
}

static void bs_free(BsdSocket *bs) {
    if (bs->sock != NET_BAD_SOCK) net_sock_close(bs->sock);
    evfd_free(bs->ev);
    tlsp_free(bs->tlsp);
    free(bs);
}

static void bsd_close_all(void) {
    pthread_mutex_lock(&g_bsd_lock);
    for (int i = 0; i < MAX_BSD_FDS; i++) {
        BsdSocket *bs = g_fds[i];
        if (!bs) continue;
        g_fds[i] = NULL;
        // (a duplicate sharing the object is still in a later slot: only the last slot drops it)
        bool shared = false;
        for (int j = i + 1; j < MAX_BSD_FDS && !shared; j++) shared = g_fds[j] == bs;
        if (!shared) evfd_mark_closed(bs->ev);
        if (--bs->refs == 0) bs_free(bs);
    }
    pthread_mutex_unlock(&g_bsd_lock);
}

RT_ON_RESET(bsd_reset) { bsd_close_all(); }

static const char *nxe_kind(const BsdSocket *bs) { return bs->type == BSD_SOCK_DGRAM ? "udp" : "tcp"; }
static void nxe_tx(BsdSocket *bs, int r, const void *dst, size_t dlen) {
    if (r <= 0) return;
    // (NAT-check datagrams: counted per NNCS server for the close summary. A socket that has no class yet gets NCS here,
    // before the address-class lookup below: when nncs1-* shares its IP with the NPLN tenant that lookup would call the
    // socket "tenant", so its "[npln-stage] udp" lines now say ncs-nat - intended. A class already set is never replaced)
    if (bs->type == BSD_SOCK_DGRAM && dst && nxe_profile() == NXE_NPLN_REFERENCE) {
        NxeNncsServer srv = nxe_nncs_of(dst, dlen);
        if (srv == NXE_NNCS_1) {
            __atomic_fetch_add(&bs->nxe_nncs1_tx, 1, __ATOMIC_RELAXED);
            if (!bs->nxe_class) bs->nxe_class = NXE_HOST_NCS;
        } else if (srv == NXE_NNCS_2) {
            __atomic_fetch_add(&bs->nxe_nncs2_tx, 1, __ATOMIC_RELAXED);
            if (!bs->nxe_class) bs->nxe_class = NXE_HOST_NCS;
        }
    }
    if (!bs->nxe_class && dst && nxe_profile() == NXE_NPLN_REFERENCE) bs->nxe_class = (uint8_t)nxe_class_of(dst, dlen);
    if (!bs->nxe_class) return;
    __atomic_fetch_add(&bs->nxe_tx, (uint64_t)r, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&bs->nxe_tx_seen, true, __ATOMIC_RELAXED))
        LOG("[npln-stage] %s %s: first data sent (%d bytes)%s\n", nxe_kind(bs), nxe_host_class_name(bs->nxe_class), r,
            bs->type == BSD_SOCK_DGRAM ? " - a NAT probe went out" : " - a TLS ClientHello is likely, not confirmed");
}
static void nxe_rx(BsdSocket *bs, int r, const void *src, size_t slen) {
    if (r <= 0) return;
    if (bs->type == BSD_SOCK_DGRAM && src && nxe_profile() == NXE_NPLN_REFERENCE) {
        NxeNncsServer srv = nxe_nncs_of(src, slen);
        if (srv == NXE_NNCS_1) {
            __atomic_fetch_add(&bs->nxe_nncs1_rx, 1, __ATOMIC_RELAXED);
            if (!bs->nxe_class) bs->nxe_class = NXE_HOST_NCS;
        } else if (srv == NXE_NNCS_2) {
            __atomic_fetch_add(&bs->nxe_nncs2_rx, 1, __ATOMIC_RELAXED);
            if (!bs->nxe_class) bs->nxe_class = NXE_HOST_NCS;
        }
    }
    if (!bs->nxe_class && src && nxe_profile() == NXE_NPLN_REFERENCE && nxe_class_of(src, slen) == NXE_HOST_NCS)
        bs->nxe_class = NXE_HOST_NCS;
    if (!bs->nxe_class) return;
    __atomic_fetch_add(&bs->nxe_rx, (uint64_t)r, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&bs->nxe_rx_seen, true, __ATOMIC_RELAXED))
        LOG("[npln-stage] %s %s: first data received (%d bytes)%s\n", nxe_kind(bs), nxe_host_class_name(bs->nxe_class), r,
            bs->type == BSD_SOCK_DGRAM ? " - a NAT reply; NAT type and P2P not confirmed"
                                       : " - the server answered; TLS handshake, gRPC and NPLN auth NOT confirmed");
}

static int install_fd(BsdSocket *bs) {
    pthread_mutex_lock(&g_bsd_lock);
    int fd = -1;
    for (int i = FIRST_BSD_FD; i < MAX_BSD_FDS; i++) {
        if (!g_fds[i]) {
            g_fds[i] = bs;
            fd = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_bsd_lock);
    return fd;
}

static int alloc_fd(net_sock_t sock, int domain, int type, int proto) {
    BsdSocket *bs = calloc(1, sizeof *bs);
    if (!bs) return -1;
    bs->sock = sock;
    bs->refs = 1;
    bs->domain = domain;
    bs->type = type;
    bs->proto = proto;
    int fd = install_fd(bs);
    if (fd < 0) free(bs);
    return fd;
}

static BsdSocket *get_fd(int32_t fd) {
    if (fd < 0 || fd >= MAX_BSD_FDS) return NULL;
    pthread_mutex_lock(&g_bsd_lock);
    BsdSocket *bs = g_fds[fd];
    if (bs) bs->refs++;
    pthread_mutex_unlock(&g_bsd_lock);
    return bs;
}

static void put_fd(BsdSocket *bs) {
    if (!bs) return;
    pthread_mutex_lock(&g_bsd_lock);
    bool last = (--bs->refs == 0);
    pthread_mutex_unlock(&g_bsd_lock);
    if (last) bs_free(bs);
}

static int apply_host_nonblocking(net_sock_t sock, bool on) {
#ifdef _WIN32
    u_long v = on ? 1 : 0;
    return ioctlsocket(sock, FIONBIO, &v) == 0 ? 0 : -1;
#else
    int f = fcntl(sock, F_GETFL, 0);
    if (f < 0) return -1;
    return fcntl(sock, F_SETFL, on ? (f | O_NONBLOCK) : (f & ~O_NONBLOCK)) == 0 ? 0 : -1;
#endif
}

static void set_bsd_ret(IpcResp *resp, int32_t ret, int32_t err);

// The wake pair: two connected, non-blocking host stream sockets. POSIX has socketpair; Windows makes the pair over
// loopback, and checks the accepted end is its own connection (another local program could connect first).
static int evfd_make_pair(net_sock_t *rd, net_sock_t *wr) {
    *rd = *wr = NET_BAD_SOCK;
#ifdef _WIN32
    net_sock_t ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP), a = NET_BAD_SOCK, c = NET_BAD_SOCK;
    struct sockaddr_in sa, mine, peer;
    int sl = sizeof sa, ml = sizeof mine, pl = sizeof peer;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (ls == NET_BAD_SOCK || bind(ls, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(ls, 1) != 0 ||
        getsockname(ls, (struct sockaddr *)&sa, &sl) != 0)
        goto fail;
    c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (c == NET_BAD_SOCK || connect(c, (struct sockaddr *)&sa, sizeof sa) != 0 ||
        getsockname(c, (struct sockaddr *)&mine, &ml) != 0)
        goto fail;
    a = accept(ls, (struct sockaddr *)&peer, &pl);
    if (a == NET_BAD_SOCK || peer.sin_port != mine.sin_port || peer.sin_addr.s_addr != mine.sin_addr.s_addr) goto fail;
    net_sock_close(ls);
    *rd = a, *wr = c;
#else
    int sv[2], type = SOCK_STREAM;
#ifdef SOCK_CLOEXEC
    type |= SOCK_CLOEXEC;
#endif
    if (socketpair(AF_UNIX, type, 0, sv) != 0) return -1;
    *rd = sv[0], *wr = sv[1];
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
#endif
    if (apply_host_nonblocking(*rd, true) == 0 && apply_host_nonblocking(*wr, true) == 0) return 0;
    net_sock_close(*rd), net_sock_close(*wr);
    *rd = *wr = NET_BAD_SOCK;
    return -1;
#ifdef _WIN32
fail:
    if (ls != NET_BAD_SOCK) net_sock_close(ls);
    if (c != NET_BAD_SOCK) net_sock_close(c);
    if (a != NET_BAD_SOCK) net_sock_close(a);
    return -1;
#endif
}

// Keeps `rd` readable exactly while the count is non-zero (ev->lock held).
static void evfd_sync_signal(BsdEventFd *ev) {
    char b = 1;
    if (ev->count && !ev->signaled) {
        if (send(ev->wr, &b, 1, 0) == 1) ev->signaled = true;
    } else if (!ev->count && ev->signaled && !ev->closed) {
        while (recv(ev->rd, &b, 1, 0) > 0) {}
        ev->signaled = false;
    }
}

// EventFd: raw {u32 flags; u32 pad; u64 initval} -> (i32 fd, i32 errno)
static void bsd_eventfd_create(IpcReq *req, IpcResp *resp) {
    if (req->data_size < 16) { set_bsd_ret(resp, -1, BSD_EINVAL); return; }
    uint64_t initval;
    uint32_t flags;
    memcpy(&flags, req->data, 4);  // (the payload's alignment is not promised)
    memcpy(&initval, req->data + 8, 8);
    if (flags & ~(uint32_t)(BSD_EFD_SEMAPHORE | BSD_EFD_CLOEXEC | BSD_EFD_NONBLOCK) || initval > EVFD_MAX) {
        set_bsd_ret(resp, -1, BSD_EINVAL);
        return;
    }
    BsdEventFd *ev = calloc(1, sizeof *ev);
    BsdSocket *bs = calloc(1, sizeof *bs);
    if (!ev || !bs) {
        free(ev), free(bs);
        set_bsd_ret(resp, -1, BSD_ENOMEM);
        return;
    }
    pthread_mutex_init(&ev->lock, NULL);
    pthread_cond_init(&ev->cond, NULL);
    if (evfd_make_pair(&ev->rd, &ev->wr) != 0) {
        int err = net_last_bsd_errno(false);
        ev->rd = ev->wr = NET_BAD_SOCK;
        evfd_free(ev), free(bs);
        set_bsd_ret(resp, -1, err ? err : BSD_EMFILE);
        return;
    }
    ev->count = initval;
    ev->semaphore = flags & BSD_EFD_SEMAPHORE;
    evfd_sync_signal(ev);
    bs->sock = NET_BAD_SOCK;
    bs->ev = ev;
    bs->refs = 1;
    bs->domain = bs->type = bs->proto = -1;
    bs->nonblocking = flags & BSD_EFD_NONBLOCK;
    int fd = install_fd(bs);
    if (fd < 0) {
        bs_free(bs);
        set_bsd_ret(resp, -1, BSD_EMFILE);
        return;
    }
    if (net_trace_enabled())
        LOG("[bsd] EventFd -> fd %d (non-blocking=%d, semaphore=%d)\n", fd, (int)bs->nonblocking, (int)ev->semaphore);
    set_bsd_ret(resp, fd, 0);
}

// Read (cmd 25) of an EventFd: 8 bytes, the count (or 1 in semaphore mode), which then drops by as much.
static void bsd_eventfd_read(BsdSocket *bs, IpcReq *req, IpcResp *resp) {
    BsdEventFd *ev = bs->ev;
    IpcBuf *b = out_buf(req, 0);
    if (!b || !b->addr) { set_bsd_ret(resp, -1, BSD_EFAULT); return; }
    if (b->size < 8) { set_bsd_ret(resp, -1, BSD_EINVAL); return; }
    pthread_mutex_lock(&ev->lock);
    while (!ev->count && !ev->closed) {
        if (__atomic_load_n(&bs->nonblocking, __ATOMIC_RELAXED)) {
            pthread_mutex_unlock(&ev->lock);
            set_bsd_ret(resp, -1, BSD_EAGAIN);
            return;
        }
        pthread_cond_wait(&ev->cond, &ev->lock);
    }
    if (ev->closed) {
        pthread_mutex_unlock(&ev->lock);
        set_bsd_ret(resp, -1, BSD_EBADF);
        return;
    }
    uint64_t v = ev->semaphore ? 1 : ev->count;
    ev->count -= v;
    evfd_sync_signal(ev);
    pthread_cond_broadcast(&ev->cond);  // (a writer may wait for room)
    pthread_mutex_unlock(&ev->lock);
    memcpy((void *)(uintptr_t)b->addr, &v, 8);
    set_bsd_ret(resp, 8, 0);
}

// Write (cmd 24) of an EventFd: 8 bytes added to the count; 2^64-1 is EINVAL, an overflow waits (or EAGAIN).
static void bsd_eventfd_write(BsdSocket *bs, IpcReq *req, IpcResp *resp) {
    BsdEventFd *ev = bs->ev;
    IpcBuf *b = in_buf(req, 0);
    if (!b || !b->addr) { set_bsd_ret(resp, -1, BSD_EFAULT); return; }
    if (b->size < 8) { set_bsd_ret(resp, -1, BSD_EINVAL); return; }
    uint64_t v;
    memcpy(&v, (const void *)(uintptr_t)b->addr, 8);
    if (v == UINT64_MAX) { set_bsd_ret(resp, -1, BSD_EINVAL); return; }
    pthread_mutex_lock(&ev->lock);
    while (ev->count > EVFD_MAX - v && !ev->closed) {
        if (__atomic_load_n(&bs->nonblocking, __ATOMIC_RELAXED)) {
            pthread_mutex_unlock(&ev->lock);
            set_bsd_ret(resp, -1, BSD_EAGAIN);
            return;
        }
        pthread_cond_wait(&ev->cond, &ev->lock);
    }
    if (ev->closed) {
        pthread_mutex_unlock(&ev->lock);
        set_bsd_ret(resp, -1, BSD_EBADF);
        return;
    }
    ev->count += v;
    evfd_sync_signal(ev);
    pthread_cond_broadcast(&ev->cond);
    pthread_mutex_unlock(&ev->lock);
    set_bsd_ret(resp, 8, 0);
}

// Poll readiness from the count itself (the wake byte only gets a host poll out of its sleep).
static short evfd_revents(BsdEventFd *ev, short want) {
    pthread_mutex_lock(&ev->lock);
    short r = 0;
    if (ev->closed) r = POLLNVAL;
    else if ((want & POLLIN) && ev->count) r |= POLLIN;
    if (!ev->closed && (want & POLLOUT) && ev->count < EVFD_MAX) r |= POLLOUT;
    pthread_mutex_unlock(&ev->lock);
    return r;
}

// Everything else an EventFd answers (cmd 25/24/31 aside): flags, a duplicate, and not-a-socket for the rest.
static void bsd_eventfd_other(Service *s, BsdSocket *bs, IpcReq *req, IpcResp *resp) {
    switch (req->cmd) {
    case 19: {  // Ioctl: FIONBIO only
        IpcBuf *inb = in_buf(req, 0);
        if (IN(uint32_t, 4) == BSD_FIONBIO && inb && inb->addr && inb->size >= 4) {
            __atomic_store_n(&bs->nonblocking, *(const uint32_t *)(uintptr_t)inb->addr != 0, __ATOMIC_RELAXED);
            set_bsd_ret(resp, 0, 0);
        } else set_bsd_ret(resp, -1, BSD_EINVAL);
        return;
    }
    case 20: {  // Fcntl: F_GETFL / F_SETFL (O_NONBLOCK)
        int32_t cmd = IN(int32_t, 4), arg = IN(int32_t, 8);
        if (cmd == BSD_F_GETFL) set_bsd_ret(resp, bs->nonblocking ? BSD_O_NONBLOCK : 0, 0);
        else if (cmd == BSD_F_SETFL) {
            __atomic_store_n(&bs->nonblocking, (arg & BSD_O_NONBLOCK) != 0, __ATOMIC_RELAXED);
            set_bsd_ret(resp, 0, 0);
        } else set_bsd_ret(resp, -1, BSD_EINVAL);
        return;
    }
    default:
        break;
    }
    if (net_trace_enabled()) LOG("[bsd] %s cmd %u on an EventFd: not a socket\n", s->name, req->cmd);
    set_bsd_ret(resp, -1, BSD_ENOTSOCK);
}

net_sock_t net_bsd_get_host_socket(int32_t bsd_fd) {
    pthread_mutex_lock(&g_bsd_lock);
    net_sock_t s = (bsd_fd >= 0 && bsd_fd < MAX_BSD_FDS && g_fds[bsd_fd]) ? g_fds[bsd_fd]->sock : NET_BAD_SOCK;
    pthread_mutex_unlock(&g_bsd_lock);
    return s;
}

bool net_bsd_is_nonblocking(int32_t bsd_fd) {
    pthread_mutex_lock(&g_bsd_lock);
    bool nb = (bsd_fd >= 0 && bsd_fd < MAX_BSD_FDS && g_fds[bsd_fd]) ? g_fds[bsd_fd]->nonblocking : false;
    pthread_mutex_unlock(&g_bsd_lock);
    return nb;
}

int net_bsd_set_nonblocking(int32_t bsd_fd, bool nonblocking) {
    BsdSocket *bs = get_fd(bsd_fd);
    if (!bs) return -1;
    int r = bs->ev ? 0 : apply_host_nonblocking(bs->sock, nonblocking);
    if (r == 0) bs->nonblocking = nonblocking;
    put_fd(bs);
    return r;
}

static void set_bsd_ret(IpcResp *resp, int32_t ret, int32_t err) {
    OUT(int32_t, 0) = ret;
    OUT(int32_t, 4) = err;
    resp_size(resp, 8);
}

static void set_bsd_ret_len(IpcResp *resp, int32_t ret, int32_t err, uint32_t len) {
    OUT(int32_t, 0) = ret;
    OUT(int32_t, 4) = err;
    OUT(uint32_t, 8) = len;
    resp_size(resp, 12);
}

// A read with no room (total capacity 0) on a stream socket the guest left blocking, without MSG_DONTWAIT: Horizon's
// BSD stack (FreeBSD's soreceive) answers it at once - 0 bytes, nothing consumed - but Linux's tcp_recvmsg waits for
// at least one byte or the peer's end (sock_rcvlowat is never 0), holding the whole host thread and every guest fiber
// on it. Scarlet/Violet's gRPC reads with no room (nn::socket::RecvMsg -> RecvMMsg, flags 0) right after the server's
// TLS flight: the ClientKeyExchange then waited ~10 s, until the server closed (sampled: the fiber parked in
// recvfrom in bsd_recvmmsg). So such a read is made not to wait (MSG_DONTWAIT on this call only; the socket's
// O_NONBLOCK is untouched) and "nothing there yet" is answered as the 0 bytes Horizon gives. Datagrams, reads with
// room, and nonblocking / MSG_DONTWAIT reads (their EAGAIN stays) are as before. tools/test_net_services.c.
static bool zero_room_stream_read(const BsdSocket *bs, size_t room, int bsd_flags) {
    return bs->type == BSD_SOCK_STREAM && room == 0 && !bs->nonblocking && !(bsd_flags & BSD_MSG_DONTWAIT);
}

static int translate_send_recv_flags(int bsd_flags) {
    int f = 0;
    if (bsd_flags & BSD_MSG_OOB) f |= MSG_OOB;
    if (bsd_flags & BSD_MSG_PEEK) f |= MSG_PEEK;
    if (bsd_flags & BSD_MSG_DONTROUTE) f |= MSG_DONTROUTE;
#ifdef MSG_DONTWAIT
    if (bsd_flags & BSD_MSG_DONTWAIT) f |= MSG_DONTWAIT;
#endif
#ifdef MSG_NOSIGNAL
    f |= MSG_NOSIGNAL;
#endif
    return f;
}

static short bsd_poll_events_to_host(int16_t ev) {
    short r = 0;
    if (ev & 0x0001) r |= POLLIN;
    if (ev & 0x0002) r |= POLLPRI;
    if (ev & 0x0004) r |= POLLOUT;
    return r;
}

static int16_t host_poll_revents_to_bsd(short rev) {
    int16_t r = 0;
    if (rev & POLLIN) r |= 0x0001;
    if (rev & POLLPRI) r |= 0x0002;
    if (rev & POLLOUT) r |= 0x0004;
    if (rev & POLLERR) r |= 0x0008;
    if (rev & POLLHUP) r |= 0x0010;
    if (rev & POLLNVAL) r |= 0x0020;
    return r;
}

typedef struct __attribute__((packed)) {
    int32_t fd;
    int16_t events;
    int16_t revents;
} BsdPollFd;

static void bsd_handle_poll(IpcReq *req, IpcResp *resp) {
    uint32_t nfds = IN(uint32_t, 0);
    int32_t timeout = IN(int32_t, 4);
    IpcBuf *inb = in_buf(req, 0);
    IpcBuf *outb = out_buf(req, 0);
    if (!inb || !outb || inb->size < (uint64_t)nfds * sizeof(BsdPollFd) || outb->size < (uint64_t)nfds * sizeof(BsdPollFd)) {
        set_bsd_ret(resp, -1, BSD_EINVAL);
        return;
    }
    const BsdPollFd *src = (const BsdPollFd *)(uintptr_t)inb->addr;
    BsdPollFd *dst = (BsdPollFd *)(uintptr_t)outb->addr;
    memcpy(dst, src, nfds * sizeof(BsdPollFd));
    if (nfds == 0) {
        set_bsd_ret(resp, 0, 0);
        return;
    }
    host_pollfd_t *pfds = calloc(nfds, sizeof *pfds);
    BsdSocket **held = calloc(nfds, sizeof *held);
    if (!pfds || !held) {
        free(pfds), free(held);
        set_bsd_ret(resp, -1, BSD_ENOMEM);
        return;
    }
    bool any_ev = false, ev_ready = false;
    for (uint32_t i = 0; i < nfds; i++) {
        dst[i].revents = 0;
        if (src[i].fd < 0) {
            pfds[i].fd = NET_BAD_SOCK;
            continue;
        }
        held[i] = get_fd(src[i].fd);
        if (!held[i]) {
            pfds[i].fd = NET_BAD_SOCK;
            dst[i].revents = 0x0020;  // POLLNVAL
        } else if (held[i]->ev) {  // (its wake socket stands in; the count decides - evfd_revents)
            any_ev = true;
            ev_ready |= evfd_revents(held[i]->ev, bsd_poll_events_to_host(src[i].events)) != 0;
            pfds[i].fd = held[i]->ev->rd;
            pfds[i].events = POLLIN;
        } else {
            pfds[i].fd = held[i]->sock;
            pfds[i].events = bsd_poll_events_to_host(src[i].events);
        }
    }
    bool tt = tlsp_enabled();
    uint64_t t0 = tt ? tls_time_ms() : 0;
    int r = host_poll(pfds, nfds, ev_ready ? 0 : timeout);
    int err = r < 0 ? net_last_bsd_errno(false) : 0;
    uint64_t t_ms = tt ? tls_time_ms() - t0 : 0;
    if (r >= 0) {
        for (uint32_t i = 0; i < nfds; i++) {
            if (held[i] && held[i]->ev) dst[i].revents = host_poll_revents_to_bsd(
                evfd_revents(held[i]->ev, bsd_poll_events_to_host(src[i].events)));
            else if (held[i]) dst[i].revents = host_poll_revents_to_bsd(pfds[i].revents);
        }
        if (any_ev) {  // (the host counted wake sockets, not readiness: count the answers)
            r = 0;
            for (uint32_t i = 0; i < nfds; i++) r += held[i] && dst[i].revents;
        }
    }
    if (tt)  // LARECOMP_NET_TLS_TRACE=1: [tls-time]'s per-socket summary
        for (uint32_t i = 0; i < nfds; i++) tls_time_poll(held[i], r >= 0 && dst[i].revents, any_ev, t_ms, timeout);
    for (uint32_t i = 0; i < nfds; i++) put_fd(held[i]);
    free(pfds);
    free(held);
    set_bsd_ret(resp, r, err);
}

static void bsd_handle_select(IpcReq *req, IpcResp *resp) {
    uint32_t nfds = IN(uint32_t, 0);
    // Switch Select: nfds (u32), timeval (i64 sec, i64 usec), u8 has_timeout at +24 (or +8..+24)
    int timeout_ms = -1;
    if (req->data_size >= 25 && IN(uint8_t, 24) != 0) {
        int64_t sec = IN(int64_t, 8);
        int64_t usec = IN(int64_t, 16);
        int64_t ms = sec * 1000 + (usec + 999) / 1000;
        timeout_ms = ms < 0 ? 0 : (ms > 0x7fffffff ? 0x7fffffff : (int)ms);
    }
    if (nfds > MAX_BSD_FDS) nfds = MAX_BSD_FDS;

    IpcBuf *in_r = (req->na > 0 && req->a[0].size) ? &req->a[0] : NULL;
    IpcBuf *in_w = (req->na > 1 && req->a[1].size) ? &req->a[1] : NULL;
    IpcBuf *in_e = (req->na > 2 && req->a[2].size) ? &req->a[2] : NULL;
    IpcBuf *out_r = (req->nb > 0 && req->b[0].size) ? &req->b[0] : NULL;
    IpcBuf *out_w = (req->nb > 1 && req->b[1].size) ? &req->b[1] : NULL;
    IpcBuf *out_e = (req->nb > 2 && req->b[2].size) ? &req->b[2] : NULL;

    if (out_r) memset((void *)(uintptr_t)out_r->addr, 0, out_r->size);
    if (out_w) memset((void *)(uintptr_t)out_w->addr, 0, out_w->size);
    if (out_e) memset((void *)(uintptr_t)out_e->addr, 0, out_e->size);

    host_pollfd_t pfds[MAX_BSD_FDS];
    int32_t map_fd[MAX_BSD_FDS];
    BsdSocket *held[MAX_BSD_FDS];
    uint32_t count = 0;
    short wants[MAX_BSD_FDS];
    bool any_ev = false, ev_ready = false;

    for (uint32_t fd = 0; fd < nfds; fd++) {
        uint32_t byte_idx = fd / 8, bit = 1u << (fd % 8);
        bool want_r = in_r && byte_idx < in_r->size && (((const uint8_t *)(uintptr_t)in_r->addr)[byte_idx] & bit);
        bool want_w = in_w && byte_idx < in_w->size && (((const uint8_t *)(uintptr_t)in_w->addr)[byte_idx] & bit);
        bool want_e = in_e && byte_idx < in_e->size && (((const uint8_t *)(uintptr_t)in_e->addr)[byte_idx] & bit);
        if (!want_r && !want_w && !want_e) continue;
        BsdSocket *bs = get_fd((int32_t)fd);
        if (!bs) {
            set_bsd_ret(resp, -1, BSD_EBADF);
            for (uint32_t k = 0; k < count; k++) put_fd(held[k]);
            return;
        }
        short want = (want_r ? POLLIN : 0) | (want_w ? POLLOUT : 0) | (want_e ? POLLPRI : 0);
        if (bs->ev) {  // (as in Poll: the wake socket for the sleep, the count for the answer)
            any_ev = true;
            ev_ready |= evfd_revents(bs->ev, want) != 0;
            pfds[count].fd = bs->ev->rd;
            pfds[count].events = POLLIN;
        } else {
            pfds[count].fd = bs->sock;
            pfds[count].events = want;
        }
        pfds[count].revents = 0;
        wants[count] = want;
        map_fd[count] = (int32_t)fd;
        held[count] = bs;
        count++;
    }

    int r = count ? host_poll(pfds, count, ev_ready ? 0 : timeout_ms) : 0;
    int err = r < 0 ? net_last_bsd_errno(false) : 0;
    int ready_bits = 0;
    if (r > 0 || (r == 0 && any_ev)) {
        for (uint32_t i = 0; i < count; i++) {
            uint32_t fd = (uint32_t)map_fd[i];
            uint32_t byte_idx = fd / 8, bit = (uint32_t)(1u << (fd % 8));
            short rev = held[i]->ev ? evfd_revents(held[i]->ev, wants[i]) : pfds[i].revents;
            if ((rev & (POLLIN | POLLHUP | POLLERR)) && out_r && byte_idx < out_r->size) {
                ((uint8_t *)(uintptr_t)out_r->addr)[byte_idx] |= bit;
                ready_bits++;
            }
            if ((rev & (POLLOUT | POLLERR)) && out_w && byte_idx < out_w->size) {
                ((uint8_t *)(uintptr_t)out_w->addr)[byte_idx] |= bit;
                ready_bits++;
            }
            if ((rev & (POLLPRI | POLLERR)) && out_e && byte_idx < out_e->size) {
                ((uint8_t *)(uintptr_t)out_e->addr)[byte_idx] |= bit;
                ready_bits++;
            }
        }
        r = ready_bits;
    }
    for (uint32_t i = 0; i < count; i++) put_fd(held[i]);
    set_bsd_ret(resp, r, err);
}

/* LARECOMP_NET_TLS_TRACE=1 only: when each SendMMsg / RecvMMsg on a stream socket came back, on a monotonic clock
 * in ms - from the socket's first such call and from its previous one - with the counts, the result and errno. For
 * the TLS handshake's timing (the server's flight -> the client's -> the peer's end of stream): never data. EAGAIN
 * answers are left out. Off, no clock is read and nothing changes. */
static uint64_t tls_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
static __thread int tls_time_id;
static int tls_time_thread(void) {  // a small per-thread number for the log (host thread ids are long and vary)
    static int next;
    if (!tls_time_id) tls_time_id = __atomic_add_fetch(&next, 1, __ATOMIC_RELAXED);
    return tls_time_id;
}
// the number above if this thread has already sent or read on a TLS stream (0: not one of them): kernel.c's
// [tls-wait] lines log long waits on these threads only (LARECOMP_NET_TLS_TRACE=1)
int bsd_tls_thread_tag(void) { return tls_time_id; }
static void tls_time(BsdSocket *bs, int32_t fd, const char *op, int msgs, uint32_t vlen, uint64_t bytes, int ret,
                     int err, bool eof) {
    if (!tlsp_enabled() || bs->type != BSD_SOCK_STREAM) return;
    if (ret < 0 && err == BSD_EAGAIN) {  // (a nonblocking read with nothing there yet: counted, not a line)
        if (bs->tt_first_ms) __atomic_add_fetch(&bs->tt_eagain, 1, __ATOMIC_RELAXED);
        return;
    }
    uint64_t now = tls_time_ms();
    if (!bs->tt_first_ms) bs->tt_first_ms = bs->tt_prev_ms = now ? now : 1;
    uint32_t polls = __atomic_exchange_n(&bs->tt_polls, 0, __ATOMIC_RELAXED);
    uint32_t ready = __atomic_exchange_n(&bs->tt_ready, 0, __ATOMIC_RELAXED);
    uint32_t with_ev = __atomic_exchange_n(&bs->tt_with_ev, 0, __ATOMIC_RELAXED);
    uint32_t eagain = __atomic_exchange_n(&bs->tt_eagain, 0, __ATOMIC_RELAXED);
    uint64_t poll_ms = __atomic_exchange_n(&bs->tt_poll_ms, 0, __ATOMIC_RELAXED);
    int32_t max_to = __atomic_exchange_n(&bs->tt_max_timeout, 0, __ATOMIC_RELAXED);
    LOG("[tls-time] fd %d %s at +%llu ms (+%llu since the last) thread %d: %d of %u message(s), %llu bytes, ret %d errno %d%s"
        " | since the last: %u poll(s) with it (%u ready, %u with an EventFd, %llu ms in them, longest timeout %d ms), "
        "%u EAGAIN read(s)\n",
        fd, op, (unsigned long long)(now - bs->tt_first_ms), (unsigned long long)(now - bs->tt_prev_ms), tls_time_thread(),
        msgs, vlen, (unsigned long long)bytes, ret, err, eof ? " - end of stream" : "", polls, ready, with_ev,
        (unsigned long long)poll_ms, max_to, eagain);
    bs->tt_prev_ms = now;
}
// Poll's part (cmd 6): called once per traced stream socket the poll included, after it returned
static void tls_time_poll(BsdSocket *bs, bool ready, bool with_ev, uint64_t ms, int32_t timeout) {
    if (!bs || bs->ev || bs->type != BSD_SOCK_STREAM || !bs->tt_first_ms) return;
    __atomic_add_fetch(&bs->tt_polls, 1, __ATOMIC_RELAXED);
    if (ready) __atomic_add_fetch(&bs->tt_ready, 1, __ATOMIC_RELAXED);
    if (with_ev) __atomic_add_fetch(&bs->tt_with_ev, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&bs->tt_poll_ms, ms, __ATOMIC_RELAXED);
    int32_t cur = __atomic_load_n(&bs->tt_max_timeout, __ATOMIC_RELAXED);
    int32_t want = timeout < 0 ? INT32_MAX : timeout;  // (-1: no timeout, shown as INT32_MAX)
    while (want > cur && !__atomic_compare_exchange_n(&bs->tt_max_timeout, &cur, want, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

/* cmd 30 SendMMsg. The contract, from SDK 709BFD66... (Violet 4.0.0): proxy f_70083c25d4 (request 0x1e), processor
 * InRaw<4,4,0> fd, InRaw<4,4,4> vlen, InRaw<4,4,8> flags, Buffer<0, 6> (B), OutRaw<4,4,0> ret, OutRaw<4,4,4> errno.
 * nn::socket::detail::SendMsg (0x70083bca50) is SendMMsg with one message (0x70083bcb00): gRPC's writes - the TLS
 * ClientHello first - all come here; until 2026-12-03 this answered ENOSYS and the game closed the connection having
 * sent nothing. The buffer, as the SDK writes it (f_70083bbeb0, little-endian) and reads it back (f_70083bc0e0): a
 * byte 8, then per message: u32 namelen + name (a BSD sockaddr), u32 iovlen, per iov u64 len + its bytes, u32
 * controllen + control, u32 msg_flags, u32 msg_len. The SDK reads msg_len back for each of the `ret` messages, so
 * it's written in place (bytes sent); nothing else changes. Control data (the SDK refuses SCM_RIGHTS itself) is not
 * supported here: EOPNOTSUPP rather than sending without it. A short send ends the batch, as nothing after it went. */
#define SENDMMSG_MAX 64
static void bsd_sendmmsg(BsdSocket *bs, IpcReq *req, IpcResp *resp) {
    uint32_t vlen = IN(uint32_t, 4);
    int32_t flags = IN(int32_t, 8);
    IpcBuf *b = out_buf(req, 0);
    uint8_t *p = b && b->addr ? (uint8_t *)(uintptr_t)b->addr : NULL;
    size_t n = p ? (size_t)b->size : 0, pos = 1;
    if (!p || !n || p[0] != 8 || vlen > SENDMMSG_MAX) { set_bsd_ret(resp, -1, p ? BSD_EINVAL : BSD_EFAULT); return; }
    struct { size_t name_off, name_len, iov_off, total, len_off; uint32_t iovlen, controllen; } m[SENDMMSG_MAX];
#define NEED(k) do { if ((k) > n - pos) { set_bsd_ret(resp, -1, BSD_EINVAL); return; } } while (0)
    for (uint32_t i = 0; i < vlen; i++) {
        uint32_t u;
        NEED(4); memcpy(&u, p + pos, 4); pos += 4;
        m[i].name_off = pos, m[i].name_len = u;
        NEED(u); pos += u;
        NEED(4); memcpy(&m[i].iovlen, p + pos, 4); pos += 4;
        if ((int32_t)m[i].iovlen < 0 || m[i].iovlen > 1024) { set_bsd_ret(resp, -1, BSD_EINVAL); return; }
        m[i].iov_off = pos, m[i].total = 0;
        for (uint32_t j = 0; j < m[i].iovlen; j++) {
            uint64_t l;
            NEED(8); memcpy(&l, p + pos, 8); pos += 8;
            NEED(l); pos += (size_t)l;
            m[i].total += (size_t)l;
        }
        NEED(4); memcpy(&m[i].controllen, p + pos, 4); pos += 4;
        NEED(m[i].controllen); pos += m[i].controllen;
        NEED(8); pos += 4;  // msg_flags
        m[i].len_off = pos; pos += 4;
    }
#undef NEED
    int sent = 0, err = 0;
    uint64_t tx_total = 0;
    bool tmp_nb = false;
#ifndef MSG_DONTWAIT
    tmp_nb = (flags & BSD_MSG_DONTWAIT) && !bs->nonblocking;
    if (tmp_nb) apply_host_nonblocking(bs->sock, true);
#endif
    for (uint32_t i = 0; i < vlen; i++) {
        if (m[i].controllen) { err = BSD_EOPNOTSUPP; break; }
        struct sockaddr_storage ss;
        socklen_t slen = 0;
        if (m[i].name_len && net_bsd_sockaddr_to_host(p + m[i].name_off, m[i].name_len, &ss, &slen) != 0) {
            err = BSD_EINVAL;
            break;
        }
        char *data = malloc(m[i].total ? m[i].total : 1);
        if (!data) { err = BSD_ENOMEM; break; }
        size_t q = m[i].iov_off, w = 0;
        for (uint32_t j = 0; j < m[i].iovlen; j++) {
            uint64_t l;
            memcpy(&l, p + q, 8);
            memcpy(data + w, p + q + 8, (size_t)l);
            q += 8 + (size_t)l, w += (size_t)l;
        }
        int r = (int)sendto(bs->sock, data, (int)m[i].total, translate_send_recv_flags(flags),
                            slen ? (const struct sockaddr *)&ss : NULL, slen);
        if (r < 0) err = net_last_bsd_errno(false);
        nxe_tx(bs, r, slen ? &ss : NULL, slen);
        if (r > 0 && bs->nxe_class) tlsp_feed(&bs->tlsp, IN(int32_t, 0), 0, data, (size_t)r);
        free(data);
        if (r < 0) break;
        uint32_t ml = (uint32_t)r;
        memcpy(p + m[i].len_off, &ml, 4);
        tx_total += ml;
        sent++;
        if ((size_t)r < m[i].total) break;
    }
    if (tmp_nb) apply_host_nonblocking(bs->sock, false);
    if (net_trace_enabled()) LOG("[bsd] SendMMsg fd %d: %d of %u message(s) sent, %zu bytes asked (flags 0x%x)%s\n", IN(int32_t, 0), sent, vlen,
                                 vlen ? m[0].total : 0, (unsigned)flags, sent || !err ? "" : " (error)");
    if (!sent && err && net_trace_enabled()) LOG("[bsd] SendMMsg fd %d: errno %d\n", IN(int32_t, 0), err);
    tls_time(bs, IN(int32_t, 0), "SendMMsg", sent, vlen, tx_total, sent ? sent : (vlen ? -1 : 0), sent ? 0 : err, false);
    if (sent) set_bsd_ret(resp, sent, 0);
    else set_bsd_ret(resp, vlen ? -1 : 0, vlen ? err : 0);
}

/* cmd 29 RecvMMsg. The contract, from the same SDK: proxy f_70083c2584 (request 0x1d), processor InRaw<4,4,0> fd,
 * InRaw<4,4,4> vlen, InRaw<4,4,8> flags, InRaw<16,8,16> a timespec {i64 sec, i64 nsec} (from the TimeSpan*, {0,0} for
 * none), Buffer<0, 6> (B), OutRaw ret +0, errno +4. nn::socket::detail::RecvMsg (0x70083bb8d0) is RecvMMsg with one
 * message (0x70083bb9b0, vtable slot 0x108). Not SendMMsg's mirror:
 * - the request (f_70083bbeb0 in mode 0) has SendMMsg's layout with the room only: byte 8; per message u32 namelen +
 *   namelen bytes, u32 iovlen, per iov u64 len + len bytes, u32 controllen + bytes, u32 flags, u32 msg_len;
 * - the answer is read back (f_70083bc0e0 in mode 1, from byte 1, for `ret` messages) by the lengths written in it,
 *   packed: namelen and the source address (copied to msg_name), iovlen (msg_iovlen), per iov the bytes received
 *   there (iov_len is overwritten with it) and the bytes, controllen, msg_flags, msg_len. So the answer is written
 *   packed from byte 1 - never longer than the request, every length within what the game reserved.
 * The first message waits as the socket (and MSG_DONTWAIT) say; later ones only take what is already there (as
 * MSG_WAITFORONE): the timeout is not applied. A stream's end is one message of 0 bytes, and the batch stops there.
 * Control data: none is received (controllen 0). Only counts are traced, never the data. */
static void bsd_recvmmsg(BsdSocket *bs, IpcReq *req, IpcResp *resp) {
    uint32_t vlen = IN(uint32_t, 4);
    int32_t flags = IN(int32_t, 8);
    IpcBuf *b = out_buf(req, 0);
    uint8_t *p = b && b->addr ? (uint8_t *)(uintptr_t)b->addr : NULL;
    size_t n = p ? (size_t)b->size : 0, pos = 1;
    if (!p || !n || p[0] != 8 || vlen > SENDMMSG_MAX) { set_bsd_ret(resp, -1, p ? BSD_EINVAL : BSD_EFAULT); return; }
    struct { uint32_t name_cap, iovlen; size_t iov_at, total; } m[SENDMMSG_MAX];
#define NEED(k) do { if ((k) > n - pos) { set_bsd_ret(resp, -1, BSD_EINVAL); return; } } while (0)
    for (uint32_t i = 0; i < vlen; i++) {
        NEED(4); memcpy(&m[i].name_cap, p + pos, 4); pos += 4;
        NEED(m[i].name_cap); pos += m[i].name_cap;
        NEED(4); memcpy(&m[i].iovlen, p + pos, 4); pos += 4;
        if ((int32_t)m[i].iovlen < 0 || m[i].iovlen > 1024) { set_bsd_ret(resp, -1, BSD_EINVAL); return; }
        m[i].iov_at = pos, m[i].total = 0;
        for (uint32_t j = 0; j < m[i].iovlen; j++) {
            uint64_t l;
            NEED(8); memcpy(&l, p + pos, 8); pos += 8;
            NEED(l); pos += (size_t)l;
            m[i].total += (size_t)l;
        }
        uint32_t cl;
        NEED(4); memcpy(&cl, p + pos, 4); pos += 4;
        NEED(cl); pos += cl;
        NEED(8); pos += 8;  // msg_flags, msg_len
    }
#undef NEED
    // the iov capacities, read before the answer is packed over the request
    uint64_t *caps = NULL;
    size_t ncaps = 0;
    for (uint32_t i = 0; i < vlen; i++) ncaps += m[i].iovlen;
    if (ncaps && !(caps = malloc(ncaps * sizeof *caps))) { set_bsd_ret(resp, -1, BSD_ENOMEM); return; }
    for (uint32_t i = 0, k = 0; i < vlen; i++) {
        size_t q = m[i].iov_at;
        for (uint32_t j = 0; j < m[i].iovlen; j++, k++) {
            memcpy(&caps[k], p + q, 8);
            q += 8 + (size_t)caps[k];
        }
    }
    int got = 0, err = 0;
    size_t w = 1, k0 = 0;
    uint64_t rx_total = 0;
    for (uint32_t i = 0; i < vlen; k0 += m[i].iovlen, i++) {
        char *data = malloc(m[i].total ? m[i].total : 1);
        if (!data) { err = BSD_ENOMEM; break; }
        int f = translate_send_recv_flags(flags);
        bool tmp_nb = false, zr = !i && zero_room_stream_read(bs, m[0].total, flags);
        if (zr) {
#ifdef MSG_DONTWAIT
            f |= MSG_DONTWAIT;
#else
            tmp_nb = true;
#endif
        }
        if (i) {  // later messages: only what is already there
#ifdef MSG_DONTWAIT
            f |= MSG_DONTWAIT;
#else
            tmp_nb = !bs->nonblocking;
#endif
        }
#ifndef MSG_DONTWAIT
        if (!i) tmp_nb = tmp_nb || ((flags & BSD_MSG_DONTWAIT) && !bs->nonblocking);  // (tmp_nb: a zero-room read)
#endif
        if (tmp_nb) apply_host_nonblocking(bs->sock, true);
        struct sockaddr_storage ss;
        socklen_t slen = sizeof ss;
        int r = (int)recvfrom(bs->sock, data, (int)m[i].total, f, (struct sockaddr *)&ss, &slen);
        int e = r < 0 ? net_last_bsd_errno(false) : 0;
        if (tmp_nb) apply_host_nonblocking(bs->sock, false);
        if (r < 0 && zr && e == BSD_EAGAIN) r = 0, e = 0, slen = 0;  // (no room, nothing there: 0 bytes, as Horizon)
        if (r < 0) {
            free(data);
            if (!i) err = e;
            break;
        }
        nxe_rx(bs, r, r > 0 && slen ? &ss : NULL, slen);
        if (r > 0 && bs->nxe_class) tlsp_feed(&bs->tlsp, IN(int32_t, 0), 1, data, (size_t)r);
        rx_total += (uint64_t)r;
        // packed answer for this message
        uint8_t name[sizeof(BsdSockAddrIn6)];
        uint32_t nlen = 0;
        if (m[i].name_cap && slen && net_host_sockaddr_to_bsd((struct sockaddr *)&ss, slen, name, sizeof name, &nlen) == 0) {
            if (nlen > m[i].name_cap) nlen = m[i].name_cap;
        } else nlen = 0;
        memcpy(p + w, &nlen, 4), w += 4;
        memcpy(p + w, name, nlen), w += nlen;
        memcpy(p + w, &m[i].iovlen, 4), w += 4;
        size_t left = (size_t)r, from = 0;
        for (uint32_t j = 0; j < m[i].iovlen; j++) {
            uint64_t l = caps[k0 + j] < left ? caps[k0 + j] : left;
            memcpy(p + w, &l, 8), w += 8;
            memcpy(p + w, data + from, (size_t)l), w += (size_t)l;
            from += (size_t)l, left -= (size_t)l;
        }
        uint32_t zero = 0, ml = (uint32_t)r;
        memcpy(p + w, &zero, 4), w += 4;  // controllen
        memcpy(p + w, &zero, 4), w += 4;  // msg_flags
        memcpy(p + w, &ml, 4), w += 4;
        free(data);
        got++;
        if (!r && bs->type == BSD_SOCK_STREAM) break;  // (the peer closed: nothing follows)
    }
    free(caps);
    if (net_trace_enabled())
        LOG("[bsd] RecvMMsg fd %d: %d of %u message(s), %llu bytes (room %zu, flags 0x%x)%s%s\n", IN(int32_t, 0), got, vlen,
            (unsigned long long)rx_total, vlen ? m[0].total : 0, (unsigned)flags,
            // (a 0-byte answer is the peer's end only with room for data; with none it says nothing)
            got && !rx_total ? (vlen && m[0].total ? " - end of stream (peer closed)" : " - no room asked") : "",
            got || !err ? "" : " (error)");
    if (!got && err && net_trace_enabled()) LOG("[bsd] RecvMMsg fd %d: errno %d\n", IN(int32_t, 0), err);
    tls_time(bs, IN(int32_t, 0), "RecvMMsg", got, vlen, rx_total, got ? got : (vlen ? -1 : 0), got ? 0 : err,
             got && !rx_total && vlen && m[0].total);
    if (got) set_bsd_ret(resp, got, 0);
    else set_bsd_ret(resp, vlen ? -1 : 0, vlen ? err : 0);
}

static void bsd_setsockopt(BsdSocket *bs, IpcReq *req, IpcResp *resp) {
    int32_t level = IN(int32_t, 4);
    int32_t optname = IN(int32_t, 8);
    IpcBuf *inb = in_buf(req, 0);
    if (!inb || !inb->addr || !inb->size) {
        set_bsd_ret(resp, -1, BSD_EINVAL);
        return;
    }
    int hlevel = -1, hopt = -1;
    const void *optval = (const void *)(uintptr_t)inb->addr;
    socklen_t optlen = (socklen_t)inb->size;
#ifdef _WIN32
    DWORD win_ms = 0;
#else
    struct timeval tv_buf;
#endif
    if (level == BSD_SOL_SOCKET) {
        hlevel = SOL_SOCKET;
        switch (optname) {
        case BSD_SO_REUSEADDR: hopt = SO_REUSEADDR; break;
        case BSD_SO_KEEPALIVE: hopt = SO_KEEPALIVE; break;
        case BSD_SO_BROADCAST: hopt = SO_BROADCAST; break;
        case BSD_SO_LINGER: hopt = SO_LINGER; break;
        case BSD_SO_OOBINLINE: hopt = SO_OOBINLINE; break;
        case BSD_SO_SNDBUF: hopt = SO_SNDBUF; break;
        case BSD_SO_RCVBUF: hopt = SO_RCVBUF; break;
#ifdef SO_REUSEPORT
        case BSD_SO_REUSEPORT: hopt = SO_REUSEPORT; break;
#else
        case BSD_SO_REUSEPORT: hopt = SO_REUSEADDR; break;
#endif
        case BSD_SO_SNDTIMEO:
        case BSD_SO_RCVTIMEO:
            hopt = (optname == BSD_SO_SNDTIMEO) ? SO_SNDTIMEO : SO_RCVTIMEO;
            if (optlen >= 16) {
                int64_t sec = *(const int64_t *)optval;
                int64_t usec = *((const int64_t *)optval + 1);
#ifdef _WIN32
                win_ms = (DWORD)(sec * 1000 + usec / 1000);
                optval = &win_ms;
                optlen = sizeof win_ms;
#else
                tv_buf.tv_sec = (time_t)sec;
                tv_buf.tv_usec = (suseconds_t)usec;
                optval = &tv_buf;
                optlen = sizeof tv_buf;
#endif
            }
            break;
        default: break;
        }
    } else if (level == BSD_IPPROTO_TCP && optname == BSD_TCP_NODELAY) {
        hlevel = IPPROTO_TCP;
        hopt = TCP_NODELAY;
    } else if (level == BSD_IPPROTO_IPV6 && optname == BSD_IPV6_V6ONLY) {
        hlevel = IPPROTO_IPV6;
        hopt = IPV6_V6ONLY;
    }

    if (hlevel < 0 || hopt < 0) {
        set_bsd_ret(resp, 0, 0);  // ignore unsupported non-critical socket options cleanly
        return;
    }
    int r = setsockopt(bs->sock, hlevel, hopt, (const char *)optval, optlen);
    set_bsd_ret(resp, r == 0 ? 0 : -1, r == 0 ? 0 : net_last_bsd_errno(false));
}

static void bsd_getsockopt(BsdSocket *bs, IpcReq *req, IpcResp *resp) {
    int32_t level = IN(int32_t, 4);
    int32_t optname = IN(int32_t, 8);
    IpcBuf *outb = out_buf(req, 0);
    if (!outb || !outb->addr || !outb->size) {
        set_bsd_ret_len(resp, -1, BSD_EINVAL, 0);
        return;
    }
    if (level == BSD_SOL_SOCKET && optname == BSD_SO_ERROR && outb->size >= 4) {
        int err = 0;
        socklen_t len = sizeof err;
        int r = getsockopt(bs->sock, SOL_SOCKET, SO_ERROR, (char *)&err, &len);
        if (r != 0) {
            set_bsd_ret_len(resp, -1, net_last_bsd_errno(false), 0);
            return;
        }
        *(int32_t *)(uintptr_t)outb->addr = net_host_err_to_bsd(err, true);
        set_bsd_ret_len(resp, 0, 0, 4);
        return;
    }
    if (level == BSD_SOL_SOCKET && optname == BSD_SO_TYPE && outb->size >= 4) {
        *(int32_t *)(uintptr_t)outb->addr = bs->type;
        set_bsd_ret_len(resp, 0, 0, 4);
        return;
    }
    int hlevel = -1, hopt = -1;
    if (level == BSD_SOL_SOCKET) {
        hlevel = SOL_SOCKET;
        if (optname == BSD_SO_SNDBUF) hopt = SO_SNDBUF;
        else if (optname == BSD_SO_RCVBUF) hopt = SO_RCVBUF;
        else if (optname == BSD_SO_KEEPALIVE) hopt = SO_KEEPALIVE;
        else if (optname == BSD_SO_REUSEADDR) hopt = SO_REUSEADDR;
    } else if (level == BSD_IPPROTO_TCP && optname == BSD_TCP_NODELAY) {
        hlevel = IPPROTO_TCP;
        hopt = TCP_NODELAY;
    }
    if (hlevel < 0 || hopt < 0) {
        set_bsd_ret_len(resp, -1, BSD_ENOPROTOOPT, 0);
        return;
    }
    socklen_t len = (socklen_t)outb->size;
    int r = getsockopt(bs->sock, hlevel, hopt, (char *)(uintptr_t)outb->addr, &len);
    set_bsd_ret_len(resp, r == 0 ? 0 : -1, r == 0 ? 0 : net_last_bsd_errno(false), r == 0 ? (uint32_t)len : 0);
}

static void bsd_handler(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    net_platform_init();
    bool on = net_is_enabled();
    if (net_trace_enabled()) LOG("[bsd] %s cmd %u (enabled=%d)\n", s->name, req->cmd, on);

    switch (req->cmd) {
    case 0:   // RegisterClient
    case 33:  // Initialize2
        OUT(uint32_t, 0) = 0;
        resp_size(resp, 4);
        return;
    case 1:   // StartMonitoring
    case 32:  // RegisterResourceStatisticsName
        return;
    case 2:   // Socket(domain, type, protocol)
    case 3: { // SocketExempt
        if (!on) {
            set_bsd_ret(resp, -1, BSD_ENETDOWN);
            return;
        }
        int32_t dom = IN(int32_t, 0), typ = IN(int32_t, 4), proto = IN(int32_t, 8);
        int hdom = net_bsd_domain_to_host(dom);
        int htyp = net_bsd_type_to_host(typ);
        if (hdom < 0 || htyp < 0) {
            set_bsd_ret(resp, -1, BSD_EAFNOSUPPORT);
            return;
        }
        net_sock_t hs = socket(hdom, htyp, proto);
        if (hs == NET_BAD_SOCK) {
            set_bsd_ret(resp, -1, net_last_bsd_errno(false));
            return;
        }
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(hs, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&one, sizeof one);
#endif
        int fd = alloc_fd(hs, dom, typ, proto);
        if (fd < 0) {
            net_sock_close(hs);
            set_bsd_ret(resp, -1, BSD_EMFILE);
            return;
        }
        set_bsd_ret(resp, fd, 0);
        return;
    }
    case 5:  // Select
        if (!on) { set_bsd_ret(resp, -1, BSD_ENETDOWN); return; }
        bsd_handle_select(req, resp);
        return;
    case 6:  // Poll
        if (!on) { set_bsd_ret(resp, -1, BSD_ENETDOWN); return; }
        bsd_handle_poll(req, resp);
        return;
    case 23: { // ShutdownAllSockets
        pthread_mutex_lock(&g_bsd_lock);
        int32_t how = IN(int32_t, 0);
        for (int i = 0; i < MAX_BSD_FDS; i++) {
            if (g_fds[i] && g_fds[i]->sock != NET_BAD_SOCK) shutdown(g_fds[i]->sock, how);
        }
        pthread_mutex_unlock(&g_bsd_lock);
        set_bsd_ret(resp, 0, 0);
        return;
    }
    default:
        break;
    }

    if (!on) {
        set_bsd_ret(resp, -1, BSD_ENETDOWN);
        return;
    }

    if (req->cmd == 31) {  // EventFd(initval, flags): its first word is the flags, not a descriptor
        bsd_eventfd_create(req, resp);
        return;
    }

    int32_t fd = IN(int32_t, 0);
    if (req->cmd == 26) {  // Close(fd)
        pthread_mutex_lock(&g_bsd_lock);
        BsdSocket *bs = (fd >= 0 && fd < MAX_BSD_FDS) ? g_fds[fd] : NULL;
        if (bs) {
            g_fds[fd] = NULL;
            if (bs->ev) {  // (its waiters get EBADF - unless a duplicate still names it)
                bool shared = false;
                for (int i = 0; i < MAX_BSD_FDS && !shared; i++) shared = g_fds[i] == bs;
                if (!shared) evfd_mark_closed(bs->ev);
            }
            // Wake any thread currently blocked in recv/poll/accept on this socket
            if (bs->refs > 1 && bs->sock != NET_BAD_SOCK) {
#ifdef _WIN32
                shutdown(bs->sock, SD_BOTH);
#else
                shutdown(bs->sock, SHUT_RDWR);
#endif
            }
        }
        pthread_mutex_unlock(&g_bsd_lock);
        if (!bs) {
            set_bsd_ret(resp, -1, BSD_EBADF);
            return;
        }
        if (bs->nxe_class)
            LOG("[npln-stage] %s %s: closed by the game (sent %llu bytes, received %llu bytes)\n", nxe_kind(bs),
                nxe_host_class_name(bs->nxe_class), (unsigned long long)bs->nxe_tx, (unsigned long long)bs->nxe_rx);
        if (bs->type == BSD_SOCK_DGRAM) {
            uint64_t n1_tx = __atomic_load_n(&bs->nxe_nncs1_tx, __ATOMIC_RELAXED);
            uint64_t n1_rx = __atomic_load_n(&bs->nxe_nncs1_rx, __ATOMIC_RELAXED);
            uint64_t n2_tx = __atomic_load_n(&bs->nxe_nncs2_tx, __ATOMIC_RELAXED);
            uint64_t n2_rx = __atomic_load_n(&bs->nxe_nncs2_rx, __ATOMIC_RELAXED);
            if (n1_tx || n1_rx || n2_tx || n2_rx)
                LOG("[npln-stage] NAT check summary: nncs1 tx=%llu rx=%llu, nncs2 tx=%llu rx=%llu\n",
                    (unsigned long long)n1_tx, (unsigned long long)n1_rx,
                    (unsigned long long)n2_tx, (unsigned long long)n2_rx);
        }
        put_fd(bs);
        set_bsd_ret(resp, 0, 0);
        return;
    }

    BsdSocket *bs = get_fd(fd);
    if (!bs) {
        set_bsd_ret(resp, -1, BSD_EBADF);
        return;
    }
    if (bs->ev && req->cmd != 27) {  // (DuplicateSocket below is the same for both)
        if (req->cmd == 25) bsd_eventfd_read(bs, req, resp);
        else if (req->cmd == 24) bsd_eventfd_write(bs, req, resp);
        else bsd_eventfd_other(s, bs, req, resp);
        put_fd(bs);
        return;
    }

    switch (req->cmd) {
    case 8: {  // Recv(fd, flags, out_buf)
        int32_t flags = IN(int32_t, 4);
        IpcBuf *b = out_buf(req, 0);
        if (!b || !b->addr) { set_bsd_ret(resp, -1, BSD_EFAULT); break; }
        bool tmp_nb = false, zr = zero_room_stream_read(bs, b->size, flags);  // (see zero_room_stream_read)
        int hf = translate_send_recv_flags(flags);
#ifdef MSG_DONTWAIT
        if (zr) hf |= MSG_DONTWAIT;
#else
        tmp_nb = ((flags & BSD_MSG_DONTWAIT) && !bs->nonblocking) || zr;
        if (tmp_nb) apply_host_nonblocking(bs->sock, true);
#endif
        int r = (int)recv(bs->sock, (char *)(uintptr_t)b->addr, (int)b->size, hf);
        int err = r < 0 ? net_last_bsd_errno(false) : 0;
        if (tmp_nb) apply_host_nonblocking(bs->sock, false);
        if (r < 0 && zr && err == BSD_EAGAIN) r = 0, err = 0;
        nxe_rx(bs, r, NULL, 0);
        set_bsd_ret(resp, r, err);
        break;
    }
    case 9: {  // RecvFrom(fd, flags, out_buf, out_sockaddr)
        int32_t flags = IN(int32_t, 4);
        IpcBuf *b = out_buf(req, 0);
        IpcBuf *ab = out_buf(req, 1);
        if (!b || !b->addr) { set_bsd_ret_len(resp, -1, BSD_EFAULT, 0); break; }
        struct sockaddr_storage ss;
        socklen_t slen = sizeof ss;
        bool tmp_nb = false, zr = zero_room_stream_read(bs, b->size, flags);  // (see zero_room_stream_read)
        int hf = translate_send_recv_flags(flags);
#ifdef MSG_DONTWAIT
        if (zr) hf |= MSG_DONTWAIT;
#else
        tmp_nb = ((flags & BSD_MSG_DONTWAIT) && !bs->nonblocking) || zr;
        if (tmp_nb) apply_host_nonblocking(bs->sock, true);
#endif
        int r = (int)recvfrom(bs->sock, (char *)(uintptr_t)b->addr, (int)b->size, hf, (struct sockaddr *)&ss, &slen);
        int err = r < 0 ? net_last_bsd_errno(false) : 0;
        if (tmp_nb) apply_host_nonblocking(bs->sock, false);
        if (r < 0 && zr && err == BSD_EAGAIN) r = 0, err = 0, slen = 0;
        nxe_rx(bs, r, r > 0 ? &ss : NULL, slen);
        uint32_t bsd_alen = 0;
        if (r >= 0 && ab && ab->addr && ab->size) {
            net_host_sockaddr_to_bsd((struct sockaddr *)&ss, slen, (void *)(uintptr_t)ab->addr, ab->size, &bsd_alen);
        }
        set_bsd_ret_len(resp, r, err, bsd_alen);
        break;
    }
    case 10: {  // Send(fd, flags, in_buf)
        int32_t flags = IN(int32_t, 4);
        IpcBuf *b = in_buf(req, 0);
        if (!b || !b->addr) { set_bsd_ret(resp, -1, BSD_EFAULT); break; }
        bool tmp_nb = false;
#ifndef MSG_DONTWAIT
        tmp_nb = (flags & BSD_MSG_DONTWAIT) && !bs->nonblocking;
        if (tmp_nb) apply_host_nonblocking(bs->sock, true);
#endif
        int r = (int)send(bs->sock, (const char *)(uintptr_t)b->addr, (int)b->size, translate_send_recv_flags(flags));
        int err = r < 0 ? net_last_bsd_errno(false) : 0;
        if (tmp_nb) apply_host_nonblocking(bs->sock, false);
        nxe_tx(bs, r, NULL, 0);
        set_bsd_ret(resp, r, err);
        break;
    }
    case 11: {  // SendTo(fd, flags, in_buf, in_sockaddr)
        int32_t flags = IN(int32_t, 4);
        IpcBuf *b = in_buf(req, 0);
        IpcBuf *ab = in_buf(req, 1);
        if (!b || !b->addr) { set_bsd_ret(resp, -1, BSD_EFAULT); break; }
        struct sockaddr_storage ss;
        socklen_t slen = 0;
        if (ab && ab->addr && ab->size) {
            if (net_bsd_sockaddr_to_host((const void *)(uintptr_t)ab->addr, ab->size, &ss, &slen) != 0) {
                set_bsd_ret(resp, -1, BSD_EINVAL);
                break;
            }
        }
        int r = (int)sendto(bs->sock, (const char *)(uintptr_t)b->addr, (int)b->size,
                            translate_send_recv_flags(flags),
                            slen ? (const struct sockaddr *)&ss : NULL, slen);
        nxe_tx(bs, r, slen ? &ss : NULL, slen);
        set_bsd_ret(resp, r, r < 0 ? net_last_bsd_errno(false) : 0);
        break;
    }
    case 12: {  // Accept(fd, out_sockaddr)
        IpcBuf *ab = out_buf(req, 0);
        struct sockaddr_storage ss;
        socklen_t slen = sizeof ss;
        net_sock_t ns = accept(bs->sock, (struct sockaddr *)&ss, &slen);
        if (ns == NET_BAD_SOCK) {
            set_bsd_ret_len(resp, -1, net_last_bsd_errno(false), 0);
            break;
        }
        int nfd = alloc_fd(ns, bs->domain, bs->type, bs->proto);
        if (nfd < 0) {
            net_sock_close(ns);
            set_bsd_ret_len(resp, -1, BSD_EMFILE, 0);
            break;
        }
        uint32_t bsd_alen = 0;
        if (ab && ab->addr && ab->size) {
            net_host_sockaddr_to_bsd((struct sockaddr *)&ss, slen, (void *)(uintptr_t)ab->addr, ab->size, &bsd_alen);
        }
        set_bsd_ret_len(resp, nfd, 0, bsd_alen);
        break;
    }
    case 13:   // Bind(fd, in_sockaddr)
    case 14: { // Connect(fd, in_sockaddr)
        IpcBuf *ab = in_buf(req, 0);
        struct sockaddr_storage ss;
        socklen_t slen = 0;
        if (!ab || !ab->addr || net_bsd_sockaddr_to_host((const void *)(uintptr_t)ab->addr, ab->size, &ss, &slen) != 0) {
            set_bsd_ret(resp, -1, BSD_EINVAL);
            break;
        }
        bool is_conn = (req->cmd == 14);
        // npln-reference only: the game's gRPC can lose the resolved address and keep the port (Nextendo's reference
        // client documents and works around the same symptom); port 443 to 0.0.0.0/:: gets the NPLN tenant's address
        if (is_conn && nxe_fix_lost_address(&ss, slen))
            LOG("[npln-stage] tcp connect to an unspecified address on port 443: using the resolved npln-tenant address\n");
        NxeHostClass nc = is_conn && nxe_profile() == NXE_NPLN_REFERENCE ? nxe_class_of(&ss, slen) : NXE_HOST_OTHER;
        int r = is_conn ? connect(bs->sock, (const struct sockaddr *)&ss, slen)
                        : bind(bs->sock, (const struct sockaddr *)&ss, slen);
        int cerr = r == 0 ? 0 : net_last_bsd_errno(is_conn);
        if (nc != NXE_HOST_OTHER) {
            bs->nxe_class = (uint8_t)nc;
            LOG("[npln-stage] tcp connect %s: %s\n", nxe_host_class_name(nc),
                r == 0 ? "connected (TCP only)" : cerr == BSD_EINPROGRESS ? "in progress (non-blocking; completion is the game's to poll)"
                                                : "failed");
            if (r != 0 && cerr != BSD_EINPROGRESS) LOG("[npln-stage] tcp connect %s: bsd errno %d\n", nxe_host_class_name(nc), cerr);
        }
        set_bsd_ret(resp, r == 0 ? 0 : -1, cerr);
        break;
    }
    case 15:   // GetPeerName
    case 16: { // GetSockName
        IpcBuf *ab = out_buf(req, 0);
        struct sockaddr_storage ss;
        socklen_t slen = sizeof ss;
        int r = (req->cmd == 15) ? getpeername(bs->sock, (struct sockaddr *)&ss, &slen)
                                 : getsockname(bs->sock, (struct sockaddr *)&ss, &slen);
        if (r != 0) {
            set_bsd_ret_len(resp, -1, net_last_bsd_errno(false), 0);
            break;
        }
        uint32_t bsd_alen = 0;
        if (ab && ab->addr && ab->size) {
            net_host_sockaddr_to_bsd((struct sockaddr *)&ss, slen, (void *)(uintptr_t)ab->addr, ab->size, &bsd_alen);
        }
        set_bsd_ret_len(resp, 0, 0, bsd_alen);
        break;
    }
    case 17:  // GetSockOpt
        bsd_getsockopt(bs, req, resp);
        break;
    case 18: {  // Listen(fd, backlog)
        int32_t backlog = IN(int32_t, 4);
        int r = listen(bs->sock, backlog);
        set_bsd_ret(resp, r == 0 ? 0 : -1, r == 0 ? 0 : net_last_bsd_errno(false));
        break;
    }
    case 19: {  // Ioctl(fd, cmd, in_buf, out_buf)
        uint32_t cmd = IN(uint32_t, 4);
        IpcBuf *inb = in_buf(req, 0);
        IpcBuf *outb = out_buf(req, 0);
        if (cmd == BSD_FIONBIO && inb && inb->addr && inb->size >= 4) {
            bool nb = *(const uint32_t *)(uintptr_t)inb->addr != 0;
            int r = apply_host_nonblocking(bs->sock, nb);
            if (r == 0) bs->nonblocking = nb;
            set_bsd_ret(resp, r, r == 0 ? 0 : net_last_bsd_errno(false));
        } else if (cmd == BSD_FIONREAD && outb && outb->addr && outb->size >= 4) {
#ifdef _WIN32
            u_long avail = 0;
            int r = ioctlsocket(bs->sock, FIONREAD, &avail);
#else
            int avail = 0;
            int r = ioctl(bs->sock, FIONREAD, &avail);
#endif
            if (r == 0) *(uint32_t *)(uintptr_t)outb->addr = (uint32_t)avail;
            set_bsd_ret(resp, r == 0 ? 0 : -1, r == 0 ? 0 : net_last_bsd_errno(false));
        } else {
            set_bsd_ret(resp, -1, BSD_EINVAL);
        }
        break;
    }
    case 20: {  // Fcntl(fd, cmd, arg)
        int32_t cmd = IN(int32_t, 4);
        int32_t arg = IN(int32_t, 8);
        // The guest's flags are nn::socket's: O_NONBLOCK 0x800 and O_RDWR 2 (Scarlet/Violet's gRPC reads F_GETFL, sets
        // or clears 0x800 and writes it back; its own helper writes 0x802 / 0x2). Testing only FreeBSD's 4 ignored them:
        // the host socket stayed blocking, and once TLS was up the gRPC read after the server's first HTTP/2 data
        // waited for more instead of an EAGAIN, so the client never wrote its preface. 4 is still read (this runtime's
        // tests and older callers) but never answered: F_GETFL gives O_RDWR | O_NONBLOCK in nn::socket's numbers, so a
        // read-modify-write that clears 0x800 really clears it. The host side goes through apply_host_nonblocking
        // (fcntl O_NONBLOCK, or FIONBIO on Windows): no number is passed through.
        if (cmd == BSD_F_GETFL) {
            set_bsd_ret(resp, NN_SOCKET_O_RDWR | (bs->nonblocking ? NN_SOCKET_O_NONBLOCK : 0), 0);
        } else if (cmd == BSD_F_SETFL) {
            bool nb = (arg & (NN_SOCKET_O_NONBLOCK | BSD_O_NONBLOCK)) != 0;
            int r = apply_host_nonblocking(bs->sock, nb);
            if (r == 0) bs->nonblocking = nb;
            set_bsd_ret(resp, r, r == 0 ? 0 : net_last_bsd_errno(false));
        } else {
            set_bsd_ret(resp, -1, BSD_EINVAL);
        }
        break;
    }
    case 21:  // SetSockOpt
        bsd_setsockopt(bs, req, resp);
        break;
    case 22: {  // Shutdown(fd, how)
        int32_t how = IN(int32_t, 4);
        int r = shutdown(bs->sock, how);
        set_bsd_ret(resp, r == 0 ? 0 : -1, r == 0 ? 0 : net_last_bsd_errno(false));
        break;
    }
    case 24: {  // Write(fd, in_buf)
        IpcBuf *b = in_buf(req, 0);
        if (!b || !b->addr) { set_bsd_ret(resp, -1, BSD_EFAULT); break; }
        int r = (int)send(bs->sock, (const char *)(uintptr_t)b->addr, (int)b->size, translate_send_recv_flags(0));
        nxe_tx(bs, r, NULL, 0);
        set_bsd_ret(resp, r, r < 0 ? net_last_bsd_errno(false) : 0);
        break;
    }
    case 25: {  // Read(fd, out_buf)
        IpcBuf *b = out_buf(req, 0);
        if (!b || !b->addr) { set_bsd_ret(resp, -1, BSD_EFAULT); break; }
        int r = (int)recv(bs->sock, (char *)(uintptr_t)b->addr, (int)b->size, 0);
        nxe_rx(bs, r, NULL, 0);
        set_bsd_ret(resp, r, r < 0 ? net_last_bsd_errno(false) : 0);
        break;
    }
    case 27: {  // DuplicateSocket(fd)
        pthread_mutex_lock(&g_bsd_lock);
        int nfd = -1;
        for (int i = FIRST_BSD_FD; i < MAX_BSD_FDS; i++) {
            if (!g_fds[i]) {
                bs->refs++;
                g_fds[i] = bs;
                nfd = i;
                break;
            }
        }
        pthread_mutex_unlock(&g_bsd_lock);
        set_bsd_ret(resp, nfd, nfd < 0 ? BSD_EMFILE : 0);
        break;
    }
    case 29:  // RecvMMsg(fd, vlen, flags, timespec, buffer B) -> messages received
        bsd_recvmmsg(bs, req, resp);
        break;
    case 30:  // SendMMsg(fd, vlen, flags, buffer B) -> messages sent
        bsd_sendmmsg(bs, req, resp);
        break;
    default:
        LOG("[bsd] %s unhandled cmd %u\n", s->name, req->cmd);
        set_bsd_ret(resp, -1, BSD_ENOSYS);
        break;
    }

    put_fd(bs);
}

void net_bsd_shutdown_all(void) {
#ifdef _WIN32
    int how = SD_BOTH;
#else
    int how = SHUT_RDWR;
#endif
    pthread_mutex_lock(&g_bsd_lock);
    for (int i = 0; i < MAX_BSD_FDS; i++) {
        BsdSocket *bs = g_fds[i];
        if (bs && !bs->ev && bs->sock != NET_BAD_SOCK) shutdown(bs->sock, how);
    }
    pthread_mutex_unlock(&g_bsd_lock);
}

SERVICE("bsd:u", bsd_u) { bsd_handler(s, req, resp); }
SERVICE("bsd:s", bsd_s) { bsd_handler(s, req, resp); }
SERVICE("bsdcfg", bsdcfg) {
    (void)s;
    if (net_trace_enabled()) LOG("[bsdcfg] cmd %u\n", req->cmd);
    resp_size(resp, 0x10);
}
