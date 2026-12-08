"""Game-files delete guard (runtime/paths.c): links and folders outside the data root are never deleted through.
Builds tools/test_delete_guard.c with the real paths.c and this platform's plat_remove_tree; scratch folders only."""
import os
from pathlib import Path
import platform
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
plat = 'windows' if os.name == 'nt' else 'macos' if sys.platform == 'darwin' else 'linux'
flags = []
deps = os.environ.get('DEPS')  # (a prefix with SDL3, as for make DEPS=)
if deps:
    flags = [f'-I{deps}/include', f'-L{deps}/lib'] + ([f'-Wl,-rpath,{deps}/lib'] if os.name != 'nt' else []) + ['-lSDL3']
elif shutil.which('pkg-config') and subprocess.run(['pkg-config', '--exists', 'sdl3']).returncode == 0:
    flags = shlex.split(subprocess.run(['pkg-config', '--cflags', '--libs', 'sdl3'], capture_output=True, text=True,
                                       check=True).stdout)
else:
    arch = 'aarch64' if platform.machine() in ('arm64', 'aarch64') else 'x86_64'
    for prefix in (ROOT / f'build/linux/{arch}/deps', ROOT / 'build/deps-linux', ROOT / 'build/deps',
                   ROOT / 'build/deps-win', Path('/opt/homebrew/opt/sdl3'), Path('/usr/local/opt/sdl3')):
        if (prefix / 'include/SDL3').is_dir():
            flags = [f'-I{prefix}/include', f'-L{prefix}/lib'] + ([f'-Wl,-rpath,{prefix}/lib'] if os.name != 'nt' else []) + ['-lSDL3']
            break
    if not flags and sys.platform == 'darwin':
        brew = subprocess.run(['brew', '--prefix'], capture_output=True, text=True).stdout.strip() or '/opt/homebrew'
        flags = [f'-I{brew}/include', f'-L{brew}/lib', '-lSDL3']
    elif not flags:
        flags = ['-lSDL3']
extra = {'macos': ['-framework', 'CoreFoundation'], 'linux': ['-pthread', '-ldl'],
         'windows': ['-pthread', '-mconsole', '-D_FILE_OFFSET_BITS=64', '-D_POSIX_THREAD_SAFE_FUNCTIONS', '-D_CRT_RAND_S',
                     '-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX', '-lwinmm', '-lgdi32', '-lole32', '-lshell32', '-lcomdlg32', '-luuid', '-ladvapi32']}[plat]
with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    exe = directory / ('delete-guard-test.exe' if os.name == 'nt' else 'delete-guard-test')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-Iruntime', 'runtime/paths.c', 'runtime/diag.c', f'runtime/platform/{plat}.c',
                    'tools/test_delete_guard.c', '-o', str(exe)] + flags + extra, cwd=ROOT, check=True)
    scratch = directory / 'scratch'
    scratch.mkdir()
    run = subprocess.run([str(exe), str(scratch)], capture_output=True, text=True)
    print(run.stderr + run.stdout, end='')
    assert run.returncode == 0 and 'all checks passed' in run.stdout, f'{plat}: delete guard test failed'
    print(f'{plat}: links and folders outside the data root are never deleted through')
