// HD texture pack reads (runtime/nvn/hd_read.c) against a fake backend: the .dds parser (valid, truncated, malformed
// headers, and a fuzz run of mutated ones), the pack index (a texture in the pack or not), and the read-ahead queue -
// a file read once for two textures, a failed read falling back (the .png or the game's image), HD turned off, a
// texture destroyed or rewritten while its file is read, the frame and read-ahead limits, oldest-first reads, the pause
// when GPU memory is near its budget, shutdown with reads in flight, and a stress run with 4 readers that checks every
// request's buffer and image end exactly once (taken by a texture or freed; the GPU copy flag set iff installed).
// Built and run by tools/test_hd_read.py (also with -fsanitize=undefined, trapping).
#include "../runtime/nvn/hd_read.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sched.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
static void sleep_us(unsigned us) {
    if (us >= 3000) {
        struct timespec ts = {us / 1000000, (us % 1000000) * 1000L};
        nanosleep(&ts, NULL);
        return;
    }
    // (short ones spin: Windows' sleeps are a timer tick, ~1-15 ms)
    for (uint64_t end = mono_us() + us; mono_us() < end;) sched_yield();
}

// ================================================================== the parser
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

// a header as tools/za/hd_pack.py writes it (texconv): DX10, or a legacy fourcc when dxgi is 0
static void mk_header(uint8_t *d, uint32_t w, uint32_t h, uint32_t levels, const char *fourcc, uint32_t dxgi) {
    memset(d, 0, HD_DDS_HEADER);
    memcpy(d, "DDS ", 4);
    put32(d + 4, 124);
    put32(d + 12, h), put32(d + 16, w), put32(d + 28, levels);
    put32(d + 76, 32);
    memcpy(d + 84, fourcc, 4);
    if (!strcmp(fourcc, "DX10")) put32(d + 128, dxgi), put32(d + 132, 3), put32(d + 140, 1);
}

// a level chain's bytes, the slow way
static uint64_t chain_bytes(uint32_t w, uint32_t h, uint32_t levels, uint32_t bpb) {
    uint64_t t = 0;
    for (uint32_t i = 0; i < levels; i++) {
        uint64_t lw = w, lh = h;
        for (uint32_t k = 0; k < i; k++) lw = lw > 1 ? lw / 2 : 1, lh = lh > 1 ? lh / 2 : 1;
        t += ((lw + 3) / 4) * ((lh + 3) / 4) * bpb;
    }
    return t;
}

static void test_parser(void) {
    uint8_t d[HD_DDS_HEADER];
    HdDds o;
    // valid: the pack's 2048 BC7 with its 12 levels (5.6 MB); a 1024 x 256 sRGB BC7; legacy DXT1 / DXT5; one level
    mk_header(d, 2048, 2048, 12, "DX10", HD_DXGI_BC7);
    uint64_t t = chain_bytes(2048, 2048, 12, 16);
    CHECK(hd_dds_layout(d, sizeof d, 148 + t, &o) == HD_DDS_OK && o.total == t && o.off == 148 && o.bpb == 16 &&
          o.levels == 12, "2048 BC7: total %llu", (unsigned long long)o.total);
    CHECK(t == 5592432, "2048 BC7 chain %llu", (unsigned long long)t);
    mk_header(d, 1024, 256, 11, "DX10", HD_DXGI_BC7_SRGB);
    CHECK(hd_dds_layout(d, sizeof d, 148 + chain_bytes(1024, 256, 11, 16), &o) == HD_DDS_OK && o.dxgi == HD_DXGI_BC7_SRGB,
          "1024x256 sRGB");
    CHECK(hd_dds_level_dim(256, 9) == 1 && hd_dds_level_dim(1024, 10) == 1 && hd_dds_level_bytes(&o, 10) == 16, "last level");
    mk_header(d, 64, 64, 7, "DXT1", 0);
    CHECK(hd_dds_layout(d, sizeof d, 128 + chain_bytes(64, 64, 7, 8), &o) == HD_DDS_OK && o.off == 128 && o.bpb == 8 &&
          o.dxgi == HD_DXGI_BC1, "DXT1");
    mk_header(d, 64, 32, 0, "DXT5", 0);
    CHECK(hd_dds_layout(d, 128, 128 + 2048, &o) == HD_DDS_OK && o.levels == 1 && o.total == 2048 && o.dxgi == HD_DXGI_BC3,
          "DXT5, levels 0 = 1, a 128-byte header");
    mk_header(d, 3, 5, 3, "DX10", HD_DXGI_BC1);  // (not multiples of 4: whole blocks)
    CHECK(hd_dds_layout(d, sizeof d, 1000, &o) == HD_DDS_OK && o.total == (1 * 2 + 1 * 1 + 1 * 1) * 8, "3x5: %llu",
          (unsigned long long)o.total);
    mk_header(d, 16384, 16384, 15, "DX10", HD_DXGI_BC7);
    t = chain_bytes(16384, 16384, 15, 16);
    CHECK(hd_dds_layout(d, sizeof d, 148 + t, &o) == HD_DDS_OK && o.total == t, "16384 full chain");

    // truncated: one byte short; a header cut short
    mk_header(d, 2048, 2048, 12, "DX10", HD_DXGI_BC7);
    CHECK(hd_dds_layout(d, sizeof d, 148 + 5592432 - 1, &o) == HD_DDS_TRUNCATED, "1 byte short");
    CHECK(hd_dds_layout(d, sizeof d, 100, &o) == HD_DDS_TRUNCATED, "header only");
    CHECK(hd_dds_layout(d, 140, 1 << 30, &o) == HD_DDS_NOT_DDS, "DX10 header cut short");
    CHECK(hd_dds_layout(d, 100, 1 << 30, &o) == HD_DDS_NOT_DDS, "header cut short");

    // malformed
    mk_header(d, 64, 64, 1, "DX10", HD_DXGI_BC7);
    d[0] = 'X';
    CHECK(hd_dds_layout(d, sizeof d, 1 << 20, &o) == HD_DDS_NOT_DDS, "magic");
    mk_header(d, 64, 64, 1, "DX10", HD_DXGI_BC7);
    put32(d + 4, 0);
    CHECK(hd_dds_layout(d, sizeof d, 1 << 20, &o) == HD_DDS_NOT_DDS, "header size field");
    mk_header(d, 64, 64, 1, "DX10", 28);  // (RGBA8: not a pack format)
    CHECK(hd_dds_layout(d, sizeof d, 1 << 20, &o) == HD_DDS_FORMAT, "RGBA8");
    mk_header(d, 64, 64, 1, "DXT3", 0);
    CHECK(hd_dds_layout(d, sizeof d, 1 << 20, &o) == HD_DDS_FORMAT, "DXT3");
    mk_header(d, 64, 64, 1, "DX10", HD_DXGI_BC7);
    put32(d + 140, 6);  // (a cube's array of 6)
    CHECK(hd_dds_layout(d, sizeof d, 1 << 20, &o) == HD_DDS_FORMAT, "array");
    mk_header(d, 64, 64, 1, "DX10", HD_DXGI_BC7);
    put32(d + 132, 4);  // (3D)
    CHECK(hd_dds_layout(d, sizeof d, 1 << 20, &o) == HD_DDS_FORMAT, "3D");
    mk_header(d, 0, 64, 1, "DX10", HD_DXGI_BC7);
    CHECK(hd_dds_layout(d, sizeof d, 1 << 20, &o) == HD_DDS_SIZE, "width 0");
    mk_header(d, 64, 16385, 1, "DX10", HD_DXGI_BC7);
    CHECK(hd_dds_layout(d, sizeof d, 1ull << 40, &o) == HD_DDS_SIZE, "height 16385");
    mk_header(d, 0xffffffffu, 0xffffffffu, 1, "DX10", HD_DXGI_BC7);  // ((lw + 3) / 4 in 32 bits wrapped)
    CHECK(hd_dds_layout(d, sizeof d, ~0ull, &o) == HD_DDS_SIZE, "4G x 4G");
    // levels: the review's case (>= 32: shifts past the width; billions: a loop that never ends), past the chain
    uint32_t bad_levels[] = {13, 16, 32, 33, 1000, 0x7fffffffu, 0xffffffffu};
    for (size_t i = 0; i < sizeof bad_levels / sizeof *bad_levels; i++) {
        mk_header(d, 2048, 2048, bad_levels[i], "DX10", HD_DXGI_BC7);
        CHECK(hd_dds_layout(d, sizeof d, ~0ull, &o) == HD_DDS_LEVELS, "levels %u", bad_levels[i]);
    }
    mk_header(d, 4, 4, 2, "DX10", HD_DXGI_BC7);  // (4 x 4 has 3 levels: 4, 2, 1)
    CHECK(hd_dds_layout(d, sizeof d, 1 << 20, &o) == HD_DDS_OK, "4x4 with 2 levels");
    put32(d + 28, 4);
    CHECK(hd_dds_layout(d, sizeof d, 1 << 20, &o) == HD_DDS_LEVELS, "4x4 with 4 levels");
    for (int e = HD_DDS_OK; e <= HD_DDS_TRUNCATED; e++) CHECK(strcmp(hd_dds_why(e), "?"), "why %d", e);
}

// mutated headers: either refused, or a layout whose every bound holds and whose total is right
static void test_parser_fuzz(int n) {
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    int ok = 0;
    for (int i = 0; i < n; i++) {
        seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
        uint8_t d[HD_DDS_HEADER];
        static const struct { const char *cc; uint32_t dxgi; } kinds[] = {
            {"DX10", HD_DXGI_BC7}, {"DX10", HD_DXGI_BC1_SRGB}, {"DXT1", 0}, {"DXT5", 0}};
        int k = seed & 3;
        mk_header(d, 1u << (seed >> 2) % 13, 1u << (seed >> 6) % 13, (seed >> 10) % 14, kinds[k].cc, kinds[k].dxgi);
        int muts = (seed >> 20) % 4;
        for (int m = 0; m < muts; m++) {
            uint64_t r = seed >> (24 + m * 10);
            static const int fields[] = {4, 12, 16, 28, 84, 128, 132, 140};
            int f = fields[r % 8];
            uint32_t v = r & 0x40 ? (uint32_t)(seed * 2654435761u) : (uint32_t)((seed >> 40) % 40);
            put32(d + f, v);
        }
        size_t len = seed >> 50 & 1 ? HD_DDS_HEADER : 64 + (seed >> 51) % 85;
        uint64_t file_len = (seed >> 52) & 1 ? ~0ull : (seed >> 53) % (64ull << 20);
        HdDds o;
        int e = hd_dds_layout(d, len, file_len, &o);
        CHECK(e >= HD_DDS_OK && e <= HD_DDS_TRUNCATED, "fuzz %d: error %d", i, e);
        if (e != HD_DDS_OK) continue;
        ok++;
        CHECK(o.w >= 1 && o.h >= 1 && o.w <= HD_DDS_MAX_DIM && o.h <= HD_DDS_MAX_DIM && o.levels >= 1 &&
              o.levels <= HD_DDS_MAX_LEVELS && (o.bpb == 8 || o.bpb == 16) && o.off <= len &&
              o.off + o.total <= file_len && o.total == chain_bytes(o.w, o.h, o.levels, o.bpb),
              "fuzz %d: %ux%u levels %u total %llu", i, o.w, o.h, o.levels, (unsigned long long)o.total);
    }
    printf("parser fuzz: %d headers, %d accepted\n", n, ok);
    CHECK(ok > n / 20 && ok < n, "fuzz accepted %d of %d", ok, n);
}

// ================================================================== the pack index
static void touch(const char *dir, const char *name) {
    char p[256];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "wb");
    if (f) fclose(f);
}

static void test_index(const char *tmp) {
    char dir[200];
    snprintf(dir, sizeof dir, "%s/hd", tmp);
    HdSet s = {0};
    CHECK(hd_set_scan(&s, dir) == 0 && !hd_set_has(&s, 1), "no folder");
    MKDIR(dir);
    CHECK(hd_set_scan(&s, dir) == 0 && !hd_set_has(&s, 1), "empty folder");
    touch(dir, "00000000000000ff.dds");
    touch(dir, "00000000000000ff.png");  // (both: once)
    touch(dir, "FEDCBA9876543210.png");
    touch(dir, "0000000000000001.dds");
    touch(dir, "000000000000002.dds");    // (15 digits)
    touch(dir, "0000000000000003.ddss");
    touch(dir, "0000000000000004.jpg");
    touch(dir, "000000000000000g.dds");
    touch(dir, "hd.log");
    CHECK(hd_set_scan(&s, dir) == 3, "count %d", s.n);
    CHECK(hd_set_has(&s, 0xff) && hd_set_has(&s, 1) && hd_set_has(&s, 0xfedcba9876543210ull), "in the pack");
    CHECK(!hd_set_has(&s, 2) && !hd_set_has(&s, 3) && !hd_set_has(&s, 4) && !hd_set_has(&s, 0) && !hd_set_has(&s, ~0ull),
          "not in the pack");
    char name[32];
    for (int i = 0; i < 3000; i++) snprintf(name, sizeof name, "%016llx.dds", 0x1000ull + i * 7919ull), touch(dir, name);
    CHECK(hd_set_scan(&s, dir) == 3003, "rescan count %d", s.n);
    int found = 0;
    for (int i = 0; i < 3000; i++) found += hd_set_has(&s, 0x1000ull + i * 7919ull) && !hd_set_has(&s, 0x1001ull + i * 7919ull);
    CHECK(found == 3000, "found %d of 3000", found);
    free(s.h);
}

// ================================================================== a pack's manifest (pack.txt)
static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (f) fputs(text, f), fclose(f);
}

static void test_manifest(const char *tmp) {
    char dir[200], path[260], why[400];
    snprintf(dir, sizeof dir, "%s/pack", tmp);
    MKDIR(dir);
    snprintf(path, sizeof path, "%s/pack.txt", dir);
    CHECK(hd_pack_check(dir, "tex_hash_full", 1, why, sizeof why) && strstr(why, "before"), "no pack.txt: %s", why);
    CHECK(!hd_pack_check(dir, "tex_hash_full", 2, why, sizeof why), "no pack.txt is version 1 only");
    write_file(path, "pokev-hd-pack\nhash tex_hash_full 1\n");
    CHECK(hd_pack_check(dir, "tex_hash_full", 1, why, sizeof why), "matching: %s", why);
    CHECK(!hd_pack_check(dir, "tex_hash_full", 2, why, sizeof why) && strstr(why, "version 1") && strstr(why, "version 2"),
          "older version: %s", why);
    CHECK(!hd_pack_check(dir, "hash_full", 1, why, sizeof why), "another hash");
    write_file(path, "pokev-hd-pack\nhash hash_full 1\n");
    CHECK(hd_pack_check(dir, "hash_full", 1, why, sizeof why) && !hd_pack_check(dir, "tex_hash_full", 1, why, sizeof why),
          "the old hash's pack");
    write_file(path, "pokev-hd-pack\n");
    CHECK(!hd_pack_check(dir, "tex_hash_full", 1, why, sizeof why) && strstr(why, "no \"hash\""), "no hash line: %s", why);
    write_file(path, "");
    CHECK(!hd_pack_check(dir, "tex_hash_full", 1, why, sizeof why), "empty pack.txt");
}

// ================================================================== the fake backend
enum { FK_OK, FK_FAIL, FK_NO_ROOM };
#define NFILES 512
#define NTEX 128
static struct {
    int kind[NFILES];
    uint64_t size[NFILES];
    bool png[NFILES];
    atomic_int delay_us, gate;  // (gate: reads wait while it's 1)
    atomic_ullong clock;
    atomic_int reads, order[64], reading, reading_peak;
    atomic_ullong next_id;
    bool hd_on;
    bool strict;  // (installs only into textures that want the file)
} F;
// (dead: calls with a destroyed texture - in the game, freed memory)
typedef struct { uint64_t h; bool alive; uint64_t img; int installs, fallbacks, wrong, dead; } Tex;
static Tex tex[NTEX];
// every buffer and image the fake made: how it ended (0: not yet; 1: freed; 2: taken by a texture)
#define NIDS 200000
static atomic_int id_end[NIDS], id_installs[NIDS];
static atomic_int frees, frees_wrong;

static uint64_t file_of(uint64_t h) { return h % NFILES; }

static int f_read(void *u, HdReq *r) {
    (void)u;
    int n = atomic_fetch_add(&F.reads, 1);
    if (n < 64) F.order[n] = (int)r->h;
    int now = atomic_fetch_add(&F.reading, 1) + 1;
    for (int p = F.reading_peak; now > p && !atomic_compare_exchange_weak(&F.reading_peak, &p, now);) {}
    while (F.gate) sleep_us(200);
    if (F.delay_us) sleep_us(F.delay_us);
    atomic_fetch_sub(&F.reading, 1);
    uint64_t f = file_of(r->h);
    if (F.kind[f] == FK_FAIL) return HDQ_FAILED;
    if (F.kind[f] == FK_NO_ROOM) return HDQ_NO_ROOM;
    r->o.total = F.size[f];
    r->buf = atomic_fetch_add(&F.next_id, 1);
    r->img = atomic_fetch_add(&F.next_id, 1);
    return HDQ_READ;
}
static bool f_want(void *u, void *t, uint64_t h) {
    (void)u;
    Tex *x = t;
    x->dead += !x->alive;
    return F.hd_on && x->alive && x->h == h;
}
static bool f_install(void *u, void *t, HdReq *r) {
    (void)u;
    Tex *x = t;
    x->dead += !x->alive;
    if (F.strict && !(x->alive && x->h == r->h)) x->wrong++;
    uint64_t img = r->img;
    if (img) r->img = 0;  // (taken)
    else img = atomic_fetch_add(&F.next_id, 1);  // (a second texture: an image of its own)
    if (x->img && x->img < NIDS) id_end[x->img] = 1;  // (its earlier image freed with it)
    x->img = img;
    if (img < NIDS) id_end[img] = 2;
    if (r->buf < NIDS) id_installs[r->buf]++;
    r->copied = true;
    x->installs++;
    return true;
}
static bool f_fallback(void *u, void *t, uint64_t h) {
    (void)u;
    Tex *x = t;
    x->dead += !x->alive;
    x->fallbacks++;
    return F.png[file_of(h)];
}
static void f_free(void *u, HdReq *r) {
    (void)u;
    frees++;
    if (r->buf) {
        if (r->buf >= NIDS || id_end[r->buf]) frees_wrong++;
        else id_end[r->buf] = 1;
        if (r->copied != (id_installs[r->buf] > 0)) frees_wrong++;
    } else if (r->copied) frees_wrong++;
    if (r->img) {
        if (r->img >= NIDS || id_end[r->img]) frees_wrong++;
        else id_end[r->img] = 1;
    }
}
static uint64_t f_now(void *u) { (void)u; return F.clock; }
static const HdOps ops = {f_read, f_want, f_install, f_fallback, f_free, f_now, NULL};

static void reset(void) {
    memset(&F, 0, sizeof F);
    memset(tex, 0, sizeof tex);
    for (int i = 0; i < NIDS; i++) id_end[i] = id_installs[i] = 0;
    frees = frees_wrong = 0;
    F.next_id = 1;
    F.hd_on = true;
    for (int i = 0; i < NFILES; i++) F.size[i] = 1 << 20;
    for (int i = 0; i < NTEX; i++) tex[i].alive = true;
}

static int req_state(HdQueue *q, uint64_t h) {
    pthread_mutex_lock(&q->mu);
    int st = -1;
    for (HdReq *r = q->head; r; r = r->next)
        if (r->h == h) st = r->state;
    pthread_mutex_unlock(&q->mu);
    return st;
}
// until h's request is done reading (a second at most)
static bool wait_done(HdQueue *q, uint64_t h) {
    for (int i = 0; i < 5000; i++) {
        int st = req_state(q, h);
        if (st == HDQ_READ || st == HDQ_FAILED || st == HDQ_NO_ROOM) return true;
        sleep_us(200);
    }
    return false;
}
static int listed(HdQueue *q) {
    pthread_mutex_lock(&q->mu);
    int n = 0;
    for (HdReq *r = q->head; r; r = r->next) n++;
    pthread_mutex_unlock(&q->mu);
    return n;
}
// frames until nothing waits (two seconds at most)
static void drain(HdQueue *q) {
    for (int i = 0; i < 10000 && q->wait_n; i++) hdq_frame(q), sleep_us(200);
}
// every buffer and image ended once, and none is left
static void check_ends(const char *what) {
    int open = 0;
    for (uint64_t i = 1; i < F.next_id && i < NIDS; i++) open += !id_end[i];
    CHECK(!open && !frees_wrong, "%s: %d buffers / images never ended, %d wrong frees", what, open, frees_wrong);
}

// ================================================================== the queue
static void test_async(void) {
    reset();
    HdQueue q;
    hdq_init(&q, &ops, 2, 256 << 20, 48 << 20);
    tex[0].h = tex[1].h = 7;
    F.gate = 1;
    CHECK(!hdq_ask(&q, &tex[0], 7, "7.dds"), "first ask: the game's image for now");
    CHECK(!hdq_ask(&q, &tex[0], 7, "7.dds") && q.wait_n == 1, "asked twice: one wait");
    hdq_frame(&q);
    CHECK(tex[0].installs == 0, "installed before its read");
    F.gate = 0;
    CHECK(wait_done(&q, 7) && req_state(&q, 7) == HDQ_READ, "read");
    // a second texture with the same contents: on the spot, its own image (the first one's is the request's)
    CHECK(hdq_ask(&q, &tex[1], 7, "7.dds") && tex[1].installs == 1, "same contents on the spot");
    hdq_frame(&q);
    CHECK(tex[0].installs == 1 && q.given == 2 && q.given_bytes == 2 << 20, "given %llu", (unsigned long long)q.given);
    CHECK(listed(&q) == 0 && frees == 1 && q.ahead == 0, "request done: listed %d frees %d", listed(&q), frees);
    CHECK(F.reads == 1, "read once: %d", F.reads);
    hdq_stop(&q);
    check_ends("async");
}

static void test_failed(void) {
    reset();
    HdQueue q;
    hdq_init(&q, &ops, 1, 256 << 20, 48 << 20);
    F.kind[3] = FK_FAIL, F.png[3] = true;  // (a broken .dds with a .png)
    F.kind[4] = FK_FAIL;                   // (a broken .dds alone: the game's image)
    tex[0].h = tex[2].h = 3, tex[1].h = 4;
    hdq_ask(&q, &tex[0], 3, "3.dds");
    hdq_ask(&q, &tex[1], 4, "4.dds");
    CHECK(wait_done(&q, 3) && wait_done(&q, 4), "reads");
    CHECK(hdq_ask(&q, &tex[2], 3, "3.dds") && tex[2].fallbacks == 1, "failed file: the .png on the spot");
    hdq_frame(&q);
    CHECK(tex[0].fallbacks == 1 && tex[0].installs == 0 && tex[1].fallbacks == 1 && tex[1].installs == 0,
          "fallbacks %d %d", tex[0].fallbacks, tex[1].fallbacks);
    CHECK(q.failed == 2 && listed(&q) == 0 && frees == 2, "failed %llu", (unsigned long long)q.failed);
    hdq_stop(&q);
    check_ends("failed");
}

// HD off (F1), destroyed, rewritten: the read file goes unused and is freed
static void test_unwanted(void) {
    reset();
    HdQueue q;
    hdq_init(&q, &ops, 2, 256 << 20, 48 << 20);
    for (int i = 0; i < 4; i++) tex[i].h = 20 + i;
    F.gate = 1;
    for (int i = 0; i < 4; i++) hdq_ask(&q, &tex[i], 20 + i, "x.dds");
    F.hd_on = false;  // (tex 0, 1: HD off meanwhile)
    hdq_frame(&q);
    F.gate = 0;
    CHECK(wait_done(&q, 20) && wait_done(&q, 21), "reads");
    drain(&q);
    CHECK(tex[0].installs + tex[1].installs == 0, "installed with HD off");
    F.hd_on = true;
    // (tex 2 destroyed, tex 3 rewritten, while their files are read)
    F.gate = 1;
    for (int i = 0; i < 4; i++) tex[i].h = 30 + i, hdq_ask(&q, &tex[i], 30 + i, "x.dds");
    hdq_forget(&q, &tex[2]);
    tex[2].alive = false;
    tex[3].h = 99;
    F.gate = 0;
    drain(&q);
    CHECK(tex[0].installs == 1 && tex[1].installs == 1 && tex[2].installs == 0 && tex[3].installs == 0,
          "installs %d %d %d %d", tex[0].installs, tex[1].installs, tex[2].installs, tex[3].installs);
    CHECK(listed(&q) == 0 && frees == 8, "listed %d frees %d", listed(&q), frees);
    CHECK(!tex[2].dead, "destroyed texture used %d times", tex[2].dead);
    // (a texture made again at a destroyed one's address asks again: a new request)
    tex[2].alive = true, tex[2].h = 32;
    hdq_ask(&q, &tex[2], 32, "x.dds");
    drain(&q);
    CHECK(tex[2].installs == 1, "address reused");
    hdq_stop(&q);
    check_ends("unwanted");
}

// at most frame_max bytes given a frame (and one file past it), ahead_max read ahead (and one file a reader)
static void test_limits(void) {
    reset();
    HdQueue q;
    hdq_init(&q, &ops, 2, 64 << 20, 48 << 20);
    for (int i = 0; i < 10; i++) F.size[40 + i] = 30 << 20, tex[i].h = 40 + i;
    for (int i = 0; i < 10; i++) hdq_ask(&q, &tex[i], 40 + i, "x.dds");
    sleep_us(100000);
    CHECK(F.reads <= 4, "read ahead past its limit: %d", F.reads);
    pthread_mutex_lock(&q.mu);
    uint64_t ahead = q.ahead;
    pthread_mutex_unlock(&q.mu);
    CHECK(ahead <= (64u << 20) + 2 * (30u << 20), "ahead %llu", (unsigned long long)ahead);
    int frames = 0;
    while (q.wait_n && frames < 10000) {
        uint64_t before = q.given_bytes;
        hdq_frame(&q);
        CHECK(q.given_bytes - before <= (48u << 20) + (30u << 20), "frame gave %llu", (unsigned long long)(q.given_bytes - before));
        frames++;
        sleep_us(500);
    }
    CHECK(q.given == 10 && frames >= 5, "given %llu in %d frames", (unsigned long long)q.given, frames);
    hdq_stop(&q);
    check_ends("limits");
}

// oldest first: one reader, ten requests made while it's held
static void test_fifo(void) {
    reset();
    HdQueue q;
    hdq_init(&q, &ops, 1, 256 << 20, 48 << 20);
    F.gate = 1;
    for (int i = 0; i < 10; i++) tex[i].h = 100 + i, hdq_ask(&q, &tex[i], 100 + i, "x.dds");
    sleep_us(20000);
    F.gate = 0;
    drain(&q);
    int in_order = 1;
    for (int i = 0; i < 10; i++) in_order &= F.order[i] == 100 + i;
    CHECK(in_order && F.reads == 10, "read order %d %d %d ... %d", F.order[0], F.order[1], F.order[2], F.order[9]);
    hdq_stop(&q);
    check_ends("fifo");
}

// GPU memory near its budget: the game's image, and no new requests for a while
static void test_no_room(void) {
    reset();
    HdQueue q;
    hdq_init(&q, &ops, 1, 256 << 20, 48 << 20);
    F.kind[50] = FK_NO_ROOM;
    F.clock = 1000;
    tex[0].h = 50, tex[1].h = 51, tex[2].h = 52;
    hdq_ask(&q, &tex[0], 50, "x.dds");
    CHECK(wait_done(&q, 50), "read");
    hdq_frame(&q);
    CHECK(tex[0].installs == 0 && tex[0].fallbacks == 0 && q.no_room == 1 && listed(&q) == 0, "no room: the game's image");
    F.clock += HDQ_NO_ROOM_PAUSE_NS - 1;
    CHECK(!hdq_ask(&q, &tex[1], 51, "x.dds") && q.skipped == 1 && listed(&q) == 0 && q.wait_n == 0, "paused");
    F.clock += 1;
    hdq_ask(&q, &tex[2], 52, "x.dds");
    drain(&q);
    CHECK(tex[2].installs == 1, "after the pause");
    hdq_stop(&q);
    check_ends("no room");
}

// shutdown with reads in flight and requests read but not given
static void test_stop(void) {
    reset();
    HdQueue q;
    hdq_init(&q, &ops, 4, 256 << 20, 48 << 20);
    F.delay_us = 20000;
    for (int i = 0; i < 40; i++) tex[i].h = 200 + i, hdq_ask(&q, &tex[i], 200 + i, "x.dds");
    sleep_us(30000);
    hdq_stop(&q);
    CHECK(frees == 40 && q.wait_n == 0 && !q.head, "stop: frees %d", frees);
    check_ends("stop");
    // (stopped before any request: no readers)
    reset();
    hdq_init(&q, &ops, 2, 256 << 20, 48 << 20);
    hdq_stop(&q);
    CHECK(frees == 0, "empty stop");
}

// 4 readers against a render thread asking, destroying, rewriting, turning HD off and on, frames in between
static void test_stress(int rounds) {
    reset();
    F.strict = true;
    uint64_t seed = 12345;
    for (int i = 0; i < NFILES; i++) {
        seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
        F.kind[i] = seed % 1000 < 850 ? FK_OK : seed % 1000 < 995 ? FK_FAIL : FK_NO_ROOM;
        F.png[i] = seed >> 8 & 1;
        F.size[i] = (1 + seed % 6) << 20;
    }
    HdQueue q;
    hdq_init(&q, &ops, 4, 24 << 20, 12 << 20);
    for (int i = 0; i < NTEX; i++) tex[i].h = i;
    int asks = 0;
    for (int n = 0; n < rounds; n++) {
        seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
        Tex *t = &tex[seed % NTEX];
        int what = seed >> 8 & 63;
        if (what < 40) {  // (an upload: new contents, asked for)
            t->alive = true, t->h = seed >> 20 & 1023;
            hdq_ask(&q, t, t->h, "x.dds"), asks++;
        } else if (what < 46) {  // (destroyed)
            hdq_forget(&q, t);
            t->alive = false;
        } else if (what < 50) t->h = ~0ull;  // (rewritten by the game: contents not in the pack)
        else if (what == 50) F.hd_on = !F.hd_on;
        else if (what < 58) {
            hdq_frame(&q);
            F.clock += 50000000;  // (50 ms a frame: a no-room pause lasts 40 frames)
        } else sleep_us(seed >> 30 & 255);
    }
    F.hd_on = true;
    drain(&q);
    CHECK(q.wait_n == 0 && listed(&q) == 0, "left waiting %d, listed %d", q.wait_n, listed(&q));
    int wrong = 0, dead = 0;
    for (int i = 0; i < NTEX; i++) wrong += tex[i].wrong, dead += tex[i].dead;
    CHECK(!wrong && !dead, "%d installs into textures that didn't want them, %d calls with destroyed ones", wrong, dead);
    hdq_stop(&q);
    // (the textures' own images end with them)
    for (int i = 0; i < NTEX; i++)
        if (tex[i].img && tex[i].img < NIDS) id_end[tex[i].img] = 1;
    check_ends("stress");
    printf("stress: %d asks, %llu given, %llu failed, %llu no room, %llu skipped, %d reads, %d frees, %d reading at once\n",
           asks, (unsigned long long)q.given, (unsigned long long)q.failed, (unsigned long long)q.no_room,
           (unsigned long long)q.skipped, F.reads, frees, F.reading_peak);
    CHECK(q.given > 100 && q.failed > 10, "stress too thin");
}

int main(int argc, char **argv) {
    const char *tmp = argc > 1 ? argv[1] : ".";
    test_parser();
    test_parser_fuzz(200000);
    test_index(tmp);
    test_manifest(tmp);
    test_async();
    test_failed();
    test_unwanted();
    test_limits();
    test_fifo();
    test_no_room();
    test_stop();
    for (int i = 0; i < 3; i++) test_stress(20000);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
