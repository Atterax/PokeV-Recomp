"""The HD pack maker's outcome (tools/za/hd_pack.py, frozen as zahd), without the game, a GPU or its tools: png_ok /
pack_ok, the final check's test for a usable .png (an empty, cut or foreign file isn't one), and run(), which ends
every run with <out>.status and an exit code for the start screen (runtime/ui/launcher.mm hd_status). The functions
are cut out of hd_pack.py as they are (its top level parses arguments and builds hd_native) and run against stubs:
- a valid .png passes; empty, cut (no IEND), foreign signature, no IHDR first, a 0 size, a missing file don't;
- pack_ok takes a .dds to dds_ok and a .png to png_ok;
- run() removes the last run's status first: a run that ends before writing its own (killed) leaves none, never an
  earlier "0 done";
- Stop -> its code and text; a full disk -> 5; sys.exit with a text (a library's) -> 1 and that text; Ctrl+C -> 1;
  any other error -> 1 with its name; the stages done -> 0 "done"; a non-auto run writes no status."""
import ast
import errno
import os
from pathlib import Path
import re
import struct
import sys
import tempfile
import types
import zlib

ROOT = Path(__file__).resolve().parent.parent
src = (ROOT / 'tools/za/hd_pack.py').read_text(encoding='utf-8')
tree = ast.parse(src)
want = {'Stop', 'png_ok', 'pack_ok', 'status', 'run'}
parts = [ast.get_source_segment(src, n) for n in tree.body
         if isinstance(n, (ast.FunctionDef, ast.ClassDef)) and n.name in want]
assert len(parts) == len(want), f'hd_pack.py: expected {sorted(want)}'
consts = next(ast.get_source_segment(src, n) for n in tree.body if isinstance(n, ast.Assign) and
              any(isinstance(t, ast.Tuple) and any(getattr(e, 'id', '') == 'EXIT_INCOMPLETE' for e in t.elts)
                  for t in n.targets))


def chunk(kind, data):
    return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xFFFFFFFF)


def png(w=2, h=2):
    raw = b''.join(b'\0' + b'\x80\x40\x20\xff' * w for _ in range(h))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b''))


failed = 0


def check(what, ok):
    global failed
    print(('ok   ' if ok else 'FAIL ') + what)
    failed += not ok


with tempfile.TemporaryDirectory() as d:
    d = Path(d)
    ns = {'os': os, 'errno': errno, 'sys': sys, 'print': lambda *a, **k: None,
          'dds_ok': lambda p: p.endswith('good.dds')}
    exec(consts.split('\n')[0], ns)  # (EXIT_INCOMPLETE, EXIT_TOOL, EXIT_DISK, EXIT_PACK)
    ns['STATUS'] = str(d / 'hd.status')
    ns['args'] = types.SimpleNamespace(stages=['auto'])
    exec('\n\n'.join(parts), ns)
    png_ok, pack_ok, run, Stop = ns['png_ok'], ns['pack_ok'], ns['run'], ns['Stop']

    # ---- png_ok / pack_ok
    good = png()
    cases = {'valid.png': good, 'empty.png': b'', 'cut.png': good[:-12], 'cut-mid.png': good[:len(good) // 2],
             'foreign.png': b'GIF89a' + good[6:], 'no-ihdr.png': good[:8] + chunk(b'IDAT', b'x' * 13) + good[33:],
             'zero-size.png': good[:8] + chunk(b'IHDR', struct.pack('>IIBBBBB', 0, 2, 8, 6, 0, 0, 0)) + good[33:]}
    for name, data in cases.items(): (d / name).write_bytes(data)
    check('a valid .png is usable', png_ok(str(d / 'valid.png')))
    for name in cases:
        if name != 'valid.png': check(f'{name} is not usable', not png_ok(str(d / name)))
    check('a missing .png is not usable', not png_ok(str(d / 'missing.png')))
    check('pack_ok: a .png by png_ok', pack_ok(str(d / 'valid.png')) and not pack_ok(str(d / 'empty.png')))
    check('pack_ok: a .dds by dds_ok', pack_ok(str(d / 'good.dds')) and not pack_ok(str(d / 'bad.dds')))

    # ---- run(): the status file and exit code
    status = d / 'hd.status'

    def outcome(stage, stale=True):
        if stale: status.write_text('0 done\n')
        try:
            code = run([stage])
        except BaseException as e:  # (re-raised: the interpreter's own exit / trace)
            code = e
        return code, status.read_text().strip() if status.exists() else None

    seen = {}

    def killed():  # (the stage the process dies in: nothing after it runs - the status as it was then)
        seen['status'] = status.exists()

    code, _ = outcome(killed)
    check('a run removes the last "0 done" before its stages', seen['status'] is False)

    def stop(): raise Stop(4, 'Real-ESRGAN made none of 100 textures')
    code, st = outcome(stop)
    check(f'Stop -> its code and text ({code}, {st!r})', code == 4 and st == '4 Real-ESRGAN made none of 100 textures')

    def full(): raise OSError(errno.ENOSPC, 'No space left on device', 'textures/hd/x.dds')
    code, st = outcome(full)
    check(f'a full disk -> 5 ({code}, {st!r})', code == 5 and st.startswith('5 the disk filled up'))

    def lib_exit(): sys.exit('error: no ooz library')
    code, st = outcome(lib_exit)
    check(f'sys.exit with a text -> 1 and the text ({st!r})', isinstance(code, SystemExit) and
          st == '1 stopped: error: no ooz library')

    def ctrl_c(): raise KeyboardInterrupt
    code, st = outcome(ctrl_c)
    check(f'Ctrl+C -> 1 ({st!r})', isinstance(code, KeyboardInterrupt) and st == '1 stopped (interrupted)')

    def boom(): raise ValueError('bad header')
    code, st = outcome(boom)
    check(f'another error -> 1 with its name ({st!r})', isinstance(code, ValueError) and
          st == '1 stopped by an error: ValueError: bad header')

    code, st = outcome(lambda: None)
    check(f'the stages done -> 0 ({code}, {st!r})', code == 0 and st == '0 done')

    ns['args'].stages = ['extract']
    status.unlink()
    code, st = outcome(lambda: None, stale=False)
    check('a run without auto writes no status', code == 0 and st is None)

# the fixes a pack's textures were made with: hd_pack.py FIXES (what pack.txt lists) and the start screen's
# HD_PACK_FIXES (runtime/ui/launcher.mm: a pack missing one is shown as made by an earlier version) - the same lines,
# or a repaired pack stays "earlier" forever (or an old one shows as ready)
fixes = next([ast.literal_eval(k) for k in n.value.keys] for n in tree.body
             if isinstance(n, ast.Assign) and any(getattr(t, 'id', '') == 'FIXES' for t in n.targets))
mm = (ROOT / 'runtime/ui/launcher.mm').read_text(encoding='utf-8')
ui = re.search(r'HD_PACK_FIXES\[\]\s*=\s*\{([^}]*)\}', mm)
ui = re.findall(r'"([^"]*)"', ui.group(1)) if ui else None
check(f'launcher.mm HD_PACK_FIXES == hd_pack.py FIXES ({ui} / {fixes})', ui == fixes)

# resize: the colour under alpha 0 kept (Pillow resizes RGBA premultiplied: the eyes' layer masks, red under alpha 0,
# came out black); bc1_alpha: a three-colour BC1 block's index 3 transparent. Need Pillow and numpy (the pack maker's
# own): skipped without them - a failure instead with REQUIRE_HD_PACK_PIL=1 (CI: its own venv, so they always run)
try:
    from PIL import Image
    import numpy as np
except ImportError:
    Image = np = None
if Image is None:
    if os.environ.get('REQUIRE_HD_PACK_PIL') == '1':
        check('Pillow and numpy installed (REQUIRE_HD_PACK_PIL=1)', False)
    else:
        print('skip resize / bc1_alpha (no Pillow or numpy)')
else:
    ba = {'np': np}
    exec(next(ast.get_source_segment(src, n) for n in tree.body
              if isinstance(n, ast.FunctionDef) and n.name == 'bc1_alpha'), ba)
    # two blocks side by side: the first three-colour (colour0 0x0000 <= colour1 0xffff) with index 3 at texels 1
    # (row 0) and 6 (row 1, column 2) and index 2 elsewhere, the second four-colour (0xffff > 0x0000) all index 3
    idx3 = (3 << 2) | (3 << 12) | sum(2 << (2 * j) for j in range(16) if j not in (1, 6))
    lin = struct.pack('<HHI', 0x0000, 0xffff, idx3) + struct.pack('<HHI', 0xffff, 0x0000, 0xffffffff)
    a = ba['bc1_alpha'](lin, 2, 1)
    want = np.full((4, 8), 255, np.uint8)
    want[0, 1] = want[1, 2] = 0
    check('bc1_alpha: index 3 of a three-colour block transparent, at its own texel', a.shape == (4, 8) and (a == want).all())
    check('bc1_alpha: a four-colour block opaque (its index 3 is a colour)', (a[:, 4:] == 255).all())
    eq = struct.pack('<HHI', 0x1234, 0x1234, 0xffffffff)  # (colour0 == colour1: three-colour too)
    check('bc1_alpha: colour0 == colour1 is a three-colour block', (ba['bc1_alpha'](eq, 1, 1) == 0).all())

    rs = {'Image': Image}
    exec(next(ast.get_source_segment(src, n) for n in tree.body
              if isinstance(n, ast.FunctionDef) and n.name == 'resize'), rs)
    mask = Image.new('RGBA', (32, 32), (255, 0, 0, 0))
    check('resize keeps the colour under alpha 0', rs['resize'](mask, (64, 64)).getpixel((20, 20)) == (255, 0, 0, 0))
    half = Image.new('RGBA', (32, 32), (200, 100, 50, 255))
    half.paste((10, 220, 30, 3), (0, 0, 16, 32))
    px = rs['resize'](half, (64, 64)).getpixel((8, 30))
    check(f'resize: the colour under a faint alpha not rounded off ({px})', px == (10, 220, 30, 3))

print('PASS: hd_pack outcome tests' if not failed else f'FAILED: {failed}')
sys.exit(1 if failed else 0)
