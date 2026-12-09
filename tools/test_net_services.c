// Unit and service tests for opt-in networking (nifm, bsd, sfdnsres, nsd, ssl, acc).
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "ipc.h"
#include "settings.h"
#include "services/net_common.h"
#include "services/nextendo_id_token.h"
#include "services/nextendo_auth.h"
#include "services/nextendo_experiment.h"

#include <signal.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32
#include <net/if.h>
#endif

// Minimal kernel/settings stubs for standalone service testing
pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
static KObject *g_handles[256];
static uint32_t g_next_handle = 1;

bool bind_settings_load(const char *key, const char *val) { (void)key; (void)val; return false; }
void bind_settings_save(FILE *file) { (void)file; }
const char *g_romfs_dir = "";  // services/misc.c (aoc): unused here
void kernel_note_ipc(const char *svc, uint32_t cmd) { (void)svc, (void)cmd; }  // (crash diagnostics: ipc.c's note of a thread's last request; kernel.c's, not under test)
uint64_t kernel_current_thread_id(void) { return 1; }  // (am.c's unhandled-command log line names the thread; one fixed id here)

uint32_t kernel_new_handle(KObject *o) {
    uint32_t h = g_next_handle++;
    if (h < 256) {
        g_handles[h] = o;
        if (o) o->refs++;
    }
    return h;
}
KObject *handle_get(uint32_t h) { return h < 256 ? g_handles[h] : NULL; }
static void test_close_handle(uint32_t h) {
    if (h < 256 && g_handles[h]) {
        g_handles[h]->refs--;
        g_handles[h] = NULL;
    }
}
void kernel_signal(KObject *o) { if (o) o->signaled = true; }
KEvent *kernel_create_event_pair(uint32_t *writable, uint32_t *readable) {
    KEvent *ev = calloc(1, sizeof *ev);
    ev->type = KOBJ_EVENT;
    uint32_t h = kernel_new_handle(ev);
    if (writable) *writable = h;
    if (readable) *readable = h;
    return ev;
}

static IpcResp call_svc(Service *s, uint32_t cmd, const void *in_data, uint32_t in_size,
                        const void *a0, uint64_t a0_sz, const void *a1, uint64_t a1_sz,
                        void *b0, uint64_t b0_sz, void *b1, uint64_t b1_sz) {
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 4;
    req.cmd = cmd;
    req.data = (const uint8_t *)in_data;
    req.data_size = in_size;
    if (a0) { req.a[req.na].addr = (uint64_t)(uintptr_t)a0; req.a[req.na].size = a0_sz; req.na++; }
    if (a1) { req.a[req.na].addr = (uint64_t)(uintptr_t)a1; req.a[req.na].size = a1_sz; req.na++; }
    if (b0) { req.b[req.nb].addr = (uint64_t)(uintptr_t)b0; req.b[req.nb].size = b0_sz; req.nb++; }
    if (b1) { req.b[req.nb].addr = (uint64_t)(uintptr_t)b1; req.b[req.nb].size = b1_sz; req.nb++; }
    s->handler(s, &req, &resp);
    return resp;
}

static void close_svc(Service *s) {
    if (!s) return;
    if (s->on_close) s->on_close(s);
    free((void *)s->name);
    free(s);
}

static void test_offline_defaults(void) {
    assert(g_settings.net_enabled == false);
    assert(!net_is_enabled());

    // nifm:u offline state
    Service *nifm = service_lookup("nifm:u");
    IpcResp r = call_svc(nifm, 5, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *gen = r.objects[0];

    // IGeneralService command IDs are ABI-visible: cmd 2 creates a scan request,
    // cmd 4 creates an IRequest, and cmd 5 reads the current network profile.
    r = call_svc(gen, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *scan = r.objects[0];
    assert(strcmp(scan->name, "nifm:IScanRequest") == 0);
    close_svc(scan);

    int32_t requirement_preset = 2;
    r = call_svc(gen, 4, &requirement_preset, sizeof requirement_preset, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *created_req = r.objects[0];
    assert(strcmp(created_req->name, "nifm:IRequest") == 0);
    close_svc(created_req);

    uint8_t profile[0x17c] = {0};
    r = call_svc(gen, 5, NULL, 0, NULL, 0, NULL, 0, profile, sizeof profile, NULL, 0);
    assert(r.result != 0);

    r = call_svc(gen, 21, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetInternetConnectionStatus
    assert(r.result == 0 && r.data[2] == 0);  // state == 0 (offline)

    r = call_svc(gen, 18, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetCurrentIpAddress
    assert(r.result != 0);

    r = call_svc(gen, 26, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // IsAnyInternetRequestAccepted
    assert(r.result == 0 && r.data[0] == 0);

    r = call_svc(gen, 4, &requirement_preset, sizeof requirement_preset, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // CreateRequest
    assert(r.result == 0 && r.nobjects == 1);
    Service *nreq = r.objects[0];
    call_svc(nreq, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // Submit
    r = call_svc(nreq, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetRequestState
    assert(*(uint32_t *)r.data == 1);  // Error
    r = call_svc(nreq, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetResult
    assert(r.result != 0);
    r = call_svc(nreq, 21, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetAppletInfo (no applet -> error)
    assert(r.result != 0);
    close_svc(nreq);
    close_svc(gen);
    close_svc(nifm);

    // bsd:u offline
    Service *bsd = service_lookup("bsd:u");
    uint32_t sock_in[3] = {BSD_AF_INET, BSD_SOCK_STREAM, BSD_IPPROTO_TCP};
    r = call_svc(bsd, 2, sock_in, sizeof sock_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(*(int32_t *)r.data == -1 && *(int32_t *)(r.data + 4) == BSD_ENETDOWN);
    close_svc(bsd);

    // sfdnsres offline
    Service *dns = service_lookup("sfdnsres");
    uint8_t dns_in[8] = {0};
    uint8_t dns_out[256] = {0};
    r = call_svc(dns, 6, dns_in, sizeof dns_in, "localhost", 10, "80", 3, dns_out, sizeof dns_out, NULL, 0);
    assert(*(int32_t *)r.data == BSD_ENETDOWN && *(int32_t *)(r.data + 4) != 0);
    close_svc(dns);

    // nsd:u offline
    Service *nsd = service_lookup("nsd:u");
    char nsd_out[128] = {0};
    r = call_svc(nsd, 20, NULL, 0, "api.lp1.npln.nintendo.net", 26, NULL, 0, nsd_out, sizeof nsd_out, NULL, 0);
    assert(r.result != 0);
    close_svc(nsd);

    // acc:u0 CheckAvailability offline
    Service *acc = service_lookup("acc:u0");
    r = call_svc(acc, 101, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *mgr = r.objects[0];
    r = call_svc(mgr, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result != 0);
    r = call_svc(mgr, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // EnsureIdTokenCacheAsync
    assert(r.result == 0 && r.nobjects == 1);
    Service *actx = r.objects[0];
    r = call_svc(actx, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // HasDone
    assert(r.result == 0 && r.data[0] == 1);
    r = call_svc(actx, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetResult
    assert(r.result == MAKE_RESULT(124, 300));
    close_svc(actx);

    // Online without token: EnsureIdTokenCacheAsync must still fail with ACC_ERR_NO_TOKEN
    g_settings.net_enabled = true;
    r = call_svc(mgr, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *actx_on = r.objects[0];
    // The failure must complete (event handed out, HasDone=1) so the game's async wait returns
    // and it shows its error, instead of waiting on a context that never finishes.
    r = call_svc(actx_on, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetSystemEvent
    assert(r.result == 0);
    r = call_svc(actx_on, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // HasDone
    assert(r.result == 0 && r.data[0] == 1);
    r = call_svc(actx_on, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == MAKE_RESULT(124, 101));
    close_svc(actx_on);
    // No made-up account id or cached token on the online path either.
    r = call_svc(mgr, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetAccountId
    assert(r.result == MAKE_RESULT(124, 101));
    r = call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // LoadIdTokenCache
    assert(r.result == MAKE_RESULT(124, 101));
    g_settings.net_enabled = false;
    close_svc(mgr);
    close_svc(acc);

    // appletOE: GetLibraryAppletLaunchableEvent must be signaled, and Error applet (0xe) must complete cleanly
    Service *oe = service_lookup("appletOE");
    r = call_svc(oe, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *proxy = r.objects[0];

    r = call_svc(proxy, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // ISelfController
    Service *selfc = r.objects[0];
    r = call_svc(selfc, 9, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetLibraryAppletLaunchableEvent
    assert(r.result == 0 && r.ncopy == 1);
    KObject *launch_ev = handle_get(r.copy_handles[0]);
    assert(launch_ev && launch_ev->signaled);
    close_svc(selfc);

    r = call_svc(proxy, 11, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // ILibraryAppletCreator
    Service *creator = r.objects[0];
    uint32_t app_args[2] = {0xe, 0};
    r = call_svc(creator, 0, app_args, sizeof app_args, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // CreateLibraryApplet(Error)
    assert(r.result == 0 && r.nobjects == 1);
    Service *accessor = r.objects[0];
    r = call_svc(accessor, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetAppletStateChangedEvent
    assert(r.result == 0 && r.ncopy == 1 && handle_get(r.copy_handles[0])->signaled);
    r = call_svc(accessor, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // IsCompleted
    assert(r.result == 0 && r.data[0] == 1);
    r = call_svc(accessor, 30, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetResult
    assert(r.result == 0);
    close_svc(accessor);
    close_svc(creator);
    close_svc(proxy);
    close_svc(oe);

    printf("[test] offline defaults passed\n");
}

typedef struct {
    Service *bsd;
    int32_t fd;
    int32_t ret;
} BlockedRecvArgs;

static void *blocked_recv_thread(void *arg) {
    BlockedRecvArgs *a = (BlockedRecvArgs *)arg;
    char buf[16];
    uint32_t recv_in[2] = {(uint32_t)a->fd, 0};
    IpcResp r = call_svc(a->bsd, 8, recv_in, sizeof recv_in, NULL, 0, NULL, 0, buf, sizeof buf, NULL, 0);
    a->ret = *(int32_t *)r.data;
    return NULL;
}

// ---- cmd 29 RecvMMsg: the request holds room only (SendMMsg's layout); the answer is packed from byte 1 by the
// lengths written in it (the SDK's f_70083bc0e0, mode 1): namelen + address, iovlen, per iov u64 len + bytes,
// controllen, msg_flags, msg_len.
typedef struct { uint32_t namelen, iovlen, msg_len; uint8_t name[32]; uint64_t iov_len[4]; char data[4][32]; } RmMsg;
static size_t rm_request(uint8_t *b, uint32_t nmsg, uint32_t name_cap, uint32_t niov, const uint64_t *caps) {
    size_t w = 0;
    b[w++] = 8;
    for (uint32_t i = 0; i < nmsg; i++) {
        memcpy(b + w, &name_cap, 4), w += 4, memset(b + w, 0xEE, name_cap), w += name_cap;
        memcpy(b + w, &niov, 4), w += 4;
        for (uint32_t j = 0; j < niov; j++) memcpy(b + w, &caps[j], 8), w += 8, memset(b + w, 0xEE, caps[j]), w += caps[j];
        uint32_t z = 0;
        memcpy(b + w, &z, 4), w += 4, memcpy(b + w, &z, 4), w += 4, memcpy(b + w, &z, 4), w += 4;
    }
    return w;
}
static void rm_parse(const uint8_t *b, size_t n, int count, RmMsg *out) {  // as the SDK reads it back
    size_t r = 1;
    for (int i = 0; i < count; i++) {
        RmMsg *m = &out[i];
        memset(m, 0, sizeof *m);
        assert(r + 4 <= n), memcpy(&m->namelen, b + r, 4), r += 4;
        assert(m->namelen <= sizeof m->name && r + m->namelen <= n), memcpy(m->name, b + r, m->namelen), r += m->namelen;
        assert(r + 4 <= n), memcpy(&m->iovlen, b + r, 4), r += 4;
        assert(m->iovlen <= 4);
        for (uint32_t j = 0; j < m->iovlen; j++) {
            assert(r + 8 <= n), memcpy(&m->iov_len[j], b + r, 8), r += 8;
            assert(m->iov_len[j] < 32 && r + m->iov_len[j] <= n), memcpy(m->data[j], b + r, m->iov_len[j]), r += m->iov_len[j];
        }
        uint32_t cl, fl;
        assert(r + 12 <= n), memcpy(&cl, b + r, 4), memcpy(&fl, b + r + 4, 4), memcpy(&m->msg_len, b + r + 8, 4), r += 12;
        assert(cl == 0);
    }
}
static void test_bsd_recvmmsg(void) {
    g_settings.net_enabled = true;
    Service *bsd = service_lookup("bsd:u");
    IpcResp r;
    uint8_t buf[512];
    RmMsg mm[4];
    uint32_t tcp_in[3] = {BSD_AF_INET, BSD_SOCK_STREAM, BSD_IPPROTO_TCP}, udp_in[3] = {BSD_AF_INET, BSD_SOCK_DGRAM, BSD_IPPROTO_UDP};
    BsdSockAddrIn lo = {.sin_len = sizeof lo, .sin_family = BSD_AF_INET, .sin_addr = htonl(0x7F000001u)}, bound = {0};

    // TCP pair
    int32_t srv = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 13, &srv, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);
    call_svc(bsd, 16, &srv, 4, NULL, 0, NULL, 0, &bound, sizeof bound, NULL, 0);
    uint32_t li[2] = {(uint32_t)srv, 2};
    call_svc(bsd, 18, li, sizeof li, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t cli = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 14, &cli, 4, &bound, sizeof bound, NULL, 0, NULL, 0, NULL, 0).data == 0);
    BsdSockAddrIn peer = {0};
    int32_t acc = *(int32_t *)call_svc(bsd, 12, &srv, 4, NULL, 0, NULL, 0, &peer, sizeof peer, NULL, 0).data;
    assert(acc >= 3);
    uint32_t rin[8] = {(uint32_t)acc, 1, 0, 0, 0, 0, 0, 0};  // fd, vlen, flags, (pad), timespec {0,0}

    // one message, two iovs (4 + 8): 10 bytes split 4 + 6, iov lens rewritten, msg_len 10
    uint32_t sin[2] = {(uint32_t)cli, 0};
    r = call_svc(bsd, 10, sin, sizeof sin, "abcdefghij", 10, NULL, 0, NULL, 0, NULL, 0);
    assert(*(int32_t *)r.data == 10);
    uint64_t caps2[2] = {4, 8};
    size_t n = rm_request(buf, 1, 16, 2, caps2);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(*(int32_t *)r.data == 1 && *(int32_t *)(r.data + 4) == 0);
    rm_parse(buf, n, 1, mm);
    assert(mm[0].msg_len == 10 && mm[0].iovlen == 2 && mm[0].iov_len[0] == 4 && mm[0].iov_len[1] == 6);
    assert(!memcmp(mm[0].data[0], "abcd", 4) && !memcmp(mm[0].data[1], "efghij", 6));

    // partial read: 6 bytes waiting, room for 4 -> 4 now, 2 next time
    call_svc(bsd, 10, sin, sizeof sin, "klmnop", 6, NULL, 0, NULL, 0, NULL, 0);
    uint64_t cap4[1] = {4};
    n = rm_request(buf, 1, 0, 1, cap4);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(*(int32_t *)r.data == 1 && mm[0].msg_len == 4 && !memcmp(mm[0].data[0], "klmn", 4) && mm[0].namelen == 0);
    n = rm_request(buf, 1, 0, 1, cap4);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(*(int32_t *)r.data == 1 && mm[0].msg_len == 2 && !memcmp(mm[0].data[0], "op", 2));

    // nothing waiting + MSG_DONTWAIT -> EAGAIN, buffer untouched
    uint32_t rdw[8] = {(uint32_t)acc, 1, BSD_MSG_DONTWAIT, 0, 0, 0, 0, 0};
    n = rm_request(buf, 1, 0, 1, cap4);
    uint8_t keep[512];
    memcpy(keep, buf, n);
    r = call_svc(bsd, 29, rdw, sizeof rdw, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(*(int32_t *)r.data == -1 && *(int32_t *)(r.data + 4) == BSD_EAGAIN && !memcmp(buf, keep, n));

    // malformed: wrong first byte, truncated, vlen beyond the buffer -> EINVAL, buffer untouched
    buf[0] = 7;
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(*(int32_t *)r.data == -1 && *(int32_t *)(r.data + 4) == BSD_EINVAL);
    memcpy(buf, keep, n);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n - 3, NULL, 0);
    assert(*(int32_t *)r.data == -1 && *(int32_t *)(r.data + 4) == BSD_EINVAL && !memcmp(buf, keep, n));
    uint32_t r2[8] = {(uint32_t)acc, 2, 0, 0, 0, 0, 0, 0};
    r = call_svc(bsd, 29, r2, sizeof r2, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(*(int32_t *)r.data == -1 && *(int32_t *)(r.data + 4) == BSD_EINVAL && !memcmp(buf, keep, n));

    // the peer closes: one message of 0 bytes
    call_svc(bsd, 26, &cli, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(*(int32_t *)r.data == 1 && mm[0].msg_len == 0 && mm[0].iov_len[0] == 0);
    call_svc(bsd, 26, &acc, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &srv, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);

    // UDP: two datagrams in one call, each with its source address; a third slot finds nothing and is not counted
    int32_t ua = *(int32_t *)call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    int32_t ub = *(int32_t *)call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 13, &ua, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);
    assert(*(int32_t *)call_svc(bsd, 13, &ub, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);
    BsdSockAddrIn abound = {0}, bbound = {0};
    call_svc(bsd, 16, &ua, 4, NULL, 0, NULL, 0, &abound, sizeof abound, NULL, 0);
    call_svc(bsd, 16, &ub, 4, NULL, 0, NULL, 0, &bbound, sizeof bbound, NULL, 0);
    uint32_t sto[2] = {(uint32_t)ub, 0};
    assert(*(int32_t *)call_svc(bsd, 11, sto, sizeof sto, "one", 3, &abound, sizeof abound, NULL, 0, NULL, 0).data == 3);
    assert(*(int32_t *)call_svc(bsd, 11, sto, sizeof sto, "second", 6, &abound, sizeof abound, NULL, 0, NULL, 0).data == 6);
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
    uint64_t cap16[1] = {16};
    n = rm_request(buf, 3, sizeof(BsdSockAddrIn), 1, cap16);
    uint32_t r3[8] = {(uint32_t)ua, 3, 0, 0, 0, 0, 0, 0};
    r = call_svc(bsd, 29, r3, sizeof r3, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(*(int32_t *)r.data == 2);
    rm_parse(buf, n, 2, mm);
    assert(mm[0].msg_len == 3 && !memcmp(mm[0].data[0], "one", 3) && mm[1].msg_len == 6 && !memcmp(mm[1].data[0], "second", 6));
    for (int i = 0; i < 2; i++) {
        BsdSockAddrIn src;
        assert(mm[i].namelen == sizeof src);
        memcpy(&src, mm[i].name, sizeof src);
        assert(src.sin_family == BSD_AF_INET && src.sin_port == bbound.sin_port && src.sin_addr == htonl(0x7F000001u));
    }
    // a datagram longer than the room: truncated to it
    assert(*(int32_t *)call_svc(bsd, 11, sto, sizeof sto, "0123456789abcdefXYZ", 19, &abound, sizeof abound, NULL, 0, NULL, 0).data == 19);
    nanosleep(&ts, NULL);
    n = rm_request(buf, 1, 0, 1, cap16);
    uint32_t r1[8] = {(uint32_t)ua, 1, 0, 0, 0, 0, 0, 0};
    r = call_svc(bsd, 29, r1, sizeof r1, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(*(int32_t *)r.data == 1 && mm[0].iov_len[0] == 16 && !memcmp(mm[0].data[0], "0123456789abcdef", 16));
    call_svc(bsd, 26, &ua, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &ub, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    close_svc(bsd);
    g_settings.net_enabled = false;
    printf("[test] bsd RecvMMsg (cmd 29) passed\n");
}

#include "services/tls_peek.h"
// LARECOMP_NET_TLS_TRACE: a synthetic ClientHello (ALPN h2, SNI of the original host shape) fed in two pieces, then
// a ChangeCipherSpec + encrypted record; garbage after that, and a non-TLS stream, must stop the parser cleanly.
static int32_t bsd_ret(const IpcResp *r);
static int32_t bsd_err(const IpcResp *r);
static IpcResp bsd_close_fd(Service *bsd, int32_t fd);
#include <sys/wait.h>
// ---- LARECOMP_NET_TLS_TRACE=1: [tls-time] lines for SendMMsg / RecvMMsg on stream sockets - times, counts, result,
// errno, the end of stream; never the data. Off: no line. EAGAIN reads: no line.
static int tt_run(bool on, char *log, size_t cap) {
    char logpath[] = "/tmp/pokev_tlstime_log_XXXXXX";
    int lfd = mkstemp(logpath);
    assert(lfd >= 0);
    fflush(stderr);
    int saved = dup(2);
    dup2(lfd, 2);
    if (on) setenv("LARECOMP_NET_TLS_TRACE", "1", 1);
    else unsetenv("LARECOMP_NET_TLS_TRACE");
    g_settings.net_enabled = true;
    Service *bsd = service_lookup("bsd:u");
    uint32_t tcp_in[3] = {BSD_AF_INET, BSD_SOCK_STREAM, BSD_IPPROTO_TCP};
    IpcResp r = call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t srv = bsd_ret(&r);
    BsdSockAddrIn sa = {.sin_len = sizeof sa, .sin_family = BSD_AF_INET, .sin_port = 0, .sin_addr = htonl(0x7F000001u)};
    call_svc(bsd, 13, &srv, 4, &sa, sizeof sa, NULL, 0, NULL, 0, NULL, 0);
    BsdSockAddrIn bound = {0};
    call_svc(bsd, 16, &srv, 4, NULL, 0, NULL, 0, &bound, sizeof bound, NULL, 0);
    uint32_t listen_in[2] = {(uint32_t)srv, 4};
    call_svc(bsd, 18, listen_in, sizeof listen_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    r = call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t cli = bsd_ret(&r);
    r = call_svc(bsd, 14, &cli, 4, &bound, sizeof bound, NULL, 0, NULL, 0, NULL, 0);
    assert(bsd_ret(&r) == 0);
    BsdSockAddrIn peer = {0};
    r = call_svc(bsd, 12, &srv, 4, NULL, 0, NULL, 0, &peer, sizeof peer, NULL, 0);
    int32_t acc = bsd_ret(&r);
    // EAGAIN read first (nonblocking, nothing there): no line
    uint64_t cap8 = 8;
    uint8_t rq[64];
    size_t w = rm_request(rq, 1, 0, 1, &cap8);
    uint32_t rin[6] = {(uint32_t)acc, 1, BSD_MSG_DONTWAIT, 0, 0, 0};
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, rq, w, NULL, 0);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    // send 11 secret-ish bytes, read them, close the sender, read the end
    uint8_t mm[64];
    size_t k = 0;
    uint32_t u;
    uint64_t l;
    mm[k++] = 8;
    u = 0, memcpy(mm + k, &u, 4), k += 4;
    u = 1, memcpy(mm + k, &u, 4), k += 4;
    l = 11, memcpy(mm + k, &l, 8), k += 8, memcpy(mm + k, "SECRETBYTES", 11), k += 11;
    u = 0, memcpy(mm + k, &u, 4), k += 4, memcpy(mm + k, &u, 4), k += 4, memcpy(mm + k, &u, 4), k += 4;
    uint32_t sin[3] = {(uint32_t)cli, 1, 0};
    r = call_svc(bsd, 30, sin, sizeof sin, NULL, 0, NULL, 0, mm, k, NULL, 0);
    assert(bsd_ret(&r) == 1);
    uint64_t cap16 = 16;
    w = rm_request(rq, 1, 0, 1, &cap16);
    rin[2] = 0;
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, rq, w, NULL, 0);
    assert(bsd_ret(&r) == 1);
    // now traced: one EAGAIN read and one Poll that times out (50 ms), both summed into the next line
    w = rm_request(rq, 1, 0, 1, &cap16);
    rin[2] = BSD_MSG_DONTWAIT;
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, rq, w, NULL, 0);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    rin[2] = 0;
    struct __attribute__((packed)) { int32_t fd; int16_t events, revents; } pf = {acc, 0x1, 0};
    uint32_t pin[2] = {1, 50};
    r = call_svc(bsd, 6, pin, sizeof pin, &pf, sizeof pf, NULL, 0, &pf, sizeof pf, NULL, 0);
    assert(bsd_ret(&r) == 0);
    bsd_close_fd(bsd, cli);
    w = rm_request(rq, 1, 0, 1, &cap16);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, rq, w, NULL, 0);
    assert(bsd_ret(&r) == 1);
    bsd_close_fd(bsd, acc);
    bsd_close_fd(bsd, srv);
    unsetenv("LARECOMP_NET_TLS_TRACE");
    g_settings.net_enabled = false;
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    FILE *f = fopen(logpath, "r");
    size_t n = f ? fread(log, 1, cap - 1, f) : 0;
    if (f) fclose(f);
    log[n] = 0;
    unlink(logpath);
    close(lfd);
    return acc;
}
int bsd_tls_thread_tag(void);
static void *tt_tag_thread(void *p) { *(int *)p = bsd_tls_thread_tag(); return NULL; }
static void test_tls_time(void) {
    static char log[16384];
    // tls_peek's switch is read once per process: "off" runs in a child, before anything here reads it
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        tt_run(false, log, sizeof log);
        _exit(strstr(log, "[tls-time]") ? 1 : 0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    int acc = tt_run(true, log, sizeof log);
    char want[96];
    snprintf(want, sizeof want, "[tls-time] fd %d RecvMMsg at +", acc);
    const char *a = strstr(log, "SendMMsg at +"), *b = strstr(log, want), *c = strstr(log, "- end of stream");
    bool ok = a && b && c && strstr(a, ": 1 of 1 message(s), 11 bytes, ret 1 errno 0") &&
              strstr(b, ": 1 of 1 message(s), 11 bytes, ret 1 errno 0") && strstr(log, "0 bytes, ret 1 errno 0 - end of stream") &&
              !strstr(log, "SECRET") && !strstr(log, "errno 11") && !strstr(log, "127.0.0.1") && strstr(log, "thread ");
    // the end-of-stream line carries the poll and the EAGAIN read before it
    const char *eol = c ? strchr(c, '\n') : NULL, *bol = c;
    while (bol && bol > log && bol[-1] != '\n') bol--;
    if (ok && eol) {
        char line[512];
        snprintf(line, sizeof line, "%.*s", (int)(eol - bol), bol);
        int ms = -1;
        const char *q = strstr(line, "1 poll(s) with it (0 ready, 0 with an EventFd, ");
        if (q) sscanf(q + strlen("1 poll(s) with it (0 ready, 0 with an EventFd, "), "%d", &ms);
        ok = q && ms >= 40 && ms < 1000 && strstr(line, "longest timeout 50 ms), 1 EAGAIN read(s)");
    }
    int lines = 0;
    for (const char *q = log; (q = strstr(q, "[tls-time]")); q++) lines++;
    ok = ok && lines == 3;
    if (!ok) printf("[test] captured log:\n%s\n", log);
    assert(ok);
    printf("[test] [tls-time] lines (times and counts, never data; none for EAGAIN) passed\n");
    // kernel.c's [tls-wait] logs long waits only on threads that have touched a TLS stream: this one has, a new one not
    assert(bsd_tls_thread_tag() > 0);
    pthread_t t;
    int other = -1;
    assert(!pthread_create(&t, NULL, tt_tag_thread, &other) && !pthread_join(t, NULL));
    assert(other == 0);
    printf("[test] [tls-wait] thread tag (only threads with TLS traffic) passed\n");
}

static void test_tls_peek(void) {
    setenv("LARECOMP_NET_TLS_TRACE", "1", 1);
    uint8_t ch[256], rec[300];
    size_t n = 0;
    ch[n++] = 3, ch[n++] = 3;
    memset(ch + n, 0x11, 32), n += 32;
    ch[n++] = 0;
    ch[n++] = 0, ch[n++] = 4, ch[n++] = 0xc0, ch[n++] = 0x2f, ch[n++] = 0xc0, ch[n++] = 0x2b;
    ch[n++] = 1, ch[n++] = 0;
    const char *host = "t-secret.lp1.t.npln.srv.nintendo.net";
    size_t hl = strlen(host);
    uint8_t ex[128];
    size_t e = 0;
    ex[e++] = 0, ex[e++] = 0, ex[e++] = 0, ex[e++] = (uint8_t)(hl + 5);
    ex[e++] = 0, ex[e++] = (uint8_t)(hl + 3), ex[e++] = 0, ex[e++] = 0, ex[e++] = (uint8_t)hl;
    memcpy(ex + e, host, hl), e += hl;
    ex[e++] = 0, ex[e++] = 16, ex[e++] = 0, ex[e++] = 5, ex[e++] = 0, ex[e++] = 3, ex[e++] = 2, ex[e++] = 'h', ex[e++] = '2';
    ex[e++] = 0, ex[e++] = 13, ex[e++] = 0, ex[e++] = 6, ex[e++] = 0, ex[e++] = 4, ex[e++] = 4, ex[e++] = 3, ex[e++] = 8, ex[e++] = 4;  // sigalgs 0403,0804
    ex[e++] = 0, ex[e++] = 11, ex[e++] = 0, ex[e++] = 2, ex[e++] = 1, ex[e++] = 0;  // point formats: 0
    ex[e++] = 0, ex[e++] = 23, ex[e++] = 0, ex[e++] = 0;  // EMS
    ch[n++] = 0, ch[n++] = (uint8_t)e;
    memcpy(ch + n, ex, e), n += e;
    size_t r = 0;
    rec[r++] = 22, rec[r++] = 3, rec[r++] = 1, rec[r++] = 0, rec[r++] = (uint8_t)(n + 4);
    rec[r++] = 1, rec[r++] = 0, rec[r++] = 0, rec[r++] = (uint8_t)n;
    memcpy(rec + r, ch, n), r += n;
    rec[r++] = 20, rec[r++] = 3, rec[r++] = 3, rec[r++] = 0, rec[r++] = 1, rec[r++] = 1;
    rec[r++] = 22, rec[r++] = 3, rec[r++] = 3, rec[r++] = 0, rec[r++] = 4, memset(rec + r, 0x55, 4), r += 4;
    TlsPeek *st = NULL;
    tlsp_feed(&st, 4, 0, rec, 7);
    tlsp_feed(&st, 4, 0, rec + 7, r - 7);
    tlsp_feed(&st, 4, 0, "garbage after the stop", 22);
    uint8_t junk[8] = {'G', 'E', 'T', ' ', '/', ' ', 'H', 'T'};
    tlsp_feed(&st, 4, 1, junk, sizeof junk);
    tlsp_feed(&st, 4, 1, junk, sizeof junk);
    tlsp_free(st);
    unsetenv("LARECOMP_NET_TLS_TRACE");
    printf("[test] tls peek (structure only) passed\n");
}

static void test_bsd_tcp_udp(void) {
    g_settings.net_enabled = true;
    Service *bsd = service_lookup("bsd:u");

    // 1. TCP loopback + nonblocking connect + poll + accept + send/recv + close
    uint32_t tcp_in[3] = {BSD_AF_INET, BSD_SOCK_STREAM, BSD_IPPROTO_TCP};
    IpcResp r = call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t srv = *(int32_t *)r.data;
    assert(srv >= 3);

    int32_t one = 1;
    uint32_t opt_in[3] = {(uint32_t)srv, BSD_SOL_SOCKET, BSD_SO_REUSEADDR};
    r = call_svc(bsd, 21, opt_in, sizeof opt_in, &one, sizeof one, NULL, 0, NULL, 0, NULL, 0);
    assert(*(int32_t *)r.data == 0);

    BsdSockAddrIn sa = {.sin_len = sizeof sa, .sin_family = BSD_AF_INET, .sin_port = 0, .sin_addr = htonl(0x7F000001u)};
    r = call_svc(bsd, 13, &srv, 4, &sa, sizeof sa, NULL, 0, NULL, 0, NULL, 0);  // Bind
    assert(*(int32_t *)r.data == 0);

    BsdSockAddrIn bound = {0};
    r = call_svc(bsd, 16, &srv, 4, NULL, 0, NULL, 0, &bound, sizeof bound, NULL, 0);  // GetSockName
    assert(*(int32_t *)r.data == 0 && bound.sin_family == BSD_AF_INET && bound.sin_port != 0);

    uint32_t listen_in[2] = {(uint32_t)srv, 4};
    r = call_svc(bsd, 18, listen_in, sizeof listen_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(*(int32_t *)r.data == 0);

    r = call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t cli = *(int32_t *)r.data;
    assert(cli >= 3 && cli != srv);

    int32_t fcntl_in[3] = {cli, BSD_F_SETFL, BSD_O_NONBLOCK};
    r = call_svc(bsd, 20, fcntl_in, sizeof fcntl_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(*(int32_t *)r.data == 0);

    r = call_svc(bsd, 14, &cli, 4, &bound, sizeof bound, NULL, 0, NULL, 0, NULL, 0);  // Connect
    int32_t cret = *(int32_t *)r.data, cerr = *(int32_t *)(r.data + 4);
    assert(cret == 0 || (cret == -1 && cerr == BSD_EINPROGRESS));

    // Poll client for POLLOUT
    struct __attribute__((packed)) { int32_t fd; int16_t events; int16_t revents; } pfd[2] = {
        {cli, 0x0004, 0}, {srv, 0x0001, 0}
    };
    uint32_t poll_in[2] = {2, 2000};
    r = call_svc(bsd, 6, poll_in, sizeof poll_in, pfd, sizeof pfd, NULL, 0, pfd, sizeof pfd, NULL, 0);
    assert(*(int32_t *)r.data >= 1);

    BsdSockAddrIn peer = {0};
    r = call_svc(bsd, 12, &srv, 4, NULL, 0, NULL, 0, &peer, sizeof peer, NULL, 0);  // Accept
    int32_t acc_fd = *(int32_t *)r.data;
    assert(acc_fd >= 3);

    const char msg[] = "hello-pokev";
    uint32_t send_in[2] = {(uint32_t)cli, 0};
    r = call_svc(bsd, 10, send_in, sizeof send_in, msg, sizeof msg, NULL, 0, NULL, 0, NULL, 0);
    assert(*(int32_t *)r.data == sizeof msg);

    char rbuf[32] = {0};
    uint32_t recv_in[2] = {(uint32_t)acc_fd, 0};
    r = call_svc(bsd, 8, recv_in, sizeof recv_in, NULL, 0, NULL, 0, rbuf, sizeof rbuf, NULL, 0);
    assert(*(int32_t *)r.data == sizeof msg && !strcmp(rbuf, msg));

    // cmd 30 SendMMsg (gRPC's sendmsg): the SDK's serialized form (byte 8; per message u32 namelen + name, u32
    // iovlen, per iov u64 len + bytes, u32 controllen + control, u32 flags, u32 msg_len) in a B buffer; msg_len is
    // written back in place, nothing else changes
    {
        uint8_t mm[128], before[128];
        size_t w = 0;
        uint32_t u;
        uint64_t l;
        mm[w++] = 8;
        u = 0, memcpy(mm + w, &u, 4), w += 4;  // no name (connected)
        u = 2, memcpy(mm + w, &u, 4), w += 4;  // two iovs
        l = 5, memcpy(mm + w, &l, 8), w += 8, memcpy(mm + w, "hello", 5), w += 5;
        l = 6, memcpy(mm + w, &l, 8), w += 8, memcpy(mm + w, "-mmsg!", 6), w += 6;
        u = 0, memcpy(mm + w, &u, 4), w += 4;  // controllen
        u = 0, memcpy(mm + w, &u, 4), w += 4;  // msg_flags
        size_t len_off = w;
        u = 0xAAAAAAAAu, memcpy(mm + w, &u, 4), w += 4;
        memcpy(before, mm, w);
        uint32_t mm_in[3] = {(uint32_t)cli, 1, 0};
        r = call_svc(bsd, 30, mm_in, sizeof mm_in, NULL, 0, NULL, 0, mm, w, NULL, 0);
        assert(*(int32_t *)r.data == 1 && *(int32_t *)(r.data + 4) == 0);
        memcpy(&u, mm + len_off, 4);
        assert(u == 11 && !memcmp(mm, before, len_off));
        memset(rbuf, 0, sizeof rbuf);
        r = call_svc(bsd, 8, recv_in, sizeof recv_in, NULL, 0, NULL, 0, rbuf, sizeof rbuf, NULL, 0);
        assert(*(int32_t *)r.data == 11 && !memcmp(rbuf, "hello-mmsg!", 11));
        // malformed: wrong first byte, an iov longer than the buffer, control data -> errors, nothing sent
        memcpy(mm, before, w);
        mm[0] = 7;
        r = call_svc(bsd, 30, mm_in, sizeof mm_in, NULL, 0, NULL, 0, mm, w, NULL, 0);
        assert(*(int32_t *)r.data == -1 && *(int32_t *)(r.data + 4) == BSD_EINVAL);
        memcpy(mm, before, w);
        r = call_svc(bsd, 30, mm_in, sizeof mm_in, NULL, 0, NULL, 0, mm, w - 10, NULL, 0);
        assert(*(int32_t *)r.data == -1 && *(int32_t *)(r.data + 4) == BSD_EINVAL);
        uint8_t mc[64];
        size_t k = 0;
        mc[k++] = 8;
        u = 0, memcpy(mc + k, &u, 4), k += 4;
        u = 0, memcpy(mc + k, &u, 4), k += 4;  // no iov
        u = 4, memcpy(mc + k, &u, 4), k += 4, memset(mc + k, 0, 4), k += 4;  // 4 bytes of control
        memset(mc + k, 0, 8), k += 8;
        r = call_svc(bsd, 30, mm_in, sizeof mm_in, NULL, 0, NULL, 0, mc, k, NULL, 0);
        assert(*(int32_t *)r.data == -1 && *(int32_t *)(r.data + 4) == BSD_EOPNOTSUPP);
        uint32_t dw[2] = {(uint32_t)acc_fd, BSD_MSG_DONTWAIT};
        r = call_svc(bsd, 8, dw, sizeof dw, NULL, 0, NULL, 0, rbuf, sizeof rbuf, NULL, 0);
        assert(*(int32_t *)r.data == -1);  // (none of the failed calls sent anything)
    }

    // MSG_DONTWAIT on empty blocking socket -> BSD_EAGAIN
    uint32_t recv_dw[2] = {(uint32_t)acc_fd, BSD_MSG_DONTWAIT};
    r = call_svc(bsd, 8, recv_dw, sizeof recv_dw, NULL, 0, NULL, 0, rbuf, sizeof rbuf, NULL, 0);
    assert(*(int32_t *)r.data == -1 && *(int32_t *)(r.data + 4) == BSD_EAGAIN);

    // Close(fd) from another thread must wake a blocked Recv
    BlockedRecvArgs br = {.bsd = bsd, .fd = acc_fd, .ret = 999};
    pthread_t th;
    assert(pthread_create(&th, NULL, blocked_recv_thread, &br) == 0);
    struct timespec ts = {0, 30 * 1000 * 1000};
    nanosleep(&ts, NULL);
    r = call_svc(bsd, 26, &acc_fd, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(*(int32_t *)r.data == 0);
    pthread_join(th, NULL);
    assert(br.ret <= 0);

    r = call_svc(bsd, 26, &acc_fd, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // double close -> EBADF
    assert(*(int32_t *)r.data == -1 && *(int32_t *)(r.data + 4) == BSD_EBADF);
    call_svc(bsd, 26, &cli, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &srv, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);

    // 2. UDP loopback
    uint32_t udp_in[3] = {BSD_AF_INET, BSD_SOCK_DGRAM, BSD_IPPROTO_UDP};
    r = call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t u1 = *(int32_t *)r.data;
    r = call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t u2 = *(int32_t *)r.data;
    assert(u1 >= 3 && u2 >= 3);

    r = call_svc(bsd, 13, &u1, 4, &sa, sizeof sa, NULL, 0, NULL, 0, NULL, 0);
    assert(*(int32_t *)r.data == 0);
    BsdSockAddrIn u1_addr = {0};
    r = call_svc(bsd, 16, &u1, 4, NULL, 0, NULL, 0, &u1_addr, sizeof u1_addr, NULL, 0);
    assert(*(int32_t *)r.data == 0);

    const char umsg[] = "pia-udp";
    uint32_t sendto_in[2] = {(uint32_t)u2, 0};
    r = call_svc(bsd, 11, sendto_in, sizeof sendto_in, umsg, sizeof umsg, &u1_addr, sizeof u1_addr, NULL, 0, NULL, 0);
    assert(*(int32_t *)r.data == sizeof umsg);

    char ubuf[32] = {0};
    BsdSockAddrIn upeer = {0};
    uint32_t recvfrom_in[2] = {(uint32_t)u1, 0};
    r = call_svc(bsd, 9, recvfrom_in, sizeof recvfrom_in, NULL, 0, NULL, 0, ubuf, sizeof ubuf, &upeer, sizeof upeer);
    assert(*(int32_t *)r.data == sizeof umsg && !strcmp(ubuf, umsg) && upeer.sin_family == BSD_AF_INET);

    call_svc(bsd, 26, &u1, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &u2, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    close_svc(bsd);
    printf("[test] bsd TCP & UDP loopback passed\n");
}

static void test_dns_nsd_redirect(void) {
    g_settings.net_enabled = true;
    snprintf(g_settings.net_redirect_host, sizeof g_settings.net_redirect_host, "127.0.0.1");

    char out[128] = {0};
    assert(net_redirect_hostname("api.lp1.npln.nintendo.net", out, sizeof out) == true);
    assert(!strcmp(out, "127.0.0.1"));
    assert(net_redirect_hostname("localhost", out, sizeof out) == false);
    assert(!strcmp(out, "localhost"));

    Service *nsd = service_lookup("nsd:u");
    IpcResp r = call_svc(nsd, 20, NULL, 0, "api.lp1.npln.nintendo.net", 26, NULL, 0, out, sizeof out, NULL, 0);
    assert(r.result == 0 && !strcmp(out, "127.0.0.1"));
    close_svc(nsd);

    Service *dns = service_lookup("sfdnsres");
    uint8_t dns_in[8] = {0};
    uint8_t dns_out[1024] = {0};
    r = call_svc(dns, 6, dns_in, sizeof dns_in, "api.lp1.npln.nintendo.net", 26, "443", 4, dns_out, sizeof dns_out, NULL, 0);
    assert(*(int32_t *)r.data == 0 && *(int32_t *)(r.data + 4) == 0);
    uint32_t sz = *(uint32_t *)(r.data + 8);
    assert(sz >= 24 + sizeof(BsdSockAddrIn));
    uint32_t magic;
    memcpy(&magic, dns_out, 4);
    assert(ntohl(magic) == 0xBEEFCAFEu);
    close_svc(dns);

    g_settings.net_redirect_host[0] = 0;
    printf("[test] dns & nsd redirect passed\n");
}

static void test_tls_handshake(int tls_port, const char *ca_path) {
#ifdef HAVE_OPENSSL
    g_settings.net_enabled = true;
    Service *bsd = service_lookup("bsd:u");
    Service *ssl_svc = service_lookup("ssl");

    // Helper: connect BSD TCP socket to 127.0.0.1:tls_port
    uint32_t tcp_in[3] = {BSD_AF_INET, BSD_SOCK_STREAM, BSD_IPPROTO_TCP};
    BsdSockAddrIn sa = {.sin_len = sizeof sa, .sin_family = BSD_AF_INET, .sin_port = htons((uint16_t)tls_port), .sin_addr = htonl(0x7F000001u)};

    // 1. Without CA: self-signed cert MUST fail verification
    g_settings.net_ca_file[0] = 0;
    IpcResp r = call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t fd1 = *(int32_t *)r.data;
    r = call_svc(bsd, 14, &fd1, 4, &sa, sizeof sa, NULL, 0, NULL, 0, NULL, 0);
    assert(*(int32_t *)r.data == 0);

    uint32_t ssl_ver[4] = {0};
    r = call_svc(ssl_svc, 0, ssl_ver, sizeof ssl_ver, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    Service *ctx1 = r.objects[0];
    r = call_svc(ctx1, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    Service *conn1 = r.objects[0];
    call_svc(conn1, 0, &fd1, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(conn1, 1, NULL, 0, "127.0.0.1", 10, NULL, 0, NULL, 0, NULL, 0);
    r = call_svc(conn1, 8, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // DoHandshake
    assert(r.result == MAKE_RESULT(123, 207));  // SSL_ERR_VERIFY_FAIL
    close_svc(conn1);
    close_svc(ctx1);
    call_svc(bsd, 26, &fd1, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);

    // 2. With CA + wrong hostname: MUST fail verification
    snprintf(g_settings.net_ca_file, sizeof g_settings.net_ca_file, "%s", ca_path);
    r = call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t fd2 = *(int32_t *)r.data;
    call_svc(bsd, 14, &fd2, 4, &sa, sizeof sa, NULL, 0, NULL, 0, NULL, 0);
    r = call_svc(ssl_svc, 0, ssl_ver, sizeof ssl_ver, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    Service *ctx2 = r.objects[0];
    r = call_svc(ctx2, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    Service *conn2 = r.objects[0];
    call_svc(conn2, 0, &fd2, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(conn2, 1, NULL, 0, "wrong.example.com", 18, NULL, 0, NULL, 0, NULL, 0);
    r = call_svc(conn2, 8, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == MAKE_RESULT(123, 207));
    close_svc(conn2);
    close_svc(ctx2);
    call_svc(bsd, 26, &fd2, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);

    // 3. With CA + matching hostname + ALPN h2: MUST succeed and exchange data
    r = call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t fd3 = *(int32_t *)r.data;
    call_svc(bsd, 14, &fd3, 4, &sa, sizeof sa, NULL, 0, NULL, 0, NULL, 0);
    r = call_svc(ssl_svc, 0, ssl_ver, sizeof ssl_ver, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    Service *ctx3 = r.objects[0];
    r = call_svc(ctx3, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    Service *conn3 = r.objects[0];
    call_svc(conn3, 0, &fd3, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(conn3, 1, NULL, 0, "127.0.0.1", 10, NULL, 0, NULL, 0, NULL, 0);
    uint8_t enable_alpn_in[8] = {1, 0, 0, 0, 3, 0, 0, 0};  // SetOption(flag=1, SslOptionType_EnableAlpn=3)
    r = call_svc(conn3, 22, enable_alpn_in, sizeof enable_alpn_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    const uint8_t alpn[] = {2, 'h', '2'};
    r = call_svc(conn3, 26, NULL, 0, alpn, sizeof alpn, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    r = call_svc(conn3, 8, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);

    char alpn_out[16] = {0};
    r = call_svc(conn3, 27, NULL, 0, NULL, 0, NULL, 0, alpn_out, sizeof alpn_out, NULL, 0);
    assert(r.result == 0 && r.data_size == 8 && *(uint32_t *)r.data == 1 && *(uint32_t *)(r.data + 4) == 2 &&
           !memcmp(alpn_out, "h2", 2));

    const char ping[] = "ping\n";
    r = call_svc(conn3, 11, NULL, 0, ping, 5, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(int32_t *)r.data == 5);

    uint32_t ssl_poll_in[2] = {1u, 2000u};
    r = call_svc(conn3, 14, ssl_poll_in, sizeof ssl_poll_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // Poll
    assert(r.result == 0 && (*(uint32_t *)r.data & 1u) != 0);

    char peek_buf[16] = {0};
    r = call_svc(conn3, 13, NULL, 0, NULL, 0, NULL, 0, peek_buf, sizeof peek_buf, NULL, 0);  // Peek
    assert(r.result == 0 && *(int32_t *)r.data == 5 && !memcmp(peek_buf, "pong\n", 5));

    char pong[16] = {0};
    r = call_svc(conn3, 10, NULL, 0, NULL, 0, NULL, 0, pong, sizeof pong, NULL, 0);
    assert(r.result == 0 && *(int32_t *)r.data == 5 && !memcmp(pong, "pong\n", 5));

    close_svc(conn3);
    close_svc(ctx3);
    call_svc(bsd, 26, &fd3, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    close_svc(ssl_svc);
    close_svc(bsd);
    printf("[test] tls handshake, CA, SNI, ALPN, encrypted I/O passed\n");
#else
    (void)tls_port; (void)ca_path;
    printf("[test] tls handshake skipped (HAVE_OPENSSL=0)\n");
#endif
}

// ---- Nextendo session handoff (nextendo_id_token.c) and acc:u0 with a session. Fixture values only: the token is
// shaped like a server one but is made up here and is no credential.
#define FIX_TOKEN "nx2.Zml4dHVyZS1wYXlsb2Fk.Zml4dHVyZS1tYWMtbm90LWEtc2VjcmV0"
static int g_refresh_calls, g_refresh_mode;  // mode 0: fail (network), 1: renew, 2: refuse (revoked consent)
static int fake_refresher(void) {
    g_refresh_calls++;
    if (g_refresh_mode == 1) {
        NextendoIdTokenIdentity id = {.pid = 42, .account_username = "fixture", .nex_token = FIX_TOKEN,
                                      .nex_token_expires_at = (uint64_t)time(NULL) + 86400};
        return nextendo_id_token_set_identity(&id) == NEXTENDO_ID_TOKEN_OK;
    }
    if (g_refresh_mode == 2) nextendo_id_token_clear();
    return 0;
}

static void test_nextendo_store(void) {
    const uint64_t now = 1700000000;
    char out[64] = "untouched";
    size_t need = 7;
    nextendo_id_token_clear();
    nextendo_id_token_set_refresher(NULL);
    // absent session
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);
    assert(nextendo_id_token_get(out, sizeof out, &need) == NEXTENDO_ID_TOKEN_NO_SESSION && need == 0 && !out[0]);
    assert(nextendo_id_token_pid() == 0);

    // malformed identities are refused and change nothing
    NextendoIdTokenIdentity id = {.pid = 42, .account_username = "fixture", .nex_token = FIX_TOKEN,
                                  .nex_token_expires_at = now + 7200};
    NextendoIdTokenIdentity bad = id;
    bad.pid = 0;
    assert(nextendo_id_token_set_identity_at(&bad, now) == NEXTENDO_ID_TOKEN_INVALID_ARGUMENT);
    const char *bad_tokens[] = {"", "nx1.a.b", "nx2.a", "nx2..b", "nx2.a.", "nx2.a.b.c", "nx2.a\".b", "nx2.a b.c",
                                "nx2.a\\.b", "eyJhbGciOiJIUzI1NiJ9.e30.x"};
    for (size_t i = 0; i < sizeof bad_tokens / sizeof *bad_tokens; i++) {
        bad = id;
        bad.nex_token = bad_tokens[i];
        assert(nextendo_id_token_set_identity_at(&bad, now) == NEXTENDO_ID_TOKEN_INVALID_ARGUMENT);
    }
    bad = id;
    bad.nex_token = NULL;
    assert(nextendo_id_token_set_identity_at(&bad, now) == NEXTENDO_ID_TOKEN_INVALID_ARGUMENT);
    bad = id;
    bad.account_username = "";
    assert(nextendo_id_token_set_identity_at(&bad, now) == NEXTENDO_ID_TOKEN_INVALID_ARGUMENT);
    bad = id;
    bad.nex_token_expires_at = now;  // already expired
    assert(nextendo_id_token_set_identity_at(&bad, now) == NEXTENDO_ID_TOKEN_INVALID_ARGUMENT);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);

    // valid session; expiry moves it to EXPIRED
    assert(nextendo_id_token_set_identity_at(&id, now) == NEXTENDO_ID_TOKEN_OK);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_READY);
    assert(nextendo_id_token_pid() == 42);
    assert(nextendo_id_token_state(now + 7200) == NEXTENDO_SESSION_EXPIRED);
    // a bad replacement keeps the good one
    bad = id;
    bad.nex_token = "nx2.broken";
    assert(nextendo_id_token_set_identity_at(&bad, now) == NEXTENDO_ID_TOKEN_INVALID_ARGUMENT);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_READY);

    // refresh: not asked while time is left; network failure keeps the old token; refusal clears; renewal replaces
    g_refresh_calls = 0;
    nextendo_id_token_set_refresher(fake_refresher);
    assert(nextendo_id_token_ensure_fresh(now, 3600) == NEXTENDO_SESSION_READY && g_refresh_calls == 0);
    g_refresh_mode = 0;
    assert(nextendo_id_token_ensure_fresh(now + 4000, 3600) == NEXTENDO_SESSION_READY && g_refresh_calls == 1);
    assert(nextendo_id_token_ensure_fresh(now + 7300, 3600) == NEXTENDO_SESSION_EXPIRED && g_refresh_calls == 2);
    g_refresh_mode = 2;
    assert(nextendo_id_token_ensure_fresh(now + 7300, 3600) == NEXTENDO_SESSION_NONE && g_refresh_calls == 3);
    assert(nextendo_id_token_pid() == 0);
    g_refresh_mode = 1;
    nextendo_id_token_set_identity_at(&id, now);
    assert(nextendo_id_token_ensure_fresh(now + 7300, 3600) == NEXTENDO_SESSION_READY && g_refresh_calls == 4);

    // a ready session still yields no id_token (SV contract unverified): no bytes written
    strcpy(out, "untouched");
    need = 7;
    NextendoIdTokenResult tr = nextendo_id_token_get(out, sizeof out, &need);
    assert(tr == NEXTENDO_ID_TOKEN_UNAVAILABLE_TRUST_CONFIG || tr == NEXTENDO_ID_TOKEN_UNAVAILABLE_OPENSSL);
    assert(need == 0 && !out[0]);
    nextendo_id_token_set_refresher(NULL);
    nextendo_id_token_clear();
    assert(nextendo_id_token_state((uint64_t)time(NULL)) == NEXTENDO_SESSION_NONE);
    printf("[test] nextendo session store passed\n");
}

// acc:u0 with a session in hand: still ACC_ERR_NO_TOKEN (never a made-up token), completes at once, asks for a
// renewal when the token is near its end, and never writes the token or the username to the log.
static void test_acc_with_session(void) {
    Service *acc = service_lookup("acc:u0");
    IpcResp r = call_svc(acc, 101, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    Service *mgr = r.objects[0];
    g_settings.net_enabled = true;
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "off", 1);  // test baseline acc behaviour with experiment explicitly off
    setenv("LARECOMP_NET_TRACE", "1", 1);

    fflush(stderr);
    char logpath[] = "/tmp/pokev_acc_log_XXXXXX";
    int fd = mkstemp(logpath);
    assert(fd >= 0);
    int saved = dup(2);
    dup2(fd, 2);

    NextendoIdTokenIdentity id = {.pid = 42, .account_username = "fixtureuser", .nex_token = FIX_TOKEN,
                                  .nex_token_expires_at = (uint64_t)time(NULL) + 600};  // under the 1 h margin
    assert(nextendo_id_token_set_identity(&id) == NEXTENDO_ID_TOKEN_OK);
    g_refresh_calls = 0;
    g_refresh_mode = 1;
    nextendo_id_token_set_refresher(fake_refresher);

    r = call_svc(mgr, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // EnsureIdTokenCacheAsync
    assert(r.result == 0 && r.nobjects == 1 && g_refresh_calls == 1);
    Service *ctx = r.objects[0];
    r = call_svc(ctx, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetSystemEvent: signalled
    assert(r.result == 0 && r.ncopy == 1 && handle_get(r.copy_handles[0])->signaled);
    r = call_svc(ctx, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // Cancel after completion: harmless
    assert(r.result == 0);
    r = call_svc(ctx, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // HasDone
    assert(r.result == 0 && r.data[0] == 1);
    r = call_svc(ctx, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetResult
    assert(r.result == MAKE_RESULT(124, 101));
    close_svc(ctx);
    r = call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // LoadIdTokenCache
    assert(r.result == MAKE_RESULT(124, 101) && g_refresh_calls == 1);  // (renewed: 24 h left now)
    r = call_svc(mgr, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetAccountId: no PID passed off as one
    assert(r.result == MAKE_RESULT(124, 101));

    // offline again: the offline result, and the session is not consulted
    g_settings.net_enabled = false;
    g_refresh_calls = 0;
    nextendo_id_token_set_identity(&id);
    r = call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == MAKE_RESULT(124, 300) && g_refresh_calls == 0);

    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    char logbuf[16384] = {0};
    lseek(fd, 0, SEEK_SET);
    ssize_t n = read(fd, logbuf, sizeof logbuf - 1);
    close(fd);
    unlink(logpath);
    assert(n > 0 && strstr(logbuf, "[acc] id token: session ready"));
    assert(!strstr(logbuf, "nx2.") && !strstr(logbuf, "Zml4dHVyZS") && !strstr(logbuf, "fixtureuser"));

    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    unsetenv("LARECOMP_NET_TRACE");
    nextendo_id_token_set_refresher(NULL);
    nextendo_id_token_clear();
    close_svc(mgr);
    printf("[test] acc with nextendo session passed\n");
}

// The real launcher module (nextendo_auth.c) -> runtime store -> acc:u0, with a session put in through its test hook
// (as the sign-in worker would, no network). stderr is captured: the reasons are logged, account data never is.
void nextendo_auth_test_set_session(const NextendoAuthSession *s);
int nextendo_auth_test_wait_worker_exit(unsigned timeout_ms);  // (nextendo_auth.c: the sign-in worker has really exited)
static NextendoAuthSession g_fix_session;
static void fix_session(const char *token, uint64_t nex_left) {
    memset(&g_fix_session, 0, sizeof g_fix_session);
    g_fix_session.pid = 1800000042;
    strcpy(g_fix_session.username, "fixtureuser");
    strcpy(g_fix_session.access_token, "fixture-access");
    strcpy(g_fix_session.refresh_token, "fixture-refresh");
    strcpy(g_fix_session.nex_token, token);
    g_fix_session.access_expires_at = (uint64_t)time(NULL) + 3600;
    g_fix_session.nex_expires_at = (uint64_t)time(NULL) + nex_left;
    g_fix_session.config_valid = 1;
    nextendo_auth_test_set_session(&g_fix_session);
}
static uint32_t acc_load_result(Service *mgr) {
    return call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result;  // LoadIdTokenCache
}

static void test_publish_and_read(void) {
    fflush(stderr);
    char logpath[] = "/tmp/pokev_pub_log_XXXXXX";
    int fd = mkstemp(logpath);
    assert(fd >= 0);
    int saved = dup(2);
    dup2(fd, 2);
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "off", 1);
    setenv("LARECOMP_NET_TRACE", "1", 1);
    Service *acc = service_lookup("acc:u0");
    Service *mgr = call_svc(acc, 101, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).objects[0];
    uint64_t now = (uint64_t)time(NULL);

    // 1. nothing linked: publish fails with a reason, the store stays empty, acc keeps 0xca7c
    nextendo_auth_signout();
    g_settings.net_enabled = true;
    assert(nextendo_auth_publish_to_runtime() == 0);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);
    assert(acc_load_result(mgr) == MAKE_RESULT(124, 101));

    // 2. linked: publish hands it over and acc reads "ready" (still 0xca7c: no SV id_token is ever built)
    fix_session(FIX_TOKEN, 86400);
    assert(nextendo_auth_publish_to_runtime() == 1);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_READY && nextendo_id_token_pid() == 1800000042);
    assert(acc_load_result(mgr) == MAKE_RESULT(124, 101));

    // 3. the reported bug's shape: nothing handed over before boot (online off then), online on when the game asks:
    //    acc pulls the launcher session itself
    nextendo_id_token_clear();
    nextendo_auth_attach_runtime();
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);
    assert(acc_load_result(mgr) == MAKE_RESULT(124, 101));
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_READY);

    // 4. a token the store refuses: publish fails with a generic reason, nothing held
    fix_session("nx2.only-one-part", 86400);
    assert(nextendo_auth_publish_to_runtime() == 0);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);
    assert(!strcmp(nextendo_id_token_last_reject(), "game token malformed"));

    // 5. offline: acc answers offline and does not consult the session; sign-out empties the store
    fix_session(FIX_TOKEN, 86400);
    assert(nextendo_auth_publish_to_runtime() == 1);
    g_settings.net_enabled = false;
    assert(acc_load_result(mgr) == MAKE_RESULT(124, 300));
    nextendo_auth_signout();
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);
    nextendo_auth_log_status("test end");
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");

    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    char logbuf[16384] = {0};
    lseek(fd, 0, SEEK_SET);
    ssize_t n = read(fd, logbuf, sizeof logbuf - 1);
    close(fd);
    unlink(logpath);
    assert(n > 0);
    assert(strstr(logbuf, "[nextendo] publish to runtime: failed - launcher account not linked in this run"));
    assert(strstr(logbuf, "[nextendo] publish to runtime: ok"));
    assert(strstr(logbuf, "[nextendo] publish to runtime: failed - game token malformed"));
    assert(strstr(logbuf, "[acc] id token: session ready"));
    assert(strstr(logbuf, "[nextendo] test end: launcher status idle; launcher account not linked in this run"));
    assert(!strstr(logbuf, "nx2.") && !strstr(logbuf, "Zml4dHVyZS") && !strstr(logbuf, "fixture") &&
           !strstr(logbuf, "1800000042"));
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    unsetenv("LARECOMP_NET_TRACE");
    nextendo_id_token_set_refresher(NULL);
    nextendo_id_token_clear();
    close_svc(mgr);
    printf("[test] nextendo publish -> runtime -> acc passed\n");
}

// ---- LARECOMP_NEXTENDO_EXPERIMENT (nextendo_experiment.c): candidate envelopes, routing, acc wiring. Fixture token only.
static size_t b64url_dec(const char *in, size_t n, uint8_t *out, size_t cap) {
    size_t w = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        char c = in[i];
        int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
              : c == '-' ? 62 : c == '_' ? 63 : -1;
        assert(v >= 0);  // (no padding, no + or /)
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            assert(w < cap);
            out[w++] = (uint8_t)(acc >> bits);
        }
    }
    return w;
}
// the three parts of a compact JWT, decoded (header, claims NUL-terminated; signature length)
static void jwt_split(const char *jwt, char *hdr, char *claims, size_t *sig_len) {
    const char *a = strchr(jwt, '.'), *b = a ? strchr(a + 1, '.') : NULL;
    assert(a && b && !strchr(b + 1, '.'));
    uint8_t sig[128];
    hdr[b64url_dec(jwt, (size_t)(a - jwt), (uint8_t *)hdr, 255)] = 0;
    claims[b64url_dec(a + 1, (size_t)(b - a - 1), (uint8_t *)claims, 4095)] = 0;
    *sig_len = b64url_dec(b + 1, strlen(b + 1), sig, sizeof sig);
}

static void test_experiment(void) {
    char out[4096], hdr[256], claims[4096];
    size_t sig_len;
    // selection: off unless named; unknown names are off
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    assert(nxe_profile() == NXE_OFF);
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "guess-anything", 1);
    assert(nxe_profile() == NXE_OFF);
    assert(nxe_profile_from_name("mkwmp-envelope") == NXE_MKWMP_ENVELOPE && nxe_profile_from_name("nnex-tv") == NXE_NNEX_TV);
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");

    NxeInput in = {.pid = 1800000042, .nex_token = FIX_TOKEN, .title_version = "4.0.0", .iat = 1700000000};
    for (int i = 0; i < 16; i++) in.jti[i] = (uint8_t)(i * 17);
    for (int i = 0; i < 64; i++) in.sig[i] = (uint8_t)(255 - i);

    // mkwmp-envelope: RS256/JWT header, MKWMP's reference claim set, tv = the game's version, exp = iat + 3 h
    size_t n = nxe_build(NXE_MKWMP_ENVELOPE, &in, out, sizeof out);
    assert(n > 0 && n == strlen(out) && !strchr(out, '='));
    jwt_split(out, hdr, claims, &sig_len);
    assert(!strcmp(hdr, "{\"alg\":\"RS256\",\"typ\":\"JWT\"}") && sig_len == 64);
    assert(strstr(claims, "\"nnex\":\"" FIX_TOKEN "\"") && strstr(claims, "\"tv\":\"4.0.0\""));
    assert(strstr(claims, "\"iat\":1700000000") && strstr(claims, "\"exp\":1700010800"));
    assert(strstr(claims, "\"iss\":\"https://e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com\"") && strstr(claims, "\"aud\":"));
    assert(strstr(claims, "\"typ\":\"id_token\"") && strstr(claims, "\"sub\":\"") && strstr(claims, "\"di\":\""));
    assert(strstr(claims, "\"jti\":\"00112233-4455-4677-8899-aabbccddeeff\""));  // (v4 UUID bits set)
    assert(!strstr(claims, "1800000042"));  // (the PID itself is not a claim; sub/di are derived from it)
    char sub1[40];
    memcpy(sub1, strstr(claims, "\"sub\":\"") + 7, 16), sub1[16] = 0;
    // same PID, same sub; another PID, another sub
    assert(nxe_build(NXE_MKWMP_ENVELOPE, &in, out, sizeof out) && (jwt_split(out, hdr, claims, &sig_len), strstr(claims, sub1)));
    in.pid = 1800000043;
    assert(nxe_build(NXE_MKWMP_ENVELOPE, &in, out, sizeof out) && (jwt_split(out, hdr, claims, &sig_len), !strstr(claims, sub1)));
    in.pid = 1800000042;

    // nnex-tv: one factor changed - only typ/jti/tv/iat/exp/nnex
    n = nxe_build(NXE_NNEX_TV, &in, out, sizeof out);
    assert(n > 0);
    jwt_split(out, hdr, claims, &sig_len);
    assert(strstr(claims, "\"nnex\":\"" FIX_TOKEN "\"") && strstr(claims, "\"tv\":\"4.0.0\"") && sig_len == 64);
    assert(!strstr(claims, "\"iss\"") && !strstr(claims, "\"aud\"") && !strstr(claims, "\"sub\"") && !strstr(claims, "\"sn\""));

    // failures write nothing: off, buffer too small, missing PID/version, unsafe token or version
    assert(nxe_build(NXE_OFF, &in, out, sizeof out) == 0 && !out[0]);
    assert(nxe_build(NXE_NNEX_TV, &in, out, 40) == 0 && !out[0]);
    NxeInput bad = in;
    bad.pid = 0;
    assert(nxe_build(NXE_NNEX_TV, &bad, out, sizeof out) == 0);
    bad = in, bad.title_version = NULL;
    assert(nxe_build(NXE_NNEX_TV, &bad, out, sizeof out) == 0);
    bad = in, bad.title_version = "4.0.0\",\"x";
    assert(nxe_build(NXE_NNEX_TV, &bad, out, sizeof out) == 0);
    bad = in, bad.nex_token = "nx2.a\".b";
    assert(nxe_build(NXE_NNEX_TV, &bad, out, sizeof out) == 0);
    bad = in, bad.iat = 0;
    assert(nxe_build(NXE_NNEX_TV, &bad, out, sizeof out) == 0);

    // account id: stable, non-zero, distinct per PID
    assert(nxe_account_id(0) == 0 && nxe_account_id(7) && nxe_account_id(7) == nxe_account_id(7));
    assert(nxe_account_id(7) != nxe_account_id(8));

    // routing (MKWMP contract section 5): inactive until set; nncs2-* to NAT, other Nintendo names to the server
    char r[256];
    nxe_clear_network();
    assert(!nxe_network_active() && !nxe_redirect("a.b.t.npln.srv.nintendo.net", r, sizeof r));
    nxe_set_network("server.fixture.invalid", "nat.fixture.invalid", NULL);
    assert(nxe_redirect("nncs2-lp1.n.n.srv.nintendo.net", r, sizeof r) && !strcmp(r, "nat.fixture.invalid"));
    assert(nxe_redirect("nncs1-lp1.n.n.srv.nintendo.net", r, sizeof r) && !strcmp(r, "server.fixture.invalid"));
    assert(nxe_redirect("TENANT.lp1.t.npln.srv.nintendo.net.", r, sizeof r) && !strcmp(r, "server.fixture.invalid"));
    assert(nxe_redirect("x.baas.nintendo.com", r, sizeof r) && nxe_redirect("nintendo.co.jp", r, sizeof r));
    assert(!nxe_redirect("example.com", r, sizeof r) && !nxe_redirect("notnintendo.net", r, sizeof r));
    // the shared rule: only with networking on
    g_settings.net_enabled = false;
    assert(!net_redirect_hostname("a.b.t.npln.srv.nintendo.net", r, sizeof r));
    g_settings.net_enabled = true;
    assert(net_redirect_hostname("a.b.t.npln.srv.nintendo.net", r, sizeof r) && !strcmp(r, "server.fixture.invalid"));
    g_settings.net_enabled = false;
    nxe_clear_network();
    printf("[test] nextendo experiment builder & routing passed\n");
}

static void test_acc_experiment(void) {
    fflush(stderr);
    char logpath[] = "/tmp/pokev_exp_log_XXXXXX";
    int fd = mkstemp(logpath);
    assert(fd >= 0);
    int saved = dup(2);
    dup2(fd, 2);
    Service *acc = service_lookup("acc:u0");
    Service *mgr = call_svc(acc, 101, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).objects[0];
    char buf[4096];
    IpcResp r;
    nxe_set_title_version("4.0.0");
    g_settings.net_enabled = true;

    // experiment explicitly off: the session is ready but acc still answers 0xca7c and writes nothing
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "off", 1);
    NextendoIdTokenIdentity id = {.pid = 1800000042, .account_username = "fixtureuser", .nex_token = FIX_TOKEN,
                                  .nex_token_expires_at = (uint64_t)time(NULL) + 86400};
    assert(nextendo_id_token_set_identity(&id) == NEXTENDO_ID_TOKEN_OK);
    memset(buf, 0x5a, sizeof buf);
    r = call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, buf, sizeof buf, NULL, 0);
    assert(r.result == MAKE_RESULT(124, 101) && (uint8_t)buf[0] == 0x5a);
    assert(call_svc(mgr, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == MAKE_RESULT(124, 101));

    for (int prof = 0; prof < 2; prof++) {
        setenv("LARECOMP_NEXTENDO_EXPERIMENT", prof ? "nnex-tv" : "mkwmp-envelope", 1);
        r = call_svc(mgr, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // Ensure: completes with success
        assert(r.result == 0 && r.nobjects == 1);
        Service *ctx = r.objects[0];
        assert(call_svc(ctx, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data[0] == 1);
        assert(call_svc(ctx, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == 0);
        close_svc(ctx);
        memset(buf, 0, sizeof buf);
        r = call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, buf, sizeof buf, NULL, 0);  // Load: the token, its length
        assert(r.result == 0);
        uint32_t len = *(uint32_t *)r.data;
        assert(len > 0 && len == strlen(buf));
        char hdr[256], claims[4096];
        size_t sig_len;
        jwt_split(buf, hdr, claims, &sig_len);
        assert(strstr(claims, "\"nnex\":\"" FIX_TOKEN "\"") && strstr(claims, "\"tv\":\"4.0.0\"") && sig_len == 64);
        assert(prof ? !strstr(claims, "\"iss\"") : strstr(claims, "\"iss\"") != NULL);
        // too small a buffer: 0xca7c, nothing written
        char small[32];
        memset(small, 0x5a, sizeof small);
        r = call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, small, sizeof small, NULL, 0);
        assert(r.result == MAKE_RESULT(124, 101) && (uint8_t)small[0] == 0x5a);
        // GetAccountId: the id for this PID
        r = call_svc(mgr, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == 0 && *(uint64_t *)r.data == nxe_account_id(1800000042));
    }

    // experiment on, no session (or an expired one): 0xca7c
    nextendo_id_token_clear();
    nextendo_id_token_set_refresher(NULL);
    r = call_svc(mgr, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(call_svc(r.objects[0], 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == MAKE_RESULT(124, 101));
    close_svc(r.objects[0]);
    assert(call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, buf, sizeof buf, NULL, 0).result == MAKE_RESULT(124, 101));
    assert(call_svc(mgr, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == MAKE_RESULT(124, 101));
    // experiment on, offline: the offline result
    nextendo_id_token_set_identity(&id);
    g_settings.net_enabled = false;
    assert(call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, buf, sizeof buf, NULL, 0).result == MAKE_RESULT(124, 300));
    assert(call_svc(mgr, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == MAKE_RESULT(124, 300));

    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    char logbuf[16384] = {0};
    lseek(fd, 0, SEEK_SET);
    ssize_t ln = read(fd, logbuf, sizeof logbuf - 1);
    close(fd);
    unlink(logpath);
    assert(ln > 0);
    assert(strstr(logbuf, "[nextendo-exp] profile mkwmp-envelope: stage load-id-token: token handed to the game (result 0x0"));
    assert(strstr(logbuf, "[nextendo-exp] profile nnex-tv: stage ensure-id-token: candidate built"));
    assert(strstr(logbuf, "stage load-id-token: game buffer too small (result 0xca7c"));
    assert(strstr(logbuf, "stage load-id-token: no session (result 0xca7c"));
    assert(strstr(logbuf, "[nextendo] unknown") == NULL);
    // never the token, a JWT (eyJ...), the PID or the name
    assert(!strstr(logbuf, "nx2.") && !strstr(logbuf, "Zml4dHVyZS") && !strstr(logbuf, "eyJ") && !strstr(logbuf, "fixture") &&
           !strstr(logbuf, "1800000042"));
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    nextendo_id_token_clear();
    close_svc(mgr);
    printf("[test] acc with nextendo experiment passed\n");
}

// cmd 170 (LoadNetworkServiceLicenseKindAsync): with mkwmp-envelope online, a real async context that completes with an
// error and reports no licence; otherwise exactly the old answer (success, no object).
static void test_acc_license_kind(void) {
    Service *acc = service_lookup("acc:u0");
    Service *mgr = call_svc(acc, 101, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).objects[0];
    IpcResp r;
    // off / other profile / offline: unchanged
    const char *cases[][2] = {{"off", "1"}, {"nnex-tv", "1"}, {"mkwmp-envelope", "0"}};
    for (int i = 0; i < 3; i++) {
        if (cases[i][0]) setenv("LARECOMP_NEXTENDO_EXPERIMENT", cases[i][0], 1); else unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
        g_settings.net_enabled = cases[i][1][0] == '1';
        r = call_svc(mgr, 170, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == 0 && r.nobjects == 0);
    }
    // the diagnostic
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "mkwmp-envelope", 1);
    g_settings.net_enabled = true;
    r = call_svc(mgr, 170, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *ctx = r.objects[0];
    r = call_svc(ctx, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetSystemEvent: signalled
    assert(r.result == 0 && r.ncopy == 1 && handle_get(r.copy_handles[0])->signaled);
    r = call_svc(ctx, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // HasDone
    assert(r.result == 0 && r.data[0] == 1);
    assert(call_svc(ctx, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == MAKE_RESULT(124, 101));    // GetResult
    assert(call_svc(ctx, 100, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == MAKE_RESULT(124, 101));  // no licence
    assert(call_svc(ctx, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == 0);                       // Cancel
    close_svc(ctx);
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    g_settings.net_enabled = false;
    close_svc(mgr);
    printf("[test] acc cmd 170 diagnostic passed\n");
}

#ifdef HAVE_OPENSSL
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
// A throwaway self-signed CA named like Nextendo's NPLN root, generated here (fixture only: no real certificate)
static X509 *fixture_cert(const char *cn, EVP_PKEY **keyout) {
    EVP_PKEY_CTX *k = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    EVP_PKEY *key = NULL;
    assert(k && EVP_PKEY_keygen_init(k) == 1 && EVP_PKEY_CTX_set_rsa_keygen_bits(k, 2048) == 1 && EVP_PKEY_keygen(k, &key) == 1);
    EVP_PKEY_CTX_free(k);
    X509 *x = X509_new();
    ASN1_INTEGER_set(X509_get_serialNumber(x), 7);
    X509_gmtime_adj(X509_getm_notBefore(x), 0);
    X509_gmtime_adj(X509_getm_notAfter(x), 3600);
    X509_set_pubkey(x, key);
    X509_NAME *n = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(n, "CN", MBSTRING_ASC, (const unsigned char *)cn, -1, -1, 0);
    X509_set_issuer_name(x, n);
    assert(X509_sign(x, key, EVP_sha256()) > 0);
    *keyout = key;
    return x;
}

static size_t jwt_parts(const char *jwt, char *hdr, char *claims, uint8_t *sig, size_t sigcap, size_t *signed_len) {
    const char *a = strchr(jwt, '.'), *b = a ? strchr(a + 1, '.') : NULL;
    assert(a && b && !strchr(b + 1, '.'));
    hdr[b64url_dec(jwt, (size_t)(a - jwt), (uint8_t *)hdr, 255)] = 0;
    claims[b64url_dec(a + 1, (size_t)(b - a - 1), (uint8_t *)claims, 4095)] = 0;
    *signed_len = (size_t)(b - jwt);
    return b64url_dec(b + 1, strlen(b + 1), sig, sigcap);
}

static int rs256_ok(const char *jwt, size_t signed_len, const uint8_t *sig, size_t sig_len) {
    uint8_t der[1024];
    size_t dl = nxe_signing_public_der(der, sizeof der);
    const unsigned char *p = der;
    EVP_PKEY *pub = dl ? d2i_PUBKEY(NULL, &p, (long)dl) : NULL;
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    int ok = pub && md && EVP_DigestVerifyInit(md, NULL, EVP_sha256(), NULL, pub) == 1 &&
             EVP_DigestVerify(md, sig, sig_len, (const unsigned char *)jwt, signed_len) == 1;
    EVP_MD_CTX_free(md);
    EVP_PKEY_free(pub);
    return ok;
}

// LARECOMP_NEXTENDO_EXPERIMENT=npln-reference: Nextendo's documented / reference-client behaviour, and nothing changed
// when it is off or offline.
static void test_npln_reference(void) {
    fflush(stderr);
    char logpath[] = "/tmp/pokev_npln_log_XXXXXX";
    int lfd = mkstemp(logpath);
    assert(lfd >= 0);
    int saved = dup(2);
    dup2(lfd, 2);
    Service *acc = service_lookup("acc:u0"), *ssl = service_lookup("ssl"), *bsd = service_lookup("bsd:u");
    Service *mgr = call_svc(acc, 101, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).objects[0];
    IpcResp r;
    nxe_set_title_version("4.0.0");
    nxe_set_title_slot("violet");
    g_settings.net_enabled = true;
    NextendoIdTokenIdentity id = {.pid = 1800000042, .account_username = "fixtureuser", .nex_token = FIX_TOKEN,
                                  .nex_token_expires_at = (uint64_t)time(NULL) + 86400};
    assert(nextendo_id_token_set_identity(&id) == NEXTENDO_ID_TOKEN_OK);
    EVP_PKEY *cakey;
    X509 *other = fixture_cert("Some Other Root", &cakey);
    EVP_PKEY_free(cakey);
    X509 *ca = fixture_cert("Nintendo Class 2 CA - G3", &cakey);
    BIO *mem = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(mem, other), PEM_write_bio_X509(mem, ca);
    char pem[16384] = {0};
    BIO_read(mem, pem, sizeof pem - 1);
    BIO_free(mem);
    int ca_len = i2d_X509(ca, NULL);
    int32_t ids[2] = {1, 2};

    // off: cmd 170 and ssl 2/3 answer exactly as before (success, no object / the unhandled 0x10 zeroes)
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "off", 1);
    nxe_set_network("server.fixture.invalid", "nat.fixture.invalid", pem);
    r = call_svc(mgr, 170, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 0);
    r = call_svc(ssl, 3, NULL, 0, ids, sizeof ids, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(uint32_t *)r.data == 0);
    struct sockaddr_in any = {.sin_family = AF_INET, .sin_port = htons(443)};
    struct sockaddr_in tenant = {.sin_family = AF_INET, .sin_port = htons(443)};
    inet_pton(AF_INET, "203.0.113.7", &tenant.sin_addr);
    nxe_note_resolved(NXE_HOST_NPLN, &tenant, sizeof tenant);
    assert(!nxe_fix_lost_address(&any, sizeof any));  // (profile off: never rewritten)

    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "npln-reference", 1);
    assert(nxe_profile() == NXE_NPLN_REFERENCE);
    // GetAccountId: the PID itself
    r = call_svc(mgr, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(uint64_t *)r.data == 1800000042ull);
    // Ensure: completes with success; Load: an RS256 token that verifies with the in-memory key
    r = call_svc(mgr, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    assert(call_svc(r.objects[0], 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == 0);
    close_svc(r.objects[0]);
    char buf[4096], hdr[256], claims[4096], first_sub[40] = {0};
    uint8_t sig[512];
    for (int round = 0; round < 3; round++) {
        nxe_set_title_slot(round == 2 ? "scarlet" : "violet");
        memset(buf, 0, sizeof buf);
        r = call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, buf, sizeof buf, NULL, 0);
        assert(r.result == 0 && *(uint32_t *)r.data == strlen(buf));
        size_t signed_len, sl = jwt_parts(buf, hdr, claims, sig, sizeof sig, &signed_len);
        assert(sl == 256 && rs256_ok(buf, signed_len, sig, sl));
        assert(!strcmp(hdr, "{\"alg\":\"RS256\",\"kid\":\"nextendo-baas-key-1\",\"typ\":\"id_token\"}"));
        assert(strstr(claims, "\"iss\":\"https://e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com\""));
        assert(strstr(claims, "\"aud\":\"ed9e2f05d286f7b8\"") && strstr(claims, "\"typ\":\"id_token\""));
        assert(strstr(claims, "\"sn\":\"XAW10000000000\"") && strstr(claims, "\"hm\":true"));
        assert(strstr(claims, "\"jku\":\"https://e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com/1.0.0/certificates\""));
        assert(strstr(claims, "\"nnex\":\"" FIX_TOKEN "\"") && strstr(claims, "\"tv\":\"4.0.0\""));
        assert(!strstr(claims, "1800000042") && !strstr(claims, "fixtureuser"));  // (no PID or name in the token)
        assert(round == 2 ? strstr(claims, "\"app_id\":\"0100A3D008C5C000\"") != NULL : !strstr(claims, "app_id"));
        long long iat = atoll(strstr(claims, "\"iat\":") + 6), exp = atoll(strstr(claims, "\"exp\":") + 6);
        assert(exp - iat == 3 * 3600 && llabs(iat - (long long)time(NULL)) < 5);
        const char *sp = strstr(claims, "\"sub\":\"") + 7;
        assert(strspn(sp, "0123456789abcdef") == 32 && sp[32] == '"');
        if (!round) memcpy(first_sub, sp, 32);
        else assert(memcmp(first_sub, sp, 32));  // (random per token, as the reference)
    }
    nxe_set_title_slot("violet");
    // cmd 170: a completed context, GetResult 0, GetNetworkServiceLicenseKind 1 (Subscribed)
    r = call_svc(mgr, 170, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *lc = r.objects[0];
    r = call_svc(lc, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.ncopy == 1 && handle_get(r.copy_handles[0])->signaled);
    assert(call_svc(lc, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data[0] == 1);
    assert(call_svc(lc, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == 0);
    r = call_svc(lc, 100, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(uint32_t *)r.data == 1);
    close_svc(lc);

    // ssl built-in certificates: id 2 = the network-config CA named Nintendo Class 2 CA - G3, id 1 Removed
    r = call_svc(ssl, 3, NULL, 0, ids, sizeof ids, NULL, 0, NULL, 0, NULL, 0);
    uint32_t need = *(uint32_t *)r.data;
    assert(r.result == 0 && need == 3 * 0x18 + (uint32_t)ca_len);
    uint8_t certs[8192];
    memset(certs, 0xee, sizeof certs);
    r = call_svc(ssl, 2, NULL, 0, ids, sizeof ids, NULL, 0, certs, sizeof certs, NULL, 0);
    assert(r.result == 0 && *(uint32_t *)r.data == 2);
    int32_t e[2];
    uint64_t q[2];
    memcpy(e, certs, 8), memcpy(q, certs + 8, 16);
    assert(e[0] == 1 && e[1] == 0 && q[0] == 0 && q[1] == 0);
    memcpy(e, certs + 0x18, 8), memcpy(q, certs + 0x20, 16);
    assert(e[0] == 2 && e[1] == 1 && q[0] == (uint64_t)ca_len && q[1] == 3 * 0x18);
    memcpy(e, certs + 0x30, 8);
    assert(e[0] == -1 && e[1] == -1);
    const unsigned char *dp = certs + q[1];
    X509 *got = d2i_X509(NULL, &dp, (long)q[0]);
    assert(got && X509_cmp(got, ca) == 0);
    X509_free(got);
    char tiny[8];
    assert(call_svc(ssl, 2, NULL, 0, ids, sizeof ids, NULL, 0, tiny, sizeof tiny, NULL, 0).result != 0);

    // host classes and the lost-address fallback (port 443 to 0.0.0.0 only)
    assert(nxe_host_class("t-0123abcd-lp1.lp1.t.npln.srv.nintendo.net") == NXE_HOST_NPLN);
    assert(nxe_host_class("nncs2-lp1.n.n.srv.nintendo.net") == NXE_HOST_NCS);
    assert(nxe_host_class("example.com") == NXE_HOST_OTHER);
    assert(nxe_fix_lost_address(&any, sizeof any) && any.sin_addr.s_addr == tenant.sin_addr.s_addr);
    struct sockaddr_in p80 = {.sin_family = AF_INET, .sin_port = htons(80)};
    assert(!nxe_fix_lost_address(&p80, sizeof p80) && p80.sin_addr.s_addr == 0);
    struct sockaddr_in real = tenant;
    inet_pton(AF_INET, "198.51.100.9", &real.sin_addr);
    assert(!nxe_fix_lost_address(&real, sizeof real));
    struct sockaddr_in6 any6 = {.sin6_family = AF_INET6, .sin6_port = htons(443)};
    assert(nxe_fix_lost_address(&any6, sizeof any6) && any6.sin6_addr.s6_addr[10] == 0xff &&
           !memcmp(any6.sin6_addr.s6_addr + 12, &tenant.sin_addr, 4));

    // bsd stage lines on a loopback "tenant": connect, first data received, closed with counts
    struct sockaddr_in lo = {.sin_family = AF_INET};
    lo.sin_addr.s_addr = htonl(0x7F000001u);
    nxe_note_resolved(NXE_HOST_NPLN, &lo, sizeof lo);
    uint32_t tcp_in[3] = {BSD_AF_INET, BSD_SOCK_STREAM, BSD_IPPROTO_TCP};
    int32_t srv = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    BsdSockAddrIn sa = {.sin_len = sizeof sa, .sin_family = BSD_AF_INET, .sin_port = 0, .sin_addr = htonl(0x7F000001u)};
    assert(*(int32_t *)call_svc(bsd, 13, &srv, 4, &sa, sizeof sa, NULL, 0, NULL, 0, NULL, 0).data == 0);
    BsdSockAddrIn bound = {0};
    call_svc(bsd, 16, &srv, 4, NULL, 0, NULL, 0, &bound, sizeof bound, NULL, 0);
    uint32_t listen_in[2] = {(uint32_t)srv, 4};
    call_svc(bsd, 18, listen_in, sizeof listen_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t cli = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 14, &cli, 4, &bound, sizeof bound, NULL, 0, NULL, 0, NULL, 0).data == 0);
    BsdSockAddrIn peer = {0};
    int32_t afd = *(int32_t *)call_svc(bsd, 12, &srv, 4, NULL, 0, NULL, 0, &peer, sizeof peer, NULL, 0).data;
    const char hello[] = "server-hello-fixture";
    uint32_t sin[2] = {(uint32_t)afd, 0}, rin[2] = {(uint32_t)cli, 0};
    call_svc(bsd, 10, sin, sizeof sin, hello, sizeof hello, NULL, 0, NULL, 0, NULL, 0);
    char rb[64];
    assert(*(int32_t *)call_svc(bsd, 8, rin, sizeof rin, NULL, 0, NULL, 0, rb, sizeof rb, NULL, 0).data == sizeof hello);
    call_svc(bsd, 26, &cli, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &afd, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &srv, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);

    // offline with the profile on: unchanged (cmd 170: success, no object; GetAccountId: the offline error)
    g_settings.net_enabled = false;
    r = call_svc(mgr, 170, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 0);
    assert(call_svc(mgr, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).result == MAKE_RESULT(124, 300));
    assert(call_svc(ssl, 3, NULL, 0, ids, sizeof ids, NULL, 0, NULL, 0, NULL, 0).result == 0);

    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    nxe_clear_network();
    nextendo_id_token_clear();
    X509_free(ca), X509_free(other), EVP_PKEY_free(cakey);
    close_svc(mgr);
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    // the log: every stage line, and no token, JWT, PID or name
    FILE *f = fopen(logpath, "r");
    static char log[1 << 16];
    size_t n = fread(log, 1, sizeof log - 1, f);
    log[n] = 0;
    fclose(f);
    unlink(logpath);
    assert(strstr(log, "[nextendo-npln] stage license-kind: async context completed (result 0)"));
    assert(strstr(log, "[nextendo-npln] stage license-kind: Subscribed"));
    assert(strstr(log, "[npln-stage] tls built-in CA request: ids 1,2 -> 2 entries, Class 2 G3 served"));
    assert(strstr(log, "[npln-stage] tcp connect npln-tenant: connected (TCP only)"));
    assert(strstr(log, "[npln-stage] tcp npln-tenant: first data received (21 bytes) - the server answered; TLS handshake, gRPC and NPLN auth NOT confirmed"));
    assert(strstr(log, "[npln-stage] tcp npln-tenant: closed by the game (sent 0 bytes, received 21 bytes)"));
    assert(!strstr(log, FIX_TOKEN) && !strstr(log, "eyJ") && !strstr(log, "1800000042") && !strstr(log, "fixtureuser"));
    g_settings.net_enabled = false;
    printf("[test] npln-reference profile passed\n");
}
#endif

// ---- EventFd (bsd cmd 31) and nsd cmd 10/11: the contracts read from SDK 709BFD66... (runtime/services/bsd.c) ----

static int32_t bsd_ret(const IpcResp *r) { return *(const int32_t *)r->data; }
static int32_t bsd_err(const IpcResp *r) { return *(const int32_t *)(r->data + 4); }

static IpcResp evfd_new(Service *bsd, uint64_t initval, uint32_t flags) {
    uint8_t in[16] = {0};  // the SDK's layout: u32 flags at +0, u64 initval at +8
    memcpy(in, &flags, 4);
    memcpy(in + 8, &initval, 8);
    return call_svc(bsd, 31, in, sizeof in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
}
static IpcResp evfd_write(Service *bsd, int32_t fd, uint64_t v, uint64_t len) {
    return call_svc(bsd, 24, &fd, 4, &v, len, NULL, 0, NULL, 0, NULL, 0);
}
static IpcResp evfd_read(Service *bsd, int32_t fd, uint64_t *v, uint64_t len) {
    return call_svc(bsd, 25, &fd, 4, NULL, 0, NULL, 0, v, len, NULL, 0);
}
static IpcResp bsd_close_fd(Service *bsd, int32_t fd) {
    return call_svc(bsd, 26, &fd, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
}
static IpcResp bsd_poll1(Service *bsd, int32_t fd, int16_t events, int32_t timeout, int16_t *revents) {
    struct __attribute__((packed)) { int32_t fd; int16_t events, revents; } in = {fd, events, 0}, out = {0};
    uint32_t args[2] = {1, (uint32_t)timeout};
    IpcResp r = call_svc(bsd, 6, args, sizeof args, &in, sizeof in, NULL, 0, &out, sizeof out, NULL, 0);
    *revents = out.revents;
    return r;
}

static uint64_t ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

typedef struct {
    Service *bsd;
    int32_t fd;
    int cmd;  // 24 write 1 after a pause, 25 a blocking read, 6 a 5 s Poll for POLLIN
    int32_t ret, err;
    uint64_t value;
} EvfdJob;

static void *evfd_job(void *p) {
    EvfdJob *j = p;
    if (j->cmd == 24) {
        usleep(50 * 1000);
        IpcResp r = evfd_write(j->bsd, j->fd, 1, 8);
        j->ret = bsd_ret(&r), j->err = bsd_err(&r);
    } else if (j->cmd == 6) {
        int16_t rev = 0;
        IpcResp r = bsd_poll1(j->bsd, j->fd, 0x1, 5000, &rev);
        j->ret = bsd_ret(&r), j->value = (uint16_t)rev;
    } else {
        IpcResp r = evfd_read(j->bsd, j->fd, &j->value, 8);
        j->ret = bsd_ret(&r), j->err = bsd_err(&r);
    }
    return NULL;
}

extern const ResetFn __start_resets[], __stop_resets[];
static void run_resets(void) {
    for (const ResetFn *f = __start_resets; f < __stop_resets; f++) (*f)();
}

static void test_bsd_eventfd(void) {
    Service *bsd = service_lookup("bsd:u");
    IpcResp r;
    int16_t rev = 0;
    uint64_t v = 0;

    // offline: as before, a coherent network-down error and no descriptor
    g_settings.net_enabled = false;
    r = evfd_new(bsd, 0, 0);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_ENETDOWN);
    g_settings.net_enabled = true;

    // gRPC's availability probe: EventFd(0, 0) then Close
    r = evfd_new(bsd, 0, 0);
    int32_t probe = bsd_ret(&r);
    assert(probe >= 3 && bsd_err(&r) == 0);
    r = bsd_close_fd(bsd, probe);
    assert(bsd_ret(&r) == 0);
    r = evfd_read(bsd, probe, &v, 8);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EBADF);

    // gRPC's wakeup fd: EventFd(0, EFD_NONBLOCK | EFD_CLOEXEC) = (0, 6)
    r = evfd_new(bsd, 0, 6);
    int32_t fd = bsd_ret(&r);
    assert(fd >= 3 && bsd_err(&r) == 0);
    int32_t getfl[3] = {fd, BSD_F_GETFL, 0};
    r = call_svc(bsd, 20, getfl, sizeof getfl, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(bsd_ret(&r) == BSD_O_NONBLOCK);
    r = evfd_read(bsd, fd, &v, 8);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    r = bsd_poll1(bsd, fd, 0x1, 0, &rev);
    assert(bsd_ret(&r) == 0 && rev == 0);
    r = bsd_poll1(bsd, fd, 0x4, 0, &rev);  // writable while the count has room
    assert(bsd_ret(&r) == 1 && rev == 0x4);

    // write, poll, read: counter semantics (the sum, then zero)
    r = evfd_write(bsd, fd, 1, 8);
    assert(bsd_ret(&r) == 8 && bsd_err(&r) == 0);
    r = evfd_write(bsd, fd, 2, 8);
    assert(bsd_ret(&r) == 8);
    r = bsd_poll1(bsd, fd, 0x1, 1000, &rev);
    assert(bsd_ret(&r) == 1 && rev == 0x1);
    r = evfd_read(bsd, fd, &v, 8);
    assert(bsd_ret(&r) == 8 && v == 3);
    r = evfd_read(bsd, fd, &v, 8);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    r = bsd_poll1(bsd, fd, 0x1, 0, &rev);
    assert(bsd_ret(&r) == 0 && rev == 0);

    // a poll that sleeps is woken by a write from another thread (the gRPC kick), well before its timeout
    EvfdJob kick = {bsd, fd, 24, 0, 0, 0};
    pthread_t th;
    uint64_t t0 = ms_now();
    pthread_create(&th, NULL, evfd_job, &kick);
    r = bsd_poll1(bsd, fd, 0x1, 5000, &rev);
    pthread_join(th, NULL);
    assert(bsd_ret(&r) == 1 && rev == 0x1 && ms_now() - t0 < 4000 && kick.ret == 8);
    r = evfd_read(bsd, fd, &v, 8);
    assert(bsd_ret(&r) == 8 && v == 1);

    // Poll mixing an EventFd and a real socket counts ready entries, not wake sockets
    uint32_t udp_in[3] = {BSD_AF_INET, BSD_SOCK_DGRAM, BSD_IPPROTO_UDP};
    r = call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t udp = bsd_ret(&r);
    assert(udp >= 3);
    r = evfd_write(bsd, fd, 5, 8);
    struct __attribute__((packed)) { int32_t fd; int16_t events, revents; } two[2] = {{udp, 0x1, 0}, {fd, 0x1, 0}}, two_out[2];
    uint32_t pargs[2] = {2, 1000};
    r = call_svc(bsd, 6, pargs, sizeof pargs, two, sizeof two, NULL, 0, two_out, sizeof two_out, NULL, 0);
    assert(bsd_ret(&r) == 1 && two_out[0].revents == 0 && two_out[1].revents == 0x1);

    // Select sees it too (read set), and only in the set asked for
    uint8_t rset[128] = {0}, rout[128] = {0}, wout[128] = {0};
    rset[fd / 8] |= (uint8_t)(1u << (fd % 8));
    uint8_t sel_in[25] = {0};
    uint32_t nfds = (uint32_t)fd + 1;
    memcpy(sel_in, &nfds, 4);
    sel_in[24] = 1;  // timeout 0
    IpcReq sreq = {0};
    IpcResp sresp = {0};
    sreq.type = 4, sreq.cmd = 5, sreq.data = sel_in, sreq.data_size = sizeof sel_in;
    sreq.a[0].addr = (uint64_t)(uintptr_t)rset, sreq.a[0].size = sizeof rset, sreq.na = 1;
    sreq.b[0].addr = (uint64_t)(uintptr_t)rout, sreq.b[0].size = sizeof rout;
    sreq.b[1].addr = (uint64_t)(uintptr_t)wout, sreq.b[1].size = sizeof wout, sreq.nb = 2;
    bsd->handler(bsd, &sreq, &sresp);
    assert(bsd_ret(&sresp) == 1 && (rout[fd / 8] & (1u << (fd % 8))) && !(wout[fd / 8] & (1u << (fd % 8))));
    r = evfd_read(bsd, fd, &v, 8);
    assert(bsd_ret(&r) == 8 && v == 5);
    bsd_close_fd(bsd, udp);

    // invalid arguments
    r = evfd_new(bsd, 0, 0x8);  // unknown flag bit
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EINVAL);
    r = evfd_new(bsd, UINT64_MAX, 0);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EINVAL);
    uint64_t zero[2] = {0};
    r = call_svc(bsd, 31, zero, 12, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // initval cut short
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EINVAL);
    r = evfd_write(bsd, fd, UINT64_MAX, 8);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EINVAL);
    r = evfd_write(bsd, fd, 1, 4);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EINVAL);
    r = evfd_read(bsd, fd, &v, 4);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EINVAL);
    uint8_t rbuf[16];
    int32_t recv_in[2] = {fd, 0};
    r = call_svc(bsd, 8, recv_in, sizeof recv_in, NULL, 0, NULL, 0, rbuf, sizeof rbuf, NULL, 0);  // Recv
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_ENOTSOCK);
    r = evfd_read(bsd, 0, &v, 8);  // the bug this replaces: EventFd's initval read as fd 0
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EBADF);
    r = bsd_close_fd(bsd, fd);
    assert(bsd_ret(&r) == 0);

    // a full count: a non-blocking write is EAGAIN, POLLOUT not ready
    r = evfd_new(bsd, UINT64_C(0xfffffffffffffffe), 4);
    int32_t full = bsd_ret(&r);
    assert(full >= 3);
    r = evfd_write(bsd, full, 1, 8);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    r = bsd_poll1(bsd, full, 0x4, 0, &rev);
    assert(bsd_ret(&r) == 0 && rev == 0);
    bsd_close_fd(bsd, full);

    // semaphore mode: one at a time
    r = evfd_new(bsd, 2, 1 | 4);
    int32_t sem = bsd_ret(&r);
    assert(sem >= 3);
    r = evfd_read(bsd, sem, &v, 8);
    assert(bsd_ret(&r) == 8 && v == 1);
    r = evfd_read(bsd, sem, &v, 8);
    assert(bsd_ret(&r) == 8 && v == 1);
    r = evfd_read(bsd, sem, &v, 8);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    bsd_close_fd(bsd, sem);

    // blocking: a read waits for a write, and Close wakes a waiting read with EBADF
    r = evfd_new(bsd, 0, 0);
    int32_t blk = bsd_ret(&r);
    EvfdJob rd = {bsd, blk, 25, 0, 0, 0};
    pthread_create(&th, NULL, evfd_job, &rd);
    usleep(50 * 1000);
    r = evfd_write(bsd, blk, 7, 8);
    pthread_join(th, NULL);
    assert(rd.ret == 8 && rd.value == 7);
    rd = (EvfdJob){bsd, blk, 25, 0, 0, 0};
    pthread_create(&th, NULL, evfd_job, &rd);
    usleep(50 * 1000);
    r = bsd_close_fd(bsd, blk);
    pthread_join(th, NULL);
    assert(bsd_ret(&r) == 0 && rd.ret == -1 && rd.err == BSD_EBADF);

    // Close also wakes a Poll asleep on it (POLLNVAL), long before its timeout
    r = evfd_new(bsd, 0, 4);
    int32_t pl = bsd_ret(&r);
    rd = (EvfdJob){bsd, pl, 6, 0, 0, 0};
    t0 = ms_now();
    pthread_create(&th, NULL, evfd_job, &rd);
    usleep(50 * 1000);
    bsd_close_fd(bsd, pl);
    pthread_join(th, NULL);
    assert(rd.ret == 1 && rd.value == 0x20 && ms_now() - t0 < 4000);

    // the reset (game exit/restart) closes them and wakes their waiters
    r = evfd_new(bsd, 0, 0);
    int32_t rst = bsd_ret(&r);
    rd = (EvfdJob){bsd, rst, 25, 0, 0, 0};
    pthread_create(&th, NULL, evfd_job, &rd);
    usleep(50 * 1000);
    run_resets();
    pthread_join(th, NULL);
    assert(rd.ret == -1 && rd.err == BSD_EBADF);
    r = evfd_read(bsd, rst, &v, 8);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EBADF);

    g_settings.net_enabled = false;
    printf("[test] bsd EventFd passed\n");
}

static void test_nsd_env_and_setting_name(void) {
    Service *nsd = service_lookup("nsd:u");
    uint8_t env[8], name[0x100];

    // offline: the existing offline error, nothing written
    g_settings.net_enabled = false;
    memset(env, 0xAA, sizeof env);
    IpcResp r = call_svc(nsd, 11, NULL, 0, NULL, 0, NULL, 0, env, sizeof env, NULL, 0);
    assert(r.result == MAKE_RESULT(131, 6) && env[0] == 0xAA);
    r = call_svc(nsd, 10, NULL, 0, NULL, 0, NULL, 0, name, sizeof name, NULL, 0);
    assert(r.result == MAKE_RESULT(131, 6));

    g_settings.net_enabled = true;
    // cmd 11 GetEnvironmentIdentifier: out buffer of 8 (0x16), "lp1" + NUL, zero-padded; no raw output
    memset(env, 0xAA, sizeof env);
    r = call_svc(nsd, 11, NULL, 0, NULL, 0, NULL, 0, env, sizeof env, NULL, 0);
    assert(r.result == 0 && r.data_size == 0 && !memcmp(env, "lp1\0\0\0\0\0", 8));
    uint8_t small[4] = {0xAA, 0xAA, 0xAA, 0xAA};
    r = call_svc(nsd, 11, NULL, 0, NULL, 0, NULL, 0, small, sizeof small, NULL, 0);
    assert(r.result != 0 && small[0] == 0xAA);

    // cmd 10 GetSettingName: not implemented - an error, the buffer untouched (no invented name, no zeros as success)
    memset(name, 0xAA, sizeof name);
    r = call_svc(nsd, 10, NULL, 0, NULL, 0, NULL, 0, name, sizeof name, NULL, 0);
    assert(r.result != 0 && name[0] == 0xAA && name[0xff] == 0xAA);

    close_svc(nsd);
    g_settings.net_enabled = false;
    printf("[test] nsd GetEnvironmentIdentifier & GetSettingName passed\n");
}

// The new log lines carry descriptor numbers and flags only.
static void test_eventfd_nsd_logs(void) {
    char logpath[] = "/tmp/pokev_evfd_log_XXXXXX";
    int lfd = mkstemp(logpath);
    assert(lfd >= 0);
    fflush(stderr);
    int saved = dup(2);
    dup2(lfd, 2);
    setenv("LARECOMP_NET_TRACE", "1", 1);
    g_settings.net_enabled = true;
    Service *bsd = service_lookup("bsd:u");
    IpcResp r = evfd_new(bsd, 0, 6);
    int32_t fd = bsd_ret(&r);
    evfd_write(bsd, fd, 1, 8);
    bsd_close_fd(bsd, fd);
    Service *nsd = service_lookup("nsd:u");
    uint8_t name[0x100];
    call_svc(nsd, 10, NULL, 0, NULL, 0, NULL, 0, name, sizeof name, NULL, 0);
    close_svc(nsd);
    unsetenv("LARECOMP_NET_TRACE");
    g_settings.net_enabled = false;
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    char buf[8192] = {0};
    FILE *f = fopen(logpath, "r");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    unlink(logpath);
    close(lfd);
    buf[n] = 0;
    bool ok = strstr(buf, "EventFd -> fd") && strstr(buf, "non-blocking=1") &&
              strstr(buf, "GetSettingName (cmd 10): not implemented") &&
              !strstr(buf, "nx2.") && !strstr(buf, "eyJ") && !strstr(buf, "pid");
    if (!ok) printf("[test] captured log:\n%s\n", buf);
    assert(ok);
    printf("[test] EventFd & nsd logs carry no account data passed\n");
}

// ---- sfdnsres GetAddrInfo: cmd 12's 16-byte answer, cmd 6's 12, and the entries as the SDK's DNSSerializer reads
// them (FromBufferInternal<AddrInfo>, FromBuffer<SockAddrIn>/<sockaddr_in6>: big-endian fields, no sin_len, port and
// address through Ntoh). Numeric hosts and the redirect only: no lookup leaves the machine.

static uint32_t rd32be(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t rd16be(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

typedef struct { int family; uint8_t port_net[2]; uint8_t addr_net[16]; } DecodedAddr;

// The SDK reader's steps; returns the entries (or -1 on a malformed buffer) and the bytes consumed
static int sdk_decode(const uint8_t *b, size_t n, DecodedAddr *out, int cap, size_t *used) {
    size_t pos = 0;
    int k = 0;
    for (;;) {
        if (pos + 4 > n) return -1;
        if (rd32be(b + pos) != 0xBEEFCAFEu) {
            if (rd32be(b + pos) != 0) return -1;
            pos += 4;
            break;
        }
        if (pos + 24 > n) return -1;
        int fam = (int)rd32be(b + pos + 8);
        uint32_t alen = rd32be(b + pos + 20);
        pos += 24;
        if ((fam == BSD_AF_INET && alen != 16) || (fam == BSD_AF_INET6 && alen != 28) || pos + alen > n) return -1;
        if (k < cap) {
            out[k].family = (uint8_t)rd16be(b + pos);  // (the reader keeps the low byte)
            // the reader stores Ntoh(u16)/Ntoh(u32) of the wire as the in-memory value: wire bytes reversed
            uint16_t port_mem = rd16be(b + pos + 2);
            memcpy(out[k].port_net, &port_mem, 2);
            if (fam == BSD_AF_INET) {
                uint32_t a_mem = rd32be(b + pos + 4);
                memcpy(out[k].addr_net, &a_mem, 4);
            } else {
                memcpy(out[k].addr_net, b + pos + 8, 16);
            }
        }
        pos += alen;
        size_t cl = strnlen((const char *)b + pos, n - pos);
        if (pos + cl + 1 > n) return -1;
        pos += cl + 1;
        k++;
    }
    *used = pos;
    return k;
}

static IpcResp dns_call(Service *dns, uint32_t cmd, const char *node, const char *svc, void *out, uint64_t out_sz) {
    uint8_t in[24] = {0};
    return call_svc(dns, cmd, in, cmd == 12 ? 24 : 16, node, node ? strlen(node) + 1 : 0, svc, svc ? strlen(svc) + 1 : 0,
                    out, out_sz, NULL, 0);
}

static void test_sfdnsres_layouts(void) {
    Service *dns = service_lookup("sfdnsres");
    uint8_t buf[2048];
    DecodedAddr d[8];
    size_t used = 0;
    IpcResp r;

    // offline: both fail, no data, each in its own layout
    g_settings.net_enabled = false;
    r = dns_call(dns, 12, "127.0.0.1", "443", buf, sizeof buf);
    assert(r.data_size == 16 && *(uint32_t *)r.data == 0 && *(int32_t *)(r.data + 4) == -4 &&
           *(int32_t *)(r.data + 12) == BSD_ENETDOWN);
    r = dns_call(dns, 6, "127.0.0.1", "443", buf, sizeof buf);
    assert(r.data_size == 12 && *(int32_t *)r.data == BSD_ENETDOWN && *(int32_t *)(r.data + 4) == -4 &&
           *(uint32_t *)(r.data + 8) == 0);

    g_settings.net_enabled = true;
    // cmd 12, IPv4: size at +0 = the bytes the reader consumes, GAI/h_errno/errno 0, 127.0.0.1:443 decoded back
    memset(buf, 0xAA, sizeof buf);
    r = dns_call(dns, 12, "127.0.0.1", "443", buf, sizeof buf);
    uint32_t size12 = *(uint32_t *)r.data;
    assert(r.result == 0 && r.data_size == 16 && size12 > 0 && *(int32_t *)(r.data + 4) == 0 &&
           *(int32_t *)(r.data + 8) == 0 && *(int32_t *)(r.data + 12) == 0);
    int n = sdk_decode(buf, size12, d, 8, &used);
    assert(n >= 1 && used == size12);
    assert(d[0].family == BSD_AF_INET && d[0].port_net[0] == 0x01 && d[0].port_net[1] == 0xBB);
    assert(!memcmp(d[0].addr_net, "\x7f\x00\x00\x01", 4));
    // the wire itself: family 00 02, then port and address byte-reversed, no sin_len
    assert(rd32be(buf) == 0xBEEFCAFEu && buf[24] == 0x00 && buf[25] == 0x02 && buf[26] == 0xBB && buf[27] == 0x01 &&
           !memcmp(buf + 28, "\x01\x00\x00\x7f", 4));

    // cmd 12, IPv6 (numeric ::1): 28-byte address, the 16 bytes as they are
    r = dns_call(dns, 12, "::1", "80", buf, sizeof buf);
    if (*(int32_t *)(r.data + 4) == 0) {  // (a host without IPv6 support may refuse even the numeric form)
        n = sdk_decode(buf, *(uint32_t *)r.data, d, 8, &used);
        assert(n >= 1 && used == *(uint32_t *)r.data && d[0].family == BSD_AF_INET6 && d[0].port_net[1] == 80 &&
               d[0].addr_net[15] == 1);
    }

    // cmd 12 through the redirect (as the NPLN tenant is): the redirected address comes back
    snprintf(g_settings.net_redirect_host, sizeof g_settings.net_redirect_host, "127.0.0.1");
    r = dns_call(dns, 12, "api.lp1.npln.nintendo.net", "443", buf, sizeof buf);
    assert(*(int32_t *)(r.data + 4) == 0);
    n = sdk_decode(buf, *(uint32_t *)r.data, d, 8, &used);
    assert(n >= 1 && !memcmp(d[0].addr_net, "\x7f\x00\x00\x01", 4));
    g_settings.net_redirect_host[0] = 0;

    // no result: neither node nor service (a local EAI_NONAME, no lookup) - an error with size 0, not an empty success
    r = dns_call(dns, 12, NULL, NULL, buf, sizeof buf);
    assert(*(uint32_t *)r.data == 0 && *(int32_t *)(r.data + 4) != 0 && *(int32_t *)(r.data + 8) != 0);
    // an answer buffer too small for one entry: no address went out, so an error too
    uint8_t tiny[8];
    r = dns_call(dns, 12, "127.0.0.1", "443", tiny, sizeof tiny);
    assert(*(uint32_t *)r.data == 0 && *(int32_t *)(r.data + 4) != 0);

    // cmd 6 keeps its own 12 bytes: errno +0, GAI +4, size +8 - and the same entry format
    r = dns_call(dns, 6, "127.0.0.1", "443", buf, sizeof buf);
    assert(r.data_size == 12 && *(int32_t *)r.data == 0 && *(int32_t *)(r.data + 4) == 0);
    n = sdk_decode(buf, *(uint32_t *)(r.data + 8), d, 8, &used);
    assert(n >= 1 && used == *(uint32_t *)(r.data + 8) && !memcmp(d[0].addr_net, "\x7f\x00\x00\x01", 4));
    r = dns_call(dns, 6, NULL, NULL, buf, sizeof buf);
    assert(r.data_size == 12 && *(int32_t *)(r.data + 4) != 0 && *(uint32_t *)(r.data + 8) == 0);

    close_svc(dns);
    g_settings.net_enabled = false;
    printf("[test] sfdnsres cmd 12 / cmd 6 layouts and address format passed\n");
}

static int sdk_decode_hostent(const uint8_t *b, size_t n, char *name_out, size_t name_cap,
                              uint8_t addrs_out[8][4], size_t *used) {
    size_t pos = 0;
    size_t nl = strnlen((const char *)b, n);
    if (nl >= n) return -1;  // missing NUL terminator for h_name
    if (name_out && name_cap) {
        size_t cp = nl < name_cap - 1 ? nl : name_cap - 1;
        memcpy(name_out, b, cp);
        name_out[cp] = '\0';
    }
    pos += nl + 1;
    if (pos + 4 > n) return -1;
    uint32_t naliases = rd32be(b + pos);
    pos += 4;
    for (uint32_t i = 0; i < naliases; i++) {
        size_t al = strnlen((const char *)b + pos, n - pos);
        if (pos + al >= n) return -1;
        pos += al + 1;
    }
    if (pos + 8 > n) return -1;
    uint16_t addrtype = rd16be(b + pos);
    uint16_t addrlen = rd16be(b + pos + 2);
    uint32_t naddrs = rd32be(b + pos + 4);
    pos += 8;
    if (addrtype != BSD_AF_INET || addrlen != 4) return -1;
    if (pos + (size_t)naddrs * 4 > n) return -1;
    int got = 0;
    for (uint32_t i = 0; i < naddrs; i++, pos += 4) {
        if (got < 8) {
            // Switch SDK reads wire u32 and applies ntohl (reversing the 4 wire bytes into network-order in_addr).
            uint32_t raw_le;
            memcpy(&raw_le, b + pos, 4);
            uint32_t net_val = ntohl(raw_le);
            memcpy(addrs_out[got], &net_val, 4);
            got++;
        }
    }
    *used = pos;
    return got;
}

static void test_sfdnsres_hostent(void) {
    Service *dns = service_lookup("sfdnsres");
    uint8_t buf[512];
    uint8_t raw_in[20] = {0};
    uint32_t opt_ver = 1, num_opt = 3;
    memcpy(raw_in + 0, &opt_ver, 4);
    memcpy(raw_in + 4, &num_opt, 4);
    uint8_t opts60[60] = {0x00, 0x00, 0x75, 0x31, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x01, 0x01};
    IpcReq req;
    IpcResp resp;
    char hname[128];
    uint8_t addrs[8][4];
    size_t used = 0;

    // 1. Offline fail-closed: cmd 10 (size +0, h_errno +4, errno +8) and cmd 2 (h_errno +0, errno +4, size +8).
    g_settings.net_enabled = false;
    memset(buf, 0xCC, sizeof buf);
    const char loop_host[] = "127.0.0.1";
    memset(&req, 0, sizeof req);
    memset(&resp, 0, sizeof resp);
    req.cmd = 10;
    req.data = raw_in;
    req.data_size = sizeof raw_in;
    req.na = 2;
    req.a[0].addr = (uint64_t)(uintptr_t)loop_host;
    req.a[0].size = sizeof loop_host;
    req.a[1].addr = (uint64_t)(uintptr_t)opts60;
    req.a[1].size = sizeof opts60;
    req.nb = 1;
    req.b[0].addr = (uint64_t)(uintptr_t)buf;
    req.b[0].size = sizeof buf;
    dns->handler(dns, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 12);
    assert(*(uint32_t *)resp.data == 0 && *(int32_t *)(resp.data + 4) == 3 && *(int32_t *)(resp.data + 8) == BSD_ENETDOWN);
    assert(buf[0] == 0xCC);

    memset(&resp, 0, sizeof resp);
    req.cmd = 2;
    req.na = 1;
    dns->handler(dns, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 12);
    assert(*(int32_t *)resp.data == 3 && *(int32_t *)(resp.data + 4) == BSD_ENETDOWN && *(uint32_t *)(resp.data + 8) == 0);

    // 2. Online cmd 10 with numeric IPv4 "127.0.0.1" + 60B options (exact Violet 4.0.0 IPC shape).
    g_settings.net_enabled = true;
    memset(buf, 0xAA, sizeof buf);
    memset(&resp, 0, sizeof resp);
    req.cmd = 10;
    req.na = 2;
    dns->handler(dns, &req, &resp);
    uint32_t sz10 = *(uint32_t *)resp.data;
    assert(resp.result == 0 && resp.data_size == 12 && sz10 > 0);
    assert(*(int32_t *)(resp.data + 4) == 0 && *(int32_t *)(resp.data + 8) == 0);
    int n = sdk_decode_hostent(buf, sz10, hname, sizeof hname, addrs, &used);
    assert(n >= 1 && used == sz10);
    assert(!strcmp(hname, "127.0.0.1"));
    assert(!memcmp(addrs[0], "\x7f\x00\x00\x01", 4));
    // Verify exact wire byte-reversal at the end of the 1-address hostent: 01 00 00 7f.
    assert(!memcmp(buf + sz10 - 4, "\x01\x00\x00\x7f", 4));

    // 3. Online cmd 2 with numeric IPv4 "127.0.0.1": legacy OutRaw order (h_errno +0, errno +4, size +8).
    memset(buf, 0xAA, sizeof buf);
    memset(&resp, 0, sizeof resp);
    req.cmd = 2;
    req.na = 1;
    dns->handler(dns, &req, &resp);
    uint32_t sz2 = *(uint32_t *)(resp.data + 8);
    assert(resp.result == 0 && resp.data_size == 12 && sz2 == sz10);
    assert(*(int32_t *)resp.data == 0 && *(int32_t *)(resp.data + 4) == 0);
    n = sdk_decode_hostent(buf, sz2, hname, sizeof hname, addrs, &used);
    assert(n >= 1 && used == sz2 && !memcmp(addrs[0], "\x7f\x00\x00\x01", 4));

    // 4. Redirected Nintendo domain via cmd 10 resolves to redirected IPv4.
    snprintf(g_settings.net_redirect_host, sizeof g_settings.net_redirect_host, "127.0.0.1");
    const char nncs_host[] = "nncs1-lp1.n.n.srv.nintendo.net";
    memset(&resp, 0, sizeof resp);
    req.cmd = 10;
    req.na = 2;
    req.a[0].addr = (uint64_t)(uintptr_t)nncs_host;
    req.a[0].size = sizeof nncs_host;
    dns->handler(dns, &req, &resp);
    sz10 = *(uint32_t *)resp.data;
    assert(resp.result == 0 && resp.data_size == 12 && sz10 > 0);
    assert(*(int32_t *)(resp.data + 4) == 0 && *(int32_t *)(resp.data + 8) == 0);
    n = sdk_decode_hostent(buf, sz10, hname, sizeof hname, addrs, &used);
    assert(n >= 1 && used == sz10 && !memcmp(addrs[0], "\x7f\x00\x00\x01", 4));
    g_settings.net_redirect_host[0] = 0;

    // 5. Non-NUL-terminated hostname buffer resolves safely within bounds.
    const uint8_t non_nul_ip[9] = {'1', '2', '7', '.', '0', '.', '0', '.', '1'};
    memset(&resp, 0, sizeof resp);
    req.a[0].addr = (uint64_t)(uintptr_t)non_nul_ip;
    req.a[0].size = sizeof non_nul_ip;
    dns->handler(dns, &req, &resp);
    sz10 = *(uint32_t *)resp.data;
    assert(resp.data_size == 12 && sz10 > 0 && *(int32_t *)(resp.data + 4) == 0);
    n = sdk_decode_hostent(buf, sz10, hname, sizeof hname, addrs, &used);
    assert(n >= 1 && !memcmp(addrs[0], "\x7f\x00\x00\x01", 4));

    // 6. Invalid / edge inputs: missing buffer, null addr, >255-byte name, tiny output buffer.
    memset(&req, 0, sizeof req);
    memset(&resp, 0, sizeof resp);
    req.cmd = 10;
    dns->handler(dns, &req, &resp);
    assert(resp.data_size == 12 && *(uint32_t *)resp.data == 0 && *(int32_t *)(resp.data + 4) == 1 &&
           *(int32_t *)(resp.data + 8) == BSD_EINVAL);

    req.na = 1;
    req.a[0].addr = 0;
    req.a[0].size = 64;
    memset(&resp, 0, sizeof resp);
    dns->handler(dns, &req, &resp);
    assert(resp.data_size == 12 && *(uint32_t *)resp.data == 0 && *(int32_t *)(resp.data + 4) == 1 &&
           *(int32_t *)(resp.data + 8) == BSD_EINVAL);

    char overlong[300];
    memset(overlong, 'a', sizeof overlong);
    req.a[0].addr = (uint64_t)(uintptr_t)overlong;
    req.a[0].size = sizeof overlong;
    memset(&resp, 0, sizeof resp);
    dns->handler(dns, &req, &resp);
    assert(resp.data_size == 12 && *(uint32_t *)resp.data == 0 && *(int32_t *)(resp.data + 4) == 1 &&
           *(int32_t *)(resp.data + 8) == BSD_EINVAL);

    uint8_t tiny[8];
    req.a[0].addr = (uint64_t)(uintptr_t)loop_host;
    req.a[0].size = sizeof loop_host;
    req.nb = 1;
    req.b[0].addr = (uint64_t)(uintptr_t)tiny;
    req.b[0].size = sizeof tiny;
    memset(&resp, 0, sizeof resp);
    dns->handler(dns, &req, &resp);
    assert(resp.data_size == 12 && *(uint32_t *)resp.data == 0 && *(int32_t *)(resp.data + 4) == 3 &&
           *(int32_t *)(resp.data + 8) == BSD_ENOBUFS);

    close_svc(dns);
    g_settings.net_enabled = false;
    printf("[test] sfdnsres cmd 10 / cmd 2 GetHostByName hostent serialization passed\n");
}

static void test_ssl_connection_options_and_alpn(void) {
    const uint32_t SSL_INVALID_ARG = MAKE_RESULT(123, 102);
    g_settings.net_enabled = true;
    Service *ssl_svc = service_lookup("ssl");
    Service *bsd = service_lookup("bsd:u");
    assert(ssl_svc && bsd);

    uint32_t ssl_ver[4] = {0x20, 0, 0, 0};  // TLS 1.2
    IpcResp r = call_svc(ssl_svc, 0, ssl_ver, sizeof ssl_ver, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *ctx = r.objects[0];

    r = call_svc(ctx, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *conn = r.objects[0];

    // --- SetOption (cmd 22): InRaw = { u8 flag (+0), u8 pad[3], u32 SslOptionType (+4) } ---
    // 1. Default GetOption (cmd 23) values for options 0, 1, 2 are 0 (1-byte OutRaw).
    for (uint32_t opt = 0; opt <= 2; opt++) {
        r = call_svc(conn, 23, &opt, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == 0 && r.data_size == 1 && r.data[0] == 0);
    }

    // 2. Valid SetOption for DoNotCloseSocket(0), GetServerCertChain(1), SkipDefaultVerify(2), EnableAlpn(3).
    for (uint32_t opt = 0; opt <= 3; opt++) {
        uint8_t in[8] = {0};
        in[0] = 1;
        memcpy(in + 4, &opt, 4);
        r = call_svc(conn, 22, in, sizeof in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == 0 && r.data_size == 0);
    }
    // Verify GetOption reads back 1 for 0, 1, 2, and rejects SetOption-only EnableAlpn(3).
    for (uint32_t opt = 0; opt <= 2; opt++) {
        r = call_svc(conn, 23, &opt, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == 0 && r.data_size == 1 && r.data[0] == 1);
    }
    uint32_t opt_alpn = 3;
    r = call_svc(conn, 23, &opt_alpn, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == SSL_INVALID_ARG);

    // Clear GetServerCertChain(1) back to 0 and verify.
    {
        uint8_t in[8] = {0, 0, 0, 0, 1, 0, 0, 0};
        r = call_svc(conn, 22, in, sizeof in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == 0);
        uint32_t opt1 = 1;
        r = call_svc(conn, 23, &opt1, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == 0 && r.data_size == 1 && r.data[0] == 0);
    }

    // 3. Unknown options and malformed/short InRaw fail with SSL_INVALID_ARG (never silent success).
    {
        uint8_t bad_opt[8] = {1, 0, 0, 0, 99, 0, 0, 0};
        r = call_svc(conn, 22, bad_opt, sizeof bad_opt, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == SSL_INVALID_ARG);
        uint32_t unk = 4;
        r = call_svc(conn, 23, &unk, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == SSL_INVALID_ARG);
        r = call_svc(conn, 22, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == SSL_INVALID_ARG);
        r = call_svc(conn, 22, bad_opt, 7, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == SSL_INVALID_ARG);
        r = call_svc(conn, 23, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == SSL_INVALID_ARG);
        r = call_svc(conn, 23, &unk, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == SSL_INVALID_ARG);
    }

    // 4. DoNotCloseSocket(0) must be rejected once SetSocketDescriptor(cmd 0) has been called (libnx ssl.h:174).
    int32_t tcp_in[3] = {BSD_AF_INET, BSD_SOCK_STREAM, BSD_IPPROTO_TCP};
    r = call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t fd = *(int32_t *)r.data;
    assert(fd >= 0);
    r = call_svc(conn, 0, &fd, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    {
        uint8_t dnc[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        r = call_svc(conn, 22, dnc, sizeof dnc, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == SSL_INVALID_ARG);
    }

    // --- SetNextAlpnProto (cmd 26) & GetNextAlpnProto (cmd 27) ---
    // 5. Missing, empty, 1-byte, zero-entry, and truncated ALPN lists must fail with SSL_INVALID_ARG.
    r = call_svc(conn, 26, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == SSL_INVALID_ARG);
    const uint8_t bad1[1] = {1};
    r = call_svc(conn, 26, NULL, 0, bad1, sizeof bad1, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == SSL_INVALID_ARG);
    const uint8_t bad_zero[2] = {0, 'a'};
    r = call_svc(conn, 26, NULL, 0, bad_zero, sizeof bad_zero, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == SSL_INVALID_ARG);
    const uint8_t bad_trunc[3] = {5, 'h', '2'};
    r = call_svc(conn, 26, NULL, 0, bad_trunc, sizeof bad_trunc, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == SSL_INVALID_ARG);

    // 6. Valid ALPN list (single and multi-protocol) succeeds.
    const uint8_t alpn_multi[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    r = call_svc(conn, 26, NULL, 0, alpn_multi, sizeof alpn_multi, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);

    // 7. GetNextAlpnProto (cmd 27): missing out_buf fails; valid out_buf before handshake returns NoSupport(0), len=0.
    r = call_svc(conn, 27, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == SSL_INVALID_ARG);
    char alpn_out[16];
    memset(alpn_out, 0x5A, sizeof alpn_out);
    r = call_svc(conn, 27, NULL, 0, NULL, 0, NULL, 0, alpn_out, sizeof alpn_out, NULL, 0);
    assert(r.result == 0 && r.data_size == 8 && *(uint32_t *)r.data == 0 && *(uint32_t *)(r.data + 4) == 0);

    close_svc(conn);
    close_svc(ctx);
    call_svc(bsd, 26, &fd, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    close_svc(bsd);
    close_svc(ssl_svc);
    g_settings.net_enabled = false;
    printf("[test] ssl IConnection cmd 22/23 (SetOption/GetOption) and cmd 26/27 (ALPN) passed\n");
}

static void test_nsd_sfdnsres_ssl_hostname_separation(void) {
    g_settings.net_enabled = true;
    // Simulate Nextendo network-config active: server_host -> 127.0.0.1, nat_host -> 127.0.0.1.
    nxe_set_network("127.0.0.1", "127.0.0.1", NULL);

    // 1. nsd:u Resolve/ResolveEx expands '%' -> 'lp1' and preserves the original Nintendo FQDN (not overwritten).
    Service *nsd = service_lookup("nsd:u");
    assert(nsd);
    const char tmpl[] = "v3-%.vp.n.srv.nintendo.net";
    char nsd_out[256] = {0};
    IpcResp r = call_svc(nsd, 20, NULL, 0, tmpl, sizeof tmpl, NULL, 0, nsd_out, sizeof nsd_out, NULL, 0);
    assert(r.result == 0 && !strcmp(nsd_out, "v3-lp1.vp.n.srv.nintendo.net"));
    memset(nsd_out, 0, sizeof nsd_out);
    r = call_svc(nsd, 21, NULL, 0, tmpl, sizeof tmpl, NULL, 0, nsd_out, sizeof nsd_out, NULL, 0);
    assert(r.result == 0 && !strcmp(nsd_out, "v3-lp1.vp.n.srv.nintendo.net"));
    close_svc(nsd);

    // 2. sfdnsres cmd 10 redirects the preserved Nintendo FQDN to the Nextendo server IP (127.0.0.1).
    Service *dns = service_lookup("sfdnsres");
    assert(dns);
    uint8_t raw_in[20] = {1, 0, 0, 0, 3, 0, 0, 0};
    uint8_t hostent_buf[512] = {0};
    IpcReq dreq;
    memset(&dreq, 0, sizeof dreq);
    dreq.cmd = 10;
    dreq.data = raw_in;
    dreq.data_size = sizeof raw_in;
    dreq.na = 1;
    dreq.a[0].addr = (uint64_t)(uintptr_t)nsd_out;
    dreq.a[0].size = strlen(nsd_out) + 1;
    dreq.nb = 1;
    dreq.b[0].addr = (uint64_t)(uintptr_t)hostent_buf;
    dreq.b[0].size = sizeof hostent_buf;
    IpcResp dresp;
    memset(&dresp, 0, sizeof dresp);
    dns->handler(dns, &dreq, &dresp);
    uint32_t sz = *(uint32_t *)dresp.data;
    assert(dresp.result == 0 && dresp.data_size == 12 && sz > 0 && *(int32_t *)(dresp.data + 4) == 0);
    char hname[128] = {0};
    uint8_t addrs[8][4];
    size_t used = 0;
    int n = sdk_decode_hostent(hostent_buf, sz, hname, sizeof hname, addrs, &used);
    assert(n >= 1 && used == sz && !memcmp(addrs[0], "\x7f\x00\x00\x01", 4));
    close_svc(dns);

    // 3. ssl SetHostName + GetHostName keeps the original Nintendo FQDN for SNI & TLS SAN verification.
    Service *ssl_svc = service_lookup("ssl");
    uint32_t ssl_ver[4] = {0x20, 0, 0, 0};
    r = call_svc(ssl_svc, 0, ssl_ver, sizeof ssl_ver, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *ctx = r.objects[0];
    r = call_svc(ctx, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *conn = r.objects[0];
    r = call_svc(conn, 1, NULL, 0, nsd_out, strlen(nsd_out) + 1, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    char got_sni[128] = {0};
    r = call_svc(conn, 5, NULL, 0, NULL, 0, NULL, 0, got_sni, sizeof got_sni, NULL, 0);
    assert(r.result == 0 && !strcmp(got_sni, "v3-lp1.vp.n.srv.nintendo.net"));
    close_svc(conn);
    close_svc(ctx);
    close_svc(ssl_svc);

    nxe_clear_network();
    g_settings.net_enabled = false;
    printf("[test] nsd/sfdnsres/ssl hostname separation (Nextendo SNI preserved, DNS IP redirected) passed\n");
}

// ---- ntc (runtime/services/ntc.c): IStaticService cmd 0's object and the clock policy ----

static KEvent *ntc_event_of(IpcResp *r) {
    assert(r->ncopy == 1 && r->nmove == 0);
    KObject *o = handle_get(r->copy_handles[0]);
    assert(o && o->type == KOBJ_EVENT);
    return o;
}

static void test_ntc(void) {
    Service *ntc = service_lookup("ntc");
    uint32_t open_in[2] = {0, 0x1234};  // mode, nifm client id
    IpcResp r;

    // cmd 0 needs its 8 bytes; it answers one object and no raw data
    g_settings.net_enabled = true;
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "off", 1);
    r = call_svc(ntc, 0, open_in, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result != 0 && r.nobjects == 0);
    r = call_svc(ntc, 0, open_in, sizeof open_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1 && r.data_size == 0 && r.ncopy == 0);
    Service *task = r.objects[0];

    // the SDK's first call: GetFinishNotificationEvent -> one copy handle to an event, not yet signalled
    r = call_svc(task, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    KEvent *ev = ntc_event_of(&r);
    assert(!ev->signaled);
    r = call_svc(task, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetResult before StartTask
    assert(r.result != 0);
    r = call_svc(task, 5, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetServerTime before StartTask
    assert(r.result != 0 && r.data_size == 0);

    // networking on, profile off: the task finishes (event signalled) with an error; no time is given
    r = call_svc(task, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && ev->signaled);
    r = call_svc(task, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // IsProcessing: 1 byte
    assert(r.result == 0 && r.data_size == 1 && r.data[0] == 0);
    r = call_svc(task, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    uint32_t unavailable = r.result;
    assert(unavailable != 0);
    r = call_svc(task, 5, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == unavailable && r.data_size == 0);

    // npln-reference: success, the host UTC clock as the network clock (GetServerTime: one i64)
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "npln-reference", 1);
    int64_t before = (int64_t)time(NULL);
    r = call_svc(task, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int64_t after = (int64_t)time(NULL);
    assert(r.result == 0 && ev->signaled);
    r = call_svc(task, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    r = call_svc(task, 5, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int64_t st;
    memcpy(&st, r.data, 8);
    assert(r.result == 0 && r.data_size == 8 && st >= before && st <= after);
    r = call_svc(task, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // Cancel after the end: result kept
    assert(r.result == 0);
    r = call_svc(task, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    r = call_svc(task, 9, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // unknown command: an error
    assert(r.result != 0);
    close_svc(task);

    // Cancel before StartTask: finished (signalled), cancelled - a different error from "unavailable"
    r = call_svc(ntc, 0, open_in, sizeof open_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    task = r.objects[0];
    r = call_svc(task, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    ev = ntc_event_of(&r);
    r = call_svc(task, 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && ev->signaled);
    r = call_svc(task, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result != 0 && r.result != unavailable);
    close_svc(task);
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");

    // offline (the default), even with the profile set: an object, then a finished task with an error
    g_settings.net_enabled = false;
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "npln-reference", 1);
    r = call_svc(ntc, 0, open_in, sizeof open_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    task = r.objects[0];
    r = call_svc(task, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    ev = ntc_event_of(&r);
    call_svc(task, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    r = call_svc(task, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(ev->signaled && r.result == unavailable);
    close_svc(task);
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");

    // 100/101 Suspend/ResumeAutonomicTimeCorrection: no data either way
    r = call_svc(ntc, 100, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.data_size == 0);
    r = call_svc(ntc, 101, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.data_size == 0);
    r = call_svc(ntc, 7, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result != 0);
    close_svc(ntc);
    printf("[test] ntc network clock availability passed\n");
}

// ntc's log lines: the policy in words, no time value, client id, token or account data.
static void test_ntc_logs(void) {
    char logpath[] = "/tmp/pokev_ntc_log_XXXXXX";
    int lfd = mkstemp(logpath);
    assert(lfd >= 0);
    fflush(stderr);
    int saved = dup(2);
    dup2(lfd, 2);
    setenv("LARECOMP_NET_TRACE", "1", 1);
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "npln-reference", 1);
    g_settings.net_enabled = true;
    Service *ntc = service_lookup("ntc");
    uint32_t open_in[2] = {0, 0x5eed};
    IpcResp r = call_svc(ntc, 0, open_in, sizeof open_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    Service *task = r.objects[0];
    call_svc(task, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(task, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    close_svc(task);
    close_svc(ntc);
    g_settings.net_enabled = false;
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    unsetenv("LARECOMP_NET_TRACE");
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    char buf[8192] = {0}, now[32];
    FILE *f = fopen(logpath, "r");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    unlink(logpath);
    close(lfd);
    buf[n] = 0;
    snprintf(now, sizeof now, "%lld", (long long)time(NULL) / 1000);  // (any epoch-seconds value would start so)
    bool ok = strstr(buf, "host UTC clock stands in") && strstr(buf, "no Nintendo/Nextendo time synchronisation") &&
              !strstr(buf, now) && !strstr(buf, "5eed") && !strstr(buf, "24301") && !strstr(buf, "nx2.") &&
              !strstr(buf, "eyJ") && !strstr(buf, "pid");
    if (!ok) printf("[test] captured log:\n%s\n", buf);
    assert(ok);
    printf("[test] ntc logs carry no time, ids or account data passed\n");
}

#if defined(HAVE_OPENSSL) && !defined(_WIN32)
// ---- npln-reference: network-config's CA as gRPC's roots file (nextendo_grpc_roots.c). The game's getenv is routed
// through an override (stubs below stand in for dispatch.c / loader.c: the harness has no recompiled game), the file
// sits in a RomFS layer of its own. No certificate is made a built-in one; nothing here touches the network.
#include <sys/stat.h>
#include "services/nextendo_grpc_roots.h"
static HostFn g_ngr_hooked;
static uint64_t g_ngr_hook_addr;
static int g_ngr_orig_calls;
#define NGR_FAKE_GETENV 0x7008aaa000ull
void hle_override(uint64_t addr, HostFn fn, const char *name) { (void)name; g_ngr_hook_addr = addr, g_ngr_hooked = fn; }
uint64_t loader_find_symbol(const char *name) { return !strcmp(name, "getenv") ? NGR_FAKE_GETENV : 0; }
static void ngr_fake_getenv(Cpu *c) { g_ngr_orig_calls++; c->x[0] = 0x1234; }  // (the SDK's getenv, as seen here)
GuestFn dispatch_lookup(uint64_t addr) { return addr == NGR_FAKE_GETENV ? ngr_fake_getenv : NULL; }

static char *ngr_slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *b = calloc(1, 70000);
    *n = fread(b, 1, 69999, f);
    fclose(f);
    return b;
}

static void test_grpc_roots(void) {
    fflush(stderr);
    char logpath[] = "/tmp/pokev_ngr_log_XXXXXX";
    int lfd = mkstemp(logpath);
    assert(lfd >= 0);
    int saved = dup(2);
    dup2(lfd, 2);
    char root[] = "/tmp/pokev_ngr_XXXXXX";
    assert(mkdtemp(root));
    char layer[1100], file[1300], want_layer[1200];
    snprintf(want_layer, sizeof want_layer, "%s/%s", root, NGR_LAYER_ROOT);
    snprintf(file, sizeof file, "%s/%s", want_layer, NGR_REL_PATH);
    EVP_PKEY *k;
    X509 *ca = fixture_cert("Fixture gRPC Root", &k);
    BIO *mem = BIO_new(BIO_s_mem());
    PEM_write_bio_X509(mem, ca);
    char pem[8192] = {0};
    BIO_read(mem, pem, sizeof pem - 1);
    BIO_free(mem);
    struct stat sb;
    size_t n;
    char *got;

    // off: explicit off override, another profile, networking off, no CA - no file, no value, no override
    struct { const char *prof; bool net; bool ca; } off[] = {{"off", true, true}, {NULL, false, true},
                                                            {"mkwmp-envelope", true, true},
                                                            {"npln-reference", false, true}, {"npln-reference", true, false}};
    for (size_t i = 0; i < sizeof off / sizeof *off; i++) {
        if (off[i].prof) setenv("LARECOMP_NEXTENDO_EXPERIMENT", off[i].prof, 1); else unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
        g_settings.net_enabled = off[i].net;
        nxe_set_network("server.fixture.invalid", "nat.fixture.invalid", off[i].ca ? pem : NULL);
        g_ngr_hooked = NULL;
        assert(!ngr_active() && !ngr_prepare_layer(root, layer, sizeof layer) && stat(file, &sb) != 0);
        assert(!ngr_getenv_value(NGR_ENV_NAME));
        ngr_install_getenv_hook();
        assert(!g_ngr_hooked);
    }

    // on: the file holds exactly the PEM (gRPC adds the terminator), privately; the layer root is ours
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "npln-reference", 1);
    g_settings.net_enabled = true;
    nxe_set_network("server.fixture.invalid", "nat.fixture.invalid", pem);
    assert(ngr_prepare_layer(root, layer, sizeof layer) && !strcmp(layer, want_layer));
    got = ngr_slurp(file, &n);
    assert(got && n == strlen(pem) && !memcmp(got, pem, n) && !memchr(got, 0, n));
    free(got);
    assert(!stat(file, &sb) && (sb.st_mode & 0777) == 0600);
    // the guest path is the RomFS mount "data" + the file's place inside the layer (fs.c adds layers' new files)
    const char *v = ngr_getenv_value(NGR_ENV_NAME);
    assert(v && !strncmp(v, "data:/", 6) && !strcmp(v + 6, NGR_REL_PATH));
    char via[1300];
    snprintf(via, sizeof via, "%s/%s", layer, v + 6);
    assert(!stat(via, &sb) && S_ISREG(sb.st_mode));
    assert(!ngr_getenv_value("HOME") && !ngr_getenv_value("GRPC_DEFAULT_SSL_ROOTS_FILE_PATHX"));

    // the game's getenv: that one name answered here, anything else by the SDK's own function
    ngr_install_getenv_hook();
    assert(g_ngr_hooked && g_ngr_hook_addr == NGR_FAKE_GETENV);
    static Cpu cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.x[0] = (uint64_t)(uintptr_t)NGR_ENV_NAME;
    g_ngr_hooked(&cpu);
    assert(cpu.x[0] && !strcmp((const char *)(uintptr_t)cpu.x[0], NGR_GUEST_PATH) && g_ngr_orig_calls == 0);
    cpu.x[0] = (uint64_t)(uintptr_t)"GRPC_NOT_USE_SYSTEM_SSL_ROOTS";
    g_ngr_hooked(&cpu);
    assert(cpu.x[0] == 0x1234 && g_ngr_orig_calls == 1);

    // never written through a link: the file's place taken by a symlink -> refused, the target untouched
    char victim[1300];
    snprintf(victim, sizeof victim, "%s/victim.txt", root);
    FILE *vf = fopen(victim, "w");
    fputs("player data", vf);
    fclose(vf);
    unlink(file);
    assert(!symlink(victim, file));
    assert(!ngr_prepare_layer(root, layer, sizeof layer) && !ngr_getenv_value(NGR_ENV_NAME));
    got = ngr_slurp(victim, &n);
    assert(got && n == 11 && !memcmp(got, "player data", 11));
    free(got);
    assert(!lstat(file, &sb) && S_ISLNK(sb.st_mode));  // (not ours to remove)
    unlink(file);

    // back off: this run's file is removed, the value gone
    assert(ngr_prepare_layer(root, layer, sizeof layer) && !stat(file, &sb));
    g_settings.net_enabled = false;
    assert(!ngr_prepare_layer(root, layer, sizeof layer) && stat(file, &sb) != 0 && !ngr_getenv_value(NGR_ENV_NAME));
    assert(!stat(victim, &sb));  // (only our own file goes)

    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    char *log = ngr_slurp(logpath, &n);
    assert(log && strstr(log, "gRPC roots: network-config CA") && !strstr(log, "BEGIN CERTIFICATE"));
    char line[80];  // (not one line of the PEM's body)
    const char *body = strchr(pem, '\n') + 1;
    snprintf(line, sizeof line, "%.40s", body);
    assert(!strstr(log, line));
    free(log);
    unlink(logpath);
    unlink(victim);
    X509_free(ca);
    EVP_PKEY_free(k);
    nxe_set_network("", "", NULL);
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    printf("[test] nextendo gRPC roots file and getenv route passed\n");
}
#endif

#if defined(HAVE_OPENSSL) && !defined(_WIN32)
// ---- nextendo_auth's HTTPS reader: ends on HTTP framing, not on the TLS close. A local TLS server on a socket pair
// (ephemeral self-signed key, no network) sends each response and then closes with or without close_notify, or keeps
// the connection open. The token exchange's "TLS response read failed" (2026-12-03) was case 2.
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <signal.h>
#include <sys/socket.h>
int nextendo_auth_test_read_response(SSL *ssl, int *status, char **body, size_t *body_len, const char **failure);

enum { SRV_CLOSE_NOTIFY, SRV_EOF, SRV_HOLD };
typedef struct { int fd, how; const char *resp; EVP_PKEY *key; X509 *crt; } HttpSrv;
static void *http_srv(void *p) {
    HttpSrv *h = p;
    SSL_CTX *c = SSL_CTX_new(TLS_server_method());
    SSL_CTX_use_certificate(c, h->crt);
    SSL_CTX_use_PrivateKey(c, h->key);
    SSL *s = SSL_new(c);
    SSL_set_fd(s, h->fd);
    if (SSL_accept(s) == 1) {
        SSL_write(s, h->resp, (int)strlen(h->resp));
        if (h->how == SRV_CLOSE_NOTIFY) SSL_shutdown(s);
        if (h->how == SRV_HOLD) { char b[16]; SSL_read(s, b, sizeof b); }  // (until the client goes away)
    }
    shutdown(h->fd, SHUT_RDWR);
    close(h->fd);
    SSL_free(s);
    SSL_CTX_free(c);
    return NULL;
}
static int http_case(EVP_PKEY *key, X509 *crt, int how, const char *resp, int *status, char *body, size_t cap,
                     const char **failure) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval tv = {5, 0};  // (a reader that waited for the close would fail SRV_HOLD by timing out, not hang)
    setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    HttpSrv h = {sv[1], how, resp, key, crt};
    pthread_t t;
    pthread_create(&t, NULL, http_srv, &h);
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL *ssl = SSL_new(ctx);
    SSL_set_fd(ssl, sv[0]);
    assert(SSL_connect(ssl) == 1);
    char *b = NULL;
    size_t bl = 0;
    int ok = nextendo_auth_test_read_response(ssl, status, &b, &bl, failure);
    body[0] = 0;
    if (b) {
        assert(bl < cap);
        memcpy(body, b, bl + 1);
        free(b);
    }
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    close(sv[0]);
    pthread_join(t, NULL);
    return ok;
}
static void test_https_reader_framing(void) {
    signal(SIGPIPE, SIG_IGN);
    EVP_PKEY *key = EVP_EC_gen("P-256");
    X509 *crt = X509_new();
    ASN1_INTEGER_set(X509_get_serialNumber(crt), 1);
    X509_gmtime_adj(X509_getm_notBefore(crt), 0);
    X509_gmtime_adj(X509_getm_notAfter(crt), 3600);
    X509_set_pubkey(crt, key);
    X509_NAME_add_entry_by_txt(X509_get_subject_name(crt), "CN", MBSTRING_ASC, (const unsigned char *)"local", -1, -1, 0);
    X509_set_issuer_name(crt, X509_get_subject_name(crt));
    X509_sign(crt, key, EVP_sha256());
    int st;
    char body[256];
    const char *f;
    static const char cl[] = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 11\r\n\r\n{\"ok\":true}";
    static const char ch[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\n{\"ok\"\r\n6;x=y\r\n:true}\r\n0\r\nX-T: 1\r\n\r\n";
    // complete Content-Length body: with close_notify, without it (the sign-in failure), and with the connection held
    // open (the reader stops at the length, it does not wait for the close)
    for (int how = SRV_CLOSE_NOTIFY; how <= SRV_HOLD; how++) {
        assert(http_case(key, crt, how, cl, &st, body, sizeof body, &f) == 1 && st == 200 && !strcmp(body, "{\"ok\":true}"));
        assert(http_case(key, crt, how, ch, &st, body, sizeof body, &f) == 1 && !strcmp(body, "{\"ok\":true}"));
    }
    // no framing: only a clean TLS close ends it
    static const char nf[] = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{}";
    assert(http_case(key, crt, SRV_CLOSE_NOTIFY, nf, &st, body, sizeof body, &f) == 1 && !strcmp(body, "{}"));
    assert(http_case(key, crt, SRV_EOF, nf, &st, body, sizeof body, &f) == 0 && strstr(f, "close_notify"));
    // truncated: a short Content-Length body, a missing last chunk - failures whatever the close
    static const char shortcl[] = "HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\n{\"ok\":true}";
    static const char shortch[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\n{\"ok\"\r\n";
    for (int how = SRV_CLOSE_NOTIFY; how <= SRV_EOF; how++) {
        assert(http_case(key, crt, how, shortcl, &st, body, sizeof body, &f) == 0 && strstr(f, "truncated"));
        assert(http_case(key, crt, how, shortch, &st, body, sizeof body, &f) == 0 && strstr(f, "truncated"));
        assert(http_case(key, crt, how, "HTTP/1.1 200 OK\r\nContent-Le", &st, body, sizeof body, &f) == 0 &&
               strstr(f, "headers were incomplete"));
        assert(http_case(key, crt, how, "", &st, body, sizeof body, &f) == 0 && strstr(f, "before any"));
    }
    // malformed or ambiguous framing
    assert(!http_case(key, crt, SRV_EOF, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\n{}", &st, body, sizeof body, &f) && strstr(f, "Duplicate"));
    assert(!http_case(key, crt, SRV_EOF, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nTransfer-Encoding: chunked\r\n\r\n{}", &st, body, sizeof body, &f) && strstr(f, "Ambiguous"));
    assert(!http_case(key, crt, SRV_EOF, "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n{}", &st, body, sizeof body, &f) && strstr(f, "Unsupported"));
    assert(!http_case(key, crt, SRV_EOF, "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n{}", &st, body, sizeof body, &f) && strstr(f, "longer"));
    assert(!http_case(key, crt, SRV_EOF, "HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n{}", &st, body, sizeof body, &f) && strstr(f, "Invalid"));
    assert(!http_case(key, crt, SRV_EOF, "HTTP/1.1 200 OK\r\nContent-Length: 99999999999\r\n\r\n{}", &st, body, sizeof body, &f) && strstr(f, "size limit"));
    assert(!http_case(key, crt, SRV_EOF, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n", &st, body, sizeof body, &f) && strstr(f, "Malformed"));
    assert(!http_case(key, crt, SRV_EOF, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\nextra", &st, body, sizeof body, &f) && strstr(f, "Malformed"));
    assert(!http_case(key, crt, SRV_EOF, "HTTX 200\r\n\r\n", &st, body, sizeof body, &f) && strstr(f, "status line"));
    // a non-200 answer with framing is still delivered (the caller decides), e.g. the token endpoint's 400
    assert(http_case(key, crt, SRV_EOF, "HTTP/1.1 400 Bad Request\r\nContent-Length: 2\r\n\r\n{}", &st, body, sizeof body, &f) && st == 400);
    X509_free(crt);
    EVP_PKEY_free(key);
    printf("[test] nextendo HTTPS reader framing (close_notify, EOF, truncation) passed\n");
}

// ---- nextendo_auth TLS trust verification & sanitized diagnostics (Issue #105):
// 1) valid CA-signed leaf -> accepted; 2) self-signed -> rejected; 3) unknown CA -> rejected;
// 4) hostname mismatch -> rejected; 5) empty/missing trust store -> explicit failure;
// 6) stderr diagnostics include connect_rc/ssl_err/verify_result/openssl_reason/ca_loaded and strip query secrets.
int nextendo_auth_test_tls_connect(int fd, const char *host, const char *path, int use_system_roots,
                                   const char *ca_file, int *ca_loaded_out, const char **failure);

static void tls_add_ext(X509 *cert, X509 *issuer, int nid, const char *val) {
    X509V3_CTX vctx;
    X509V3_set_ctx_nodb(&vctx);
    X509V3_set_ctx(&vctx, issuer, cert, NULL, NULL, 0);
    X509_EXTENSION *ex = X509V3_EXT_conf_nid(NULL, &vctx, nid, (char *)val);
    assert(ex != NULL);
    assert(X509_add_ext(cert, ex, -1) == 1);
    X509_EXTENSION_free(ex);
}

static X509 *tls_make_ca(EVP_PKEY *key, const char *cn, long serial) {
    X509 *x = X509_new();
    assert(x != NULL);
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), serial);
    X509_gmtime_adj(X509_getm_notBefore(x), -60);
    X509_gmtime_adj(X509_getm_notAfter(x), 3600);
    X509_set_pubkey(x, key);
    X509_NAME *subj = (X509_NAME *)X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC, (const unsigned char *)cn, -1, -1, 0);
    X509_set_issuer_name(x, subj);
    tls_add_ext(x, x, NID_basic_constraints, "critical,CA:TRUE");
    tls_add_ext(x, x, NID_key_usage, "critical,keyCertSign,cRLSign");
    assert(X509_sign(x, key, EVP_sha256()) > 0);
    return x;
}

static X509 *tls_make_leaf(EVP_PKEY *leaf_key, X509 *ca_cert, EVP_PKEY *ca_key,
                           const char *cn, const char *san, long serial) {
    X509 *x = X509_new();
    assert(x != NULL);
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), serial);
    X509_gmtime_adj(X509_getm_notBefore(x), -60);
    X509_gmtime_adj(X509_getm_notAfter(x), 3600);
    X509_set_pubkey(x, leaf_key);
    X509_NAME *subj = (X509_NAME *)X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC, (const unsigned char *)cn, -1, -1, 0);
    X509_set_issuer_name(x, ca_cert ? X509_get_subject_name(ca_cert) : subj);
    tls_add_ext(x, ca_cert ? ca_cert : x, NID_basic_constraints, "critical,CA:FALSE");
    tls_add_ext(x, ca_cert ? ca_cert : x, NID_subject_alt_name, san);
    assert(X509_sign(x, ca_key ? ca_key : leaf_key, EVP_sha256()) > 0);
    return x;
}

typedef struct { int fd; EVP_PKEY *key; X509 *crt; } TlsAcceptSrv;
static void *tls_accept_srv(void *p) {
    TlsAcceptSrv *s = p;
    SSL_CTX *c = SSL_CTX_new(TLS_server_method());
    assert(c != NULL);
    assert(SSL_CTX_use_certificate(c, s->crt) == 1);
    assert(SSL_CTX_use_PrivateKey(c, s->key) == 1);
    SSL *ssl = SSL_new(c);
    SSL_set_fd(ssl, s->fd);
    if (SSL_accept(ssl) == 1) {
        char buf[16];
        SSL_read(ssl, buf, sizeof buf);
        SSL_shutdown(ssl);
    }
    shutdown(s->fd, SHUT_RDWR);
    close(s->fd);
    SSL_free(ssl);
    SSL_CTX_free(c);
    return NULL;
}

static int run_auth_tls_case(EVP_PKEY *srv_key, X509 *srv_crt, const char *host, const char *path,
                             int use_system_roots, const char *ca_file, int *ca_loaded, const char **failure) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval tv = {5, 0};
    setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    TlsAcceptSrv arg = {sv[1], srv_key, srv_crt};
    pthread_t th;
    assert(pthread_create(&th, NULL, tls_accept_srv, &arg) == 0);
    int ok = nextendo_auth_test_tls_connect(sv[0], host, path, use_system_roots, ca_file, ca_loaded, failure);
    shutdown(sv[0], SHUT_RDWR);
    close(sv[0]);
    pthread_join(th, NULL);
    return ok;
}

static void test_nextendo_auth_tls_trust_and_logs(void) {
    EVP_PKEY *ca_key = EVP_EC_gen("P-256");
    EVP_PKEY *other_ca_key = EVP_EC_gen("P-256");
    EVP_PKEY *leaf_key = EVP_EC_gen("P-256");
    assert(ca_key && other_ca_key && leaf_key);

    X509 *trusted_ca = tls_make_ca(ca_key, "PokeV Test Trusted CA", 10);
    X509 *unknown_ca = tls_make_ca(other_ca_key, "PokeV Test Unknown CA", 11);
    X509 *valid_leaf = tls_make_leaf(leaf_key, trusted_ca, ca_key, "nextendo.network", "DNS:nextendo.network", 100);
    X509 *wrong_host_leaf = tls_make_leaf(leaf_key, trusted_ca, ca_key, "wrong.example", "DNS:wrong.example", 101);
    X509 *unknown_ca_leaf = tls_make_leaf(leaf_key, unknown_ca, other_ca_key, "nextendo.network", "DNS:nextendo.network", 102);
    X509 *self_signed_leaf = tls_make_leaf(leaf_key, NULL, NULL, "nextendo.network", "DNS:nextendo.network", 103);

    char ca_path[] = "/tmp/pokev_auth_ca_XXXXXX";
    int cafd = mkstemp(ca_path);
    assert(cafd >= 0);
    FILE *caf = fdopen(cafd, "wb");
    assert(caf && PEM_write_X509(caf, trusted_ca) == 1);
    fclose(caf);

    char log_path[] = "/tmp/pokev_auth_tls_log_XXXXXX";
    int logfd = mkstemp(log_path);
    assert(logfd >= 0);
    fflush(stderr);
    int saved_err = dup(STDERR_FILENO);
    assert(saved_err >= 0 && dup2(logfd, STDERR_FILENO) >= 0);
    close(logfd);

    const char *secret_path = "/oauth/token?code=SECRET_CODE_123&access_token=SECRET_TOK_456&code_verifier=SECRET_VER_789";
    const char *failure = NULL;
    int ca_loaded = -1;

    // 1. Valid CA-signed certificate -> handshake succeeds
    assert(run_auth_tls_case(leaf_key, valid_leaf, "nextendo.network", "/oauth/token", 0, ca_path, &ca_loaded, &failure) == 1);
    assert(ca_loaded == 1 && failure == NULL);

    // 1b. Duplicate CA entries in bundle -> handled cleanly without error
    char dup_ca_path[] = "/tmp/pokev_auth_dup_ca_XXXXXX";
    int dupfd = mkstemp(dup_ca_path);
    assert(dupfd >= 0);
    FILE *dupf = fdopen(dupfd, "wb");
    assert(dupf && PEM_write_X509(dupf, trusted_ca) == 1 && PEM_write_X509(dupf, trusted_ca) == 1);
    fclose(dupf);
    assert(run_auth_tls_case(leaf_key, valid_leaf, "nextendo.network", "/oauth/token", 0, dup_ca_path, &ca_loaded, &failure) == 1);
    assert(ca_loaded == 1 && failure == NULL);
    unlink(dup_ca_path);

    // 2. Self-signed certificate -> rejected
    assert(run_auth_tls_case(leaf_key, self_signed_leaf, "nextendo.network", secret_path, 0, ca_path, &ca_loaded, &failure) == 0);
    assert(failure && strstr(failure, "TLS handshake or certificate verification failed"));

    // 3. Unknown CA -> rejected
    assert(run_auth_tls_case(leaf_key, unknown_ca_leaf, "nextendo.network", secret_path, 0, ca_path, &ca_loaded, &failure) == 0);
    assert(failure && strstr(failure, "TLS handshake or certificate verification failed"));

    // 4. Hostname mismatch -> rejected
    assert(run_auth_tls_case(leaf_key, wrong_host_leaf, "nextendo.network", secret_path, 0, ca_path, &ca_loaded, &failure) == 0);
    assert(failure && strstr(failure, "TLS handshake or certificate verification failed"));

    // 5. Empty or missing trust store -> explicit failure
    assert(run_auth_tls_case(leaf_key, valid_leaf, "nextendo.network", secret_path, 0, NULL, &ca_loaded, &failure) == 0);
    assert(ca_loaded == 0 && failure && strstr(failure, "No usable system CA certificate bundle was found"));
    assert(run_auth_tls_case(leaf_key, valid_leaf, "nextendo.network", secret_path, 0, "/tmp/pokev_nonexistent_ca_bundle.pem", &ca_loaded, &failure) == 0);
    assert(ca_loaded == 0 && failure && strstr(failure, "No usable system CA certificate bundle was found"));

    fflush(stderr);
    assert(dup2(saved_err, STDERR_FILENO) >= 0);
    close(saved_err);

    // 6. Verify diagnostic content and ensure zero secret leakage
    FILE *lf = fopen(log_path, "rb");
    assert(lf != NULL);
    fseek(lf, 0, SEEK_END);
    long sz = ftell(lf);
    fseek(lf, 0, SEEK_SET);
    assert(sz > 0);
    char *log = calloc(1, (size_t)sz + 1);
    assert(log && fread(log, 1, (size_t)sz, lf) == (size_t)sz);
    fclose(lf);

    assert(strstr(log, "[nextendo] HTTPS /oauth/token: TLS handshake failed") != NULL);
    assert(strstr(log, "connect_rc=") != NULL);
    assert(strstr(log, "ssl_err=") != NULL);
    assert(strstr(log, "verify_result=") != NULL);
    assert(strstr(log, "openssl_reason=") != NULL);
    assert(strstr(log, "ca_loaded=") != NULL);
    assert(strstr(log, "TLS trust store unavailable (ca_loaded=0)") != NULL);
    assert(strstr(log, "SECRET_CODE_123") == NULL);
    assert(strstr(log, "SECRET_TOK_456") == NULL);
    assert(strstr(log, "SECRET_VER_789") == NULL);
    assert(strstr(log, "code=") == NULL);
    assert(strstr(log, "access_token=") == NULL);
    assert(strstr(log, "code_verifier=") == NULL);

    free(log);
    unlink(log_path);
    unlink(ca_path);
    X509_free(trusted_ca);
    X509_free(unknown_ca);
    X509_free(valid_leaf);
    X509_free(wrong_host_leaf);
    X509_free(unknown_ca_leaf);
    X509_free(self_signed_leaf);
    EVP_PKEY_free(ca_key);
    EVP_PKEY_free(other_ca_key);
    EVP_PKEY_free(leaf_key);
    printf("[test] nextendo auth TLS trust verification and sanitized diagnostics passed\n");
}
#endif


// ---- a read with no room on a blocking TCP socket (Horizon: 0 bytes at once; Linux would wait for data or the
// peer's end - Scarlet/Violet's gRPC ClientKeyExchange held ~10 s). Recv, RecvFrom, RecvMMsg; queued bytes stay for
// the next read; the end of stream is still seen; a nonblocking socket keeps EAGAIN; UDP is as before.
static uint64_t zr_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static void zr_alarm(int sig) { (void)sig; static const char m[] = "[test] FAILED: a zero-room read blocked\n"; write(1, m, sizeof m - 1); _exit(1); }
static void test_zero_room_reads(void) {
    g_settings.net_enabled = true;
    signal(SIGALRM, zr_alarm);
    alarm(10);  // (before the fix the first read below waits until the peer closes: never here)
    Service *bsd = service_lookup("bsd:u");
    IpcResp r;
    uint8_t buf[256];
    RmMsg mm[2];
    uint32_t tcp_in[3] = {BSD_AF_INET, BSD_SOCK_STREAM, BSD_IPPROTO_TCP}, udp_in[3] = {BSD_AF_INET, BSD_SOCK_DGRAM, BSD_IPPROTO_UDP};
    BsdSockAddrIn lo = {.sin_len = sizeof lo, .sin_family = BSD_AF_INET, .sin_addr = htonl(0x7F000001u)}, bound = {0}, peer = {0};
    int32_t srv = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 13, &srv, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);
    call_svc(bsd, 16, &srv, 4, NULL, 0, NULL, 0, &bound, sizeof bound, NULL, 0);
    uint32_t li[2] = {(uint32_t)srv, 2};
    call_svc(bsd, 18, li, sizeof li, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t cli = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 14, &cli, 4, &bound, sizeof bound, NULL, 0, NULL, 0, NULL, 0).data == 0);
    int32_t acc = *(int32_t *)call_svc(bsd, 12, &srv, 4, NULL, 0, NULL, 0, &peer, sizeof peer, NULL, 0).data;
    assert(acc >= 3);
    uint32_t rin[8] = {(uint32_t)acc, 1, 0, 0, 0, 0, 0, 0}, rv[2] = {(uint32_t)acc, 0};
    uint64_t cap0[1] = {0}, cap16[1] = {16};

    // nothing there, blocking socket, flags 0: each of the three answers 0 bytes at once
    uint64_t t0 = zr_ms();
    size_t n = rm_request(buf, 1, 0, 1, cap0);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(bsd_ret(&r) == 1 && bsd_err(&r) == 0 && mm[0].msg_len == 0 && mm[0].iov_len[0] == 0);
    r = call_svc(bsd, 8, rv, sizeof rv, NULL, 0, NULL, 0, buf, 0, NULL, 0);
    assert(bsd_ret(&r) == 0 && bsd_err(&r) == 0);
    BsdSockAddrIn from = {0};
    r = call_svc(bsd, 9, rv, sizeof rv, NULL, 0, NULL, 0, buf, 0, &from, sizeof from);
    assert(bsd_ret(&r) == 0 && bsd_err(&r) == 0);
    uint64_t dt = zr_ms() - t0;
    assert(dt < 100);

    // queued bytes: a zero-room read (any of the three) consumes nothing; the next read with room gets them all
    uint32_t sin[2] = {(uint32_t)cli, 0};
    assert(*(int32_t *)call_svc(bsd, 10, sin, sizeof sin, "hello", 5, NULL, 0, NULL, 0, NULL, 0).data == 5);
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
    n = rm_request(buf, 1, 0, 1, cap0);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(bsd_ret(&r) == 1 && mm[0].msg_len == 0);
    r = call_svc(bsd, 8, rv, sizeof rv, NULL, 0, NULL, 0, buf, 0, NULL, 0);
    assert(bsd_ret(&r) == 0);
    r = call_svc(bsd, 9, rv, sizeof rv, NULL, 0, NULL, 0, buf, 0, &from, sizeof from);
    assert(bsd_ret(&r) == 0);
    n = rm_request(buf, 1, 0, 1, cap16);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(bsd_ret(&r) == 1 && mm[0].msg_len == 5 && !memcmp(mm[0].data[0], "hello", 5));

    // a nonblocking socket keeps its EAGAIN for a zero-room read with nothing there (unchanged)
    int32_t fnb[3] = {acc, BSD_F_SETFL, BSD_O_NONBLOCK}, fbl[3] = {acc, BSD_F_SETFL, 0};
    r = call_svc(bsd, 20, fnb, sizeof fnb, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(bsd_ret(&r) == 0);
    n = rm_request(buf, 1, 0, 1, cap0);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    r = call_svc(bsd, 20, fbl, sizeof fbl, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(bsd_ret(&r) == 0);
    // ... and so does MSG_DONTWAIT on a blocking one
    uint32_t rdw[8] = {(uint32_t)acc, 1, BSD_MSG_DONTWAIT, 0, 0, 0, 0, 0};
    n = rm_request(buf, 1, 0, 1, cap0);
    r = call_svc(bsd, 29, rdw, sizeof rdw, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);

    // the end of stream is still seen: zero-room read 0 bytes, then a read with room - 0 bytes, the end
    call_svc(bsd, 26, &cli, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    nanosleep(&ts, NULL);
    n = rm_request(buf, 1, 0, 1, cap0);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(bsd_ret(&r) == 1);
    n = rm_request(buf, 1, 0, 1, cap16);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(bsd_ret(&r) == 1 && mm[0].msg_len == 0);
    r = call_svc(bsd, 8, rv, sizeof rv, NULL, 0, NULL, 0, buf, 16, NULL, 0);
    assert(bsd_ret(&r) == 0 && bsd_err(&r) == 0);
    call_svc(bsd, 26, &acc, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &srv, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);

    // UDP, unchanged: zero room + MSG_DONTWAIT with nothing there is EAGAIN (not 0); a waiting datagram is taken by
    // a zero-room read as the host does (0 bytes, the datagram gone: the next MSG_DONTWAIT read finds nothing)
    int32_t ua = *(int32_t *)call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    int32_t ub = *(int32_t *)call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 13, &ua, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);
    BsdSockAddrIn abound = {0};
    call_svc(bsd, 16, &ua, 4, NULL, 0, NULL, 0, &abound, sizeof abound, NULL, 0);
    uint32_t uw[8] = {(uint32_t)ua, 1, BSD_MSG_DONTWAIT, 0, 0, 0, 0, 0}, ur[8] = {(uint32_t)ua, 1, 0, 0, 0, 0, 0, 0};
    n = rm_request(buf, 1, 0, 1, cap0);
    r = call_svc(bsd, 29, uw, sizeof uw, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    uint32_t sto[2] = {(uint32_t)ub, 0};
    assert(*(int32_t *)call_svc(bsd, 11, sto, sizeof sto, "dgram", 5, &abound, sizeof abound, NULL, 0, NULL, 0).data == 5);
    nanosleep(&ts, NULL);
    n = rm_request(buf, 1, 0, 1, cap0);
    r = call_svc(bsd, 29, ur, sizeof ur, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(bsd_ret(&r) == 1);
    n = rm_request(buf, 1, 0, 1, cap16);
    r = call_svc(bsd, 29, uw, sizeof uw, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    call_svc(bsd, 26, &ua, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &ub, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    alarm(0);
    close_svc(bsd);
    g_settings.net_enabled = false;
    printf("[test] zero-room reads on blocking TCP answer at once (%llu ms; queued bytes kept, end of stream, EAGAIN, UDP unchanged) passed\n",
           (unsigned long long)dt);
}


// ---- socket Fcntl with nn::socket's flags (O_NONBLOCK 0x800, O_RDWR 2: Scarlet/Violet's gRPC sets 0x802 / 0x2 and
// does F_GETFL, | or & ~0x800, F_SETFL). The host socket follows; pending data survives every switch; FreeBSD's 4 is
// still read but never answered; UDP the same; EventFds untouched (test_bsd_eventfd).
static int32_t fc(Service *bsd, int32_t fd, int32_t cmd, int32_t arg) {
    int32_t in[3] = {fd, cmd, arg};
    IpcResp r = call_svc(bsd, 20, in, sizeof in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    return bsd_ret(&r);
}
static bool host_nb(int32_t fd) { return (fcntl(net_bsd_get_host_socket(fd), F_GETFL, 0) & O_NONBLOCK) != 0; }
static void test_fcntl_nn_flags(void) {
    g_settings.net_enabled = true;
    Service *bsd = service_lookup("bsd:u");
    IpcResp r;
    uint8_t buf[256];
    RmMsg mm[2];
    uint32_t tcp_in[3] = {BSD_AF_INET, BSD_SOCK_STREAM, BSD_IPPROTO_TCP}, udp_in[3] = {BSD_AF_INET, BSD_SOCK_DGRAM, BSD_IPPROTO_UDP};
    BsdSockAddrIn lo = {.sin_len = sizeof lo, .sin_family = BSD_AF_INET, .sin_addr = htonl(0x7F000001u)}, bound = {0}, peer = {0};
    int32_t srv = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 13, &srv, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);
    call_svc(bsd, 16, &srv, 4, NULL, 0, NULL, 0, &bound, sizeof bound, NULL, 0);
    uint32_t li[2] = {(uint32_t)srv, 2};
    call_svc(bsd, 18, li, sizeof li, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t cli = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 14, &cli, 4, &bound, sizeof bound, NULL, 0, NULL, 0, NULL, 0).data == 0);
    int32_t acc = *(int32_t *)call_svc(bsd, 12, &srv, 4, NULL, 0, NULL, 0, &peer, sizeof peer, NULL, 0).data;
    uint32_t rin[8] = {(uint32_t)acc, 1, 0, 0, 0, 0, 0, 0};
    uint64_t cap16[1] = {16};
    size_t n;

    // a new socket: blocking, O_RDWR
    assert(fc(bsd, acc, BSD_F_GETFL, 0) == 0x2 && !host_nb(acc));
    // the game's helper: F_SETFL 0x802 -> nonblocking (guest and host); a read with nothing there: EAGAIN
    assert(fc(bsd, acc, BSD_F_SETFL, 0x802) == 0 && fc(bsd, acc, BSD_F_GETFL, 0) == 0x802 && host_nb(acc));
    n = rm_request(buf, 1, 0, 1, cap16);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    // data waiting across the switches is not consumed: 0x2 -> blocking, then the read gets it all
    uint32_t sin[2] = {(uint32_t)cli, 0};
    assert(*(int32_t *)call_svc(bsd, 10, sin, sizeof sin, "abc", 3, NULL, 0, NULL, 0, NULL, 0).data == 3);
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
    assert(fc(bsd, acc, BSD_F_SETFL, 0x2) == 0 && fc(bsd, acc, BSD_F_GETFL, 0) == 0x2 && !host_nb(acc));
    n = rm_request(buf, 1, 0, 1, cap16);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(bsd_ret(&r) == 1 && mm[0].msg_len == 3 && !memcmp(mm[0].data[0], "abc", 3));
    // gRPC's read-modify-write: F_GETFL | 0x800, then F_GETFL & ~0x800
    assert(fc(bsd, acc, BSD_F_SETFL, fc(bsd, acc, BSD_F_GETFL, 0) | 0x800) == 0 && host_nb(acc));
    assert(fc(bsd, acc, BSD_F_SETFL, fc(bsd, acc, BSD_F_GETFL, 0) & ~0x800) == 0 && !host_nb(acc));
    assert(fc(bsd, acc, BSD_F_GETFL, 0) == 0x2);
    // FreeBSD's 4 is still read (and answered in nn::socket's numbers, so clearing 0x800 then clears it)
    assert(fc(bsd, acc, BSD_F_SETFL, BSD_O_NONBLOCK) == 0 && host_nb(acc) && fc(bsd, acc, BSD_F_GETFL, 0) == 0x802);
    assert(fc(bsd, acc, BSD_F_SETFL, fc(bsd, acc, BSD_F_GETFL, 0) & ~0x800) == 0 && !host_nb(acc));
    call_svc(bsd, 26, &cli, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &acc, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &srv, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);

    // UDP: the same flags; a waiting datagram survives the switch back and is read whole
    int32_t ua = *(int32_t *)call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    int32_t ub = *(int32_t *)call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 13, &ua, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);
    BsdSockAddrIn abound = {0};
    call_svc(bsd, 16, &ua, 4, NULL, 0, NULL, 0, &abound, sizeof abound, NULL, 0);
    uint32_t ur[8] = {(uint32_t)ua, 1, 0, 0, 0, 0, 0, 0};
    assert(fc(bsd, ua, BSD_F_SETFL, 0x802) == 0 && host_nb(ua));
    n = rm_request(buf, 1, 0, 1, cap16);
    r = call_svc(bsd, 29, ur, sizeof ur, NULL, 0, NULL, 0, buf, n, NULL, 0);
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == BSD_EAGAIN);
    uint32_t sto[2] = {(uint32_t)ub, 0};
    assert(*(int32_t *)call_svc(bsd, 11, sto, sizeof sto, "dgram", 5, &abound, sizeof abound, NULL, 0, NULL, 0).data == 5);
    nanosleep(&ts, NULL);
    assert(fc(bsd, ua, BSD_F_SETFL, 0x2) == 0 && !host_nb(ua));
    n = rm_request(buf, 1, 0, 1, cap16);
    r = call_svc(bsd, 29, ur, sizeof ur, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(bsd_ret(&r) == 1 && mm[0].msg_len == 5 && !memcmp(mm[0].data[0], "dgram", 5));
    call_svc(bsd, 26, &ua, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &ub, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    close_svc(bsd);
    g_settings.net_enabled = false;
    printf("[test] socket Fcntl with nn::socket flags (0x802 / 0x2, read-modify-write, 4 still read, UDP) passed\n");
}


// ---- a nonblocking connect as Scarlet/Violet's gRPC does it: F_SETFL 0x802, Connect -> -1 with errno 115 (the game
// compares the raw number: 0x70000c6848 checks 11 and 115 after nnsocketConnect - nn::socket's errnos are Linux's, and
// the SDK stores bsd:u's errno as it is), Poll for POLLOUT, GetSockOpt(SOL_SOCKET 0xffff, SO_ERROR 0x1007) -> 0, then
// data both ways; a read with nothing there gives 11 (EAGAIN). The literal numbers are the point: not BSD_E*.
static void test_nonblocking_connect(void) {
    g_settings.net_enabled = true;
    Service *bsd = service_lookup("bsd:u");
    IpcResp r;
    uint8_t buf[256];
    RmMsg mm[2];
    uint32_t tcp_in[3] = {BSD_AF_INET, BSD_SOCK_STREAM, BSD_IPPROTO_TCP};
    BsdSockAddrIn lo = {.sin_len = sizeof lo, .sin_family = BSD_AF_INET, .sin_addr = htonl(0x7F000001u)}, bound = {0}, peer = {0};
    int32_t srv = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(*(int32_t *)call_svc(bsd, 13, &srv, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);
    call_svc(bsd, 16, &srv, 4, NULL, 0, NULL, 0, &bound, sizeof bound, NULL, 0);
    uint32_t li[2] = {(uint32_t)srv, 2};
    call_svc(bsd, 18, li, sizeof li, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t cli = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(fc(bsd, cli, BSD_F_SETFL, 0x802) == 0);
    // loopback may connect at once; only an in-progress answer must carry 115
    r = call_svc(bsd, 14, &cli, 4, &bound, sizeof bound, NULL, 0, NULL, 0, NULL, 0);
    int32_t cret = bsd_ret(&r), cerr = bsd_err(&r);
    if (cret != 0) {
        if (cerr != 115) printf("[test] FAILED: nonblocking connect answered errno %d, the game waits only on 115 (EINPROGRESS)\n", cerr);
        assert(cret == -1 && cerr == 115);
        int16_t rev = 0;
        r = bsd_poll1(bsd, cli, 0x4, 2000, &rev);
        assert(bsd_ret(&r) == 1 && (rev & 0x4));
    }
    int32_t so_err = -1, gin[3] = {cli, 0xffff, 0x1007};
    r = call_svc(bsd, 17, gin, sizeof gin, NULL, 0, NULL, 0, &so_err, sizeof so_err, NULL, 0);
    assert(bsd_ret(&r) == 0 && so_err == 0);
    int32_t acc = *(int32_t *)call_svc(bsd, 12, &srv, 4, NULL, 0, NULL, 0, &peer, sizeof peer, NULL, 0).data;
    assert(acc >= 0);
    // nothing there yet on the nonblocking client: -1, errno 11
    uint32_t rin[8] = {(uint32_t)cli, 1, 0, 0, 0, 0, 0, 0};
    uint64_t cap16[1] = {16};
    size_t n = rm_request(buf, 1, 0, 1, cap16);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    if (bsd_err(&r) != 11) printf("[test] FAILED: a nonblocking read with nothing there answered errno %d, not 11 (EAGAIN)\n", bsd_err(&r));
    assert(bsd_ret(&r) == -1 && bsd_err(&r) == 11);
    // data both ways
    uint32_t sa[2] = {(uint32_t)acc, 0}, sc[2] = {(uint32_t)cli, 0};
    assert(*(int32_t *)call_svc(bsd, 10, sa, sizeof sa, "srv", 3, NULL, 0, NULL, 0, NULL, 0).data == 3);
    assert(*(int32_t *)call_svc(bsd, 10, sc, sizeof sc, "cli", 3, NULL, 0, NULL, 0, NULL, 0).data == 3);
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
    n = rm_request(buf, 1, 0, 1, cap16);
    r = call_svc(bsd, 29, rin, sizeof rin, NULL, 0, NULL, 0, buf, n, NULL, 0);
    rm_parse(buf, n, 1, mm);
    assert(bsd_ret(&r) == 1 && mm[0].msg_len == 3 && !memcmp(mm[0].data[0], "srv", 3));
    char got[8] = {0};
    uint32_t ra[2] = {(uint32_t)acc, 0};
    r = call_svc(bsd, 8, ra, sizeof ra, NULL, 0, NULL, 0, got, sizeof got, NULL, 0);
    assert(bsd_ret(&r) == 3 && !memcmp(got, "cli", 3));
    // a refused nonblocking connect reports itself through SO_ERROR as 111 (ECONNREFUSED), the game's numbering
    int32_t c2 = *(int32_t *)call_svc(bsd, 2, tcp_in, sizeof tcp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0).data;
    assert(fc(bsd, c2, BSD_F_SETFL, 0x802) == 0);
    call_svc(bsd, 26, &srv, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // (nobody listens on that port any more)
    r = call_svc(bsd, 14, &c2, 4, &bound, sizeof bound, NULL, 0, NULL, 0, NULL, 0);
    if (bsd_ret(&r) != 0) {
        int32_t e = bsd_err(&r);
        if (e == 115) {
            int16_t rev = 0;
            bsd_poll1(bsd, c2, 0x4, 2000, &rev);
            so_err = -1, gin[0] = c2;
            r = call_svc(bsd, 17, gin, sizeof gin, NULL, 0, NULL, 0, &so_err, sizeof so_err, NULL, 0);
            e = so_err;
        }
        assert(e == 111);
    }
    call_svc(bsd, 26, &c2, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &cli, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &acc, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    close_svc(bsd);
    g_settings.net_enabled = false;
    printf("[test] nonblocking connect (errno 115, poll, SO_ERROR 0, data both ways, EAGAIN 11, refused 111) passed\n");
}

// bcat: RequestSyncDeliveryCache must hand back an IDeliveryCacheProgressService that reaches Done (status 9), as
// the game's job (main 0x7002adac84) polls DeliveryCacheProgress::Update -> GetImpl (cmd 1, 0x200 bytes) until it
// does. The old stub answered 10100 with an event and no object: the job never ended (the "communicating" freeze).
static void test_bcat_sync_ends(void) {
    Service *bcat = service_lookup("bcat:u");
    assert(bcat);
    IpcResp r = call_svc(bcat, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // CreateBcatService
    assert(r.result == 0 && r.nobjects == 1);
    Service *gen = r.objects[0];
    for (uint32_t cmd = 10100; cmd <= 10101; cmd++) {
        char dir[0x20] = "dir";
        r = call_svc(gen, cmd, cmd == 10101 ? dir : NULL, cmd == 10101 ? sizeof dir : 0, NULL, 0, NULL, 0, NULL, 0,
                     NULL, 0);
        if (r.result != 0 || r.nobjects != 1) {
            printf("[test] FAILED: bcat cmd %u returned %u object(s), result 0x%x (needs a progress object)\n", cmd,
                   r.nobjects, r.result);
            exit(1);
        }
        Service *prog = r.objects[0];
        r = call_svc(prog, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);  // GetEvent
        assert(r.result == 0 && r.ncopy == 1);
        KObject *ev = handle_get(r.copy_handles[0]);
        assert(ev && ev->signaled);
        uint8_t impl[0x200];
        uint32_t status = 0, result = 0;
        int polls = 0;
        while (status != 9 && polls < 100) {  // DeliveryCacheProgress::Update, as the job calls it
            memset(impl, 0xcc, sizeof impl);
            r = call_svc(prog, 1, NULL, 0, NULL, 0, NULL, 0, impl, sizeof impl, NULL, 0);
            assert(r.result == 0);
            memcpy(&status, impl, 4);
            memcpy(&result, impl + 4, 4);
            polls++;
        }
        if (status != 9) { printf("[test] FAILED: bcat progress never reached Done (status %u)\n", status); exit(1); }
        assert(result != 0);          // ended, not delivered: never a pretended success without a valid cache
        assert(impl[8] == 0 && impl[0x1ff] == 0);  // the rest cleared (no current file/directory, no sizes)
        close_svc(prog);
        printf("[test] bcat cmd %u: progress Done after %d poll(s), result 0x%x\n", cmd, polls, result);
    }
    close_svc(gen);
    close_svc(bcat);
}

// am: the error applet's (0xe) argument, as nn::err::ShowError(Result) builds it (0x14 bytes: 0x100 at +0, the Result at
// +8), is logged as numbers only with LARECOMP_NET_TRACE - which error the game shows - and nothing else of it.
// ---- the error applet's argument through the real IPC path: requests built as the game's SDK sends them, run by
// ipc_handle_request, so PushInData's IStorage reaches am.c the way it does in game (a domain object id, or a moved
// session). The argument is laid out as the Violet 4.0.0 SDK's nn::err::ShowError builds it: header 0x100; a Result at
// +0x10 (ShowError(Result), 0x7008182920), or an ErrorCode at +8 with a 1 at +6 (ShowError(ErrorCode), 0x70081829b0).
int ipc_handle_request(Cpu *c, uint32_t handle);
static uint32_t g_hmsg[0x40] __attribute__((aligned(16)));
// one CMIF request (type 4; 5 = control) on handle h; domain_obj 0 = not a domain request. Returns the result; *out
// gets the first moved handle (or, for a domain request, the first returned object id).
static uint32_t hipc(uint32_t h, uint32_t type, uint32_t domain_obj, uint32_t cmd, const void *data, uint32_t dsz,
                     uint32_t move_h, uint32_t in_obj, uint32_t *out) {
    memset(g_hmsg, 0, sizeof g_hmsg);
    uint32_t *w = g_hmsg, *q = w + 2;
    if (move_h) *q++ = 1u << 5, *q++ = move_h;
    uint8_t *p = (uint8_t *)(((uintptr_t)q + 15) & ~(uintptr_t)15);
    uint8_t *sfci = p;
    if (domain_obj) {
        p[0] = 1, p[1] = in_obj ? 1 : 0, *(uint16_t *)(p + 2) = (uint16_t)(16 + dsz), *(uint32_t *)(p + 4) = domain_obj;
        sfci = p + 16;
    }
    memcpy(sfci, "SFCI", 4), *(uint32_t *)(sfci + 8) = cmd;
    if (dsz) memcpy(sfci + 16, data, dsz);
    if (domain_obj && in_obj) *(uint32_t *)(sfci + 16 + dsz) = in_obj;
    uint32_t raw_words = (uint32_t)((sfci + 16 + dsz + 4 - (uint8_t *)q) / 4) + 4;
    w[0] = type, w[1] = raw_words | (move_h ? 0x80000000u : 0);
    Cpu c = {0};
    c.tpidrro = (uint64_t)(uintptr_t)g_hmsg;
    assert(ipc_handle_request(&c, h) == 0);
    q = w + 2;
    uint32_t first_move = 0;
    if (w[1] & 0x80000000u) {
        uint32_t hd = *q++, ncopy = (hd >> 1) & 0xf, nmove = (hd >> 5) & 0xf;
        q += ncopy;
        if (nmove) first_move = q[0];
        q += nmove;
    }
    uint32_t *o = (uint32_t *)(((uintptr_t)q + 15) & ~(uintptr_t)15);
    if (domain_obj) {
        uint32_t nobj = o[0], raw = w[1] & 0x3ff;
        o += 4;
        if (out) *out = nobj ? o[4 + (raw - 12 - nobj)] : 0;
    } else if (out) {
        *out = first_move;
    }
    return o[2];
}
static Service *hsvc(uint32_t h) { KObject *k = handle_get(h); assert(k && k->type == KOBJ_SESSION); return ((KSession *)k)->svc; }
static void fill_storage(Service *storage, const uint8_t *arg, size_t n) {  // through IStorageAccessor::Write
    IpcResp r = call_svc(storage, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int64_t off = 0;
    call_svc(r.objects[0], 10, &off, sizeof off, arg, n, NULL, 0, NULL, 0, NULL, 0);
    close_svc(r.objects[0]);
}
static int g_saved_stderr, g_log_fd;
static char g_logpath[64];
static void capture_begin(void) {
    strcpy(g_logpath, "/tmp/pokev_errapplet_log_XXXXXX");
    g_log_fd = mkstemp(g_logpath);
    fflush(stderr);
    g_saved_stderr = dup(2);
    dup2(g_log_fd, 2);
}
static void capture_end(char *log, size_t cap) {
    fflush(stderr);
    dup2(g_saved_stderr, 2);
    close(g_saved_stderr);
    memset(log, 0, cap);
    lseek(g_log_fd, 0, SEEK_SET);
    ssize_t n = read(g_log_fd, log, cap - 1);
    (void)n;
    close(g_log_fd);
    unlink(g_logpath);
}
static void test_error_applet_code_log(void) {
    uint32_t sm = ipc_connect_named_port("sm:"), oe = 0, proxy = 0, creator = 0;
    assert(sm && hipc(sm, 4, 0, 1, "appletOE", 8, 0, 0, &oe) == 0 && oe);
    assert(hipc(oe, 4, 0, 0, NULL, 0, 0, 0, &proxy) == 0 && proxy);
    assert(hipc(proxy, 4, 0, 11, NULL, 0, 0, 0, &creator) == 0 && creator);  // ILibraryAppletCreator
    uint32_t app_args[2] = {0xe, 0};
    int64_t sz = 0x14;
    char log[4096];
    setenv("LARECOMP_NET_TRACE", "1", 1);

    // (1) moved sessions: an ErrorCode (category 2124, number 1), with a Result-slot marker that must not be logged
    uint32_t acc = 0, sto = 0;
    assert(hipc(creator, 4, 0, 0, app_args, sizeof app_args, 0, 0, &acc) == 0 && acc);
    assert(hipc(creator, 4, 0, 10, &sz, sizeof sz, 0, 0, &sto) == 0 && sto);
    uint8_t arg[0x14] = {0};
    uint32_t hdr = 0x100, cat = 2124, num = 1, marker = 0xdeadbeef;
    memcpy(arg, &hdr, 4), arg[6] = 1, memcpy(arg + 8, &cat, 4), memcpy(arg + 12, &num, 4), memcpy(arg + 0x10, &marker, 4);
    fill_storage(hsvc(sto), arg, sizeof arg);
    capture_begin();
    uint32_t rc = hipc(acc, 4, 0, 100, NULL, 0, sto, 0, NULL);  // PushInData(moved IStorage session)
    capture_end(log, sizeof log);
    if (rc || !strstr(log, "[am] error applet arg: header 0x100, ErrorCode 2124-0001") || strstr(log, "deadbeef")) {
        printf("[test] FAILED: error applet ErrorCode via moved session: rc 0x%x, %s\n", rc, log);
        exit(1);
    }

    // (2) a domain (the applet proxies' usual form): a Result 0x27a at +0x10, an ErrorCode-slot marker not logged
    assert(hipc(creator, 5, 0, 0, NULL, 0, 0, 0, NULL) == 0);  // ConvertCurrentObjectToDomain: object 1
    uint32_t acc_id = 0, sto_id = 0;
    assert(hipc(creator, 4, 1, 0, app_args, sizeof app_args, 0, 0, &acc_id) == 0 && acc_id);
    assert(hipc(creator, 4, 1, 10, &sz, sizeof sz, 0, 0, &sto_id) == 0 && sto_id && sto_id != acc_id);
    memset(arg, 0, sizeof arg);
    uint32_t res = 0x27a;
    memcpy(arg, &hdr, 4), memcpy(arg + 8, &marker, 4), memcpy(arg + 0x10, &res, 4);
    fill_storage(((KSession *)handle_get(creator))->domain->objs[sto_id], arg, sizeof arg);
    capture_begin();
    rc = hipc(creator, 4, acc_id, 100, NULL, 0, 0, sto_id, NULL);  // PushInData(domain IStorage)
    capture_end(log, sizeof log);
    if (rc || !strstr(log, "[am] error applet arg: header 0x100, Result 0x27a (2122-0001)") || strstr(log, "deadbeef")) {
        unsetenv("LARECOMP_NET_TRACE");
        printf("[test] FAILED: error applet Result via domain: rc 0x%x, %s\n", rc, log);
        exit(1);
    }

    // (3) ApplicationErrorArg (0x1014 bytes, header 0x102 at +0, u32 code at +8; dialog/fullscreen strings never logged)
    int64_t app_sz = 0x1014;
    uint32_t app_sto_id = 0;
    assert(hipc(creator, 4, 1, 10, &app_sz, sizeof app_sz, 0, 0, &app_sto_id) == 0 && app_sto_id);
    uint8_t *app_arg = calloc(1, 0x1014);
    assert(app_arg != NULL);
    uint16_t hdr16 = 0x102;
    uint32_t app_code = 26180513u;
    memcpy(app_arg, &hdr16, 2);
    memcpy(app_arg + 8, &app_code, 4);
    memcpy(app_arg + 0x14, "SECRET_DIALOG_TEXT", 19);
    memcpy(app_arg + 0x814, "SECRET_FULLSCREEN_TEXT", 23);
    fill_storage(((KSession *)handle_get(creator))->domain->objs[app_sto_id], app_arg, 0x1014);
    free(app_arg);
    capture_begin();
    rc = hipc(creator, 4, acc_id, 100, NULL, 0, 0, app_sto_id, NULL);
    capture_end(log, sizeof log);
    unsetenv("LARECOMP_NET_TRACE");
    if (rc || !strstr(log, "[am] error applet arg: header 0x102, ApplicationErrorCode 26180513 (0x18f7ba1)") ||
        strstr(log, "SECRET_DIALOG_TEXT") || strstr(log, "SECRET_FULLSCREEN_TEXT")) {
        printf("[test] FAILED: error applet ApplicationErrorArg: rc 0x%x, %s\n", rc, log);
        exit(1);
    }
    printf("[test] error applet argument (ErrorCode, Result, ApplicationErrorArg) logged as codes only\n");
}

static void test_web_applet_terminated(void) {
    uint32_t sm = ipc_connect_named_port("sm:"), oe = 0, proxy = 0, creator = 0;
    assert(sm && hipc(sm, 4, 0, 1, "appletOE", 8, 0, 0, &oe) == 0 && oe);
    assert(hipc(oe, 4, 0, 0, NULL, 0, 0, 0, &proxy) == 0 && proxy);
    assert(hipc(proxy, 4, 0, 11, NULL, 0, 0, 0, &creator) == 0 && creator);
    assert(hipc(creator, 5, 0, 0, NULL, 0, 0, 0, NULL) == 0);  // domain mode (object 1), matching Violet 4.0.0

    // (1) Web Applet (0x13): full ShowWebPage sequence -> GetResult returns am::ResultLibraryAppletTerminated (0x2c80)
    // and never logs PushInData storage contents (URL/query canary must stay out of logs even with LARECOMP_NET_TRACE).
    uint32_t web_args[2] = {0x13, 0};
    uint32_t acc_id = 0, common_sto = 0, web_sto = 0;
    int64_t common_sz = 0x20, web_sz = 0x2000;
    assert(hipc(creator, 4, 1, 0, web_args, sizeof web_args, 0, 0, &acc_id) == 0 && acc_id);
    assert(hipc(creator, 4, 1, 10, &common_sz, sizeof common_sz, 0, 0, &common_sto) == 0 && common_sto);
    assert(hipc(creator, 4, 1, 10, &web_sz, sizeof web_sz, 0, 0, &web_sto) == 0 && web_sto);

    uint8_t common_arg[0x20] = {0};
    uint32_t ver = 0x80000;
    memcpy(common_arg, &ver, 4);
    fill_storage(((KSession *)handle_get(creator))->domain->objs[common_sto], common_arg, sizeof common_arg);

    uint8_t web_arg[0x2000] = {0};
    const char *canary = "https://example.invalid/?token=secret-canary-must-not-log";
    memcpy(web_arg + 0x10, canary, strlen(canary));
    fill_storage(((KSession *)handle_get(creator))->domain->objs[web_sto], web_arg, sizeof web_arg);

    // GetAppletStateChangedEvent (cmd 0) returns a signaled event handle
    Service *web_acc = ((KSession *)handle_get(creator))->domain->objs[acc_id];
    IpcResp ev_resp = call_svc(web_acc, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(ev_resp.result == 0 && ev_resp.ncopy == 1 && ev_resp.copy_handles[0] != 0);

    char log[4096];
    setenv("LARECOMP_NET_TRACE", "1", 1);
    capture_begin();
    assert(hipc(creator, 4, acc_id, 100, NULL, 0, 0, common_sto, NULL) == 0);   // PushInData(CommonArguments)
    assert(hipc(creator, 4, acc_id, 100, NULL, 0, 0, web_sto, NULL) == 0);      // PushInData(ShowWebPageArg)
    assert(hipc(creator, 4, acc_id, 10, NULL, 0, 0, 0, NULL) == 0);             // Start
    uint32_t web_res = hipc(creator, 4, acc_id, 30, NULL, 0, 0, 0, NULL);       // GetResult
    uint32_t web_pop = hipc(creator, 4, acc_id, 101, NULL, 0, 0, 0, NULL);      // PopOutData
    capture_end(log, sizeof log);
    unsetenv("LARECOMP_NET_TRACE");

    if (web_res != MAKE_RESULT(128, 22) || web_res != 0x2c80u) {
        printf("[test] FAILED: web applet (0x13) GetResult expected 0x2c80, got 0x%x\n", web_res);
        exit(1);
    }
    if (web_pop != MAKE_RESULT(128, 2)) {
        printf("[test] FAILED: web applet (0x13) PopOutData expected AM_NO_DATA (0x480), got 0x%x\n", web_pop);
        exit(1);
    }
    if (!strstr(log, "[am] web applet (0x13) GetResult -> 0x2c80 (terminated/canceled)") ||
        strstr(log, "secret-canary-must-not-log") || strstr(log, "example.invalid")) {
        printf("[test] FAILED: web applet trace log unexpected or leaked payload: %s\n", log);
        exit(1);
    }

    // (2) Regression: ErrorViewer (0xe) and non-Web applets (e.g. 0x11) keep returning 0 from GetResult
    const uint32_t other_ids[] = {0xe, 0x11};
    for (size_t i = 0; i < sizeof other_ids / sizeof *other_ids; i++) {
        uint32_t args[2] = {other_ids[i], 0};
        uint32_t other_acc = 0;
        assert(hipc(creator, 4, 1, 0, args, sizeof args, 0, 0, &other_acc) == 0 && other_acc);
        assert(hipc(creator, 4, other_acc, 10, NULL, 0, 0, 0, NULL) == 0);  // Start
        uint32_t res = hipc(creator, 4, other_acc, 30, NULL, 0, 0, 0, NULL);
        uint32_t pop = hipc(creator, 4, other_acc, 101, NULL, 0, 0, 0, NULL);
        if (res != 0 || pop != MAKE_RESULT(128, 2)) {
            printf("[test] FAILED: applet 0x%x regression: GetResult=0x%x PopOutData=0x%x\n", other_ids[i], res, pop);
            exit(1);
        }
    }
    printf("[test] web applet (0x13) GetResult -> 0x2c80 (terminated/canceled); ErrorViewer (0xe) and 0x11 keep 0\n");
}

// ---- nifm IGeneralService cmd 15 (GetCurrentIpConfigInfo):
// 22-byte CMIF raw layout verified in Violet 4.0.0 sdk (f_700835fb14 / f_7008362090):
//   IpAddressSetting (13 B @ 0): u8 is_automatic + in_addr ip + in_addr mask + in_addr gateway
//   DnsSetting       ( 9 B @ 13): u8 is_automatic + in_addr dns1 + in_addr dns2
typedef struct {
    uint8_t ip_is_automatic;
    uint32_t ip;
    uint32_t mask;
    uint32_t gateway;
    uint8_t dns_is_automatic;
    uint32_t dns1;
    uint32_t dns2;
} TestNifmIpConfigInfo;

typedef struct {
    const char *name;
    uint32_t flags;
    uint32_t ip;
    uint32_t mask;
} TestNifmIfAddr;

typedef bool (*TestNifmProviderFn)(TestNifmIpConfigInfo *out);
extern void nifm_set_ip_config_provider_for_test(TestNifmProviderFn fn);
extern bool nifm_ip_config_is_valid(const TestNifmIpConfigInfo *cfg);
extern bool nifm_parse_proc_route_text(const char *text, char *out_iface, size_t iface_sz, uint32_t *out_gw);
extern bool nifm_select_iface_ipv4(const TestNifmIfAddr *addrs, size_t naddrs, const char *route_iface,
                                   uint32_t gateway, uint32_t *out_ip, uint32_t *out_mask);
extern int nifm_parse_resolv_text(const char *text, uint32_t *out_dns1, uint32_t *out_dns2);

static TestNifmIpConfigInfo g_test_nifm_cfg;
static bool g_test_nifm_ok = false;
static int g_test_nifm_calls = 0;

static bool test_nifm_provider(TestNifmIpConfigInfo *out) {
    g_test_nifm_calls++;
    if (!g_test_nifm_ok) return false;
    *out = g_test_nifm_cfg;
    return true;
}

static uint32_t test_ipv4(const char *s) {
    struct in_addr a;
    assert(inet_pton(AF_INET, s, &a) == 1);
    return a.s_addr;
}

static void test_nifm_get_current_ip_config_info(void) {
    const uint32_t NIFM_ERR_NO_INTERNET = MAKE_RESULT(110, 280);
    bool saved_net = g_settings.net_enabled;
    Service *nifm = service_lookup("nifm:u");
    assert(nifm);
    IpcResp r = call_svc(nifm, 5, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *gen = r.objects[0];

    // 1. Offline default (net_enabled=0): returns NIFM_ERR_NO_INTERNET without invoking host query.
    g_settings.net_enabled = false;
    g_test_nifm_calls = 0;
    g_test_nifm_ok = true;
    g_test_nifm_cfg = (TestNifmIpConfigInfo){
        .ip_is_automatic = 1,
        .ip = test_ipv4("192.168.50.42"),
        .mask = test_ipv4("255.255.255.0"),
        .gateway = test_ipv4("192.168.50.1"),
        .dns_is_automatic = 1,
        .dns1 = test_ipv4("192.168.50.1"),
        .dns2 = test_ipv4("9.9.9.9"),
    };
    nifm_set_ip_config_provider_for_test(test_nifm_provider);
    r = call_svc(gen, 15, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == NIFM_ERR_NO_INTERNET && r.data_size == 0 && g_test_nifm_calls == 0);

    // 2. Valid configuration online: exact 22-byte IPC payload layout and byte order.
    g_settings.net_enabled = true;
    r = call_svc(gen, 15, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.data_size == 22 && g_test_nifm_calls == 1);
    assert(r.data[0] == 1);
    uint32_t out_ip = 0, out_mask = 0, out_gw = 0, out_dns1 = 0, out_dns2 = 0;
    memcpy(&out_ip, r.data + 1, 4);
    memcpy(&out_mask, r.data + 5, 4);
    memcpy(&out_gw, r.data + 9, 4);
    assert(r.data[13] == 1);
    memcpy(&out_dns1, r.data + 14, 4);
    memcpy(&out_dns2, r.data + 18, 4);
    assert(out_ip == test_ipv4("192.168.50.42"));
    assert(out_mask == test_ipv4("255.255.255.0"));
    assert(out_gw == test_ipv4("192.168.50.1"));
    assert(out_dns1 == test_ipv4("192.168.50.1"));
    assert(out_dns2 == test_ipv4("9.9.9.9"));
    // Verify exact raw network-order bytes at offset 1..4 (192, 168, 50, 42)
    assert(r.data[1] == 192 && r.data[2] == 168 && r.data[3] == 50 && r.data[4] == 42);

    // 2b. Full HIPC/CMIF SFCO round-trip matching Violet 4.0.0 sdk f_700835fb14 (SFCO + 0x10..0x25).
    uint32_t sm_h = ipc_connect_named_port("sm:");
    uint32_t nifm_h = 0, gen_h = 0;
    const char nifm_name[8] = "nifm:u";
    assert(sm_h != 0 && hipc(sm_h, 4, 0, 1, nifm_name, 8, 0, 0, &nifm_h) == 0 && nifm_h != 0);
    assert(hipc(nifm_h, 4, 0, 5, NULL, 0, 0, 0, &gen_h) == 0 && gen_h != 0);
    assert(hipc(gen_h, 4, 0, 15, NULL, 0, 0, 0, NULL) == 0);
    uint32_t *sfco = (uint32_t *)(((uintptr_t)(g_hmsg + 2) + 15) & ~(uintptr_t)15);
    assert(memcmp(sfco, "SFCO", 4) == 0 && sfco[2] == 0);
    const uint8_t *raw = (const uint8_t *)(sfco + 4);
    assert(raw[0] == 1 && raw[1] == 192 && raw[2] == 168 && raw[3] == 50 && raw[4] == 42);
    assert(raw[5] == 255 && raw[6] == 255 && raw[7] == 255 && raw[8] == 0);
    assert(raw[9] == 192 && raw[10] == 168 && raw[11] == 50 && raw[12] == 1);
    assert(raw[13] == 1 && raw[14] == 192 && raw[15] == 168 && raw[16] == 50 && raw[17] == 1);
    assert(raw[18] == 9 && raw[19] == 9 && raw[20] == 9 && raw[21] == 9);

    // 2c. Single-DNS host (dns2 == 0) is valid.
    g_test_nifm_cfg.dns2 = 0;
    r = call_svc(gen, 15, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.data_size == 22);
    memcpy(&out_dns2, r.data + 18, 4);
    assert(out_dns2 == 0);

    // 3. Absence of suitable IPv4 interface (provider returns false): returns NIFM_ERR_NO_INTERNET, never 0+zeros.
    g_test_nifm_ok = false;
    r = call_svc(gen, 15, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == NIFM_ERR_NO_INTERNET && r.data_size == 0);

    // 4. Query returns invalid or partially zeroed config: every case rejected with NIFM_ERR_NO_INTERNET.
    g_test_nifm_ok = true;
    const TestNifmIpConfigInfo bad_cfgs[] = {
        {1, 0,                         test_ipv4("255.255.255.0"), test_ipv4("192.168.50.1"), 1, test_ipv4("192.168.50.1"), 0},
        {1, test_ipv4("127.0.0.1"),    test_ipv4("255.0.0.0"),     test_ipv4("192.168.50.1"), 1, test_ipv4("192.168.50.1"), 0},
        {1, test_ipv4("169.254.10.5"), test_ipv4("255.255.0.0"),   test_ipv4("192.168.50.1"), 1, test_ipv4("192.168.50.1"), 0},
        {1, test_ipv4("224.0.0.1"),    test_ipv4("255.255.255.0"), test_ipv4("192.168.50.1"), 1, test_ipv4("192.168.50.1"), 0},
        {1, test_ipv4("192.168.50.42"), 0,                         test_ipv4("192.168.50.1"), 1, test_ipv4("192.168.50.1"), 0},
        {1, test_ipv4("192.168.50.42"), test_ipv4("255.0.255.0"),  test_ipv4("192.168.50.1"), 1, test_ipv4("192.168.50.1"), 0},
        {1, test_ipv4("192.168.50.42"), test_ipv4("255.255.255.0"), 0,                        1, test_ipv4("192.168.50.1"), 0},
        {1, test_ipv4("192.168.50.42"), test_ipv4("255.255.255.0"), test_ipv4("127.0.0.1"),   1, test_ipv4("192.168.50.1"), 0},
        {1, test_ipv4("192.168.50.42"), test_ipv4("255.255.255.0"), test_ipv4("192.168.50.1"), 1, 0,                        0},
        {1, test_ipv4("192.168.50.42"), test_ipv4("255.255.255.0"), test_ipv4("192.168.50.1"), 1, test_ipv4("127.0.0.53"),  0},
        {1, test_ipv4("192.168.50.42"), test_ipv4("255.255.255.0"), test_ipv4("192.168.50.1"), 1, test_ipv4("192.168.50.1"), test_ipv4("127.0.0.53")},
    };
    for (size_t i = 0; i < sizeof bad_cfgs / sizeof *bad_cfgs; i++) {
        g_test_nifm_cfg = bad_cfgs[i];
        assert(!nifm_ip_config_is_valid(&g_test_nifm_cfg));
        r = call_svc(gen, 15, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == NIFM_ERR_NO_INTERNET && r.data_size == 0);
    }

    // 5. Pure parser & multi-interface / multi-address selection unit tests (Linux formats, arbitrary names).
    const char *route_multi =
        "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n"
        "docker0\t000011AC\t00000000\t0001\t0\t0\t0\t0000FFFF\t0\t0\t0\n"
        "wlp3s0\t00000000\t0101A8C0\t0003\t0\t0\t600\t00000000\t0\t0\t0\n"
        "enp8s0\t00000000\t0132A8C0\t0003\t0\t0\t100\t00000000\t0\t0\t0\n"
        "enp8s0\t0032A8C0\t00000000\t0001\t0\t0\t100\t00FFFFFF\t0\t0\t0\n";
    char iface[64] = {0};
    uint32_t gw = 0;
    assert(nifm_parse_proc_route_text(route_multi, iface, sizeof iface, &gw));
    assert(strcmp(iface, "enp8s0") == 0 && gw == test_ipv4("192.168.50.1"));

    // Route table with no default route -> must fail cleanly.
    const char *route_none =
        "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n"
        "lo\t0000007F\t00000000\t0001\t0\t0\t0\t000000FF\t0\t0\t0\n"
        "enp8s0\t0032A8C0\t00000000\t0001\t0\t0\t100\t00FFFFFF\t0\t0\t0\n";
    assert(!nifm_parse_proc_route_text(route_none, iface, sizeof iface, &gw));

    // Multi-interface + multi-IPv4 selection: picks the address matching gateway's subnet on routed iface.
#ifndef _WIN32
    const uint32_t UP_RUN = IFF_UP | IFF_RUNNING;
    const uint32_t LOOP = IFF_UP | IFF_RUNNING | IFF_LOOPBACK;
#else
    const uint32_t UP_RUN = 0x1u | 0x40u;
    const uint32_t LOOP = 0x1u | 0x40u | 0x8u;
#endif
    const TestNifmIfAddr if_list[] = {
        {"lo",      LOOP,   test_ipv4("127.0.0.1"),     test_ipv4("255.0.0.0")},
        {"docker0", UP_RUN, test_ipv4("172.17.0.1"),    test_ipv4("255.255.0.0")},
        {"enp8s0",  UP_RUN, test_ipv4("169.254.1.2"),   test_ipv4("255.255.0.0")},
        {"enp8s0",  UP_RUN, test_ipv4("10.99.0.5"),     test_ipv4("255.255.255.0")},
        {"enp8s0",  UP_RUN, test_ipv4("192.168.50.42"), test_ipv4("255.255.255.0")},
        {"wlp3s0",  UP_RUN, test_ipv4("192.168.1.20"),  test_ipv4("255.255.255.0")},
    };
    uint32_t sel_ip = 0, sel_mask = 0;
    assert(nifm_select_iface_ipv4(if_list, sizeof if_list / sizeof *if_list, "enp8s0", gw, &sel_ip, &sel_mask));
    assert(sel_ip == test_ipv4("192.168.50.42") && sel_mask == test_ipv4("255.255.255.0"));
    // If routed interface has no usable IPv4, must NOT fall back to docker0/wlp3s0/lo.
    assert(!nifm_select_iface_ipv4(if_list, sizeof if_list / sizeof *if_list, "enp99s0", gw, &sel_ip, &sel_mask));

    // resolv.conf parser: skips systemd stub 127.0.0.53, comments, IPv6, and duplicates.
    const char *resolv_stub = "# systemd stub\nnameserver 127.0.0.53\nnameserver ::1\n";
    uint32_t d1 = 0, d2 = 0;
    assert(nifm_parse_resolv_text(resolv_stub, &d1, &d2) == 0 && d1 == 0 && d2 == 0);
    const char *resolv_real =
        "; upstream\n"
        "nameserver 127.0.0.53\n"
        "nameserver 192.168.50.1 # router\n"
        "nameserver 192.168.50.1\n"
        "nameserver 2001:4860:4860::8888\n"
        "nameserver 1.1.1.1\n";
    assert(nifm_parse_resolv_text(resolv_real, &d1, &d2) == 2);
    assert(d1 == test_ipv4("192.168.50.1") && d2 == test_ipv4("1.1.1.1"));

    // 6. Real host query smoke check (no mock): must either return a valid 22-byte non-loopback config or fail cleanly.
    nifm_set_ip_config_provider_for_test(NULL);
    r = call_svc(gen, 15, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    if (r.result == 0) {
        assert(r.data_size == 22);
        TestNifmIpConfigInfo live = {0};
        live.ip_is_automatic = r.data[0];
        memcpy(&live.ip, r.data + 1, 4);
        memcpy(&live.mask, r.data + 5, 4);
        memcpy(&live.gateway, r.data + 9, 4);
        live.dns_is_automatic = r.data[13];
        memcpy(&live.dns1, r.data + 14, 4);
        memcpy(&live.dns2, r.data + 18, 4);
        assert(nifm_ip_config_is_valid(&live));
    } else {
        assert(r.result == NIFM_ERR_NO_INTERNET && r.data_size == 0);
    }

    // 7. Regression check: all other IGeneralService commands continue behaving as before.
    r = call_svc(gen, 1, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(uint32_t *)r.data == 1);
    uint8_t prof[0x17c];
    memset(prof, 0xAA, sizeof prof);
    r = call_svc(gen, 5, NULL, 0, NULL, 0, NULL, 0, prof, sizeof prof, NULL, 0);
    assert(r.result == 0 && prof[0] == 0 && prof[sizeof(prof) - 1] == 0);
    r = call_svc(gen, 18, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.data_size == 4 && *(uint32_t *)r.data == htonl(0x7F000001u));
    r = call_svc(gen, 21, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.data[0] == 2 && r.data[2] == 2);
    r = call_svc(gen, 26, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.data[0] == 1);
    r = call_svc(gen, 28, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.data[0] == 1);
    r = call_svc(gen, 34, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.data[0] == 1);

    g_settings.net_enabled = saved_net;
    close_svc(gen);
    close_svc(nifm);
    printf("[test] nifm GetCurrentIpConfigInfo (cmd 15) layout, selection, failure modes, and regressions passed\n");
}

static void hipc_close_session(uint32_t h) {
    memset(g_hmsg, 0, sizeof g_hmsg);
    g_hmsg[0] = 2;  // CMIF Close
    Cpu c = {0};
    c.tpidrro = (uint64_t)(uintptr_t)g_hmsg;
    assert(ipc_handle_request(&c, h) == 0);
}

static void hipc_close_domain_obj(uint32_t h, uint32_t obj_id) {
    memset(g_hmsg, 0, sizeof g_hmsg);
    uint32_t *w = g_hmsg, *q = w + 2;
    uint8_t *p = (uint8_t *)(((uintptr_t)q + 15) & ~(uintptr_t)15);
    p[0] = 2;  // Domain CloseObject
    *(uint32_t *)(p + 4) = obj_id;
    w[0] = 4;
    w[1] = 8;
    Cpu c = {0};
    c.tpidrro = (uint64_t)(uintptr_t)g_hmsg;
    assert(ipc_handle_request(&c, h) == 0);
}

static void test_ldn_u_service(void) {
    enum {
        LDN_RES_DISABLED = 0x2CCBu,
        LDN_RES_BAD_STATE = 0x40CBu,
    };

    // 1. sm::GetService("ldn:u") + cmd 0 factory in a NORMAL session via real CMIF IPC.
    uint32_t sm_h = ipc_connect_named_port("sm:");
    assert(sm_h != 0);
    char ldn_name[8] = "ldn:u\0\0";
    uint32_t ldn_h = 0;
    assert(hipc(sm_h, 4, 0, 1, ldn_name, 8, 0, 0, &ldn_h) == 0 && ldn_h != 0);
    assert(strcmp(hsvc(ldn_h)->name, "ldn:u") == 0);

    uint32_t user_h = 0;
    assert(hipc(ldn_h, 4, 0, 0, NULL, 0, 0, 0, &user_h) == 0 && user_h != 0);
    Service *user_svc = hsvc(user_h);
    assert(strcmp(user_svc->name, "IUserLocalCommunicationService") == 0);
    assert(user_svc->state != NULL && user_svc->on_close != NULL);
    assert(user_svc->refs == 1);

    // 2. GetState before Initialize -> 0 (None).
    IpcResp r = call_svc(user_svc, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.data_size == 4 && *(uint32_t *)r.data == 0);

    // 3. Initialize (cmd 400) -> state 1 (Initialized), Finalize (cmd 401) -> state 0 (None).
    r = call_svc(user_svc, 400, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    r = call_svc(user_svc, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(uint32_t *)r.data == 1);
    r = call_svc(user_svc, 401, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    r = call_svc(user_svc, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(uint32_t *)r.data == 0);

    // 4. Initialize2 (cmd 402, version=1) -> state 1 (Initialized).
    uint32_t ver = 1;
    r = call_svc(user_svc, 402, &ver, sizeof ver, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    r = call_svc(user_svc, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(uint32_t *)r.data == 1);

    // 5. AttachStateChangeEvent (cmd 100): repeated calls return independent handles with no extra leaked handles.
    uint32_t before_h = g_next_handle;
    r = call_svc(user_svc, 100, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.ncopy == 1 && r.copy_handles[0] != 0);
    uint32_t ev_h1 = r.copy_handles[0];
    assert(g_next_handle == before_h + 1);  // exactly 1 handle allocated (no leaked writable handle)

    r = call_svc(user_svc, 100, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.ncopy == 1 && r.copy_handles[0] != 0);
    uint32_t ev_h2 = r.copy_handles[0];
    assert(ev_h2 != ev_h1);
    assert(g_next_handle == before_h + 2);

    KObject *ev_obj = handle_get(ev_h1);
    assert(ev_obj != NULL && ev_obj->type == KOBJ_EVENT && !ev_obj->signaled);
    assert(handle_get(ev_h2) == ev_obj);
    int refs_with_two = ev_obj->refs;
    assert(refs_with_two >= 3);  // pinned ref (1) + ev_h1 + ev_h2

    // 6. Closing ev_h1 must NOT invalidate ev_h2.
    test_close_handle(ev_h1);
    assert(handle_get(ev_h1) == NULL);
    assert(handle_get(ev_h2) == ev_obj);
    assert(ev_obj->refs == refs_with_two - 1);

    // 7. Unsupported wireless commands return exact 0x2CCB (LDN_RESULT_DISABLED).
    const uint32_t disabled_cmds[] = {102, 103, 200, 202, 203, 300, 302, 303};
    for (size_t i = 0; i < sizeof(disabled_cmds) / sizeof(disabled_cmds[0]); i++) {
        r = call_svc(user_svc, disabled_cmds[i], NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == LDN_RES_DISABLED && r.nobjects == 0 && r.ncopy == 0);
    }

    // 8. State-invalid commands return exact 0x40CB (LDN_RESULT_BAD_STATE).
    const uint32_t bad_state_cmds[] = {1, 2, 3, 4, 5, 101, 201, 204, 301, 304};
    for (size_t i = 0; i < sizeof(bad_state_cmds) / sizeof(bad_state_cmds[0]); i++) {
        r = call_svc(user_svc, bad_state_cmds[i], NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == LDN_RES_BAD_STATE && r.nobjects == 0 && r.ncopy == 0);
    }

    // 9. Unknown commands including 104, 105, and 999 return controlled error (no false success).
    const uint32_t unknown_cmds[] = {104, 105, 999};
    for (size_t i = 0; i < sizeof(unknown_cmds) / sizeof(unknown_cmds[0]); i++) {
        r = call_svc(user_svc, unknown_cmds[i], NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
        assert(r.result == LDN_RES_DISABLED && r.nobjects == 0);
    }
    // Unknown command on ldn:u root also fails safely without returning an object.
    assert(hipc(ldn_h, 4, 0, 99, NULL, 0, 0, 0, NULL) == LDN_RES_DISABLED);

    // 10. Finalize + destroy IPC session while ev_h2 is STILL open -> state freed via on_close, ev_h2 still valid!
    r = call_svc(user_svc, 401, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0);
    hipc_close_session(user_h);
    assert(user_svc->refs == 0 && user_svc->state == NULL);
    assert(handle_get(ev_h2) == ev_obj && ev_obj->type == KOBJ_EVENT && !ev_obj->signaled);
    test_close_handle(ev_h2);
    assert(handle_get(ev_h2) == NULL);
    assert(ev_obj->refs == refs_with_two - 2);  // back to pinned baseline (no handle or object leak)

    hipc_close_session(ldn_h);

    // 11. Domain session test: ConvertCurrentObjectToDomain + cmd 0 returns domain_obj_id + dcmd 2 frees state.
    uint32_t ldn_dom_h = 0;
    assert(hipc(sm_h, 4, 0, 1, ldn_name, 8, 0, 0, &ldn_dom_h) == 0 && ldn_dom_h != 0);
    assert(hipc(ldn_dom_h, 5, 0, 0, NULL, 0, 0, 0, NULL) == 0);  // ConvertCurrentObjectToDomain (root id = 1)
    uint32_t dom_user_id = 0;
    assert(hipc(ldn_dom_h, 4, 1, 0, NULL, 0, 0, 0, &dom_user_id) == 0 && dom_user_id >= 2);
    KSession *dom_sess = (KSession *)handle_get(ldn_dom_h);
    assert(dom_sess && dom_sess->domain && dom_sess->domain->objs[dom_user_id] != NULL);
    Service *dom_user_svc = dom_sess->domain->objs[dom_user_id];
    assert(strcmp(dom_user_svc->name, "IUserLocalCommunicationService") == 0);
    assert(dom_user_svc->refs == 1 && dom_user_svc->state != NULL);

    // Initialize2 + GetState + AttachStateChangeEvent through domain object.
    assert(hipc(ldn_dom_h, 4, dom_user_id, 402, &ver, sizeof ver, 0, 0, NULL) == 0);
    r = call_svc(dom_user_svc, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(uint32_t *)r.data == 1);
    r = call_svc(dom_user_svc, 100, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.ncopy == 1 && r.copy_handles[0] != 0);
    uint32_t dom_ev_h = r.copy_handles[0];

    // Close domain object (dcmd 2) while dom_ev_h is still open -> on_close frees state, event stays valid.
    hipc_close_domain_obj(ldn_dom_h, dom_user_id);
    assert(dom_sess->domain->objs[dom_user_id] == NULL);
    assert(dom_user_svc->refs == 0 && dom_user_svc->state == NULL);
    assert(handle_get(dom_ev_h) == ev_obj && ev_obj->type == KOBJ_EVENT);
    test_close_handle(dom_ev_h);
    assert(ev_obj->refs == refs_with_two - 2);

    printf("[test] ldn:u factory (normal + domain), lifecycle, event handles, and error codes passed\n");
}

static void test_online_beta_toggle(void) {
    uint64_t now = (uint64_t)time(NULL);
    Service *acc = service_lookup("acc:u0");
    Service *mgr = call_svc(acc, 101, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).objects[0];
    Service *bsd = service_lookup("bsd:u");
    Service *dns = service_lookup("sfdnsres");
    char url[NEXTENDO_AUTH_URL_CAP] = {0};
    NextendoAuthSession copy;
    NextendoAuthSnapshot snap;

    // Scenario 1: Disable before login (default OFF: net_enabled = 0)
    nextendo_auth_signout();
    g_settings.net_enabled = false;
    assert(!net_is_enabled());
    assert(nextendo_auth_begin(url, sizeof url) == 0);
    assert(url[0] == '\0');
    assert(nextendo_auth_copy_session(&copy) == 0);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);
    assert(acc_load_result(mgr) == MAKE_RESULT(124, 300));  // ACC_ERR_OFFLINE

    // Scenario 2: Disable during in-flight OAuth flow (worker active on loopback listener)
    g_settings.net_enabled = true;
    assert(nextendo_auth_begin(url, sizeof url) == 1);
    assert(strstr(url, "https://nextendo.network/api/oauth/authorize") == url);
    nextendo_auth_get_status(&snap);
    assert(snap.status == NEXTENDO_AUTH_WAITING_CALLBACK);
    g_settings.net_enabled = false;
    nextendo_auth_signout();
    // signout only asks the detached callback_wait worker to stop: it may be inside its 250 ms select, and IDLE /
    // CANCELLED is the status, not the thread. Wait for the worker itself (10 s: a worker that never exits fails here).
    assert(nextendo_auth_test_wait_worker_exit(10000));
    nextendo_auth_get_status(&snap);
    assert(snap.status == NEXTENDO_AUTH_IDLE || snap.status == NEXTENDO_AUTH_CANCELLED);
    assert(nextendo_auth_copy_session(&copy) == 0);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);
    assert(nextendo_auth_publish_to_runtime() == 0);

    // Scenario 3: Disable after login, BEFORE publish to runtime
    g_settings.net_enabled = true;
    fix_session(FIX_TOKEN, 86400);
    assert(nextendo_auth_copy_session(&copy) == 1);
    nextendo_auth_secure_clear(&copy, sizeof copy);
    g_settings.net_enabled = false;
    nextendo_auth_signout();
    assert(nextendo_auth_copy_session(&copy) == 0);
    assert(nextendo_auth_publish_to_runtime() == 0);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);
    assert(nextendo_auth_refresh() == 0);

    // Scenario 4: Disable AFTER session publication (including network config & gRPC roots)
    g_settings.net_enabled = true;
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "npln-reference", 1);
    fix_session(FIX_TOKEN, 86400);
    assert(nextendo_auth_publish_to_runtime() == 1);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_READY);
    nxe_set_network("nex.example", "nat.example", "-----BEGIN CERTIFICATE-----\nTEST\n-----END CERTIFICATE-----\n");
    assert(nxe_network_active() == 1);
    char ngr_dir[] = "/tmp/pokev_ngr_toggle_XXXXXX";
    assert(mkdtemp(ngr_dir) != NULL);
    char ngr_layer[512] = {0};
    assert(ngr_prepare_layer(ngr_dir, ngr_layer, sizeof ngr_layer));
    assert(ngr_getenv_value(NGR_ENV_NAME) != NULL);
    g_settings.net_enabled = false;
    nextendo_auth_signout();
    assert(nextendo_auth_copy_session(&copy) == 0);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);
    assert(nxe_network_active() == 0);
    assert(ngr_getenv_value(NGR_ENV_NAME) == NULL);
    assert(nextendo_auth_refresh() == 0);
    assert(acc_load_result(mgr) == MAKE_RESULT(124, 300));
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");

    // Scenario 5: Disable while game has active BSD sockets open (simulated connected TCP/UDP session)
    g_settings.net_enabled = true;
    fix_session(FIX_TOKEN, 86400);
    assert(nextendo_auth_publish_to_runtime() == 1);
    int32_t udp_args[3] = {BSD_AF_INET, BSD_SOCK_DGRAM, 0};
    IpcResp sresp = call_svc(bsd, 2, udp_args, sizeof udp_args, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t gfd = *(int32_t *)sresp.data;
    assert(gfd >= 0 && net_bsd_get_host_socket(gfd) != NET_BAD_SOCK);
    // Flip toggle OFF + signout while socket is open
    g_settings.net_enabled = false;
    nextendo_auth_signout();
    // Existing socket I/O and DNS must immediately fail closed with BSD_ENETDOWN / SFDNS_EAI_FAIL
    int32_t send_args[2] = {gfd, 0};
    char payload[4] = {'p', 'i', 'n', 'g'};
    IpcResp tx = call_svc(bsd, 10, send_args, sizeof send_args, payload, sizeof payload, NULL, 0, NULL, 0, NULL, 0);
    assert(*(int32_t *)tx.data == -1 && *(int32_t *)(tx.data + 4) == BSD_ENETDOWN);
    char host[] = "t-50e39f8f-lp1.lp1.t.npln.srv.nintendo.net";
    uint8_t dns_out[256] = {0};
    IpcResp dr = call_svc(dns, 6, NULL, 0, host, sizeof host, NULL, 0, dns_out, sizeof dns_out, NULL, 0);
    assert(*(int32_t *)dr.data != 0);
    assert(acc_load_result(mgr) == MAKE_RESULT(124, 300));
    // Close guest fd cleanly (re-enable briefly just to release descriptor slot, or close directly)
    g_settings.net_enabled = true;
    call_svc(bsd, 26, &gfd, sizeof gfd, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    g_settings.net_enabled = false;

    // Scenario 6: Re-enable after deactivation — old session MUST NOT resurrect
    g_settings.net_enabled = true;
    assert(nextendo_auth_copy_session(&copy) == 0);
    assert(nextendo_id_token_state(now) == NEXTENDO_SESSION_NONE);
    assert(nextendo_auth_publish_to_runtime() == 0);
    assert(nextendo_auth_refresh() == 0);

    // Scenario 8: Offline mode regression check
    g_settings.net_enabled = false;
    nextendo_auth_signout();
    assert(!net_is_enabled());
    assert(nextendo_auth_begin(url, sizeof url) == 0);
    assert(url[0] == '\0');
    assert(acc_load_result(mgr) == MAKE_RESULT(124, 300));
    printf("[test] Nextendo Online (BETA) toggle lifecycle (scenarios 1-6, 8) passed\n");
}

static void test_plug_and_play_and_play_gate(void) {
    char url[NEXTENDO_AUTH_URL_CAP] = {0};

    // 1. Profile truth table (net_enabled is single source of truth; env var is dev override when ON)
    nextendo_auth_signout();
    g_settings.net_enabled = false;
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    assert(nxe_profile() == NXE_OFF);
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "npln-reference", 1);
    assert(nxe_profile() == NXE_OFF);  // toggle OFF always wins over env var

    g_settings.net_enabled = true;
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    assert(nxe_profile() == NXE_NPLN_REFERENCE);  // plug-and-play default without env var
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "npln-reference", 1);
    assert(nxe_profile() == NXE_NPLN_REFERENCE);
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "off", 1);
    assert(nxe_profile() == NXE_OFF);
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "mkwmp-envelope", 1);
    assert(nxe_profile() == NXE_MKWMP_ENVELOPE);
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "nnex-tv", 1);
    assert(nxe_profile() == NXE_NNEX_TV);
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "unknown-profile-name", 1);
    assert(nxe_profile() == NXE_OFF);
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    assert(nxe_profile() == NXE_NPLN_REFERENCE);

    // Dynamic ON -> OFF immediately disables profile and gRPC roots without stale cache
    nxe_set_network("nex.example", "nat.example", "-----BEGIN CERTIFICATE-----\nTEST\n-----END CERTIFICATE-----\n");
    assert(ngr_active());
    g_settings.net_enabled = false;
    assert(nxe_profile() == NXE_OFF);
    assert(!ngr_active());
    nxe_clear_network();

    // 2. Pure Play launch gate decision matrix across all 7 NextendoAuthStatus values
    const NextendoAuthStatus all_states[7] = {
        NEXTENDO_AUTH_IDLE, NEXTENDO_AUTH_WAITING_CALLBACK, NEXTENDO_AUTH_EXCHANGING,
        NEXTENDO_AUTH_FETCHING_PROFILE, NEXTENDO_AUTH_READY, NEXTENDO_AUTH_CANCELLED, NEXTENDO_AUTH_FAILED
    };
    for (int i = 0; i < 7; i++) {
        // Offline: Play is ALWAYS allowed regardless of residual auth status, profile, or session completeness
        assert(nextendo_auth_launch_block_reason(0, all_states[i], 0, 0) == NEXTENDO_LAUNCH_ALLOWED);
        assert(nextendo_auth_launch_block_reason(0, all_states[i], 1, 1) == NEXTENDO_LAUNCH_ALLOWED);
    }
    assert(nextendo_auth_launch_block_reason(1, NEXTENDO_AUTH_IDLE, 1, 1) == NEXTENDO_LAUNCH_SIGNIN_REQUIRED);
    assert(nextendo_auth_launch_block_reason(1, NEXTENDO_AUTH_CANCELLED, 1, 1) == NEXTENDO_LAUNCH_SIGNIN_REQUIRED);
    assert(nextendo_auth_launch_block_reason(1, NEXTENDO_AUTH_FAILED, 1, 1) == NEXTENDO_LAUNCH_SIGNIN_REQUIRED);
    assert(nextendo_auth_launch_block_reason(1, NEXTENDO_AUTH_WAITING_CALLBACK, 1, 1) == NEXTENDO_LAUNCH_AUTH_IN_PROGRESS);
    assert(nextendo_auth_launch_block_reason(1, NEXTENDO_AUTH_EXCHANGING, 1, 1) == NEXTENDO_LAUNCH_AUTH_IN_PROGRESS);
    assert(nextendo_auth_launch_block_reason(1, NEXTENDO_AUTH_FETCHING_PROFILE, 1, 1) == NEXTENDO_LAUNCH_AUTH_IN_PROGRESS);
    assert(nextendo_auth_launch_block_reason(1, NEXTENDO_AUTH_READY, 0, 1) == NEXTENDO_LAUNCH_PROFILE_INCOMPATIBLE);
    assert(nextendo_auth_launch_block_reason(1, NEXTENDO_AUTH_READY, 1, 0) == NEXTENDO_LAUNCH_CONFIG_INCOMPLETE);
    assert(nextendo_auth_launch_block_reason(1, NEXTENDO_AUTH_READY, 1, 1) == NEXTENDO_LAUNCH_ALLOWED);

    // 3. Live launcher gate (nextendo_auth_check_launch_gate) covering real READY completeness & profile override
    g_settings.net_enabled = true;
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    nextendo_auth_signout();
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_SIGNIN_REQUIRED);

    // READY without server_host / nat_host / ca_pem: blocked as CONFIG_INCOMPLETE
    fix_session(FIX_TOKEN, 86400);
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_CONFIG_INCOMPLETE);

    // READY with full network config + CA PEM (plug-and-play, no env var): ALLOWED
    strcpy(g_fix_session.server_host, "nex.nextendo.network");
    strcpy(g_fix_session.nat_host, "nat.nextendo.network");
    strcpy(g_fix_session.ca_pem, "-----BEGIN CERTIFICATE-----\nTEST\n-----END CERTIFICATE-----\n");
    nextendo_auth_test_set_session(&g_fix_session);
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_ALLOWED);

    // READY with incompatible dev override (LARECOMP_NEXTENDO_EXPERIMENT=off or mkwmp-envelope): BLOCKED
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "off", 1);
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_PROFILE_INCOMPATIBLE);
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "mkwmp-envelope", 1);
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_PROFILE_INCOMPATIBLE);
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_ALLOWED);

    // Toggle OFF + signout unlocks Play immediately for offline play and prevents session resurrection on re-enable
    g_settings.net_enabled = false;
    nextendo_auth_signout();
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_ALLOWED);
    assert(nxe_profile() == NXE_OFF);
    g_settings.net_enabled = true;
    assert(nxe_profile() == NXE_NPLN_REFERENCE);
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_SIGNIN_REQUIRED);

    // In-flight OAuth worker: Play MUST be blocked (AUTH_IN_PROGRESS); cancel keeps it blocked (SIGNIN_REQUIRED);
    // signout + toggle OFF closes listener cleanly and unlocks Play offline.
    assert(nextendo_auth_begin(url, sizeof url) == 1);
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_AUTH_IN_PROGRESS);
    nextendo_auth_cancel();
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_SIGNIN_REQUIRED);
    g_settings.net_enabled = false;
    nextendo_auth_signout();
    assert(nextendo_auth_test_wait_worker_exit(10000));  // (the listener closed and the worker gone, not a 50 ms guess)
    assert(nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_ALLOWED);
    printf("[test] Nextendo plug-and-play profile and Play auth gate passed\n");
}

#if defined(HAVE_OPENSSL) && !defined(_WIN32)
static void run_nncs_udp_case(Service *bsd, int n1_send, int n1_reply, int n2_send, int n2_reply,
                              const char *expected_summary) {
    char logpath[] = "/tmp/pokev_nncs_log_XXXXXX";
    int lfd = mkstemp(logpath);
    assert(lfd >= 0);

    uint32_t udp_in[3] = {BSD_AF_INET, BSD_SOCK_DGRAM, BSD_IPPROTO_UDP};
    IpcResp r = call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t s1 = *(int32_t *)r.data;
    r = call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t s2 = *(int32_t *)r.data;
    r = call_svc(bsd, 2, udp_in, sizeof udp_in, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    int32_t cli = *(int32_t *)r.data;
    assert(s1 >= 3 && s2 >= 3 && cli >= 3);

    BsdSockAddrIn lo = {0};
    lo.sin_len = sizeof lo;
    lo.sin_family = BSD_AF_INET;
    lo.sin_addr = htonl(INADDR_LOOPBACK);
    assert(*(int32_t *)call_svc(bsd, 13, &s1, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);
    assert(*(int32_t *)call_svc(bsd, 13, &s2, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);
    assert(*(int32_t *)call_svc(bsd, 13, &cli, 4, &lo, sizeof lo, NULL, 0, NULL, 0, NULL, 0).data == 0);

    BsdSockAddrIn a1 = {0}, a2 = {0}, acli = {0};
    assert(*(int32_t *)call_svc(bsd, 16, &s1, 4, NULL, 0, NULL, 0, &a1, sizeof a1, NULL, 0).data == 0);
    assert(*(int32_t *)call_svc(bsd, 16, &s2, 4, NULL, 0, NULL, 0, &a2, sizeof a2, NULL, 0).data == 0);
    assert(*(int32_t *)call_svc(bsd, 16, &cli, 4, NULL, 0, NULL, 0, &acli, sizeof acli, NULL, 0).data == 0);

    struct sockaddr_in h1 = {0}, h2 = {0};
    h1.sin_family = AF_INET;
    h1.sin_addr.s_addr = a1.sin_addr;
    h1.sin_port = a1.sin_port;
    h2.sin_family = AF_INET;
    h2.sin_addr.s_addr = a2.sin_addr;
    h2.sin_port = a2.sin_port;

    nxe_nncs_reset();
    nxe_note_nncs_resolved(NXE_NNCS_1, &h1, sizeof h1);
    nxe_note_nncs_resolved(NXE_NNCS_2, &h2, sizeof h2);

    fflush(stderr);
    int saved = dup(2);
    dup2(lfd, 2);

    const uint8_t probe1[16] = {0, 0, 0, 0x65, 'S', 'E', 'C', 'R', 'E', 'T', '_', 'P', 'R', 'O', 'B', '1'};
    const uint8_t probe2[16] = {0, 0, 0, 0x67, 'S', 'E', 'C', 'R', 'E', 'T', '_', 'P', 'R', 'O', 'B', '2'};
    const uint8_t reply1[16] = {0, 0, 0, 0x66, 'R', 'E', 'P', 'L', 'Y', '_', 'O', 'N', 'E', '_', 'O', 'K'};
    const uint8_t reply2[16] = {0, 0, 0, 0x68, 'R', 'E', 'P', 'L', 'Y', '_', 'T', 'W', 'O', '_', 'O', 'K'};
    uint32_t send_cli[2] = {(uint32_t)cli, 0};
    uint32_t recv_cli[2] = {(uint32_t)cli, 0};

    for (int i = 0; i < n1_send; i++) {
        r = call_svc(bsd, 11, send_cli, sizeof send_cli, probe1, sizeof probe1, &a1, sizeof a1, NULL, 0, NULL, 0);
        assert(*(int32_t *)r.data == 16);
    }
    for (int i = 0; i < n2_send; i++) {
        r = call_svc(bsd, 11, send_cli, sizeof send_cli, probe2, sizeof probe2, &a2, sizeof a2, NULL, 0, NULL, 0);
        assert(*(int32_t *)r.data == 16);
    }
    uint32_t send_s1[2] = {(uint32_t)s1, 0};
    for (int i = 0; i < n1_reply; i++) {
        r = call_svc(bsd, 11, send_s1, sizeof send_s1, reply1, sizeof reply1, &acli, sizeof acli, NULL, 0, NULL, 0);
        assert(*(int32_t *)r.data == 16);
        uint8_t got[16] = {0};
        BsdSockAddrIn peer = {0};
        r = call_svc(bsd, 9, recv_cli, sizeof recv_cli, NULL, 0, NULL, 0, got, sizeof got, &peer, sizeof peer);
        assert(*(int32_t *)r.data == 16 && memcmp(got, reply1, 16) == 0);
    }
    uint32_t send_s2[2] = {(uint32_t)s2, 0};
    for (int i = 0; i < n2_reply; i++) {
        r = call_svc(bsd, 11, send_s2, sizeof send_s2, reply2, sizeof reply2, &acli, sizeof acli, NULL, 0, NULL, 0);
        assert(*(int32_t *)r.data == 16);
        uint8_t got[16] = {0};
        BsdSockAddrIn peer = {0};
        r = call_svc(bsd, 9, recv_cli, sizeof recv_cli, NULL, 0, NULL, 0, got, sizeof got, &peer, sizeof peer);
        assert(*(int32_t *)r.data == 16 && memcmp(got, reply2, 16) == 0);
    }

    call_svc(bsd, 26, &cli, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &s1, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    call_svc(bsd, 26, &s2, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0);

    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    close(lfd);

    char buf[8192] = {0};
    FILE *f = fopen(logpath, "r");
    assert(f != NULL);
    size_t nread = fread(buf, 1, sizeof buf - 1, f);
    buf[nread] = 0;
    fclose(f);
    unlink(logpath);

    if (expected_summary) {
        assert(strstr(buf, expected_summary) != NULL);
    } else {
        assert(strstr(buf, "NAT check summary") == NULL);
    }
    assert(strstr(buf, "SECRET_PROB") == NULL);
    assert(strstr(buf, "REPLY_ONE") == NULL);
    assert(strstr(buf, "127.0.0.1") == NULL);
}

// The NNCS table is filled by sfdnsres from BOTH resolver paths (GetAddrInfo and GetHostByName); the NAT-check summary in
// bsd.c reads it. This drives the real service calls and checks the table afterwards (not just the table's own API).
static NxeNncsServer nncs_probe(uint32_t ip_host_order, uint16_t port) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip_host_order);
    a.sin_port = htons(port);
    return nxe_nncs_of(&a, sizeof a);
}

typedef struct { int id; volatile int bad; } NncsRace;
static void *nncs_race_thread(void *arg) {
    NncsRace *r = (NncsRace *)arg;
    for (int i = 0; i < 4000; i++) {
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(0x0a000000u + (uint32_t)((i + r->id * 7) % 40));
        a.sin_port = htons((uint16_t)((i % 3) ? 0 : 10025));
        switch ((i + r->id) % 4) {
        case 0: nxe_note_nncs_resolved(NXE_NNCS_1, &a, sizeof a); break;
        case 1: nxe_note_nncs_resolved(NXE_NNCS_2, &a, sizeof a); break;
        case 2: {
            NxeNncsServer v = nxe_nncs_of(&a, sizeof a);
            if (v != NXE_NNCS_NONE && v != NXE_NNCS_1 && v != NXE_NNCS_2) r->bad = 1;
            break;
        }
        default:
            if (r->id == 0 && i % 500 == 0) nxe_nncs_reset();
            break;
        }
    }
    return NULL;
}

static void test_nncs_dns_registration(void) {
    Service *dns = service_lookup("sfdnsres");
    uint8_t buf[2048];
    assert(dns != NULL);
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    g_settings.net_enabled = true;
    assert(nxe_profile() == NXE_NPLN_REFERENCE);
    snprintf(g_settings.net_redirect_host, sizeof g_settings.net_redirect_host, "127.0.0.1");
    const uint32_t lo = 0x7f000001u;

    // 1. GetAddrInfo (cmd 12, with a service): the entry carries the port, so only that port is attributed
    nxe_nncs_reset();
    assert(nncs_probe(lo, 10025) == NXE_NNCS_NONE);
    IpcResp r = dns_call(dns, 12, "nncs2-lp1.n.n.srv.nintendo.net", "10025", buf, sizeof buf);
    assert(*(int32_t *)(r.data + 4) == 0);
    assert(nncs_probe(lo, 10025) == NXE_NNCS_2);
    assert(nncs_probe(lo, 443) == NXE_NNCS_NONE);

    // 2. GetAddrInfo without a service (port 0): wildcard, any port of that address
    nxe_nncs_reset();
    r = dns_call(dns, 12, "nncs1-lp1.n.n.srv.nintendo.net", NULL, buf, sizeof buf);
    if (*(int32_t *)(r.data + 4) == 0) {  // (a lookup with neither service nor hints may be refused by some hosts)
        assert(nncs_probe(lo, 10025) == NXE_NNCS_1 && nncs_probe(lo, 443) == NXE_NNCS_1);
    }

    // 3. GetHostByName (cmd 2 legacy order, cmd 10 with options): the same registration; the lookup is IPv4 and has no
    // port, so it is a wildcard entry. Each server name, each command.
    const struct { uint32_t cmd; const char *host; NxeNncsServer want; } hb[] = {
        {2, "nncs1-lp1.n.n.srv.nintendo.net", NXE_NNCS_1},
        {2, "nncs2-lp1.n.n.srv.nintendo.net", NXE_NNCS_2},
        {10, "nncs1-lp1.n.n.srv.nintendo.net", NXE_NNCS_1},
        {10, "nncs2-lp1.n.n.srv.nintendo.net", NXE_NNCS_2},
    };
    for (size_t i = 0; i < sizeof hb / sizeof *hb; i++) {
        nxe_nncs_reset();
        memset(buf, 0, sizeof buf);
        r = dns_call(dns, hb[i].cmd, hb[i].host, NULL, buf, sizeof buf);
        assert(r.result == 0);
        int32_t herr = hb[i].cmd == 2 ? *(int32_t *)r.data : *(int32_t *)(r.data + 4);
        assert(herr == 0);
        assert(nncs_probe(lo, 10025) == hb[i].want && nncs_probe(lo, 443) == hb[i].want);
        assert(nncs_probe(0x7f000002u, 10025) == NXE_NNCS_NONE);  // (a different address stays unattributed)
    }

    // 4. No false positives: the NPLN tenant (class NPLN, redirected) and a plain numeric host register nothing
    nxe_nncs_reset();
    r = dns_call(dns, 2, "api.lp1.npln.nintendo.net", NULL, buf, sizeof buf);
    assert(r.result == 0);
    r = dns_call(dns, 12, "api.lp1.npln.nintendo.net", "443", buf, sizeof buf);
    r = dns_call(dns, 2, "127.0.0.1", NULL, buf, sizeof buf);
    r = dns_call(dns, 12, "127.0.0.1", "443", buf, sizeof buf);
    assert(nncs_probe(lo, 10025) == NXE_NNCS_NONE && nncs_probe(lo, 443) == NXE_NNCS_NONE);

    // 5. Off the npln-reference profile (experiment off) neither path registers
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "off", 1);
    assert(nxe_profile() == NXE_OFF);
    nxe_nncs_reset();
    r = dns_call(dns, 2, "nncs1-lp1.n.n.srv.nintendo.net", NULL, buf, sizeof buf);
    r = dns_call(dns, 12, "nncs1-lp1.n.n.srv.nintendo.net", "443", buf, sizeof buf);
    assert(nncs_probe(lo, 443) == NXE_NNCS_NONE);
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");

    // 6. IPv6 through GetAddrInfo (where the host has it): family is part of the key; the v4 probe of the same
    // numbers is not attributed, and a v4-mapped probe of an IPv4 entry is
    nxe_nncs_reset();
    snprintf(g_settings.net_redirect_host, sizeof g_settings.net_redirect_host, "::1");
    r = dns_call(dns, 12, "nncs1-lp1.n.n.srv.nintendo.net", "10025", buf, sizeof buf);
    if (*(int32_t *)(r.data + 4) == 0) {
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof a6);
        a6.sin6_family = AF_INET6;
        a6.sin6_addr = in6addr_loopback;
        a6.sin6_port = htons(10025);
        assert(nxe_nncs_of(&a6, sizeof a6) == NXE_NNCS_1);
        assert(nncs_probe(lo, 10025) == NXE_NNCS_NONE);
    }
    snprintf(g_settings.net_redirect_host, sizeof g_settings.net_redirect_host, "127.0.0.1");
    nxe_nncs_reset();
    {
        struct sockaddr_in a4 = {0};
        a4.sin_family = AF_INET;
        a4.sin_addr.s_addr = htonl(lo);
        a4.sin_port = htons(10025);
        nxe_note_nncs_resolved(NXE_NNCS_2, &a4, sizeof a4);
        struct sockaddr_in6 m = {0};
        m.sin6_family = AF_INET6;
        memcpy((uint8_t *)&m.sin6_addr + 10, "\xff\xff\x7f\x00\x00\x01", 6);
        m.sin6_port = htons(10025);
        assert(nxe_nncs_of(&m, sizeof m) == NXE_NNCS_2);
    }

    // 7. Same address again is an update in place (the later registration wins) and costs no slot: 16 distinct
    // addresses fill the table, re-registering the first many times must evict none of them
    nxe_nncs_reset();
    for (uint32_t i = 0; i < 16; i++) {
        struct sockaddr_in a = {0};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(0x0a000100u + i);
        nxe_note_nncs_resolved(NXE_NNCS_1, &a, sizeof a);
    }
    for (int k = 0; k < 40; k++) {
        struct sockaddr_in a = {0};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(0x0a000100u);
        nxe_note_nncs_resolved(k & 1 ? NXE_NNCS_1 : NXE_NNCS_2, &a, sizeof a);
    }
    assert(nncs_probe(0x0a000100u, 0) == NXE_NNCS_1);  // (the last write was k=39, odd: NNCS_1)
    for (uint32_t i = 1; i < 16; i++) assert(nncs_probe(0x0a000100u + i, 0) == NXE_NNCS_1);
    // a 17th distinct address evicts exactly the oldest slot, not the table
    {
        struct sockaddr_in a = {0};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(0x0a000200u);
        nxe_note_nncs_resolved(NXE_NNCS_2, &a, sizeof a);
        assert(nncs_probe(0x0a000200u, 0) == NXE_NNCS_2);
        assert(nncs_probe(0x0a000100u, 0) == NXE_NNCS_NONE);
        for (uint32_t i = 1; i < 16; i++) assert(nncs_probe(0x0a000100u + i, 0) == NXE_NNCS_1);
    }

    // 8. Reset empties the table
    nxe_nncs_reset();
    for (uint32_t i = 0; i < 16; i++) assert(nncs_probe(0x0a000100u + i, 0) == NXE_NNCS_NONE);

    // 9. Concurrency: writers, readers and a resetter on the same table (what the resolver threads and the socket
    // threads do); nothing may crash or return a value outside the enum, and the table must work afterwards
    pthread_t th[6];
    NncsRace race[6];
    for (int i = 0; i < 6; i++) {
        race[i].id = i;
        race[i].bad = 0;
        assert(pthread_create(&th[i], NULL, nncs_race_thread, &race[i]) == 0);
    }
    for (int i = 0; i < 6; i++) {
        pthread_join(th[i], NULL);
        assert(!race[i].bad);
    }
    nxe_nncs_reset();
    r = dns_call(dns, 2, "nncs2-lp1.n.n.srv.nintendo.net", NULL, buf, sizeof buf);
    assert(nncs_probe(lo, 443) == NXE_NNCS_2);
    nxe_nncs_reset();
    g_settings.net_redirect_host[0] = 0;
    printf("[test] NNCS registration through GetAddrInfo and GetHostByName (ports, IPv6, no false positives, off, dedup, reset, race) passed\n");
}

static void test_nncs_nat_summary_and_acc_log(void) {
    // 1. Host classification & independence from NxeHostClass (NNCS1 sharing an IP with NPLN tenant)
    assert(nxe_nncs_server("nncs1-%.n.n.srv.nintendo.net") == NXE_NNCS_1);
    assert(nxe_nncs_server("nncs2-lp1.n.n.srv.nintendo.net") == NXE_NNCS_2);
    assert(nxe_nncs_server("t-50e39f8f-lp1.lp1.t.npln.srv.nintendo.net") == NXE_NNCS_NONE);
    assert(nxe_nncs_server("example.com") == NXE_NNCS_NONE);

    nxe_nncs_reset();
    struct sockaddr_in shared = {0};
    shared.sin_family = AF_INET;
    shared.sin_addr.s_addr = htonl(0x33b21dc2u);  // synthetic test IP
    shared.sin_port = 0;
    nxe_note_resolved(NXE_HOST_NPLN, &shared, sizeof shared);
    nxe_note_nncs_resolved(NXE_NNCS_1, &shared, sizeof shared);
    shared.sin_port = htons(10025);
    assert(nxe_nncs_of(&shared, sizeof shared) == NXE_NNCS_1);

    // 2. Plug-and-play automatic npln-reference (net_enabled = 1, NO LARECOMP_NEXTENDO_EXPERIMENT env var)
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    g_settings.net_enabled = true;
    assert(nxe_profile() == NXE_NPLN_REFERENCE);

    Service *bsd = service_lookup("bsd:u");
    assert(bsd != NULL);
    run_nncs_udp_case(bsd, 6, 0, 6, 3, "[npln-stage] NAT check summary: nncs1 tx=6 rx=0, nncs2 tx=6 rx=3");
    run_nncs_udp_case(bsd, 3, 3, 3, 3, "[npln-stage] NAT check summary: nncs1 tx=3 rx=3, nncs2 tx=3 rx=3");
    run_nncs_udp_case(bsd, 2, 2, 2, 0, "[npln-stage] NAT check summary: nncs1 tx=2 rx=2, nncs2 tx=2 rx=0");
    run_nncs_udp_case(bsd, 2, 0, 2, 0, "[npln-stage] NAT check summary: nncs1 tx=2 rx=0, nncs2 tx=2 rx=0");

    // 3. LARECOMP_NEXTENDO_EXPERIMENT=off disables NNCS stage tracking without breaking UDP transport
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "off", 1);
    assert(nxe_profile() == NXE_OFF);
    run_nncs_udp_case(bsd, 1, 1, 1, 1, NULL);
    close_svc(bsd);
    nxe_nncs_reset();

    // 4. acc:u0 under plug-and-play npln-reference (no env var) must NOT emit "so none is built"
    NextendoIdTokenIdentity id = {
        .pid = 424242,
        .account_username = "tester",
        .nex_token = "nx2.dGVzdA.c2ln",
        .nex_token_expires_at = (uint64_t)time(NULL) + 7200,
    };
    assert(nextendo_id_token_set_identity(&id) == NEXTENDO_ID_TOKEN_OK);
    nxe_set_title_version("4.0.0");

    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    char logpath[] = "/tmp/pokev_acc_log_XXXXXX";
    int lfd = mkstemp(logpath);
    assert(lfd >= 0);
    fflush(stderr);
    int saved = dup(2);
    dup2(lfd, 2);
    setenv("LARECOMP_NET_TRACE", "1", 1);

    Service *acc = service_lookup("acc:u0");
    Service *mgr = call_svc(acc, 101, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0).objects[0];
    IpcResp r2 = call_svc(mgr, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r2.objects[0] != NULL);
    IpcResp gr = call_svc(r2.objects[0], 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(gr.result == 0);
    close_svc(r2.objects[0]);
    char jwt_buf[4096] = {0};
    IpcResp r3 = call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, jwt_buf, sizeof jwt_buf, NULL, 0);
    assert(r3.result == 0 && *(uint32_t *)r3.data > 0);

    // 5. LARECOMP_NEXTENDO_EXPERIMENT=off keeps acc:u0 fail-closed (0xca7c)
    setenv("LARECOMP_NEXTENDO_EXPERIMENT", "off", 1);
    IpcResp r2_off = call_svc(mgr, 2, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(r2_off.objects[0] != NULL);
    IpcResp gr_off = call_svc(r2_off.objects[0], 3, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0);
    assert(gr_off.result == MAKE_RESULT(124, 101));
    close_svc(r2_off.objects[0]);
    IpcResp r3_off = call_svc(mgr, 3, NULL, 0, NULL, 0, NULL, 0, jwt_buf, sizeof jwt_buf, NULL, 0);
    assert(r3_off.result == MAKE_RESULT(124, 101));

    close_svc(mgr);
    close_svc(acc);

    unsetenv("LARECOMP_NET_TRACE");
    unsetenv("LARECOMP_NEXTENDO_EXPERIMENT");
    g_settings.net_enabled = false;
    nextendo_id_token_clear();
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    close(lfd);

    char abuf[8192] = {0};
    FILE *af = fopen(logpath, "r");
    assert(af != NULL);
    size_t an = fread(abuf, 1, sizeof abuf - 1, af);
    abuf[an] = 0;
    fclose(af);
    unlink(logpath);

    assert(strstr(abuf, "candidate built") != NULL);
    assert(strstr(abuf, "token handed to the game") != NULL);
    assert(strstr(abuf, "profile npln-reference") != NULL);
    assert(strstr(abuf, "nx2.") == NULL);
    // In the off phase, fail-closed message is expected; verify the npln-reference lines never logged it before candidate built
    const char *cand = strstr(abuf, "candidate built");
    const char *none = strstr(abuf, "so none is built");
    assert(cand != NULL && none != NULL && none > cand);

    printf("[test] NNCS1/NNCS2 NAT check summary (plug-and-play + off + 4 scenarios) and acc log passed\n");
}
#endif

int main(int argc, char **argv) {
    test_tls_time();  // (first: it needs the TLS trace switch unread)
    test_offline_defaults();
    test_online_beta_toggle();
    test_plug_and_play_and_play_gate();
    test_nifm_get_current_ip_config_info();
    test_ldn_u_service();
    test_bsd_tcp_udp();
    test_bsd_recvmmsg();
    test_zero_room_reads();
    test_fcntl_nn_flags();
    test_nonblocking_connect();
    test_tls_peek();
    test_dns_nsd_redirect();
    test_nextendo_store();
    test_acc_with_session();
    test_publish_and_read();
    test_experiment();
    test_acc_experiment();
    test_acc_license_kind();
#ifdef HAVE_OPENSSL
    test_npln_reference();
#endif
    test_nsd_env_and_setting_name();
    test_sfdnsres_layouts();
    test_sfdnsres_hostent();
    test_ssl_connection_options_and_alpn();
    test_nsd_sfdnsres_ssl_hostname_separation();
    test_ntc();
    test_ntc_logs();
    test_eventfd_nsd_logs();
#if defined(HAVE_OPENSSL) && !defined(_WIN32)
    test_https_reader_framing();
    test_nextendo_auth_tls_trust_and_logs();
    test_grpc_roots();
    test_bcat_sync_ends();
    test_nncs_dns_registration();
    test_nncs_nat_summary_and_acc_log();
    test_error_applet_code_log();
    test_web_applet_terminated();
#endif
    if (argc >= 3) test_tls_handshake(atoi(argv[1]), argv[2]);
    test_bsd_eventfd();  // (last: it runs the runtime's reset hooks)
    return 0;
}
