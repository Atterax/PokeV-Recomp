#!/usr/bin/env python3
"""Session-aware reading of LARECOMP_SV_SHINY_TRACE logs (docs/investigations/SHINY-RATE.md 3.9): splits appended
sessions (`---- start`), ties every generator call (GEN, path A1) to the RollCount setter calls (LUA-RC-SET, Lua
f28857118) made on the same block since its previous generation, and lists the A1 generations with a real species above
level 1 that the wild roll function did NOT set (the "one-roll anomalies"), with their block.

    python3 tools/sv_shiny_sessions.py <log>... [--anomalies]
"""
import collections, re, sys

KV = re.compile(r'(\w+)=(\S+)')
EV = re.compile(r'#(\d+) (\S+) ')
A1 = ' 7001245528'  # f_7001245474's return into f_70012451d0 (A1) in GEN's guest stack


def usable_sessions(path):
    """sessions whose LUA-RC-SET lines carry a block (older trace builds logged none, or block=0)"""
    sess, ok = 0, set()
    for line in open(path, errors='replace'):
        if line.startswith('---- start'):
            sess += 1
        elif ' LUA-RC-SET ' in line and ' block=0 ' not in line and ' block=' in line:
            ok.add(sess)
    return ok


def read(path):
    """yields (session, event number, A1-GEN fields, setter values) for every A1 generator call"""
    sess, sets = 0, {}
    for line in open(path, errors='replace'):
        if line.startswith('---- start'):
            sess, sets = sess + 1, {}
            continue
        m = EV.match(line)
        if not m:
            continue
        d = dict(KV.findall(line))
        if m.group(2) == 'LUA-RC-SET':
            sets.setdefault(d['block'], []).append(int(d.get('arg2', -1)))
        elif m.group(2) == 'GEN':
            seq = sets.pop(d['block'], None)
            if A1 in line:
                yield sess, int(m.group(1)), d, seq


def main():
    paths = [a for a in sys.argv[1:] if not a.startswith('--')]
    show = '--anomalies' in sys.argv
    for path in paths:
        print('==', path)
        tally = collections.Counter()
        anomalies = []
        usable = usable_sessions(path)
        for sess, n, d, seq in read(path):
            if sess not in usable:
                tally[(sess, int(d['rc']), '-', '-', 'session without setter blocks: not correlated')] += 1
                continue
            sp, lv, rc = int(d['species']), int(d['level']), int(d['rc'])
            kind = 'set ' + ','.join(map(str, seq)) if seq else 'no setter'
            tally[(sess, rc, 'species>0' if sp else 'species 0', 'level>1' if lv > 1 else 'level 1', kind)] += 1
            if sp and lv > 1 and not seq:
                anomalies.append((sess, n, rc, sp, lv, d.get('mode'), d.get('data', '')[0x10 * 2:0x18 * 2]))
        for k, v in sorted(tally.items()):
            print(f'  session {k[0]}: {v:4d}  rc={k[1]} {k[2]} {k[3]} ({k[4]})')
        print(f'  unset A1 generations (species>0, level>1): {len(anomalies)}')
        if show:
            for a in anomalies:
                print('   session %d #%d rc=%d species=%d level=%d mode=%s ec=%s' % a)


if __name__ == '__main__':
    main()
