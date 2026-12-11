#!/usr/bin/env python3
"""Shiny Rate patch sites (tools/sv_patches.py): each one asserts the original instruction word, and their C, compiled
against runtime/cpu.h with runtime/hle/sv_shiny_rate.c, does what the generator expects (the setter's store still
lands, the entry check, the loop bound). Guest addresses are host pointers here (cpu.h's LD/ST read them as is).

Needs a decompressed Scarlet/Violet 4.0.0 main (SV_MAIN_IMG=<file>, the NSO's segments at their memory offsets);
without it the instruction-word half is skipped. CC defaults to cc. Run from the repo root:
    SV_MAIN_IMG=/path/main.img python3 tools/test_sv_shiny_rate_patches.py
"""
import os
import shutil, struct, subprocess, sys, tempfile, types

sys.path.insert(0, os.path.join(os.path.dirname(__file__)))
import sv_patches  # noqa: E402

SITES = {0x7001c38164: 0x38286920, 0x7000def2b8: 0xd103c3ff, 0x7000def480: 0x3940ffe8, 0x7000defcf4: 0x3940ffe8}
BASE = 0x7000000000


def main():
    table = sv_patches.sv_patches('421c5411b487eb4d')
    assert all(a in table for a in SITES), 'a Shiny Rate site is missing from sv_patches'
    assert sv_patches.sv_patches('0000000000000000') == {}
    # wild only: no seeded-generation site (0x7000defd04: raids, raid partners, event / static seeded encounters)
    for bid in ('421c5411b487eb4d', '709bfd6611529864'):
        assert 0x7000defd04 not in sv_patches.sv_patches(bid), 'a seeded (raid) site is patched'

    path = os.environ.get('SV_MAIN_IMG')
    if path:
        image = open(path, 'rb').read()
        for a, w in SITES.items():
            assert struct.unpack_from('<I', image, a - BASE)[0] == w, hex(a)
        gen = types.SimpleNamespace(base=BASE, nso=types.SimpleNamespace(image=image))
        print('instruction words: checked against', path)
    else:
        image = bytearray(0x2000000)  # (only the 4 sites are read)
        for a, w in SITES.items():
            struct.pack_into('<I', image, a - BASE, w)
        gen = types.SimpleNamespace(base=BASE, nso=types.SimpleNamespace(image=bytes(image)))
        print('instruction words: SKIPPED (no SV_MAIN_IMG), using the expected words')

    # a wrong word must be refused
    bad = bytearray(gen.nso.image)
    struct.pack_into('<I', bad, 0x7000def480 - BASE, 0xd503201f)
    try:
        table[0x7000def480](types.SimpleNamespace(base=BASE, nso=types.SimpleNamespace(image=bytes(bad))), 0x7000def480)
        raise SystemExit('a changed instruction was accepted')
    except AssertionError:
        pass

    snip = {a: table[a](gen, a) for a in SITES}
    c_src = r'''
#include "cpu.h"
#include "settings.h"
#include <assert.h>
#include <stdio.h>
Settings g_settings;
volatile int g_fnprof;
void fnprof_hit(uint64_t a, uint64_t lr, uint64_t x0) { (void)a; (void)lr; (void)x0; }
#include "hle/sv_shiny_rate.c"
static void setter_store(Cpu *c) { %s }
static void gen_entry(Cpu *c) { %s }
static void reload_unseeded(Cpu *c) { %s }
static void reload_seeded(Cpu *c) { %s }
int main(void) {
    static Cpu cpu; Cpu *c = &cpu;
    static uint8_t block[0x60], other[0x60], stack[0x100];
    for (int rate = 1; rate <= 16; rate *= 4) {
        g_settings.sv_higher_shiny_rate = rate > 1;  // (the option on; rate 1 = off)
        g_settings.sv_shiny_rate = rate;
        memset(block, 0, sizeof block);
        *(uint64_t *)(block + 0x18) = 0x3ffffffffull;
        // the setter: strb w0, [x9, x8] with x8 = 0x37
        c->x[9] = (uint64_t)(uintptr_t)block; c->x[8] = 0x37; c->x[0] = 3;
        setter_store(c);
        assert(block[0x37] == 3);
        // the generator: entry with x1 = block; copy to sp+8 like 0x7000def37c; the loops' reload
        c->x[1] = (uint64_t)(uintptr_t)block; c->sp = (uint64_t)(uintptr_t)(stack + 0xf0);
        gen_entry(c);
        assert(c->sp == (uint64_t)(uintptr_t)stack);
        memcpy(stack + 8, block, 0x60);
        reload_unseeded(c); assert(c->x[8] == 3u * rate);
        reload_seeded(c); assert(c->x[8] == 3u * rate);
        // the next generator call, another block, no setter: the game's count
        memcpy(other, block, 0x60);
        c->x[1] = (uint64_t)(uintptr_t)other; c->sp = (uint64_t)(uintptr_t)(stack + 0xf0);
        gen_entry(c); memcpy(stack + 8, other, 0x60);
        reload_unseeded(c); assert(c->x[8] == 3);
    }
    puts("sv shiny rate patches: passed");
    return 0;
}
''' % (snip[0x7001c38164], snip[0x7000def2b8], snip[0x7000def480], snip[0x7000defcf4])
    root = os.path.join(os.path.dirname(__file__), '..')
    # (clang by default, as the build: gcc rejects runtime/simd_fp.h's vector conversions)
    cc = os.environ.get('CC', 'clang' if shutil.which('clang') else 'cc').split()
    with tempfile.TemporaryDirectory() as d:
        src, exe = os.path.join(d, 't.c'), os.path.join(d, 't')
        open(src, 'w').write(c_src)
        subprocess.run(cc + ['-std=gnu11', '-O1', '-UNDEBUG', '-w', '-I', os.path.join(root, 'runtime'), src,
                             '-lpthread', '-lm', '-o', exe], check=True)
        out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
        print(out.strip())


if __name__ == '__main__':
    main()
