"""The rest of the integer registers as C locals: x0..x18, x29, x30 and sp (gen.py emit_function, after regpromote).

Every generated function reads and writes the guest's registers in the Cpu struct (c->x[n], c->sp), and the C
compiler must treat each guest store (GUEST_VOLATILE, -fno-strict-aliasing) as one that may change the struct: a
register read after a store is a load again, a register written is a store each time, and a loop keeps its
temporaries in memory. regpromote.py handles x19..x28 (callee-saved: valid across calls without any work). This pass
handles the others, which a callee may read and write: the struct is made right exactly where code outside the
function can see it, and nowhere else -
  - before a call (a bl / blr, a svc, a brk: `f(c);`, `rt_dispatch(c);`, `rt_call(c);`, `rt_svc(c, ..)`), before an
    inline-asm batch (`--simd asm`, AArch64 hosts: lifter.py emit_asm_batch loads its base / index registers from
    c->x and stores a post-indexed base back there - a sync point, as in regpromote.py) and before an exit (a return,
    a tail call, rt_udf), the locals written since the struct was last right ("dirty", a forward may-analysis) are
    stored back;
  - after a call or an asm batch the locals read later before being written are loaded again (liveness, backward; a store-back counts
    as a read, so a local stored back on a path that didn't write it holds the struct's value there);
  - at the entry the locals read before being written are loaded.
Every call and exit is a full sync (store back what's dirty, reload what's live). The AAPCS shortcuts flagfuse.py
and regpromote.py rely on (x9..x15 dead across a bl, x29 / sp kept) are here too but off by default: a static scan
found only 3 callees reading x9..x15 first, yet with them on the game ran differently (see ABI_SCRATCH below).
The C compiler then keeps the registers in host registers between calls, and in loops without calls never
touches the struct. Not for the functions regpromote skips (entries or exits it can't see: jump tables to any
instruction, hooks / patches, setjmp sites).
Checked by tools/test_scratchpromote.py.
"""
import re

REGS = list(range(0, 19)) + [29, 30]
NAMES = {r: f'xs_{r}' for r in REGS}
NAMES['sp'] = 'xs_sp'
BIT = {r: 1 << i for i, r in enumerate(REGS)}
BIT['sp'] = 1 << len(REGS)
ALL = (1 << (len(REGS) + 1)) - 1
# The AAPCS relaxations (x9..x15 not written back before a bl/blr nor reloaded after it, x29/sp not reloaded) are
# off: Pokémon Violet's code breaks them somewhere (with them on, a hidden route start ran ~12% more guest calls per
# frame, f_7000b66040 2.3x - the game itself behaved differently), so every call is a full sync. Set the masks to
# re-enable them for an experiment, here in the source (x9..x15: sum(BIT[r] for r in range(9, 16)); x29 / sp:
# BIT[29] | BIT['sp']) - not from the environment: this file is in GAMELIB_ID, an environment variable isn't, and a
# stray one would build a library that behaves otherwise under the same id.
ABI_SCRATCH = 0
ABI_KEPT = 0

_TOK = re.compile(r'c->x\[(\d+)\](\s*=(?!=))?|c->sp\b(\s*=(?!=))?'
                  r'|(?P<ret>\breturn\b)'
                  r'|(?P<call>\b(?:(?P<abi>f_[0-9a-f]+|rt_dispatch|rt_call)|rt_svc|rt_brk|rt_setjmp_site)\(c[,)])'
                  r'|(?P<asm>\b__asm__\b)'
                  r'|(?P<udf>\brt_udf\(c,)'
                  r'|(?P<cond>\b(?:if|switch) \()'
                  r'|(?P<goto>\bgoto (L_\w+);)'
                  r'|(?P<semi>;)')
_LABEL = re.compile(r'^\s*(L_\w+):;?\s*$')


_cache = {}


def _parse(ln):
    ev = _cache.get(ln)
    if ev is None:
        if len(_cache) > 400000:
            _cache.clear()
        ev = _cache[ln] = _parse1(ln)
    return ev


def _parse1(ln):
    """A line as events in execution order: ('r', bit) read, ('w', bit, cond) write, ('sync', pos, cond, abi) a call
    that returns here, or an inline-asm batch (pos: the text offset just after its statement; abi: a bl / blr, not a
    svc / brk / asm), ('exit', pos,
    cond, abi) a return / tail call / rt_udf (pos: where to put the store-backs; abi: a plain return), ('goto', label,
    cond). A write is an event at its statement's end (its
    right-hand side reads first)."""
    ev, pending, cond, in_ret = [], [], False, None
    for m in _TOK.finditer(ln):
        if m.group(1) is not None or m.group(0).startswith('c->sp'):
            b = BIT.get(int(m.group(1))) if m.group(1) is not None else BIT['sp']
            if b is None:
                continue
            if m.group(2) or m.group(3):
                pending.append(('w', b, cond))
            else:
                ev.append(('r', b))
        elif m.group('ret'):
            in_ret = m.start()
            at = m.start()
            if ln[:at].endswith('__attribute__((musttail)) '):
                at -= len('__attribute__((musttail)) ')
            ev.append(('exit', at, cond, ln.startswith(';', m.end())))      # (abi: a plain `return;`)
        elif m.group('call'):
            if in_ret is None:
                ev.append(('sync', ln.index(';', m.end()) + 1, cond, m.group('abi') is not None))
        elif m.group('asm'):
            # (a full sync, not a bl's: the batch reads and writes whichever registers it names. Its string has no ';'
            # - its lines are joined by \n\t - so its statement ends at the first one)
            ev.append(('sync', ln.index(';', m.end()) + 1, cond, False))
        elif m.group('udf'):
            ev.append(('exit', m.start(), cond, False))
        elif m.group('cond'):
            cond = True
        elif m.group('goto'):
            ev.extend(pending); pending = []
            ev.append(('goto', m.group('goto')[5:-1], cond))
        elif m.group('semi'):
            ev.extend(pending); pending = []
            in_ret = None
    ev.extend(pending)
    # a call's statement ends with its ';' (`f(c);`): the writes before it on the line were emitted at their own ';'
    return ev


def promote(lines):
    """lines: a generated function as gen.py emits it (first two lines `void f(Cpu *c) {` and FN_ENTER, last `}`,
    possibly already through regpromote). Returns it with x0..x18, x29, x30 and sp as locals (unchanged when it uses
    none)."""
    head, body = lines[:2], lines[2:-1]
    decl = []
    if body and body[0].lstrip().startswith('uint64_t xr_'):
        decl, body = [body[0]], body[1:]
    text = '\n'.join(body)
    if 'c->x[' not in text and 'c->sp' not in text:
        return lines
    evs = [_parse(ln) for ln in body]
    if any(e[0] == 'sync' and e[2] for ev in evs for e in ev):
        return lines                        # a call that may not run: not modelled
    n = len(body)
    # straight lines (no call, exit or jump): summaries - read before written, written unconditionally, written
    simple = [None] * n
    for i, ev in enumerate(evs):
        if all(e[0] in ('r', 'w') for e in ev):
            u = kl = w = 0
            for e in ev:
                if e[0] == 'r':
                    if not kl & e[1]:
                        u |= e[1]
                else:
                    w |= e[1]
                    if not e[2]:
                        kl |= e[1]
            simple[i] = (u, kl, w)
    label_at = {}
    for i, ln in enumerate(body):
        m = _LABEL.match(ln)
        if m:
            label_at[m.group(1)] = i
    succ, falls_l = [], []
    for i, ev in enumerate(evs):
        s, falls = [], True
        for e in ev:
            if e[0] == 'goto':
                if e[1] not in label_at:
                    return lines            # a jump this can't follow: leave the function as it is
                s.append(label_at[e[1]])
                if not e[2]:
                    falls = False
            elif e[0] == 'exit' and not e[2]:
                falls = False
            if not falls:
                break
        if falls and i + 1 < n:
            s.append(i + 1)
        succ.append(s)
        falls_l.append(falls)
    falls = falls_l
    pred = [[] for _ in range(n)]
    for i, s in enumerate(succ):
        for j in s:
            pred[j].append(i)

    # forward: dirty locals (may), store-back sets at each sync / exit
    def fwd(i, d, record):
        """d: dirty at the line's start. Returns [(successor, dirty there)]."""
        sm = simple[i]
        if sm is not None:
            return [(i + 1, d | sm[2])] if i + 1 < n else []
        edges = []
        for k, e in enumerate(evs[i]):
            if e[0] == 'w':
                d |= e[1]
            elif e[0] in ('sync', 'exit'):
                if record:
                    wb[(i, k)] = d & ~ABI_SCRATCH if e[3] else d
                if e[0] == 'sync' or not e[2]:
                    d = 0
            elif e[0] == 'goto':
                edges.append((label_at[e[1]], d))
            if e[0] in ('goto', 'exit') and not e[2]:
                return edges
        if i + 1 < n:
            edges.append((i + 1, d))
        return edges
    wb = {}   # (line, event index) -> store-back mask
    din = [0] * n
    work = [0]
    seen = [False] * n
    seen[0] = True
    while work:
        i = work.pop()
        for j, d in fwd(i, din[i], False):
            if not seen[j] or (din[j] | d) != din[j]:
                seen[j] = True
                din[j] |= d
                work.append(j)
    for i in range(n):
        fwd(i, din[i], True)

    # backward: needed locals (read, or stored back, before written); reload sets after each sync
    lin = [0] * n
    lout = [0] * n
    work = list(range(n))           # (pop() takes the last line first)
    inq = [True] * n
    reload = {}
    def back(i, record):
        sm = simple[i]
        if sm is not None:
            return sm[0] | ((lin[i + 1] if i + 1 < n else 0) & ~sm[1])
        ev = evs[i]
        l = lin[i + 1] if i + 1 < n and (i + 1) in succ[i] and falls[i] else 0
        # events past an unconditional goto / exit never run
        last = len(ev)
        for k, e in enumerate(ev):
            if e[0] in ('goto', 'exit') and not e[2]:
                last = k + 1
                break
        for k in range(last - 1, -1, -1):
            e = ev[k]
            if e[0] == 'r':
                l |= e[1]
            elif e[0] == 'w':
                if not e[2]:
                    l &= ~e[1]
            elif e[0] == 'goto':
                if not e[2]:
                    l = lin[label_at[e[1]]]
                else:
                    l |= lin[label_at[e[1]]]
            elif e[0] == 'sync':
                if e[3]:    # a bl / blr: x9..x15, x29, sp not reloaded (their locals keep what they held before the call)
                    if record:
                        reload[(i, k)] = l & ~(ABI_SCRATCH | ABI_KEPT)
                    l = wb.get((i, k), 0) | (l & (ABI_SCRATCH | ABI_KEPT))
                else:
                    if record:
                        reload[(i, k)] = l
                    l = wb.get((i, k), 0)
            elif e[0] == 'exit':
                w = wb.get((i, k), 0)
                l = w if not e[2] else (l | w)
        return l
    while work:
        i = work.pop(); inq[i] = False
        l = back(i, False)
        if l != lin[i]:
            lin[i] = l
            for p in pred[i]:
                if not inq[p]:
                    inq[p] = True; work.append(p)
    for i in range(n):
        back(i, True)

    used = 0
    for ev in evs:
        for e in ev:
            if e[0] in ('r', 'w'):
                used |= e[1]
    if not used:
        return lines
    regs = [r for r in REGS + ['sp'] if used & BIT[r]]
    def mem(r):
        return 'c->sp' if r == 'sp' else f'c->x[{r}]'
    def stores(mask):
        return ''.join(f'{mem(r)} = {NAMES[r]}; ' for r in regs if mask & BIT[r])
    def loads(mask):
        return ''.join(f' {NAMES[r]} = {mem(r)};' for r in regs if mask & BIT[r])
    entry = lin[0] if n else 0
    out = head + decl + ['    uint64_t ' + ', '.join(f'{NAMES[r]} = ' + (mem(r) if entry & BIT[r] else '0')
                                                   for r in regs) + ';']
    sub = re.compile(r'c->x\[(\d+)\]|c->sp\b')
    def rename(s):
        def f(m):
            if m.group(1) is None:
                return NAMES['sp']
            r = int(m.group(1))
            return NAMES[r] if r in NAMES else m.group(0)
        return sub.sub(f, s)
    for i, ln in enumerate(body):
        ev = evs[i]
        ins = []    # (text position, text, before?) insertions in the original line
        for k, e in enumerate(ev):
            if e[0] == 'sync':
                pos = e[1]
                # the call statement: from the start of its name to `pos`
                start = max(ln.rfind(';', 0, pos - 1), ln.rfind('{', 0, pos - 1)) + 1
                ins.append((start, ' { ' + stores(wb[(i, k)]).rstrip() + ' ', False))
                ins.append((pos, ' ' + loads(reload.get((i, k), 0)).strip() + ' }', False))
            elif e[0] == 'exit':
                s = stores(wb[(i, k)])
                if s:
                    ins.append((e[1], s, False))
        # rename the original text in pieces between insertion points, so the inserted c-> references stay
        pts = sorted(ins, key=lambda t: t[0])
        res, prev = [], 0
        for pos, txt, _ in pts:
            res.append(rename(ln[prev:pos]))
            res.append(txt)
            prev = pos
        res.append(rename(ln[prev:]))
        out.append(''.join(res).replace('{  ', '{ ').replace('  }', ' }'))
    out.append(lines[-1])
    return out
