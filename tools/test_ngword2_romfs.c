// Unit tests for synthetic NgWord2 RomFS generation (romfs_build_flat_mem), read-only MemStorage IStorage,
// fsp-srv cmd 202 (OpenDataStorageByDataId) precedence/isolation, and concurrent initialization/reads.
#define TEST_USE_REAL_ROMFS_BUILD
#include "test_host_fs.h"

#include <pthread.h>
#include <stdio.h>
#include <zlib.h>

#define ROMFS_EMPTY 0xFFFFFFFFu
#define EXPECTED_NGWORD2_IMG_SIZE 3164u

static uint32_t romfs_test_name_hash(uint32_t parent, const char *name) {
    uint32_t h = parent ^ 123456789u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        h = ((h >> 5) | (h << 27)) ^ *p;
    return h;
}

static uint32_t get32_le(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint64_t get64_le(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static Service *call_cmd202(uint8_t storage_id, uint64_t data_id, uint32_t *out_res) {
    uint8_t raw[16] = {0};
    raw[0] = storage_id;
    memcpy(raw + 8, &data_id, 8);
    IpcReq req = {.cmd = 202, .data = raw};
    IpcResp resp = {0};
    Service dummy = {0};
    fsp_srv(&dummy, &req, &resp);
    if (out_res) *out_res = resp.result;
    if (resp.result == 0) {
        assert(resp.nobjects == 1 && resp.objects[0] != NULL);
        return resp.objects[0];
    }
    assert(resp.nobjects == 0);
    return NULL;
}

static uint64_t storage_get_size(Service *s) {
    IpcReq req = {.cmd = 4};
    IpcResp resp = {0};
    s->handler(s, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 8);
    return get64_le(resp.data);
}

static uint32_t storage_read(Service *s, uint64_t off, void *dst, uint64_t len, uint64_t buf_cap) {
    uint64_t args[2] = {off, len};
    IpcReq req = {.cmd = 0, .data = (const uint8_t *)args, .nb = 1};
    req.b[0] = (IpcBuf){(uintptr_t)dst, buf_cap};
    IpcResp resp = {0};
    s->handler(s, &req, &resp);
    return resp.result;
}

static void close_storage(Service *s) {
    if (s->on_close) {
        s->on_close(s);
        assert(s->state == NULL);
    } else if (s->state) {
        Storage *st = s->state;
        if (st->fd >= 0) close(st->fd);
        free(st);
    }
    free(s);
}

// Lookup a root-level file in a RomFS image using the exact Horizon RomFS hash/table format.
static bool romfs_lookup_root(const uint8_t *img, uint64_t img_size, const char *filename,
                              uint64_t *out_data_off, uint64_t *out_file_size) {
    assert(img_size >= 0x50);
    uint64_t hdr_size = get64_le(img + 0x00);
    uint64_t fhash_off = get64_le(img + 0x28);
    uint64_t fhash_sz = get64_le(img + 0x30);
    uint64_t fmeta_off = get64_le(img + 0x38);
    uint64_t fmeta_sz = get64_le(img + 0x40);
    uint64_t data_start = get64_le(img + 0x48);
    assert(hdr_size == 0x50 && data_start == ROMFS_DATA_START);
    assert(fhash_off + fhash_sz <= img_size && fmeta_off + fmeta_sz <= img_size);

    uint32_t nb = (uint32_t)(fhash_sz / 4);
    uint32_t h = romfs_test_name_hash(0, filename) % nb;
    uint32_t cur = get32_le(img + fhash_off + 4ull * h);
    int steps = 0;
    while (cur != ROMFS_EMPTY) {
        assert(++steps <= 64);
        assert(cur + 0x20 <= fmeta_sz);
        const uint8_t *e = img + fmeta_off + cur;
        uint32_t parent = get32_le(e + 0);
        uint64_t doff = get64_le(e + 8);
        uint64_t fsz = get64_le(e + 16);
        uint32_t next = get32_le(e + 24);
        uint32_t nlen = get32_le(e + 28);
        assert(cur + 0x20 + nlen <= fmeta_sz);
        if (parent == 0 && nlen == strlen(filename) && memcmp(e + 0x20, filename, nlen) == 0) {
            if (out_data_off) *out_data_off = doff;
            if (out_file_size) *out_file_size = fsz;
            return true;
        }
        cur = next;
    }
    return false;
}

static void test_romfs_structure_and_shared_offsets(void) {
    const uint8_t *img = NULL;
    uint64_t img_size = 0, cache_size = 0;
    assert(ngword2_romfs_get(&img, &img_size, &cache_size));
    assert(img != NULL && img_size == EXPECTED_NGWORD2_IMG_SIZE);
    assert(cache_size == 2616 && cache_size <= 0x2000);

    // Header checks
    uint64_t hdr_size = get64_le(img + 0x00);
    uint64_t dhash_off = get64_le(img + 0x08);
    uint64_t dhash_sz = get64_le(img + 0x10);
    uint64_t dmeta_off = get64_le(img + 0x18);
    uint64_t dmeta_sz = get64_le(img + 0x20);
    uint64_t fhash_off = get64_le(img + 0x28);
    uint64_t fhash_sz = get64_le(img + 0x30);
    uint64_t fmeta_off = get64_le(img + 0x38);
    uint64_t fmeta_sz = get64_le(img + 0x40);
    uint64_t data_start = get64_le(img + 0x48);

    assert(hdr_size == 0x50);
    assert(data_start == 0x200);
    assert(dhash_sz == 12 && dmeta_sz == 24 && fhash_sz == 212 && fmeta_sz == 2368);
    assert(dmeta_off == dhash_off + dhash_sz);
    assert(fhash_off == dmeta_off + dmeta_sz);
    assert(fmeta_off == fhash_off + fhash_sz);
    assert(fmeta_off + fmeta_sz == img_size);

    // Exact SDK GetRequiredWorkingMemorySize formula (0x70081d80ec..0x70081d8114)
    uint64_t sdk_cache = (dhash_sz + dmeta_sz + fhash_sz + fmeta_sz + 7ull) & ~7ull;
    if (sdk_cache < 0x20) sdk_cache = 0x20;
    assert(sdk_cache == cache_size && sdk_cache == 2616 && sdk_cache <= 0x2000);

    // Lookup version.dat
    uint64_t ver_off = 0, ver_sz = 0;
    assert(romfs_lookup_root(img, img_size, "version.dat", &ver_off, &ver_sz));
    assert(ver_sz == 4);
    const uint8_t *ver = img + data_start + ver_off;
    assert(ver[0] == 0x00 && ver[1] == 0x00 && ver[2] == 0x00 && ver[3] == 0x01);

    // Lookup all 51 ac_*_nx files, confirm shared 24-byte GZIP block, and decompress via zlib
    static const char *const suffixes[3] = {"not_b_nx", "b1_nx", "b2_nx"};
    uint64_t shared_off = UINT64_MAX;
    for (int t = 0; t < 3; t++) {
        for (int lang = -1; lang < 16; lang++) {
            char name[64];
            if (lang < 0) snprintf(name, sizeof name, "ac_common_%s", suffixes[t]);
            else snprintf(name, sizeof name, "ac_%d_%s", lang, suffixes[t]);
            uint64_t doff = 0, fsz = 0;
            assert(romfs_lookup_root(img, img_size, name, &doff, &fsz));
            assert(fsz == 24);
            if (shared_off == UINT64_MAX) shared_off = doff;
            else assert(doff == shared_off);
            assert((doff & 15ull) == 0);
            const uint8_t *gz = img + data_start + doff;
            assert(gz[0] == 0x1f && gz[1] == 0x8b && gz[2] == 0x08);
            assert(get32_le(gz + fsz - 4) == 195);
        }
    }
    assert(shared_off != ver_off);

    // Decompress the shared GZIP block with zlib (RFC 1952) and verify exact 195 zero bytes
    {
        uint8_t out[256];
        memset(out, 0xCC, sizeof out);
        z_stream zs = {0};
        zs.next_in = (Bytef *)(uintptr_t)(img + data_start + shared_off);
        zs.avail_in = 24;
        zs.next_out = out;
        zs.avail_out = sizeof out;
        assert(inflateInit2(&zs, 16 + MAX_WBITS) == Z_OK);
        assert(inflate(&zs, Z_FINISH) == Z_STREAM_END);
        assert(zs.total_out == 195);
        assert(inflateEnd(&zs) == Z_OK);
        for (int k = 0; k < 195; k++) assert(out[k] == 0x00);
        assert(out[195] == 0xCC);
    }

    // Negative lookup
    assert(!romfs_lookup_root(img, img_size, "nonexistent.dat", NULL, NULL));
    assert(!romfs_lookup_root(img, img_size, "ac_16_b1_nx", NULL, NULL));
}

static void test_mem_storage_and_cmd202_contract(const char *tmp_root) {
    char romfs_dir[1024];
    snprintf(romfs_dir, sizeof romfs_dir, "%s/romfs", tmp_root);
    g_romfs_dir = romfs_dir;

    // 1. Unknown System Data ID -> 2002-1001
    uint32_t res = 0;
    assert(call_cmd202(3, 0x0100000000000999ULL, &res) == NULL);
    assert(res == MAKE_RESULT(2, 1001));

    // 2. NgWord2 ID with non-BuiltInSystem storage_id (e.g. AOC=0/4/5) -> must NOT return synthetic NgWord2
    assert(call_cmd202(0, NGWORD2_DATA_ID, &res) == NULL && res == MAKE_RESULT(2, 1001));
    assert(call_cmd202(4, NGWORD2_DATA_ID, &res) == NULL && res == MAKE_RESULT(2, 1001));
    assert(call_cmd202(5, NGWORD2_DATA_ID, &res) == NULL && res == MAKE_RESULT(2, 1001));

    // 3. BuiltInSystem (3) + NgWord2 ID -> synthetic IStorage(ngword2)
    Service *svc = call_cmd202(3, NGWORD2_DATA_ID, &res);
    assert(svc != NULL && res == 0 && strcmp(svc->name, "IStorage(ngword2)") == 0);
    uint64_t sz = storage_get_size(svc);
    assert(sz == EXPECTED_NGWORD2_IMG_SIZE);

    // Full read
    uint8_t full[EXPECTED_NGWORD2_IMG_SIZE];
    memset(full, 0xAA, sizeof full);
    assert(storage_read(svc, 0, full, sizeof full, sizeof full) == 0);
    assert(get64_le(full) == 0x50);

    // Partial read (header + mid-table)
    uint8_t hdr[0x50];
    assert(storage_read(svc, 0, hdr, sizeof hdr, sizeof hdr) == 0);
    assert(memcmp(hdr, full, sizeof hdr) == 0);
    uint8_t slice[37];
    assert(storage_read(svc, 0x200, slice, sizeof slice, sizeof slice) == 0);
    assert(memcmp(slice, full + 0x200, sizeof slice) == 0);

    // Read crossing EOF -> tail zero-filled
    uint8_t tail[64];
    memset(tail, 0xCC, sizeof tail);
    assert(storage_read(svc, sz - 10, tail, sizeof tail, sizeof tail) == 0);
    assert(memcmp(tail, full + sz - 10, 10) == 0);
    for (int i = 10; i < 64; i++) assert(tail[i] == 0);

    // Read completely past EOF -> all zeros
    uint8_t past[32];
    memset(past, 0xDD, sizeof past);
    assert(storage_read(svc, sz + 1024, past, sizeof past, sizeof past) == 0);
    for (int i = 0; i < 32; i++) assert(past[i] == 0);

    // Read with request size > B buffer capacity -> clamped safely to buffer capacity
    uint8_t small[16], guard[16];
    memset(guard, 0xEE, sizeof guard);
    uint8_t combo[32];
    memset(combo, 0xEE, sizeof combo);
    assert(storage_read(svc, 0, combo, 64, 16) == 0);
    assert(memcmp(combo, full, 16) == 0);
    assert(memcmp(combo + 16, guard, 16) == 0);
    (void)small;

    // Read with missing B buffer -> error 2-6001
    {
        uint64_t args[2] = {0, 16};
        IpcReq bad = {.cmd = 0, .data = (const uint8_t *)args, .nb = 0};
        IpcResp bad_resp = {0};
        svc->handler(svc, &bad, &bad_resp);
        assert(bad_resp.result == MAKE_RESULT(2, 6001));
    }

    // Close service cleanly (must free MemStorage state without freeing singleton buffer)
    close_storage(svc);

    // 4. Real DLC/AOC file in aoc/<id>.bin remains completely independent
    char aoc_dir[1100], aoc_file[1200];
    snprintf(aoc_dir, sizeof aoc_dir, "%s/aoc", tmp_root);
    assert(mkdir(aoc_dir, 0755) == 0);
    snprintf(aoc_file, sizeof aoc_file, "%s/01008f6008c5f001.bin", aoc_dir);
    put_file(aoc_file, 0x5A, 128);
    Service *aoc = call_cmd202(4, 0x01008f6008c5f001ULL, &res);
    assert(aoc != NULL && res == 0 && strcmp(aoc->name, "IStorage(aoc)") == 0);
    assert(storage_get_size(aoc) == 128);
    uint8_t aoc_buf[128];
    assert(storage_read(aoc, 0, aoc_buf, sizeof aoc_buf, sizeof aoc_buf) == 0);
    for (int i = 0; i < 128; i++) assert(aoc_buf[i] == 0x5A);
    close_storage(aoc);

    // 5. Real user System Data in systemdata/0100000000000823.bin takes precedence over synthetic fallback
    char sd_dir[1100], sd_file[1200];
    snprintf(sd_dir, sizeof sd_dir, "%s/systemdata", tmp_root);
    assert(mkdir(sd_dir, 0755) == 0);
    snprintf(sd_file, sizeof sd_file, "%s/0100000000000823.bin", sd_dir);
    put_file(sd_file, 0xA5, 256);
    Service *real_sd = call_cmd202(3, NGWORD2_DATA_ID, &res);
    assert(real_sd != NULL && res == 0 && strcmp(real_sd->name, "IStorage(aoc)") == 0);
    assert(storage_get_size(real_sd) == 256);
    uint8_t sd_buf[256];
    assert(storage_read(real_sd, 0, sd_buf, sizeof sd_buf, sizeof sd_buf) == 0);
    for (int i = 0; i < 256; i++) assert(sd_buf[i] == 0xA5);
    close_storage(real_sd);
    assert(unlink(sd_file) == 0);
}

#define NTHREADS 16
static pthread_barrier_t g_barrier;
static const uint8_t *g_thread_ptrs[NTHREADS];

static void *concurrency_worker(void *arg) {
    int idx = *(int *)arg;
    pthread_barrier_wait(&g_barrier);
    const uint8_t *buf = NULL;
    uint64_t sz = 0, cache = 0;
    assert(ngword2_romfs_get(&buf, &sz, &cache));
    assert(buf != NULL && sz == EXPECTED_NGWORD2_IMG_SIZE && cache == 2616);
    g_thread_ptrs[idx] = buf;

    for (int iter = 0; iter < 50; iter++) {
        uint32_t res = 0;
        Service *s = call_cmd202(3, NGWORD2_DATA_ID, &res);
        assert(s != NULL && res == 0);
        uint8_t hdr[0x50];
        assert(storage_read(s, 0, hdr, sizeof hdr, sizeof hdr) == 0);
        assert(get64_le(hdr) == 0x50);
        close_storage(s);
    }
    return NULL;
}

static void test_concurrency(const char *tmp_root) {
    char romfs_dir[1024];
    snprintf(romfs_dir, sizeof romfs_dir, "%s/romfs", tmp_root);
    g_romfs_dir = romfs_dir;

    // Reset singleton to force concurrent first-time initialization across all threads
    pthread_mutex_lock(&g_ngword2_lock);
    free(g_ngword2_img);
    g_ngword2_img = NULL;
    g_ngword2_size = 0;
    g_ngword2_cache_size = 0;
    pthread_mutex_unlock(&g_ngword2_lock);

    pthread_t th[NTHREADS];
    int ids[NTHREADS];
    assert(pthread_barrier_init(&g_barrier, NULL, NTHREADS) == 0);
    for (int i = 0; i < NTHREADS; i++) {
        ids[i] = i;
        assert(pthread_create(&th[i], NULL, concurrency_worker, &ids[i]) == 0);
    }
    for (int i = 0; i < NTHREADS; i++) assert(pthread_join(th[i], NULL) == 0);
    pthread_barrier_destroy(&g_barrier);

    for (int i = 1; i < NTHREADS; i++)
        assert(g_thread_ptrs[i] == g_thread_ptrs[0]);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    test_romfs_structure_and_shared_offsets();
    test_mem_storage_and_cmd202_contract(argv[1]);
    test_concurrency(argv[1]);
    puts("NgWord2 synthetic RomFS, MemStorage, cmd 202 precedence/isolation, and concurrency: PASSED");
    return 0;
}
