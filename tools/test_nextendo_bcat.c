// Comprehensive loopback HTTPS + IPC + security regression tests for runtime/services/nextendo_bcat.c.
// Covers all 18 original scenarios plus all security audit findings (HIGH-1..4, MEDIUM-1..4, LOW-1).
#ifndef _WIN32
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#endif

#include <assert.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#undef IN
#undef OUT
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define test_mkdir(p) _mkdir(p)
#define test_getcwd(b, s) _getcwd((b), (int)(s))
static void test_sleep_ms(unsigned ms) { Sleep(ms); }
#else
#include <dirent.h>
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define test_mkdir(p) mkdir((p), 0700)
#define test_getcwd(b, s) getcwd((b), (s))
static void test_sleep_ms(unsigned ms) {
    struct timespec ts = {(time_t)(ms / 1000u), (long)((ms % 1000u) * 1000000L)};
    nanosleep(&ts, NULL);
}
#endif

#include "ipc.h"
#include "settings.h"
#include "services/bcat.h"
#include "services/net_common.h"
#include "services/nextendo_bcat.h"

// Minimal runtime stubs needed for standalone linking
Settings g_settings;
pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_hlock = PTHREAD_MUTEX_INITIALIZER;
static KObject *g_handles[2048];
static uint32_t g_next_h = 1;
void rt_on_reset(void (*fn)(void)) { (void)fn; }
uint32_t kernel_new_handle(KObject *o) {
    pthread_mutex_lock(&g_hlock);
    uint32_t h = g_next_h++;
    if (h < 2048) g_handles[h] = o;
    pthread_mutex_unlock(&g_hlock);
    return h;
}
KObject *handle_get(uint32_t h) {
    pthread_mutex_lock(&g_hlock);
    KObject *o = h < 2048 ? g_handles[h] : NULL;
    pthread_mutex_unlock(&g_hlock);
    return o;
}
void kernel_signal(KObject *o) { if (o) o->signaled = true; }
void kernel_note_ipc(const char *svc, uint32_t cmd) { (void)svc, (void)cmd; }  // (crash diagnostics: ipc.c's note of a thread's last request; kernel.c's, not under test)
static bool ev_is_signaled(KObject *o) {
    pthread_mutex_lock(&g_klock);
    bool s = o && o->signaled;
    pthread_mutex_unlock(&g_klock);
    return s;
}
KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) {
    KEvent *e = calloc(1, sizeof *e);
    e->type = KOBJ_EVENT;
    uint32_t h = kernel_new_handle(e);
    if (w) *w = h;
    if (r) *r = h;
    return e;
}

static char *read_text(const char *path) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    assert(sz >= 0);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)sz + 1);
    assert(b != NULL);
    if (sz > 0) assert(fread(b, 1, (size_t)sz, f) == (size_t)sz);
    b[sz] = '\0';
    fclose(f);
    return b;
}

static uint8_t *read_bin(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    assert(sz >= 0);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(sz ? (size_t)sz : 1u);
    assert(b != NULL);
    if (sz > 0) assert(fread(b, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    *out_len = (size_t)sz;
    return b;
}

static IpcResp call_svc(Service *s, uint32_t cmd, const void *in_d, uint32_t in_sz, void *b0, uint64_t b0_sz) {
    IpcReq req;
    IpcResp resp;
    memset(&req, 0, sizeof req);
    memset(&resp, 0, sizeof resp);
    req.cmd = cmd;
    req.data = (const uint8_t *)in_d;
    req.data_size = in_sz;
    if (b0) {
        req.b[0].addr = (uint64_t)(uintptr_t)b0;
        req.b[0].size = b0_sz;
        req.nb = 1;
    }
    s->handler(s, &req, &resp);
    return resp;
}

static void close_svc(Service *s) {
    if (!s) return;
    if (s->on_close) s->on_close(s);
    free((void *)s->name);
    free(s);
}

// Polls async or sync IDeliveryCacheProgressService until status == BCAT_PROGRESS_DONE (up to 5 s).
static void poll_sync(Service *bsvc, uint32_t *out_st, uint32_t *out_rc) {
    IpcResp r = call_svc(bsvc, 10100, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *prog = r.objects[0];
    uint8_t impl[0x200];
    uint32_t st = 0, rc = 0;
    for (int i = 0; i < 500; i++) {
        memset(impl, 0, sizeof impl);
        IpcResp pr = call_svc(prog, 1, NULL, 0, impl, sizeof impl);
        assert(pr.result == 0);
        memcpy(&st, impl + 0, 4);
        memcpy(&rc, impl + 4, 4);
        if (st == BCAT_PROGRESS_DONE) break;
        test_sleep_ms(10);
    }
    *out_st = st;
    *out_rc = rc;
    close_svc(prog);
}

static int64_t now_ms(void) {
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
#endif
}

static void *toggle_off_worker(void *arg) {
    (void)arg;
    test_sleep_ms(200);  // 200 ms: turn off networking mid-request
    net_set_enabled(false);
    return NULL;
}

static void before_commit_turn_off(void) {
    net_set_enabled(false);
}

static volatile int g_cancel_commit_flag = 0;
static void before_commit_cancel(void) {
    __atomic_store_n(&g_cancel_commit_flag, 1, __ATOMIC_RELEASE);
}

#ifndef _WIN32
static void sigusr1_noop(int sig) { (void)sig; }

typedef struct {
    pthread_t target;
} EintrArg;

static void *eintr_sender(void *arg) {
    EintrArg *a = arg;
    for (int i = 0; i < 3; i++) {
        test_sleep_ms(120);
        pthread_kill(a->target, SIGUSR1);
    }
    return NULL;
}
#endif

typedef struct {
    const char *dest;
    NextendoBcatStatus out;
} SlowFetchArg;

static void *slow_fetch_thread(void *arg) {
    SlowFetchArg *a = arg;
    a->out = nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, a->dest, true);
    return NULL;
}

static void *net_toggle_hammer(void *arg) {
    (void)arg;
    for (int i = 0; i < 5000; i++) {
        net_set_enabled((i & 1) == 0);
        (void)net_is_enabled();
    }
    return NULL;
}

typedef struct {
    const char *path;
    const volatile int *cancel_flag;
    int *in_cs;
    int *overlap;
    int64_t enter_ms;
    NextendoBcatStatus st;
} AliasLockArg;

static void *alias_lock_worker(void *arg) {
    AliasLockArg *a = arg;
    uint64_t tok = 0;
    a->st = nextendo_bcat_test_dest_acquire(a->path, a->cancel_flag, false, &tok);
    if (a->st == NEXTENDO_BCAT_OK) {
        a->enter_ms = now_ms();
        if (__atomic_add_fetch(a->in_cs, 1, __ATOMIC_SEQ_CST) > 1) {
            __atomic_store_n(a->overlap, 1, __ATOMIC_SEQ_CST);
        }
        test_sleep_ms(20);
        __atomic_sub_fetch(a->in_cs, 1, __ATOMIC_SEQ_CST);
        nextendo_bcat_test_dest_release(tok);
    }
    return NULL;
}

typedef struct {
    const uint8_t *z;
    size_t zl;
    const char *dest;
    int ok;
    int err;
} ConcArg;

static void *conc_install_worker(void *arg) {
    ConcArg *a = arg;
    for (int i = 0; i < 20; i++) {
        if (nextendo_bcat_install_zip(a->z, a->zl, a->dest) == NEXTENDO_BCAT_OK) a->ok++;
        else a->err++;
    }
    return NULL;
}

static int count_siblings(const char *parent, const char *prefix) {
    int cnt = 0;
    size_t plen = strlen(prefix);
#ifdef _WIN32
    char pat[PATH_MAX];
    int pn = snprintf(pat, sizeof pat, "%s\\*", parent);
    if (pn <= 0 || (size_t)pn >= sizeof pat) return -1;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do {
        if (!strncmp(fd.cFileName, prefix, plen)) cnt++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(parent);
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strncmp(de->d_name, prefix, plen)) cnt++;
    }
    closedir(d);
#endif
    return cnt;
}

int main(int argc, char **argv) {
    // Args: 1=valid 2=204 3=404 4=untrusted 5=timeout 6=corrupt 7=http_bad_port 8=chunked_ok_port
    //       9=ca_pem 10=fixtures_dir 11=work_dir
    assert(argc == 12);
    uint16_t port_valid = (uint16_t)atoi(argv[1]);
    uint16_t port_204 = (uint16_t)atoi(argv[2]);
    uint16_t port_404 = (uint16_t)atoi(argv[3]);
    uint16_t port_untrusted = (uint16_t)atoi(argv[4]);
    uint16_t port_timeout = (uint16_t)atoi(argv[5]);
    uint16_t port_corrupt = (uint16_t)atoi(argv[6]);
    uint16_t port_http_bad = (uint16_t)atoi(argv[7]);
    uint16_t port_chunked_ok = (uint16_t)atoi(argv[8]);
    char *ca_pem = read_text(argv[9]);
    const char *fix_dir = argv[10];
    const char *work_dir = argv[11];

    char dest_v[PATH_MAX], dest_s[PATH_MAX], dest_tmp[PATH_MAX];
    snprintf(dest_v, sizeof dest_v, "%s/violet", work_dir);
    snprintf(dest_s, sizeof dest_s, "%s/scarlet", work_dir);
    snprintf(dest_tmp, sizeof dest_tmp, "%s/tmpcase", work_dir);

    // 16. Offline mode prevents ANY connection
    g_settings.net_enabled = false;
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_valid, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_v, false) == NEXTENDO_BCAT_OFFLINE);
    Service *creator = service_lookup("bcat:u");
    Service *bsvc = call_svc(creator, 0, NULL, 0, NULL, 0).objects[0];
    bcat_set_title_id(NEXTENDO_BCAT_TITLE_VIOLET);
    bcat_set_cache_dir(dest_v);
    uint32_t st = 0, rc = 0;
    poll_sync(bsvc, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_INTERNET_DENIED);
    printf("[test] 16. offline blocks BCAT download (0x107a) passed\n");

    // Unsupported title ID does not contact server
    g_settings.net_enabled = true;
    assert(nextendo_bcat_fetch(0x01006BB00C6F0000ull, dest_tmp, false) == NEXTENDO_BCAT_UNSUPPORTED_TITLE);

    // 1 + 13 + 18. HTTP 200 valid ZIP for Violet via async RequestSyncDeliveryCache + manifest + read
    poll_sync(bsvc, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);
    char mpath[PATH_MAX];
    snprintf(mpath, sizeof mpath, "%s/%s", dest_v, BCAT_MANIFEST_FILENAME);
    char *manifest_txt = read_text(mpath);
    assert(strstr(manifest_txt, "raid/event_raid_identifier_3_0_0 4 ") != NULL);
    assert(strstr(manifest_txt, "normal/distribution_internet ") != NULL);
    free(manifest_txt);

    Service *sto = call_svc(creator, 1, NULL, 0, NULL, 0).objects[0];
    Service *fsvc = call_svc(sto, 0, NULL, 0, NULL, 0).objects[0];
    char fargs[64];
    memset(fargs, 0, sizeof fargs);
    snprintf(fargs, 32, "raid");
    snprintf(fargs + 32, 32, "event_raid_identifier_3_0_0");
    assert(call_svc(fsvc, 0, fargs, sizeof fargs, NULL, 0).result == 0);
    int64_t off = 0;
    uint8_t rbuf[16] = {0};
    IpcResp rr = call_svc(fsvc, 1, &off, sizeof off, rbuf, sizeof rbuf);
    uint64_t nread = 0;
    memcpy(&nread, rr.data, sizeof nread);
    assert(rr.result == 0 && nread == 4 && memcmp(rbuf, "\x1d\xde\xc3\x78", 4) == 0);
    close_svc(fsvc);
    close_svc(sto);
    printf("[test] 1 & 13. HTTP 200 valid ZIP, async IPC sync, manifest & read passed\n");

    // 19. A cache that fails validation (manifest damaged after a good install) is downloaded again by the sync:
    // a failed download keeps the damaged folder and still reports 0x1907a (what this call found, not "no cache"),
    // a good one replaces it atomically and the sync reports success. A VALID cache is left alone (test 15).
    {
        FILE *bm = fopen(mpath, "wb");
        assert(bm && fwrite("corrupt line without fields\n", 1, 28, bm) == 28 && fclose(bm) == 0);
        assert(!bcat_cache_dir_valid(dest_v));
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_404, ca_pem, 5);
        poll_sync(bsvc, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
        assert(!bcat_cache_dir_valid(dest_v));  // (not removed by the failed attempt)
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_valid, ca_pem, 5);
        poll_sync(bsvc, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == 0);
        assert(bcat_cache_dir_valid(dest_v));
        printf("[test] 19. invalid local cache is downloaded again (failed try keeps it, 0x1907a; good one heals it) passed\n");
    }

    // 20. What counts as "invalid" (content wrong: the sync downloads again) and what does not (the machine's or an
    // attack's: reported as 0x1907a, the folder left alone, no download). dest_v is valid here; a file of it:
    {
        char fpath[PATH_MAX];
        snprintf(fpath, sizeof fpath, "%s/raid/event_raid_identifier_3_0_0", dest_v);
        uint8_t orig[4];
        FILE *ff = fopen(fpath, "rb");
        assert(ff && fread(orig, 1, 4, ff) == 4 && fclose(ff) == 0);
        uint8_t flipped[4] = {orig[0] ^ 0xffu, orig[1], orig[2], orig[3]};

        // a) MD5 mismatch (same size): a failed download keeps the damaged file, a good one heals it
        ff = fopen(fpath, "wb");
        assert(ff && fwrite(flipped, 1, 4, ff) == 4 && fclose(ff) == 0);
        assert(!bcat_cache_dir_valid(dest_v));
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_404, ca_pem, 5);
        poll_sync(bsvc, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
        uint8_t again[4] = {0};
        ff = fopen(fpath, "rb");
        assert(ff && fread(again, 1, 4, ff) == 4 && fclose(ff) == 0 && memcmp(again, flipped, 4) == 0);
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_valid, ca_pem, 5);
        poll_sync(bsvc, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == 0 && bcat_cache_dir_valid(dest_v));

        // b) a declared file missing: content, downloaded again
        assert(remove(fpath) == 0);
        assert(!bcat_cache_dir_valid(dest_v));
        poll_sync(bsvc, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == 0 && bcat_cache_dir_valid(dest_v));

        // c) a valid cache is left alone (no download: a server that would fail changes nothing)
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_404, ca_pem, 5);
        poll_sync(bsvc, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == 0 && bcat_cache_dir_valid(dest_v));
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_valid, ca_pem, 5);
#ifndef _WIN32
        // d) a symlink where a declared file is: refused by the loader, not a damaged copy - no download over it
        assert(remove(fpath) == 0);
        assert(symlink(mpath, fpath) == 0);
        poll_sync(bsvc, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
        char lnk[PATH_MAX];
        ssize_t ln = readlink(fpath, lnk, sizeof lnk - 1);
        assert(ln > 0 && !bcat_cache_dir_valid(dest_v));  // (the symlink is still there: nothing was downloaded)
        assert(remove(fpath) == 0);
        ff = fopen(fpath, "wb");
        assert(ff && fwrite(orig, 1, 4, ff) == 4 && fclose(ff) == 0 && bcat_cache_dir_valid(dest_v));

        // e) a file that can't be opened (permissions): the machine's, not the cache's - no download over it
        if (geteuid() != 0) {
            assert(chmod(fpath, 0) == 0);
            poll_sync(bsvc, &st, &rc);
            assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
            assert(chmod(fpath, 0644) == 0 && bcat_cache_dir_valid(dest_v));  // (the same files, back: valid, untouched)
            printf("[test] 20e. unreadable file reported, not downloaded over (non-root)\n");
        } else {
            printf("[test] 20e. permission case SKIPPED (running as root: chmod 0 does not stop open)\n");
        }
#endif
        printf("[test] 20. invalid = content only: MD5 mismatch and a missing file heal; valid cache, symlink and unreadable file are left alone passed\n");
    }

    // 15. Valid local cache reused without network download (point at 404 server to prove zero network call)
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_404, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_v, false) == NEXTENDO_BCAT_CACHED);
    poll_sync(bsvc, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);
    printf("[test] 15. valid local cache reused without network request passed\n");

    // 18. Scarlet Title ID fetches /api/bcat/0100a3d008c5c000
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_valid, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_SCARLET, dest_s, false) == NEXTENDO_BCAT_OK);
    bcat_set_title_id(NEXTENDO_BCAT_TITLE_SCARLET);
    bcat_set_cache_dir(dest_s);
    poll_sync(bsvc, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);
    printf("[test] 18. Scarlet & Violet distinct Title IDs passed\n");

    // 2. HTTP 204 No Content -> fail-closed (0x147a)
    char dest_204[PATH_MAX];
    snprintf(dest_204, sizeof dest_204, "%s/case204", work_dir);
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_204, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_204, false) == NEXTENDO_BCAT_NO_BUNDLE);
    bcat_set_title_id(NEXTENDO_BCAT_TITLE_VIOLET);
    bcat_set_cache_dir(dest_204);
    poll_sync(bsvc, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_NO_CACHE);
    printf("[test] 2. HTTP 204 fail-closed (0x147a) passed\n");

    // 3. HTTP 404 Not Found -> fail-closed (0x147a)
    char dest_404[PATH_MAX];
    snprintf(dest_404, sizeof dest_404, "%s/case404", work_dir);
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_404, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_404, false) == NEXTENDO_BCAT_NO_BUNDLE);
    bcat_set_cache_dir(dest_404);
    poll_sync(bsvc, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_NO_CACHE);
    printf("[test] 3. HTTP 404 fail-closed (0x147a) passed\n");

    // 4. Untrusted TLS certificate -> NEXTENDO_BCAT_ERR_TLS
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_untrusted, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_tmp, false) == NEXTENDO_BCAT_ERR_TLS);
    printf("[test] 4. untrusted TLS cert rejected passed\n");

#ifdef _WIN32
    // Windows ROOT CA store validation via crypt32.dll (CertOpenSystemStoreA("ROOT") -> OpenSSL X509_STORE)
    {
        int ncerts = nextendo_bcat_test_windows_root_store(NULL, 0);
        assert(ncerts > 10);
        // Untrusted self-signed cert must still be rejected when using ONLY the real Windows ROOT store
        assert(nextendo_bcat_test_windows_root_store("127.0.0.1", port_untrusted) == -2);
        // Optional live public TLS-only handshake probe (no credentials/HTTP sent; skips only if offline -3)
        int pub_rc = nextendo_bcat_test_windows_root_store("github.com", 443);
        assert(pub_rc > 10 || pub_rc == -3);
        printf("[test] HIGH-4 (Windows). crypt32.dll ROOT store loaded %d CAs, rejected untrusted loopback, public TLS probe=%s passed\n",
               ncerts, pub_rc > 0 ? "verified-ok" : "skipped-offline");
    }
#endif

    // 5. Timeout -> NEXTENDO_BCAT_ERR_NET
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_timeout, ca_pem, 1);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_tmp, false) == NEXTENDO_BCAT_ERR_NET);
    printf("[test] 5. HTTPS timeout handled cleanly passed\n");

    // 6. Corrupt ZIP over HTTPS -> NEXTENDO_BCAT_ERR_ZIP
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_corrupt, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_tmp, false) == NEXTENDO_BCAT_ERR_ZIP);
    printf("[test] 6. corrupt ZIP rejected passed\n");

    // HIGH-3 + A2-INFO-1: Malformed HTTP framing (10 sequential malformed responses from port_http_bad) + valid chunked
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_http_bad, ca_pem, 5);
    for (int m = 0; m < 10; m++) {
        NextendoBcatStatus hs = nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_tmp, true);
        assert(hs == NEXTENDO_BCAT_ERR_NET || hs == NEXTENDO_BCAT_ERR_LIMIT);
    }
    char dest_chk[PATH_MAX];
    snprintf(dest_chk, sizeof dest_chk, "%s/chunked_ok", work_dir);
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_chunked_ok, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_chk, false) == NEXTENDO_BCAT_OK);
    assert(bcat_cache_dir_valid(dest_chk));
    printf("[test] HIGH-3 + A2-INFO-1. strict HTTP/1.1 framing (10 malformed rejected + valid chunked accepted) passed\n");

    // 14. Previous valid cache preserved on failed force_refresh
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_corrupt, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_v, true) == NEXTENDO_BCAT_ERR_ZIP);
    bcat_set_cache_dir(dest_v);
    poll_sync(bsvc, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);
    printf("[test] 14. previous valid cache preserved on refresh failure passed\n");

    // 7-12 + MEDIUM-1 + MEDIUM-2: ZIP, LFH & DEFLATE security fixtures
    struct { const char *file; NextendoBcatStatus want; const char *label; } cases[] = {
        {"bad_crc.zip", NEXTENDO_BCAT_ERR_CRC, "7. invalid CRC"},
        {"traversal_dotdot.zip", NEXTENDO_BCAT_ERR_SECURITY, "8a. path traversal (..)"},
        {"traversal_abs.zip", NEXTENDO_BCAT_ERR_SECURITY, "8b. path traversal (absolute)"},
        {"traversal_backslash.zip", NEXTENDO_BCAT_ERR_SECURITY, "8c. path traversal (backslash)"},
        {"symlink.zip", NEXTENDO_BCAT_ERR_SECURITY, "9. symlink entry"},
        {"zip_bomb.zip", NEXTENDO_BCAT_ERR_LIMIT, "10. ZIP bomb"},
        {"invalid_name_root.zip", NEXTENDO_BCAT_ERR_SECURITY, "11a. root-level file"},
        {"invalid_name_dot.zip", NEXTENDO_BCAT_ERR_SECURITY, "11b. trailing dot filename"},
        {"invalid_name_nested.zip", NEXTENDO_BCAT_ERR_SECURITY, "11c. nested subdirectory"},
        {"oversized_file.zip", NEXTENDO_BCAT_ERR_LIMIT, "12. oversized file"},
        {"shared_lfh.zip", NEXTENDO_BCAT_ERR_ZIP, "M1a. 50 entries sharing 1 LFH"},
        {"lfh_name_diff.zip", NEXTENDO_BCAT_ERR_ZIP, "M1b. LFH name != CD name"},
        {"lfh_size_diff.zip", NEXTENDO_BCAT_ERR_ZIP, "M1c. LFH size != CD size"},
        {"overlapping.zip", NEXTENDO_BCAT_ERR_ZIP, "M1d. overlapping LFH ranges"},
        {"bad_disk_count.zip", NEXTENDO_BCAT_ERR_ZIP, "M1e. entries_on_disk != total_entries"},
        {"cd_trailing.zip", NEXTENDO_BCAT_ERR_ZIP, "M1f. Central Directory trailing junk"},
        {"deflate_incomplete.zip", NEXTENDO_BCAT_ERR_ZIP, "M2a. incomplete Huffman tree"},
        {"deflate_trailing.zip", NEXTENDO_BCAT_ERR_ZIP, "M2b. trailing bytes after DEFLATE final block"},
    };
    nextendo_bcat_set_test_limits(256 * 1024, 64 * 1024, 128 * 1024);
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        char fp[PATH_MAX];
        snprintf(fp, sizeof fp, "%s/%s", fix_dir, cases[i].file);
        size_t zlen = 0;
        uint8_t *zbuf = read_bin(fp, &zlen);
        NextendoBcatStatus got = nextendo_bcat_install_zip(zbuf, zlen, dest_v);
        if (got != cases[i].want) {
            fprintf(stderr, "FAIL %s: expected %s, got %s\n", cases[i].label,
                    nextendo_bcat_status_name(cases[i].want), nextendo_bcat_status_name(got));
            return 1;
        }
        free(zbuf);
        assert(bcat_cache_dir_valid(dest_v));
    }
    nextendo_bcat_set_test_limits(0, 0, 0);
    printf("[test] 7-12 + MEDIUM-1 + MEDIUM-2 (18 ZIP/LFH/DEFLATE cases) passed\n");

    // HIGH-1: Symlink dest_dir (POSIX), symlink parent (POSIX), and '..' in dest_dir rejected
    size_t vzlen = 0;
    char vzpath[PATH_MAX];
    snprintf(vzpath, sizeof vzpath, "%s/valid.zip", fix_dir);
    uint8_t *vzbuf = read_bin(vzpath, &vzlen);

    char dotdot_dest[PATH_MAX];
    snprintf(dotdot_dest, sizeof dotdot_dest, "%s/sub/../escape", work_dir);
#ifndef _WIN32
    char sym_dest[PATH_MAX], sym_parent[PATH_MAX], under_sym[PATH_MAX];
    snprintf(sym_dest, sizeof sym_dest, "%s/sym_dest", work_dir);
    snprintf(sym_parent, sizeof sym_parent, "%s/sym_parent", work_dir);
    snprintf(under_sym, sizeof under_sym, "%s/child", sym_parent);
    assert(symlink(dest_v, sym_dest) == 0);
    assert(symlink(work_dir, sym_parent) == 0);
    assert(nextendo_bcat_install_zip(vzbuf, vzlen, sym_dest) == NEXTENDO_BCAT_ERR_SECURITY);
    assert(nextendo_bcat_install_zip(vzbuf, vzlen, under_sym) == NEXTENDO_BCAT_ERR_SECURITY);
    unlink(sym_dest);
    unlink(sym_parent);
#endif
    assert(nextendo_bcat_install_zip(vzbuf, vzlen, dotdot_dest) == NEXTENDO_BCAT_ERR_SECURITY);
    printf("[test] HIGH-1. symlink/parent (POSIX) and '..' path rejected passed\n");

    // MEDIUM-3: Corrupted / empty / symlink manifest is NOT treated as valid local cache
    char bad_cache[PATH_MAX], bad_man[PATH_MAX];
    snprintf(bad_cache, sizeof bad_cache, "%s/bad_local", work_dir);
    assert(test_mkdir(bad_cache) == 0);
    snprintf(bad_man, sizeof bad_man, "%s/%s", bad_cache, BCAT_MANIFEST_FILENAME);
    FILE *mf = fopen(bad_man, "wb");
    assert(mf && fwrite("corrupt line without fields\n", 1, 28, mf) == 28 && fclose(mf) == 0);
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_404, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, bad_cache, false) == NEXTENDO_BCAT_NO_BUNDLE);
    printf("[test] MEDIUM-3. invalid local manifest is not treated as valid cache passed\n");

    // MEDIUM-4: Fault injection at all 5 staging/swap stages + crash recovery of .bak & cleanup of .tmp
    NextendoBcatTestFault faults[] = {
        NB_FAULT_STAGE_MKDIR, NB_FAULT_FILE_WRITE, NB_FAULT_STAGE_VALIDATE,
        NB_FAULT_BACKUP_RENAME, NB_FAULT_SWAP_RENAME
    };
    for (size_t i = 0; i < sizeof faults / sizeof *faults; i++) {
        nextendo_bcat_set_test_fault(faults[i]);
        assert(nextendo_bcat_install_zip(vzbuf, vzlen, dest_v) == NEXTENDO_BCAT_ERR_IO);
        nextendo_bcat_set_test_fault(NB_FAULT_NONE);
        assert(bcat_cache_dir_valid(dest_v));
        assert(count_siblings(work_dir, "violet.tmp.") == 0);
        assert(count_siblings(work_dir, "violet.bak.") == 0);
    }
    // Simulate crash between rename(dest, bak) and rename(stage, dest) + orphaned .tmp dir
    char fake_bak[PATH_MAX], fake_tmp[PATH_MAX];
    snprintf(fake_bak, sizeof fake_bak, "%s.bak.99999.1", dest_v);
    snprintf(fake_tmp, sizeof fake_tmp, "%s.tmp.99999.1", dest_v);
    assert(rename(dest_v, fake_bak) == 0);
    assert(test_mkdir(fake_tmp) == 0);
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_404, ca_pem, 5);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_v, false) == NEXTENDO_BCAT_CACHED);
    assert(bcat_cache_dir_valid(dest_v));
    assert(count_siblings(work_dir, "violet.tmp.") == 0);
    assert(count_siblings(work_dir, "violet.bak.") == 0);
    printf("[test] MEDIUM-4. 5 fault-injection stages + crash .bak recovery & .tmp cleanup passed\n");

    // HIGH-2: Concurrent install serialization (4 threads x 20 installs -> 0 errors!)
    char race_dest[PATH_MAX];
    snprintf(race_dest, sizeof race_dest, "%s/conc_dest", work_dir);
    ConcArg ca[4];
    pthread_t cth[4];
    for (int i = 0; i < 4; i++) {
        ca[i] = (ConcArg){vzbuf, vzlen, race_dest, 0, 0};
        assert(pthread_create(&cth[i], NULL, conc_install_worker, &ca[i]) == 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(cth[i], NULL);
        assert(ca[i].ok == 20 && ca[i].err == 0);
    }
    assert(bcat_cache_dir_valid(race_dest));
    assert(count_siblings(work_dir, "conc_dest.tmp.") == 0);
    assert(count_siblings(work_dir, "conc_dest.bak.") == 0);
    // A2-HIGH-1: POSIX high-fd (> 1024) + EINTR resilience, and cross-platform fast ECONNREFUSED (select+exceptfds on Win)
    {
#ifndef _WIN32
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 1200) {
            rl.rlim_cur = (rl.rlim_max >= 1200) ? 1200 : rl.rlim_max;
            (void)setrlimit(RLIMIT_NOFILE, &rl);
        }
        int fds[1100];
        int nfds = 0;
        for (int i = 0; i < 1100; i++) {
            int fd = open("/dev/null", O_RDONLY);
            if (fd < 0) break;
            fds[nfds++] = fd;
        }
        assert(nfds > 1030 && fds[nfds - 1] > 1024);
        char dest_hfd[PATH_MAX];
        snprintf(dest_hfd, sizeof dest_hfd, "%s/highfd", work_dir);
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_valid, ca_pem, 5);
        assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_hfd, false) == NEXTENDO_BCAT_OK);
        assert(bcat_cache_dir_valid(dest_hfd));
        for (int i = 0; i < nfds; i++) close(fds[i]);
#endif

        // Immediate ECONNREFUSED must fail fast (< 2500 ms, not 5000 ms deadline; on Windows exercises exceptfds + SO_ERROR)
        nextendo_bcat_set_test_endpoint("127.0.0.1", 1, ca_pem, 5);
        int64_t t0 = now_ms();
        assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_tmp, true) == NEXTENDO_BCAT_ERR_NET);
        assert(now_ms() - t0 < 2500);

#ifndef _WIN32
        // EINTR during poll() wait must not fail early or reset monotonic deadline
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = sigusr1_noop;
        sigaction(SIGUSR1, &sa, NULL);
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_timeout, ca_pem, 1);
        EintrArg ea = { pthread_self() };
        pthread_t eth;
        assert(pthread_create(&eth, NULL, eintr_sender, &ea) == 0);
        int64_t t1 = now_ms();
        assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_tmp, true) == NEXTENDO_BCAT_ERR_NET);
        int64_t dt = now_ms() - t1;
        pthread_join(eth, NULL);
        assert(dt >= 800 && dt < 3000);
#endif
        printf("[test] A2-HIGH-1. non-blocking connect fast ECONNREFUSED (+ POSIX poll fd>1024 & EINTR) passed\n");
    }

    // A2-MEDIUM-2: Slow download on dest_slow must NOT block independent install on dest_indep
    {
        char dest_slow[PATH_MAX], dest_indep[PATH_MAX];
        snprintf(dest_slow, sizeof dest_slow, "%s/slow_dest", work_dir);
        snprintf(dest_indep, sizeof dest_indep, "%s/indep_dest", work_dir);
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_timeout, ca_pem, 2);
        SlowFetchArg sfa = { dest_slow, NEXTENDO_BCAT_OK };
        pthread_t sth;
        assert(pthread_create(&sth, NULL, slow_fetch_thread, &sfa) == 0);
        test_sleep_ms(150);
        int64_t t0 = now_ms();
        assert(nextendo_bcat_install_zip(vzbuf, vzlen, dest_indep) == NEXTENDO_BCAT_OK);
        int64_t dt = now_ms() - t0;
        assert(dt < 500);
        assert(bcat_cache_dir_valid(dest_indep));
        pthread_join(sth, NULL);
        assert(sfa.out == NEXTENDO_BCAT_ERR_NET);
        printf("[test] A2-MEDIUM-2. per-dest lock: slow download did not block independent install (%lld ms) passed\n",
               (long long)dt);
    }

    // A2-MEDIUM-3: Synchronized commit gate blocks install on toggle OFF / cancel right before rename,
    // atomic net_enabled hammer, and UNC / Win32 device prefix rejection
    {
        char dest_gate[PATH_MAX];
        snprintf(dest_gate, sizeof dest_gate, "%s/gate_off", work_dir);
        net_set_enabled(true);
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_valid, ca_pem, 5);
        nextendo_bcat_set_test_before_commit_cb(before_commit_turn_off);
        assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_gate, false) == NEXTENDO_BCAT_OFFLINE);
        nextendo_bcat_set_test_before_commit_cb(NULL);
        assert(!bcat_cache_dir_valid(dest_gate));
        assert(count_siblings(work_dir, "gate_off.tmp.") == 0);

        char dest_gate_c[PATH_MAX];
        snprintf(dest_gate_c, sizeof dest_gate_c, "%s/gate_cancel", work_dir);
        net_set_enabled(true);
        __atomic_store_n(&g_cancel_commit_flag, 0, __ATOMIC_RELEASE);
        nextendo_bcat_set_test_before_commit_cb(before_commit_cancel);
        assert(nextendo_bcat_fetch_ex(NEXTENDO_BCAT_TITLE_VIOLET, dest_gate_c, false, &g_cancel_commit_flag) ==
               NEXTENDO_BCAT_CANCELLED);
        nextendo_bcat_set_test_before_commit_cb(NULL);
        assert(!bcat_cache_dir_valid(dest_gate_c));
        assert(count_siblings(work_dir, "gate_cancel.tmp.") == 0);

        // Concurrent atomic net_enabled read/write hammer
        pthread_t h1, h2;
        assert(pthread_create(&h1, NULL, net_toggle_hammer, NULL) == 0);
        assert(pthread_create(&h2, NULL, net_toggle_hammer, NULL) == 0);
        pthread_join(h1, NULL);
        pthread_join(h2, NULL);
        net_set_enabled(true);

        // UNC & Win32 device prefix checks
        assert(nextendo_bcat_path_is_unc_or_device("\\\\server\\share\\bcat"));
        assert(nextendo_bcat_path_is_unc_or_device("//server/share/bcat"));
        assert(nextendo_bcat_path_is_unc_or_device("\\\\?\\C:\\bcat"));
        assert(nextendo_bcat_path_is_unc_or_device("\\\\.\\PhysicalDrive0"));
        assert(nextendo_bcat_path_is_unc_or_device("C:relative\\bcat"));
        assert(!nextendo_bcat_path_is_unc_or_device("C:\\bcat\\01008f6008c5e000"));
        assert(!nextendo_bcat_path_is_unc_or_device("bcat/01008f6008c5e000"));
        assert(!nextendo_bcat_path_is_unc_or_device("/tmp/bcat"));
        printf("[test] A2-MEDIUM-3. commit gate (toggle OFF/cancel), atomic net_enabled, and UNC/device rejection passed\n");
    }

    // A2-LOW-1: Offline .bak recovery (valid .bak restored with net OFF; corrupt .bak cleaned up) + 1 handle/sync
    {
        char fake_bak2[PATH_MAX], fake_tmp2[PATH_MAX];
        snprintf(fake_bak2, sizeof fake_bak2, "%s.bak.77777.1", dest_v);
        snprintf(fake_tmp2, sizeof fake_tmp2, "%s.tmp.77777.1", dest_v);
        assert(rename(dest_v, fake_bak2) == 0);
        assert(test_mkdir(fake_tmp2) == 0);
        net_set_enabled(false);  // OFFLINE!
        bcat_set_cache_dir(dest_v);
        Service *sto2 = call_svc(creator, 1, NULL, 0, NULL, 0).objects[0];
        char dlist[64];
        memset(dlist, 0, sizeof dlist);
        IpcResp er = call_svc(sto2, 10, NULL, 0, dlist, sizeof dlist);
        assert(er.result == 0 && *(int32_t *)er.data == 2);
        close_svc(sto2);
        assert(bcat_cache_dir_valid(dest_v));
        assert(count_siblings(work_dir, "violet.tmp.") == 0);
        assert(count_siblings(work_dir, "violet.bak.") == 0);

        // Corrupt .bak when dest missing is safely cleaned up on offline storage enumeration
        char bad_bak_dir[PATH_MAX], bad_bak_sib[PATH_MAX];
        snprintf(bad_bak_dir, sizeof bad_bak_dir, "%s/orphan_bad", work_dir);
        snprintf(bad_bak_sib, sizeof bad_bak_sib, "%s.bak.66666.1", bad_bak_dir);
        assert(test_mkdir(bad_bak_sib) == 0);
        bcat_set_cache_dir(bad_bak_dir);
        Service *sto3 = call_svc(creator, 1, NULL, 0, NULL, 0).objects[0];
        IpcResp er3 = call_svc(sto3, 10, NULL, 0, dlist, sizeof dlist);
        assert(er3.result == 0 && *(int32_t *)er3.data == 0);
        close_svc(sto3);
        assert(!bcat_cache_dir_valid(bad_bak_dir));
        assert(count_siblings(work_dir, "orphan_bad.bak.") == 0);
        net_set_enabled(true);
        printf("[test] A2-LOW-1. offline .bak recovery and corrupt .bak cleanup passed\n");
    }

    // A2-MEDIUM-1 + A2-INFO-1: GetEvent, 1 handle/sync, CancelSyncDeliveryCacheRequest (cmd 10200),
    // early close, bcat_test_reset(), spawn failure, cmd 10101 async, and 2 concurrent IPC syncs
    {
        // 1) cmd 10101 (RequestSyncDeliveryCacheWithDirectoryName) async fetch (existing dir + missing dir)
        char dest_dir_sync[PATH_MAX];
        snprintf(dest_dir_sync, sizeof dest_dir_sync, "%s/ipc_dir_sync", work_dir);
        bcat_set_title_id(NEXTENDO_BCAT_TITLE_VIOLET);
        bcat_set_cache_dir(dest_dir_sync);
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_valid, ca_pem, 5);
        char darg[BCAT_NAME_SIZE];
        memset(darg, 0, sizeof darg);
        snprintf(darg, sizeof darg, "raid");
        uint32_t h_before = g_next_h;
        IpcResp r10101 = call_svc(bsvc, 10101, darg, sizeof darg, NULL, 0);
        assert(r10101.result == 0 && r10101.nobjects == 1);
        assert(g_next_h - h_before == 1);  // A2-LOW-1: exactly 1 readable handle allocated (0 leaked write handle!)
        Service *p10101 = r10101.objects[0];
        IpcResp evr = call_svc(p10101, 0, NULL, 0, NULL, 0);
        assert(evr.result == 0 && evr.ncopy == 1);
        KObject *ev_obj = handle_get(evr.copy_handles[0]);
        assert(ev_obj != NULL);
        uint8_t impl[0x200];
        for (int i = 0; i < 500; i++) {
            memset(impl, 0, sizeof impl);
            assert(call_svc(p10101, 1, NULL, 0, impl, sizeof impl).result == 0);
            memcpy(&st, impl, 4); memcpy(&rc, impl + 4, 4);
            if (st == BCAT_PROGRESS_DONE) break;
            test_sleep_ms(10);
        }
        assert(st == BCAT_PROGRESS_DONE && rc == 0 && ev_is_signaled(ev_obj));
        close_svc(p10101);

        // Missing directory via cmd 10101 -> 0x47a
        memset(darg, 0, sizeof darg);
        snprintf(darg, sizeof darg, "nonexistent_dir");
        IpcResp rmiss = call_svc(bsvc, 10101, darg, sizeof darg, NULL, 0);
        assert(rmiss.result == 0 && rmiss.nobjects == 1);
        Service *pmiss = rmiss.objects[0];
        memset(impl, 0, sizeof impl);
        assert(call_svc(pmiss, 1, NULL, 0, impl, sizeof impl).result == 0);
        memcpy(&st, impl, 4); memcpy(&rc, impl + 4, 4);
        assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_FAILED_OPEN_ENTITY);
        close_svc(pmiss);

        // 2) CancelSyncDeliveryCacheRequest (cmd 10200) aborts active worker fast with BCAT_RESULT_CANCELLED
        char dest_cancel[PATH_MAX];
        snprintf(dest_cancel, sizeof dest_cancel, "%s/ipc_cancel", work_dir);
        bcat_set_cache_dir(dest_cancel);
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_timeout, ca_pem, 5);
        int64_t tc0 = now_ms();
        IpcResp rc_req = call_svc(bsvc, 10100, NULL, 0, NULL, 0);
        assert(rc_req.result == 0 && rc_req.nobjects == 1);
        Service *pcancel = rc_req.objects[0];
        IpcResp evc = call_svc(pcancel, 0, NULL, 0, NULL, 0);
        KObject *evc_obj = handle_get(evc.copy_handles[0]);
        assert(evc_obj != NULL && !ev_is_signaled(evc_obj));
        test_sleep_ms(50);
        assert(call_svc(bsvc, 10200, NULL, 0, NULL, 0).result == 0);
        for (int i = 0; i < 200; i++) {
            memset(impl, 0, sizeof impl);
            assert(call_svc(pcancel, 1, NULL, 0, impl, sizeof impl).result == 0);
            memcpy(&st, impl, 4); memcpy(&rc, impl + 4, 4);
            if (st == BCAT_PROGRESS_DONE) break;
            test_sleep_ms(10);
        }
        assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_CANCELLED && ev_is_signaled(evc_obj));
        assert(now_ms() - tc0 < 1000);
        close_svc(pcancel);

        // 3) Early close of IDeliveryCacheProgressService + bcat_test_reset() drains active worker (0 residual)
        IpcResp r_rst = call_svc(bsvc, 10100, NULL, 0, NULL, 0);
        assert(r_rst.result == 0 && r_rst.nobjects == 1);
        Service *prst = r_rst.objects[0];
        IpcResp evrst = call_svc(prst, 0, NULL, 0, NULL, 0);
        KObject *evrst_obj = handle_get(evrst.copy_handles[0]);
        close_svc(prst);  // early close while worker is still active!
        bcat_test_reset();
        assert(bcat_test_active_worker_count() == 0);
        assert(!ev_is_signaled(evrst_obj));  // old boot event must NOT be signaled after reset!
        bcat_set_title_id(NEXTENDO_BCAT_TITLE_VIOLET);

        // 4) pthread_create failure path -> Done with BCAT_RESULT_IO_ERROR (never hangs)
        bcat_test_set_spawn_fail(true);
        poll_sync(bsvc, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
        bcat_test_set_spawn_fail(false);

        // 5) Two simultaneous IPC RequestSyncDeliveryCache calls on the same empty dest_dir
        char dest_ipc2[PATH_MAX];
        snprintf(dest_ipc2, sizeof dest_ipc2, "%s/ipc_two", work_dir);
        bcat_set_cache_dir(dest_ipc2);
        nextendo_bcat_set_test_endpoint("127.0.0.1", port_valid, ca_pem, 5);
        Service *pA = call_svc(bsvc, 10100, NULL, 0, NULL, 0).objects[0];
        Service *pB = call_svc(bsvc, 10100, NULL, 0, NULL, 0).objects[0];
        uint32_t stA = 0, rcA = 0, stB = 0, rcB = 0;
        for (int i = 0; i < 500; i++) {
            memset(impl, 0, sizeof impl);
            call_svc(pA, 1, NULL, 0, impl, sizeof impl);
            memcpy(&stA, impl, 4); memcpy(&rcA, impl + 4, 4);
            memset(impl, 0, sizeof impl);
            call_svc(pB, 1, NULL, 0, impl, sizeof impl);
            memcpy(&stB, impl, 4); memcpy(&rcB, impl + 4, 4);
            if (stA == BCAT_PROGRESS_DONE && stB == BCAT_PROGRESS_DONE) break;
            test_sleep_ms(10);
        }
        assert(stA == BCAT_PROGRESS_DONE && rcA == 0);
        assert(stB == BCAT_PROGRESS_DONE && rcB == 0);
        close_svc(pA);
        close_svc(pB);
        assert(bcat_test_active_worker_count() == 0);
        printf("[test] A2-MEDIUM-1 + A2-INFO-1. GetEvent, 1 handle/sync, Cancel(10200), early close, reset, spawn fail, cmd 10101, 2 concurrent IPC passed\n");
    }

    // A3-MEDIUM-1: Overlong path (40x >= PATH_MAX), boundary lengths, path alias mutual exclusion, and token ownership
    {
        assert(nextendo_bcat_test_active_dest_slots() == 0);

        // 1) 40x overlong paths (>= PATH_MAX) must never leak a destination-lock slot
        char *overlong = malloc(PATH_MAX + 128);
        assert(overlong != NULL);
        overlong[0] = '/';
        memset(overlong + 1, 'a', PATH_MAX + 63);
        overlong[PATH_MAX + 64] = '\0';
        for (int i = 0; i < 40; i++) {
            assert(nextendo_bcat_install_zip(vzbuf, vzlen, overlong) == NEXTENDO_BCAT_ERR_SECURITY);
            assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, overlong, true) == NEXTENDO_BCAT_ERR_SECURITY);
        }
        assert(nextendo_bcat_test_active_dest_slots() == 0);
        free(overlong);

        // 2) Boundary lengths around PATH_MAX - 64
        char bnd_at[PATH_MAX], bnd_below[PATH_MAX], norm_out[PATH_MAX];
        bnd_at[0] = '/';
        memset(bnd_at + 1, 'b', PATH_MAX - 65);
        bnd_at[PATH_MAX - 64] = '\0';  // len == PATH_MAX - 64 -> rejected
        assert(strlen(bnd_at) == PATH_MAX - 64);
        assert(!nextendo_bcat_test_normalize_dest_key(bnd_at, norm_out, sizeof norm_out, false));

        bnd_below[0] = '/';
        memset(bnd_below + 1, 'b', PATH_MAX - 66);
        bnd_below[PATH_MAX - 65] = '\0';  // len == PATH_MAX - 65 -> accepted
        assert(strlen(bnd_below) == PATH_MAX - 65);
        assert(nextendo_bcat_test_normalize_dest_key(bnd_below, norm_out, sizeof norm_out, false));
        assert(strcmp(norm_out, bnd_below) == 0);

        // 3) POSIX & Windows path alias normalization
        char cwd[PATH_MAX], abs_alias[PATH_MAX], k1[PATH_MAX], k2[PATH_MAX], k3[PATH_MAX], k4[PATH_MAX];
        assert(test_getcwd(cwd, sizeof cwd) != NULL);
        snprintf(abs_alias, sizeof abs_alias, "%s/bcat/01008F6008C5E000", cwd);
#ifdef _WIN32
        const bool native_win = true;
#else
        const bool native_win = false;
#endif
        assert(nextendo_bcat_test_normalize_dest_key("bcat/01008F6008C5E000", k1, sizeof k1, native_win));
        assert(nextendo_bcat_test_normalize_dest_key("./bcat/01008F6008C5E000", k2, sizeof k2, native_win));
        assert(nextendo_bcat_test_normalize_dest_key("bcat//01008F6008C5E000", k3, sizeof k3, native_win));
        assert(nextendo_bcat_test_normalize_dest_key(abs_alias, k4, sizeof k4, native_win));
        assert(!strcmp(k1, k2) && !strcmp(k1, k3) && !strcmp(k1, k4));

        char wk1[PATH_MAX], wk2[PATH_MAX], wk3[PATH_MAX];
        assert(nextendo_bcat_test_normalize_dest_key("C:\\bcat\\01008F6008C5E000", wk1, sizeof wk1, true));
        assert(nextendo_bcat_test_normalize_dest_key("c:/bcat//01008f6008c5e000", wk2, sizeof wk2, true));
        assert(nextendo_bcat_test_normalize_dest_key("C:\\.\\bcat\\.\\01008F6008C5E000", wk3, sizeof wk3, true));
        assert(!strcmp(wk1, wk2) && !strcmp(wk1, wk3));
        assert(!nextendo_bcat_test_normalize_dest_key("\\\\server\\share\\bcat", wk1, sizeof wk1, true));
        assert(!nextendo_bcat_test_normalize_dest_key("\\\\?\\C:\\bcat", wk1, sizeof wk1, true));
        assert(!nextendo_bcat_test_normalize_dest_key("C:rel\\bcat", wk1, sizeof wk1, true));
        assert(!nextendo_bcat_test_normalize_dest_key("C:\\bcat\\..\\evil", wk1, sizeof wk1, true));

        // 4) Concurrency mutual exclusion across path aliases + independent destination freedom + wrong token safety
        uint64_t tok1 = 0;
        assert(nextendo_bcat_test_dest_acquire("bcat/01008F6008C5E000", NULL, false, &tok1) == NEXTENDO_BCAT_OK);
        assert(tok1 != 0 && nextendo_bcat_test_active_dest_slots() == 1);
        // Releasing a wrong token must NOT release Worker 1's slot
        nextendo_bcat_test_dest_release(tok1 + 999);
        assert(nextendo_bcat_test_active_dest_slots() == 1);

        // Different destination acquires & releases immediately
        uint64_t tok_other = 0;
        int64_t t_ind = now_ms();
        assert(nextendo_bcat_test_dest_acquire("bcat/other_dest", NULL, false, &tok_other) == NEXTENDO_BCAT_OK);
        assert(now_ms() - t_ind < 50 && nextendo_bcat_test_active_dest_slots() == 2);
        nextendo_bcat_test_dest_release(tok_other);
        assert(nextendo_bcat_test_active_dest_slots() == 1);

        // Alias worker on ./bcat//01008F6008C5E000 MUST block until tok1 is released
        int in_cs = 1, overlap = 0;
        AliasLockArg ala = { "./bcat//01008F6008C5E000", NULL, &in_cs, &overlap, 0, NEXTENDO_BCAT_ERR_IO };
        pthread_t al_th;
        int64_t t_start = now_ms();
        assert(pthread_create(&al_th, NULL, alias_lock_worker, &ala) == 0);
        test_sleep_ms(150);
        __atomic_sub_fetch(&in_cs, 1, __ATOMIC_SEQ_CST);
        int64_t t_rel = now_ms();
        nextendo_bcat_test_dest_release(tok1);
        pthread_join(al_th, NULL);
        assert(ala.st == NEXTENDO_BCAT_OK && overlap == 0 && ala.enter_ms >= t_rel - 2 && (t_rel - t_start) >= 120);
        assert(nextendo_bcat_test_active_dest_slots() == 0);

        // 5) Cancel while waiting on aliased destination
        uint64_t tok_c = 0;
        assert(nextendo_bcat_test_dest_acquire("bcat/wait_cancel", NULL, false, &tok_c) == NEXTENDO_BCAT_OK);
        volatile int cflag = 0;
        int dummy_cs = 0, dummy_ov = 0;
        AliasLockArg cala = { "./bcat//wait_cancel", &cflag, &dummy_cs, &dummy_ov, 0, NEXTENDO_BCAT_OK };
        pthread_t c_th;
        assert(pthread_create(&c_th, NULL, alias_lock_worker, &cala) == 0);
        test_sleep_ms(60);
        __atomic_store_n(&cflag, 1, __ATOMIC_RELEASE);
        pthread_join(c_th, NULL);
        assert(cala.st == NEXTENDO_BCAT_CANCELLED);
        assert(nextendo_bcat_test_active_dest_slots() == 1);
        nextendo_bcat_test_dest_release(tok_c);
        assert(nextendo_bcat_test_active_dest_slots() == 0);

        // Valid install still succeeds cleanly after 40x overlong rejections
        char dest_after[PATH_MAX];
        snprintf(dest_after, sizeof dest_after, "%s/after_overlong", work_dir);
        assert(nextendo_bcat_install_zip(vzbuf, vzlen, dest_after) == NEXTENDO_BCAT_OK);
        assert(bcat_cache_dir_valid(dest_after));
        assert(nextendo_bcat_test_active_dest_slots() == 0);
        printf("[test] A3-MEDIUM-1. 40x overlong path (0 slot leaks), boundary lengths, path alias mutual exclusion, and token ownership passed\n");
    }

    free(vzbuf);

    // 17. Toggle turned OFF during game lifecycle (mid-flight abort with latency bound < 1000 ms)
    net_set_enabled(true);
    nextendo_bcat_set_test_endpoint("127.0.0.1", port_timeout, ca_pem, 5);
    int64_t toff0 = now_ms();
    pthread_t th;
    assert(pthread_create(&th, NULL, toggle_off_worker, NULL) == 0);
    NextendoBcatStatus mid = nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_tmp, true);
    int64_t toff_dt = now_ms() - toff0;
    pthread_join(th, NULL);
    assert(!net_is_enabled());
    assert(mid == NEXTENDO_BCAT_OFFLINE);
    assert(toff_dt < 1000);
    assert(nextendo_bcat_fetch(NEXTENDO_BCAT_TITLE_VIOLET, dest_tmp, true) == NEXTENDO_BCAT_OFFLINE);
    poll_sync(bsvc, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_INTERNET_DENIED);
    printf("[test] 17. toggle OFF mid-lifecycle aborts cleanly in %lld ms (NEXTENDO_BCAT_OFFLINE) passed\n",
           (long long)toff_dt);

    close_svc(bsvc);
    close_svc(creator);
    nextendo_bcat_set_test_endpoint(NULL, 0, NULL, 0);
    free(ca_pem);
    printf("[test] ALL Nextendo BCAT downloader + audit security tests passed\n");
    return 0;
}
