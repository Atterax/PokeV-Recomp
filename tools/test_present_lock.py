"""The 30 fps display lock (runtime/nvn/present_lock.c) against simulated displays (tools/test_present_lock.c): at
60 Hz it locks and the slips go; at 59.94 Hz it runs at the display's 29.97; at any other rate, VRR or immediate it
stays (or ends) off with the plain timer's 30.00 fps and no new short frames; new swapchains and 30 -> 60 -> 30 fps
switches lock again; and, fed by hand, the phase check's two checks in a row (a rephase or an image off the beat
between two early ones: not in a row). Each simulated case over 12 seeds, each with the display's vsyncs at another
phase. -v: the lock's own log lines too (for one seed: the test program's second argument)."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
verbose = '-v' in sys.argv
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('present-lock-test.exe' if os.name == 'nt' else 'present-lock-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-Iruntime', 'runtime/nvn/present_lock.c', 'tools/test_present_lock.c', '-lm',
                    '-o', str(exe)], cwd=ROOT, check=True)
    n = int(subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout)
    failed = 0
    for i in range(n):
        env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
        r = subprocess.run([str(exe), str(i)], capture_output=True, text=True, env=env)
        print(r.stdout, end='')
        if verbose:
            for line in r.stderr.splitlines():
                print('   ', line)
        failed += r.returncode != 0
    print(f'{n - failed} of {n} display lock cases passed')
    sys.exit(1 if failed else 0)
