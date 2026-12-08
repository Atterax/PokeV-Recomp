"""The texture hash that names the HD pack's files (runtime/nvn/tex_hash.h tex_hash_full) against fixed values, and
the pack maker's copy of it (tools/za/hd_native.c, which tools/za/hd_pack.py loads with ctypes) against the runtime's
on the same inputs. A pack takes hours to make: a change to the hash must raise TEX_HASH_PACK_VERSION (the runtime
then refuses packs of the old one, and says so) and these values with it."""
import ctypes
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
cc = shlex.split(os.environ.get('CC', 'clang'))

# (inputs: n bytes of (i * 31 + 7) & 0xff - every length class: empty, the byte tail only, one lane block, a block and
# a tail, many blocks)
LENGTHS = (0, 1, 7, 63, 64, 65, 127, 128, 1000, 4096, 65536, 1048576 + 3)
VERSION = 1
EXPECTED = {
    0: 0x371f57b096844ab8, 1: 0xf726279d2a15ffb6, 7: 0x893efe37f06e8ee5, 63: 0x806303471c56692e,
    64: 0xef0f1a696d1c1900, 65: 0x1a5e8d5265c784da, 127: 0x788ebc740aec65b4, 128: 0x00980ad08e006d83,
    1000: 0xf980f2034d051d45, 4096: 0xd87a824a70a4918d, 65536: 0xd199bec4b1a8cbf6, 1048579: 0x7d462571b8427002,
}

def data(n):
    return bytes((i * 31 + 7) & 0xff for i in range(n))

header = (ROOT / 'runtime/nvn/tex_hash.h').read_text(encoding='utf-8')
version = int(re.search(r'#define TEX_HASH_PACK_VERSION (\d+)', header).group(1))
failed = 0
with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as directory:  # (Windows: the loaded DLL stays)
    d = Path(directory)
    # the runtime's: the header itself
    (d / 'h.c').write_text('#include "tex_hash.h"\n#include <stdio.h>\n#include <stdlib.h>\n'
                           'int main(int c, char **v) { (void)c; uint64_t n = strtoull(v[1], 0, 10);\n'
                           '  uint8_t *p = malloc(n + 1); for (uint64_t i = 0; i < n; i++) p[i] = (uint8_t)(i * 31 + 7);\n'
                           '  printf("%llu\\n", (unsigned long long)tex_hash_full(p, n)); return 0; }\n')
    exe = d / ('h.exe' if os.name == 'nt' else 'h')
    subprocess.run(cc + ['-std=gnu11', '-O1', '-Wall', '-Werror', '-I', str(ROOT / 'runtime/nvn'), str(d / 'h.c'),
                         '-o', str(exe)], check=True)
    # the pack maker's: hd_native.c as hd_pack.py builds it
    lib = d / ('hd_native.dll' if os.name == 'nt' else 'hd_native.so')
    # (static on Windows, as dist.sh and hd_pack.py build it: a Python outside MSYS2 finds no libwinpthread)
    subprocess.run(cc + ['-O2', '-shared', '-fPIC', '-pthread'] + (['-static'] if os.name == 'nt' else []) +
                   [str(ROOT / 'tools/za/hd_native.c'), '-o', str(lib)], check=True)
    nat = ctypes.CDLL(str(lib))
    nat.tex_hash.restype = ctypes.c_uint64
    nat.tex_hash.argtypes = [ctypes.c_char_p, ctypes.c_uint64]
    nat.pack_hash_version.restype = ctypes.c_int
    if nat.pack_hash_version() != version:
        print(f'FAIL hd_native.c says version {nat.pack_hash_version()}, tex_hash.h {version}')
        failed += 1
    got = {}
    for n in LENGTHS:
        rt = int(subprocess.run([str(exe), str(n)], capture_output=True, text=True, check=True).stdout)
        tool = nat.tex_hash(data(n), n)
        got[n] = rt
        if rt != tool:
            print(f'FAIL {n} bytes: runtime {rt:#018x}, pack maker {tool:#018x}')
            failed += 1
    if version != VERSION:
        print(f'FAIL tex_hash.h is at TEX_HASH_PACK_VERSION {version}, these values are version {VERSION}: '
              'update VERSION and EXPECTED')
        failed += 1
    wrong = [n for n in LENGTHS if got[n] != EXPECTED[n]]
    if wrong:
        print('FAIL tex_hash_full changed (raise TEX_HASH_PACK_VERSION in tex_hash.h, then these values):')
        print('EXPECTED = {\n    ' + ', '.join(f'{n}: {got[n]:#018x}' for n in LENGTHS) + ',\n}')
        failed += 1
print(f'{len(LENGTHS)} inputs, hash version {version}: ' + ('FAILED' if failed else 'all passed'))
sys.exit(1 if failed else 0)
