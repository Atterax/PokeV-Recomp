"""The water's sky fill (PR #136): runtime/nvn/vulkan/exec.c water_apply_pending, water_skyfill, and the GLSL of
water_ssr.frag, water_ssr2.frag and water_skyfill.frag (runtime/nvn/vulkan/shaders.c builtin_src).

1. post_pc_big (the water pass's 32 push-constant floats, an array on water_apply_pending's stack) must be NULL again on
   every way out of that function: post_pass_ex pushes whatever it points to into every later post pass (SMAA, GTAO,
   FSR ...), so a return that left it set - water_skyfill finding no image to make - had them read a dead stack frame.
   A static check on exec.c (everywhere), and the same check on a copy with the fix taken out, so it can fail.
2. The three shaders compile, with shaderc as the runtime does (shaders.c vk_glsl_to_spirv: fragment, Vulkan 1.3 and
   1.2, entry point "main", no optimization - LARECOMP_VK_OPT=1: performance, tried too): CI compiles the C only, and
   a GLSL error is FATAL at the first water frame ("built-in shader ... failed to compile"). The text compiled is the
   real builtin_src function, cut out of shaders.c. Then, from the SPIR-V: spirv-val when it is installed, the
   SPIR-V version the target should give, that every binding is set 0 and a combined image sampler within the 7 bindings
   of exec.c's post_set_layout (the water's inputs 0-6; water_skyfill's 0-2) and the push constants within its 128 bytes.

shaderc: build/linux/x86_64/deps (tools/za/build-linux.sh), build/deps-win, SHADERC_PREFIX=<prefix>, or the system's
(pkg-config); without it step 2 is skipped and says so (REQUIRE_SHADERC=1: a failure instead). The shaders are not run
on a GPU: how the sea looks needs the game.
usage: python3 tools/test_water_sky.py"""
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
failed = 0


def check(ok, what):
    global failed
    print(('ok   ' if ok else 'FAIL ') + what)
    failed += not ok


# ---- 1. post_pc_big on every way out of water_apply_pending
exec_src = (ROOT / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')


def function_body(text, name):
    text = re.sub(r'//[^\n]*', '', text)  # (comments out: they name these too)
    m = re.search(r'^static \w+ ' + name + r'\([^;{]*\) \{\n(.*?)^\}', text, re.M | re.S)
    return m.group(1) if m else None


def pc_leaks(body):
    """The ways out of body (each return, and its end) that come after post_pc_big = <the array> with the last
    assignment to it before them not NULL."""
    first = re.search(r'\bpost_pc_big = pc;', body)
    if not first:
        return ['no `post_pc_big = pc;` found']
    leaks = []
    exits = [(m.start(), 'return at line %d' % (body[:m.start()].count('\n') + 1)) for m in re.finditer(r'\breturn\b', body)]
    exits.append((len(body), 'the end of the function'))
    for at, what in exits:
        if at < first.end():
            continue
        last = list(re.finditer(r'\bpost_pc_big = (\w+)', body[first.start():at]))[-1].group(1)
        if last != 'NULL':
            leaks.append(f'{what} (post_pc_big = {last} before it)')
    return leaks


apply_body = function_body(exec_src, 'water_apply_pending')
check(apply_body is not None, 'water_apply_pending found in exec.c')
if apply_body:
    check(not pc_leaks(apply_body), 'post_pc_big is NULL again on every way out of water_apply_pending'
          + ''.join('\n       leaks: ' + l for l in pc_leaks(apply_body)))
    # (the check can fail: the fix taken out)
    broken = re.sub(r'\n[^\n]*post_pc_big = NULL;[^\n]*\n(\s*return;)', r'\n\1', apply_body, count=1)
    check(broken != apply_body and pc_leaks(broken),
          'the same check finds the leak with the early return\'s `post_pc_big = NULL;` taken out')
    check(re.search(r'\bpost_pc_big = NULL, post_mips_last = false;', apply_body) is not None,
          'the water pass itself still resets post_pc_big and post_mips_last after it')

# ---- 2. the shaders
src = (ROOT / 'runtime/nvn/vulkan/shaders.c').read_text(encoding='utf-8')
m = re.search(r'^static const char \*builtin_src\(const char \*name, int \*stage\) \{\n.*?^\}\n', src, re.M | re.S)
check(m is not None, 'builtin_src found in shaders.c')
seg = re.search(r'if \(!post_layout\) \{\n(.*?)vkCreateDescriptorSetLayout', exec_src, re.S)
layout = re.search(r'VkDescriptorSetLayoutBinding b\[(\d+)\];.*?i < (\d+);.*?\.bindingCount = (\d+)', seg.group(1), re.S) if seg else None
check(layout is not None and layout.group(1) == layout.group(2) == layout.group(3) == '7',
      'exec.c post_set_layout: 7 bindings (the water\'s inputs 0-6)')

SHADERS = ('water_ssr.frag', 'water_ssr2.frag', 'water_skyfill.frag')
WANT_BINDINGS = {'water_ssr.frag': {0, 1, 2, 3, 4, 5, 6}, 'water_ssr2.frag': {0, 1, 2, 3, 4, 5, 6},
                 'water_skyfill.frag': {1, 2}}  # (at least these: what the shader reads; the others it may leave out)
MAX_BINDING = {'water_ssr.frag': 6, 'water_ssr2.frag': 6, 'water_skyfill.frag': 2}


def find_shaderc():
    """(compiler flags, linker flags, directories to put on PATH so the shared library is found), or None."""
    cands = []
    if os.environ.get('SHADERC_PREFIX'):
        cands.append(Path(os.environ['SHADERC_PREFIX']))
    cands += [ROOT / 'build/linux/x86_64/deps', ROOT / 'build/deps-win']
    for p in cands:
        if (p / 'include/shaderc/shaderc.h').exists() and any(f.name.startswith(('libshaderc_shared', 'shaderc_shared'))
                                                              for d in ('lib', 'bin') for f in (p / d).glob('*')):
            lf = [f'-L{p / "lib"}', '-lshaderc_shared']
            if sys.platform != 'win32':
                lf.insert(1, f'-Wl,-rpath,{p / "lib"}')
            return [f'-I{p / "include"}'], lf, [str(p / 'lib'), str(p / 'bin')]
    if shutil.which('pkg-config') and subprocess.run(['pkg-config', '--exists', 'shaderc'], capture_output=True).returncode == 0:
        cf = subprocess.run(['pkg-config', '--cflags', 'shaderc'], capture_output=True, text=True).stdout.split()
        lf = subprocess.run(['pkg-config', '--libs', 'shaderc'], capture_output=True, text=True).stdout.split()
        libdir = subprocess.run(['pkg-config', '--variable=libdir', 'shaderc'], capture_output=True, text=True).stdout.strip()
        return cf, lf, [libdir] if libdir else []
    return None


HARNESS = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <shaderc/shaderc.h>
#include "maxwell/shader.h"
#include "screen_filter.h"
const char smaa_hlsl_src[] = "";  /* (the SMAA shaders aren't compiled here) */
#include "builtin_src.inc"

int main(int argc, char **argv) {
    const char *dir = argv[1];
    int bad = 0;
    shaderc_compiler_t comp = shaderc_compiler_initialize();
    if (!comp) { printf("FAIL shaderc_compiler_initialize\n"); return 1; }
    for (int a = 2; a < argc; a++) {
        int stage = -1;
        const char *src = builtin_src(argv[a], &stage);
        if (!src || stage != STAGE_FRAGMENT) { printf("FAIL %s: %s\n", argv[a], src ? "not a fragment shader" : "no such built-in shader"); bad++; continue; }
        /* (as vk_glsl_to_spirv: Vulkan 1.3, else 1.2; optimization none, or LARECOMP_VK_OPT's performance) */
        const shaderc_env_version envs[3] = {shaderc_env_version_vulkan_1_3, shaderc_env_version_vulkan_1_2, shaderc_env_version_vulkan_1_3};
        const shaderc_optimization_level opts[3] = {shaderc_optimization_level_zero, shaderc_optimization_level_zero,
                                                    shaderc_optimization_level_performance};
        const char *tag[3] = {"vk13", "vk12", "vk13opt"};
        for (int e = 0; e < 3; e++) {
            shaderc_compile_options_t o = shaderc_compile_options_initialize();
            shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan, envs[e]);
            shaderc_compile_options_set_optimization_level(o, opts[e]);
            shaderc_compilation_result_t r = shaderc_compile_into_spv(comp, src, strlen(src), shaderc_fragment_shader, argv[a], "main", o);
            shaderc_compile_options_release(o);
            if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success) {
                printf("FAIL %s (%s): GLSL compile:\n%s\n", argv[a], tag[e], shaderc_result_get_error_message(r));
                bad++;
            } else {
                char path[1024];
                snprintf(path, sizeof path, "%s/%s.%s.spv", dir, argv[a], tag[e]);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(shaderc_result_get_bytes(r), 1, shaderc_result_get_length(r), f); fclose(f); }
                else { printf("FAIL %s: can't write %s\n", argv[a], path); bad++; }
                char gl[1024];
                snprintf(gl, sizeof gl, "%s/%s.glsl", dir, argv[a]);
                f = fopen(gl, "w");
                if (f) { fputs(src, f); fclose(f); }
            }
            shaderc_result_release(r);
        }
    }
    shaderc_compiler_release(comp);
    return bad ? 1 : 0;
}
'''


def spirv_info(path):
    """(version word, {binding: (set, 'sampler'|other)}, push-constant bytes) from a SPIR-V binary."""
    w = struct.unpack('<%dI' % (path.stat().st_size // 4), path.read_bytes())
    assert w[0] == 0x07230203, 'not SPIR-V'
    decor, types, ptrs, vars_, offs = {}, {}, {}, {}, {}
    i = 5
    while i < len(w):
        wc, op = w[i] >> 16, w[i] & 0xFFFF
        a = w[i:i + wc]
        if op == 71 and len(a) >= 4:      # OpDecorate id decoration value
            decor.setdefault(a[1], {})[a[2]] = a[3]
        elif op == 72 and len(a) >= 5 and a[3] == 35:   # OpMemberDecorate struct member Offset value
            offs.setdefault(a[1], []).append(a[4])
        elif op == 27:                    # OpTypeSampledImage
            types[a[1]] = 'sampler'
        elif op == 30:                    # OpTypeStruct
            types[a[1]] = 'struct'
        elif op == 32:                    # OpTypePointer id storage type
            ptrs[a[1]] = (a[2], a[3])
        elif op == 59:                    # OpVariable type id storage
            vars_[a[2]] = (a[1], a[3])
        i += wc
    bindings, pc_bytes = {}, 0
    for vid, (ty, sc) in vars_.items():
        storage, target = ptrs.get(ty, (None, None))
        if sc == 0 and 33 in decor.get(vid, {}):   # UniformConstant with a Binding
            bindings[decor[vid][33]] = (decor[vid].get(34, 0), types.get(target, '?'))
        elif sc == 9 and target in offs:           # PushConstant
            pc_bytes = max(pc_bytes, max(offs[target]) + 16)  # (vec4 members: the last offset + 16)
    return w[1], bindings, pc_bytes


cc = shlex.split(os.environ.get('CC') or next((c for c in ('clang', 'gcc', 'cc') if shutil.which(c)), 'cc'))
sc = find_shaderc() if m else None
if not m:
    pass
elif not sc:
    msg = 'shaderc not found (build/linux/x86_64/deps, SHADERC_PREFIX or pkg-config)'
    if os.environ.get('REQUIRE_SHADERC') == '1':
        check(False, msg + ', and REQUIRE_SHADERC=1')
    else:
        print('skip GLSL compile: ' + msg)
else:
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        (d / 'builtin_src.inc').write_text(m.group(0), encoding='utf-8')
        (d / 'harness.c').write_text(HARNESS, encoding='utf-8')
        exe = d / ('harness.exe' if sys.platform == 'win32' else 'harness')
        b = subprocess.run(cc + ['-std=gnu11', '-O0', f'-I{d}', f'-I{ROOT / "runtime/nvn"}', f'-I{ROOT / "runtime"}', *sc[0],
                                 str(d / 'harness.c'), *sc[1], '-o', str(exe)], capture_output=True, text=True)
        check(b.returncode == 0, 'the shader harness builds' + ('' if b.returncode == 0 else '\n' + b.stderr[-1500:]))
        if b.returncode == 0:
            out = d / 'out'
            out.mkdir()
            r = subprocess.run([str(exe), str(out), *SHADERS], capture_output=True, text=True,
                               env=dict(os.environ, PATH=os.pathsep.join([*sc[2], os.environ.get('PATH', '')])))
            lines = (r.stdout + r.stderr).strip()
            for name in SHADERS:
                for tag in ('vk13', 'vk12', 'vk13opt'):
                    spv = out / f'{name}.{tag}.spv'
                    check(spv.exists(), f'{name} compiles with shaderc ({tag})')
            if r.returncode != 0:
                print(lines)
            val = shutil.which('spirv-val')
            for name in SHADERS:
                for tag, env, ver in (('vk13', 'vulkan1.3', 0x10600), ('vk12', 'vulkan1.2', 0x10500)):
                    spv = out / f'{name}.{tag}.spv'
                    if not spv.exists():
                        continue
                    version, bindings, pc_bytes = spirv_info(spv)
                    check(version == ver, f'{name} ({tag}): SPIR-V version {version >> 16}.{(version >> 8) & 255}')
                    if tag == 'vk13':
                        want = WANT_BINDINGS[name]
                        check(want <= set(bindings) and max(bindings) <= MAX_BINDING[name],
                              f'{name}: bindings {sorted(bindings)} (needs {sorted(want)}, none past {MAX_BINDING[name]})')
                        check(all(s == 0 and t == 'sampler' for s, t in bindings.values()),
                              f'{name}: all in set 0, combined image samplers (post_set_layout)')
                        check(0 < pc_bytes <= 128, f'{name}: push constants {pc_bytes} bytes (post_layout: 128)')
                    if val:
                        v = subprocess.run([val, f'--target-env', env, str(spv)], capture_output=True, text=True)
                        check(v.returncode == 0, f'{name} ({tag}): spirv-val --target-env {env}'
                              + ('' if v.returncode == 0 else '\n' + v.stderr[-800:]))
            if not val:
                print('skip spirv-val: not installed')
print(f'{"all" if not failed else failed} {"checks passed" if not failed else "checks failed"}')
sys.exit(1 if failed else 0)
