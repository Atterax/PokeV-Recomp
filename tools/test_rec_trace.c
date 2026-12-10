// The recorder thread's crash trace (runtime/rec_trace.c, issue #131) on its own: fake handlers stand in for
// record.c's packets. Build + run: tools/test_rec_trace.py
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "../runtime/rec_trace.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define HAS(s, sub) CHECK(strstr((s), (sub)), "expected \"%s\" in:\n%s", (sub), (s))
#define LACKS(s, sub) CHECK(!strstr((s), (sub)), "unexpected \"%s\" in:\n%s", (sub), (s))

// handler ids 1..40 named h1..h40 (the trace keeps ids, not calls: any value stands for a handler)
static RecTraceName tab[40];
static char tab_names[40][8];
static uint8_t ring[256];  // (the packet ring)
static char out[4096];

static void packet(uintptr_t fn, const void *args, uint32_t size, void (*body)(void)) {
    rec_trace_enter(fn, args, size);
    if (body) body();
    rec_trace_leave();
}

static void during_body(void) {  // a report taken while packet h7 runs (as a crash in its Vulkan call would)
    rec_trace_format(out, sizeof out);
}

static void *other_thread(void *arg) {  // not the recorder: one line, where the recorder was
    (void)arg;
    rec_trace_format(out, sizeof out);
    return NULL;
}

#ifndef _WIN32
static void on_segv(int sig, siginfo_t *si, void *ctx) {  // (the runtime's handlers also format on the faulting thread)
    (void)sig, (void)si, (void)ctx;
    char b[2048];
    size_t n = rec_trace_format(b, sizeof b);
    if (write(1, b, n) < 0) _exit(3);
    _exit(0);
}
static void fault_body(void) { *(volatile int *)(uintptr_t)0x1c8 = 1; }  // (the issue's address)
#endif

int main(void) {
    for (int i = 0; i < 40; i++) {
        snprintf(tab_names[i], sizeof tab_names[i], "h%d", i + 1);
        tab[i] = (RecTraceName){(uintptr_t)(i + 1), tab_names[i]};
    }
    for (int i = 0; i < (int)sizeof ring; i++) ring[i] = (uint8_t)i;

    // nothing recorded yet: nothing to say (a crash on any thread, a build without the recorder, macOS)
    CHECK(rec_trace_format(out, sizeof out) == 0 && out[0] == 0, "empty trace gave: %s", out);
    CHECK(rec_trace_format(NULL, 0) == 0, "NULL buffer");

    rec_trace_thread();
    rec_trace_names(tab, 40);
    rec_trace_ring(ring, sizeof ring);

    // three packets: in order, oldest first, none running
    for (int i = 1; i <= 3; i++) packet((uintptr_t)i, ring + 16, 16, NULL);
    rec_trace_format(out, sizeof out);
    HAS(out, "between packets (last: 3)");
    HAS(out, "last 3 packets, oldest first: h1, h2, h3\n");
    LACKS(out, "running");
    LACKS(out, "argument bytes");

    // a report from inside a handler: its name, its arguments' address and bytes (from the ring), and it ends the history
    packet(7, ring + 32, 24, during_body);
    char want[128];
    snprintf(want, sizeof want, "running packet 4: h7, arguments at %#llx (24 bytes)", (unsigned long long)(uintptr_t)(ring + 32));
    HAS(out, want);
    HAS(out, "argument bytes (24 of 24): 2021222324252627 28292a2b2c2d2e2f 3031323334353637\n");
    HAS(out, "last 4 packets, oldest first: h1, h2, h3, h7 (running)\n");

    // arguments outside the ring are never read; the bytes shown stop at 64
    static uint8_t elsewhere[32];
    packet(8, elsewhere, 32, during_body);
    LACKS(out, "argument bytes");
    HAS(out, "running packet 5: h8");
    packet(9, ring, 200, during_body);
    HAS(out, "argument bytes (64 of 200):");

    // an unnamed handler: its address
    packet(0xabcdef, ring, 0, during_body);
    HAS(out, "running packet 7: handler 0xabcdef");

    // wrapping: after 40 more packets the last 16, oldest first, and nothing older
    for (int i = 1; i <= 40; i++) packet((uintptr_t)i, ring, 0, NULL);
    rec_trace_format(out, sizeof out);
    HAS(out, "last 16 packets, oldest first: h25, h26, h27, h28, h29, h30, h31, h32, h33, h34, h35, h36, h37, h38, h39, h40\n");
    LACKS(out, "h24,");
    HAS(out, "(last: 47)");

    // the longest report (the size rt_fatal_trace gives it: 2048): 16 packets of record.c's longest handler name, the
    // running one with 64 argument bytes - whole, the running packet last
    static const RecTraceName longest[] = {{1000, "CmdSetPrimitiveRestartEnable_run"}};
    rec_trace_names(longest, 1);
    for (int i = 0; i < 15; i++) packet(1000, ring, 0, NULL);
    static char big[2048];
    rec_trace_enter(1000, ring, 200);
    size_t nb = rec_trace_format(big, sizeof big);
    rec_trace_leave();
    CHECK(nb + 1 < sizeof big, "the longest report needs %zu bytes", nb + 1);
    HAS(big, "CmdSetPrimitiveRestartEnable_run (running)\n");
    rec_trace_names(tab, 40);
    for (int i = 1; i <= 40; i++) packet((uintptr_t)i, ring, 0, NULL);  // (back to h25..h40 for the checks below)

    // another thread crashing: one line about the recorder, no history
    pthread_t th;
    pthread_create(&th, NULL, other_thread, NULL);
    pthread_join(th, NULL);
    HAS(out, "Vulkan recorder: not this thread; it had finished h40 (packet 103)");
    LACKS(out, "oldest first");

    // a small buffer: cut, terminated, the length what was written
    char small[24];
    memset(small, 'x', sizeof small);
    size_t n = rec_trace_format(small, sizeof small);
    CHECK(n == strlen(small) && n < sizeof small, "small buffer: length %zu, text \"%s\"", n, small);

#ifndef _WIN32
    // a real fault inside a handler, reported from a SIGSEGV handler on that thread (a child: the fault kills it)
    fflush(stdout);
    int pfd[2];
    if (pipe(pfd)) { perror("pipe"); return 1; }
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pfd[1], 1);
        static char alt[1 << 16];
        stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
        sigaltstack(&ss, NULL);
        struct sigaction sa = {0};
        sa.sa_sigaction = on_segv;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        packet(5, ring + 48, 16, fault_body);
        _exit(2);  // (no fault: the check below fails)
    }
    close(pfd[1]);
    char fb[2048] = {0};
    size_t got = 0;
    ssize_t r;
    while (got < sizeof fb - 1 && (r = read(pfd[0], fb + got, sizeof fb - 1 - got)) > 0) got += (size_t)r;
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "fault child status %d", status);
    HAS(fb, "running packet 104: h5");
    HAS(fb, "h40, h5 (running)\n");
#else
    printf("(the controlled fault is not run on Windows: no fork; the formatting above is the same code)\n");
#endif

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("rec_trace: all checks passed\n");
    return 0;
}
