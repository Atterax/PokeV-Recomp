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

# resize: the colour under alpha 0 kept (Pillow resizes RGBA premultiplied: the eyes' layer masks, red under alpha 0,
# came out black). Needs Pillow (the pack maker's own): skipped without it
try:
    from PIL import Image
except ImportError:
    Image = None
if Image is None:
    print('skip resize (no Pillow)')
else:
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
