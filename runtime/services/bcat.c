// Local validated BCAT delivery-cache service (bcat:u / bcat:s / bcat:a / bcat:m).
//
// Contract (verified against Violet 4.0.0 exefs/sdk CMIF proxies and main's BCAT loaders):
// - IServiceCreator:
//     cmd 0: CreateBcatService -> IBcatService
//     cmd 1: CreateDeliveryCacheStorageService -> IDeliveryCacheStorageService
//     cmd 2: CreateDeliveryCacheStorageServiceWithApplicationId(u64 app_id) -> IDeliveryCacheStorageService
// - IBcatService:
//     cmd 10100: RequestSyncDeliveryCache -> IDeliveryCacheProgressService
//     cmd 10101: RequestSyncDeliveryCacheWithDirectoryName(DirectoryName[32] inline) -> IDeliveryCacheProgressService
//     cmd 10200: CancelSyncDeliveryCacheRequest -> 0
//     cmd 20100: RequestSyncDeliveryCacheWithApplicationId(u32 flags @ +0, u64 app_id @ +8) -> IDeliveryCacheProgressService
//     cmd 20101: RequestSyncDeliveryCacheWithApplicationIdAndDirectoryName(dir[32] @ +0, u32 flags @ +32, u64 app_id @ +40)
//                -> IDeliveryCacheProgressService
//     cmd 20300: GetDeliveryCacheStorageUpdateNotifier(u64 app_id @ +0) -> INotifierService
// - IDeliveryCacheProgressService:
//     cmd 0: GetEvent -> copy handle (signaled KEvent)
//     cmd 1: GetImpl(out_buf 0x200) -> +0 status (9 = Done), +4 nn::Result, rest zeroed
// - IDeliveryCacheStorageService:
//     cmd 0: CreateFileService -> IDeliveryCacheFileService
//     cmd 1: CreateDirectoryService -> IDeliveryCacheDirectoryService
//     cmd 10: EnumerateDeliveryCacheDirectory -> out i32 count + out_buf DirectoryName[32][]
// - IDeliveryCacheDirectoryService:
//     cmd 0: Open(DirectoryName[32] inline) -> 0 / 0x27a / 0x47a / 0xc7a / 0x1907a
//     cmd 1: Read -> out i32 count + out_buf DeliveryCacheDirectoryEntry[0x38][]
//     cmd 2: GetCount -> out i32 count
// - IDeliveryCacheFileService:
//     cmd 0: Open(DirectoryName[32] + FileName[32] inline) -> 0 / 0x27a / 0x47a / 0xc7a / 0x1907a
//     cmd 1: Read(i64 offset inline) -> out u64 bytes_read + out_buf
//     cmd 2: GetSize -> out i64 size
//     cmd 3: GetDigest -> out u8[16] MD5
//
// Sync completes Done (9) with ResultSuccess (0) ONLY when networking is enabled (net_is_enabled()) AND a local
// manifest-backed cache passes full structure, symlink/traversal, size, and MD5 verification. Without networking or
// without a valid cache, sync completes Done (9) with a non-zero failure result (fail-closed, never simulated).
// Missing directories/files return 0x47a (2122-0002) ONLY for genuine absence; existing empty directories succeed on
// Open and report count 0; real I/O, truncation, size/MD5 mismatch, or symlink escape return 0x1907a (2122-0200).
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

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#undef IN
#undef OUT
#endif

#include "bcat.h"
#include "net_common.h"
#include "../ipc.h"

_Static_assert(sizeof(BcatDirEntry) == 0x38, "DeliveryCacheDirectoryEntry must be 0x38 bytes");

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_BINARY
#define O_BINARY 0
#endif

// ------------------------------------------------------------------ RFC 1321 MD5 (no external crypto dependency)
typedef struct {
    uint32_t s[4];
    uint64_t bits;
    uint8_t buf[64];
    size_t idx;
} BcatMd5;

static inline uint32_t md5_rotl(uint32_t x, unsigned n) { return (x << n) | (x >> (32u - n)); }

static void md5_transform(uint32_t st[4], const uint8_t blk[64]) {
    static const uint32_t k[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
    };
    static const uint8_t r[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
    };
    uint32_t m[16];
    for (int i = 0; i < 16; i++) {
        m[i] = (uint32_t)blk[i * 4] | ((uint32_t)blk[i * 4 + 1] << 8) | ((uint32_t)blk[i * 4 + 2] << 16) |
               ((uint32_t)blk[i * 4 + 3] << 24);
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    for (unsigned i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5u * i + 1u) & 15u;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3u * i + 5u) & 15u;
        } else {
            f = c ^ (b | ~d);
            g = (7u * i) & 15u;
        }
        uint32_t tmp = d;
        d = c;
        c = b;
        b = b + md5_rotl(a + f + k[i] + m[g], r[i]);
        a = tmp;
    }
    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
}

static void md5_init(BcatMd5 *ctx) {
    ctx->s[0] = 0x67452301u;
    ctx->s[1] = 0xefcdab89u;
    ctx->s[2] = 0x98badcfeu;
    ctx->s[3] = 0x10325476u;
    ctx->bits = 0;
    ctx->idx = 0;
}

static void md5_update(BcatMd5 *ctx, const uint8_t *data, size_t len) {
    ctx->bits += (uint64_t)len * 8ull;
    while (len > 0) {
        size_t take = 64u - ctx->idx;
        if (take > len) take = len;
        memcpy(ctx->buf + ctx->idx, data, take);
        ctx->idx += take;
        data += take;
        len -= take;
        if (ctx->idx == 64u) {
            md5_transform(ctx->s, ctx->buf);
            ctx->idx = 0;
        }
    }
}

static void md5_final(BcatMd5 *ctx, uint8_t out[16]) {
    uint64_t bits = ctx->bits;
    uint8_t pad = 0x80;
    md5_update(ctx, &pad, 1);
    uint8_t zero = 0;
    while (ctx->idx != 56u) md5_update(ctx, &zero, 1);
    uint8_t len_le[8];
    for (int i = 0; i < 8; i++) len_le[i] = (uint8_t)((bits >> (i * 8)) & 0xffu);
    md5_update(ctx, len_le, 8);
    for (int i = 0; i < 4; i++) {
        out[i * 4 + 0] = (uint8_t)(ctx->s[i] & 0xffu);
        out[i * 4 + 1] = (uint8_t)((ctx->s[i] >> 8) & 0xffu);
        out[i * 4 + 2] = (uint8_t)((ctx->s[i] >> 16) & 0xffu);
        out[i * 4 + 3] = (uint8_t)((ctx->s[i] >> 24) & 0xffu);
    }
}

void bcat_md5(const uint8_t *data, size_t len, uint8_t out[16]) {
    BcatMd5 ctx;
    md5_init(&ctx);
    if (data && len) md5_update(&ctx, data, len);
    md5_final(&ctx, out);
}

// ------------------------------------------------------------------ name & config helpers
#ifndef BCAT_PATH_CAP
#ifdef PATH_MAX
#define BCAT_PATH_CAP PATH_MAX
#else
#define BCAT_PATH_CAP 4096
#endif
#endif

typedef enum {
    BCAT_RESOLVE_OK = 0,
    BCAT_RESOLVE_NONE = 1,
    BCAT_RESOLVE_TOO_LONG = 2,
} BcatResolveStatus;

static pthread_mutex_t g_bcat_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_bcat_title_id;
static char g_bcat_override_dir[BCAT_PATH_CAP];
static bool g_bcat_override_too_long;
static BcatFetchHook g_bcat_fetch_hook;
static BcatFetchHookEx g_bcat_fetch_hook_ex;
static BcatRecoverHook g_bcat_recover_hook;
static uint64_t g_bcat_generation = 1;
#ifdef NEXTENDO_BCAT_TESTING
static int g_bcat_test_spawn_fail;
#endif

static void bcat_cancel_and_join_all_workers(void);

void bcat_set_fetch_hook(BcatFetchHook fn) {
    pthread_mutex_lock(&g_bcat_lock);
    g_bcat_fetch_hook = fn;
    pthread_mutex_unlock(&g_bcat_lock);
}

void bcat_set_fetch_hook_ex(BcatFetchHookEx fn) {
    pthread_mutex_lock(&g_bcat_lock);
    g_bcat_fetch_hook_ex = fn;
    pthread_mutex_unlock(&g_bcat_lock);
}

void bcat_set_recover_hook(BcatRecoverHook fn) {
    pthread_mutex_lock(&g_bcat_lock);
    g_bcat_recover_hook = fn;
    pthread_mutex_unlock(&g_bcat_lock);
}

void bcat_set_title_id(uint64_t program_id) {
    pthread_mutex_lock(&g_bcat_lock);
    g_bcat_title_id = program_id;
    pthread_mutex_unlock(&g_bcat_lock);
}

void bcat_set_cache_dir(const char *dir) {
    pthread_mutex_lock(&g_bcat_lock);
    g_bcat_override_too_long = false;
    if (dir && *dir) {
        size_t len = strlen(dir);
        if (len >= sizeof g_bcat_override_dir) {
            g_bcat_override_dir[0] = '\0';
            g_bcat_override_too_long = true;
        } else {
            memcpy(g_bcat_override_dir, dir, len + 1u);
        }
    } else {
        g_bcat_override_dir[0] = '\0';
    }
    pthread_mutex_unlock(&g_bcat_lock);
}

RT_ON_RESET(bcat_reset) {
    __atomic_add_fetch(&g_bcat_generation, 1ull, __ATOMIC_SEQ_CST);
    // (joins the workers: a connect or handshake in progress sees the cancel within a poll interval; a getaddrinfo in
    // progress finishes first - the resolver's own timeout, see nextendo_bcat.c, not measured - so a reboot can wait that long)
    bcat_cancel_and_join_all_workers();
    pthread_mutex_lock(&g_bcat_lock);
    g_bcat_title_id = 0;
    pthread_mutex_unlock(&g_bcat_lock);
}

static BcatResolveStatus bcat_resolve_cache_dir(uint64_t app_id, char *out, size_t cap) {
    out[0] = '\0';
    pthread_mutex_lock(&g_bcat_lock);
    if (g_bcat_override_too_long) {
        pthread_mutex_unlock(&g_bcat_lock);
        return BCAT_RESOLVE_TOO_LONG;
    }
    if (g_bcat_override_dir[0]) {
        size_t len = strlen(g_bcat_override_dir);
        if (len >= cap) {
            pthread_mutex_unlock(&g_bcat_lock);
            return BCAT_RESOLVE_TOO_LONG;
        }
        memcpy(out, g_bcat_override_dir, len + 1u);
        pthread_mutex_unlock(&g_bcat_lock);
        return BCAT_RESOLVE_OK;
    }
    uint64_t tid = app_id ? app_id : g_bcat_title_id;
    pthread_mutex_unlock(&g_bcat_lock);

    const char *env = getenv("LARECOMP_BCAT_DIR");
    if (env && *env) {
        size_t len = strlen(env);
        if (len >= cap) return BCAT_RESOLVE_TOO_LONG;
        memcpy(out, env, len + 1u);
        return BCAT_RESOLVE_OK;
    }
    if (tid) {
        int n = snprintf(out, cap, "bcat/%016llx", (unsigned long long)tid);
        if (n < 0 || (size_t)n >= cap) {
            out[0] = '\0';
            return BCAT_RESOLVE_TOO_LONG;
        }
        return BCAT_RESOLVE_OK;
    }
    return BCAT_RESOLVE_NONE;
}

static bool is_ascii_alnum(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool bcat_dirname_valid(const char raw[BCAT_NAME_SIZE], char out[BCAT_NAME_SIZE]) {
    if (!raw) return false;
    size_t len = 0;
    while (len < BCAT_NAME_SIZE && raw[len] != '\0') len++;
    if (len == 0 || len >= BCAT_NAME_SIZE) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (!is_ascii_alnum(c) && c != '_' && c != '-') return false;
    }
    if (out) {
        memset(out, 0, BCAT_NAME_SIZE);
        memcpy(out, raw, len);
    }
    return true;
}

bool bcat_filename_valid(const char raw[BCAT_NAME_SIZE], char out[BCAT_NAME_SIZE]) {
    if (!raw) return false;
    size_t len = 0;
    while (len < BCAT_NAME_SIZE && raw[len] != '\0') len++;
    if (len == 0 || len >= BCAT_NAME_SIZE) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (!is_ascii_alnum(c) && c != '_' && c != '.') return false;
    }
    // Reject trailing '.' (matches Violet SDK FileName::IsValid f_70080a3614; also rejects "." and "..").
    if (raw[len - 1] == '.') return false;
    if (out) {
        memset(out, 0, BCAT_NAME_SIZE);
        memcpy(out, raw, len);
    }
    return true;
}

static bool bcat_str_dirname_valid(const char *s, size_t len, char out[BCAT_NAME_SIZE]) {
    if (!s || len == 0 || len > BCAT_MAX_NAME_LEN) return false;
    char buf[BCAT_NAME_SIZE];
    memset(buf, 0, sizeof buf);
    memcpy(buf, s, len);
    return bcat_dirname_valid(buf, out);
}

static bool bcat_str_filename_valid(const char *s, size_t len, char out[BCAT_NAME_SIZE]) {
    if (!s || len == 0 || len > BCAT_MAX_NAME_LEN) return false;
    char buf[BCAT_NAME_SIZE];
    memset(buf, 0, sizeof buf);
    memcpy(buf, s, len);
    return bcat_filename_valid(buf, out);
}

static bool bcat_ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_md5_hex(const char *s, size_t len, uint8_t out[16]) {
    if (len != 32) return false;
    for (int i = 0; i < 16; i++) {
        int hi = hex_nibble(s[i * 2]);
        int lo = hex_nibble(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static bool parse_u64_strict(const char *s, size_t len, uint64_t *out) {
    if (len == 0 || len > 20) return false;
    if (len > 1 && s[0] == '0') return false;
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        uint64_t d = (uint64_t)(s[i] - '0');
        if (v > (UINT64_MAX - d) / 10ull) return false;
        v = v * 10ull + d;
    }
    *out = v;
    return true;
}

// ------------------------------------------------------------------ safe host filesystem primitives
typedef enum {
    BCAT_LOAD_OK = 0,
    BCAT_LOAD_NO_CACHE = 1,
    BCAT_LOAD_IO_ERROR = 2,
} BcatLoadStatus;

typedef struct {
    char name[BCAT_NAME_SIZE];
    BcatDirEntry *files;
    uint32_t nfiles;
    uint32_t cap;
} BcatPkgDir;

typedef struct {
    BcatPkgDir *dirs;
    uint32_t ndirs;
    uint32_t cap;
    uint32_t total_entries;
    uint64_t total_bytes;
} BcatPackage;

static void bcat_pkg_free(BcatPackage *pkg) {
    if (!pkg) return;
    for (uint32_t i = 0; i < pkg->ndirs; i++) free(pkg->dirs[i].files);
    free(pkg->dirs);
    memset(pkg, 0, sizeof *pkg);
}

static BcatPkgDir *bcat_pkg_find_dir(const BcatPackage *pkg, const char *name, bool case_insensitive) {
    for (uint32_t i = 0; i < pkg->ndirs; i++) {
        if (case_insensitive ? bcat_ci_eq(pkg->dirs[i].name, name) : !strcmp(pkg->dirs[i].name, name))
            return &pkg->dirs[i];
    }
    return NULL;
}

static const BcatDirEntry *bcat_dir_find_file(const BcatPkgDir *d, const char *name, bool case_insensitive) {
    for (uint32_t i = 0; i < d->nfiles; i++) {
        if (case_insensitive ? bcat_ci_eq(d->files[i].name, name) : !strcmp(d->files[i].name, name))
            return &d->files[i];
    }
    return NULL;
}

static BcatPkgDir *bcat_pkg_get_or_add_dir(BcatPackage *pkg, const char name[BCAT_NAME_SIZE], bool *conflict) {
    *conflict = false;
    BcatPkgDir *existing = bcat_pkg_find_dir(pkg, name, true);
    if (existing) {
        if (strcmp(existing->name, name) != 0) {
            *conflict = true;
            return NULL;
        }
        return existing;
    }
    if (pkg->ndirs >= BCAT_MAX_DIRS) return NULL;
    if (pkg->ndirs == pkg->cap) {
        uint32_t ncap = pkg->cap ? pkg->cap * 2u : 8u;
        if (ncap > BCAT_MAX_DIRS) ncap = BCAT_MAX_DIRS;
        BcatPkgDir *nd = realloc(pkg->dirs, ncap * sizeof *nd);
        if (!nd) return NULL;
        pkg->dirs = nd;
        pkg->cap = ncap;
    }
    BcatPkgDir *d = &pkg->dirs[pkg->ndirs++];
    memset(d, 0, sizeof *d);
    memcpy(d->name, name, BCAT_NAME_SIZE);
    return d;
}

static bool bcat_pkg_add_file(BcatPackage *pkg, BcatPkgDir *d, const char fname[BCAT_NAME_SIZE],
                              uint64_t size, const uint8_t digest[16]) {
    if (d->nfiles >= BCAT_MAX_FILES_PER_DIR) return false;
    if (pkg->total_entries >= BCAT_MAX_TOTAL_ENTRIES) return false;
    if (size > BCAT_MAX_FILE_SIZE) return false;
    if (pkg->total_bytes > BCAT_MAX_TOTAL_SIZE - size) return false;
    if (bcat_dir_find_file(d, fname, true) != NULL) return false;  // duplicate or case collision
    if (d->nfiles == d->cap) {
        uint32_t ncap = d->cap ? d->cap * 2u : 8u;
        if (ncap > BCAT_MAX_FILES_PER_DIR) ncap = BCAT_MAX_FILES_PER_DIR;
        BcatDirEntry *nf = realloc(d->files, ncap * sizeof *nf);
        if (!nf) return false;
        d->files = nf;
        d->cap = ncap;
    }
    BcatDirEntry *e = &d->files[d->nfiles++];
    memset(e, 0, sizeof *e);
    memcpy(e->name, fname, BCAT_NAME_SIZE);
    e->size = (int64_t)size;
    memcpy(e->digest, digest, 16);
    pkg->total_entries++;
    pkg->total_bytes += size;
    return true;
}

// Verify an already-open regular file fd matches expected size & MD5 by streaming every byte.
// fault (optional): set when the check could not be made (fstat or read failed) - as against a file that was read and
// does not match (not regular, wrong size, wrong MD5), which is what a damaged cache looks like.
static bool bcat_verify_fd_integrity_ex(int fd, uint64_t expected_size, const uint8_t expected_md5[16], bool *fault) {
    struct stat sb;
    if (fstat(fd, &sb) != 0) { if (fault) *fault = true; return false; }
    if (!S_ISREG(sb.st_mode)) return false;
    if (sb.st_size < 0 || (uint64_t)sb.st_size != expected_size) return false;

    BcatMd5 md5;
    md5_init(&md5);
    uint8_t buf[16384];
    uint64_t total = 0;
    for (;;) {
        ssize_t n;
#ifdef _WIN32
        n = _read(fd, buf, (unsigned)sizeof buf);
#else
        do {
            n = read(fd, buf, sizeof buf);
        } while (n < 0 && errno == EINTR);
#endif
        if (n < 0) { if (fault) *fault = true; return false; }
        if (n == 0) break;
        total += (uint64_t)n;
        if (total > expected_size) return false;
        md5_update(&md5, buf, (size_t)n);
    }
    if (total != expected_size) return false;
    uint8_t got[16];
    md5_final(&md5, got);
    return memcmp(got, expected_md5, 16) == 0;
}
static bool bcat_verify_fd_integrity(int fd, uint64_t expected_size, const uint8_t expected_md5[16]) {
    return bcat_verify_fd_integrity_ex(fd, expected_size, expected_md5, NULL);
}

#ifndef _WIN32
static bool path_within_root(const char *canon_root, const char *path) {
    char resolved[PATH_MAX];
    if (!realpath(path, resolved)) return false;
    size_t rlen = strlen(canon_root);
    if (rlen == 0) return false;
    if (strncmp(resolved, canon_root, rlen) != 0) return false;
    // Allow exact root match or child under root ('/' boundary, or root itself is "/").
    return resolved[rlen] == '\0' || resolved[rlen] == '/' || (rlen == 1 && canon_root[0] == '/');
}

// Walk every component of `root` without following any symlink (neither parent components nor the final component).
// Supports absolute paths (starting from '/') and relative paths (starting from '.'), as well as '.' and '..'
// components (validating the component before '..' with O_NOFOLLOW first, so "symlink/.." is always rejected).
static BcatLoadStatus bcat_open_root_posix(const char *root, int *out_fd, char canon_root[PATH_MAX]) {
    *out_fd = -1;
    if (!root || !*root) return BCAT_LOAD_NO_CACHE;

    int cur_fd = open(root[0] == '/' ? "/" : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cur_fd < 0) return BCAT_LOAD_IO_ERROR;

    const char *p = root;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);

        if (len == 1 && start[0] == '.') continue;
        if (len >= 256) {
            close(cur_fd);
            return BCAT_LOAD_IO_ERROR;
        }
        char comp[256];
        memcpy(comp, start, len);
        comp[len] = '\0';

        // Inspect with AT_SYMLINK_NOFOLLOW before opening (except "..", which is a directory entry) so we reliably
        // distinguish genuine absence (ENOENT -> NO_CACHE) from symlinks, non-directories, or OS I/O errors across
        // Linux, macOS, and BSD.
        if (!(len == 2 && comp[0] == '.' && comp[1] == '.')) {
            struct stat csb;
            if (fstatat(cur_fd, comp, &csb, AT_SYMLINK_NOFOLLOW) != 0) {
                int e = errno;
                close(cur_fd);
                return (e == ENOENT) ? BCAT_LOAD_NO_CACHE : BCAT_LOAD_IO_ERROR;
            }
            if (S_ISLNK(csb.st_mode) || !S_ISDIR(csb.st_mode)) {
                close(cur_fd);
                return BCAT_LOAD_IO_ERROR;
            }
        }

        int next_fd = openat(cur_fd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(cur_fd);
        if (next_fd < 0) {
            int e = errno;
            return (e == ENOENT) ? BCAT_LOAD_NO_CACHE : BCAT_LOAD_IO_ERROR;
        }
        cur_fd = next_fd;
    }

    // Confirm realpath(root) resolves to the exact same directory inode we opened (guards against TOCTOU swaps).
    struct stat fd_sb, rp_sb;
    if (fstat(cur_fd, &fd_sb) != 0 || !S_ISDIR(fd_sb.st_mode) || !realpath(root, canon_root) ||
        stat(canon_root, &rp_sb) != 0 || fd_sb.st_dev != rp_sb.st_dev || fd_sb.st_ino != rp_sb.st_ino) {
        close(cur_fd);
        return BCAT_LOAD_IO_ERROR;
    }
    *out_fd = cur_fd;
    return BCAT_LOAD_OK;
}

// Probe an unindexed path inside root to distinguish genuine absence (ENOENT) from symlink or OS I/O errors.
static uint32_t bcat_probe_missing_path(const char *root, const char *dir_name, const char *file_name) {
    int rfd = -1;
    char canon_root[PATH_MAX];
    BcatLoadStatus rs = bcat_open_root_posix(root, &rfd, canon_root);
    if (rs == BCAT_LOAD_NO_CACHE) return BCAT_RESULT_FAILED_OPEN_ENTITY;
    if (rs != BCAT_LOAD_OK) return BCAT_RESULT_IO_ERROR;

    struct stat dsb;
    if (fstatat(rfd, dir_name, &dsb, AT_SYMLINK_NOFOLLOW) != 0) {
        int e = errno;
        close(rfd);
        return (e == ENOENT || e == ENOTDIR) ? BCAT_RESULT_FAILED_OPEN_ENTITY : BCAT_RESULT_IO_ERROR;
    }
    if (S_ISLNK(dsb.st_mode) || !S_ISDIR(dsb.st_mode)) {
        close(rfd);
        return BCAT_RESULT_IO_ERROR;
    }
    int dfd = openat(rfd, dir_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(rfd);
    if (dfd < 0) {
        return (errno == ENOENT || errno == ENOTDIR) ? BCAT_RESULT_FAILED_OPEN_ENTITY : BCAT_RESULT_IO_ERROR;
    }
    if (!file_name) {
        close(dfd);
        return BCAT_RESULT_FAILED_OPEN_ENTITY;
    }
    struct stat fsb;
    if (fstatat(dfd, file_name, &fsb, AT_SYMLINK_NOFOLLOW) != 0) {
        int e = errno;
        close(dfd);
        return (e == ENOENT || e == ENOTDIR) ? BCAT_RESULT_FAILED_OPEN_ENTITY : BCAT_RESULT_IO_ERROR;
    }
    close(dfd);
    if (S_ISLNK(fsb.st_mode) || !S_ISREG(fsb.st_mode)) return BCAT_RESULT_IO_ERROR;
    return BCAT_RESULT_FAILED_OPEN_ENTITY;
}
#else
static bool win_is_reparse(const char *path, DWORD *out_attr) {
    DWORD a = GetFileAttributesA(path);
    if (out_attr) *out_attr = a;
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

static bool win_path_within_root(const char *canon_root, const char *path) {
    char resolved[MAX_PATH];
    if (!_fullpath(resolved, path, sizeof resolved)) return false;
    size_t rlen = strlen(canon_root);
    if (rlen == 0) return false;
    if (_strnicmp(resolved, canon_root, rlen) != 0) return false;
    return resolved[rlen] == '\0' || resolved[rlen] == '\\' || resolved[rlen] == '/' ||
           canon_root[rlen - 1] == '\\' || canon_root[rlen - 1] == '/';
}

// Validate every component of `root` on Windows (rejecting reparse points/symlinks/junctions in any parent or final
// component) and resolve the canonical root path.
static BcatLoadStatus win_open_root_check(const char *root, char canon_root[MAX_PATH]) {
    if (!root || !*root) return BCAT_LOAD_NO_CACHE;
    size_t len = strlen(root);
    if (len >= MAX_PATH) return BCAT_LOAD_IO_ERROR;

    char prefix[MAX_PATH];
    size_t i = 0;
    // Skip drive prefix "X:\" or leading separator so we check every directory component beneath it.
    if (len >= 2 && isalpha((unsigned char)root[0]) && root[1] == ':') {
        i = 2;
        while (i < len && (root[i] == '\\' || root[i] == '/')) i++;
    } else if (root[0] == '\\' || root[0] == '/') {
        // Reject UNC paths ("\\server\share") for local BCAT cache root.
        if (len >= 2 && (root[1] == '\\' || root[1] == '/')) return BCAT_LOAD_IO_ERROR;
        i = 1;
    }

    while (i < len) {
        while (i < len && (root[i] == '\\' || root[i] == '/')) i++;
        if (i >= len) break;
        size_t start = i;
        while (i < len && root[i] != '\\' && root[i] != '/') i++;
        size_t clen = i - start;
        if (clen == 1 && root[start] == '.') continue;
        if (clen == 2 && root[start] == '.' && root[start + 1] == '.') continue;

        memcpy(prefix, root, i);
        prefix[i] = '\0';
        DWORD attr = 0;
        if (win_is_reparse(prefix, &attr)) return BCAT_LOAD_IO_ERROR;
        if (attr == INVALID_FILE_ATTRIBUTES) {
            DWORD err = GetLastError();
            return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? BCAT_LOAD_NO_CACHE
                                                                                : BCAT_LOAD_IO_ERROR;
        }
        if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) return BCAT_LOAD_IO_ERROR;
    }

    DWORD rattr = 0;
    if (win_is_reparse(root, &rattr)) return BCAT_LOAD_IO_ERROR;
    if (rattr == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? BCAT_LOAD_NO_CACHE : BCAT_LOAD_IO_ERROR;
    }
    if (!(rattr & FILE_ATTRIBUTE_DIRECTORY)) return BCAT_LOAD_IO_ERROR;
    if (!_fullpath(canon_root, root, MAX_PATH)) return BCAT_LOAD_IO_ERROR;
    return BCAT_LOAD_OK;
}

static uint32_t bcat_probe_missing_path(const char *root, const char *dir_name, const char *file_name) {
    char canon_root[MAX_PATH];
    BcatLoadStatus rs = win_open_root_check(root, canon_root);
    if (rs == BCAT_LOAD_NO_CACHE) return BCAT_RESULT_FAILED_OPEN_ENTITY;
    if (rs != BCAT_LOAD_OK) return BCAT_RESULT_IO_ERROR;

    char dpath[MAX_PATH + 64];
    snprintf(dpath, sizeof dpath, "%s\\%s", canon_root, dir_name);
    DWORD attr = 0;
    if (win_is_reparse(dpath, &attr)) return BCAT_RESULT_IO_ERROR;
    if (attr == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? BCAT_RESULT_FAILED_OPEN_ENTITY
                                                                            : BCAT_RESULT_IO_ERROR;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) return BCAT_RESULT_IO_ERROR;
    if (!file_name) return BCAT_RESULT_FAILED_OPEN_ENTITY;
    char fpath[MAX_PATH + 128];
    snprintf(fpath, sizeof fpath, "%s\\%s", dpath, file_name);
    if (win_is_reparse(fpath, &attr)) return BCAT_RESULT_IO_ERROR;
    if (attr == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? BCAT_RESULT_FAILED_OPEN_ENTITY
                                                                            : BCAT_RESULT_IO_ERROR;
    }
    if (attr & FILE_ATTRIBUTE_DIRECTORY) return BCAT_RESULT_IO_ERROR;
    return BCAT_RESULT_FAILED_OPEN_ENTITY;
}
#endif

// Parse manifest text into pkg (structure, syntax, limits, duplicates).
static bool bcat_parse_manifest(const char *text, size_t len, BcatPackage *pkg) {
    // Reject embedded NUL bytes inside manifest.
    if (memchr(text, '\0', len) != NULL) return false;

    size_t pos = 0;
    while (pos < len) {
        size_t line_start = pos;
        while (pos < len && text[pos] != '\n') pos++;
        size_t line_end = pos;
        if (pos < len && text[pos] == '\n') pos++;
        if (line_end > line_start && text[line_end - 1] == '\r') line_end--;

        size_t llen = line_end - line_start;
        if (llen == 0) continue;
        const char *line = text + line_start;
        if (line[0] == '#') continue;

        // Disallow leading/trailing spaces or tabs and any backslashes.
        if (line[0] == ' ' || line[0] == '\t' || line[llen - 1] == ' ' || line[llen - 1] == '\t') return false;
        if (memchr(line, '\\', llen) != NULL) return false;

        // Check for empty/explicit directory declaration: "<dir>/"
        const char *sp1 = memchr(line, ' ', llen);
        if (!sp1) {
            if (llen < 2 || line[llen - 1] != '/') return false;
            if (memchr(line, '/', llen - 1) != NULL) return false;
            char dname[BCAT_NAME_SIZE];
            if (!bcat_str_dirname_valid(line, llen - 1, dname)) return false;
            if (bcat_pkg_find_dir(pkg, dname, true) != NULL) return false;  // duplicate or case collision
            bool conflict = false;
            if (!bcat_pkg_get_or_add_dir(pkg, dname, &conflict) || conflict) return false;
            continue;
        }

        // File entry: "<dir>/<file> <size> <32_hex_md5>"
        size_t path_len = (size_t)(sp1 - line);
        const char *slash = memchr(line, '/', path_len);
        if (!slash) return false;
        // Must have exactly one '/' in "<dir>/<file>".
        size_t dlen = (size_t)(slash - line);
        size_t flen = path_len - dlen - 1u;
        if (memchr(slash + 1, '/', flen) != NULL) return false;

        char dname[BCAT_NAME_SIZE], fname[BCAT_NAME_SIZE];
        if (!bcat_str_dirname_valid(line, dlen, dname)) return false;
        if (!bcat_str_filename_valid(slash + 1, flen, fname)) return false;

        const char *sz_start = sp1 + 1;
        size_t rem = llen - (size_t)(sz_start - line);
        const char *sp2 = memchr(sz_start, ' ', rem);
        if (!sp2) return false;
        size_t sz_len = (size_t)(sp2 - sz_start);
        const char *md5_start = sp2 + 1;
        size_t md5_len = llen - (size_t)(md5_start - line);
        if (memchr(md5_start, ' ', md5_len) != NULL) return false;

        uint64_t fsize = 0;
        uint8_t digest[16];
        if (!parse_u64_strict(sz_start, sz_len, &fsize)) return false;
        if (!parse_md5_hex(md5_start, md5_len, digest)) return false;

        bool conflict = false;
        BcatPkgDir *d = bcat_pkg_get_or_add_dir(pkg, dname, &conflict);
        if (!d || conflict) return false;
        if (!bcat_pkg_add_file(pkg, d, fname, fsize, digest)) return false;
    }

    // Require at least one declared directory (an empty manifest is invalid, never a valid package).
    return pkg->ndirs > 0;
}

// Load and strictly validate the entire local BCAT cache package at `root`:
// manifest syntax + limits + real directories/files (no symlinks/traversal) + exact size & MD5 for every file.
// BCAT_LOAD_IO_ERROR is every way that fails, so `invalid` (optional) says which: set only when the cache was read and
// its CONTENT is wrong - a manifest that doesn't parse, is oversized or is no regular file; a declared directory or file
// that is missing; a file of the wrong size or MD5. Left false for the rest: a path that is a symlink / reparse point /
// outside the root, a failed open for another reason (permissions, too many files, a sharing violation), a failed
// fstat or read, no memory, a manifest that changed while read. Those are the machine's or an attack's, not a damaged
// copy: the sync reports them and never downloads over the folder.
static BcatLoadStatus bcat_load_package_why(const char *root, BcatPackage *pkg, bool *invalid) {
    if (invalid) *invalid = false;
    memset(pkg, 0, sizeof *pkg);
    if (!root || !*root) return BCAT_LOAD_NO_CACHE;

#ifndef _WIN32
    int rfd = -1;
    char canon_root[PATH_MAX];
    BcatLoadStatus rs = bcat_open_root_posix(root, &rfd, canon_root);
    if (rs != BCAT_LOAD_OK) return rs;

    int mfd = openat(rfd, BCAT_MANIFEST_FILENAME, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (mfd < 0) {
        int e = errno;
        close(rfd);
        return (e == ENOENT) ? BCAT_LOAD_NO_CACHE : BCAT_LOAD_IO_ERROR;
    }
    struct stat msb;
    bool mstat = fstat(mfd, &msb) == 0;
    if (!mstat || !S_ISREG(msb.st_mode) || msb.st_size < 0 || (uint64_t)msb.st_size > BCAT_MAX_MANIFEST_SIZE) {
        if (mstat && invalid) *invalid = true;  // (stat worked: not a regular file, or too big)
        close(mfd);
        close(rfd);
        return BCAT_LOAD_IO_ERROR;
    }
    size_t msz = (size_t)msb.st_size;
    char *mbuf = malloc(msz + 1u);
    if (!mbuf) {
        close(mfd);
        close(rfd);
        return BCAT_LOAD_IO_ERROR;
    }
    size_t mread = 0;
    while (mread < msz) {
        ssize_t n;
        do {
            n = read(mfd, mbuf + mread, msz - mread);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            free(mbuf);
            close(mfd);
            close(rfd);
            return BCAT_LOAD_IO_ERROR;
        }
        mread += (size_t)n;
    }
    mbuf[msz] = '\0';
    // Confirm EOF so manifest growth during read cannot silently truncate parsing.
    char extra = 0;
    ssize_t tail;
    do {
        tail = read(mfd, &extra, 1);
    } while (tail < 0 && errno == EINTR);
    close(mfd);
    if (tail != 0) {
        free(mbuf);
        close(rfd);
        return BCAT_LOAD_IO_ERROR;
    }

    bool parsed = bcat_parse_manifest(mbuf, msz, pkg);
    free(mbuf);
    if (!parsed) {
        if (invalid) *invalid = true;
        bcat_pkg_free(pkg);
        close(rfd);
        return BCAT_LOAD_IO_ERROR;
    }

    // Verify every declared directory and every declared file against disk (no symlinks, within root, exact size + MD5).
    for (uint32_t i = 0; i < pkg->ndirs; i++) {
        const BcatPkgDir *d = &pkg->dirs[i];
        int dfd = openat(rfd, d->name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dfd < 0) {
            if (invalid && (errno == ENOENT || errno == ENOTDIR)) *invalid = true;  // (declared, and not there)
            bcat_pkg_free(pkg);
            close(rfd);
            return BCAT_LOAD_IO_ERROR;
        }
        char dpath[PATH_MAX + BCAT_NAME_SIZE + 2];
        int dn = snprintf(dpath, sizeof dpath, "%s/%s", canon_root, d->name);
        if (dn < 0 || (size_t)dn >= sizeof dpath || !path_within_root(canon_root, dpath)) {
            close(dfd);
            bcat_pkg_free(pkg);
            close(rfd);
            return BCAT_LOAD_IO_ERROR;
        }
        for (uint32_t j = 0; j < d->nfiles; j++) {
            const BcatDirEntry *e = &d->files[j];
            int ffd = openat(dfd, e->name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (ffd < 0) {
                if (invalid && errno == ENOENT) *invalid = true;  // (declared, and not there)
                close(dfd);
                bcat_pkg_free(pkg);
                close(rfd);
                return BCAT_LOAD_IO_ERROR;
            }
            char fpath[PATH_MAX + 2u * BCAT_NAME_SIZE + 4];
            int fn = snprintf(fpath, sizeof fpath, "%s/%s", dpath, e->name);
            bool path_ok = fn >= 0 && (size_t)fn < sizeof fpath && path_within_root(canon_root, fpath);
            bool fault = false;
            bool ok = path_ok && bcat_verify_fd_integrity_ex(ffd, (uint64_t)e->size, e->digest, &fault);
            close(ffd);
            if (!ok) {
                if (invalid && path_ok && !fault) *invalid = true;  // (read, and wrong: size or MD5)
                close(dfd);
                bcat_pkg_free(pkg);
                close(rfd);
                return BCAT_LOAD_IO_ERROR;
            }
        }
        close(dfd);
    }
    close(rfd);
    return BCAT_LOAD_OK;
#else
    char canon_root[MAX_PATH];
    BcatLoadStatus rs = win_open_root_check(root, canon_root);
    if (rs != BCAT_LOAD_OK) return rs;

    char mpath[MAX_PATH + 64];
    snprintf(mpath, sizeof mpath, "%s\\%s", canon_root, BCAT_MANIFEST_FILENAME);
    DWORD mattr = 0;
    if (win_is_reparse(mpath, &mattr)) return BCAT_LOAD_IO_ERROR;
    if (mattr == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? BCAT_LOAD_NO_CACHE : BCAT_LOAD_IO_ERROR;
    }
    if (mattr & FILE_ATTRIBUTE_DIRECTORY) {
        if (invalid) *invalid = true;  // (the manifest is a directory)
        return BCAT_LOAD_IO_ERROR;
    }
    int mfd = _open(mpath, _O_RDONLY | _O_BINARY);
    if (mfd < 0) return BCAT_LOAD_IO_ERROR;
    struct stat msb;
    bool mstat = fstat(mfd, &msb) == 0;
    if (!mstat || !S_ISREG(msb.st_mode) || msb.st_size < 0 || (uint64_t)msb.st_size > BCAT_MAX_MANIFEST_SIZE) {
        if (mstat && invalid) *invalid = true;  // (stat worked: not a regular file, or too big)
        _close(mfd);
        return BCAT_LOAD_IO_ERROR;
    }
    size_t msz = (size_t)msb.st_size;
    char *mbuf = malloc(msz + 1u);
    if (!mbuf) {
        _close(mfd);
        return BCAT_LOAD_IO_ERROR;
    }
    size_t mread = 0;
    while (mread < msz) {
        int n = _read(mfd, mbuf + mread, (unsigned)(msz - mread));
        if (n <= 0) {
            free(mbuf);
            _close(mfd);
            return BCAT_LOAD_IO_ERROR;
        }
        mread += (size_t)n;
    }
    mbuf[msz] = '\0';
    char extra = 0;
    int tail = _read(mfd, &extra, 1);
    _close(mfd);
    if (tail != 0) {
        free(mbuf);
        return BCAT_LOAD_IO_ERROR;
    }

    bool parsed = bcat_parse_manifest(mbuf, msz, pkg);
    free(mbuf);
    if (!parsed) {
        if (invalid) *invalid = true;
        bcat_pkg_free(pkg);
        return BCAT_LOAD_IO_ERROR;
    }

    for (uint32_t i = 0; i < pkg->ndirs; i++) {
        const BcatPkgDir *d = &pkg->dirs[i];
        char dpath[MAX_PATH + 64];
        snprintf(dpath, sizeof dpath, "%s\\%s", canon_root, d->name);
        DWORD dattr = 0;
        bool drep = win_is_reparse(dpath, &dattr);
        DWORD derr = dattr == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
        if (drep || dattr == INVALID_FILE_ATTRIBUTES || !(dattr & FILE_ATTRIBUTE_DIRECTORY) ||
            !win_path_within_root(canon_root, dpath)) {
            // (declared and absent, or there as a file: content; a reparse point, a path outside the root or any
            // other failure to look: not)
            if (invalid && !drep && win_path_within_root(canon_root, dpath) &&
                (dattr == INVALID_FILE_ATTRIBUTES ? (derr == ERROR_FILE_NOT_FOUND || derr == ERROR_PATH_NOT_FOUND)
                                                  : !(dattr & FILE_ATTRIBUTE_DIRECTORY)))
                *invalid = true;
            bcat_pkg_free(pkg);
            return BCAT_LOAD_IO_ERROR;
        }
        for (uint32_t j = 0; j < d->nfiles; j++) {
            const BcatDirEntry *e = &d->files[j];
            char fpath[MAX_PATH + 128];
            snprintf(fpath, sizeof fpath, "%s\\%s", dpath, e->name);
            DWORD fattr = 0;
            bool frep = win_is_reparse(fpath, &fattr);
            DWORD ferr = fattr == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
            if (frep || fattr == INVALID_FILE_ATTRIBUTES || (fattr & FILE_ATTRIBUTE_DIRECTORY) ||
                !win_path_within_root(canon_root, fpath)) {
                if (invalid && !frep && win_path_within_root(canon_root, fpath) &&
                    (fattr == INVALID_FILE_ATTRIBUTES ? (ferr == ERROR_FILE_NOT_FOUND || ferr == ERROR_PATH_NOT_FOUND)
                                                      : (bool)(fattr & FILE_ATTRIBUTE_DIRECTORY)))
                    *invalid = true;  // (declared and absent, or a directory where a file is declared)
                bcat_pkg_free(pkg);
                return BCAT_LOAD_IO_ERROR;
            }
            int ffd = _open(fpath, _O_RDONLY | _O_BINARY);
            if (ffd < 0) {
                if (invalid && errno == ENOENT) *invalid = true;
                bcat_pkg_free(pkg);
                return BCAT_LOAD_IO_ERROR;
            }
            bool fault = false;
            bool ok = bcat_verify_fd_integrity_ex(ffd, (uint64_t)e->size, e->digest, &fault);
            _close(ffd);
            if (!ok) {
                if (invalid && !fault) *invalid = true;  // (read, and wrong: size or MD5)
                bcat_pkg_free(pkg);
                return BCAT_LOAD_IO_ERROR;
            }
        }
    }
    return BCAT_LOAD_OK;
#endif
}

static _Thread_local bool t_bcat_in_recover = false;

static BcatLoadStatus bcat_load_package_inner(const char *root, BcatPackage *pkg) {
    return bcat_load_package_why(root, pkg, NULL);
}

static BcatLoadStatus bcat_load_package_diag(const char *root, BcatPackage *pkg, bool *invalid) {
    BcatLoadStatus ls = bcat_load_package_why(root, pkg, invalid);
    if (ls == BCAT_LOAD_NO_CACHE && !t_bcat_in_recover && root && *root) {
        pthread_mutex_lock(&g_bcat_lock);
        BcatRecoverHook rec = g_bcat_recover_hook;
        pthread_mutex_unlock(&g_bcat_lock);
        if (rec) {
            // Local-only orphan .bak recovery / .tmp cleanup (never touches network; recursion-guarded).
            t_bcat_in_recover = true;
            rec(root);
            t_bcat_in_recover = false;
            ls = bcat_load_package_why(root, pkg, invalid);
        }
    }
    return ls;
}

static BcatLoadStatus bcat_load_package(const char *root, BcatPackage *pkg) {
    return bcat_load_package_diag(root, pkg, NULL);
}

// Safely open a single manifest-verified file and return its open fd (after re-verifying size + MD5).
// Reads always pass an explicit offset (pread on POSIX, _lseeki64 on Windows).
static int bcat_open_verified_file(const char *root, const char *dir_name, const char *file_name,
                                   uint64_t expected_size, const uint8_t expected_md5[16]) {
#ifndef _WIN32
    int rfd = -1;
    char canon_root[PATH_MAX];
    if (bcat_open_root_posix(root, &rfd, canon_root) != BCAT_LOAD_OK) return -1;
    int dfd = openat(rfd, dir_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(rfd);
    if (dfd < 0) return -1;
    int ffd = openat(dfd, file_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(dfd);
    if (ffd < 0) return -1;
    char fpath[PATH_MAX + 2u * BCAT_NAME_SIZE + 4];
    int fn = snprintf(fpath, sizeof fpath, "%s/%s/%s", canon_root, dir_name, file_name);
    if (fn < 0 || (size_t)fn >= sizeof fpath || !path_within_root(canon_root, fpath) ||
        !bcat_verify_fd_integrity(ffd, expected_size, expected_md5)) {
        close(ffd);
        return -1;
    }
    return ffd;
#else
    char canon_root[MAX_PATH];
    if (win_open_root_check(root, canon_root) != BCAT_LOAD_OK) return -1;
    DWORD attr = 0;
    char dpath[MAX_PATH + 64], fpath[MAX_PATH + 128];
    snprintf(dpath, sizeof dpath, "%s\\%s", canon_root, dir_name);
    if (win_is_reparse(dpath, &attr) || attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) ||
        !win_path_within_root(canon_root, dpath))
        return -1;
    snprintf(fpath, sizeof fpath, "%s\\%s", dpath, file_name);
    if (win_is_reparse(fpath, &attr) || attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) ||
        !win_path_within_root(canon_root, fpath))
        return -1;
    int ffd = _open(fpath, _O_RDONLY | _O_BINARY);
    if (ffd < 0) return -1;
    if (!bcat_verify_fd_integrity(ffd, expected_size, expected_md5)) {
        _close(ffd);
        return -1;
    }
    return ffd;
#endif
}

// ------------------------------------------------------------------ IDeliveryCacheProgressService
#define BCAT_PROGRESS_QUEUED 1

typedef struct BcatProgress BcatProgress;
struct BcatProgress {
    pthread_mutex_t lock;
    int refs;
    int cancel_req;        // atomic 0/1: set by CancelSyncDeliveryCacheRequest or bcat_reset()
    int worker_done;       // atomic 0/1: set when worker thread is about to exit
    uint64_t generation;   // boot generation at creation (guards against stale event signaling after reset)
    uint32_t status;
    uint32_t result;
    uint32_t ev_r;
    KEvent *ev;
    uint64_t app_id;
    uint64_t title_id;
    bool has_opt_dir;
    uint32_t fail_rc;      // what a failed download reports: NO_CACHE (nothing there) or IO_ERROR (a cache that failed validation)
    char opt_dir[BCAT_NAME_SIZE];
    char root[BCAT_PATH_CAP];
    BcatFetchHook hook;
    BcatFetchHookEx hook_ex;
    pthread_t thread;
    bool has_thread;
    BcatProgress *next_worker;
};

static pthread_mutex_t g_bcat_workers_lock = PTHREAD_MUTEX_INITIALIZER;
static BcatProgress *g_bcat_workers;

// Allocate a single readable KEvent handle (avoids leaking an unused writable handle slot per sync/notifier).
static KEvent *bcat_create_readable_event(uint32_t *out_r) {
    KEvent *ev = calloc(1, sizeof *ev);
    if (!ev) {
        if (out_r) *out_r = 0;
        return NULL;
    }
    ev->type = KOBJ_EVENT;
    uint32_t r = kernel_new_handle(ev);
    if (out_r) *out_r = r;
    return ev;
}

static void bcat_progress_release(BcatProgress *p) {
    if (!p) return;
    pthread_mutex_lock(&p->lock);
    int left = --p->refs;
    pthread_mutex_unlock(&p->lock);
    if (left == 0) {
        pthread_mutex_destroy(&p->lock);
        free(p);
    }
}

// Reap any already-completed joinable workers without holding g_bcat_workers_lock across pthread_join().
static void bcat_reap_finished_workers(void) {
    BcatProgress *done_list = NULL;
    pthread_mutex_lock(&g_bcat_workers_lock);
    BcatProgress **pp = &g_bcat_workers;
    while (*pp) {
        BcatProgress *cur = *pp;
        if (__atomic_load_n(&cur->worker_done, __ATOMIC_ACQUIRE)) {
            *pp = cur->next_worker;
            cur->next_worker = done_list;
            done_list = cur;
        } else {
            pp = &cur->next_worker;
        }
    }
    pthread_mutex_unlock(&g_bcat_workers_lock);

    while (done_list) {
        BcatProgress *cur = done_list;
        done_list = cur->next_worker;
        if (cur->has_thread) pthread_join(cur->thread, NULL);
        bcat_progress_release(cur);
    }
}

static void bcat_cancel_active_workers(void) {
    pthread_mutex_lock(&g_bcat_workers_lock);
    for (BcatProgress *cur = g_bcat_workers; cur; cur = cur->next_worker) {
        __atomic_store_n(&cur->cancel_req, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_bcat_workers_lock);
}

static void bcat_cancel_and_join_all_workers(void) {
    BcatProgress *to_join = NULL;
    pthread_mutex_lock(&g_bcat_workers_lock);
    for (BcatProgress *cur = g_bcat_workers; cur; cur = cur->next_worker) {
        __atomic_store_n(&cur->cancel_req, 1, __ATOMIC_RELEASE);
    }
    to_join = g_bcat_workers;
    g_bcat_workers = NULL;
    pthread_mutex_unlock(&g_bcat_workers_lock);

    // Join outside all locks so workers can finish and release cleanly with zero deadlock risk.
    while (to_join) {
        BcatProgress *cur = to_join;
        to_join = cur->next_worker;
        if (cur->has_thread) pthread_join(cur->thread, NULL);
        bcat_progress_release(cur);
    }
}

#ifdef NEXTENDO_BCAT_TESTING
void bcat_test_reset(void) {
    bcat_reset();
}

int bcat_test_active_worker_count(void) {
    bcat_reap_finished_workers();
    int n = 0;
    pthread_mutex_lock(&g_bcat_workers_lock);
    for (BcatProgress *cur = g_bcat_workers; cur; cur = cur->next_worker) n++;
    pthread_mutex_unlock(&g_bcat_workers_lock);
    return n;
}

void bcat_test_set_spawn_fail(bool fail) {
    __atomic_store_n(&g_bcat_test_spawn_fail, fail ? 1 : 0, __ATOMIC_RELEASE);
}
#endif

static void bcat_progress_close(Service *s) {
    BcatProgress *p = s->state;
    s->state = NULL;
    bcat_progress_release(p);
    bcat_reap_finished_workers();
}

static void bcat_progress_handler(Service *s, IpcReq *req, IpcResp *resp) {
    BcatProgress *p = s->state;
    if (!p) {
        resp->result = BCAT_RESULT_NOT_OPEN;
        return;
    }
    resp->result = 0;
    switch (req->cmd) {
    case 0:  // GetEvent -> copy handle (KEvent signaled when status == Done)
        resp->copy_handles[resp->ncopy++] = p->ev_r;
        break;
    case 1: {  // GetImpl -> DeliveryCacheProgressImpl (0x200 bytes)
        IpcBuf *b = out_buf(req, 0);
        if (!b || !b->addr || b->size < 0x200) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            break;
        }
        pthread_mutex_lock(&p->lock);
        uint32_t st = p->status;
        uint32_t rc = p->result;
        pthread_mutex_unlock(&p->lock);
        uint8_t *dst = (uint8_t *)(uintptr_t)b->addr;
        memset(dst, 0, 0x200);
        memcpy(dst, &st, 4);
        memcpy(dst + 4, &rc, 4);
        break;
    }
    default:
        LOG("[bcat] IDeliveryCacheProgressService unknown cmd %u\n", req->cmd);
        resp->result = BCAT_RESULT_INVALID_ARGUMENT;
        break;
    }
}

static Service *bcat_new_progress(uint32_t result) {
    BcatProgress *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    pthread_mutex_init(&p->lock, NULL);
    p->refs = 1;
    p->status = BCAT_PROGRESS_DONE;
    p->result = result;
    uint32_t r = 0;
    KEvent *ev = bcat_create_readable_event(&r);
    if (!ev) {
        pthread_mutex_destroy(&p->lock);
        free(p);
        return NULL;
    }
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    pthread_mutex_unlock(&g_klock);
    p->ev_r = r;
    p->ev = ev;
    Service *svc = service_new("IDeliveryCacheProgressService", bcat_progress_handler, p);
    svc->on_close = bcat_progress_close;
    return svc;
}

static const char *bcat_sync_reason(uint32_t rc);  // (below, with the IBcatService)

static void *bcat_async_sync_worker(void *arg) {
    BcatProgress *p = (BcatProgress *)arg;
    uint32_t rc = p->fail_rc ? p->fail_rc : BCAT_RESULT_NO_CACHE;

    if (__atomic_load_n(&p->cancel_req, __ATOMIC_ACQUIRE)) {
        rc = BCAT_RESULT_CANCELLED;
    } else if (!net_is_enabled()) {
        rc = BCAT_RESULT_INTERNET_DENIED;
    } else if (p->title_id && (p->hook_ex || p->hook)) {
        BcatFetchOutcome out = BCAT_FETCH_FAILED;
        if (p->hook_ex) {
            out = p->hook_ex(p->title_id, p->root, &p->cancel_req);
        } else {
            out = p->hook(p->title_id, p->root) ? BCAT_FETCH_OK : BCAT_FETCH_FAILED;
        }
        if (out == BCAT_FETCH_CANCELLED) {
            rc = BCAT_RESULT_CANCELLED;
        } else if (out == BCAT_FETCH_OFFLINE) {
            rc = BCAT_RESULT_INTERNET_DENIED;
        } else if (out == BCAT_FETCH_OK) {
            // Cache was committed atomically before any OFF transition; validate and report consistent result.
            BcatPackage pkg;
            BcatLoadStatus ls = bcat_load_package(p->root, &pkg);
            if (ls == BCAT_LOAD_OK) {
                rc = (p->has_opt_dir && !bcat_pkg_find_dir(&pkg, p->opt_dir, false))
                         ? BCAT_RESULT_FAILED_OPEN_ENTITY
                         : 0;
                bcat_pkg_free(&pkg);
            } else if (ls == BCAT_LOAD_NO_CACHE) {
                rc = BCAT_RESULT_NO_CACHE;
            } else {
                rc = BCAT_RESULT_IO_ERROR;
            }
        } else if (__atomic_load_n(&p->cancel_req, __ATOMIC_ACQUIRE)) {
            rc = BCAT_RESULT_CANCELLED;
        } else if (!net_is_enabled()) {
            rc = BCAT_RESULT_INTERNET_DENIED;
        }
    } else if (!net_is_enabled()) {
        rc = BCAT_RESULT_INTERNET_DENIED;
    }

    pthread_mutex_lock(&p->lock);
    p->result = rc;
    p->status = BCAT_PROGRESS_DONE;
    KEvent *ev = p->ev;
    uint64_t gen = p->generation;
    pthread_mutex_unlock(&p->lock);

    // Never signal an old boot's event into a new boot after bcat_reset().
    if (ev && gen == __atomic_load_n(&g_bcat_generation, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&g_klock);
        kernel_signal(ev);
        pthread_mutex_unlock(&g_klock);
    }
    LOG("[bcat] RequestSyncDeliveryCache (async) -> Done (result 0x%x: %s)\n", rc, bcat_sync_reason(rc));
    __atomic_store_n(&p->worker_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static Service *bcat_start_sync_progress(uint64_t app_id, const char *opt_dir, uint32_t *out_rc, bool *out_async) {
    if (out_async) *out_async = false;
    bcat_reap_finished_workers();
    if (!net_is_enabled()) {
        if (out_rc) *out_rc = BCAT_RESULT_INTERNET_DENIED;
        return bcat_new_progress(BCAT_RESULT_INTERNET_DENIED);
    }
    char root[BCAT_PATH_CAP];
    BcatResolveStatus rstat = bcat_resolve_cache_dir(app_id, root, sizeof root);
    if (rstat == BCAT_RESOLVE_TOO_LONG) {
        if (out_rc) *out_rc = BCAT_RESULT_IO_ERROR;
        return bcat_new_progress(BCAT_RESULT_IO_ERROR);
    }
    if (rstat == BCAT_RESOLVE_NONE) {
        if (out_rc) *out_rc = BCAT_RESULT_NO_CACHE;
        return bcat_new_progress(BCAT_RESULT_NO_CACHE);
    }

    BcatPackage pkg;
    bool invalid = false;
    BcatLoadStatus ls = bcat_load_package_diag(root, &pkg, &invalid);
    if (ls == BCAT_LOAD_OK) {
        uint32_t rc = (opt_dir && !bcat_pkg_find_dir(&pkg, opt_dir, false)) ? BCAT_RESULT_FAILED_OPEN_ENTITY : 0;
        bcat_pkg_free(&pkg);
        if (out_rc) *out_rc = rc;
        return bcat_new_progress(rc);
    }
    // No cache, or one whose CONTENT is wrong (invalid: a manifest that doesn't parse, a declared file missing, a size or
    // MD5 that doesn't match - an interrupted copy, a hand-edited folder): the downloader gets a try, so a damaged cache
    // heals itself instead of staying 0x1907a until the folder is deleted by hand. nextendo_bcat_fetch_ex checks the
    // cache again and replaces it atomically (the damaged one is only dropped once the new one is in place); a failed
    // download reports what this call found, as before. An IO_ERROR that is not that (permissions, a failed read or
    // open, a symlink in the path: see bcat_load_package_why) is reported and the folder left alone - downloading over
    // a cache we merely could not read could replace a good one. A VALID cache is never refreshed here (seed-only: the
    // server gives no version to compare against).
    if (ls == BCAT_LOAD_NO_CACHE || (ls == BCAT_LOAD_IO_ERROR && invalid)) {
        const uint32_t fail_rc = ls == BCAT_LOAD_NO_CACHE ? BCAT_RESULT_NO_CACHE : BCAT_RESULT_IO_ERROR;
        pthread_mutex_lock(&g_bcat_lock);
        uint64_t tid = app_id ? app_id : g_bcat_title_id;
        BcatFetchHook hook = g_bcat_fetch_hook;
        BcatFetchHookEx hook_ex = g_bcat_fetch_hook_ex;
        pthread_mutex_unlock(&g_bcat_lock);
        if ((hook_ex || hook) && tid && net_is_enabled()) {
            BcatProgress *p = calloc(1, sizeof *p);
            if (!p) return NULL;
            pthread_mutex_init(&p->lock, NULL);
            p->refs = 2;  // 1 for Service, 1 for joinable worker registry
            p->generation = __atomic_load_n(&g_bcat_generation, __ATOMIC_ACQUIRE);
            uint32_t r = 0;
            KEvent *ev = bcat_create_readable_event(&r);
            if (!ev) {
                pthread_mutex_destroy(&p->lock);
                free(p);
                return NULL;
            }
            p->status = BCAT_PROGRESS_QUEUED;
            p->result = 0;
            p->ev_r = r;
            p->ev = ev;
            p->app_id = app_id;
            p->title_id = tid;
            p->fail_rc = fail_rc;
            p->hook = hook;
            p->hook_ex = hook_ex;
            snprintf(p->root, sizeof p->root, "%s", root);
            if (opt_dir) {
                p->has_opt_dir = true;
                snprintf(p->opt_dir, sizeof p->opt_dir, "%s", opt_dir);
            }
            Service *svc = service_new("IDeliveryCacheProgressService", bcat_progress_handler, p);
            svc->on_close = bcat_progress_close;

            int spawn_rc = 0;
#ifdef NEXTENDO_BCAT_TESTING
            if (__atomic_load_n(&g_bcat_test_spawn_fail, __ATOMIC_ACQUIRE)) spawn_rc = EAGAIN;
            else
#endif
            {
                pthread_mutex_lock(&g_bcat_workers_lock);
                spawn_rc = pthread_create(&p->thread, NULL, bcat_async_sync_worker, p);
                if (spawn_rc == 0) {
                    p->has_thread = true;
                    p->next_worker = g_bcat_workers;
                    g_bcat_workers = p;
                }
                pthread_mutex_unlock(&g_bcat_workers_lock);
            }
            if (spawn_rc != 0) {
                p->refs = 1;
                p->status = BCAT_PROGRESS_DONE;
                p->result = BCAT_RESULT_IO_ERROR;
                pthread_mutex_lock(&g_klock);
                kernel_signal(ev);
                pthread_mutex_unlock(&g_klock);
                if (out_rc) *out_rc = BCAT_RESULT_IO_ERROR;
                return svc;
            }
            if (out_async) *out_async = true;
            return svc;
        }
        if (out_rc) *out_rc = fail_rc;
        return bcat_new_progress(fail_rc);
    }
    if (out_rc) *out_rc = BCAT_RESULT_IO_ERROR;
    return bcat_new_progress(BCAT_RESULT_IO_ERROR);
}

bool bcat_cache_dir_valid(const char *root) {
    if (!root || !*root) return false;
    BcatPackage pkg;
    if (bcat_load_package_inner(root, &pkg) != BCAT_LOAD_OK) return false;
    bcat_pkg_free(&pkg);
    return true;
}

// ------------------------------------------------------------------ IDeliveryCacheDirectoryService
typedef struct {
    pthread_mutex_t lock;
    uint64_t app_id;
    bool opened;
    uint32_t count;
    BcatDirEntry *entries;
} BcatDirSvc;

static void bcat_dir_close(Service *s) {
    BcatDirSvc *d = s->state;
    if (!d) return;
    pthread_mutex_lock(&d->lock);
    free(d->entries);
    d->entries = NULL;
    d->count = 0;
    d->opened = false;
    pthread_mutex_unlock(&d->lock);
    pthread_mutex_destroy(&d->lock);
    free(d);
    s->state = NULL;
}

static void bcat_dir_handler(Service *s, IpcReq *req, IpcResp *resp) {
    BcatDirSvc *d = s->state;
    if (!d) {
        resp->result = BCAT_RESULT_NOT_OPEN;
        return;
    }
    pthread_mutex_lock(&d->lock);
    switch (req->cmd) {
    case 0: {  // Open(DirectoryName[32] inline)
        if (d->opened) {
            resp->result = BCAT_RESULT_ALREADY_OPEN;
            break;
        }
        char dir_name[BCAT_NAME_SIZE];
        if (!req->data || req->data_size < BCAT_NAME_SIZE || !bcat_dirname_valid((const char *)req->data, dir_name)) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            break;
        }
        char root[BCAT_PATH_CAP];
        BcatResolveStatus rstat = bcat_resolve_cache_dir(d->app_id, root, sizeof root);
        if (rstat == BCAT_RESOLVE_TOO_LONG) {
            resp->result = BCAT_RESULT_IO_ERROR;
            break;
        }
        if (rstat == BCAT_RESOLVE_NONE) {
            resp->result = BCAT_RESULT_FAILED_OPEN_ENTITY;
            break;
        }
        BcatPackage pkg;
        BcatLoadStatus ls = bcat_load_package(root, &pkg);
        if (ls == BCAT_LOAD_IO_ERROR) {
            resp->result = BCAT_RESULT_IO_ERROR;
            break;
        }
        if (ls == BCAT_LOAD_NO_CACHE) {
            resp->result = bcat_probe_missing_path(root, dir_name, NULL);
            break;
        }
        BcatPkgDir *pd = bcat_pkg_find_dir(&pkg, dir_name, false);
        if (!pd) {
            bcat_pkg_free(&pkg);
            resp->result = bcat_probe_missing_path(root, dir_name, NULL);
            break;
        }
        // Existing directory (including an empty directory with nfiles == 0) opens with ResultSuccess.
        BcatDirEntry *copy = NULL;
        if (pd->nfiles > 0) {
            copy = malloc(pd->nfiles * sizeof *copy);
            if (!copy) {
                bcat_pkg_free(&pkg);
                resp->result = BCAT_RESULT_IO_ERROR;
                break;
            }
            memcpy(copy, pd->files, pd->nfiles * sizeof *copy);
        }
        d->entries = copy;
        d->count = pd->nfiles;
        d->opened = true;
        bcat_pkg_free(&pkg);
        resp->result = 0;
        break;
    }
    case 1: {  // Read -> out i32 count, out_buf DeliveryCacheDirectoryEntry[]
        if (!d->opened) {
            resp->result = BCAT_RESULT_NOT_OPEN;
            break;
        }
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size > 0 && !b->addr) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            break;
        }
        uint64_t cap = (b && b->addr) ? (b->size / sizeof(BcatDirEntry)) : 0ull;
        uint32_t n = cap < (uint64_t)d->count ? (uint32_t)cap : d->count;
        if (n > 0) memcpy((void *)(uintptr_t)b->addr, d->entries, n * sizeof(BcatDirEntry));
        OUT(int32_t, 0) = (int32_t)n;
        resp_size(resp, 4);
        resp->result = 0;
        break;
    }
    case 2: {  // GetCount -> out i32 count
        if (!d->opened) {
            resp->result = BCAT_RESULT_NOT_OPEN;
            break;
        }
        OUT(int32_t, 0) = (int32_t)d->count;
        resp_size(resp, 4);
        resp->result = 0;
        break;
    }
    default:
        LOG("[bcat] IDeliveryCacheDirectoryService unknown cmd %u\n", req->cmd);
        resp->result = BCAT_RESULT_INVALID_ARGUMENT;
        break;
    }
    pthread_mutex_unlock(&d->lock);
}

// ------------------------------------------------------------------ IDeliveryCacheFileService
typedef struct {
    pthread_mutex_t lock;
    uint64_t app_id;
    bool opened;
    int fd;
    int64_t size;
    uint8_t digest[16];
} BcatFileSvc;

static void bcat_file_close(Service *s) {
    BcatFileSvc *f = s->state;
    if (!f) return;
    pthread_mutex_lock(&f->lock);
    if (f->fd >= 0) {
#ifdef _WIN32
        _close(f->fd);
#else
        close(f->fd);
#endif
        f->fd = -1;
    }
    f->opened = false;
    pthread_mutex_unlock(&f->lock);
    pthread_mutex_destroy(&f->lock);
    free(f);
    s->state = NULL;
}

static void bcat_file_handler(Service *s, IpcReq *req, IpcResp *resp) {
    BcatFileSvc *f = s->state;
    if (!f) {
        resp->result = BCAT_RESULT_NOT_OPEN;
        return;
    }
    pthread_mutex_lock(&f->lock);
    switch (req->cmd) {
    case 0: {  // Open(DirectoryName[32], FileName[32] inline)
        if (f->opened) {
            resp->result = BCAT_RESULT_ALREADY_OPEN;
            break;
        }
        char dir_name[BCAT_NAME_SIZE], file_name[BCAT_NAME_SIZE];
        if (!req->data || req->data_size < 2u * BCAT_NAME_SIZE ||
            !bcat_dirname_valid((const char *)req->data, dir_name) ||
            !bcat_filename_valid((const char *)req->data + BCAT_NAME_SIZE, file_name)) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            break;
        }
        char root[BCAT_PATH_CAP];
        BcatResolveStatus rstat = bcat_resolve_cache_dir(f->app_id, root, sizeof root);
        if (rstat == BCAT_RESOLVE_TOO_LONG) {
            resp->result = BCAT_RESULT_IO_ERROR;
            break;
        }
        if (rstat == BCAT_RESOLVE_NONE) {
            resp->result = BCAT_RESULT_FAILED_OPEN_ENTITY;
            break;
        }
        BcatPackage pkg;
        BcatLoadStatus ls = bcat_load_package(root, &pkg);
        if (ls == BCAT_LOAD_IO_ERROR) {
            resp->result = BCAT_RESULT_IO_ERROR;
            break;
        }
        if (ls == BCAT_LOAD_NO_CACHE) {
            resp->result = bcat_probe_missing_path(root, dir_name, file_name);
            break;
        }
        BcatPkgDir *pd = bcat_pkg_find_dir(&pkg, dir_name, false);
        const BcatDirEntry *ent = pd ? bcat_dir_find_file(pd, file_name, false) : NULL;
        if (!ent) {
            bcat_pkg_free(&pkg);
            resp->result = bcat_probe_missing_path(root, dir_name, file_name);
            break;
        }
        int64_t expected_size = ent->size;
        uint8_t expected_md5[16];
        memcpy(expected_md5, ent->digest, 16);
        bcat_pkg_free(&pkg);

        int fd = bcat_open_verified_file(root, dir_name, file_name, (uint64_t)expected_size, expected_md5);
        if (fd < 0) {
            resp->result = BCAT_RESULT_IO_ERROR;
            break;
        }
        f->fd = fd;
        f->size = expected_size;
        memcpy(f->digest, expected_md5, 16);
        f->opened = true;
        resp->result = 0;
        break;
    }
    case 1: {  // Read(i64 offset inline) -> out u64 bytes_read, out_buf
        if (!f->opened || f->fd < 0) {
            resp->result = BCAT_RESULT_NOT_OPEN;
            break;
        }
        if (!req->data || req->data_size < 8) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            break;
        }
        int64_t off = IN(int64_t, 0);
        if (off < 0) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            break;
        }
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size > 0 && !b->addr) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            break;
        }
        // Detect truncation or file-size tampering that happened after Open.
        struct stat sb;
        if (fstat(f->fd, &sb) != 0 || !S_ISREG(sb.st_mode) || (int64_t)sb.st_size != f->size) {
            resp->result = BCAT_RESULT_IO_ERROR;
            break;
        }
        if (off >= f->size || !b || b->size == 0) {
            uint64_t zero = 0;
            memcpy(resp->data, &zero, sizeof zero);
            resp_size(resp, 8);
            resp->result = 0;
            break;
        }
        uint64_t avail = (uint64_t)(f->size - off);
        uint64_t want = b->size < avail ? b->size : avail;
        uint8_t *dst = (uint8_t *)(uintptr_t)b->addr;
        uint64_t done = 0;
        bool io_ok = true;
#ifdef _WIN32
        if (_lseeki64(f->fd, off, SEEK_SET) != off) io_ok = false;
        while (io_ok && done < want) {
            unsigned chunk = (want - done) > 0x40000000ull ? 0x40000000u : (unsigned)(want - done);
            int n = _read(f->fd, dst + done, chunk);
            if (n <= 0) {
                io_ok = false;
                break;
            }
            done += (uint64_t)n;
        }
#else
        while (done < want) {
            ssize_t n;
            do {
                n = pread(f->fd, dst + done, (size_t)(want - done), (off_t)(off + (int64_t)done));
            } while (n < 0 && errno == EINTR);
            if (n <= 0) {
                io_ok = false;
                break;
            }
            done += (uint64_t)n;
        }
#endif
        if (!io_ok || done != want) {
            resp->result = BCAT_RESULT_IO_ERROR;
            break;
        }
        memcpy(resp->data, &done, sizeof done);
        resp_size(resp, 8);
        resp->result = 0;
        break;
    }
    case 2: {  // GetSize -> out i64 size
        if (!f->opened) {
            resp->result = BCAT_RESULT_NOT_OPEN;
            break;
        }
        memcpy(resp->data, &f->size, sizeof f->size);
        resp_size(resp, 8);
        resp->result = 0;
        break;
    }
    case 3: {  // GetDigest -> out u8[16] MD5
        if (!f->opened) {
            resp->result = BCAT_RESULT_NOT_OPEN;
            break;
        }
        memcpy(resp->data, f->digest, 16);
        resp_size(resp, 16);
        resp->result = 0;
        break;
    }
    default:
        LOG("[bcat] IDeliveryCacheFileService unknown cmd %u\n", req->cmd);
        resp->result = BCAT_RESULT_INVALID_ARGUMENT;
        break;
    }
    pthread_mutex_unlock(&f->lock);
}

// ------------------------------------------------------------------ IDeliveryCacheStorageService
typedef struct {
    uint64_t app_id;
} BcatStorageSvc;

static void bcat_storage_close(Service *s) {
    free(s->state);
    s->state = NULL;
}

static void bcat_storage_handler(Service *s, IpcReq *req, IpcResp *resp) {
    BcatStorageSvc *st = s->state;
    if (!st) {
        resp->result = BCAT_RESULT_NOT_OPEN;
        return;
    }
    switch (req->cmd) {
    case 0: {  // CreateFileService
        BcatFileSvc *f = calloc(1, sizeof *f);
        if (!f) {
            resp->result = BCAT_RESULT_IO_ERROR;
            return;
        }
        pthread_mutex_init(&f->lock, NULL);
        f->app_id = st->app_id;
        f->fd = -1;
        Service *svc = service_new("IDeliveryCacheFileService", bcat_file_handler, f);
        svc->on_close = bcat_file_close;
        ipc_return_object(resp, svc);
        resp->result = 0;
        break;
    }
    case 1: {  // CreateDirectoryService
        BcatDirSvc *d = calloc(1, sizeof *d);
        if (!d) {
            resp->result = BCAT_RESULT_IO_ERROR;
            return;
        }
        pthread_mutex_init(&d->lock, NULL);
        d->app_id = st->app_id;
        Service *svc = service_new("IDeliveryCacheDirectoryService", bcat_dir_handler, d);
        svc->on_close = bcat_dir_close;
        ipc_return_object(resp, svc);
        resp->result = 0;
        break;
    }
    case 10: {  // EnumerateDeliveryCacheDirectory -> out i32 count, out_buf DirectoryName[32][]
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size > 0 && !b->addr) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            break;
        }
        char root[BCAT_PATH_CAP];
        BcatResolveStatus rstat = bcat_resolve_cache_dir(st->app_id, root, sizeof root);
        if (rstat == BCAT_RESOLVE_TOO_LONG) {
            resp->result = BCAT_RESULT_IO_ERROR;
            break;
        }
        if (rstat == BCAT_RESOLVE_NONE) {
            OUT(int32_t, 0) = 0;
            resp_size(resp, 4);
            resp->result = 0;
            break;
        }
        BcatPackage pkg;
        BcatLoadStatus ls = bcat_load_package(root, &pkg);
        if (ls == BCAT_LOAD_IO_ERROR) {
            resp->result = BCAT_RESULT_IO_ERROR;
            break;
        }
        if (ls == BCAT_LOAD_NO_CACHE) {
            OUT(int32_t, 0) = 0;
            resp_size(resp, 4);
            resp->result = 0;
            break;
        }
        uint64_t cap = (b && b->addr) ? (b->size / BCAT_NAME_SIZE) : 0ull;
        uint32_t n = cap < (uint64_t)pkg.ndirs ? (uint32_t)cap : pkg.ndirs;
        if (n > 0) {
            char *dst = (char *)(uintptr_t)b->addr;
            for (uint32_t i = 0; i < n; i++) memcpy(dst + i * BCAT_NAME_SIZE, pkg.dirs[i].name, BCAT_NAME_SIZE);
        }
        OUT(int32_t, 0) = (int32_t)n;
        resp_size(resp, 4);
        bcat_pkg_free(&pkg);
        resp->result = 0;
        break;
    }
    default:
        LOG("[bcat] IDeliveryCacheStorageService unknown cmd %u\n", req->cmd);
        resp->result = BCAT_RESULT_INVALID_ARGUMENT;
        break;
    }
}

// ------------------------------------------------------------------ IBcatService & IServiceCreator
typedef struct {
    uint32_t ev_r;
} BcatNotifier;

static void bcat_notifier_close(Service *s) {
    free(s->state);
    s->state = NULL;
}

static void bcat_notifier_handler(Service *s, IpcReq *req, IpcResp *resp) {
    BcatNotifier *n = s->state;
    if (!n) {
        resp->result = BCAT_RESULT_NOT_OPEN;
        return;
    }
    if (req->cmd == 0) {  // GetEvent (unsignaled, cached per INotifierService)
        resp->copy_handles[resp->ncopy++] = n->ev_r;
        resp->result = 0;
        return;
    }
    resp->result = BCAT_RESULT_INVALID_ARGUMENT;
}

static Service *bcat_new_notifier(void) {
    BcatNotifier *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    uint32_t r = 0;
    if (!bcat_create_readable_event(&r)) {
        free(n);
        return NULL;
    }
    n->ev_r = r;
    Service *svc = service_new("INotifierService", bcat_notifier_handler, n);
    svc->on_close = bcat_notifier_close;
    return svc;
}

static const char *bcat_sync_reason(uint32_t rc) {
    switch (rc) {
    case 0: return "ok";
    case BCAT_RESULT_INTERNET_DENIED: return "networking disabled";
    case BCAT_RESULT_NO_CACHE: return "no local cache, and none downloaded (no bundle, download failed, or no downloader)";
    case BCAT_RESULT_CANCELLED: return "cancelled (CancelSyncDeliveryCacheRequest or reset)";
    case BCAT_RESULT_FAILED_OPEN_ENTITY: return "requested directory not found";
    case BCAT_RESULT_IO_ERROR: return "invalid manifest, integrity mismatch, or path/symlink error";
    default: return "error";
    }
}

static void bcat_service_impl(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 10100: {  // RequestSyncDeliveryCache
        uint32_t rc = 0;
        bool async = false;
        Service *prog = bcat_start_sync_progress(0, NULL, &rc, &async);
        if (!prog) {
            resp->result = BCAT_RESULT_IO_ERROR;
            return;
        }
        ipc_return_object(resp, prog);
        resp->result = 0;
        if (async) LOG("[bcat] RequestSyncDeliveryCache -> Queued (async fetch)\n");
        else LOG("[bcat] RequestSyncDeliveryCache -> Done (result 0x%x: %s)\n", rc, bcat_sync_reason(rc));
        break;
    }
    case 10101: {  // RequestSyncDeliveryCacheWithDirectoryName(DirectoryName[32] inline)
        char dir_name[BCAT_NAME_SIZE];
        if (!req->data || req->data_size < BCAT_NAME_SIZE || !bcat_dirname_valid((const char *)req->data, dir_name)) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            return;
        }
        uint32_t rc = 0;
        bool async = false;
        Service *prog = bcat_start_sync_progress(0, dir_name, &rc, &async);
        if (!prog) {
            resp->result = BCAT_RESULT_IO_ERROR;
            return;
        }
        ipc_return_object(resp, prog);
        resp->result = 0;
        if (async) LOG("[bcat] RequestSyncDeliveryCacheWithDirectoryName('%s') -> Queued (async fetch)\n", dir_name);
        else LOG("[bcat] RequestSyncDeliveryCacheWithDirectoryName('%s') -> Done (result 0x%x: %s)\n", dir_name, rc, bcat_sync_reason(rc));
        break;
    }
    case 10200:  // CancelSyncDeliveryCacheRequest (no argument: it names no request, so it cancels every sync in flight -
                 // not checked against how the game uses it; tools/test_nextendo_bcat.py covers Cancel on a sync in flight)
        bcat_cancel_active_workers();
        resp->result = 0;
        break;
    case 20100: {  // RequestSyncDeliveryCacheWithApplicationId(u32 flags @ +0, u64 app_id @ +8; sdk f_70080a7f48)
        if (!req->data || req->data_size < 16) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            return;
        }
        uint64_t app_id = IN(uint64_t, 8);
        Service *prog = bcat_start_sync_progress(app_id, NULL, NULL, NULL);
        if (!prog) {
            resp->result = BCAT_RESULT_IO_ERROR;
            return;
        }
        ipc_return_object(resp, prog);
        resp->result = 0;
        break;
    }
    case 20101: {  // RequestSyncDeliveryCacheWithApplicationIdAndDirectoryName(dir @ +0, flags @ +32, app_id @ +40)
        if (!req->data || req->data_size < 48) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            return;
        }
        char dir_name[BCAT_NAME_SIZE];
        if (!bcat_dirname_valid((const char *)req->data, dir_name)) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            return;
        }
        uint64_t app_id = IN(uint64_t, 40);
        Service *prog = bcat_start_sync_progress(app_id, dir_name, NULL, NULL);
        if (!prog) {
            resp->result = BCAT_RESULT_IO_ERROR;
            return;
        }
        ipc_return_object(resp, prog);
        resp->result = 0;
        break;
    }
    case 20300: {  // GetDeliveryCacheStorageUpdateNotifier(u64 app_id @ +0; sdk f_70080a80b0)
        Service *noti = bcat_new_notifier();
        if (!noti) {
            resp->result = BCAT_RESULT_IO_ERROR;
            return;
        }
        ipc_return_object(resp, noti);
        resp->result = 0;
        break;
    }
    default:
        LOG("[bcat] IBcatService unknown cmd %u\n", req->cmd);
        resp->result = BCAT_RESULT_INVALID_ARGUMENT;
        break;
    }
}

static void bcat_creator(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0:  // CreateBcatService
        ipc_return_object(resp, service_new("IBcatService", bcat_service_impl, NULL));
        resp->result = 0;
        break;
    case 1:  // CreateDeliveryCacheStorageService
    case 2: {  // CreateDeliveryCacheStorageServiceWithApplicationId(u64 app_id @ +0)
        if (req->cmd == 2 && (!req->data || req->data_size < 8)) {
            resp->result = BCAT_RESULT_INVALID_ARGUMENT;
            return;
        }
        BcatStorageSvc *st = calloc(1, sizeof *st);
        if (!st) {
            resp->result = BCAT_RESULT_IO_ERROR;
            return;
        }
        if (req->cmd == 2) st->app_id = IN(uint64_t, 0);
        Service *svc = service_new("IDeliveryCacheStorageService", bcat_storage_handler, st);
        svc->on_close = bcat_storage_close;
        ipc_return_object(resp, svc);
        resp->result = 0;
        break;
    }
    default:
        LOG("[bcat] %s unknown cmd %u\n", s->name, req->cmd);
        resp->result = BCAT_RESULT_INVALID_ARGUMENT;
        break;
    }
}

SERVICE("bcat:u", bcat_u) { bcat_creator(s, req, resp); }
SERVICE("bcat:s", bcat_s) { bcat_creator(s, req, resp); }
SERVICE("bcat:a", bcat_a) { bcat_creator(s, req, resp); }
SERVICE("bcat:m", bcat_m) { bcat_creator(s, req, resp); }
