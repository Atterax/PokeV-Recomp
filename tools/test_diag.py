"""Crash and service diagnostics (runtime/diag.c) against a fake guest (tools/test_diag.c): the svcBreak report, result
codes, guest stack walks, register and thread lines, unhandled service commands and their rate limit - including
every "information not available" case. No game, no kernel, no host backtrace (those differ per platform and are not
compared). Build: any C compiler ($CC; clang, gcc or MSYS2's gcc)."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
cc = shlex.split(os.environ.get('CC', '')) or [shutil.which('clang') and 'clang' or 'cc']
with tempfile.TemporaryDirectory() as d:
    exe = Path(d) / ('diag-test.exe' if sys.platform == 'win32' else 'diag-test')
    subprocess.run(cc + ['-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Iruntime', 'runtime/diag.c',
                         'tools/test_diag.c', '-o', str(exe), '-pthread'], cwd=ROOT, check=True)
    sys.exit(subprocess.run([str(exe)], cwd=ROOT).returncode)
