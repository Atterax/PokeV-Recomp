// Opt-in Nextendo BCAT seed downloader (nextendo_bcat.h).
// Independent, zero-extra-dependency implementation (OpenSSL for verified HTTPS + self-contained RFC 1951 raw DEFLATE
// + IEEE 802.3 CRC-32 + PKZIP/LFH validator + symlink-safe atomic staging). Never runs when net_enabled == 0.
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

#include "nextendo_bcat.h"
#include "bcat.h"
#include "net_common.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define NB_CLOSE_SOCK closesocket
#define NB_MKDIR(p) _mkdir(p)
#define NB_GETPID() ((unsigned long)GetCurrentProcessId())
typedef int nb_socklen_t;
#else
#include <dirent.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define NB_CLOSE_SOCK close
#define NB_MKDIR(p) mkdir((p), 0700)
#define NB_GETPID() ((unsigned long)getpid())
typedef socklen_t nb_socklen_t;
#endif

#ifdef HAVE_OPENSSL
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#endif

#define NB_DEFAULT_HOST "nextendo.network"
#define NB_DEFAULT_PORT 443u
#define NB_MAX_HDR_BYTES 16384u

static pthread_mutex_t g_nb_lock = PTHREAD_MUTEX_INITIALIZER;
// Per-destination lock table: serializes staging/swap for the SAME dest_dir without blocking unrelated destinations
// or holding a global lock across DNS/TLS/HTTPS network I/O (A2-MEDIUM-2).
#define NB_MAX_DEST_LOCKS 32
typedef struct {
    bool in_use;
    uint64_t token;
    char key[PATH_MAX];
} NbDestSlot;
static pthread_mutex_t g_dest_tbl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_dest_tbl_cond = PTHREAD_COND_INITIALIZER;
static NbDestSlot g_dest_slots[NB_MAX_DEST_LOCKS];
static uint64_t g_dest_next_token = 1;

static size_t g_lim_zip = NEXTENDO_BCAT_MAX_ZIP_BYTES;
static uint64_t g_lim_file = NEXTENDO_BCAT_MAX_FILE_BYTES;
static uint64_t g_lim_total = NEXTENDO_BCAT_MAX_TOTAL_UNCOMP;
static unsigned g_stage_seq;

#ifdef NEXTENDO_BCAT_TESTING
static char g_test_host[256];
static uint16_t g_test_port;
static char *g_test_ca_pem;
static int g_test_timeout;
static NextendoBcatTestFault g_test_fault;
static void (*g_test_before_commit_cb)(void);
#endif

static bool nb_is_cancelled(const volatile int *cancel_flag) {
    return cancel_flag && __atomic_load_n(cancel_flag, __ATOMIC_ACQUIRE) != 0;
}

#ifdef _WIN32
#define NB_WIN_PATH_SEMANTICS true
#define NB_GETCWD(buf, sz) _getcwd((buf), (int)(sz))
#else
#define NB_WIN_PATH_SEMANTICS false
#define NB_GETCWD(buf, sz) getcwd((buf), (sz))
#endif

// Lexically normalize dest_dir into a canonical lock key WITHOUT following symlinks (A3-MEDIUM-1).
// Rejects empty/overlong paths (>= PATH_MAX - 64), trailing slashes, '..' components, and (on Windows) UNC/device
// paths before any destination-lock slot can be acquired. Collapses repeated separators, drops '.' components,
// resolves relative paths against CWD, and normalizes separators + drive/ASCII case on case-insensitive platforms.
static bool nb_normalize_dest_key(const char *dest_dir, char *out_key, size_t out_cap, bool win_semantics) {
    if (!dest_dir || !*dest_dir || !out_key || out_cap < 4) return false;
    size_t raw_len = strlen(dest_dir);
    if (raw_len >= PATH_MAX - 64) return false;
    if (dest_dir[raw_len - 1] == '/' || dest_dir[raw_len - 1] == '\\') return false;
    if (win_semantics && nextendo_bcat_path_is_unc_or_device(dest_dir)) return false;

    char combined[PATH_MAX];
    bool is_abs = false;
    if (win_semantics) {
        if (raw_len >= 2 && isalpha((unsigned char)dest_dir[0]) && dest_dir[1] == ':') is_abs = true;
        else if (dest_dir[0] == '/' || dest_dir[0] == '\\') return false;  // drive-less rooted path is ambiguous
    } else {
        is_abs = (dest_dir[0] == '/');
    }

    if (is_abs) {
        if (raw_len >= sizeof combined) return false;
        memcpy(combined, dest_dir, raw_len + 1);
    } else {
        char cwd[PATH_MAX];
        if (!NB_GETCWD(cwd, sizeof cwd)) return false;
        int n = snprintf(combined, sizeof combined, "%s/%s", cwd, dest_dir);
        if (n <= 0 || (size_t)n >= sizeof combined) return false;
    }

    size_t pos = 0, out_len = 0;
    size_t clen = strlen(combined);
    if (win_semantics) {
        for (size_t i = 0; i < clen; i++) {
            if (combined[i] == '\\') combined[i] = '/';
        }
        if (clen >= 2 && isalpha((unsigned char)combined[0]) && combined[1] == ':') {
            if (out_cap < 4) return false;
            out_key[out_len++] = (char)tolower((unsigned char)combined[0]);
            out_key[out_len++] = ':';
            out_key[out_len++] = '/';
            pos = 2;
        }
    } else if (combined[0] == '/') {
        out_key[out_len++] = '/';
        pos = 1;
    }

#if defined(_WIN32) || defined(__APPLE__)
    const bool fold_case = true;
#else
    const bool fold_case = win_semantics;
#endif
    bool has_comp = false;
    while (pos < clen) {
        while (pos < clen && combined[pos] == '/') pos++;
        if (pos >= clen) break;
        size_t start = pos;
        while (pos < clen && combined[pos] != '/') pos++;
        size_t seg_len = pos - start;
        if (seg_len == 1 && combined[start] == '.') continue;
        if (seg_len == 2 && combined[start] == '.' && combined[start + 1] == '.') return false;  // reject '..'
        if (has_comp) {
            if (out_len + 1 >= out_cap || out_len + 1 >= PATH_MAX - 64) return false;
            out_key[out_len++] = '/';
        }
        if (out_len + seg_len >= out_cap || out_len + seg_len >= PATH_MAX - 64) return false;
        for (size_t i = 0; i < seg_len; i++) {
            unsigned char c = (unsigned char)combined[start + i];
            out_key[out_len++] = fold_case ? (char)tolower(c) : (char)c;
        }
        has_comp = true;
    }
    if (!has_comp) return false;  // reject bare root "/" or "c:/"
    out_key[out_len] = '\0';
    return true;
}

static NextendoBcatStatus nb_dest_acquire(const char *dest_dir, const volatile int *cancel_flag, bool require_online,
                                          uint64_t *out_token) {
    if (out_token) *out_token = 0;
    if (!out_token) return NEXTENDO_BCAT_ERR_IO;
    char key[PATH_MAX];
    if (!nb_normalize_dest_key(dest_dir, key, sizeof key, NB_WIN_PATH_SEMANTICS)) {
        return NEXTENDO_BCAT_ERR_SECURITY;
    }

    pthread_mutex_lock(&g_dest_tbl_lock);
    for (;;) {
        if (nb_is_cancelled(cancel_flag)) {
            pthread_mutex_unlock(&g_dest_tbl_lock);
            return NEXTENDO_BCAT_CANCELLED;
        }
        if (require_online && !net_is_enabled()) {
            pthread_mutex_unlock(&g_dest_tbl_lock);
            return NEXTENDO_BCAT_OFFLINE;
        }
        bool conflict = false;
        int free_idx = -1;
        for (int i = 0; i < NB_MAX_DEST_LOCKS; i++) {
            if (g_dest_slots[i].in_use) {
                if (!strcmp(g_dest_slots[i].key, key)) {
                    conflict = true;
                    break;
                }
            } else if (free_idx < 0) {
                free_idx = i;
            }
        }
        if (!conflict && free_idx >= 0) {
            uint64_t tok = g_dest_next_token++;
            if (tok == 0) tok = g_dest_next_token++;
            g_dest_slots[free_idx].in_use = true;
            g_dest_slots[free_idx].token = tok;
            size_t klen = strlen(key);
            memcpy(g_dest_slots[free_idx].key, key, klen + 1);
            *out_token = tok;
            pthread_mutex_unlock(&g_dest_tbl_lock);
            return NEXTENDO_BCAT_OK;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50000000L;  // 50 ms slice so cancel / toggle OFF wakes promptly
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_dest_tbl_cond, &g_dest_tbl_lock, &ts);
    }
}

static void nb_dest_release(uint64_t token) {
    if (token == 0) return;
    pthread_mutex_lock(&g_dest_tbl_lock);
    for (int i = 0; i < NB_MAX_DEST_LOCKS; i++) {
        if (g_dest_slots[i].in_use && g_dest_slots[i].token == token) {
            g_dest_slots[i].in_use = false;
            g_dest_slots[i].token = 0;
            g_dest_slots[i].key[0] = '\0';
            break;
        }
    }
    pthread_cond_broadcast(&g_dest_tbl_cond);
    pthread_mutex_unlock(&g_dest_tbl_lock);
}

#ifdef NEXTENDO_BCAT_TESTING
int nextendo_bcat_test_active_dest_slots(void) {
    int n = 0;
    pthread_mutex_lock(&g_dest_tbl_lock);
    for (int i = 0; i < NB_MAX_DEST_LOCKS; i++) {
        if (g_dest_slots[i].in_use) n++;
    }
    pthread_mutex_unlock(&g_dest_tbl_lock);
    return n;
}

bool nextendo_bcat_test_normalize_dest_key(const char *path, char *out, size_t out_cap, bool win_semantics) {
    return nb_normalize_dest_key(path, out, out_cap, win_semantics);
}

NextendoBcatStatus nextendo_bcat_test_dest_acquire(const char *dest_dir, const volatile int *cancel_flag,
                                                   bool require_online, uint64_t *out_token) {
    return nb_dest_acquire(dest_dir, cancel_flag, require_online, out_token);
}

void nextendo_bcat_test_dest_release(uint64_t token) {
    nb_dest_release(token);
}
#endif

const char *nextendo_bcat_status_name(NextendoBcatStatus st) {
    switch (st) {
    case NEXTENDO_BCAT_OK: return "ok";
    case NEXTENDO_BCAT_CACHED: return "cached";
    case NEXTENDO_BCAT_OFFLINE: return "offline";
    case NEXTENDO_BCAT_CANCELLED: return "cancelled";
    case NEXTENDO_BCAT_UNSUPPORTED_TITLE: return "unsupported-title";
    case NEXTENDO_BCAT_NO_BUNDLE: return "no-bundle";
    case NEXTENDO_BCAT_ERR_NET: return "network-error";
    case NEXTENDO_BCAT_ERR_TLS: return "tls-error";
    case NEXTENDO_BCAT_ERR_ZIP: return "zip-error";
    case NEXTENDO_BCAT_ERR_CRC: return "crc-mismatch";
    case NEXTENDO_BCAT_ERR_SECURITY: return "security-rejected";
    case NEXTENDO_BCAT_ERR_LIMIT: return "limit-exceeded";
    case NEXTENDO_BCAT_ERR_IO: return "io-error";
    default: return "unknown";
    }
}

bool nextendo_bcat_title_supported(uint64_t title_id) {
    return title_id == NEXTENDO_BCAT_TITLE_VIOLET || title_id == NEXTENDO_BCAT_TITLE_SCARLET;
}

#ifdef NEXTENDO_BCAT_TESTING
void nextendo_bcat_set_test_endpoint(const char *host, uint16_t port, const char *ca_pem, int timeout_sec) {
    pthread_mutex_lock(&g_nb_lock);
    free(g_test_ca_pem);
    g_test_ca_pem = NULL;
    if (host && *host) {
        snprintf(g_test_host, sizeof g_test_host, "%s", host);
        g_test_port = port ? port : NB_DEFAULT_PORT;
        g_test_ca_pem = (ca_pem && *ca_pem) ? strdup(ca_pem) : NULL;
        g_test_timeout = timeout_sec > 0 ? timeout_sec : NEXTENDO_BCAT_DEFAULT_TIMEOUT;
    } else {
        g_test_host[0] = '\0';
        g_test_port = 0;
        g_test_timeout = 0;
    }
    pthread_mutex_unlock(&g_nb_lock);
}

void nextendo_bcat_set_test_limits(size_t max_zip_bytes, uint64_t max_file_bytes, uint64_t max_total_uncomp) {
    pthread_mutex_lock(&g_nb_lock);
    g_lim_zip = max_zip_bytes ? max_zip_bytes : NEXTENDO_BCAT_MAX_ZIP_BYTES;
    g_lim_file = max_file_bytes ? max_file_bytes : NEXTENDO_BCAT_MAX_FILE_BYTES;
    g_lim_total = max_total_uncomp ? max_total_uncomp : NEXTENDO_BCAT_MAX_TOTAL_UNCOMP;
    pthread_mutex_unlock(&g_nb_lock);
}

void nextendo_bcat_set_test_fault(NextendoBcatTestFault fault) {
    pthread_mutex_lock(&g_nb_lock);
    g_test_fault = fault;
    pthread_mutex_unlock(&g_nb_lock);
}

static NextendoBcatTestFault take_fault(void) {
    pthread_mutex_lock(&g_nb_lock);
    NextendoBcatTestFault f = g_test_fault;
    pthread_mutex_unlock(&g_nb_lock);
    return f;
}

void nextendo_bcat_set_test_before_commit_cb(void (*cb)(void)) {
    pthread_mutex_lock(&g_nb_lock);
    g_test_before_commit_cb = cb;
    pthread_mutex_unlock(&g_nb_lock);
}

static void invoke_before_commit_cb(void) {
    pthread_mutex_lock(&g_nb_lock);
    void (*cb)(void) = g_test_before_commit_cb;
    pthread_mutex_unlock(&g_nb_lock);
    if (cb) cb();
}
#endif

// ------------------------------------------------------------------ IEEE 802.3 CRC-32
static uint32_t nb_crc32(const uint8_t *data, size_t len) {
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        c ^= data[i];
        for (int b = 0; b < 8; b++) c = (c >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(c & 1u));
    }
    return ~c;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ------------------------------------------------------------------ Self-contained RFC 1951 raw DEFLATE inflate
typedef struct {
    const uint8_t *in;
    size_t in_len, in_pos;
    uint32_t bitbuf;
    int bitcnt;
} BitReader;

static int br_fill(BitReader *br, int need) {
    while (br->bitcnt < need) {
        if (br->in_pos >= br->in_len) return 0;
        br->bitbuf |= (uint32_t)br->in[br->in_pos++] << br->bitcnt;
        br->bitcnt += 8;
    }
    return 1;
}

static int br_bits(BitReader *br, int n, uint32_t *out) {
    if (n == 0) { *out = 0; return 1; }
    if (!br_fill(br, n)) return 0;
    *out = br->bitbuf & ((1u << n) - 1u);
    br->bitbuf >>= n;
    br->bitcnt -= n;
    return 1;
}

static void br_align(BitReader *br) {
    int drop = br->bitcnt & 7;
    br->bitbuf >>= drop;
    br->bitcnt -= drop;
}

#define HUFF_MAXBITS 15
typedef struct {
    uint16_t count[HUFF_MAXBITS + 1];
    uint16_t sym[288];
} HuffTree;

// Build canonical Huffman tree per RFC 1951. Rejects oversubscribed (left < 0) and incomplete (left > 0) trees,
// preserving RFC 1951 §3.2.7's exception for a distance tree with 0 or 1 symbol of length 1 (allow_single_sym).
static int huff_build(HuffTree *t, const uint8_t *lens, int nsyms, bool allow_single_sym) {
    memset(t->count, 0, sizeof t->count);
    int nonzero = 0;
    for (int i = 0; i < nsyms; i++) {
        if (lens[i] > HUFF_MAXBITS) return 0;
        t->count[lens[i]]++;
        if (lens[i] > 0) nonzero++;
    }
    if (nonzero == 0) return allow_single_sym ? 1 : 0;
    int left = 1;
    for (int len = 1; len <= HUFF_MAXBITS; len++) {
        left <<= 1;
        left -= t->count[len];
        if (left < 0) return 0;  // oversubscribed
    }
    if (left > 0) {
        // Incomplete tree: only valid if single symbol of length 1 when allow_single_sym is true
        if (!(allow_single_sym && nonzero == 1 && t->count[1] == 1)) return 0;
    }
    uint16_t offs[HUFF_MAXBITS + 1];
    offs[1] = 0;
    for (int len = 1; len < HUFF_MAXBITS; len++) offs[len + 1] = (uint16_t)(offs[len] + t->count[len]);
    for (int i = 0; i < nsyms; i++) {
        if (lens[i]) t->sym[offs[lens[i]]++] = (uint16_t)i;
    }
    return 1;
}

static int huff_decode(BitReader *br, const HuffTree *t, int *out_sym) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= HUFF_MAXBITS; len++) {
        uint32_t b = 0;
        if (!br_bits(br, 1, &b)) return 0;
        code |= (int)b;
        int cnt = t->count[len];
        if (code - cnt < first) {
            *out_sym = t->sym[index + (code - first)];
            return 1;
        }
        index += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    return 0;
}

// Returns: 0 = ok, -1 = corrupt stream, -2 = output exceeded cap (ZIP bomb)
static int inflate_raw(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap, size_t *out_len) {
    static const uint16_t len_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t len_extra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dist_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static const uint8_t dist_extra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    static const uint8_t clen_order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

    BitReader br = {in, in_len, 0, 0, 0};
    size_t pos = 0;
    uint32_t bfinal = 0;

    do {
        uint32_t btype = 0;
        if (!br_bits(&br, 1, &bfinal) || !br_bits(&br, 2, &btype)) return -1;
        if (btype == 0) {
            br_align(&br);
            uint8_t hdr[4];
            for (int i = 0; i < 4; i++) {
                uint32_t v = 0;
                if (!br_bits(&br, 8, &v)) return -1;
                hdr[i] = (uint8_t)v;
            }
            uint16_t len = rd16(hdr);
            uint16_t nlen = rd16(hdr + 2);
            if ((uint16_t)(len ^ nlen) != 0xffffu) return -1;
            if (pos + len > out_cap) return -2;
            for (uint16_t i = 0; i < len; i++) {
                uint32_t v = 0;
                if (!br_bits(&br, 8, &v)) return -1;
                out[pos++] = (uint8_t)v;
            }
        } else if (btype == 1 || btype == 2) {
            HuffTree lit_tree, dist_tree;
            uint8_t lens[288 + 32];
            if (btype == 1) {
                int i = 0;
                for (; i < 144; i++) lens[i] = 8;
                for (; i < 256; i++) lens[i] = 9;
                for (; i < 280; i++) lens[i] = 7;
                for (; i < 288; i++) lens[i] = 8;
                if (!huff_build(&lit_tree, lens, 288, false)) return -1;
                for (i = 0; i < 32; i++) lens[i] = 5;
                if (!huff_build(&dist_tree, lens, 32, false)) return -1;
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br_bits(&br, 5, &hlit) || !br_bits(&br, 5, &hdist) || !br_bits(&br, 4, &hclen)) return -1;
                int nlit = (int)hlit + 257;
                int ndist = (int)hdist + 1;
                int nclen = (int)hclen + 4;
                if (nlit > 286 || ndist > 30) return -1;
                uint8_t clens[19];
                memset(clens, 0, sizeof clens);
                for (int i = 0; i < nclen; i++) {
                    uint32_t v = 0;
                    if (!br_bits(&br, 3, &v)) return -1;
                    clens[clen_order[i]] = (uint8_t)v;
                }
                HuffTree cl_tree;
                if (!huff_build(&cl_tree, clens, 19, false)) return -1;
                int idx = 0, total = nlit + ndist;
                while (idx < total) {
                    int sym = 0;
                    if (!huff_decode(&br, &cl_tree, &sym)) return -1;
                    if (sym < 16) {
                        lens[idx++] = (uint8_t)sym;
                    } else if (sym == 16) {
                        if (idx == 0) return -1;
                        uint32_t rep = 0;
                        if (!br_bits(&br, 2, &rep)) return -1;
                        rep += 3;
                        if (idx + (int)rep > total) return -1;
                        uint8_t prev = lens[idx - 1];
                        while (rep--) lens[idx++] = prev;
                    } else if (sym == 17) {
                        uint32_t rep = 0;
                        if (!br_bits(&br, 3, &rep)) return -1;
                        rep += 3;
                        if (idx + (int)rep > total) return -1;
                        while (rep--) lens[idx++] = 0;
                    } else if (sym == 18) {
                        uint32_t rep = 0;
                        if (!br_bits(&br, 7, &rep)) return -1;
                        rep += 11;
                        if (idx + (int)rep > total) return -1;
                        while (rep--) lens[idx++] = 0;
                    } else {
                        return -1;
                    }
                }
                if (lens[256] == 0) return -1;
                if (!huff_build(&lit_tree, lens, nlit, true) || !huff_build(&dist_tree, lens + nlit, ndist, true))
                    return -1;
            }

            for (;;) {
                int sym = 0;
                if (!huff_decode(&br, &lit_tree, &sym)) return -1;
                if (sym < 256) {
                    if (pos >= out_cap) return -2;
                    out[pos++] = (uint8_t)sym;
                } else if (sym == 256) {
                    break;
                } else if (sym <= 285) {
                    int li = sym - 257;
                    uint32_t lex = 0, dex = 0;
                    if (!br_bits(&br, len_extra[li], &lex)) return -1;
                    size_t mlen = (size_t)len_base[li] + (size_t)lex;
                    int dsym = 0;
                    if (!huff_decode(&br, &dist_tree, &dsym) || dsym >= 30) return -1;
                    if (!br_bits(&br, dist_extra[dsym], &dex)) return -1;
                    size_t dist = (size_t)dist_base[dsym] + (size_t)dex;
                    if (dist == 0 || dist > pos) return -1;
                    if (pos + mlen > out_cap) return -2;
                    for (size_t i = 0; i < mlen; i++) {
                        out[pos] = out[pos - dist];
                        pos++;
                    }
                } else {
                    return -1;
                }
            }
        } else {
            return -1;
        }
    } while (!bfinal);

    // Reject unconsumed trailing bytes after the final block (only padding bits within the final byte are allowed).
    br_align(&br);
    size_t unconsumed = (size_t)(br.bitcnt / 8) + (br.in_len - br.in_pos);
    if (unconsumed != 0) return -1;

    *out_len = pos;
    return 0;
}

// ------------------------------------------------------------------ Symlink-safe filesystem & durability helpers
static void nb_rm_tree(const char *path) {
    if (!path || !*path) return;
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return;
    // Never recurse through Windows junctions or directory symlinks (FILE_ATTRIBUTE_REPARSE_POINT).
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) {
        if (attr & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryA(path);
        else DeleteFileA(path);
        return;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        DeleteFileA(path);
        return;
    }
    char pat[PATH_MAX];
    int pn = snprintf(pat, sizeof pat, "%s\\*", path);
    if (pn > 0 && (size_t)pn < sizeof pat) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
                char sub[PATH_MAX];
                int sn = snprintf(sub, sizeof sub, "%s\\%s", path, fd.cFileName);
                if (sn <= 0 || (size_t)sn >= sizeof sub) continue;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryA(sub);
                    else DeleteFileA(sub);
                } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    nb_rm_tree(sub);
                } else {
                    DeleteFileA(sub);
                }
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    }
    RemoveDirectoryA(path);
#else
    struct stat sb;
    if (lstat(path, &sb) != 0) return;
    if (!S_ISDIR(sb.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char sub[PATH_MAX];
            int n = snprintf(sub, sizeof sub, "%s/%s", path, de->d_name);
            if (n > 0 && (size_t)n < sizeof sub) nb_rm_tree(sub);
        }
        closedir(d);
    }
    rmdir(path);
#endif
}

// Reject Windows UNC paths (\\server\share, //server/share), Win32 device/extended-length prefixes (\\?\, \\.\, //?/, //./),
// and drive-relative paths (C:foo without separator).
bool nextendo_bcat_path_is_unc_or_device(const char *path) {
    if (!path || !*path) return false;
    if ((path[0] == '\\' || path[0] == '/') && (path[1] == '\\' || path[1] == '/')) return true;
    // Drive-relative path like "C:foo" (not "C:\foo" or "C:/foo")
    if (isalpha((unsigned char)path[0]) && path[1] == ':' && path[2] != '\\' && path[2] != '/') return true;
    return false;
}

// Validate every existing component of `path` (parents and leaf) without following any symlink/reparse point.
// Also creates missing parent directories safely (without following symlinks) when create_parents is true.
static bool nb_validate_and_prepare_dest(const char *dest_dir, bool create_parents) {
    if (!dest_dir || !*dest_dir) return false;
    size_t len = strlen(dest_dir);
    if (len >= PATH_MAX - 64) return false;
    // Reject trailing slash so sibling .tmp/.bak names always sit beside dest_dir
    if (dest_dir[len - 1] == '/' || dest_dir[len - 1] == '\\') return false;
#ifdef _WIN32
    if (nextendo_bcat_path_is_unc_or_device(dest_dir)) return false;
#endif

#ifndef _WIN32
    int cur_fd = open(dest_dir[0] == '/' ? "/" : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cur_fd < 0) return false;

    const char *p = dest_dir;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t clen = (size_t)(p - start);
        bool is_leaf = (*p == '\0');
        if (clen == 1 && start[0] == '.') continue;
        if (clen == 2 && start[0] == '.' && start[1] == '.') {
            close(cur_fd);
            return false;  // reject '..' in dest_dir
        }
        if (clen >= 256) { close(cur_fd); return false; }
        char comp[256];
        memcpy(comp, start, clen);
        comp[clen] = '\0';

        struct stat csb;
        if (fstatat(cur_fd, comp, &csb, AT_SYMLINK_NOFOLLOW) == 0) {
            if (S_ISLNK(csb.st_mode) || !S_ISDIR(csb.st_mode)) {
                close(cur_fd);
                return false;
            }
            if (!is_leaf) {
                int next_fd = openat(cur_fd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                close(cur_fd);
                if (next_fd < 0) return false;
                cur_fd = next_fd;
            }
        } else if (errno == ENOENT) {
            if (is_leaf) break;
            if (!create_parents) { close(cur_fd); return true; }
            if (mkdirat(cur_fd, comp, 0700) != 0 && errno != EEXIST) {
                close(cur_fd);
                return false;
            }
            int next_fd = openat(cur_fd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            close(cur_fd);
            if (next_fd < 0) return false;
            cur_fd = next_fd;
        } else {
            close(cur_fd);
            return false;
        }
    }
    close(cur_fd);
    return true;
#else
    char tmp[PATH_MAX];
    memcpy(tmp, dest_dir, len + 1);
    for (size_t i = 0; i < len; i++) {
        if (tmp[i] == '/') tmp[i] = '\\';
    }
    size_t i = 0;
    if (len >= 2 && tmp[1] == ':') i = 2;
    while (i < len && tmp[i] == '\\') i++;
    while (i < len) {
        size_t start = i;
        while (i < len && tmp[i] != '\\') i++;
        size_t clen = i - start;
        bool is_leaf = (i == len);
        if (clen == 2 && tmp[start] == '.' && tmp[start + 1] == '.') return false;
        char saved = tmp[i];
        tmp[i] = '\0';
        DWORD attr = GetFileAttributesA(tmp);
        if (attr != INVALID_FILE_ATTRIBUTES) {
            if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return false;
        } else {
            if (!is_leaf) {
                if (!create_parents) return true;
                if (_mkdir(tmp) != 0 && errno != EEXIST) return false;
                DWORD a2 = GetFileAttributesA(tmp);
                if (a2 == INVALID_FILE_ATTRIBUTES || (a2 & FILE_ATTRIBUTE_REPARSE_POINT) || !(a2 & FILE_ATTRIBUTE_DIRECTORY))
                    return false;
            }
        }
        tmp[i] = saved;
        while (i < len && tmp[i] == '\\') i++;
    }
    return true;
#endif
}

static bool nb_dir_exists_nofollow(const char *path) {
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_REPARSE_POINT) && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat sb;
    return lstat(path, &sb) == 0 && S_ISDIR(sb.st_mode);
#endif
}

static void nb_fsync_dir(const char *path) {
#ifndef _WIN32
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
        (void)fsync(fd);
        close(fd);
    }
#else
    (void)path;
#endif
}

static bool nb_write_file_safe(const char *path, const uint8_t *data, size_t len) {
#ifdef _WIN32
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t off = 0;
    bool ok = true;
    while (off < len) {
        DWORD chunk = (len - off > 0x40000000u) ? 0x40000000u : (DWORD)(len - off);
        DWORD wr = 0;
        if (!WriteFile(h, data + off, chunk, &wr, NULL) || wr == 0) { ok = false; break; }
        off += wr;
    }
    if (ok && !FlushFileBuffers(h)) ok = false;
    CloseHandle(h);
    return ok;
#else
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    size_t off = 0;
    bool ok = true;
    while (off < len) {
        ssize_t wr = write(fd, data + off, len - off);
        if (wr < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += (size_t)wr;
    }
    if (ok && fsync(fd) != 0) ok = false;
    if (close(fd) != 0) ok = false;
    return ok;
#endif
}

// Split dest_dir into parent directory and basename, clean up abandoned <base>.tmp.* directories, and recover
// <base>.bak.* back to dest_dir if dest_dir is missing (crash recovery between backup rename and swap rename).
static void nb_recover_and_clean(const char *dest_dir) {
    char parent[PATH_MAX], base[256];
    const char *sl = strrchr(dest_dir, '/');
#ifdef _WIN32
    const char *bs = strrchr(dest_dir, '\\');
    if (bs && (!sl || bs > sl)) sl = bs;
#endif
    if (sl) {
        size_t plen = (size_t)(sl - dest_dir);
        if (plen == 0) { parent[0] = '/'; parent[1] = '\0'; }
        else if (plen < sizeof parent) { memcpy(parent, dest_dir, plen); parent[plen] = '\0'; }
        else return;
        snprintf(base, sizeof base, "%s", sl + 1);
    } else {
        strcpy(parent, ".");
        snprintf(base, sizeof base, "%s", dest_dir);
    }
    char tmp_pref[300], bak_pref[300];
    snprintf(tmp_pref, sizeof tmp_pref, "%s.tmp.", base);
    snprintf(bak_pref, sizeof bak_pref, "%s.bak.", base);
    size_t tlen = strlen(tmp_pref), blen = strlen(bak_pref);

#ifndef _WIN32
    DIR *d = opendir(parent);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strncmp(de->d_name, tmp_pref, tlen)) {
            char full[PATH_MAX];
            int n = snprintf(full, sizeof full, "%s/%s", parent, de->d_name);
            if (n > 0 && (size_t)n < sizeof full) nb_rm_tree(full);
        } else if (!strncmp(de->d_name, bak_pref, blen)) {
            char full[PATH_MAX];
            int n = snprintf(full, sizeof full, "%s/%s", parent, de->d_name);
            if (n > 0 && (size_t)n < sizeof full) {
                if (!nb_dir_exists_nofollow(dest_dir)) {
                    if (bcat_cache_dir_valid(full)) {
                        if (rename(full, dest_dir) == 0) {
                            nb_fsync_dir(parent);
                            continue;
                        }
                    } else {
                        // Corrupt/invalid backup when dest_dir is missing: safe to remove (never remove a valid backup).
                        nb_rm_tree(full);
                    }
                } else {
                    nb_rm_tree(full);
                }
            }
        }
    }
    closedir(d);
#else
    char pat[PATH_MAX];
    int pn = snprintf(pat, sizeof pat, "%s\\*", parent);
    if (pn <= 0 || (size_t)pn >= sizeof pat) return;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!strncmp(fd.cFileName, tmp_pref, tlen)) {
            char full[PATH_MAX];
            int n = snprintf(full, sizeof full, "%s\\%s", parent, fd.cFileName);
            if (n > 0 && (size_t)n < sizeof full) nb_rm_tree(full);
        } else if (!strncmp(fd.cFileName, bak_pref, blen)) {
            char full[PATH_MAX];
            int n = snprintf(full, sizeof full, "%s\\%s", parent, fd.cFileName);
            if (n > 0 && (size_t)n < sizeof full) {
                if (!nb_dir_exists_nofollow(dest_dir)) {
                    if (bcat_cache_dir_valid(full)) {
                        if (rename(full, dest_dir) == 0) continue;
                    } else {
                        nb_rm_tree(full);
                    }
                } else {
                    nb_rm_tree(full);
                }
            }
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#endif
}

static bool nb_has_valid_local_cache(const char *dest_dir) {
    return bcat_cache_dir_valid(dest_dir);
}

// ------------------------------------------------------------------ ZIP validation + atomic staging
typedef struct {
    char dir[BCAT_NAME_SIZE];
    char file[BCAT_NAME_SIZE];
    uint8_t *data;
    size_t size;
    uint8_t md5[16];
} StagedEntry;

typedef struct {
    uint64_t start;
    uint64_t end;
} ZipRange;

static bool ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++, b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool parse_zip_entry_name(const char *raw, size_t raw_len, char out_dir[BCAT_NAME_SIZE],
                                 char out_file[BCAT_NAME_SIZE], bool *is_empty_dir) {
    *is_empty_dir = false;
    out_dir[0] = '\0';
    out_file[0] = '\0';
    if (!raw || raw_len == 0 || raw_len > 128) return false;
    if (raw[0] == '/' || raw[0] == '\\') return false;
    for (size_t i = 0; i < raw_len; i++) {
        if (raw[i] == '\\' || raw[i] == '\0') return false;
    }
    const char *slash = memchr(raw, '/', raw_len);
    if (!slash) return false;  // root-level files forbidden by bcat.c (<dir>/<file> only)
    size_t dlen = (size_t)(slash - raw);
    if (dlen == 0 || dlen > BCAT_MAX_NAME_LEN) return false;
    char dbuf[BCAT_NAME_SIZE];
    memset(dbuf, 0, sizeof dbuf);
    memcpy(dbuf, raw, dlen);
    if (!bcat_dirname_valid(dbuf, out_dir)) return false;

    const char *rest = slash + 1;
    size_t rlen = raw_len - dlen - 1;
    if (rlen == 0) {
        *is_empty_dir = true;
        return true;
    }
    if (memchr(rest, '/', rlen) != NULL) return false;  // nested subdirs forbidden
    if (rlen > BCAT_MAX_NAME_LEN) return false;
    char fbuf[BCAT_NAME_SIZE];
    memset(fbuf, 0, sizeof fbuf);
    memcpy(fbuf, rest, rlen);
    if (!bcat_filename_valid(fbuf, out_file)) return false;
    return true;
}

static void free_staged(StagedEntry *arr, size_t n) {
    if (!arr) return;
    for (size_t i = 0; i < n; i++) free(arr[i].data);
    free(arr);
}

static NextendoBcatStatus install_zip_locked(const uint8_t *zip_data, size_t zip_len, const char *dest_dir,
                                             bool require_online, const volatile int *cancel_flag) {
    if (!dest_dir || !*dest_dir) return NEXTENDO_BCAT_ERR_IO;
    if (nb_is_cancelled(cancel_flag)) return NEXTENDO_BCAT_CANCELLED;
    if (require_online && !net_is_enabled()) return NEXTENDO_BCAT_OFFLINE;
    if (!nb_validate_and_prepare_dest(dest_dir, true)) return NEXTENDO_BCAT_ERR_SECURITY;
    nb_recover_and_clean(dest_dir);

    pthread_mutex_lock(&g_nb_lock);
    size_t lim_zip = g_lim_zip;
    uint64_t lim_file = g_lim_file;
    uint64_t lim_total = g_lim_total;
    unsigned seq = ++g_stage_seq;
    pthread_mutex_unlock(&g_nb_lock);

    if (!zip_data || zip_len < 22) return NEXTENDO_BCAT_ERR_ZIP;
    if (zip_len > lim_zip) return NEXTENDO_BCAT_ERR_LIMIT;

    // Locate EOCD (0x06054b50) within last 65557 bytes
    size_t search_min = zip_len > 65557u ? zip_len - 65557u : 0;
    size_t eocd_pos = SIZE_MAX;
    for (size_t p = zip_len - 22; ; p--) {
        if (rd32(zip_data + p) == 0x06054b50u) {
            uint16_t cmt_len = rd16(zip_data + p + 20);
            if (p + 22u + cmt_len == zip_len) {
                eocd_pos = p;
                break;
            }
        }
        if (p == search_min) break;
    }
    if (eocd_pos == SIZE_MAX) return NEXTENDO_BCAT_ERR_ZIP;

    uint16_t disk_no = rd16(zip_data + eocd_pos + 4);
    uint16_t cd_disk = rd16(zip_data + eocd_pos + 6);
    uint16_t disk_entries = rd16(zip_data + eocd_pos + 8);
    uint16_t n_entries = rd16(zip_data + eocd_pos + 10);
    uint32_t cd_size = rd32(zip_data + eocd_pos + 12);
    uint32_t cd_off = rd32(zip_data + eocd_pos + 16);
    if (disk_no != 0 || cd_disk != 0 || disk_entries != n_entries) return NEXTENDO_BCAT_ERR_ZIP;
    if (n_entries == 0 || n_entries == 0xffffu || cd_size == 0xffffffffu || cd_off == 0xffffffffu)
        return NEXTENDO_BCAT_ERR_ZIP;
    if (n_entries > NEXTENDO_BCAT_MAX_ENTRIES) return NEXTENDO_BCAT_ERR_LIMIT;
    if ((uint64_t)cd_off + (uint64_t)cd_size > eocd_pos) return NEXTENDO_BCAT_ERR_ZIP;

    StagedEntry *entries = calloc(n_entries, sizeof *entries);
    ZipRange *ranges = calloc(n_entries, sizeof *ranges);
    if (!entries || !ranges) { free(entries); free(ranges); return NEXTENDO_BCAT_ERR_IO; }
    size_t n_staged = 0, n_ranges = 0;

    char dirs[NEXTENDO_BCAT_MAX_DIRS][BCAT_NAME_SIZE];
    uint32_t dir_file_counts[NEXTENDO_BCAT_MAX_DIRS];
    uint32_t ndirs = 0;
    memset(dir_file_counts, 0, sizeof dir_file_counts);

    uint64_t total_uncomp = 0;
    size_t pos = cd_off;
    size_t cd_end = cd_off + cd_size;
    NextendoBcatStatus err = NEXTENDO_BCAT_OK;

    for (uint16_t i = 0; i < n_entries; i++) {
        if (nb_is_cancelled(cancel_flag)) { err = NEXTENDO_BCAT_CANCELLED; goto fail; }
        if (require_online && !net_is_enabled()) { err = NEXTENDO_BCAT_OFFLINE; goto fail; }
        if (pos + 46 > cd_end || rd32(zip_data + pos) != 0x02014b50u) {
            err = NEXTENDO_BCAT_ERR_ZIP;
            goto fail;
        }
        uint16_t made_by = rd16(zip_data + pos + 4);
        uint16_t gp_flags = rd16(zip_data + pos + 8);
        uint16_t method = rd16(zip_data + pos + 10);
        uint32_t crc_cd = rd32(zip_data + pos + 16);
        uint32_t comp_sz = rd32(zip_data + pos + 20);
        uint32_t uncomp_sz = rd32(zip_data + pos + 24);
        uint16_t name_len = rd16(zip_data + pos + 28);
        uint16_t extra_len = rd16(zip_data + pos + 30);
        uint16_t cmt_len = rd16(zip_data + pos + 32);
        uint32_t ext_attr = rd32(zip_data + pos + 38);
        uint32_t lfh_off = rd32(zip_data + pos + 42);

        if (pos + 46u + name_len + extra_len + cmt_len > cd_end) {
            err = NEXTENDO_BCAT_ERR_ZIP;
            goto fail;
        }
        const char *raw_name = (const char *)(zip_data + pos + 46);
        pos += 46u + name_len + extra_len + cmt_len;

        if (gp_flags & 1u) { err = NEXTENDO_BCAT_ERR_ZIP; goto fail; }  // encrypted
        if (comp_sz == 0xffffffffu || uncomp_sz == 0xffffffffu || lfh_off == 0xffffffffu) {
            err = NEXTENDO_BCAT_ERR_ZIP;
            goto fail;
        }

        // Reject symlinks and non-regular UNIX file types (FIFO/char/block/sock)
        uint32_t unix_mode = (ext_attr >> 16) & 0170000u;
        if (unix_mode == 0120000u) { err = NEXTENDO_BCAT_ERR_SECURITY; goto fail; }  // S_IFLNK
        if ((made_by >> 8) == 3u && unix_mode != 0u && unix_mode != 0100000u && unix_mode != 0040000u) {
            err = NEXTENDO_BCAT_ERR_SECURITY;
            goto fail;
        }

        char dname[BCAT_NAME_SIZE], fname[BCAT_NAME_SIZE];
        bool is_empty_dir = false;
        if (!parse_zip_entry_name(raw_name, name_len, dname, fname, &is_empty_dir)) {
            err = NEXTENDO_BCAT_ERR_SECURITY;
            goto fail;
        }

        // Validate Local File Header consistency and reject overlapping/shared LFH ranges (MEDIUM-1)
        if ((uint64_t)lfh_off + 30u > cd_off || rd32(zip_data + lfh_off) != 0x04034b50u) {
            err = NEXTENDO_BCAT_ERR_ZIP;
            goto fail;
        }
        uint16_t lfh_method = rd16(zip_data + lfh_off + 8);
        uint32_t lfh_crc = rd32(zip_data + lfh_off + 14);
        uint32_t lfh_comp = rd32(zip_data + lfh_off + 18);
        uint32_t lfh_uncomp = rd32(zip_data + lfh_off + 22);
        uint16_t lfh_nlen = rd16(zip_data + lfh_off + 26);
        uint16_t lfh_elen = rd16(zip_data + lfh_off + 28);
        uint64_t data_off = (uint64_t)lfh_off + 30u + lfh_nlen + lfh_elen;
        if (data_off + (uint64_t)comp_sz > cd_off) { err = NEXTENDO_BCAT_ERR_ZIP; goto fail; }
        if (lfh_method != method) { err = NEXTENDO_BCAT_ERR_ZIP; goto fail; }
        if (lfh_nlen != name_len || memcmp(zip_data + lfh_off + 30u, raw_name, name_len) != 0) {
            err = NEXTENDO_BCAT_ERR_ZIP;
            goto fail;
        }
        if (!(gp_flags & 8u)) {
            if (lfh_crc != crc_cd) { err = NEXTENDO_BCAT_ERR_CRC; goto fail; }
            if (lfh_comp != comp_sz || lfh_uncomp != uncomp_sz) { err = NEXTENDO_BCAT_ERR_ZIP; goto fail; }
        }
        uint64_t r_start = (uint64_t)lfh_off;
        uint64_t r_end = data_off + (uint64_t)comp_sz;
        for (size_t r = 0; r < n_ranges; r++) {
            if (r_start < ranges[r].end && ranges[r].start < r_end) {
                err = NEXTENDO_BCAT_ERR_ZIP;
                goto fail;
            }
        }
        ranges[n_ranges].start = r_start;
        ranges[n_ranges].end = r_end;
        n_ranges++;

        // Track directory and enforce directory / file-per-dir limits and case-collision checks
        uint32_t didx = UINT32_MAX;
        for (uint32_t d = 0; d < ndirs; d++) {
            if (ci_eq(dirs[d], dname)) {
                if (strcmp(dirs[d], dname) != 0) { err = NEXTENDO_BCAT_ERR_SECURITY; goto fail; }
                didx = d;
                break;
            }
        }
        if (didx == UINT32_MAX) {
            if (ndirs >= NEXTENDO_BCAT_MAX_DIRS) { err = NEXTENDO_BCAT_ERR_LIMIT; goto fail; }
            memcpy(dirs[ndirs], dname, BCAT_NAME_SIZE);
            didx = ndirs++;
        }

        if (is_empty_dir) {
            if (uncomp_sz != 0 || comp_sz != 0) { err = NEXTENDO_BCAT_ERR_ZIP; goto fail; }
            continue;
        }

        if (unix_mode == 0040000u) { err = NEXTENDO_BCAT_ERR_SECURITY; goto fail; }
        if (dir_file_counts[didx] >= NEXTENDO_BCAT_MAX_FILES_PER_DIR) { err = NEXTENDO_BCAT_ERR_LIMIT; goto fail; }
        for (size_t k = 0; k < n_staged; k++) {
            if (ci_eq(entries[k].dir, dname) && ci_eq(entries[k].file, fname)) {
                err = NEXTENDO_BCAT_ERR_SECURITY;
                goto fail;
            }
        }

        if ((uint64_t)uncomp_sz > lim_file || total_uncomp + (uint64_t)uncomp_sz > lim_total) {
            err = NEXTENDO_BCAT_ERR_LIMIT;
            goto fail;
        }
        if (method != 0 && method != 8) { err = NEXTENDO_BCAT_ERR_ZIP; goto fail; }

        size_t alloc_sz = uncomp_sz ? (size_t)uncomp_sz : 1u;
        uint8_t *buf = malloc(alloc_sz);
        if (!buf) { err = NEXTENDO_BCAT_ERR_IO; goto fail; }

        size_t actual_len = 0;
        if (method == 0) {
            if (comp_sz != uncomp_sz) { free(buf); err = NEXTENDO_BCAT_ERR_ZIP; goto fail; }
            if (uncomp_sz) memcpy(buf, zip_data + data_off, uncomp_sz);
            actual_len = uncomp_sz;
        } else {
            int ir = inflate_raw(zip_data + data_off, comp_sz, buf, uncomp_sz, &actual_len);
            if (ir == -2) { free(buf); err = NEXTENDO_BCAT_ERR_LIMIT; goto fail; }
            if (ir != 0 || actual_len != uncomp_sz) { free(buf); err = NEXTENDO_BCAT_ERR_ZIP; goto fail; }
        }

        if (nb_crc32(buf, actual_len) != crc_cd) {
            free(buf);
            err = NEXTENDO_BCAT_ERR_CRC;
            goto fail;
        }

        StagedEntry *se = &entries[n_staged++];
        memcpy(se->dir, dname, BCAT_NAME_SIZE);
        memcpy(se->file, fname, BCAT_NAME_SIZE);
        se->data = buf;
        se->size = actual_len;
        bcat_md5(buf, actual_len, se->md5);
        dir_file_counts[didx]++;
        total_uncomp += actual_len;
    }

    // Require exact Central Directory consumption (no unexplained trailing bytes)
    if (pos != cd_end || ndirs == 0) { err = NEXTENDO_BCAT_ERR_ZIP; goto fail; }

    // Write staged files + generated bcat_manifest.txt into sibling temp directory
    char stage_dir[PATH_MAX], backup_dir[PATH_MAX];
    int sn = snprintf(stage_dir, sizeof stage_dir, "%s.tmp.%lu.%u", dest_dir, NB_GETPID(), seq);
    int bn = snprintf(backup_dir, sizeof backup_dir, "%s.bak.%lu.%u", dest_dir, NB_GETPID(), seq);
    if (sn <= 0 || (size_t)sn >= sizeof stage_dir || bn <= 0 || (size_t)bn >= sizeof backup_dir) {
        err = NEXTENDO_BCAT_ERR_IO;
        goto fail;
    }
    nb_rm_tree(stage_dir);
#ifdef NEXTENDO_BCAT_TESTING
    if (take_fault() == NB_FAULT_STAGE_MKDIR) { err = NEXTENDO_BCAT_ERR_IO; goto fail; }
#endif
    if (NB_MKDIR(stage_dir) != 0) { err = NEXTENDO_BCAT_ERR_IO; goto fail; }

    for (uint32_t d = 0; d < ndirs; d++) {
        char dp[PATH_MAX];
        int n = snprintf(dp, sizeof dp, "%s/%s", stage_dir, dirs[d]);
        if (n <= 0 || (size_t)n >= sizeof dp || NB_MKDIR(dp) != 0) {
            nb_rm_tree(stage_dir);
            err = NEXTENDO_BCAT_ERR_IO;
            goto fail;
        }
    }

    char *manifest = malloc(BCAT_MAX_MANIFEST_SIZE);
    if (!manifest) { nb_rm_tree(stage_dir); err = NEXTENDO_BCAT_ERR_IO; goto fail; }
    size_t mlen = 0;
    int hn = snprintf(manifest, BCAT_MAX_MANIFEST_SIZE, "# generated from verified Nextendo BCAT bundle\n");
    if (hn > 0) mlen = (size_t)hn;

    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n_staged; i++) {
        if (nb_is_cancelled(cancel_flag)) {
            free(manifest);
            nb_rm_tree(stage_dir);
            err = NEXTENDO_BCAT_CANCELLED;
            goto fail;
        }
        if (require_online && !net_is_enabled()) {
            free(manifest);
            nb_rm_tree(stage_dir);
            err = NEXTENDO_BCAT_OFFLINE;
            goto fail;
        }
#ifdef NEXTENDO_BCAT_TESTING
        if (take_fault() == NB_FAULT_FILE_WRITE) {
            free(manifest);
            nb_rm_tree(stage_dir);
            err = NEXTENDO_BCAT_ERR_IO;
            goto fail;
        }
#endif
        char fp[PATH_MAX];
        int n = snprintf(fp, sizeof fp, "%s/%s/%s", stage_dir, entries[i].dir, entries[i].file);
        if (n <= 0 || (size_t)n >= sizeof fp || !nb_write_file_safe(fp, entries[i].data, entries[i].size)) {
            free(manifest);
            nb_rm_tree(stage_dir);
            err = NEXTENDO_BCAT_ERR_IO;
            goto fail;
        }
        char hex[33];
        for (int b = 0; b < 16; b++) {
            hex[b * 2] = hx[entries[i].md5[b] >> 4];
            hex[b * 2 + 1] = hx[entries[i].md5[b] & 0xf];
        }
        hex[32] = '\0';
        int ln = snprintf(manifest + mlen, BCAT_MAX_MANIFEST_SIZE - mlen, "%s/%s %zu %s\n",
                          entries[i].dir, entries[i].file, entries[i].size, hex);
        if (ln <= 0 || mlen + (size_t)ln >= BCAT_MAX_MANIFEST_SIZE) {
            free(manifest);
            nb_rm_tree(stage_dir);
            err = NEXTENDO_BCAT_ERR_LIMIT;
            goto fail;
        }
        mlen += (size_t)ln;
    }
    for (uint32_t d = 0; d < ndirs; d++) {
        if (dir_file_counts[d] == 0) {
            int ln = snprintf(manifest + mlen, BCAT_MAX_MANIFEST_SIZE - mlen, "%s/\n", dirs[d]);
            if (ln <= 0 || mlen + (size_t)ln >= BCAT_MAX_MANIFEST_SIZE) {
                free(manifest);
                nb_rm_tree(stage_dir);
                err = NEXTENDO_BCAT_ERR_LIMIT;
                goto fail;
            }
            mlen += (size_t)ln;
        }
    }

    char mp[PATH_MAX];
    int mn = snprintf(mp, sizeof mp, "%s/%s", stage_dir, BCAT_MANIFEST_FILENAME);
    bool m_ok = mn > 0 && (size_t)mn < sizeof mp && nb_write_file_safe(mp, (const uint8_t *)manifest, mlen);
    free(manifest);
    if (!m_ok) {
        nb_rm_tree(stage_dir);
        err = NEXTENDO_BCAT_ERR_IO;
        goto fail;
    }

    for (uint32_t d = 0; d < ndirs; d++) {
        char dp[PATH_MAX];
        if (snprintf(dp, sizeof dp, "%s/%s", stage_dir, dirs[d]) > 0) nb_fsync_dir(dp);
    }
    nb_fsync_dir(stage_dir);

    // Validate the staged directory with bcat.c's exact loader before swapping
#ifdef NEXTENDO_BCAT_TESTING
    if (take_fault() == NB_FAULT_STAGE_VALIDATE) {
        nb_rm_tree(stage_dir);
        err = NEXTENDO_BCAT_ERR_IO;
        goto fail;
    }
#endif
    if (!bcat_cache_dir_valid(stage_dir)) {
        nb_rm_tree(stage_dir);
        err = NEXTENDO_BCAT_ERR_IO;
        goto fail;
    }

#ifdef NEXTENDO_BCAT_TESTING
    invoke_before_commit_cb();
#endif

    // Synchronized commit gate (A2-MEDIUM-3): when require_online is true, hold g_net_state_lock across the
    // backup + swap rename() so net_set_enabled(false) cannot race between the final online check and rename().
    // Only the (at most two) rename() calls and the removal of a stale backup run under it - the staging, the fsync of
    // the parent and the removal of the replaced cache are after net_commit_end() - so the launcher's toggle waits
    // for a rename, not for disk-heavy work. Releasing it earlier would reopen the toggle-OFF race it exists for.
    bool commit_locked = false;
    if (require_online) {
        if (!net_commit_begin()) {
            nb_rm_tree(stage_dir);
            err = NEXTENDO_BCAT_OFFLINE;
            goto fail;
        }
        commit_locked = true;
    }
    if (nb_is_cancelled(cancel_flag)) {
        if (commit_locked) net_commit_end();
        nb_rm_tree(stage_dir);
        err = NEXTENDO_BCAT_CANCELLED;
        goto fail;
    }

    // Atomic swap into dest_dir, preserving any existing valid cache on failure
    bool had_prev = nb_dir_exists_nofollow(dest_dir);
    if (had_prev) {
        nb_rm_tree(backup_dir);
#ifdef NEXTENDO_BCAT_TESTING
        if (take_fault() == NB_FAULT_BACKUP_RENAME) {
            if (commit_locked) net_commit_end();
            nb_rm_tree(stage_dir);
            err = NEXTENDO_BCAT_ERR_IO;
            goto fail;
        }
#endif
        if (rename(dest_dir, backup_dir) != 0) {
            if (commit_locked) net_commit_end();
            nb_rm_tree(stage_dir);
            err = NEXTENDO_BCAT_ERR_IO;
            goto fail;
        }
    }
#ifdef NEXTENDO_BCAT_TESTING
    if (take_fault() == NB_FAULT_SWAP_RENAME) {
        if (had_prev) (void)rename(backup_dir, dest_dir);
        if (commit_locked) net_commit_end();
        nb_rm_tree(stage_dir);
        err = NEXTENDO_BCAT_ERR_IO;
        goto fail;
    }
#endif
    if (rename(stage_dir, dest_dir) != 0) {
        if (had_prev) (void)rename(backup_dir, dest_dir);
        if (commit_locked) net_commit_end();
        nb_rm_tree(stage_dir);
        err = NEXTENDO_BCAT_ERR_IO;
        goto fail;
    }
    if (commit_locked) net_commit_end();
    if (had_prev) nb_rm_tree(backup_dir);

    // Fsync parent directory so the rename is durable
    const char *sl = strrchr(dest_dir, '/');
    if (sl && sl > dest_dir) {
        char par[PATH_MAX];
        size_t plen = (size_t)(sl - dest_dir);
        if (plen < sizeof par) { memcpy(par, dest_dir, plen); par[plen] = '\0'; nb_fsync_dir(par); }
    } else {
        nb_fsync_dir(".");
    }

    free(ranges);
    free_staged(entries, n_staged);
    return NEXTENDO_BCAT_OK;

fail:
    free(ranges);
    free_staged(entries, n_staged);
    return err;
}

NextendoBcatStatus nextendo_bcat_install_zip(const uint8_t *zip_data, size_t zip_len, const char *dest_dir) {
    if (!dest_dir || !*dest_dir) return NEXTENDO_BCAT_ERR_IO;
    uint64_t tok = 0;
    NextendoBcatStatus acq = nb_dest_acquire(dest_dir, NULL, false, &tok);
    if (acq != NEXTENDO_BCAT_OK) return acq;
    NextendoBcatStatus st = install_zip_locked(zip_data, zip_len, dest_dir, false, NULL);
    nb_dest_release(tok);
    return st;
}

// ------------------------------------------------------------------ Verified HTTPS GET (OpenSSL)
#ifdef HAVE_OPENSSL
static void nb_set_nonblocking(net_sock_t s, bool nb) {
#ifdef _WIN32
    u_long mode = nb ? 1u : 0u;
    ioctlsocket(s, FIONBIO, &mode);
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) fcntl(s, F_SETFL, nb ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
}

static int64_t nb_now_ms(void) {
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
#endif
}

// Wait for socket readiness in <=100 ms slices so net_is_enabled(), cancel_flag, and shared monotonic deadline are
// strictly enforced. POSIX uses poll() (no FD_SETSIZE 1024 limit); Windows uses select() with exceptfds so failed
// non-blocking connect() (WSAECONNREFUSED etc.) is detected immediately.
// Returns: 1 = ready/error-to-check, 0 = timeout/fatal error, -1 = offline toggle turned off, -2 = cancelled
static int nb_wait_sock(net_sock_t s, bool want_write, bool for_connect, int64_t deadline_ms,
                        const volatile int *cancel_flag) {
    (void)for_connect;
    for (;;) {
        if (nb_is_cancelled(cancel_flag)) return -2;
        if (!net_is_enabled()) return -1;
        int64_t rem = deadline_ms - nb_now_ms();
        if (rem <= 0) return 0;
        int slice_ms = rem < 100 ? (int)rem : 100;
#ifdef _WIN32
        fd_set rfds, wfds, efds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        if (for_connect) {
            FD_SET(s, &wfds);
            FD_SET(s, &efds);
        } else if (want_write) {
            FD_SET(s, &wfds);
            FD_SET(s, &efds);
        } else {
            FD_SET(s, &rfds);
            FD_SET(s, &efds);
        }
        struct timeval tv = {0, slice_ms * 1000};
        int r = select(0, (!for_connect && !want_write) ? &rfds : NULL,
                       (for_connect || want_write) ? &wfds : NULL, &efds, &tv);
        if (r > 0) return 1;
        if (r < 0) return 0;
#else
        struct pollfd pfd;
        pfd.fd = s;
        pfd.events = (short)(want_write ? POLLOUT : POLLIN);
        pfd.revents = 0;
        int r = poll(&pfd, 1, slice_ms);  // <=100 ms slice (no busy wait, handles fd >= 1024 safely)
        if (r > 0) {
            if (pfd.revents & POLLNVAL) return 0;
            if (pfd.revents & (POLLERR | POLLHUP | (want_write ? POLLOUT : POLLIN))) return 1;
        } else if (r < 0) {
            if (errno == EINTR) continue;  // preserve monotonic deadline across EINTR
            return 0;
        }
#endif
    }
}

static bool nb_load_pem_ca(SSL_CTX *ctx, const char *pem) {
    BIO *bio = BIO_new_mem_buf(pem, -1);
    if (!bio) return false;
    X509_STORE *store = SSL_CTX_get_cert_store(ctx);
    int loaded = 0;
    X509 *x = NULL;
    while ((x = PEM_read_bio_X509(bio, NULL, NULL, NULL)) != NULL) {
        if (X509_STORE_add_cert(store, x) == 1) loaded++;
        X509_free(x);
    }
    ERR_clear_error();
    BIO_free(bio);
    return loaded > 0;
}

#ifdef _WIN32
// Dynamically import trusted root CAs from Windows Root Certificate Store via crypt32.dll (no extra link lib needed).
// Returns the number of certificates added to ctx's X509_STORE (0 if unavailable or empty).
static int nb_load_windows_root_store(SSL_CTX *ctx) {
    typedef void *HCERTSTORE_T;
    typedef struct {
        DWORD dwCertEncodingType;
        const BYTE *pbCertEncoded;
        DWORD cbCertEncoded;
        void *pCertInfo;
        HCERTSTORE_T hCertStore;
    } CERT_CTX_T;
    typedef HCERTSTORE_T (WINAPI *FnOpen)(ULONG_PTR, LPCSTR);
    typedef const CERT_CTX_T *(WINAPI *FnEnum)(HCERTSTORE_T, const CERT_CTX_T *);
    typedef BOOL (WINAPI *FnClose)(HCERTSTORE_T, DWORD);

    HMODULE hmod = LoadLibraryA("crypt32.dll");
    if (!hmod) return 0;
    FnOpen pOpen = (FnOpen)(void *)GetProcAddress(hmod, "CertOpenSystemStoreA");
    FnEnum pEnum = (FnEnum)(void *)GetProcAddress(hmod, "CertEnumCertificatesInStore");
    FnClose pClose = (FnClose)(void *)GetProcAddress(hmod, "CertCloseStore");
    int loaded = 0;
    if (pOpen && pEnum && pClose) {
        HCERTSTORE_T store = pOpen(0, "ROOT");
        if (store) {
            X509_STORE *xstore = SSL_CTX_get_cert_store(ctx);
            const CERT_CTX_T *cc = NULL;
            while ((cc = pEnum(store, cc)) != NULL) {
                const unsigned char *der = cc->pbCertEncoded;
                X509 *x = d2i_X509(NULL, &der, (long)cc->cbCertEncoded);
                if (x) {
                    if (X509_STORE_add_cert(xstore, x) == 1) loaded++;
                    X509_free(x);
                }
            }
            ERR_clear_error();
            pClose(store, 0);
        }
    }
    FreeLibrary(hmod);
    return loaded;
}

#ifdef NEXTENDO_BCAT_TESTING
int nextendo_bcat_test_windows_root_store(const char *tls_probe_host, uint16_t tls_probe_port) {
    net_platform_init();
    ERR_clear_error();
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return -1;
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    int ncerts = nb_load_windows_root_store(ctx);
    if (ncerts <= 0) {
        SSL_CTX_free(ctx);
        return -1;
    }
    if (!tls_probe_host || !*tls_probe_host) {
        SSL_CTX_free(ctx);
        return ncerts;
    }
    // Optional TLS-only handshake probe (zero HTTP data, zero credentials) verifying peer + hostname/IP against ROOT.
    char port_s[16];
    snprintf(port_s, sizeof port_s, "%u", (unsigned)(tls_probe_port ? tls_probe_port : 443u));
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(tls_probe_host, port_s, &hints, &res) != 0 || !res) {
        SSL_CTX_free(ctx);
        return -3;
    }
    int64_t deadline = nb_now_ms() + 5000LL;
    net_sock_t sock = NET_BAD_SOCK;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == NET_BAD_SOCK) continue;
        nb_set_nonblocking(sock, true);
        int cr = connect(sock, ai->ai_addr, (nb_socklen_t)ai->ai_addrlen);
        if (cr != 0) {
            int werr = WSAGetLastError();
            if (werr != WSAEWOULDBLOCK && werr != WSAEINPROGRESS) {
                NB_CLOSE_SOCK(sock); sock = NET_BAD_SOCK; continue;
            }
            if (nb_wait_sock(sock, true, true, deadline, NULL) != 1) {
                NB_CLOSE_SOCK(sock); sock = NET_BAD_SOCK; continue;
            }
            int soerr = 0;
            nb_socklen_t sl = (nb_socklen_t)sizeof soerr;
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&soerr, &sl) != 0 || soerr != 0) {
                NB_CLOSE_SOCK(sock); sock = NET_BAD_SOCK; continue;
            }
        }
        break;
    }
    freeaddrinfo(res);
    if (sock == NET_BAD_SOCK) {
        SSL_CTX_free(ctx);
        return -3;
    }
    SSL *ssl = SSL_new(ctx);
    if (!ssl) { NB_CLOSE_SOCK(sock); SSL_CTX_free(ctx); return -2; }
    SSL_set_tlsext_host_name(ssl, tls_probe_host);
    X509_VERIFY_PARAM *vp = SSL_get0_param(ssl);
    if (!vp || (X509_VERIFY_PARAM_set1_ip_asc(vp, tls_probe_host) != 1 &&
                X509_VERIFY_PARAM_set1_host(vp, tls_probe_host, 0) != 1)) {
        SSL_free(ssl); NB_CLOSE_SOCK(sock); SSL_CTX_free(ctx); return -2;
    }
    SSL_set_fd(ssl, (int)sock);
    int rc = -2;
    for (;;) {
        int hr = SSL_connect(ssl);
        if (hr == 1) {
            rc = (SSL_get_verify_result(ssl) == X509_V_OK) ? ncerts : -2;
            break;
        }
        int e = SSL_get_error(ssl, hr);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            if (nb_wait_sock(sock, e == SSL_ERROR_WANT_WRITE, false, deadline, NULL) != 1) {
                rc = -3;
                break;
            }
            continue;
        }
        rc = -2;
        break;
    }
    SSL_free(ssl);
    NB_CLOSE_SOCK(sock);
    SSL_CTX_free(ctx);
    return rc;
}
#endif
#endif

static bool nb_parse_chunked(const uint8_t *in, size_t in_len, uint8_t **out_buf, size_t *out_len, size_t max_bytes) {
    uint8_t *dst = NULL;
    size_t used = 0, cap = 0, pos = 0;
    for (;;) {
        if (pos >= in_len) { free(dst); return false; }
        const uint8_t *nl = memchr(in + pos, '\n', in_len - pos);
        if (!nl || nl == in + pos || *(nl - 1) != '\r') { free(dst); return false; }
        size_t llen = (size_t)(nl - (in + pos)) - 1;  // strip \r
        if (llen == 0 || llen > 64) { free(dst); return false; }

        // Parse strictly hex digits up to optional ';' chunk extension
        size_t hlen = 0;
        while (hlen < llen && in[pos + hlen] != ';') hlen++;
        if (hlen == 0 || hlen > 16) { free(dst); return false; }
        uint64_t csz = 0;
        for (size_t i = 0; i < hlen; i++) {
            unsigned char ch = in[pos + i];
            unsigned digit;
            if (ch >= '0' && ch <= '9') digit = (unsigned)(ch - '0');
            else if (ch >= 'a' && ch <= 'f') digit = 10u + (unsigned)(ch - 'a');
            else if (ch >= 'A' && ch <= 'F') digit = 10u + (unsigned)(ch - 'A');
            else { free(dst); return false; }
            if (csz > (UINT64_MAX >> 4)) { free(dst); return false; }
            csz = (csz << 4) | digit;
        }
        pos = (size_t)(nl - in) + 1;

        if (csz == 0) {
            // Require terminating \r\n (empty trailer) or valid trailer lines ending with \r\n, and NO extra bytes!
            for (;;) {
                if (pos + 2 > in_len) { free(dst); return false; }
                if (in[pos] == '\r' && in[pos + 1] == '\n') {
                    pos += 2;
                    if (pos != in_len) { free(dst); return false; }  // reject trailing bytes after chunked end
                    *out_buf = dst;
                    *out_len = used;
                    return true;
                }
                const uint8_t *tnl = memchr(in + pos, '\n', in_len - pos);
                if (!tnl || tnl == in + pos || *(tnl - 1) != '\r') { free(dst); return false; }
                pos = (size_t)(tnl - in) + 1;
            }
        }
        if (csz > max_bytes || used + (size_t)csz > max_bytes) { free(dst); return false; }
        if (pos + (size_t)csz + 2 > in_len) { free(dst); return false; }
        if (used + (size_t)csz > cap) {
            size_t ncap = cap ? cap * 2 : 4096;
            while (ncap < used + (size_t)csz) ncap *= 2;
            uint8_t *nb = realloc(dst, ncap);
            if (!nb) { free(dst); return false; }
            dst = nb;
            cap = ncap;
        }
        memcpy(dst + used, in + pos, (size_t)csz);
        used += (size_t)csz;
        pos += (size_t)csz;
        if (in[pos] != '\r' || in[pos + 1] != '\n') { free(dst); return false; }
        pos += 2;
    }
}

static bool ci_eq_n(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    if (alen != blen) return false;
    for (size_t i = 0; i < alen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    }
    return true;
}

static NextendoBcatStatus nb_https_get(const char *host, uint16_t port, const char *path, const char *test_ca_pem,
                                       int timeout_sec, size_t max_body, const volatile int *cancel_flag,
                                       int *out_http_status, uint8_t **out_body, size_t *out_len) {
    *out_http_status = 0;
    *out_body = NULL;
    *out_len = 0;

    if (nb_is_cancelled(cancel_flag)) return NEXTENDO_BCAT_CANCELLED;
    if (!net_is_enabled()) return NEXTENDO_BCAT_OFFLINE;
    net_platform_init();
    ERR_clear_error();

    int64_t deadline = nb_now_ms() + (int64_t)(timeout_sec > 0 ? timeout_sec : NEXTENDO_BCAT_DEFAULT_TIMEOUT) * 1000LL;

    char port_s[16];
    snprintf(port_s, sizeof port_s, "%u", (unsigned)port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    // (getaddrinfo has no deadline or cancel of its own, and the async variants are per platform - getaddrinfo_a,
    // GetAddrInfoEx - so a cancel, a net_enabled toggle or bcat_reset (which joins the worker) is seen only after the
    // resolver returns: its own timeout, not measured here, and a delay rather than a hang. A detached resolver thread
    // would hide that at the cost of a thread that can outlive the reset; kept simple until it is shown to matter.)
    if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) return NEXTENDO_BCAT_ERR_NET;

    // Non-blocking connect with shared total deadline across all addresses (A2-HIGH-1)
    net_sock_t sock = NET_BAD_SOCK;
    bool offline_abort = false;
    bool cancel_abort = false;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (nb_is_cancelled(cancel_flag)) { cancel_abort = true; break; }
        if (!net_is_enabled()) { offline_abort = true; break; }
        if (nb_now_ms() >= deadline) break;
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == NET_BAD_SOCK) continue;
        nb_set_nonblocking(sock, true);
        int cr = connect(sock, ai->ai_addr, (nb_socklen_t)ai->ai_addrlen);
        if (cr != 0) {
#ifdef _WIN32
            int werr = WSAGetLastError();
            bool in_progress = (werr == WSAEWOULDBLOCK || werr == WSAEINPROGRESS);
#else
            bool in_progress = (errno == EINPROGRESS);
#endif
            if (!in_progress) {
                NB_CLOSE_SOCK(sock);
                sock = NET_BAD_SOCK;
                continue;  // synchronous failure: fail over to next address immediately
            }
            int w = nb_wait_sock(sock, true, true, deadline, cancel_flag);
            if (w == -1) { NB_CLOSE_SOCK(sock); sock = NET_BAD_SOCK; offline_abort = true; break; }
            if (w == -2) { NB_CLOSE_SOCK(sock); sock = NET_BAD_SOCK; cancel_abort = true; break; }
            if (w == 0) { NB_CLOSE_SOCK(sock); sock = NET_BAD_SOCK; continue; }
            int soerr = 0;
            nb_socklen_t sl = (nb_socklen_t)sizeof soerr;
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&soerr, &sl) != 0 || soerr != 0) {
                NB_CLOSE_SOCK(sock);
                sock = NET_BAD_SOCK;
                continue;
            }
        }
        break;
    }
    freeaddrinfo(res);
    if (cancel_abort) return NEXTENDO_BCAT_CANCELLED;
    if (offline_abort) return NEXTENDO_BCAT_OFFLINE;
    if (sock == NET_BAD_SOCK) return NEXTENDO_BCAT_ERR_NET;

    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL *ssl = NULL;
    uint8_t *raw = NULL;
    NextendoBcatStatus st = NEXTENDO_BCAT_ERR_TLS;

    if (!ctx) goto done;
    SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY);
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);

    bool trust_ok = false;
    if (test_ca_pem && *test_ca_pem) {
        trust_ok = nb_load_pem_ca(ctx, test_ca_pem);
    } else {
        trust_ok = SSL_CTX_set_default_verify_paths(ctx) == 1;
#ifdef _WIN32
        if (nb_load_windows_root_store(ctx) > 0) trust_ok = true;
#elif defined(__APPLE__)
        {
            FILE *f = fopen("/etc/ssl/cert.pem", "rb");
            if (f) {
                fclose(f);
                if (SSL_CTX_load_verify_locations(ctx, "/etc/ssl/cert.pem", NULL) == 1) trust_ok = true;
            }
        }
#else
        static const char *const ca_files[] = {
            "/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
            "/etc/ssl/ca-bundle.pem", "/etc/ssl/cert.pem",
            "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem"
        };
        for (size_t i = 0; i < sizeof ca_files / sizeof *ca_files; i++) {
            FILE *f = fopen(ca_files[i], "rb");
            if (f) {
                fclose(f);
                if (SSL_CTX_load_verify_locations(ctx, ca_files[i], NULL) == 1) trust_ok = true;
            }
        }
#endif
    }
    if (!trust_ok) goto done;

    ssl = SSL_new(ctx);
    if (!ssl) goto done;
    SSL_set_tlsext_host_name(ssl, host);
    X509_VERIFY_PARAM *vp = SSL_get0_param(ssl);
    if (!vp) goto done;
    if (X509_VERIFY_PARAM_set1_ip_asc(vp, host) != 1) {
        if (X509_VERIFY_PARAM_set1_host(vp, host, 0) != 1) goto done;
    }
    SSL_set_fd(ssl, (int)sock);

    // Non-blocking TLS handshake respecting deadline, cancel_flag, and net_is_enabled()
    for (;;) {
        if (nb_is_cancelled(cancel_flag)) { st = NEXTENDO_BCAT_CANCELLED; goto done; }
        if (!net_is_enabled()) { st = NEXTENDO_BCAT_OFFLINE; goto done; }
        int hr = SSL_connect(ssl);
        if (hr == 1) break;
        int e = SSL_get_error(ssl, hr);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            int w = nb_wait_sock(sock, e == SSL_ERROR_WANT_WRITE, false, deadline, cancel_flag);
            if (w == -1) { st = NEXTENDO_BCAT_OFFLINE; goto done; }
            if (w == -2) { st = NEXTENDO_BCAT_CANCELLED; goto done; }
            if (w == 0) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
            continue;
        }
        st = NEXTENDO_BCAT_ERR_TLS;
        goto done;
    }
    if (SSL_get_verify_result(ssl) != X509_V_OK) { st = NEXTENDO_BCAT_ERR_TLS; goto done; }

    // No tokens, cookies, or user credentials are sent to the public BCAT endpoint.
    char req[512];
    int req_len = snprintf(req, sizeof req,
                           "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: PokeV-Recomp\r\nAccept: application/zip\r\nConnection: close\r\n\r\n",
                           path, host);
    if (req_len <= 0 || (size_t)req_len >= sizeof req) { st = NEXTENDO_BCAT_ERR_NET; goto done; }

    size_t sent = 0;
    while (sent < (size_t)req_len) {
        if (nb_is_cancelled(cancel_flag)) { st = NEXTENDO_BCAT_CANCELLED; goto done; }
        if (!net_is_enabled()) { st = NEXTENDO_BCAT_OFFLINE; goto done; }
        int k = SSL_write(ssl, req + sent, (int)((size_t)req_len - sent));
        if (k > 0) { sent += (size_t)k; continue; }
        int e = SSL_get_error(ssl, k);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            int w = nb_wait_sock(sock, e == SSL_ERROR_WANT_WRITE, false, deadline, cancel_flag);
            if (w == -1) { st = NEXTENDO_BCAT_OFFLINE; goto done; }
            if (w == -2) { st = NEXTENDO_BCAT_CANCELLED; goto done; }
            if (w == 0) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
            continue;
        }
        st = NEXTENDO_BCAT_ERR_NET;
        goto done;
    }

    size_t cap = 8192, used = 0;
    size_t max_wire = max_body + NB_MAX_HDR_BYTES;
    raw = malloc(cap + 1);
    if (!raw) { st = NEXTENDO_BCAT_ERR_IO; goto done; }

    bool clean_eof = false;
    for (;;) {
        if (nb_is_cancelled(cancel_flag)) { st = NEXTENDO_BCAT_CANCELLED; goto done; }
        if (!net_is_enabled()) { st = NEXTENDO_BCAT_OFFLINE; goto done; }
        if (nb_now_ms() >= deadline) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
        if (used + 4096 > cap) {
            size_t ncap = cap * 2;
            if (ncap > max_wire + 4096) ncap = max_wire + 4096;
            if (ncap <= used) { st = NEXTENDO_BCAT_ERR_LIMIT; goto done; }
            uint8_t *nb = realloc(raw, ncap + 1);
            if (!nb) { st = NEXTENDO_BCAT_ERR_IO; goto done; }
            raw = nb;
            cap = ncap;
        }
        int k = SSL_read(ssl, raw + used, (int)(cap - used));
        if (k > 0) {
            used += (size_t)k;
            if (used > max_wire) { st = NEXTENDO_BCAT_ERR_LIMIT; goto done; }
            continue;
        }
        int e = SSL_get_error(ssl, k);
        if (e == SSL_ERROR_ZERO_RETURN) { clean_eof = true; break; }
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            int w = nb_wait_sock(sock, e == SSL_ERROR_WANT_WRITE, false, deadline, cancel_flag);
            if (w == -1) { st = NEXTENDO_BCAT_OFFLINE; goto done; }
            if (w == -2) { st = NEXTENDO_BCAT_CANCELLED; goto done; }
            if (w == 0) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
            continue;
        }
        if (e == SSL_ERROR_SYSCALL && k == 0 && !ERR_peek_error()) break;
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
        if (e == SSL_ERROR_SSL && ERR_GET_REASON(ERR_peek_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
            ERR_clear_error();  // A2-LOW-1: clear consumed EOF error from OpenSSL thread queue
            break;
        }
#endif
        st = NEXTENDO_BCAT_ERR_NET;
        goto done;
    }
    raw[used] = '\0';  // explicit NUL termination (HIGH-3)

    // Strict HTTP/1.1 status line and header parsing (HIGH-3)
    const uint8_t *sep = NULL;
    for (size_t i = 0; i + 4 <= used; i++) {
        if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
            sep = raw + i;
            break;
        }
    }
    if (!sep) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
    size_t hdr_len = (size_t)(sep - raw);
    if (hdr_len > NB_MAX_HDR_BYTES) { st = NEXTENDO_BCAT_ERR_NET; goto done; }

    // Reject NUL bytes anywhere inside headers
    if (memchr(raw, '\0', hdr_len) != NULL) { st = NEXTENDO_BCAT_ERR_NET; goto done; }

    const char *first_crlf = strstr((const char *)raw, "\r\n");
    if (!first_crlf || (size_t)(first_crlf - (const char *)raw) > hdr_len) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
    size_t sl_len = (size_t)(first_crlf - (const char *)raw);
    if (sl_len < 12 || (strncmp((const char *)raw, "HTTP/1.1 ", 9) != 0 && strncmp((const char *)raw, "HTTP/1.0 ", 9) != 0) ||
        !isdigit(raw[9]) || !isdigit(raw[10]) || !isdigit(raw[11]) ||
        (sl_len > 12 && raw[12] != ' ')) {
        st = NEXTENDO_BCAT_ERR_NET;
        goto done;
    }
    int code = (raw[9] - '0') * 100 + (raw[10] - '0') * 10 + (raw[11] - '0');
    *out_http_status = code;
    if (code == 204 || code == 404) { st = NEXTENDO_BCAT_NO_BUNDLE; goto done; }
    if (code != 200) { st = NEXTENDO_BCAT_ERR_NET; goto done; }

    // Scan every header line strictly: reject duplicate CL, duplicate/unsupported TE, and TE+CL ambiguity
    int cl_count = 0, te_count = 0;
    bool te_chunked = false;
    uint64_t cl_val = 0;

    const char *hp = first_crlf + 2;
    const char *hend = (const char *)raw + hdr_len;
    while (hp < hend) {
        const char *eol = strstr(hp, "\r\n");
        if (!eol || eol > hend) eol = hend;
        size_t llen = (size_t)(eol - hp);
        const char *colon = memchr(hp, ':', llen);
        if (!colon || colon == hp) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
        size_t klen = (size_t)(colon - hp);
        const char *val = colon + 1;
        size_t vlen = llen - klen - 1;
        while (vlen > 0 && (*val == ' ' || *val == '\t')) val++, vlen--;
        while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) vlen--;

        if (ci_eq_n(hp, klen, "content-length")) {
            cl_count++;
            if (cl_count > 1 || vlen == 0) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
            uint64_t acc = 0;
            for (size_t i = 0; i < vlen; i++) {
                if (!isdigit((unsigned char)val[i])) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
                unsigned d = (unsigned)(val[i] - '0');
                if (acc > (UINT64_MAX - d) / 10u) { st = NEXTENDO_BCAT_ERR_LIMIT; goto done; }
                acc = acc * 10u + d;
            }
            cl_val = acc;
        } else if (ci_eq_n(hp, klen, "transfer-encoding")) {
            te_count++;
            if (te_count > 1 || !ci_eq_n(val, vlen, "chunked")) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
            te_chunked = true;
        }
        hp = (eol < hend) ? (eol + 2) : hend;
    }

    if (cl_count > 0 && te_count > 0) { st = NEXTENDO_BCAT_ERR_NET; goto done; }  // ambiguous framing

    const uint8_t *body_ptr = sep + 4;
    size_t body_avail = used - (hdr_len + 4);

    if (te_chunked) {
        if (!nb_parse_chunked(body_ptr, body_avail, out_body, out_len, max_body)) {
            st = NEXTENDO_BCAT_ERR_NET;
            goto done;
        }
        st = NEXTENDO_BCAT_OK;
    } else if (cl_count == 1) {
        if (cl_val > max_body) { st = NEXTENDO_BCAT_ERR_LIMIT; goto done; }
        if (body_avail != (size_t)cl_val) { st = NEXTENDO_BCAT_ERR_NET; goto done; }
        uint8_t *copy = malloc(cl_val ? (size_t)cl_val : 1u);
        if (!copy) { st = NEXTENDO_BCAT_ERR_IO; goto done; }
        if (cl_val) memcpy(copy, body_ptr, (size_t)cl_val);
        *out_body = copy;
        *out_len = (size_t)cl_val;
        st = NEXTENDO_BCAT_OK;
    } else if (clean_eof && body_avail <= max_body) {
        uint8_t *copy = malloc(body_avail ? body_avail : 1u);
        if (!copy) { st = NEXTENDO_BCAT_ERR_IO; goto done; }
        if (body_avail) memcpy(copy, body_ptr, body_avail);
        *out_body = copy;
        *out_len = body_avail;
        st = NEXTENDO_BCAT_OK;
    } else {
        st = NEXTENDO_BCAT_ERR_NET;
    }

done:
    free(raw);
    if (ssl) SSL_free(ssl);
    if (ctx) SSL_CTX_free(ctx);
    NB_CLOSE_SOCK(sock);
    return st;
}
#endif

NextendoBcatStatus nextendo_bcat_fetch_ex(uint64_t title_id, const char *dest_dir, bool force_refresh,
                                          const volatile int *cancel_flag) {
    if (nb_is_cancelled(cancel_flag)) return NEXTENDO_BCAT_CANCELLED;
    if (!net_is_enabled()) return NEXTENDO_BCAT_OFFLINE;
    if (!nextendo_bcat_title_supported(title_id)) return NEXTENDO_BCAT_UNSUPPORTED_TITLE;
    if (!dest_dir || !*dest_dir) return NEXTENDO_BCAT_ERR_IO;

    // Phase 1: briefly lock dest_dir ONLY to validate path, recover orphans, and check existing local cache.
    uint64_t tok = 0;
    NextendoBcatStatus acq = nb_dest_acquire(dest_dir, cancel_flag, true, &tok);
    if (acq != NEXTENDO_BCAT_OK) return acq;
    if (!nb_validate_and_prepare_dest(dest_dir, false)) {
        nb_dest_release(tok);
        return NEXTENDO_BCAT_ERR_SECURITY;
    }
    nb_recover_and_clean(dest_dir);
    bool already_cached = !force_refresh && nb_has_valid_local_cache(dest_dir);
    nb_dest_release(tok);
    if (already_cached) return NEXTENDO_BCAT_CACHED;

#ifndef HAVE_OPENSSL
    return NEXTENDO_BCAT_ERR_TLS;
#else
    char host[256];
    uint16_t port;
    char *ca_pem = NULL;
    int timeout_sec;
    size_t lim_zip;

    pthread_mutex_lock(&g_nb_lock);
#ifdef NEXTENDO_BCAT_TESTING
    if (g_test_host[0]) {
        snprintf(host, sizeof host, "%s", g_test_host);
        port = g_test_port;
        ca_pem = g_test_ca_pem ? strdup(g_test_ca_pem) : NULL;
        timeout_sec = g_test_timeout;
    } else
#endif
    {
        snprintf(host, sizeof host, "%s", NB_DEFAULT_HOST);
        port = NB_DEFAULT_PORT;
        timeout_sec = NEXTENDO_BCAT_DEFAULT_TIMEOUT;
    }
    lim_zip = g_lim_zip;
    pthread_mutex_unlock(&g_nb_lock);

    char path[64];
    snprintf(path, sizeof path, "/api/bcat/%016llx", (unsigned long long)title_id);

    // Phase 2: network I/O runs WITHOUT holding any destination or install lock (A2-MEDIUM-2).
    int http_status = 0;
    uint8_t *zip_buf = NULL;
    size_t zip_len = 0;
    NextendoBcatStatus st = nb_https_get(host, port, path, ca_pem, timeout_sec, lim_zip, cancel_flag,
                                         &http_status, &zip_buf, &zip_len);
    free(ca_pem);

    if (st != NEXTENDO_BCAT_OK) {
        LOG("[bcat-dl] title %016llx: fetch failed (%s, http=%d)\n",
            (unsigned long long)title_id, nextendo_bcat_status_name(st), http_status);
        free(zip_buf);
        return st;
    }

    // Phase 3: acquire per-destination lock ONLY for staging/validation/atomic swap.
    tok = 0;
    acq = nb_dest_acquire(dest_dir, cancel_flag, true, &tok);
    if (acq != NEXTENDO_BCAT_OK) {
        free(zip_buf);
        return acq;
    }
    if (!force_refresh && nb_has_valid_local_cache(dest_dir)) {
        // Another concurrent worker for the same dest_dir already installed a valid cache while we downloaded.
        nb_dest_release(tok);
        free(zip_buf);
        return NEXTENDO_BCAT_CACHED;
    }
    st = install_zip_locked(zip_buf, zip_len, dest_dir, true, cancel_flag);
    nb_dest_release(tok);
    free(zip_buf);
    LOG("[bcat-dl] title %016llx: install %s (%zu bytes zip)\n",
        (unsigned long long)title_id, nextendo_bcat_status_name(st), zip_len);
    return st;
#endif
}

NextendoBcatStatus nextendo_bcat_fetch(uint64_t title_id, const char *dest_dir, bool force_refresh) {
    return nextendo_bcat_fetch_ex(title_id, dest_dir, force_refresh, NULL);
}

static BcatFetchOutcome bcat_fetch_hook_ex(uint64_t title_id, const char *dest_dir, const volatile int *cancel_flag) {
    if (nb_is_cancelled(cancel_flag)) return BCAT_FETCH_CANCELLED;
    if (!net_is_enabled()) return BCAT_FETCH_OFFLINE;
    NextendoBcatStatus st = nextendo_bcat_fetch_ex(title_id, dest_dir, false, cancel_flag);
    if (st == NEXTENDO_BCAT_OK || st == NEXTENDO_BCAT_CACHED) return BCAT_FETCH_OK;
    if (st == NEXTENDO_BCAT_CANCELLED) return BCAT_FETCH_CANCELLED;
    if (st == NEXTENDO_BCAT_OFFLINE) return BCAT_FETCH_OFFLINE;
    return BCAT_FETCH_FAILED;
}

static void bcat_recover_hook(const char *dest_dir) {
    if (!dest_dir || !*dest_dir) return;
    uint64_t tok = 0;
    if (nb_dest_acquire(dest_dir, NULL, false, &tok) != NEXTENDO_BCAT_OK) return;
    if (nb_validate_and_prepare_dest(dest_dir, false)) nb_recover_and_clean(dest_dir);
    nb_dest_release(tok);
}

// Registration (hooks for bcat.c): a constructor, so it runs before main on Linux, Windows (MinGW / MSYS2) and macOS
// (clang) alike - tools/test_nextendo_bcat.py relies on it on all three in CI. It only runs if this object is linked:
// the Makefile's RT_SRC takes every runtime/services/*.c (wildcard), so keep the file there, and if it ever moves into a
// static library reference a symbol from it (or call this from an init function) or the hooks silently go missing.
__attribute__((constructor))
static void nextendo_bcat_register(void) {
    bcat_set_fetch_hook_ex(bcat_fetch_hook_ex);
    bcat_set_recover_hook(bcat_recover_hook);
}
