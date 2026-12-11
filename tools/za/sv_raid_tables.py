"""Pokémon Scarlet / Violet's Paldea Tera Raid encounter tables, from the player's own game files, for the Tera Raid
Shiny Cheat (runtime/hle/sv_tera_raid_shiny.c reads the result: cache/sv_raid_tables.txt). Nothing of the game is
shipped: zaprompts --raid-tables makes the file on the player's machine (tools/za/prompt_textures.py).

world/data/raid/raid_enemy_0N/raid_enemy_0N_array.bin (N = stars 1..6; FlatBuffers): per entry, the info table's
field 0 romVer (u8: 0 both games, 1 Scarlet, 2 Violet), field 4 rate (i8), field 9 the boss table: field 0 species
(u16, the game's internal number), field 1 form (u16), field 4 level (u8), field 11 gem type (u8: 1 = Random). The
per-star totals are checked against PKHeX's constants (EncounterTera9.GetRateTotalBaseSL / VL) by the runtime and here.

world/data/encount/setting/raid_difficulty_lottery/raid_difficulty_lottery_array.bin: per story-progress row, the
(stars, rate) slots the star draw (NextInt(100)) is mapped through.

Output: "svraid 1", then one line per entry in file order: "<stars> <romver> <rate> <species> <form> <level> <gem>",
then one line per difficulty slot, in file order: "d <row 1..5> <stars> <rate>".
"""
import struct

PATHS = {s: f'world/data/raid/raid_enemy_{s:02d}/raid_enemy_{s:02d}_array.bin' for s in range(1, 7)}
DIFFICULTY = 'world/data/encount/setting/raid_difficulty_lottery/raid_difficulty_lottery_array.bin'
# (PKHeX Tera9RNG.IsValidStarRand documents the same five rows: 80/20; 30/40/30; 20/20/30/30; 40/35/25; 30/40/30)
TOTALS = {1: (5800, 5800), 2: (5300, 5300), 3: (7400, 7400), 4: (8800, 8700), 5: (9100, 9100), 6: (6500, 6500)}


def fnv1a64(s):  # Trinity's path hash (basis 0xCBF29CE484222645)
    x = 0xCBF29CE484222645
    for c in s.encode():
        x = ((x ^ c) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return x


def parse_enemy(d):
    """raid_enemy_0N_array.bin -> [dict(romver, rate, species, form, level, gem)] in file order"""
    u32 = lambda p: struct.unpack_from('<I', d, p)[0]

    def table(p):
        vt = p - struct.unpack_from('<i', d, p)[0]
        vs = struct.unpack_from('<H', d, vt)[0]
        return [(p + o) if (o := struct.unpack_from('<H', d, vt + 4 + 2 * i)[0]) else None for i in range((vs - 4) // 2)]

    def sc(f, i, fmt):
        return struct.unpack_from(fmt, d, f[i])[0] if i < len(f) and f[i] is not None else 0

    root = table(u32(0))
    vec = root[0] + u32(root[0])
    out = []
    for k in range(u32(vec)):
        e = vec + 4 + 4 * k
        e += u32(e)
        info = table(e)[0]
        info += u32(info)
        f = table(info)
        pf = table(f[9] + u32(f[9])) if len(f) > 9 and f[9] is not None else []
        out.append({'romver': sc(f, 0, '<b'), 'rate': sc(f, 4, '<b'), 'species': sc(pf, 0, '<H'),
                    'form': sc(pf, 1, '<H'), 'level': sc(pf, 4, '<B'), 'gem': sc(pf, 11, '<B')})
    return out


def parse_difficulty(d):
    """raid_difficulty_lottery_array.bin -> [[(stars, rate)] per row] in file order"""
    u32 = lambda p: struct.unpack_from('<I', d, p)[0]

    def table(p):
        vt = p - struct.unpack_from('<i', d, p)[0]
        vs = struct.unpack_from('<H', d, vt)[0]
        return [(p + o) if (o := struct.unpack_from('<H', d, vt + 4 + 2 * i)[0]) else None for i in range((vs - 4) // 2)]

    root = table(u32(0))
    vec = root[0] + u32(root[0])
    rows = []
    for k in range(u32(vec)):
        e = vec + 4 + 4 * k
        e += u32(e)
        row = []
        for fp in table(e):
            if fp is None:
                continue
            sf = table(fp + u32(fp))
            if len(sf) >= 2 and sf[0] is not None and sf[1] is not None:
                row.append((struct.unpack_from('<i', d, sf[0])[0], struct.unpack_from('<i', d, sf[1])[0]))
        rows.append(row)
    return rows


def check(tables, rows):
    """raises ValueError unless every star table's Scarlet / Violet total is PKHeX's and every difficulty row sums to
    100"""
    if len(rows) != 5 or any(sum(r for _, r in row) != 100 for row in rows):
        raise ValueError(f'difficulty rows {rows}')
    for s, (sl, vl) in TOTALS.items():
        t = tables.get(s)
        if not t:
            raise ValueError(f'{s}-star table missing')
        got = (sum(e['rate'] for e in t if e['romver'] in (0, 1)), sum(e['rate'] for e in t if e['romver'] in (0, 2)))
        if got != (sl, vl):
            raise ValueError(f'{s}-star totals {got}, expected {(sl, vl)}')


def text(tables, rows):
    lines = ['svraid 1']
    for s in sorted(tables):
        for e in tables[s]:
            lines.append('%d %d %d %d %d %d %d' % (s, e['romver'], e['rate'], e['species'], e['form'], e['level'], e['gem']))
    for i, row in enumerate(rows):
        for stars, rate in row:
            lines.append('d %d %d %d' % (i + 1, stars, rate))
    return '\n'.join(lines) + '\n'


def from_onepack(m, fb, unpack):
    """the six tables and the difficulty rows out of data.trpfs (m: its bytes, fb: a FlatBuffers reader with
    u32/u64/table/vec, unpack: (comp, size, raw) -> bytes) -> ({stars: entries}, rows)"""
    want = {fnv1a64(p): s for s, p in PATHS.items()}
    want[fnv1a64(DIFFICULTY)] = 'd'
    found = {}
    root = fb.u64(8)
    n, op = fb.vec(fb.table(root + fb.u32(root))[1])
    for i in range(n):
        off = fb.u64(op + 8 * i)
        t = fb.table(off + fb.u32(off))
        nh, hp = fb.vec(t[0])
        nf, fp = fb.vec(t[1])
        for j in range(min(nh, nf)):
            s = want.get(fb.u64(hp + 8 * j))
            if s is None or s in found:
                continue
            e = fp + 4 * j
            ft = fb.table(e + fb.u32(e))
            comp = m[ft[1]] if len(ft) > 1 and ft[1] else 0xFF
            size = fb.u64(ft[3]) if len(ft) > 3 and ft[3] else 0
            dn, dp = fb.vec(ft[4])
            raw = unpack(comp, size, m[dp:dp + dn])
            found[s] = parse_difficulty(raw) if s == 'd' else parse_enemy(raw)
        if len(found) == len(want):
            break
    rows = found.pop('d', [])
    return found, rows
