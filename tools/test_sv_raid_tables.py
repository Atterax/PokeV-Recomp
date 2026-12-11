#!/usr/bin/env python3
"""tools/za/sv_raid_tables.py (zaprompts --raid-tables): the text it writes is what runtime/hle/sv_tera_raid_shiny.c
parses, and the totals check refuses a table that isn't PKHeX's. With RAID_TABLES=<dir holding the extracted
raid_enemy_0N_array.bin and raid_difficulty_lottery_array.bin> (game files: never committed) it also checks the real
tables: PKHeX's per-star totals, one level per star table (12/20/35/45/75/90), the five difficulty rows PKHeX
documents (Tera9RNG.IsValidStarRand), and the species of the six raids logged in the game (P2.3a).
    python3 tools/test_sv_raid_tables.py
"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), 'za'))
import sv_raid_tables as srt  # noqa: E402

ROWS = [[(1, 80), (2, 20)], [(1, 30), (2, 40), (3, 30)], [(1, 20), (2, 20), (3, 30), (4, 30)], [(3, 40), (4, 35), (5, 25)],
        [(3, 30), (4, 40), (5, 30)]]


def synth():
    t = {}
    for s, (sl, vl) in srt.TOTALS.items():
        common = min(sl, vl)
        t[s] = [{'romver': 0, 'rate': 100, 'species': 100 + i, 'form': 0, 'level': 10 * s, 'gem': 1} for i in range(common // 100)]
        if sl > common: t[s].append({'romver': 1, 'rate': sl - common, 'species': 999, 'form': 0, 'level': 10 * s, 'gem': 1})
        if vl > common: t[s].append({'romver': 2, 'rate': vl - common, 'species': 998, 'form': 0, 'level': 10 * s, 'gem': 1})
    return t


def main():
    assert srt.fnv1a64('') == 0xCBF29CE484222645
    t = synth()
    srt.check(t, ROWS)
    txt = srt.text(t, ROWS)
    assert txt.startswith('svraid 1\n') and txt.endswith('d 5 5 30\n')
    assert '4 1 100 999 0 40 1' in txt and '4 2 0 998' not in txt
    bad = dict(t)
    bad[1] = t[1][:-1]
    for args in ((bad, ROWS), (t, ROWS[:4]), (t, ROWS[:4] + [[(3, 50)]])):
        try:
            srt.check(*args)
            raise SystemExit('a wrong table was accepted')
        except ValueError:
            pass
    d = os.environ.get('RAID_TABLES')
    if d:
        real = {s: srt.parse_enemy(open(os.path.join(d, os.path.basename(p)), 'rb').read()) for s, p in srt.PATHS.items()}
        rows = srt.parse_difficulty(open(os.path.join(d, os.path.basename(srt.DIFFICULTY)), 'rb').read())
        srt.check(real, rows)
        assert rows == ROWS, rows
        assert [sorted({e['level'] for e in real[s]}) for s in range(1, 7)] == [[12], [20], [35], [45], [75], [90]]
        avail = lambda s: [e for e in real[s] if e['romver'] in (0, 2)]  # (Violet: P2.3a's list indices)
        for s, idx, sp in ((1, 14, 401), (1, 1, 174), (1, 34, 915), (3, 11, 188), (3, 45, 921), (2, 52, 974)):
            assert avail(s)[idx]['species'] == sp, (s, idx, avail(s)[idx])
        print('real tables: ok (totals, levels, difficulty rows, 6 logged raids)')
    else:
        print('real tables: SKIPPED (no RAID_TABLES)')
    print('sv raid tables: passed')


if __name__ == '__main__':
    main()
