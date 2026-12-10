"""The Vulkan recorder thread's crash trace (issue #131): runtime/rec_trace.c against fake handlers
(tools/test_rec_trace.c: order, wrapping, the running packet, other threads, a controlled fault where fork exists),
and record.c's wiring read from its source - every packet handler in the name table, the run loop tracing each
packet, the trace printed by rt_fatal_trace. Build: any C compiler ($CC; clang, gcc or MSYS2's gcc)."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
fails = 0


def check(cond, msg):
    global fails
    if not cond:
        fails += 1
        print('FAIL', msg)


rec = (ROOT / 'runtime/nvn/vulkan/record.c').read_text()
handlers = set(re.findall(r'static void (\w+_run)\(const void \*\w*\)', rec))
for macro in ('CMD_BOOL', 'CMD_ENUM', 'CMD_FACE_U32'):
    handlers |= {n + '_run' for n in re.findall(r'^' + macro + r'\((\w+)', rec, re.M)}
named = set(re.findall(r'^\s*TN\((\w+)\),', rec, re.M))
check(len(handlers) > 30, f'record.c: only {len(handlers)} handlers found (the patterns above are stale?)')
check(handlers == named, f'record.c trace_names: missing {sorted(handlers - named)}, extra {sorted(named - handlers)}')
loop = re.search(r'rec_trace_enter\(\(uintptr_t\)p->fn, p \+ 1, [^\n]*\n\s*p->fn\(p \+ 1\);\s*rec_trace_leave\(\);', rec)
check(loop, 'record.c run(): each packet between rec_trace_enter and rec_trace_leave')
check(rec.count('p->fn(') == 1, 'record.c: a packet handler called somewhere untraced')
check('rec_trace_thread();' in rec and 'rec_trace_ring(ring, ring ? cap : 0);' in rec, 'record.c: thread / ring not registered')
disp = (ROOT / 'runtime/dispatch.c').read_text()
body = disp[disp.index('void rt_fatal_trace(void) {'):]
check('rec_trace_format(' in body[:body.index('\n}\n')], 'dispatch.c rt_fatal_trace: the recorder trace not printed')

cc = shlex.split(os.environ.get('CC', '')) or [shutil.which('clang') and 'clang' or 'cc']
with tempfile.TemporaryDirectory() as d:
    exe = Path(d) / ('rec-trace-test.exe' if sys.platform == 'win32' else 'rec-trace-test')
    subprocess.run(cc + ['-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Iruntime', 'runtime/rec_trace.c',
                         'tools/test_rec_trace.c', '-o', str(exe), '-pthread'], cwd=ROOT, check=True)
    r = subprocess.run([str(exe)], cwd=ROOT).returncode
    check(r == 0, f'test_rec_trace exited {r}')
if fails:
    sys.exit(1)
print('test_rec_trace.py: ok')
