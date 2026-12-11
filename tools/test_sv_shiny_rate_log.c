// LARECOMP_SV_SHINY_RATE_LOG (runtime/hle/sv_shiny_rate.c): the diagnostic line per tagged generation, driven through
// a copy of the generator's mode-3 loop as lifted (0x7000def44c..0x7000def48c: draw; pass the < 16 test -> leave; else
// reload the bound (the patched site), i++, loop while i < bound). Runs itself twice: log off (nothing printed), then
// with LARECOMP_SV_SHINY_RATE_LOG=1 and stderr into a file it reads back. Also checks the log never changes the draws.
//   cc -std=gnu11 -O1 -UNDEBUG -Iruntime tools/test_sv_shiny_rate_log.c -lpthread -o /tmp/t && /tmp/t
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "settings.h"
Settings g_settings;
#include "hle/sv_shiny_rate.c"

#define MODE3 0x3ffffffffull
#define LOCK1 0x1ffffffffull
#define FORCE2 0x2ffffffffull

// the lifted loop; shiny_at = the draw (1-based) that passes the < 16 test, 0 = none. Returns the draws made.
static uint32_t generate(uint64_t x1, uint64_t mode, uint8_t rc, uint32_t shiny_at) {
    if (rt_sv_shiny_gen_begin(x1)) rt_sv_shiny_gen_check(x1, mode, rc);
    if (mode != MODE3) return mode == LOCK1 || mode == FORCE2 ? 1 : 0;  // (one PID, no loop)
    if (rc == 0) return 0;                                             // cbz at 0x7000def438 (the unpatched load)
    uint32_t i = 0, draws = 0;
    for (;;) {
        draws++;
        if (draws == shiny_at) break;              // b.lo 0x7000def490 before the reload
        uint32_t bound = rt_sv_shiny_rolls(rc);    // ldrb w8, [sp, #0x3f] (patched)
        i++;
        if (!(i < bound)) break;
    }
    return draws;
}
static void wild(uint64_t b, uint8_t rc) { rt_sv_shiny_rolls_tag(b, 0x37, rc); }
static void flush(void) { rt_sv_shiny_rolls_tag(0, (uint64_t)-1, 0); }  // closes the open record (a setter call)

static void *worker(void *p) {
    uint64_t b = (uint64_t)(uintptr_t)p;
    for (int i = 0; i < 500; i++) { wild(b, 3); generate(b, MODE3, 3, 0); generate(b + 0x60, MODE3, 1, 0); }
    flush();
    return NULL;
}

// one run of every case; returns the total draws (to compare log off / on)
static uint64_t scenario(void) {
    const uint64_t B = 0x7000001000ull;
    uint64_t d = 0;
    g_settings.sv_higher_shiny_rate = true;  // (the option on; its multiplier set per case)
    g_settings.sv_shiny_rate = 1;
    wild(B, 3); d += generate(B, MODE3, 3, 0);        // 1: rate 1, exhausted, bound 3
    g_settings.sv_shiny_rate = 64;
    wild(B, 1); d += generate(B, MODE3, 1, 0);        // 2: rate 64, exhausted, bound 64
    wild(B, 3); d += generate(B, MODE3, 3, 10);       // 3: shiny on draw 10 of 192
    wild(B, 3); d += generate(B, MODE3, 3, 1);        // 4: shiny on the first draw (no reload at all)
    wild(B, 3); d += generate(B, MODE3, 3, 192);      // 5: shiny on the last draw: 191 reloads < 192
    g_settings.sv_shiny_rate = 4096;
    wild(B, 255); d += generate(B, MODE3, 255, 0);    // 6: 255 x 4096 -> 65535
    wild(B, 0); d += generate(B, MODE3, 0, 0);        // 7: 0 rolls, no loop
    wild(B, 1); d += generate(B, LOCK1, 1, 0);        // 8: lock, excluded
    wild(B, 1); d += generate(B, FORCE2, 1, 0);       // 9: forced shiny, excluded
    wild(B, 3); d += generate(B, MODE3, 1, 0);        // 10: count changed after the setter: the game's 1 roll
    d += generate(B + 0x60, MODE3, 1, 0);             //     untagged generation: no line (and it closes 10)
    flush();
    return d;
}

int main(int argc, char **argv) {
    if (argc < 2) {  // parent: the log-off run here, then the log-on run in a child
        unsetenv("LARECOMP_SV_SHINY_RATE");
        unsetenv("LARECOMP_SV_SHINY_RATE_LOG");
        char path[] = "/tmp/sv_shiny_rate_log_XXXXXX";
        int fd = mkstemp(path);
        assert(fd >= 0);
        fflush(stderr);
        int saved = dup(2); dup2(fd, 2);
        uint64_t off = scenario();
        fflush(stderr); dup2(saved, 2);
        assert(lseek(fd, 0, SEEK_END) == 0);  // off by default: not one byte
        close(fd); unlink(path);
        char cmd[512];
        snprintf(cmd, sizeof cmd, "LARECOMP_SV_SHINY_RATE_LOG=1 '%s' %llu", argv[0], (unsigned long long)off);
        int r = system(cmd);
        assert(r == 0);
        printf("sv shiny rate log: passed\n");
        return 0;
    }
    // child: log on; stderr into a file
    char path[] = "/tmp/sv_shiny_rate_log_XXXXXX";
    int fd = mkstemp(path);
    dup2(fd, 2);
    uint64_t on = scenario();
    assert(on == strtoull(argv[1], NULL, 10));  // the log changes no draw (so no RNG call)
    // concurrent generations: 4 threads, each line whole and its own
    pthread_t t[4];
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, worker, (void *)(uintptr_t)(0x7000100000ull + i * 0x1000));
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    fflush(stderr);
    FILE *f = fopen(path, "r");
    char line[512];
    const char *want[] = {
        "rc=3 mode=3ffffffff rate=1 bound=3 reloads=3 draws=3 result=exhausted applied=yes",
        "rc=1 mode=3ffffffff rate=64 bound=64 reloads=64 draws=64 result=exhausted applied=yes",
        "rc=3 mode=3ffffffff rate=64 bound=192 reloads=9 draws=10 result=shiny-test-passed applied=yes",
        "rc=3 mode=3ffffffff rate=64 bound=192 reloads=0 draws=1 result=shiny-test-passed applied=yes",
        "rc=3 mode=3ffffffff rate=64 bound=192 reloads=191 draws=192 result=shiny-test-passed applied=yes",
        "rc=255 mode=3ffffffff rate=4096 bound=65535 reloads=65535 draws=65535 result=exhausted applied=yes",
        "rc=0 mode=3ffffffff rate=4096 bound=0 reloads=0 draws=0 result=no-loop applied=yes",
        "rc=1 mode=1ffffffff rate=4096 bound=0 reloads=0 draws=0 result=no-loop applied=no-mode",
        "rc=1 mode=2ffffffff rate=4096 bound=0 reloads=0 draws=0 result=no-loop applied=no-mode",
        "rc=1 mode=3ffffffff rate=4096 bound=1 reloads=1 draws=1 result=exhausted applied=no-rc-changed",
    };
    int n = 0, threaded = 0;
    while (fgets(line, sizeof line, f)) {
        assert(!strncmp(line, "[sv-shiny-rate] gen=", 20));
        if (n < 10) {
            if (!strstr(line, want[n])) { fprintf(stdout, "line %d: %s  want: %s\n", n, line, want[n]); return 1; }
        } else {
            assert(strstr(line, "rc=3 mode=3ffffffff rate=4096 bound=12288 reloads=12288 draws=12288 result=exhausted applied=yes"));
            threaded++;
        }
        n++;
    }
    assert(threaded == 4 * 500);  // every wild generation once; the untagged ones never
    fclose(f); unlink(path);
    return 0;
}
