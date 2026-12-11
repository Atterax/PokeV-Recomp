#!/usr/bin/env python3
"""Tera Raid Shiny Cheat patch sites (tools/sv_patches.py): each asserts its original instruction word, and its C,
compiled against runtime/cpu.h with runtime/hle/sv_tera_raid_shiny.c, does the original instruction's work:
  0x70018788a8 str x26, [sp, #0x10]  -> stores rt_sv_tera_raid_seed(x26, spec species/form/level): x26 itself when
                                         the option is off (every value), x26 unchanged in the register either way
  0x7002a0852c and x19, x0, #0xff     -> the same x19, and the block address (x22) remembered
  0x70014cd9ec mov x1, x22            -> the same x1, and the block address remembered
and nothing else of the generator is patched for raids (no seeded-loop site 0x7000defd04; the partners' builder
f_7001905ce0 untouched). Guest addresses are host pointers here.

SV_MAIN_IMG=<decompressed Scarlet/Violet 4.0.0 main> checks the words against the game (else they are assumed).
    SV_MAIN_IMG=/path/main.img python3 tools/test_sv_tera_raid_shiny_patches.py
"""
import os
import shutil, struct, subprocess, sys, tempfile, types

sys.path.insert(0, os.path.join(os.path.dirname(__file__)))
import sv_patches  # noqa: E402

SITES = {0x70018788a8: 0xf9000bfa, 0x7002a0852c: 0x92401c13, 0x70014cd9ec: 0xaa1603e1}
BASE = 0x7000000000


def main():
    for bid in ('421c5411b487eb4d', '709bfd6611529864'):
        table = sv_patches.sv_patches(bid)
        assert all(a in table for a in SITES), 'a Tera Raid Shiny Cheat site is missing'
        assert 0x7000defd04 not in table, 'the seeded roll loop is patched (extra raid PID rolls are illegal)'
        assert not any(0x7001905ce0 <= a < 0x7001905e00 for a in table), "the raid partners' builder is patched"
    table = sv_patches.sv_patches('421c5411b487eb4d')
    path = os.environ.get('SV_MAIN_IMG')
    if path:
        image = open(path, 'rb').read()
        for a, w in SITES.items():
            assert struct.unpack_from('<I', image, a - BASE)[0] == w, hex(a)
        # the context the seed site relies on: in f_7001878778, SetupInitialSpec(sp+0x10) before; the seeded flag
        # stored just before (mov w8, #1; strb w8, [sp, #0x18]); the generator call after with x2 = sp+0x10
        words = lambda a, n: struct.unpack_from('<%dI' % n, image, a - BASE)
        assert words(0x70018788a0, 2) == (0x52800028, 0x390063e8), 'seeded flag store'
        assert words(0x70018787e8, 1) == (0x910043e0,), 'add x0, sp, #0x10 (spec) before SetupInitialSpec'
        assert words(0x7001878830, 1) == (0x910043e2,), 'add x2, sp, #0x10 (spec) for the generator'
        gen = types.SimpleNamespace(base=BASE, nso=types.SimpleNamespace(image=image))
        print('instruction words: checked against', path)
    else:
        image = bytearray(0x2c00000)
        for a, w in SITES.items():
            struct.pack_into('<I', image, a - BASE, w)
        gen = types.SimpleNamespace(base=BASE, nso=types.SimpleNamespace(image=bytes(image)))
        print('instruction words: SKIPPED (no SV_MAIN_IMG), using the expected words')
    for a in SITES:  # a changed word is refused
        bad = bytearray(gen.nso.image)
        struct.pack_into('<I', bad, a - BASE, 0xd503201f)
        try:
            table[a](types.SimpleNamespace(base=BASE, nso=types.SimpleNamespace(image=bytes(bad))), a)
            raise SystemExit(f'{a:#x}: a changed instruction was accepted')
        except AssertionError:
            pass
    snip = {a: table[a](gen, a) for a in SITES}
    c_src = r'''
#include "rt.h"
#include "settings.h"
#include <assert.h>
#include <stdio.h>
Settings g_settings;
volatile int g_fnprof;
void fnprof_hit(uint64_t a, uint64_t lr, uint64_t x0) { (void)a; (void)lr; (void)x0; }
const char *fs_game_slot(void) { return "violet"; }
bool plat_self_read(uint64_t a, void *to, size_t n, size_t *got) { memcpy(to, (void *)(uintptr_t)a, n); if (got) *got = n; return true; }
#include "hle/sv_tera_raid_shiny.c"
static void seed_site(Cpu *c) { %s }
static void block_load(Cpu *c) { %s }
static void block_save(Cpu *c) { %s }
int main(void) {
    static Cpu cpu; Cpu *c = &cpu;
    static uint8_t stack[0x100];
    c->sp = (uint64_t)(uintptr_t)stack;
    uint64_t x = 0x2545F4914F6CDD1Dull;
    g_settings.sv_tera_raid_shiny = false;
    for (int i = 0; i < 200000; i++) {  // off: the store is the original str x26, [sp, #0x10], whatever the spec
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        memset(stack, 0xA5, sizeof stack);
        *(uint16_t *)(stack + 0x38) = (uint16_t)x, *(uint16_t *)(stack + 0x3a) = (uint16_t)(x >> 16);
        stack[0x3e] = (uint8_t)(x >> 32);
        c->x[26] = i & 1 ? (uint32_t)x : x;
        uint64_t before = c->x[26];
        static uint8_t snap[0x100];
        memcpy(snap, stack, sizeof snap);
        seed_site(c);
        assert(*(uint64_t *)(stack + 0x10) == before && c->x[26] == before);
        for (int k = 0; k < 0x100; k++) if (k < 0x10 || k >= 0x18) assert(stack[k] == snap[k]);  // (only those 8 bytes)
    }
    // the block sites: their own instruction, plus the address
    c->x[0] = 0x1234; c->x[22] = 0x7100000000ull; block_load(c);
    assert(c->x[19] == 0x34 && atomic_load(&g_block) == 0x7100000000ull);
    c->x[22] = 0x7100001000ull; c->x[1] = 0; block_save(c);
    assert(c->x[1] == 0x7100001000ull && atomic_load(&g_block) == 0x7100001000ull);
    // on, but nothing eligible (no such den in a zero block / no tables): still the den's seed
    g_settings.sv_tera_raid_shiny = true;
    static uint8_t blk[0x2000];
    atomic_store(&g_block, (uint64_t)(uintptr_t)blk);  // (outside the guest window here: "no-block")
    c->x[26] = 0xd5e36017; seed_site(c); assert(*(uint64_t *)(stack + 0x10) == 0xd5e36017);
    puts("sv tera raid shiny patches: passed");
    return 0;
}
''' % (snip[0x70018788a8], snip[0x7002a0852c], snip[0x70014cd9ec])
    root = os.path.join(os.path.dirname(__file__), '..')
    cc = os.environ.get('CC', 'clang' if shutil.which('clang') else 'cc').split()
    with tempfile.TemporaryDirectory() as d:
        src, exe = os.path.join(d, 't.c'), os.path.join(d, 't')
        open(src, 'w').write(c_src)
        subprocess.run(cc + ['-std=gnu11', '-O1', '-UNDEBUG', '-w', '-I', os.path.join(root, 'runtime'), src,
                             '-lpthread', '-lm', '-o', exe], check=True)
        r = subprocess.run([exe], capture_output=True, text=True)
        print(r.stdout.strip(), r.stderr.strip()[-2000:])
        assert r.returncode == 0, r.returncode


if __name__ == '__main__':
    main()
