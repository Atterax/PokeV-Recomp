#!/usr/bin/env python3
"""tools/scratchpromote.py check (fuzz): random generated-style functions - loops, conditional branches, switches, calls
into callees that read and change registers (direct calls, and the runtime's rt_call / rt_dispatch / rt_svc / rt_brk /
rt_setjmp_site), inline-asm batches that read a register through the struct and write one back (a post-indexed base),
the guest stack and memory, conditional and plain tail calls and returns - run as generated and through regpromote +
scratchpromote, compiled with runtime/cpu.h. Every callee and asm batch logs the registers it sees (so the struct
must be right at each one); the runs must leave the same registers, memory and log.
The runtime calls and the asm batches are written as the generator writes them (the pass must see them as sync points
by their text) and only then, in both copies, turned into test functions: `rt_svc(` -> `t_svc(`, and
`__asm__ volatile("rAwB" ...);` -> `t_asm(c, A, B);` (reads xA, adds 16 to xB), so this runs on any host. With the
pass exact (ABI_SCRATCH = 0, the default) callees read x9..x15 too and the final registers include them.
Also: fixed asm cases (the store-backs before and the reloads after, by text), and deliberately broken copies of the
pass (MUTANTS) that must each fail the fuzz, so it isn't vacuous (--no-mutants skips them: ~35 s more).
Usage: python tools/test_scratchpromote.py [cc] [functions] [seeds, comma-separated] [--no-mutants]
(default clang, 300, 1,2,3)."""
import os, random, re, subprocess, sys, tempfile, types
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import regpromote, scratchpromote

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
argv = [a for a in sys.argv[1:] if a != '--no-mutants']
mutants = '--no-mutants' not in sys.argv
cc = argv[0] if len(argv) > 0 else 'clang'
nfun = int(argv[1]) if len(argv) > 1 else 300
seeds = [int(s) for s in argv[2].split(',')] if len(argv) > 2 else [1, 2, 3]
REGS = list(range(0, 31))
RT = ['rt_call(c);', 'rt_dispatch(c);', 'rt_svc(c, 0x1, 0x1000ull);', 'rt_brk(c, 0x2, 0x1000ull);',
      'rt_setjmp_site(c, 0x1000ull);']
_ASM = re.compile(r'__asm__ volatile\("r(\d+)w(\d+)" :: "r"\(c\) : "memory"\);')


def to_test(lines):
    """The generator's spellings -> the test's functions (after the pass, in both copies)."""
    out = []
    for ln in lines:
        ln = _ASM.sub(r't_asm(c, \1, \2);', ln)
        for n in ('rt_call', 'rt_dispatch', 'rt_svc', 'rt_brk', 'rt_setjmp_site'):
            ln = ln.replace(n + '(', 't_' + n[3:] + '(')
        out.append(ln)
    return out


def fn(name, body):
    return [f'void {name}(Cpu *c) {{', '    FN_ENTER(0x1000ull);'] + ['    ' + l for l in body] + ['}']


def fuzz(sp, seed, nfun):
    """Generates, compiles and runs one batch through the pass module sp. Returns (functions changed, exit code)."""
    rnd = random.Random(seed)
    exact = not sp.ABI_SCRATCH
    # x9..x15: AAPCS scratch - with the shortcut on, a callee doesn't read them and a caller doesn't after a call
    T = set() if exact else set(range(9, 16))
    pieces = []

    def reg():
        return rnd.choice(REGS + [0, 1, 2, 8, 9, 19, 20, 29, 30])

    def piece(ok):
        """A tail-jump target that reads the x9..x15 its caller wrote (a guest function's second half, generated
        apart): at a tail jump the struct must hold them."""
        name = f'f_ce{len(pieces):x}'
        regs = sorted(ok) or [0]
        pieces.append(fn(name, ['{ uint64_t h = 7; ' + ' '.join(f'h = h * 31 + c->x[{r}];' for r in regs) + ' LOG(h); }',
                                f'c->x[0] = c->x[0] + c->x[{regs[0]}];', 'return;']))
        return name

    def stmt(nblk, ncallee, ok):
        """ok: x9..x15 readable here (written since the block's start and the last call), when T holds them: code
        compiled for the ABI never reads them otherwise."""
        def rd():
            while True:
                r = reg()
                if r not in T or r in ok:
                    return r
        k = rnd.randrange(14)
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
        if k == 10:     # an asm batch: reads a register the code wrote (its base), writes one back (post-index)
            w = reg() if rnd.randrange(2) else b
            ok.add(w)
            return f'__asm__ volatile("r{b}w{w}" :: "r"(c) : "memory");'
        if k == 11:     # a runtime call (a blr's rt_call / rt_dispatch, an svc, a brk, a setjmp site)
            ok.clear()
            return f'c->pc = 0x{rnd.randrange(1 << 20):x}ull; ' + rnd.choice(RT)
        if k == 12:     # a switch (gen.py's jump tables: `switch (..) { case ..: goto L_..; ... default: break; }`)
            cases = ' '.join(f'case {i}: goto L_{rnd.randrange(nblk)};' for i in range(rnd.randrange(1, 4)))
            return f'switch (c->x[{rd()}] & 3) {{ {cases} default: break; }}'
        if k == 9 and rnd.randrange(2):
            return f'if (((c->x[{rd()}] >> {rnd.randrange(8)}) & 1) == 0) {{ __attribute__((musttail)) return {piece(ok)}(c); }}'
        a = rd()
        if k in (8, 13):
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

    def sreg(write=False):
        # a callee's registers: not x19..x28 (regpromote leaves them stale in the struct across a call: a real callee
        # only saves and restores them); x9..x15 read only when the pass is exact; x29 read only (a callee leaves it
        # as it found it)
        return rnd.choice([r for r in list(range(19)) + [29, 30] if (r not in T and not (write and r == 29)) or (write and r in T)])

    def callee(name):
        # logs the registers it sees (not x19..x28: regpromote leaves them stale in the struct across a call, by
        # design; not x9..x15 when the shortcut is on), changes some, touches memory and the stack
        skip = '(i < 9 || i > 15)' if T else '1'
        body = ['{ uint64_t h = 0; for (int i = 0; i < 31; i++) if ((i < 19 || i > 28) && ' + skip + ') h = h * 31 + c->x[i]; h = h * 31 + c->sp; LOG(h); }']
        for _ in range(rnd.randrange(0, 4)):
            body.append(f'c->x[{sreg(True)}] = c->x[{sreg()}] ^ 0x{rnd.randrange(1 << 16):x}ull;')
        if rnd.randrange(2):
            body.append(f'{{ uint64_t ea = MB + (c->x[{sreg()}] & 0x1f8); ST64(ea, c->x[{sreg()}] + {len(name)}); }}')
        body.append('return;')
        return fn(name, body)

    ncallee = 6
    src = ['#include <stdio.h>', '#include <string.h>', '#include <stdint.h>', '#include "cpu.h"', 'volatile int g_fnprof;',
           'void fnprof_hit(uint64_t a, uint64_t b, uint64_t c) { (void)a; (void)b; (void)c; }',
           'static uint64_t mem[64], stack[16384], logv[4096]; static int nlog, g_steps;',
           '#define MB ((uint64_t)(uintptr_t)mem)',
           '#define LOG(h) do { if (nlog < 4096) logv[nlog++] = (h); } while (0)',
           # (an asm batch: logs its base register as the struct holds it, then post-indexes it)
           'static void t_asm(Cpu *c, int r, int w) { LOG(c->x[r] * 31 + (uint64_t)r); c->x[w] += 16; }']
    for i in range(ncallee):
        src += callee(f'f_ca{i}')
    for n in ('call', 'dispatch'):
        src += callee(f't_{n}')
    for n in ('svc', 'brk'):
        src += [l.replace('(Cpu *c) {', f'(Cpu *c, uint32_t imm, uint64_t pc) {{ (void)imm; (void)pc;') for l in callee(f't_{n}')]
    src += [l.replace('(Cpu *c) {', '(Cpu *c, uint64_t ret) { (void)ret;') for l in callee('t_setjmp_site')]
    src_at = len(src)
    names = []
    changed = 0
    for f in range(nfun):
        w = work(f'w{f}', ncallee)
        plain = [w[0].replace(f'w{f}(', f'w{f}_plain(')] + w[1:]
        p = regpromote.promote([w[0].replace(f'w{f}(', f'w{f}_prom(')] + w[1:])
        q = sp.promote(p)
        changed += q != p
        src += to_test(plain) + to_test(q)
        names.append(f'w{f}')
    for pc in pieces:
        src[src_at:src_at] = pc
        src_at += len(pc)
    cmp_regs = '(i < 9 || i > 15) && ' if T else ''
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
        for (int i = 0; i < 31; i++) if (''' + cmp_regs + '''a.x[i] != b.x[i]) { printf("%s seed %d: x%d differs\\n", n, seed, i); bad++; }
        if (a.sp != b.sp) { printf("%s seed %d: sp differs\\n", n, seed); bad++; }
        if (memcmp(mem_a, mem, sizeof mem) || memcmp(st_a, stack, sizeof stack)) { printf("%s seed %d: memory differs\\n", n, seed); bad++; }
        if (nlog_a != nlog || memcmp(log_a, logv, nlog * 8)) { printf("%s seed %d: a callee or asm batch saw other registers\\n", n, seed); bad++; }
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
    r = subprocess.run([exe], capture_output=True, text=True)
    return changed, r.returncode, r.stdout


def asm_cases():
    """The inline-asm batch as a sync point, by text (lifter.py emit_asm_batch's shape)."""
    asm = ('__asm__ volatile("ldr x16, [%0, #8]\\n\\t.inst 0x3dc00200\\n\\tadd x16, x16, #16\\n\\tstr x16, [%0, #8]"'
           ' :: "r"(c) : "v0", "x16", "cc", "memory");')
    def run(body):
        q = scratchpromote.promote(regpromote.promote(fn('f_1', body)))
        return q, next(l for l in q if '__asm__' in l)
    # a local dirty before a batch that reads it through the struct: stored back first
    q, ln = run(['c->x[0] = 5;', 'c->x[1] = c->x[0] + 1;', asm, 'c->x[2] = c->x[1] + 1;', 'return;'])
    pre, post = ln.split('__asm__')
    assert 'c->x[1] = xs_1;' in pre and 'c->x[0] = xs_0;' in pre, ln
    # the batch writes x1 (post-index): reloaded after it, and the exit stores the reloaded value
    assert 'xs_1 = c->x[1];' in post, ln
    assert any('c->x[2] = xs_2;' in l for l in q), q
    # a register only written after the batch, never read again: not reloaded
    q, ln = run(['c->x[1] = 7;', asm, 'c->x[3] = 1;', 'return;'])
    assert 'xs_3 = c->x[3]' not in ln.split('__asm__')[1], ln
    # with regpromote's x19..x28 around it too: both passes' store-backs come before the asm
    q, ln = run(['c->x[19] = 3;', 'c->x[1] = c->x[19];', asm, 'c->x[20] = c->x[1];', 'return;'])
    pre, post = ln.split('__asm__')
    assert 'c->x[19] = xr_19;' in pre and 'c->x[1] = xs_1;' in pre and 'xs_1 = c->x[1];' in post, ln
    # a batch under a condition (not what gen.py emits): the function left as it is
    body = ['c->x[1] = 2;', 'if (c->x[2] == 0) { ' + asm + ' }', 'return;']
    p = regpromote.promote(fn('f_1', body))
    assert scratchpromote.promote(p) is p
    print('asm sync checks ok')


MUTANTS = [   # (what it breaks, text in scratchpromote.py, its replacement)
    ('asm batch not a sync point', r"(?P<asm>\b__asm__\b)", r"(?P<asm>\b__asm_never__\b)"),
    ('no store-back before calls', "wb[(i, k)] = d & ~ABI_SCRATCH if e[3] else d",
     "wb[(i, k)] = (d & ~ABI_SCRATCH if e[3] else d) if e[0] == 'exit' else 0"),
    ('no store-back at exits', "s = stores(wb[(i, k)])", "s = ''"),
    ('no reload after calls', "reload[(i, k)] = l\n", "reload[(i, k)] = 0\n"),
    ('no reload after bl / blr', "reload[(i, k)] = l & ~(ABI_SCRATCH | ABI_KEPT)", "reload[(i, k)] = 0"),
    ('no loads at the entry', "entry = lin[0] if n else 0", "entry = 0"),
    ('x9..x15 dead across a bl (the AAPCS shortcut)', "ABI_SCRATCH = 0\n", "ABI_SCRATCH = sum(BIT[r] for r in range(9, 16))\n"),
    ('conditional gotos ignored by liveness', "                    l |= lin[label_at[e[1]]]", "                    pass"),
]


def mutant(old, new):
    src = open(scratchpromote.__file__, encoding='utf-8').read()
    assert src.count(old) == 1, old
    m = types.ModuleType('scratchpromote_mutant')
    exec(compile(src.replace(old, new), 'scratchpromote_mutant', 'exec'), m.__dict__)
    return m


asm_cases()
bad = 0
for s in seeds:
    changed, rc, out = fuzz(scratchpromote, s, nfun)
    print(f'seed {s}: {changed} of {nfun} functions changed by scratchpromote, {out.strip().splitlines()[-1]}', flush=True)
    if rc:
        print(out)
        bad += 1
if mutants:
    for what, old, new in MUTANTS:
        m = mutant(old, new)
        caught = False
        for s in seeds:
            # (the functions follow the real pass's x9..x15 rule, exact: the shortcut's mutant is caught by callees
            # reading them)
            sp = types.SimpleNamespace(promote=m.promote, ABI_SCRATCH=scratchpromote.ABI_SCRATCH)
            _, rc, out = fuzz(sp, s, nfun)
            if rc:
                caught = True
                break
        print(f'mutant "{what}": {"caught" if caught else "NOT CAUGHT"}', flush=True)
        bad += not caught
sys.exit(1 if bad else 0)
