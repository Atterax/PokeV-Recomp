"""The late controller read's steering (runtime/nvn/late_read.c) against simulated 30 fps frames (tools/test_late_read.c),
closed loop: a wait the game's frame can't afford makes the presenting thread wait for it. Each case's steady wait,
how many frames came late and by how much."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('late-read-test.exe' if os.name == 'nt' else 'late-read-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-Wall', '-Werror', 'runtime/nvn/late_read.c', 'tools/test_late_read.c', '-lm',
                    '-o', str(exe)], cwd=ROOT, check=True)
    n = int(subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout)
    failed = 0
    for i in range(n):
        r = subprocess.run([str(exe), str(i)], capture_output=True, text=True)
        print(r.stdout, end='')
        failed += r.returncode != 0
    print(f'{n - failed} of {n} late read cases passed')
    sys.exit(1 if failed else 0)
