// LARECOMP_NEXTENDO_EXPERIMENT=npln-reference only: network-config's CA as the roots of Scarlet/Violet's gRPC.
//
// Why (Violet 4.0.0, main build 709BFD66...; 2026-12-03 abort 0x2f6202 / 2002-6065): gRPC's ComputePemRootCerts
// (f_70001f61f4) looks, in order, at (1) the config variable grpc_default_ssl_roots_file_path, (2) an override callback
// (a null global, 0x70046ef268: nothing in this executable sets it), (3) the system roots - the built-in certificates
// 1, 2, 1000, 1011, 1012, 1013, 1033 one by one, stopping at the first without a DER (f_70001f6a90; 1 is Removed here)
// - then (4) fopen("/usr/share/grpc/roots.pem"), which the console's nn::fs aborts on (no mount name). The CA must not
// pose as a Nintendo built-in certificate, so it goes in at (1), the route gRPC itself offers:
// - the variable is read by getenv of its upper-cased name (f_700028ea94 reaches toupper and the game's PLT getenv,
//   0x700343c780: an indirect branch through the GOT, so rt_dispatch -> dispatch_miss, where hle_override entries are
//   looked up before the recompiled function). The SDK's getenv (musl, 0x700858d540) reads the guest's own environ,
//   which nothing fills: host environment variables never reach it. So the game's getenv is routed here for that one
//   name, everything else falls through to the SDK's. (A runtime-side override: no regeneration, GAMELIB_ID unchanged.)
// - grpc_load_file opens the path with fopen -> nn::fs, which needs "<mount>:/...". Violet mounts no SD card (no
//   MountSdCard import); it mounts its RomFS as "data" (nn::fs::MountRom("data", ...), f_70011e3a40). So the file is a
//   RomFS file: a layer of fs.c's own (cache/nextendo_grpc/romfs) the RomFS index adds like a mod's new file. The CA
//   is published to the runtime by the start screen before the game starts, and the index is built at the first RomFS
//   open, long before gRPC runs (the 2026-12-03 log: lines 35-36, then 107; gRPC at 806).
// - grpc_load_file(path, add_null_terminator=1): the file holds the PEM exactly; gRPC adds the terminator.
// Verification is untouched: the PEM is a trust anchor for the game's own OpenSSL, which still checks the chain and
// the host name of the original (Nintendo) target. Off (offline, other profiles, no CA): no layer, no override, and the
// file from an earlier run is removed - the game sees what it saw before.
#include "nextendo_grpc_roots.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../hle.h"
#include "net_common.h"
#include "nextendo_experiment.h"

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_BINARY
#define O_BINARY 0
#endif
#ifdef _WIN32
#include <direct.h>
#define NGR_MKDIR(p) _mkdir(p)
#define lstat stat  // (no links to follow there)
#else
#define NGR_MKDIR(p) mkdir(p, 0700)
#endif

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_ready;  // the layer holds this run's file
static char g_staged_file[1024];  // tracked so ngr_clear() can remove it on disable

bool ngr_active(void) {
    if (nxe_profile() != NXE_NPLN_REFERENCE || !net_is_enabled() || !nxe_network_active()) return false;
    char *pem = malloc(65536);
    bool ok = pem && nxe_copy_ca(pem, 65536) && strstr(pem, "-----BEGIN CERTIFICATE-----");
    free(pem);
    return ok;
}

static bool mkdirs(const char *path) {  // every directory of path (its last part excluded)
    char p[1200];
    if (snprintf(p, sizeof p, "%s", path) >= (int)sizeof p) return false;
    for (char *s = p + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        if (NGR_MKDIR(p) != 0 && errno != EEXIST) return false;
        struct stat sb;
        if (lstat(p, &sb) != 0 || !S_ISDIR(sb.st_mode)) return false;  // (not through a link or a file)
        *s = '/';
    }
    return true;
}

static void remove_own_file(const char *path) {
    struct stat sb;
    if (lstat(path, &sb) == 0 && S_ISREG(sb.st_mode)) unlink(path);
}

bool ngr_prepare_layer(const char *root, char *layer_out, size_t cap) {
    char layer[1100], file[1200], tmp[1240];
    if (snprintf(layer, sizeof layer, "%s%s%s", root && *root ? root : "", root && *root ? "/" : "", NGR_LAYER_ROOT) >=
            (int)sizeof layer ||
        snprintf(file, sizeof file, "%s/%s", layer, NGR_REL_PATH) >= (int)sizeof file ||
        snprintf(tmp, sizeof tmp, "%s.%ld.tmp", file, (long)getpid()) >= (int)sizeof tmp)
        return false;
    pthread_mutex_lock(&g_lock);
    g_ready = false;
    if (!ngr_active()) {
        remove_own_file(file);
        pthread_mutex_unlock(&g_lock);
        return false;
    }
    char *pem = malloc(65536);
    bool ok = pem && nxe_copy_ca(pem, 65536) && mkdirs(file) && strlen(layer) < cap;
    if (ok) {
        struct stat sb;
        if (lstat(file, &sb) == 0 && !S_ISREG(sb.st_mode)) ok = false;  // (never write through what is not ours)
    }
    if (ok) {
        int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_BINARY, 0600);
        size_t n = strlen(pem);
        ok = fd >= 0 && write(fd, pem, n) == (ssize_t)n;
        if (fd >= 0 && close(fd) != 0) ok = false;
        if (ok) {
#ifdef _WIN32
            remove_own_file(file);  // (rename does not replace an existing file there)
#endif
            ok = rename(tmp, file) == 0;
        }
        if (!ok) unlink(tmp);
    }
    if (ok) {
        snprintf(layer_out, cap, "%s", layer);
        snprintf(g_staged_file, sizeof g_staged_file, "%s", file);
        g_ready = true;
        LOG("[nextendo-exp] gRPC roots: network-config CA (%zu bytes) offered as %s through %s; no built-in certificate "
            "changed, verification unchanged\n", strlen(pem), NGR_GUEST_PATH, NGR_ENV_NAME);
    } else {
        remove_own_file(file);
        g_staged_file[0] = 0;
        LOG("[nextendo-exp] gRPC roots: the CA file could not be prepared; the game's own lookup runs as before\n");
    }
    if (pem) free(pem);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

void ngr_clear(void) {
    pthread_mutex_lock(&g_lock);
    g_ready = false;
    if (g_staged_file[0]) {
        remove_own_file(g_staged_file);
        g_staged_file[0] = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

const char *ngr_getenv_value(const char *name) {
    if (!name || strcmp(name, NGR_ENV_NAME)) return NULL;
    if (!ngr_active()) return NULL;
    pthread_mutex_lock(&g_lock);
    bool ready = g_ready;
    pthread_mutex_unlock(&g_lock);
    return ready ? NGR_GUEST_PATH : NULL;
}

// ---- the game's getenv (guest code reads host memory directly: the returned string stays valid for the process)
static uint64_t g_getenv_addr;
static void ngr_getenv_hook(Cpu *c) {
    const char *v = ngr_getenv_value((const char *)(uintptr_t)c->x[0]);
    if (v) {
        static bool logged;
        if (!__atomic_exchange_n(&logged, true, __ATOMIC_RELAXED))
            LOG("[nextendo-exp] gRPC roots: the game asked for %s; answered with the RomFS path\n", NGR_ENV_NAME);
        c->x[0] = (uint64_t)(uintptr_t)v;
        return;
    }
    GuestFn f = dispatch_lookup(g_getenv_addr);
    if (!f) {  // (checked when installed: cannot happen)
        c->x[0] = 0;
        return;
    }
    __attribute__((musttail)) return f(c);
}

void ngr_install_getenv_hook(void) {
    if (!ngr_active()) return;
    uint64_t a = loader_find_symbol("getenv");
    if (!a || !dispatch_lookup(a)) {
        LOG("[nextendo-exp] gRPC roots: the game's getenv was not found; %s not offered\n", NGR_ENV_NAME);
        return;
    }
    g_getenv_addr = a;
    hle_override(a, ngr_getenv_hook, "getenv (nextendo gRPC roots)");
}
