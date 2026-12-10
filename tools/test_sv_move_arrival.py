#!/usr/bin/env python3
"""runtime/hle/sv_move_arrival.c (issue #108) on fake Lua structures, with the host's gcc: a scripted walk that passes
its target arrives (its remaining distance is made 0) once, a walk that arrives on its own is left alone, and so are
other functions, other protos, other pcs and passes far from the target."""
import ctypes, os, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', 'runtime', 'hle', 'sv_move_arrival.c')

HARNESS = r'''
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
void rt_sv_move_arrival(uint64_t L, uint64_t f, uint64_t ci, uint64_t n);
static uint8_t Ls[2][0x40], ci_c[0x40], ci_lua[0x40], cl[0x40], proto[0x50], stack[0x40];
static uint32_t code[400];
// set up: L->top just above one float result; the C call's CallInfo -> its previous, a Lua frame at pc
static void setup(int which, uint32_t ld, uint32_t sizecode, int pc, double rem) {
    uint64_t v;
    memset(stack, 0, sizeof stack);
    memcpy(stack, &rem, 8); stack[8] = 0x13;
    v = (uint64_t)(uintptr_t)(stack + 16); memcpy(Ls[which] + 0x10, &v, 8);
    v = (uint64_t)(uintptr_t)ci_lua; memcpy(ci_c + 0x10, &v, 8);
    uint16_t cs = 0; memcpy(ci_lua + 0x3e, &cs, 2);
    v = (uint64_t)(uintptr_t)stack; memcpy(ci_lua, &v, 8);           // ci->func: a TValue whose value is the closure
    v = (uint64_t)(uintptr_t)cl; memcpy(stack + 32, &v, 8);
    v = (uint64_t)(uintptr_t)(stack + 32); memcpy(ci_lua, &v, 8);
    v = (uint64_t)(uintptr_t)proto; memcpy(cl + 0x18, &v, 8);
    memcpy(proto + 0x2c, &ld, 4); memcpy(proto + 0x18, &sizecode, 4);
    v = (uint64_t)(uintptr_t)code; memcpy(proto + 0x40, &v, 8);
    v = (uint64_t)(uintptr_t)(code + pc + 1); memcpy(ci_lua + 0x20, &v, 8);
}
double step(int which, uint64_t f, uint32_t ld, uint32_t sizecode, int pc, double rem) {
    setup(which, ld, sizecode, pc, rem);
    rt_sv_move_arrival((uint64_t)(uintptr_t)Ls[which], f, (uint64_t)(uintptr_t)ci_c, 1);
    double out; memcpy(&out, stack, 8); return out;
}
void rt_log(const char *fmt, ...) { (void)fmt; }
'''

RT_H = '#pragma once\n#include <stdint.h>\nvoid rt_log(const char *fmt, ...);\n#define LOG(...) rt_log(__VA_ARGS__)\n'

F, LD, SC = 0x7000b41690, 183577, 307


def build(tmp):
    os.makedirs(os.path.join(tmp, 'hle'))
    shutil.copy(SRC, os.path.join(tmp, 'hle', 'sv_move_arrival.c'))
    open(os.path.join(tmp, 'rt.h'), 'w').write(RT_H)
    open(os.path.join(tmp, 'harness.c'), 'w').write(HARNESS)
    so = os.path.join(tmp, 'm.so')
    subprocess.check_call(['gcc', '-shared', '-fPIC', '-O1', '-Wall', '-Wextra', '-Werror', '-o', so,
                           os.path.join(tmp, 'hle', 'sv_move_arrival.c'), os.path.join(tmp, 'harness.c'), '-lpthread'])
    lib = ctypes.CDLL(so)
    lib.step.restype = ctypes.c_double
    lib.step.argtypes = [ctypes.c_int, ctypes.c_uint64, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_int, ctypes.c_double]
    return lib


def main():
    os.environ.pop('LARECOMP_SV_MOVE_ARRIVAL', None)
    with tempfile.TemporaryDirectory() as tmp:
        lib = build(tmp)
        s = lambda rem, which=0, f=F, ld=LD, sc=SC, pc=175: lib.step(which, f, ld, sc, pc, rem)
        # issue #108's rival (rot-7): 0.0978, 0.0689, 0.0450, 0.0362 (closest), 0.0515 -> arrival on the rise
        for r in (9.05, 4.0, 0.0978, 0.0689, 0.0450, 0.0362):
            assert s(r) == r, r
        assert s(0.0515) == 0.0, 'passed the target: arrival'
        assert s(0.0778) == 0.0778, 'the walk ends there: a later call starts afresh'
        # a walk arriving on its own: remaining only shrinks
        for r in (2.0, 1.0, 0.4, 0.1, 0.03):
            assert s(r, which=1) == r
        # far passes, other functions / protos / pcs: untouched
        for r in (3.0, 2.0, 2.5):
            assert s(r, which=1) == r
        for r in (0.3, 0.2, 0.25):
            assert s(r, which=1, f=0x7000b41000) == r
            assert s(r, which=1, ld=183578) == r
            assert s(r, which=1, sc=306) == r
            assert s(r, which=1, pc=176) == r
        # the action's other mode: its remaining is the call at pc 34
        for r in (0.3, 0.2):
            assert s(r, which=1, pc=34) == r
        assert s(0.25, which=1, pc=34) == 0.0
    print('all ok')


if __name__ == '__main__':
    sys.exit(main())
