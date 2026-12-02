"""The vertex cache's table (runtime/nvn/vulkan/exec.c) against stubbed Vulkan, tools/test_vcache.c: lookups past slots
emptied by drops and by expiry (locked and vc_quick, no duplicates), expiry never taking a range the pending submission
draws from and its age in seconds whatever the frame rate, buffers freed only after the submissions that read them, a
dead list that grows instead of waiting for the GPU, and batch eviction under the budget. exec.c's own code is pasted
in (no copy to drift). No GPU, no game files."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
src = (ROOT / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')


def cut(start, end):
    a = src.index(start)
    return src[a:src.index(end, a)]


# the table, its entries, the dead list, vc_drop; then vc_expire, vcache_lookup, vc_quick
code = (cut('#define VC_PAGE 4096ull', '// The page tables (vc_page_gen / vc_page_gpu) exist') +
        cut('// Ranges not drawn for a while go', '// (the "[pc]" log line) the vertex cache since the last call'))
harness = (ROOT / 'tools/test_vcache.c').read_text(encoding='utf-8').replace('// @@exec.c@@', code)

MODES = (  # (mode, its environment: the variables exec.c reads once)
    ('probe', {'LARECOMP_VK_VC_TAB': '64', 'LARECOMP_VK_VC_IDLE_FRAMES': '100'}),
    ('expire', {'LARECOMP_VK_VC_TAB': '256', 'LARECOMP_VK_VC_IDLE_FRAMES': '100'}),
    ('seconds30', {'LARECOMP_VK_VC_TAB': '1024', 'LARECOMP_VK_VC_IDLE': '2'}),
    ('seconds60', {'LARECOMP_VK_VC_TAB': '1024', 'LARECOMP_VK_VC_IDLE': '2'}),
    ('lifetime', {'LARECOMP_VK_VC_TAB': '8192', 'LARECOMP_VK_VC_IDLE': '0'}),
    ('evict', {'LARECOMP_VK_VC_BUDGET_MB': '64', 'LARECOMP_VK_VC_IDLE': '0'}),
)

with tempfile.TemporaryDirectory() as directory:
    c = Path(directory) / 'test_vcache.c'
    c.write_text(harness, encoding='utf-8')
    exe = Path(directory) / ('test_vcache.exe' if os.name == 'nt' else 'test_vcache')
    subprocess.run(shlex.split(os.environ.get('CC', 'clang')) +
                   ['-std=gnu11', '-O1', '-Wno-unused-function', '-Wno-unused-variable', str(c), '-o', str(exe)],
                   check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('LARECOMP_')}
    failed = 0
    for mode, extra in MODES:
        r = subprocess.run([str(exe), mode], capture_output=True, text=True, env=dict(env, **extra))
        print(r.stdout + r.stderr, end='')
        failed += r.returncode != 0
    sys.exit(1 if failed else 0)
