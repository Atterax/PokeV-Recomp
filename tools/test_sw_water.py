"""Shadow workers' water draws (#81): water_cube is written only under SWL (water_surface_cube's one call, in draw_)
and read only after the async runs' jobs are done (water_apply_pending: sw_async_sync first). Static checks on
runtime/nvn/vulkan/exec.c everywhere; on Linux with clang's ThreadSanitizer also tools/test_sw_water.c, a model of the
handover with the same atomics: race-free as written, and a race reported without the wait (so the check can fail)."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
src = (ROOT / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')
src = re.sub(r'//[^\n]*', '', src)  # (comments out: they name these too)
src = re.sub(r'[ \t]+\n', '\n', src)
failed = 0


def check(ok, what):
    global failed
    print(('ok   ' if ok else 'FAIL ') + what)
    failed += not ok


def body(name):
    m = re.search(r'^static \w+ ' + name + r'\([^;{]*\) \{\n(.*?)^\}', src, re.M | re.S)
    return m.group(1) if m else ''


# every function that names water_cube / water_cube_w
funcs = set()
for m in re.finditer(r'^static [\w *]+?(\w+)\([^;{]*\) \{\n(.*?)^\}', src, re.M | re.S):
    if re.search(r'\bwater_cube(_w)?\b', m.group(2)):
        funcs.add(m.group(1))
check(funcs == {'water_surface_cube', 'water_apply_pending'},
      f'water_cube used only in water_surface_cube and water_apply_pending ({", ".join(sorted(funcs)) or "none"})')
calls = [m.start() for m in re.finditer(r'\bwater_surface_cube\(pr\);', src)]
check(len(calls) == 1, f'water_surface_cube called from one place ({len(calls)})')
if calls:
    before = src[:calls[0]].rsplit('\n', 3)
    after = src[calls[0]:].split('\n', 2)
    check(before[-2].strip() == 'SWL();' and after[1].strip() == 'SWU();', 'that call is between SWL() and SWU()')
apply = body('water_apply_pending')
sync = apply.find('if (sw_ainflight) sw_async_sync();')
first_read = re.search(r'\bwater_cube\b', apply)
check(sync >= 0 and first_read is not None and sync < first_read.start(),
      'water_apply_pending waits for the async runs (sw_async_sync) before it reads water_cube')
check(re.search(r'atomic_fetch_sub_explicit\(&sw_aj_out, 1, memory_order_release\)', body('sw_async_job')) is not None,
      'sw_async_job ends each job with a release on sw_aj_out')
check(re.search(r'atomic_load_explicit\(&sw_aj_out, memory_order_acquire\)', body('sw_async_sync')) is not None,
      'sw_async_sync waits for sw_aj_out with acquire loads')

if sys.platform.startswith('linux'):
    cc = shlex.split(os.environ.get('CC', 'clang'))
    with tempfile.TemporaryDirectory() as d:
        for variant, flags, want_race in (('as in exec.c', [], False), ('without the wait', ['-DNO_SYNC'], True)):
            exe = Path(d) / 'sw-water'
            b = subprocess.run(cc + ['-std=gnu11', '-O1', '-g', '-fsanitize=thread', *flags, 'tools/test_sw_water.c',
                                     '-lpthread', '-o', str(exe)], cwd=ROOT, capture_output=True, text=True)
            if b.returncode:
                print('skip ThreadSanitizer: this compiler can\'t build with it\n' + b.stderr[-400:])
                break
            r = subprocess.run([str(exe)], capture_output=True, text=True,
                               env=dict(os.environ, TSAN_OPTIONS='halt_on_error=0 exitcode=66'))
            race = 'WARNING: ThreadSanitizer: data race' in r.stderr
            check(race == want_race, f'ThreadSanitizer, the handover {variant}: '
                  f'{"a data race" if race else "no data race"} ({r.stdout.strip()})')
else:
    print('skip ThreadSanitizer model: Linux only')
print(f'{"all" if not failed else failed} {"checks passed" if not failed else "checks failed"}')
sys.exit(1 if failed else 0)
