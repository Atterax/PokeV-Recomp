// nn::util::SNPrintf on the host. Scarlet / Violet's map (Y) formats ~164,000 strings the frame it opens (the map's
// names and keys), every character through VFormatString's output callback: 5.2 million guest calls, ~165 ms of the
// game's main thread each time the map opens, at 30 fps as at 60 (found with LARECOMP_FNPROF over that frame). The
// game reaches SNPrintf through its PLT (an indirect call), so a runtime override takes it: no game code rebuild.
//
// The formatting is C's: each conversion is handed to the host's snprintf with its flags, width, precision and length,
// its argument taken as AArch64's variadic calls pass them (integers and pointers in x3-x7, floating point in v0-v7,
// the rest on the stack in order). A format with anything else (%n, wide characters, %ls...) goes to the game's own.
// LARECOMP_FMT_CHECK=1: every call made both ways, any difference in the text or the count logged ([fmt] lines), and
// the most used formats at the end of each 600 frames' worth of calls. LARECOMP_FMT=0: the game's own.
#include "../rt.h"
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG(...) rt_log(__VA_ARGS__)

static uint64_t snp_addr;  // nn::util::SNPrintf in the SDK
static int check = -1;

typedef struct { Cpu *c; int gr, vr, st; } Args;  // next x register (3..7), v register (0..7), stack slot
static uint64_t arg_int(Args *a) {
    if (a->gr < 8) return a->c->x[a->gr++];
    return *(volatile uint64_t *)(uintptr_t)(a->c->sp + 8ull * a->st++);
}
static double arg_dbl(Args *a) {
    if (a->vr < 8) { double d; memcpy(&d, &a->c->v[a->vr++], 8); return d; }
    double d;
    memcpy(&d, (const void *)(uintptr_t)(a->c->sp + 8ull * a->st++), 8);
    return d;
}

typedef struct { char *p; size_t n, cap; bool heap; } Out;  // (on the stack until it outgrows it)
static void out_put(Out *o, const char *s, size_t n) {
    if (o->n + n + 1 > o->cap) {
        size_t cap = o->cap * 2;
        while (o->n + n + 1 > cap) cap *= 2;
        char *p = malloc(cap);
        memcpy(p, o->p, o->n);
        if (o->heap) free(o->p);
        o->p = p, o->cap = cap, o->heap = true;
    }
    memcpy(o->p + o->n, s, n);
    o->n += n;
}

// The formatted text into o (false: a conversion this doesn't do - the game's own then)
static bool format(Cpu *c, const char *f, Out *o) {
    Args a = {c, 3, 0, 0};
    while (*f) {
        const char *pct = strchr(f, '%');
        if (!pct) { out_put(o, f, strlen(f)); break; }
        out_put(o, f, (size_t)(pct - f));
        f = pct + 1;
        if (*f == '%') { out_put(o, "%", 1); f++; continue; }
        char spec[48] = "%";
        size_t k = 1;
        while (*f && strchr("-+ #0", *f) && k < 8) spec[k++] = *f++;
        if (*f == '\'') return false;  // (thousands grouping: locale-dependent)
        int width = 0, prec = -1;
        bool starw = false;  // (a width taken from the arguments: any int, -1 included, so not a sentinel)
        char lit[24];  // (a literal precision: written after a starred width, which goes in below)
        size_t lk = 0;
        if (*f == '*') {
            width = (int)(int32_t)arg_int(&a), starw = true, f++;
            if (width == INT_MIN) return false;  // (its negation doesn't fit)
        }
        else while (*f >= '0' && *f <= '9' && k < 16) spec[k++] = *f++;
        if (*f == '.') {
            f++;
            if (*f == '*') { prec = (int)(int32_t)arg_int(&a); f++; }
            else { lit[lk++] = '.'; while (*f >= '0' && *f <= '9' && lk < 23) lit[lk++] = *f++; }
        }
        if (starw || prec != -1) {  // (the starred values written in: the host call takes fixed arguments)
            if (starw) { if (width < 0) { spec[k++] = '-'; width = -width; } k += snprintf(spec + k, 12, "%d", width); }
            if (prec >= 0) k += snprintf(spec + k, 13, ".%d", prec);
        }
        memcpy(spec + k, lit, lk), k += lk;
        int len = 0;  // 1 h, 2 hh, 3 l, 4 ll / j / z / t
        if (f[0] == 'h' && f[1] == 'h') len = 2, f += 2;
        else if (*f == 'h') len = 1, f++;
        else if (f[0] == 'l' && f[1] == 'l') len = 4, f += 2;
        else if (*f == 'l') len = 3, f++;
        else if (*f == 'j' || *f == 'z' || *f == 't') len = 4, f++;
        else if (*f == 'L') return false;
        char conv = *f++;
        char buf[512];
        int n;
        switch (conv) {
        case 'd': case 'i': {
            int64_t v = (int64_t)arg_int(&a);
            if (len == 1) v = (int16_t)v; else if (len == 2) v = (int8_t)v; else if (len < 3) v = (int32_t)v;
            strcpy(spec + k, "lld");
            n = snprintf(buf, sizeof buf, spec, (long long)v);
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            uint64_t v = arg_int(&a);
            if (len == 1) v = (uint16_t)v; else if (len == 2) v = (uint8_t)v; else if (len < 3) v = (uint32_t)v;
            spec[k] = 'l', spec[k + 1] = 'l', spec[k + 2] = conv, spec[k + 3] = 0;
            n = snprintf(buf, sizeof buf, spec, (unsigned long long)v);
            break;
        }
        case 'c':
            if (len) return false;
            spec[k] = 'c', spec[k + 1] = 0;
            n = snprintf(buf, sizeof buf, spec, (int)(unsigned char)arg_int(&a));
            break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
            spec[k] = conv, spec[k + 1] = 0;
            double d = arg_dbl(&a);
            if (!isfinite(d)) return false;  // ("inf" / "nan" are written differently by each C library: the game's own text)
            n = snprintf(buf, sizeof buf, spec, d);
            break;
        case 's': {
            if (len) return false;
            const char *s = (const char *)(uintptr_t)arg_int(&a);
            if (!s) return false;  // (the game's own text for a null string)
            spec[k] = 's', spec[k + 1] = 0;
            if (k == 1) { out_put(o, s, strlen(s)); continue; }
            n = snprintf(NULL, 0, spec, s);
            if (n < 0 || n > 65535) return false;  // (a starred width this large is not text a game builds: its own function)
            char *t = malloc((size_t)n + 1);
            snprintf(t, (size_t)n + 1, spec, s);
            out_put(o, t, (size_t)n);
            free(t);
            continue;
        }
        default: return false;  // (%n, %ls; %p and %a, which the host writes its own way)
        }
        if (n < 0 || n >= (int)sizeof buf) return false;
        out_put(o, buf, (size_t)n);
    }
    return true;
}

// formats seen (LARECOMP_FMT_CHECK): pointer -> count
#define NFMT 256
static struct { _Atomic uint64_t p; _Atomic uint64_t n; } fmts[NFMT];
static _Atomic uint64_t calls, fallbacks, diffs;

static void snp(Cpu *c) {
    uint64_t gbuf = c->x[0], gn = c->x[1];
    const char *f = (const char *)(uintptr_t)c->x[2];
    char small[256];
    Out o = {small, 0, sizeof small, false};
    bool ok = f && format(c, f, &o);
    if (check) {
        uint64_t k = atomic_fetch_add(&calls, 1);
        for (unsigned h = (unsigned)((uintptr_t)f >> 3) % NFMT, i = 0; i < NFMT; i++, h = (h + 1) % NFMT) {
            uint64_t cur = atomic_load(&fmts[h].p);
            if (cur == (uintptr_t)f || (!cur && atomic_compare_exchange_strong(&fmts[h].p, &cur, (uintptr_t)f)) ||
                cur == (uintptr_t)f) { atomic_fetch_add(&fmts[h].n, 1); break; }
        }
        if (k % 200000 == 199999) {
            LOG("[fmt] %llu calls, %llu to the game's own, %llu differences; most used formats:\n",
                (unsigned long long)k + 1, (unsigned long long)fallbacks, (unsigned long long)diffs);
            for (int r = 0; r < 8; r++) {
                int best = -1;
                for (int i = 0; i < NFMT; i++)
                    if ((int64_t)fmts[i].n > 0 && (best < 0 || fmts[i].n > fmts[best].n)) best = i;
                if (best < 0) break;
                LOG("[fmt]   %8llu \"%.60s\"\n", (unsigned long long)fmts[best].n, (const char *)(uintptr_t)fmts[best].p);
                fmts[best].n = 0;  // (counted again from here)
            }
        }
    }
    if (!ok) {
        if (check) atomic_fetch_add(&fallbacks, 1);
        if (o.heap) free(o.p);
        dispatch_lookup(snp_addr)(c);
        return;
    }
    if (check) {  // the game's own into a scratch copy of the buffer, then compared
        dispatch_lookup(snp_addr)(c);
        int64_t want = (int64_t)(int32_t)c->x[0];
        size_t m = gn ? (o.n < gn ? o.n : gn - 1) : 0;
        if (want != (int64_t)o.n || (gn && memcmp((const void *)(uintptr_t)gbuf, o.p, m))) {
            if (atomic_fetch_add(&diffs, 1) < 20)
                LOG("[fmt] differs: \"%.80s\" -> game's \"%.80s\" (%lld), ours \"%.*s\" (%zu)\n", f,
                    gn ? (const char *)(uintptr_t)gbuf : "", (long long)want, (int)(m < 80 ? m : 80), o.p, o.n);
        }
        if (o.heap) free(o.p);
        return;  // (the game's result stands)
    }
    if (gn) {
        size_t m = o.n < gn ? o.n : gn - 1;
        memcpy((void *)(uintptr_t)gbuf, o.p, m);
        ((char *)(uintptr_t)gbuf)[m] = 0;
    }
    c->x[0] = (uint32_t)o.n;
    if (o.heap) free(o.p);
}

void rt_fmt_boot(void) {
    static uint64_t registered;  // (the override table is never emptied: one entry per address, not one per in-place reboot)
    const char *e = getenv("LARECOMP_FMT");
    if (e && !atoi(e)) return;
    check = getenv("LARECOMP_FMT_CHECK") && atoi(getenv("LARECOMP_FMT_CHECK"));
    snp_addr = loader_find_symbol("_ZN2nn4util8SNPrintfEPcmPKcz");
    if (!snp_addr || !dispatch_lookup(snp_addr)) { LOG("[fmt] no nn::util::SNPrintf: the game's own\n"); return; }
    if (registered != snp_addr) hle_override(snp_addr, snp, "nn_util_SNPrintf"), registered = snp_addr;
    LOG("[fmt] nn::util::SNPrintf on the host%s\n", check ? " (checked against the game's own: LARECOMP_FMT_CHECK)" : "");
}
