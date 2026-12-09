"""The present waiter (runtime/nvn/present_wait.c) against fake swapchains and waits (tools/test_present_wait.c): the
one-slot hand-off, the 100 ms give-up and 2 s pause, retired swapchains never waited on, VK_SUBOPTIMAL_KHR as shown,
races between waits, swapchain changes, watches and hand-offs on real threads, and shutdown."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('present-wait-test.exe' if os.name == 'nt' else 'present-wait-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-Wall', '-Iruntime', 'runtime/nvn/present_wait.c', 'tools/test_present_wait.c',
                    '-pthread', '-o', str(exe)], cwd=ROOT, check=True)
    sys.exit(subprocess.run([str(exe)]).returncode)
