// Native check of runtime/hle/fmt.c's formatter against the host's vsnprintf (build and run: tools/test_fmt.sh).
// The arguments are laid out as an AArch64 variadic call passes them (the model below; the real thing was checked
// separately under qemu-aarch64), so this tests the formatting (specifier construction, truncation, return value), not
// the ABI. Compared: the returned count and every byte of the buffer plus 8 bytes past its end (NUL, no overrun).
// A "FALLBACK" is a format fmt.c leaves to the game's own function (a null %s, %p, ...): counted, not a failure.
#include "fmt_copy.c"
#include <stdarg.h>
#include <string.h>
typedef struct { char k; uint64_t i; double d; } A;
static uint64_t stackmem[64];
static int run(char *buf, size_t n, const char *f, A *a, int na, int *fb) {
    Cpu c; memset(&c, 0, sizeof c); memset(stackmem, 0, sizeof stackmem);
    c.x[0] = (uint64_t)(uintptr_t)buf; c.x[1] = n; c.x[2] = (uint64_t)(uintptr_t)f; c.sp = (uint64_t)(uintptr_t)stackmem;
    int gr = 3, vr = 0, st = 0;
    for (int k = 0; k < na; k++) {  // AAPCS64 (the model verified against real aarch64 calls by abi.c under qemu)
        if (a[k].k == 'd') { if (vr < 8) memcpy(&c.v[vr++], &a[k].d, 8); else memcpy(&stackmem[st++], &a[k].d, 8); }
        else { if (gr < 8) c.x[gr++] = a[k].i; else stackmem[st++] = a[k].i; }
    }
    check = 0; snp(&c); *fb = ((int64_t)c.x[0] == -12345); return (int)c.x[0];
}
static int fails, total, fbs;
static void both(size_t n, const char *f, const char *sig, ...) {
    va_list ap, ap2; va_start(ap, sig); va_copy(ap2, ap);
    A a[40]; int na = 0;
    for (const char *s = sig; *s; s++, na++) {
        a[na].k = *s == 'd' ? 'd' : 'i';
        if (*s == 'd') a[na].d = va_arg(ap, double);
        else if (*s == 'w') a[na].i = (uint64_t)(int64_t)va_arg(ap, int);
        else if (*s == 'l') a[na].i = (uint64_t)va_arg(ap, long long);
        else a[na].i = (uint64_t)(uintptr_t)va_arg(ap, void *);
    }
    char o[1100], r[1100]; memset(o, 0x5a, sizeof o); memset(r, 0x5a, sizeof r); int fb;
    int ro = run(o, n, f, a, na, &fb); int rr = vsnprintf(r, n, f, ap2);
    va_end(ap); va_end(ap2); total++;
    if (fb) { fbs++; printf("FALLBACK  \"%s\"\n", f); return; }
    if (ro != rr || memcmp(o, r, n + 8)) { fails++; printf("DIFF \"%s\"\n   ours(%d) \"%.70s\"\n   host(%d) \"%.70s\"\n", f, ro, o, rr, r); }
}
int main(void) {
    const char *s = "hello", *e = "";
    both(64, "%d %i %u %x %X %o", "wwwwww", -5, 7, -1, 255, 255, 8);
    both(64, "%s|%s|%c|%%|%5s|%-5s|%.2s|%5.1s", "ppwpppp", s, e, 'Z', s, s, s, s);
    both(64, "%ld %lld %zu %hd %hhd %hu %hhu", "llllwww", -1LL, -2LL, 3LL, -4, -5, 6, 7);
    both(64, "%f %e %g %E %G %F", "dddddd", 3.14159, 1234.5, 0.0001, 1e10, 1e-10, 2.5);
    both(64, "%.2f %8.3f %-8.1f| %+d % d %05d %#x %#o", "dddwwwww", 2.675, 3.14159, 2.5, 5, 5, 42, 255, 8);
    both(64, "%*d|%-*d|%.*f|%*s", "wwwwwdwp", 6, 42, 6, 42, 2, 3.14159, 8, s);
    both(64, "%*.3f|", "wd", 10, 3.14159);
    both(64, "%*.2s|", "wp", 8, s);
    both(64, "%-*.3f|", "wd", 9, 3.14159);
    both(64, "%0*.2f|", "wd", 9, 3.14159);
    both(64, "%*.*f|", "wwd", 10, 2, 3.14159);
    both(64, "%.*s|", "wp", 2, s);
    both(64, "%*d", "ww", -6, 42);
    both(64, "%f %f %f", "ddd", 1.0/0.0, -1.0/0.0, 0.0/0.0);
    both(64, "%f %g %e", "ddd", -0.0, 1e300, 0.0);
    both(64, "%s %d %f %s %d %f", "pwdpwd", s, 1, 1.5, s, 2, 2.5);
    both(160, "%d %d %d %d %d %d %d %d", "wwwwwwww", 1,2,3,4,5,6,7,8);
    both(160, "%d %s %d %s %d %s %d %s", "wpwpwpwp", 1,"a",2,"b",3,"c",4,"d");
    both(200, "%f %f %f %f %f %f %f %f %f %f", "dddddddddd", 1.,2.,3.,4.,5.,6.,7.,8.,9.,10.);
    both(200, "%d %f %d %f %d %f %d %f %d %f %d %f", "wdwdwdwdwdwd", 1,1.,2,2.,3,3.,4,4.,5,5.,6,6.);
    both(200, "%f %f %f %f %f %f %f %f %f %d %d %d %d %d %d %d", "dddddddddwwwwwww", 1.,2.,3.,4.,5.,6.,7.,8.,9., 1,2,3,4,5,6,7);
    both(200, "%d %d %d %d %d %d %d %f %f %f %f %f %f %f %f %f %f", "wwwwwwwdddddddddd", 1,2,3,4,5,6,7, 1.,2.,3.,4.,5.,6.,7.,8.,9.,10.);
    both(200, "%lld %lld %lld %lld %lld %lld %lld %lld", "llllllll", 1LL<<40, -(1LL<<41), 3LL, 4LL, 5LL, 6LL, 7LL, 1LL<<62);
    both(1, "%s", "p", s); both(2, "%s", "p", s); both(5, "%s", "p", s); both(6, "%s", "p", s); both(7, "%s", "p", s);
    both(6, "%d%d%d%d%d%d%d", "wwwwwww", 1,2,3,4,5,6,7);
    both(8, "abc%dxyz", "w", 12345);
    both(64, "plain text", "");
    both(64, "%s", "p", (void *)0);
    both(64, "%p", "p", (void *)s);
    both(64, "%5c|%-3c|", "ww", 'a', 'b');
    both(64, "%08.3f|%+.1e|%10.4g|", "ddd", -3.14159, 12345.678, 0.00012345);
    both(64, "%.0f %.0f %.0f %.1f", "dddd", 0.5, 1.5, 2.5, 0.25);
    both(64, "%.3d|%.0d|%5.3d", "www", 7, 0, 7);
    both(64, "%hhx %hx", "ww", 0x1ff, 0x1ffff);
    both(64, "%d%%", "w", 50);
    both(64, "%", "");
    both(64, "%5", "");
    both(64, "100%", "");
    both(64, "%y", "w", 1);
    both(600, "%600d", "w", 1);
    both(64, "%c", "w", 0);
    // output past the 256 bytes of snp()'s stack buffer: out_put() moves it to the heap (and again, heap to heap, when it
    // outgrows that); the strings are 300 bytes of a pattern, so a lost, repeated or shifted byte shows
    char big[301];
    for (int i = 0; i < 300; i++) big[i] = (char)('a' + i % 26);
    big[300] = 0;
    both(400, "%s", "p", big);                // the bare %s copy: stack -> heap (256 -> 512)
    both(64, "%s", "p", big);                 // formatted whole on the heap, then truncated into the buffer (63 + NUL)
    both(1000, "<%s|%s|%s>", "ppp", big, big, big);  // 904 bytes: 256 -> 512 -> 1024, the second growth from the heap
    both(1000, "%-*s|%*s|", "wpwp", 301, big, 305, big);  // %s with a width: its text built apart, then appended
    char huge[701];  // one piece longer than the doubled buffer (512): the capacity doubles until it fits
    for (int i = 0; i < 700; i++) huge[i] = (char)('A' + i % 26);
    huge[700] = 0;
    both(800, "%s", "p", huge);
    // starred width with a literal precision (the specifier was built with the precision before the width)
    both(64, "%*.3f|", "wd", 10, 3.14159);
    both(64, "%*.2s|", "wp", 10, s);
    both(64, "%-*.3f|", "wd", 10, 3.14159);
    both(64, "%0*.2f|", "wd", 10, 3.14159);
    both(64, "%*.3f|", "wd", -10, 3.14159);
    both(64, "%-*.3f|", "wd", -10, 3.14159);
    both(64, "%*.3d|%*.1s|", "wwwp", 8, 7, -6, s);
    both(64, "%*.3f|%d|%*.2s|%.*f|%s|%*.*f|%x", "wdwwpwdpwwdw", 10, 3.14159, 7, 6, s, 2, 2.71828, s, 9, 1, 1.23456, 255);
    both(160, "%*.3f %*.3f %*.3f %*.3f %*.3f %*.3f", "wdwdwdwdwdwd", 8, 1.5, 9, 2.5, 10, 3.5, 11, 4.5, 12, 5.5, 13, 6.5);
    both(6, "%*.3f", "wd", 10, 3.14159);   // truncated
    both(1, "%*.3f", "wd", 10, 3.14159);
    both(0, "%*.3f", "wd", 10, 3.14159);
    both(11, "%*.3f", "wd", 10, 3.14159);  // exactly full (needs the NUL: 10 chars + NUL)
    both(64, "%*.*f|%10.3f|%.3f|%-10.3f|%010.3f|%.3s", "wwdddddp", 10, 3, 3.14159, 3.14159, 3.14159, 3.14159, 3.14159, s);
    // a starred width of -1 is a width like any other (left-justified, 1): an empty string is padded to it
    both(64, "%*s|", "wp", -1, e);
    both(64, "%*s|%-*s|", "wpwp", -1, s, 3, e);
    both(64, "%*.2s|", "wp", -1, e);
    both(64, "%*d|", "ww", -1, 5);
    // not text a game builds, or written differently by each C library: left to the game's own (counted, not compared)
    both(64, "%*d", "ww", (int)0x80000000, 1);                // INT_MIN: its negation doesn't fit
    both(1000, "%*s", "wp", 70000, s);                        // a width that would allocate megabytes for one string
    both(64, "%f", "d", 1.0 / 0.0); both(64, "%e", "d", -1.0 / 0.0); both(64, "%g", "d", 0.0 / 0.0);
    // the override is registered once per address, however many times the game boots in this process
    n_override = 0;
    rt_fmt_boot(); rt_fmt_boot(); rt_fmt_boot();
    if (n_override != 1) { fails++; printf("DIFF: %d override entries after 3 boots (1 expected)\n", n_override); }
    printf("fmt: %d cases, %d differences, %d fallbacks\n", total, fails, fbs);
    return fails != 0;
}
