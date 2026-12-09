"""nn::util::SNPrintf on the host (runtime/hle/fmt.c) against the host's vsnprintf, tools/test_fmt.c: the returned count and
every byte of the buffer (plus 8 past its end) for widths, precisions, stars, stack spills and truncation; a starred
width of -1 and a literal precision after a starred width (the cases the first version got wrong); INT_MIN, a 70000
wide %s and infinity / NaN left to the game's own function; and the override registered once however many boots.
Exactly 73 cases, no differences and 13 left to the game's own (all three numbers are pinned: a case dropped, or a
conversion that stopped falling back, is a failure too). fmt.c is compiled from a copy whose only change is its runtime
include, a stub taken from tools/test_fmt.sh (no copy to drift). This checks the formatting, not the AArch64 variadic
ABI. No game files.
usage: tools/test_fmt.py [path of the fmt.c to test: the tree's own by default]"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
CASES, DIFFS, FALLBACKS = 73, 0, 13

fmt_c = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / 'runtime/hle/fmt.c'
stub = re.search(r"<<'H'\n(.*?)\nH\n", (ROOT / 'tools/test_fmt.sh').read_text(encoding='utf-8'), re.S)
if not stub:
    sys.exit('test_fmt.sh: the rt.h stub (<<\'H\' ... H) was not found')
source = fmt_c.read_text(encoding='utf-8')
if '#include "../rt.h"' not in source:
    sys.exit(f'{fmt_c}: no #include "../rt.h" to replace by the stub')

with tempfile.TemporaryDirectory() as directory:
    d = Path(directory)
    (d / 'rt_stub.h').write_text(stub.group(1) + '\n', encoding='utf-8')
    (d / 'fmt_copy.c').write_text(source.replace('#include "../rt.h"', '#include "rt_stub.h"'), encoding='utf-8')
    harness = (ROOT / 'tools/test_fmt.c').read_text(encoding='utf-8')
    hook = 'static void both(size_t n, const char *f, const char *sig, ...) {'
    if hook not in harness:
        sys.exit('test_fmt.c: both() not found (the trace line goes into it)')
    # (a line on stderr, unbuffered, before each case: a crash then says which case it was)
    (d / 'test_fmt.c').write_text(harness.replace(hook, hook + ' fprintf(stderr, "case %d: %s\\n", total + 1, f);'),
                                  encoding='utf-8')
    exe = d / ('test_fmt.exe' if os.name == 'nt' else 'test_fmt')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) + ['-std=gnu11', '-O1', '-w', f'-I{d}', '-o', str(exe),
                   str(d / 'test_fmt.c')], check=True, cwd=d)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}  # (fmt.c reads LARECOMP_FMT*)
    run = subprocess.run([str(exe)], capture_output=True, text=True, errors='replace', env=env)

out = run.stdout + run.stderr
m = re.search(r'^fmt: (\d+) cases, (\d+) differences, (\d+) fallbacks$', out, re.M)
if not m:
    sys.exit(f'test_fmt: no result line (exit status {run.returncode}, {len(out)} bytes of output)\n' + out[-3000:])
cases, diffs, fallbacks = map(int, m.groups())
problems = []
if run.returncode != 0:
    problems.append(f'exit status {run.returncode}')
if cases != CASES:
    problems.append(f'{cases} cases (expected {CASES})')
if diffs != DIFFS:
    problems.append(f'{diffs} differences (expected {DIFFS})')
if fallbacks != FALLBACKS:
    problems.append(f'{fallbacks} left to the game\'s own (expected {FALLBACKS})')
if problems:
    sys.exit('FAIL: ' + '; '.join(problems) + '\n' + '\n'.join(l for l in out.splitlines() if not l.startswith('case ')))
print(f'{cases} cases against the host\'s vsnprintf: {diffs} differences, {fallbacks} left to the game\'s own, '
      'override registered once: all checks passed')
