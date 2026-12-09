"""Far people animation's bookkeeping (runtime/hle/panim.h): native harness; no game files. CC=<compiler> to choose one."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
cc = shlex.split(os.environ.get('CC', 'cc'))
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / 'panim-test'
    base = cc + ['-std=gnu11', '-O1', '-Wall', '-Wextra', 'tools/test_panim.c', '-o', str(exe), '-lm']
    # UBSan where the compiler has it (its runtime may be missing: then without)
    r = subprocess.run(base + ['-fsanitize=undefined', '-fno-sanitize-recover=undefined'], cwd=ROOT, capture_output=True)
    sanitized = r.returncode == 0
    if not sanitized:
        subprocess.run(base, cwd=ROOT, check=True)
    out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
    print(out.strip() + (' [UBSan]' if sanitized else ''))
