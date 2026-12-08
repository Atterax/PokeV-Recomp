// Standalone unit and IPC tests for local validated BCAT service (runtime/services/bcat.c).
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hle.h"
#include "ipc.h"
#include "settings.h"
#include "services/bcat.h"
#include "services/net_common.h"

// Minimal thread-safe kernel/settings stubs for standalone BCAT testing
Settings g_settings = {0};
pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_hlock = PTHREAD_MUTEX_INITIALIZER;
static KObject *g_handles[2048];
static uint32_t g_next_handle = 1;

bool bind_settings_load(const char *key, const char *val) { (void)key; (void)val; return false; }
void bind_settings_save(FILE *file) { (void)file; }
bool net_is_enabled(void) { return g_settings.net_enabled; }
void kernel_note_ipc(const char *svc, uint32_t cmd) { (void)svc, (void)cmd; }  // (crash diagnostics: ipc.c's note of a thread's last request; kernel.c's, not under test)

uint32_t kernel_new_handle(KObject *o) {
    pthread_mutex_lock(&g_hlock);
    uint32_t h = g_next_handle++;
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
KEvent *kernel_create_event_pair(uint32_t *writable, uint32_t *readable) {
    KEvent *ev = calloc(1, sizeof *ev);
    ev->type = KOBJ_EVENT;
    uint32_t h = kernel_new_handle(ev);
    if (writable) *writable = h;
    if (readable) *readable = h;
    return ev;
}

int ipc_handle_request(Cpu *c, uint32_t handle);

static IpcResp call_svc(Service *s, uint32_t cmd, const void *in_data, uint32_t in_size,
                        void *b0, uint64_t b0_sz) {
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 4;
    req.cmd = cmd;
    req.data = (const uint8_t *)in_data;
    req.data_size = in_size;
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

static void md5_hex(const uint8_t *data, size_t len, char out[33]) {
    uint8_t d[16];
    bcat_md5(data, len, d);
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i * 2] = hx[d[i] >> 4];
        out[i * 2 + 1] = hx[d[i] & 0xf];
    }
    out[32] = '\0';
}

static void write_file_bytes(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    if (len > 0) assert(fwrite(data, 1, len, f) == len);
    assert(fclose(f) == 0);
}

static void mk_dir(const char *path) { assert(mkdir(path, 0755) == 0); }

// Build a canonical temp directory path under realpath("/tmp") so tests work on both Linux (/tmp) and macOS (/private/tmp).
static void make_canon_tmpdir(const char *prefix, char out[PATH_MAX]) {
    char base[PATH_MAX];
    assert(realpath("/tmp", base) != NULL);
    int n = snprintf(out, PATH_MAX, "%s/%s_XXXXXX", base, prefix);
    assert(n > 0 && (size_t)n < PATH_MAX);
    assert(mkdtemp(out) != NULL);
}

static void poll_sync(Service *bcat_svc, uint32_t cmd, const char *opt_dir, uint32_t *out_status, uint32_t *out_res) {
    char dname[BCAT_NAME_SIZE];
    memset(dname, 0, sizeof dname);
    if (opt_dir) snprintf(dname, sizeof dname, "%s", opt_dir);
    IpcResp r = call_svc(bcat_svc, cmd, opt_dir ? dname : NULL, opt_dir ? sizeof dname : 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *prog = r.objects[0];
    r = call_svc(prog, 0, NULL, 0, NULL, 0);  // GetEvent
    assert(r.result == 0 && r.ncopy == 1);
    KObject *ev = handle_get(r.copy_handles[0]);
    assert(ev && ev->signaled);

    uint8_t impl[0x200];
    memset(impl, 0xaa, sizeof impl);
    r = call_svc(prog, 1, NULL, 0, impl, sizeof impl);  // GetImpl
    assert(r.result == 0);
    memcpy(out_status, impl, 4);
    memcpy(out_res, impl + 4, 4);
    for (size_t i = 8; i < sizeof impl; i++) assert(impl[i] == 0);
    close_svc(prog);
}

// ------------------------------------------------------------------ 1. MD5 & Name validation
static void test_md5_and_names(void) {
    char hex[33];
    md5_hex((const uint8_t *)"", 0, hex);
    assert(strcmp(hex, "d41d8cd98f00b204e9800998ecf8427e") == 0);
    md5_hex((const uint8_t *)"abc", 3, hex);
    assert(strcmp(hex, "900150983cd24fb0d6963f7d28e17f72") == 0);
    md5_hex((const uint8_t *)"message digest", 14, hex);
    assert(strcmp(hex, "f96b697d7cb7938d525a2f31aaf161d0") == 0);

    char out[BCAT_NAME_SIZE];
    char raw[BCAT_NAME_SIZE];

    // Valid directory names
    const char *good_dirs[] = {"raid", "encountOutbreak", "a_b-1", "1234567890123456789012345678901"};
    for (size_t i = 0; i < sizeof good_dirs / sizeof *good_dirs; i++) {
        memset(raw, 0, sizeof raw);
        snprintf(raw, sizeof raw, "%s", good_dirs[i]);
        assert(bcat_dirname_valid(raw, out));
        assert(strcmp(out, good_dirs[i]) == 0);
    }
    // Invalid directory names
    const char *bad_dirs[] = {"", ".", "..", "../raid", "a/b", "a\\b", "raid.1", "bad name"};
    for (size_t i = 0; i < sizeof bad_dirs / sizeof *bad_dirs; i++) {
        memset(raw, 0, sizeof raw);
        snprintf(raw, sizeof raw, "%s", bad_dirs[i]);
        assert(!bcat_dirname_valid(raw, out));
    }
    memset(raw, 'a', sizeof raw);  // 32 chars, no NUL
    assert(!bcat_dirname_valid(raw, out));

    // Valid file names
    const char *good_files[] = {"raid_enemy_array", "data.bin", "a.b_1", "1234567890123456789012345678901"};
    for (size_t i = 0; i < sizeof good_files / sizeof *good_files; i++) {
        memset(raw, 0, sizeof raw);
        snprintf(raw, sizeof raw, "%s", good_files[i]);
        assert(bcat_filename_valid(raw, out));
        assert(strcmp(out, good_files[i]) == 0);
    }
    // Invalid file names (trailing dot, dash, slashes, spaces, empty, 32-char)
    const char *bad_files[] = {"", ".", "..", "foo.", "a/b", "a\\b", "a-b", "bad file"};
    for (size_t i = 0; i < sizeof bad_files / sizeof *bad_files; i++) {
        memset(raw, 0, sizeof raw);
        snprintf(raw, sizeof raw, "%s", bad_files[i]);
        assert(!bcat_filename_valid(raw, out));
    }
    memset(raw, 'f', sizeof raw);
    assert(!bcat_filename_valid(raw, out));
    printf("[test] bcat MD5 and DirectoryName/FileName rules passed\n");
}

// ------------------------------------------------------------------ 2-4. Valid package, missing entities, empty dir
static void test_valid_missing_and_empty_dir(void) {
    char tmp[PATH_MAX];
    make_canon_tmpdir("pokev_bcat_valid", tmp);

    char p_raid[PATH_MAX + 32], p_norm[PATH_MAX + 32], p_empty[PATH_MAX + 32];
    char p_f1[PATH_MAX + 64], p_f2[PATH_MAX + 64], p_f3[PATH_MAX + 64], p_man[PATH_MAX + 64];
    snprintf(p_raid, sizeof p_raid, "%s/raid", tmp);
    snprintf(p_norm, sizeof p_norm, "%s/normal", tmp);
    snprintf(p_empty, sizeof p_empty, "%s/empty_dir", tmp);
    mk_dir(p_raid);
    mk_dir(p_norm);
    mk_dir(p_empty);

    const char *d1 = "raid-event-payload-0123456789abcdef";
    const char *d3 = "normal-header";
    snprintf(p_f1, sizeof p_f1, "%s/event_01.bin", p_raid);
    snprintf(p_f2, sizeof p_f2, "%s/zero.bin", p_raid);
    snprintf(p_f3, sizeof p_f3, "%s/normal_01", p_norm);
    write_file_bytes(p_f1, d1, strlen(d1));
    write_file_bytes(p_f2, "", 0);
    write_file_bytes(p_f3, d3, strlen(d3));

    char h1[33], h2[33], h3[33];
    md5_hex((const uint8_t *)d1, strlen(d1), h1);
    md5_hex((const uint8_t *)"", 0, h2);
    md5_hex((const uint8_t *)d3, strlen(d3), h3);

    char manifest[1024];
    snprintf(manifest, sizeof manifest,
             "# test BCAT manifest\n"
             "raid/event_01.bin %zu %s\n"
             "raid/zero.bin 0 %s\n"
             "normal/normal_01 %zu %s\n"
             "empty_dir/\n",
             strlen(d1), h1, h2, strlen(d3), h3);
    snprintf(p_man, sizeof p_man, "%s/%s", tmp, BCAT_MANIFEST_FILENAME);
    write_file_bytes(p_man, manifest, strlen(manifest));

    bcat_set_cache_dir(tmp);
    g_settings.net_enabled = true;

    Service *creator = service_lookup("bcat:u");
    assert(creator);
    IpcResp r = call_svc(creator, 0, NULL, 0, NULL, 0);  // CreateBcatService
    assert(r.result == 0 && r.nobjects == 1);
    Service *bsvc = r.objects[0];

    // Sync online with valid package -> Done (9), result 0
    uint32_t st = 0, rc = 1;
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);
    poll_sync(bsvc, 10101, "raid", &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);
    poll_sync(bsvc, 10101, "empty_dir", &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);
    poll_sync(bsvc, 10101, "stadium", &st, &rc);  // missing directory -> 0x47a
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_FAILED_OPEN_ENTITY);
    char bad_dir[BCAT_NAME_SIZE] = "../etc";
    r = call_svc(bsvc, 10101, bad_dir, sizeof bad_dir, NULL, 0);
    assert(r.result == BCAT_RESULT_INVALID_ARGUMENT);

    // Offline with valid cache MUST fail closed with BCAT_RESULT_INTERNET_DENIED (0x107a)
    g_settings.net_enabled = false;
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_INTERNET_DENIED);
    poll_sync(bsvc, 10101, "raid", &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_INTERNET_DENIED);
    g_settings.net_enabled = true;

    // Storage enumeration
    r = call_svc(creator, 1, NULL, 0, NULL, 0);  // CreateDeliveryCacheStorageService
    assert(r.result == 0 && r.nobjects == 1);
    Service *sto = r.objects[0];

    char dirs[4][BCAT_NAME_SIZE];
    memset(dirs, 0xcc, sizeof dirs);
    r = call_svc(sto, 10, NULL, 0, dirs, sizeof dirs);
    assert(r.result == 0 && *(int32_t *)r.data == 3);
    assert(strcmp(dirs[0], "raid") == 0 && strcmp(dirs[1], "normal") == 0 && strcmp(dirs[2], "empty_dir") == 0);

    // Small buffer cap respected
    char one_dir[BCAT_NAME_SIZE];
    r = call_svc(sto, 10, NULL, 0, one_dir, sizeof one_dir);
    assert(r.result == 0 && *(int32_t *)r.data == 1 && strcmp(one_dir, "raid") == 0);

    // Valid directory read ("raid")
    r = call_svc(sto, 1, NULL, 0, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *dirsvc = r.objects[0];
    // NotOpen before Open
    r = call_svc(dirsvc, 2, NULL, 0, NULL, 0);
    assert(r.result == BCAT_RESULT_NOT_OPEN);

    char darg[BCAT_NAME_SIZE] = "raid";
    r = call_svc(dirsvc, 0, darg, sizeof darg, NULL, 0);
    assert(r.result == 0);
    // AlreadyOpen on second Open
    r = call_svc(dirsvc, 0, darg, sizeof darg, NULL, 0);
    assert(r.result == BCAT_RESULT_ALREADY_OPEN);

    r = call_svc(dirsvc, 2, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(int32_t *)r.data == 2);
    BcatDirEntry ents[4];
    memset(ents, 0, sizeof ents);
    r = call_svc(dirsvc, 1, NULL, 0, ents, sizeof ents);
    assert(r.result == 0 && *(int32_t *)r.data == 2);
    assert(strcmp(ents[0].name, "event_01.bin") == 0 && ents[0].size == (int64_t)strlen(d1));
    uint8_t exp_md5[16];
    bcat_md5((const uint8_t *)d1, strlen(d1), exp_md5);
    assert(memcmp(ents[0].digest, exp_md5, 16) == 0);
    assert(strcmp(ents[1].name, "zero.bin") == 0 && ents[1].size == 0);
    close_svc(dirsvc);

    // Existing EMPTY directory: Open MUST succeed (0), GetCount = 0, Read count = 0 (NOT 0x47a!)
    r = call_svc(sto, 1, NULL, 0, NULL, 0);
    dirsvc = r.objects[0];
    memset(darg, 0, sizeof darg);
    snprintf(darg, sizeof darg, "empty_dir");
    r = call_svc(dirsvc, 0, darg, sizeof darg, NULL, 0);
    assert(r.result == 0);
    r = call_svc(dirsvc, 2, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(int32_t *)r.data == 0);
    r = call_svc(dirsvc, 1, NULL, 0, ents, sizeof ents);
    assert(r.result == 0 && *(int32_t *)r.data == 0);
    close_svc(dirsvc);

    // Missing directories ("stadium", "encountOutbreak") -> 0x47a
    r = call_svc(sto, 1, NULL, 0, NULL, 0);
    dirsvc = r.objects[0];
    memset(darg, 0, sizeof darg);
    snprintf(darg, sizeof darg, "stadium");
    r = call_svc(dirsvc, 0, darg, sizeof darg, NULL, 0);
    assert(r.result == BCAT_RESULT_FAILED_OPEN_ENTITY);
    // Remains closed after failed Open
    r = call_svc(dirsvc, 2, NULL, 0, NULL, 0);
    assert(r.result == BCAT_RESULT_NOT_OPEN);
    memset(darg, 0, sizeof darg);
    snprintf(darg, sizeof darg, "encountOutbreak");
    r = call_svc(dirsvc, 0, darg, sizeof darg, NULL, 0);
    assert(r.result == BCAT_RESULT_FAILED_OPEN_ENTITY);
    close_svc(dirsvc);

    // Valid file Open, GetSize, GetDigest, Read (full, offset, past EOF, negative offset)
    r = call_svc(sto, 0, NULL, 0, NULL, 0);
    Service *fsvc = r.objects[0];
    assert(call_svc(fsvc, 2, NULL, 0, NULL, 0).result == BCAT_RESULT_NOT_OPEN);
    assert(call_svc(fsvc, 3, NULL, 0, NULL, 0).result == BCAT_RESULT_NOT_OPEN);

    char fargs[2 * BCAT_NAME_SIZE];
    memset(fargs, 0, sizeof fargs);
    snprintf(fargs, BCAT_NAME_SIZE, "raid");
    snprintf(fargs + BCAT_NAME_SIZE, BCAT_NAME_SIZE, "event_01.bin");
    r = call_svc(fsvc, 0, fargs, sizeof fargs, NULL, 0);
    assert(r.result == 0);
    assert(call_svc(fsvc, 0, fargs, sizeof fargs, NULL, 0).result == BCAT_RESULT_ALREADY_OPEN);

    r = call_svc(fsvc, 2, NULL, 0, NULL, 0);
    assert(r.result == 0 && *(int64_t *)r.data == (int64_t)strlen(d1));
    r = call_svc(fsvc, 3, NULL, 0, NULL, 0);
    assert(r.result == 0 && memcmp(r.data, exp_md5, 16) == 0);

    char rbuf[64] = {0};
    int64_t off = 0;
    r = call_svc(fsvc, 1, &off, sizeof off, rbuf, sizeof rbuf);
    assert(r.result == 0 && *(uint64_t *)r.data == strlen(d1) && memcmp(rbuf, d1, strlen(d1)) == 0);

    off = 5;
    memset(rbuf, 0, sizeof rbuf);
    r = call_svc(fsvc, 1, &off, sizeof off, rbuf, 10);
    assert(r.result == 0 && *(uint64_t *)r.data == 10 && memcmp(rbuf, d1 + 5, 10) == 0);

    off = (int64_t)strlen(d1) + 10;
    r = call_svc(fsvc, 1, &off, sizeof off, rbuf, sizeof rbuf);
    assert(r.result == 0 && *(uint64_t *)r.data == 0);

    off = -1;
    r = call_svc(fsvc, 1, &off, sizeof off, rbuf, sizeof rbuf);
    assert(r.result == BCAT_RESULT_INVALID_ARGUMENT);
    close_svc(fsvc);

    // Missing file in existing dir & in empty dir & in missing dir -> 0x47a
    r = call_svc(sto, 0, NULL, 0, NULL, 0);
    fsvc = r.objects[0];
    memset(fargs, 0, sizeof fargs);
    snprintf(fargs, BCAT_NAME_SIZE, "raid");
    snprintf(fargs + BCAT_NAME_SIZE, BCAT_NAME_SIZE, "nope.bin");
    assert(call_svc(fsvc, 0, fargs, sizeof fargs, NULL, 0).result == BCAT_RESULT_FAILED_OPEN_ENTITY);
    memset(fargs, 0, sizeof fargs);
    snprintf(fargs, BCAT_NAME_SIZE, "empty_dir");
    snprintf(fargs + BCAT_NAME_SIZE, BCAT_NAME_SIZE, "nope.bin");
    assert(call_svc(fsvc, 0, fargs, sizeof fargs, NULL, 0).result == BCAT_RESULT_FAILED_OPEN_ENTITY);
    memset(fargs, 0, sizeof fargs);
    snprintf(fargs, BCAT_NAME_SIZE, "stadium");
    snprintf(fargs + BCAT_NAME_SIZE, BCAT_NAME_SIZE, "nope.bin");
    assert(call_svc(fsvc, 0, fargs, sizeof fargs, NULL, 0).result == BCAT_RESULT_FAILED_OPEN_ENTITY);
    close_svc(fsvc);

    // Verify LARECOMP_BCAT_DIR env var + CreateDeliveryCacheStorageServiceWithApplicationId (cmd 2)
    bcat_set_cache_dir(NULL);
    setenv("LARECOMP_BCAT_DIR", tmp, 1);
    uint64_t app_id = 0x01008f6008c5e000ull;
    r = call_svc(creator, 2, &app_id, sizeof app_id, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *sto_app = r.objects[0];
    r = call_svc(sto_app, 10, NULL, 0, dirs, sizeof dirs);
    assert(r.result == 0 && *(int32_t *)r.data == 3);
    close_svc(sto_app);
    unsetenv("LARECOMP_BCAT_DIR");
    bcat_set_cache_dir(tmp);

    close_svc(sto);
    close_svc(bsvc);
    close_svc(creator);

    unlink(p_f1);
    unlink(p_f2);
    unlink(p_f3);
    unlink(p_man);
    rmdir(p_raid);
    rmdir(p_norm);
    rmdir(p_empty);
    rmdir(tmp);
    printf("[test] bcat valid package, missing entities (0x47a), empty dir (0), and offline gate passed\n");
}

// ------------------------------------------------------------------ 5. Integrity failures (MD5, size, truncation, I/O)
static void test_integrity_and_io_errors(void) {
    char tmp[PATH_MAX];
    make_canon_tmpdir("pokev_bcat_int", tmp);

    char p_raid[PATH_MAX + 32], p_f1[PATH_MAX + 64], p_man[PATH_MAX + 64];
    snprintf(p_raid, sizeof p_raid, "%s/raid", tmp);
    mk_dir(p_raid);
    snprintf(p_f1, sizeof p_f1, "%s/payload.bin", p_raid);
    snprintf(p_man, sizeof p_man, "%s/%s", tmp, BCAT_MANIFEST_FILENAME);

    const char *orig = "0123456789abcdef";  // 16 bytes
    char h_orig[33];
    md5_hex((const uint8_t *)orig, 16, h_orig);
    char man[256];
    snprintf(man, sizeof man, "raid/payload.bin 16 %s\n", h_orig);
    write_file_bytes(p_man, man, strlen(man));

    bcat_set_cache_dir(tmp);
    g_settings.net_enabled = true;

    Service *creator = service_lookup("bcat:u");
    Service *bsvc = call_svc(creator, 0, NULL, 0, NULL, 0).objects[0];
    Service *sto = call_svc(creator, 1, NULL, 0, NULL, 0).objects[0];
    uint32_t st = 0, rc = 0;

    // (a) Invalid MD5 (same size, 1 byte modified)
    write_file_bytes(p_f1, "0123456789abcdeX", 16);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    char dirs[2][BCAT_NAME_SIZE];
    assert(call_svc(sto, 10, NULL, 0, dirs, sizeof dirs).result == BCAT_RESULT_IO_ERROR);
    Service *fsvc = call_svc(sto, 0, NULL, 0, NULL, 0).objects[0];
    char fargs[2 * BCAT_NAME_SIZE] = {0};
    snprintf(fargs, BCAT_NAME_SIZE, "raid");
    snprintf(fargs + BCAT_NAME_SIZE, BCAT_NAME_SIZE, "payload.bin");
    assert(call_svc(fsvc, 0, fargs, sizeof fargs, NULL, 0).result == BCAT_RESULT_IO_ERROR);
    close_svc(fsvc);

    // (b) Truncated file (smaller than manifest)
    write_file_bytes(p_f1, "01234567", 8);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    fsvc = call_svc(sto, 0, NULL, 0, NULL, 0).objects[0];
    assert(call_svc(fsvc, 0, fargs, sizeof fargs, NULL, 0).result == BCAT_RESULT_IO_ERROR);
    close_svc(fsvc);

    // (c) Oversized file (larger than manifest)
    write_file_bytes(p_f1, "0123456789abcdefEXTRA", 21);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);

    // (d) Post-Open truncation detected during Read
    write_file_bytes(p_f1, orig, 16);
    fsvc = call_svc(sto, 0, NULL, 0, NULL, 0).objects[0];
    assert(call_svc(fsvc, 0, fargs, sizeof fargs, NULL, 0).result == 0);
    assert(truncate(p_f1, 4) == 0);
    int64_t off = 0;
    char rbuf[32];
    assert(call_svc(fsvc, 1, &off, sizeof off, rbuf, sizeof rbuf).result == BCAT_RESULT_IO_ERROR);
    close_svc(fsvc);

    // (e) Real OS I/O error (unreadable directory on non-root) distinguished from 0x47a
    write_file_bytes(p_f1, orig, 16);
    if (geteuid() != 0) {
        char p_noaccess[512];
        snprintf(p_noaccess, sizeof p_noaccess, "%s/locked", tmp);
        mk_dir(p_noaccess);
        assert(chmod(p_noaccess, 0000) == 0);
        Service *dsvc = call_svc(sto, 1, NULL, 0, NULL, 0).objects[0];
        char darg[BCAT_NAME_SIZE] = "locked";
        assert(call_svc(dsvc, 0, darg, sizeof darg, NULL, 0).result == BCAT_RESULT_IO_ERROR);
        close_svc(dsvc);
        assert(chmod(p_noaccess, 0755) == 0);
        rmdir(p_noaccess);
    }

    // (f) Manifest lists a file that is missing on disk -> BCAT_RESULT_IO_ERROR (0x1907a)
    {
        char man_missing[256];
        char absent_hex[33];
        md5_hex((const uint8_t *)"0123456789abcdef", 16, absent_hex);
        int mn = snprintf(man_missing, sizeof man_missing, "raid/absent.bin 16 %s\n", absent_hex);
        write_file_bytes(p_man, man_missing, (size_t)mn);
        poll_sync(bsvc, 10100, NULL, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    }

    // (g) Default relative path bcat/<title_id> resolution and LARECOMP_BCAT_DIR precedence
    {
        char orig_cwd[PATH_MAX];
        assert(getcwd(orig_cwd, sizeof orig_cwd) != NULL);
        char work[PATH_MAX];
        make_canon_tmpdir("pokev_bcat_default_path", work);
        assert(chdir(work) == 0);

        bcat_set_cache_dir(NULL);
        unsetenv("LARECOMP_BCAT_DIR");
        bcat_set_title_id(0x01008f6008c5e000ull);
        g_settings.net_enabled = true;

        // Missing bcat/01008f6008c5e000 -> BCAT_RESULT_NO_CACHE (0x147a)
        poll_sync(bsvc, 10100, NULL, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_NO_CACHE);

        // Create valid bcat/01008f6008c5e000 -> sync succeeds (0x0)
        assert(mkdir("bcat", 0700) == 0);
        assert(mkdir("bcat/01008f6008c5e000", 0700) == 0);
        assert(mkdir("bcat/01008f6008c5e000/raid", 0700) == 0);
        const uint8_t payload[] = "default-path-ok";
        char dhex[33];
        md5_hex(payload, sizeof payload - 1, dhex);
        write_file_bytes("bcat/01008f6008c5e000/raid/data.bin", payload, sizeof payload - 1);
        char dman[256];
        int dn = snprintf(dman, sizeof dman, "raid/data.bin %zu %s\n", sizeof payload - 1, dhex);
        write_file_bytes("bcat/01008f6008c5e000/bcat_manifest.txt", dman, (size_t)dn);

        poll_sync(bsvc, 10100, NULL, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == 0);

        // LARECOMP_BCAT_DIR overrides default bcat/<title_id>
        char env_missing[PATH_MAX];
        snprintf(env_missing, sizeof env_missing, "%s/override_missing", work);
        setenv("LARECOMP_BCAT_DIR", env_missing, 1);
        poll_sync(bsvc, 10100, NULL, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_NO_CACHE);
        unsetenv("LARECOMP_BCAT_DIR");

        unlink("bcat/01008f6008c5e000/raid/data.bin");
        unlink("bcat/01008f6008c5e000/bcat_manifest.txt");
        rmdir("bcat/01008f6008c5e000/raid");
        rmdir("bcat/01008f6008c5e000");
        rmdir("bcat");
        assert(chdir(orig_cwd) == 0);
        rmdir(work);
        bcat_set_cache_dir(tmp);
    }

    close_svc(sto);
    close_svc(bsvc);
    close_svc(creator);

    unlink(p_f1);
    unlink(p_man);
    rmdir(p_raid);
    rmdir(tmp);
    printf("[test] bcat integrity (MD5, wrong size, pre/post-Open truncation, missing manifest file, default path, real I/O error) passed\n");
}

// ------------------------------------------------------------------ 6. Path traversal & symlink escapes
static void test_traversal_and_symlinks(void) {
    char tmp[PATH_MAX], outside[PATH_MAX];
    make_canon_tmpdir("pokev_bcat_sec", tmp);
    make_canon_tmpdir("pokev_bcat_out", outside);

    char p_out_file[PATH_MAX + 64], p_raid[PATH_MAX + 32], p_man[PATH_MAX + 64], p_link[PATH_MAX + 64];
    snprintf(p_out_file, sizeof p_out_file, "%s/secret.bin", outside);
    const char *secret = "outside-secret";
    write_file_bytes(p_out_file, secret, strlen(secret));
    char h_sec[33];
    md5_hex((const uint8_t *)secret, strlen(secret), h_sec);

    snprintf(p_raid, sizeof p_raid, "%s/raid", tmp);
    snprintf(p_man, sizeof p_man, "%s/%s", tmp, BCAT_MANIFEST_FILENAME);
    mk_dir(p_raid);

    bcat_set_cache_dir(tmp);
    g_settings.net_enabled = true;

    Service *creator = service_lookup("bcat:u");
    Service *bsvc = call_svc(creator, 0, NULL, 0, NULL, 0).objects[0];
    Service *sto = call_svc(creator, 1, NULL, 0, NULL, 0).objects[0];
    uint32_t st = 0, rc = 0;

    // (a) Manifest traversal / malformed paths / empty manifest / case collision
    const char *bad_manifests[] = {
        "",
        "../outside/secret.bin 14 d41d8cd98f00b204e9800998ecf8427e\n",
        "/etc/passwd 14 d41d8cd98f00b204e9800998ecf8427e\n",
        "raid/sub/file.bin 14 d41d8cd98f00b204e9800998ecf8427e\n",
        "raid\\file.bin 14 d41d8cd98f00b204e9800998ecf8427e\n",
        "raid/bad. 14 d41d8cd98f00b204e9800998ecf8427e\n",
        "raid/a.bin 0 d41d8cd98f00b204e9800998ecf8427e\nraid/A.bin 0 d41d8cd98f00b204e9800998ecf8427e\n",
        "raid/\nRaid/\n",
        "raid/huge.bin 33554433 d41d8cd98f00b204e9800998ecf8427e\n",  // > 32 MiB limit
    };
    for (size_t i = 0; i < sizeof bad_manifests / sizeof *bad_manifests; i++) {
        write_file_bytes(p_man, bad_manifests[i], strlen(bad_manifests[i]));
        poll_sync(bsvc, 10100, NULL, &st, &rc);
        assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    }

    // (b) Malicious guest IPC names -> 0x27a
    Service *dsvc = call_svc(sto, 1, NULL, 0, NULL, 0).objects[0];
    char bad_d[BCAT_NAME_SIZE] = "../outside";
    assert(call_svc(dsvc, 0, bad_d, sizeof bad_d, NULL, 0).result == BCAT_RESULT_INVALID_ARGUMENT);
    close_svc(dsvc);

    Service *fsvc = call_svc(sto, 0, NULL, 0, NULL, 0).objects[0];
    char bad_f[2 * BCAT_NAME_SIZE] = {0};
    snprintf(bad_f, BCAT_NAME_SIZE, "raid");
    snprintf(bad_f + BCAT_NAME_SIZE, BCAT_NAME_SIZE, "../secret.bin");
    assert(call_svc(fsvc, 0, bad_f, sizeof bad_f, NULL, 0).result == BCAT_RESULT_INVALID_ARGUMENT);
    close_svc(fsvc);

    // (c) File symlink escaping cache root (even with matching size + MD5 in manifest) -> 0x1907a
    snprintf(p_link, sizeof p_link, "%s/leak.bin", p_raid);
    assert(symlink(p_out_file, p_link) == 0);
    char man[256];
    snprintf(man, sizeof man, "raid/leak.bin %zu %s\n", strlen(secret), h_sec);
    write_file_bytes(p_man, man, strlen(man));
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    fsvc = call_svc(sto, 0, NULL, 0, NULL, 0).objects[0];
    char fargs[2 * BCAT_NAME_SIZE] = {0};
    snprintf(fargs, BCAT_NAME_SIZE, "raid");
    snprintf(fargs + BCAT_NAME_SIZE, BCAT_NAME_SIZE, "leak.bin");
    assert(call_svc(fsvc, 0, fargs, sizeof fargs, NULL, 0).result == BCAT_RESULT_IO_ERROR);
    close_svc(fsvc);
    unlink(p_link);

    // (d) Directory symlink escaping cache root -> 0x1907a
    char p_dirlink[512];
    snprintf(p_dirlink, sizeof p_dirlink, "%s/escaped", tmp);
    assert(symlink(outside, p_dirlink) == 0);
    snprintf(man, sizeof man, "escaped/secret.bin %zu %s\n", strlen(secret), h_sec);
    write_file_bytes(p_man, man, strlen(man));
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);

    // (e) Undeclared symlink dir next to valid cache -> Opening it returns 0x1907a (not 0x47a)
    write_file_bytes(p_man, "raid/\n", 6);
    dsvc = call_svc(sto, 1, NULL, 0, NULL, 0).objects[0];
    char esc_name[BCAT_NAME_SIZE] = "escaped";
    assert(call_svc(dsvc, 0, esc_name, sizeof esc_name, NULL, 0).result == BCAT_RESULT_IO_ERROR);
    close_svc(dsvc);
    unlink(p_dirlink);

    // (f) Symlink manifest -> 0x1907a
    unlink(p_man);
    assert(symlink(p_out_file, p_man) == 0);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    unlink(p_man);

    // (g) Symlink cache root (without and with trailing '/') -> 0x1907a
    write_file_bytes(p_man, "raid/\n", 6);
    char root_link[PATH_MAX], root_link_slash[PATH_MAX];
    snprintf(root_link, sizeof root_link, "%s/root_symlink", outside);
    assert(symlink(tmp, root_link) == 0);
    bcat_set_cache_dir(root_link);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    snprintf(root_link_slash, sizeof root_link_slash, "%s/", root_link);
    bcat_set_cache_dir(root_link_slash);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    unlink(root_link);

    // (h) Symlink in a parent component of root -> 0x1907a (live target, dangling, and parent_symlink/.. bypass attempt)
    char real_parent[PATH_MAX], real_nested[PATH_MAX], real_nested_raid[PATH_MAX], real_nested_man[PATH_MAX];
    snprintf(real_parent, sizeof real_parent, "%s/real_parent", tmp);
    snprintf(real_nested, sizeof real_nested, "%s/cache_root", real_parent);
    snprintf(real_nested_raid, sizeof real_nested_raid, "%s/raid", real_nested);
    snprintf(real_nested_man, sizeof real_nested_man, "%s/%s", real_nested, BCAT_MANIFEST_FILENAME);
    mk_dir(real_parent);
    mk_dir(real_nested);
    mk_dir(real_nested_raid);
    write_file_bytes(real_nested_man, "raid/\n", 6);

    // Legitimate absolute path without symlinks (including '.' and '..' over real directories) MUST succeed
    bcat_set_cache_dir(real_nested);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);

    char dotdot_legit[PATH_MAX];
    snprintf(dotdot_legit, sizeof dotdot_legit, "%s/./raid/../", real_nested);
    bcat_set_cache_dir(dotdot_legit);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);

    // Parent component is a symlink pointing to real_parent -> MUST fail with 0x1907a (not 0)
    char parent_link[PATH_MAX], through_parent[PATH_MAX], parent_dotdot[PATH_MAX];
    snprintf(parent_link, sizeof parent_link, "%s/parent_link", outside);
    assert(symlink(real_parent, parent_link) == 0);
    snprintf(through_parent, sizeof through_parent, "%s/cache_root", parent_link);
    bcat_set_cache_dir(through_parent);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    // Storage operations through symlinked parent must also fail with 0x1907a
    char dirs_out[2][BCAT_NAME_SIZE];
    assert(call_svc(sto, 10, NULL, 0, dirs_out, sizeof dirs_out).result == BCAT_RESULT_IO_ERROR);
    dsvc = call_svc(sto, 1, NULL, 0, NULL, 0).objects[0];
    char raid_arg[BCAT_NAME_SIZE] = "raid";
    assert(call_svc(dsvc, 0, raid_arg, sizeof raid_arg, NULL, 0).result == BCAT_RESULT_IO_ERROR);
    close_svc(dsvc);

    // Symlink followed by ".." cannot disguise symlink traversal -> 0x1907a
    snprintf(parent_dotdot, sizeof parent_dotdot, "%s/..//real_parent/cache_root", parent_link);
    bcat_set_cache_dir(parent_dotdot);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    unlink(parent_link);

    // Dangling symlink in a parent component -> 0x1907a (NOT BCAT_RESULT_NO_CACHE!)
    char dangling_link[PATH_MAX], through_dangling[PATH_MAX];
    snprintf(dangling_link, sizeof dangling_link, "%s/dangling_parent", outside);
    assert(symlink("/tmp/pokev_definitely_nonexistent_target_xyz", dangling_link) == 0);
    snprintf(through_dangling, sizeof through_dangling, "%s/cache_root", dangling_link);
    bcat_set_cache_dir(through_dangling);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    unlink(dangling_link);

    // (i) Relative root paths (legitimate relative, ./ and .. over real dirs, and relative symlinked parent)
    char saved_cwd[PATH_MAX];
    assert(getcwd(saved_cwd, sizeof saved_cwd) != NULL);
    assert(chdir(tmp) == 0);

    // Legitimate relative path ("real_parent/cache_root") -> succeeds
    bcat_set_cache_dir("real_parent/cache_root");
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);

    // Relative path with "." and ".." over real dirs -> succeeds
    bcat_set_cache_dir("./real_parent/cache_root/raid/..");
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);

    // Relative path whose parent component is a symlink -> 0x1907a
    char rel_parent_link[PATH_MAX];
    snprintf(rel_parent_link, sizeof rel_parent_link, "%s/rel_parent_link", tmp);
    assert(symlink(real_parent, rel_parent_link) == 0);
    bcat_set_cache_dir("rel_parent_link/cache_root");
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    bcat_set_cache_dir("./rel_parent_link/../real_parent/cache_root");
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    unlink(rel_parent_link);

    // Relative path whose final component is a symlink -> 0x1907a
    char rel_root_link[PATH_MAX];
    snprintf(rel_root_link, sizeof rel_root_link, "%s/rel_root_link", tmp);
    assert(symlink(real_nested, rel_root_link) == 0);
    bcat_set_cache_dir("rel_root_link");
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    unlink(rel_root_link);

    // Relative default path ("bcat/<title_id>") with valid cache vs symlinked "bcat" parent
    char rel_bcat[PATH_MAX], rel_tid[PATH_MAX], rel_tid_raid[PATH_MAX], rel_tid_man[PATH_MAX];
    snprintf(rel_bcat, sizeof rel_bcat, "%s/bcat", tmp);
    snprintf(rel_tid, sizeof rel_tid, "%s/01008f6008c5e000", rel_bcat);
    snprintf(rel_tid_raid, sizeof rel_tid_raid, "%s/raid", rel_tid);
    snprintf(rel_tid_man, sizeof rel_tid_man, "%s/%s", rel_tid, BCAT_MANIFEST_FILENAME);
    mk_dir(rel_bcat);
    mk_dir(rel_tid);
    mk_dir(rel_tid_raid);
    write_file_bytes(rel_tid_man, "raid/\n", 6);

    bcat_set_cache_dir(NULL);
    unsetenv("LARECOMP_BCAT_DIR");
    bcat_set_title_id(0x01008f6008c5e000ull);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);

    // Verify IBcatService cmds 20100 (app_id @ +8), 20101 (dir @ +0, app_id @ +40), 20300 (cached notifier)
    uint8_t arg20100[16] = {0};
    uint64_t tid_val = 0x01008f6008c5e000ull;
    memcpy(arg20100 + 8, &tid_val, 8);
    IpcResp r = call_svc(bsvc, 20100, arg20100, sizeof arg20100, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *prog = r.objects[0];
    uint8_t impl_small[8];
    assert(call_svc(prog, 1, NULL, 0, impl_small, sizeof impl_small).result == BCAT_RESULT_INVALID_ARGUMENT);
    uint8_t impl_full[0x200];
    assert(call_svc(prog, 1, NULL, 0, impl_full, sizeof impl_full).result == 0);
    memcpy(&st, impl_full, 4);
    memcpy(&rc, impl_full + 4, 4);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);
    close_svc(prog);
    assert(call_svc(bsvc, 20100, arg20100, 8, NULL, 0).result == BCAT_RESULT_INVALID_ARGUMENT);

    uint8_t arg20101[48] = {0};
    snprintf((char *)arg20101, BCAT_NAME_SIZE, "raid");
    memcpy(arg20101 + 40, &tid_val, 8);
    r = call_svc(bsvc, 20101, arg20101, sizeof arg20101, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    prog = r.objects[0];
    assert(call_svc(prog, 1, NULL, 0, impl_full, sizeof impl_full).result == 0);
    memcpy(&st, impl_full, 4);
    memcpy(&rc, impl_full + 4, 4);
    assert(st == BCAT_PROGRESS_DONE && rc == 0);
    close_svc(prog);
    assert(call_svc(bsvc, 20101, arg20101, 40, NULL, 0).result == BCAT_RESULT_INVALID_ARGUMENT);

    r = call_svc(bsvc, 20300, &tid_val, sizeof tid_val, NULL, 0);
    assert(r.result == 0 && r.nobjects == 1);
    Service *noti = r.objects[0];
    IpcResp ne1 = call_svc(noti, 0, NULL, 0, NULL, 0);
    IpcResp ne2 = call_svc(noti, 0, NULL, 0, NULL, 0);
    assert(ne1.result == 0 && ne1.ncopy == 1 && ne2.result == 0 && ne2.ncopy == 1);
    assert(ne1.copy_handles[0] == ne2.copy_handles[0]);  // cached single handle, no leak
    close_svc(noti);

    // IServiceCreator cmd 2 with truncated payload -> 0x27a
    assert(call_svc(creator, 2, NULL, 0, NULL, 0).result == BCAT_RESULT_INVALID_ARGUMENT);

    // Overlong configured path must fail closed with BCAT_RESULT_IO_ERROR (never silently truncate)
    char overlong[PATH_MAX + 32];
    memset(overlong, 'a', sizeof overlong - 1);
    overlong[sizeof overlong - 1] = '\0';
    bcat_set_cache_dir(overlong);
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_IO_ERROR);
    bcat_set_cache_dir(NULL);
    bcat_set_title_id(0);

    assert(chdir(saved_cwd) == 0);
    unlink(rel_tid_man);
    rmdir(rel_tid_raid);
    rmdir(rel_tid);
    rmdir(rel_bcat);
    unlink(real_nested_man);
    rmdir(real_nested_raid);
    rmdir(real_nested);
    rmdir(real_parent);
    unlink(p_man);

    close_svc(sto);
    close_svc(bsvc);
    close_svc(creator);

    rmdir(p_raid);
    rmdir(tmp);
    unlink(p_out_file);
    rmdir(outside);
    printf("[test] bcat path traversal, root/parent/relative symlinks, CMIF 20100/20101/20300 passed\n");
}

// ------------------------------------------------------------------ 7. No cache & offline behavior
static void test_no_cache_and_offline(void) {
    char tmp[PATH_MAX];
    make_canon_tmpdir("pokev_bcat_nocache", tmp);

    Service *creator = service_lookup("bcat:u");
    Service *bsvc = call_svc(creator, 0, NULL, 0, NULL, 0).objects[0];
    Service *sto = call_svc(creator, 1, NULL, 0, NULL, 0).objects[0];
    uint32_t st = 0, rc = 0;

    // Online, directory exists but no manifest -> BCAT_RESULT_NO_CACHE (0x147a), storage sees 0 dirs / 0x47a
    bcat_set_cache_dir(tmp);
    g_settings.net_enabled = true;
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_NO_CACHE);

    char dirs[2][BCAT_NAME_SIZE];
    IpcResp r = call_svc(sto, 10, NULL, 0, dirs, sizeof dirs);
    assert(r.result == 0 && *(int32_t *)r.data == 0);

    Service *dsvc = call_svc(sto, 1, NULL, 0, NULL, 0).objects[0];
    char darg[BCAT_NAME_SIZE] = "raid";
    assert(call_svc(dsvc, 0, darg, sizeof darg, NULL, 0).result == BCAT_RESULT_FAILED_OPEN_ENTITY);
    close_svc(dsvc);

    // Online, cache dir does not exist at all -> BCAT_RESULT_NO_CACHE
    bcat_set_cache_dir("/tmp/pokev_bcat_definitely_missing_dir_xyz");
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_NO_CACHE);

    // Unconfigured cache + title id 0 -> BCAT_RESULT_NO_CACHE
    bcat_set_cache_dir(NULL);
    bcat_set_title_id(0);
    unsetenv("LARECOMP_BCAT_DIR");
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_NO_CACHE);

    // Offline + no cache -> BCAT_RESULT_INTERNET_DENIED (0x107a)
    g_settings.net_enabled = false;
    poll_sync(bsvc, 10100, NULL, &st, &rc);
    assert(st == BCAT_PROGRESS_DONE && rc == BCAT_RESULT_INTERNET_DENIED);

    close_svc(sto);
    close_svc(bsvc);
    close_svc(creator);
    rmdir(tmp);
    printf("[test] bcat no-cache and offline fail-closed behavior passed\n");
}

// ------------------------------------------------------------------ 8. Concurrency & IPC handle/domain lifecycle
typedef struct {
    Service *shared_file;
    Service *storage;
    const uint8_t *expected;
    size_t expected_len;
    int tid;
} ConcCtx;

static void *conc_worker(void *arg) {
    ConcCtx *ctx = arg;
    for (int iter = 0; iter < 25; iter++) {
        // Read different slice from shared open file handle concurrently
        int64_t off = (ctx->tid * 37 + iter * 13) % (int64_t)(ctx->expected_len - 32);
        uint8_t buf[32];
        IpcResp r = call_svc(ctx->shared_file, 1, &off, sizeof off, buf, sizeof buf);
        assert(r.result == 0 && *(uint64_t *)r.data == sizeof buf);
        assert(memcmp(buf, ctx->expected + off, sizeof buf) == 0);

        // Open/read/close independent directory & file handles concurrently
        Service *dsvc = call_svc(ctx->storage, 1, NULL, 0, NULL, 0).objects[0];
        char darg[BCAT_NAME_SIZE] = "raid";
        assert(call_svc(dsvc, 0, darg, sizeof darg, NULL, 0).result == 0);
        BcatDirEntry ent;
        r = call_svc(dsvc, 1, NULL, 0, &ent, sizeof ent);
        assert(r.result == 0 && *(int32_t *)r.data == 1 && ent.size == (int64_t)ctx->expected_len);
        close_svc(dsvc);
    }
    return NULL;
}

static uint32_t g_ipc_msg[0x80] __attribute__((aligned(16)));

static int hipc_raw(uint32_t h, uint32_t type, uint32_t domain_obj, uint8_t dcmd, uint32_t cmd,
                    const void *data, uint32_t dsz, uint32_t *out_obj, uint32_t *out_res) {
    memset(g_ipc_msg, 0, sizeof g_ipc_msg);
    uint32_t *w = g_ipc_msg, *q = w + 2;
    uint8_t *p = (uint8_t *)(((uintptr_t)q + 15) & ~(uintptr_t)15);
    uint8_t *sfci = p;
    if (domain_obj) {
        p[0] = dcmd;
        p[1] = 0;
        *(uint16_t *)(p + 2) = (uint16_t)(16 + dsz);
        *(uint32_t *)(p + 4) = domain_obj;
        sfci = p + 16;
    }
    if (type == 4 || type == 5) {
        if (!domain_obj || dcmd == 1) {
            memcpy(sfci, "SFCI", 4);
            *(uint32_t *)(sfci + 8) = cmd;
            if (dsz) memcpy(sfci + 16, data, dsz);
        }
    }
    uint32_t raw_words = (uint32_t)((sfci + 16 + dsz + 4 - (uint8_t *)q) / 4) + 4;
    w[0] = type;
    w[1] = raw_words;

    Cpu c = {0};
    c.tpidrro = (uint64_t)(uintptr_t)g_ipc_msg;
    int rc = ipc_handle_request(&c, h);
    if (rc != 0) return rc;
    if (type == 2) return 0;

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
        if (out_obj) *out_obj = nobj ? o[4 + (raw - 12 - nobj)] : 0;
    } else if (out_obj) {
        *out_obj = first_move;
    }
    if (out_res) *out_res = o[2];
    return 0;
}

static void test_concurrency_and_ipc_lifecycle(void) {
    char tmp[PATH_MAX];
    make_canon_tmpdir("pokev_bcat_conc", tmp);
    char p_raid[PATH_MAX + 32], p_f[PATH_MAX + 64], p_man[PATH_MAX + 64];
    snprintf(p_raid, sizeof p_raid, "%s/raid", tmp);
    mk_dir(p_raid);
    snprintf(p_f, sizeof p_f, "%s/big.bin", p_raid);
    snprintf(p_man, sizeof p_man, "%s/%s", tmp, BCAT_MANIFEST_FILENAME);

    uint8_t payload[4096];
    for (size_t i = 0; i < sizeof payload; i++) payload[i] = (uint8_t)((i * 73u + 19u) & 0xffu);
    write_file_bytes(p_f, payload, sizeof payload);
    char hex[33];
    md5_hex(payload, sizeof payload, hex);
    char man[256];
    snprintf(man, sizeof man, "raid/big.bin %zu %s\n", sizeof payload, hex);
    write_file_bytes(p_man, man, strlen(man));

    bcat_set_cache_dir(tmp);
    g_settings.net_enabled = true;

    // Multi-threaded reads
    Service *creator = service_lookup("bcat:u");
    Service *sto = call_svc(creator, 1, NULL, 0, NULL, 0).objects[0];
    Service *shared_f = call_svc(sto, 0, NULL, 0, NULL, 0).objects[0];
    char fargs[2 * BCAT_NAME_SIZE] = {0};
    snprintf(fargs, BCAT_NAME_SIZE, "raid");
    snprintf(fargs + BCAT_NAME_SIZE, BCAT_NAME_SIZE, "big.bin");
    assert(call_svc(shared_f, 0, fargs, sizeof fargs, NULL, 0).result == 0);

    pthread_t th[8];
    ConcCtx ctx[8];
    for (int i = 0; i < 8; i++) {
        ctx[i] = (ConcCtx){shared_f, sto, payload, sizeof payload, i};
        assert(pthread_create(&th[i], NULL, conc_worker, &ctx[i]) == 0);
    }
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);

    // Defensive call after on_close -> BCAT_RESULT_NOT_OPEN (no NULL deref)
    shared_f->on_close(shared_f);
    assert(shared_f->state == NULL);
    assert(call_svc(shared_f, 2, NULL, 0, NULL, 0).result == BCAT_RESULT_NOT_OPEN);
    free((void *)shared_f->name);
    free(shared_f);
    close_svc(sto);
    close_svc(creator);

    // Real IPC session + domain handle lifecycle & invalid handle checks
    uint32_t sm = ipc_connect_named_port("sm:");
    uint32_t bcat_h = 0, res = 0;
    assert(sm != 0);
    assert(hipc_raw(sm, 4, 0, 1, 1, "bcat:u\0\0", 8, &bcat_h, &res) == 0 && res == 0 && bcat_h != 0);
    // Convert bcat:u session to domain (object 1 = IServiceCreator)
    assert(hipc_raw(bcat_h, 5, 0, 1, 0, NULL, 0, NULL, &res) == 0 && res == 0);

    uint32_t sto_id = 0, file_id = 0, dir_id = 0;
    assert(hipc_raw(bcat_h, 4, 1, 1, 1, NULL, 0, &sto_id, &res) == 0 && res == 0 && sto_id > 1);
    assert(hipc_raw(bcat_h, 4, sto_id, 1, 0, NULL, 0, &file_id, &res) == 0 && res == 0 && file_id > sto_id);
    assert(hipc_raw(bcat_h, 4, sto_id, 1, 1, NULL, 0, &dir_id, &res) == 0 && res == 0 && dir_id > file_id);

    // Open file over real domain IPC, then close domain object (dcmd = 2)
    assert(hipc_raw(bcat_h, 4, file_id, 1, 0, fargs, sizeof fargs, NULL, &res) == 0 && res == 0);
    assert(hipc_raw(bcat_h, 4, file_id, 1, 2, NULL, 0, NULL, &res) == 0 && res == 0);  // GetSize
    assert(hipc_raw(bcat_h, 4, file_id, 2, 0, NULL, 0, NULL, &res) == 0);              // Domain CloseObject
    // Calling closed domain object MUST fail with 0xE401 (invalid/missing domain object)
    assert(hipc_raw(bcat_h, 4, file_id, 1, 2, NULL, 0, NULL, &res) == 0xE401);
    // Closing dir & storage objects cleanly
    assert(hipc_raw(bcat_h, 4, dir_id, 2, 0, NULL, 0, NULL, &res) == 0);
    assert(hipc_raw(bcat_h, 4, sto_id, 2, 0, NULL, 0, NULL, &res) == 0);
    assert(hipc_raw(bcat_h, 4, sto_id, 1, 0, NULL, 0, NULL, &res) == 0xE401);

    // Non-domain session close + invalid session handle check
    uint32_t bcat2_h = 0, sto2_h = 0;
    assert(hipc_raw(sm, 4, 0, 1, 1, "bcat:s\0\0", 8, &bcat2_h, &res) == 0 && res == 0 && bcat2_h != 0);
    assert(hipc_raw(bcat2_h, 4, 0, 1, 1, NULL, 0, &sto2_h, &res) == 0 && res == 0 && sto2_h != 0);
    assert(hipc_raw(sto2_h, 2, 0, 0, 0, NULL, 0, NULL, NULL) == 0);  // CMIF Close session
    assert(hipc_raw(0xdead, 4, 0, 1, 0, NULL, 0, NULL, &res) == 0xE401);

    unlink(p_f);
    unlink(p_man);
    rmdir(p_raid);
    rmdir(tmp);
    printf("[test] bcat concurrency (8 threads) and IPC handle/domain lifecycle passed\n");
}

int main(void) {
    test_md5_and_names();
    test_valid_missing_and_empty_dir();
    test_integrity_and_io_errors();
    test_traversal_and_symlinks();
    test_no_cache_and_offline();
    test_concurrency_and_ipc_lifecycle();
    printf("[test] ALL BCAT tests passed\n");
    return 0;
}
