"""The "[slow]" line's per-frame thread sampling (runtime/perfmon.c perfmon_slow_threads) against fake threads
(tools/test_perfmon_threads.c): off unless LARECOMP_PC_THREADS=1; on, the busiest threads per frame; while another
thread holds the set's lock, every frame returns at once (skipped, not waited for); a swap closes the old handles after
the lock. No game files, no window."""
import os
from pathlib import Path
import platform
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def sdl3_flags():  # (as tools/test_settings.py)
    arch = 'aarch64' if platform.machine() in ('arm64', 'aarch64') else 'x86_64'
    candidates = [
        ROOT / f'build/linux/{arch}/deps',
        ROOT / 'build/deps-linux',
        ROOT / 'build/deps',
        ROOT / 'build/deps-win',
        Path('/opt/homebrew/opt/sdl3'),
        Path('/usr/local/opt/sdl3'),
    ]
    cflags, ldflags = [], []
    for prefix in candidates:
        if (prefix / 'include/SDL3').is_dir():
            cflags.append(f'-I{prefix / "include"}')
            lib = prefix / 'lib'
            if lib.is_dir() and any(lib.glob('*SDL3*')):
                ldflags.append(f'-L{lib}')
                if os.name != 'nt':
                    ldflags.append(f'-Wl,-rpath,{lib}')
            break
    ldflags.append('-lSDL3')
    if sys.platform == 'darwin':
        ldflags += ['-framework', 'CoreFoundation']
    return cflags, ldflags


with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / ('perfmon-threads-test.exe' if os.name == 'nt' else 'perfmon-threads-test')
    cflags, ldflags = sdl3_flags()
    libs = ['-lpsapi', '-lpdh'] if os.name == 'nt' else ['-lpthread']
    if os.name == 'nt':  # (the Makefile's Windows flags: localtime_r)
        cflags += ['-D_POSIX_THREAD_SAFE_FUNCTIONS', '-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX']
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-DPERFMON_TEST', '-Iruntime'] + cflags +
                   ['runtime/perfmon.c', 'tools/test_perfmon_threads.c', '-o', str(exe), '-lm'] + ldflags + libs,
                   cwd=ROOT, check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    if os.name == 'nt':  # (SDL3.dll next to the deps' lib)
        for f in cflags:
            dll = Path(f[2:]).parent / 'bin'
            if dll.is_dir():
                env['PATH'] = str(dll) + os.pathsep + env.get('PATH', '')
    failed = 0
    for mode, extra in (('off', {}), ('on', {'LARECOMP_PC_THREADS': '1'})):
        r = subprocess.run([str(exe), mode], capture_output=True, text=True, env=dict(env, **extra))
        print(r.stdout + r.stderr, end='')
        failed += r.returncode != 0
    sys.exit(1 if failed else 0)
