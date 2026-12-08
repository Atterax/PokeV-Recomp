"""LARECOMP_CLOCK's parsing (runtime/services/clock_env.h) against fixed values (tools/test_clock.c): valid dates and
the leap day, impossible dates, out-of-range fields, years before 1970 and outside 2000-2099, wrong formats, and a
DST gap (US Pacific; skipped when the C library has no rules for it)."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('clock-test.exe' if os.name == 'nt' else 'clock-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-Wall', '-Werror', 'tools/test_clock.c', '-o', str(exe)], cwd=ROOT, check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    failed = 0
    # (Windows' C library reads "PST8PDT" with the US rules but not the POSIX ",M3.2.0,M11.1.0" part)
    for tz, args in (('UTC0', []), ('PST8PDT' if os.name == 'nt' else 'PST8PDT,M3.2.0,M11.1.0', ['dst'])):
        r = subprocess.run([str(exe)] + args, capture_output=True, text=True, env=dict(env, TZ=tz))
        print(f'TZ={tz}:')
        print(r.stdout + r.stderr, end='')
        failed += r.returncode != 0
    sys.exit(1 if failed else 0)
