#!/usr/bin/env python3
"""tools/scratchpromote.py check (fuzz): random generated-style functions - loops, conditional branches, calls into
callees that read and change registers, the guest stack and memory, conditional and plain tail calls and returns -
run as generated and through regpromote + scratchpromote, compiled with runtime/cpu.h. Every callee logs the
registers it sees (so the struct must be right at each call); the runs must leave the same registers, memory and log.
Usage: python tools/test_scratchpromote.py [cc] [functions] [seed] (default clang, 300, 1)."""
import os, random, subprocess, sys, tempfile
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import regpromote, scratchpromote

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
cc = sys.argv[1] if len(sys.argv) > 1 else 'clang'
nfun = int(sys.argv[2]) if len(sys.argv) > 2 else 300
rnd = random.Random(int(sys.argv[3]) if len(sys.argv) > 3 else 1)
REGS = list(range(0, 31))


def reg():
    return rnd.choice(REGS + [0, 1, 2, 8, 9, 19, 20, 29, 30])


def fn(name, body):
    return [f'void {name}(Cpu *c) {{', '    FN_ENTER(0x1000ull);'] + ['    ' + l for l in body] + ['}']


T = set(range(9, 16))   # x9..x15: AAPCS scratch - a callee doesn't read them, a caller doesn't after a call


def stmt(nblk, ncallee, ok):
    """ok: x9..x15 readable here (written since the block's start and the last call): code compiled for the ABI
    never reads them otherwise."""
    def rd():
        while True:
            r = reg()
            if r not in T or r in ok:
                return r
    k = rnd.randrange(10)
    a, b = reg(), rd()
    if k < 3:
        ok.add(a)
        return f'c->x[{a}] = (uint64_t)(c->x[{b}] * 3 + {rnd.randrange(100)}ull);'
    if k == 3:
        a = rd()
        return f'{{ uint64_t ea = MB + (c->x[{b}] & 0x1f8); uint64_t v = LD64(ea); c->x[{a}] = (uint64_t)(v + c->x[{a}]); }}'
    if k == 4:
        a = rd()
        return f'{{ uint64_t ea = MB + (c->x[{b}] & 0x1f8); ST64(ea, c->x[{a}]); }}'
    if k == 5:
        a = rd()
        return f'c->sp = (uint64_t)(c->sp - 16); {{ uint64_t ea = c->sp; ST64(ea, c->x[{a}]); ST64(ea + 8, c->x[{b}]); }}'
    if k == 6:
        ok.add(a)
        return f'{{ uint64_t ea = c->sp; uint64_t v = LD64(ea); c->x[{a}] = (uint64_t)(v); }} c->sp = (uint64_t)(c->sp + 16);'
    if k == 7:
        ok.clear()
        return f'c->x[30] = 0x{rnd.randrange(1 << 20):x}ull; f_ca{rnd.randrange(ncallee)}(c);'
    if k == 9 and rnd.randrange(2):
        return f'if (((c->x[{rd()}] >> {rnd.randrange(8)}) & 1) == 0) {{ __attribute__((musttail)) return {piece(ok)}(c); }}'
    a = rd()
    if k == 8:
        return f'if ((c->x[{a}] & 3) == {rnd.randrange(4)}) {{ goto L_{rnd.randrange(nblk)}; }}'
    return f'if (((c->x[{a}] >> {rnd.randrange(8)}) & 1) == 0) {{ __attribute__((musttail)) return f_ca{rnd.randrange(ncallee)}(c); }}'


def work(name, ncallee):
    nblk = rnd.randrange(2, 7)
    body = []
    for blk in range(nblk):
        body.append(f'L_{blk}:;')
        body.append('if (++g_steps > 400) { return; }')
        ok = set()
        for _ in range(rnd.randrange(1, 7)):
            body.append(stmt(nblk, ncallee, ok))
        e = rnd.randrange(4)
        if e == 0:
            body.append(f'goto L_{rnd.randrange(nblk)};')
        elif e == 1:
            body.append('return;')
        elif e == 2:
            body.append(f'__attribute__((musttail)) return f_ca{rnd.randrange(ncallee)}(c);')
        elif e == 3 and ok:
            body.append(f'__attribute__((musttail)) return {piece(ok)}(c);')
    body.append('return;')
    return fn(name, body)


pieces = []


def piece(ok):
    """A tail-jump target that reads the x9..x15 its caller wrote (a guest function's second half, generated apart):
    at a tail jump the struct must hold them."""
    name = f'f_ce{len(pieces):x}'
    regs = sorted(ok) or [0]
    pieces.append(fn(name, ['{ uint64_t h = 7; ' + ' '.join(f'h = h * 31 + c->x[{r}];' for r in regs) + ' LOG(h); }',
                            f'c->x[0] = c->x[0] + c->x[{regs[0]}];', 'return;']))
    return name


def sreg(write=False):
    # a callee's registers: not x19..x28 (regpromote leaves them stale in the struct across a call: a real callee only
    # saves and restores them); x9..x15 written (clobbered), never read
    # (x29 read only: a callee leaves it as it found it)
    return rnd.choice([r for r in list(range(19)) + [29, 30] if (r not in T and not (write and r == 29)) or (write and r in T)])


def callee(i):
    # logs the registers it sees (not x19..x28: regpromote leaves them stale in the struct across a call, by design;
    # not x9..x15: AAPCS scratch, the caller's values aren't the callee's to read), changes some, touches memory and
    # the stack
    body = ['{ uint64_t h = 0; for (int i = 0; i < 31; i++) if ((i < 19 || i > 28) && (i < 9 || i > 15)) h = h * 31 + c->x[i]; h = h * 31 + c->sp; LOG(h); }']
    for _ in range(rnd.randrange(0, 4)):
        # (not x19..x28: callee-saved, regpromote counts on every callee leaving them as it found them)
        body.append(f'c->x[{sreg(True)}] = c->x[{sreg()}] ^ 0x{rnd.randrange(1 << 16):x}ull;')
    if rnd.randrange(2):
        body.append(f'{{ uint64_t ea = MB + (c->x[{sreg()}] & 0x1f8); ST64(ea, c->x[{sreg()}] + {i}); }}')
    body.append('return;')
    return fn(f"f_ca{i}", body)


ncallee = 6
src = ['#include <stdio.h>', '#include <string.h>', '#include <stdint.h>', '#include "cpu.h"', 'volatile int g_fnprof;',
       'void fnprof_hit(uint64_t a, uint64_t b, uint64_t c) { (void)a; (void)b; (void)c; }',
       'static uint64_t mem[64], stack[16384], logv[4096]; static int nlog, g_steps;',
       '#define MB ((uint64_t)(uintptr_t)mem)',
       '#define LOG(h) do { if (nlog < 4096) logv[nlog++] = (h); } while (0)']
for i in range(ncallee):
    src += callee(i)
src_at = len(src)
names = []
changed = 0
for f in range(nfun):
    w = work(f'w{f}', ncallee)
    plain = [w[0].replace(f'w{f}(', f'w{f}_plain(')] + w[1:]
    p = regpromote.promote([w[0].replace(f'w{f}(', f'w{f}_prom(')] + w[1:])
    q = p if os.environ.get("NO_SP") else scratchpromote.promote(p)
    changed += q != p
    src += plain + q
    names.append(f'w{f}')
for pc in pieces:
    src[src_at:src_at] = pc
    src_at += len(pc)
src += ['''
static uint64_t mem_a[64], log_a[4096]; static int nlog_a;
static void setup(Cpu *c, int seed) {
    memset(c, 0, sizeof *c); nlog = 0; g_steps = 0;
    for (int i = 0; i < 31; i++) c->x[i] = 0x1000 + i * 7 + seed * 13;
    for (int i = 0; i < 64; i++) mem[i] = i * 3 + 1 + seed;
    memset(stack, 0, sizeof stack);
    c->sp = (uint64_t)(uintptr_t)&stack[8192];
}
typedef void (*F)(Cpu *);
static int check(const char *n, F plain, F prom) {
    int bad = 0;
    for (int seed = 0; seed < 4; seed++) {
        Cpu a, b;
        setup(&a, seed); plain(&a); memcpy(mem_a, mem, sizeof mem); memcpy(log_a, logv, sizeof logv); nlog_a = nlog;
        static uint64_t st_a[16384]; memcpy(st_a, stack, sizeof stack);
        setup(&b, seed); prom(&b);
        for (int i = 0; i < 31; i++) if ((i < 9 || i > 15) && a.x[i] != b.x[i]) { printf("%s seed %d: x%d differs\\n", n, seed, i); bad++; }
        if (a.sp != b.sp) { printf("%s seed %d: sp differs\\n", n, seed); bad++; }
        if (memcmp(mem_a, mem, sizeof mem) || memcmp(st_a, stack, sizeof stack)) { printf("%s seed %d: memory differs\\n", n, seed); bad++; }
        if (nlog_a != nlog || memcmp(log_a, logv, nlog * 8)) { printf("%s seed %d: a callee saw other registers\\n", n, seed); bad++; }
    }
    return bad;
}
int main(void) {
    int bad = 0;''']
for n in names:
    src.append(f'    bad += check("{n}", {n}_plain, {n}_prom);')
src += ['    printf("%d mismatches\\n", bad);', '    return bad != 0;', '}']

d = tempfile.mkdtemp()
c_path, exe = os.path.join(d, 't.c'), os.path.join(d, 't.exe')
open(c_path, 'w').write('\n'.join(src) + '\n')
ccmd = cc.split() + ['-O1', '-DGUEST_VOLATILE', '-fno-strict-aliasing', '-w', '-I', os.path.join(root, 'runtime'),
                     c_path, '-o', exe]
subprocess.run(ccmd, check=True)
print(f'{changed} of {nfun} functions changed by scratchpromote', flush=True)
sys.exit(subprocess.run([exe]).returncode)
