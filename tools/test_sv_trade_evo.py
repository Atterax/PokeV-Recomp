#!/usr/bin/env python3
"""Unit & binary-patch tests for Scarlet/Violet Trade Evolution -> Level Evolution cheat."""
import ctypes
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

import sv_patches

ROOT = Path(__file__).resolve().parent.parent

TEST_C = r'''
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define RT_ON_RESET(fn) static void fn(void)
__SV_CHEATS_SRC__

typedef struct {
    uint8_t pk9[0x140];
    uint8_t core[0x30];
    uint8_t param[0x80];
} FakePoke;

static uint64_t make_poke(FakePoke *fp, uint32_t ec) {
    memset(fp, 0, sizeof *fp);
    memcpy(fp->pk9, &ec, 4);
    uint64_t pk9_ptr = (uint64_t)(uintptr_t)fp->pk9;
    uint64_t core_ptr = (uint64_t)(uintptr_t)fp->core;
    memcpy(fp->core + 16, &pk9_ptr, 8);
    memcpy(fp->param + 112, &core_ptr, 8);
    return (uint64_t)(uintptr_t)fp->param;
}

static void approve_cheat_evo(uint64_t param, uint16_t sp, uint8_t fm, uint16_t tgt,
                              uint16_t item, uint8_t lv, uint16_t method) {
    rt_sv_evo_capture_species(param, sp, fm);
    rt_sv_evo_capture_held_item(param, item);
    assert(rt_sv_evo_level_override(param, method, tgt, lv) == 1);
}

static bool exec_evo(uint64_t param, uint16_t sp, uint8_t fm, uint16_t method) {
    rt_sv_evo_exec_capture(param, sp, fm);
    return rt_sv_evo_should_consume_item(sp, method);
}

static void *thread_worker(void *arg) {
    uint32_t base_ec = (uint32_t)(uintptr_t)arg;
    FakePoke fp;
    for (uint32_t i = 0; i < 200; i++) {
        uint64_t p = make_poke(&fp, base_ec + i);
        approve_cheat_evo(p, 137, 0, 233, 252, 20, 6);
        assert(exec_evo(p, 137, 0, 6) == false);
        assert(exec_evo(p, 137, 0, 6) == true);
    }
    return NULL;
}

int main(void) {
    FakePoke fp_a, fp_b, fp_c;
    uint64_t PA = make_poke(&fp_a, 0x11112222u);
    uint64_t PB = make_poke(&fp_b, 0x33334444u);
    uint64_t PC = make_poke(&fp_c, 0x55556666u);

    // 1. Starts disabled; toggle and RT_ON_RESET
    assert(!sv_cheat_trade_evo_get());
    rt_sv_evo_capture_species(PA, 93, 0);
    assert(rt_sv_evo_level_override(PA, 5, 94, 36) == -1);

    sv_cheat_trade_evo_set(true);
    assert(sv_cheat_trade_evo_get());
    assert(rt_sv_evo_level_override(PA, 5, 94, 36) == 1);

    sv_cheat_trade_evo_set(false);
    assert(!sv_cheat_trade_evo_get());
    assert(rt_sv_evo_level_override(PA, 5, 94, 36) == -1);

    sv_cheat_trade_evo_set(true);
    sv_cheats_reset();
    assert(!sv_cheat_trade_evo_get());

    // 2. All 5 pure trade rules
    sv_cheat_trade_evo_set(true);
    struct { uint16_t sp; uint8_t fm; uint8_t lv; uint16_t tgt; } pure_cases[] = {
        {93,  0, 36, 94},   // Haunter -> Gengar
        {75,  0, 36, 76},   // Graveler -> Golem
        {75,  1, 36, 76},   // Graveler-Alola -> Golem-Alola
        {533, 0, 36, 534},  // Gurdurr -> Conkeldurr
        {708, 0, 32, 709},  // Phantump -> Trevenant
    };
    for (size_t i = 0; i < sizeof pure_cases / sizeof pure_cases[0]; i++) {
        rt_sv_evo_capture_species(PA, pure_cases[i].sp, pure_cases[i].fm);
        assert(rt_sv_evo_level_override(PA, 5, pure_cases[i].tgt, pure_cases[i].lv - 1) == 0);
        assert(rt_sv_evo_level_override(PA, 5, pure_cases[i].tgt, pure_cases[i].lv) == 1);
    }

    // 3. All 11 item-required trade rules (correct/missing/wrong item, min_level, consume policy)
    struct { uint16_t sp; uint8_t fm; uint8_t lv; uint16_t tgt; uint16_t item; bool consume; } item_cases[] = {
        {123, 0, 35, 212, 233, false},  // Scyther -> Scizor (Metal Coat)
        {79,  0, 37, 199, 221, true},   // Slowpoke (Kantonian) -> Slowking (King's Rock; consumed)
        {61,  0, 37, 186, 221, false},  // Poliwhirl -> Politoed (King's Rock)
        {349, 0, 32, 350, 537, false},  // Feebas -> Milotic (Prism Scale)
        {356, 0, 42, 477, 325, false},  // Dusclops -> Dusknoir (Reaper Cloth)
        {117, 0, 40, 230, 235, false},  // Seadra -> Kingdra (Dragon Scale)
        {125, 0, 40, 466, 322, false},  // Electabuzz -> Electivire (Electirizer)
        {126, 0, 40, 467, 323, false},  // Magmar -> Magmortar (Magmarizer)
        {112, 0, 48, 464, 321, false},  // Rhydon -> Rhyperior (Protector)
        {137, 0, 20, 233, 252, false},  // Porygon -> Porygon2 (Up-Grade; preserved)
        {233, 0, 32, 474, 324, false},  // Porygon2 -> Porygon-Z (Dubious Disc; preserved)
    };
    for (size_t i = 0; i < sizeof item_cases / sizeof item_cases[0]; i++) {
        rt_sv_evo_capture_species(PA, item_cases[i].sp, item_cases[i].fm);
        rt_sv_evo_capture_held_item(PA, 0);
        assert(rt_sv_evo_level_override(PA, 6, item_cases[i].tgt, item_cases[i].lv) == 0);
        rt_sv_evo_capture_held_item(PA, 999);
        assert(rt_sv_evo_level_override(PA, 6, item_cases[i].tgt, item_cases[i].lv) == 0);
        rt_sv_evo_capture_held_item(PA, item_cases[i].item);
        assert(rt_sv_evo_level_override(PA, 6, item_cases[i].tgt, item_cases[i].lv - 1) == 0);
        assert(rt_sv_evo_level_override(PA, 6, item_cases[i].tgt, item_cases[i].lv) == 1);
        assert(exec_evo(PA, item_cases[i].sp, item_cases[i].fm, 6) == item_cases[i].consume);
        // Consumed exactly once: a subsequent native evolution consumes normally
        assert(exec_evo(PA, item_cases[i].sp, item_cases[i].fm, 6) == true);
        assert(exec_evo(PA, item_cases[i].sp, item_cases[i].fm, 4) == true);
    }

    // 4. Slowpoke special cases
    rt_sv_evo_capture_species(PA, 79, 0);
    rt_sv_evo_capture_held_item(PA, 0);
    assert(rt_sv_evo_level_override(PA, 4, 80, 37) == -1);
    assert(rt_sv_evo_level_override(PA, 6, 199, 37) == 0);
    rt_sv_evo_capture_held_item(PA, 221);
    assert(rt_sv_evo_level_override(PA, 4, 80, 36) == -1);
    assert(rt_sv_evo_level_override(PA, 6, 199, 36) == 0);
    assert(rt_sv_evo_level_override(PA, 4, 80, 37) == 0);
    assert(rt_sv_evo_level_override(PA, 6, 199, 37) == 1);
    assert(rt_sv_evo_level_override(PA, 4, 80, 45) == 0);
    assert(rt_sv_evo_level_override(PA, 6, 199, 45) == 1);
    assert(exec_evo(PA, 79, 0, 6) == true);  // King's Rock consumed natively

    rt_sv_evo_capture_species(PA, 79, 1);  // Galarian untouched
    rt_sv_evo_capture_held_item(PA, 221);
    assert(rt_sv_evo_level_override(PA, 8, 80, 37) == -1);

    // 5. Porygon & Porygon2 swapped items blocked
    rt_sv_evo_capture_species(PA, 137, 0);
    rt_sv_evo_capture_held_item(PA, 324);
    assert(rt_sv_evo_level_override(PA, 6, 233, 20) == 0);
    rt_sv_evo_capture_species(PA, 233, 0);
    rt_sv_evo_capture_held_item(PA, 252);
    assert(rt_sv_evo_level_override(PA, 6, 474, 32) == 0);

    // 6. Lifecycle & EC-keyed approval isolation tests:
    // 6a. Approved -> cancelled -> native Link Trade with cheat OFF (TradeCore invalidates by EC)
    approve_cheat_evo(PA, 137, 0, 233, 252, 20, 6);
    sv_cheat_trade_evo_set(false);
    rt_sv_evo_trade_enter(PA);  // native TradeCore runs without CheckEvoCore
    assert(exec_evo(PA, 137, 0, 6) == true);  // native trade MUST consume Up-Grade

    // 6b. Two evolutions of the SAME rule pending simultaneously, executed in reverse order
    sv_cheat_trade_evo_set(true);
    approve_cheat_evo(PA, 137, 0, 233, 252, 20, 6);
    approve_cheat_evo(PB, 137, 0, 233, 252, 20, 6);
    sv_cheat_trade_evo_set(false);  // toggle OFF during animations
    assert(exec_evo(PB, 137, 0, 6) == false);  // PB preserves
    assert(exec_evo(PA, 137, 0, 6) == false);  // PA preserves
    assert(exec_evo(PA, 137, 0, 6) == true);   // consumed once -> next is native

    // 6c. TradeCore on PB invalidates ONLY PB, leaving PA's pending approval intact
    sv_cheat_trade_evo_set(true);
    approve_cheat_evo(PA, 137, 0, 233, 252, 20, 6);
    approve_cheat_evo(PB, 137, 0, 233, 252, 20, 6);
    rt_sv_evo_trade_enter(PB);
    assert(exec_evo(PB, 137, 0, 6) == true);   // PB invalidated -> native consume
    assert(exec_evo(PA, 137, 0, 6) == false);  // PA unaffected -> preserves

    // 6d. Different Pokémon (PC) cannot consume PA's approval
    approve_cheat_evo(PA, 137, 0, 233, 252, 20, 6);
    assert(exec_evo(PC, 137, 0, 6) == true);   // PC has no approval
    assert(exec_evo(PA, 137, 0, 6) == false);  // PA still has its own

    // 6e. Same EC, incompatible species or form cannot consume approval
    approve_cheat_evo(PA, 137, 0, 233, 252, 20, 6);
    assert(exec_evo(PA, 233, 0, 6) == true);   // wrong species (Porygon2 vs Porygon)
    assert(exec_evo(PA, 137, 1, 6) == true);   // wrong form
    assert(exec_evo(PA, 137, 0, 6) == false);  // exact match consumes

    // 6f. Toggle OFF then ON between approval and execution
    approve_cheat_evo(PA, 233, 0, 474, 324, 32, 6);
    sv_cheat_trade_evo_set(false);
    sv_cheat_trade_evo_set(true);
    assert(exec_evo(PA, 233, 0, 6) == false);  // still preserved once
    assert(exec_evo(PA, 233, 0, 6) == true);   // consumed once

    // 6g. Native trade while cheat is ON (no CheckEvoCore approval) must consume natively
    assert(exec_evo(PC, 123, 0, 6) == true);

    // 6h. Reset with multiple pending approvals clears everything
    approve_cheat_evo(PA, 137, 0, 233, 252, 20, 6);
    approve_cheat_evo(PB, 233, 0, 474, 324, 32, 6);
    sv_cheats_reset();
    assert(!sv_cheat_trade_evo_get());
    assert(exec_evo(PA, 137, 0, 6) == true);
    assert(exec_evo(PB, 233, 0, 6) == true);

    // 7. TLS param mismatch, EC read failures & pointer safety
    sv_cheat_trade_evo_set(true);
    rt_sv_evo_capture_species(PA, 93, 0);
    assert(rt_sv_evo_level_override(PB, 5, 94, 36) == -1);
    rt_sv_evo_trade_enter(0);
    rt_sv_evo_trade_enter(PA + 1);  // unaligned pointer
    FakePoke fp_bad;
    memset(&fp_bad, 0, sizeof fp_bad);
    uint64_t p_null_core = (uint64_t)(uintptr_t)fp_bad.param;
    rt_sv_evo_capture_species(p_null_core, 137, 0);
    rt_sv_evo_capture_held_item(p_null_core, 252);
    assert(rt_sv_evo_level_override(p_null_core, 6, 233, 20) == 1);  // cheat still allows evo, no bogus EC=0 slot
    rt_sv_evo_exec_capture(p_null_core, 137, 0);
    assert(rt_sv_evo_should_consume_item(137, 6) == true);  // ec_valid == false -> safe fallback
    rt_sv_evo_exec_capture(0, 137, 0);
    assert(rt_sv_evo_should_consume_item(137, 6) == true);

    // 8. Table capacity (6 slots), duplicate update & deterministic FIFO eviction
    sv_cheats_reset();
    sv_cheat_trade_evo_set(true);
    FakePoke fps[7];
    uint64_t Ps[7];
    for (int i = 0; i < 7; i++) Ps[i] = make_poke(&fps[i], 0x90000000u + (uint32_t)i);
    for (int i = 0; i < 6; i++) approve_cheat_evo(Ps[i], 137, 0, 233, 252, 20, 6);
    // Duplicate approval on Ps[0] must update in-place without evicting any of Ps[1..5]
    approve_cheat_evo(Ps[0], 137, 0, 233, 252, 20, 6);
    for (int i = 1; i < 6; i++) assert(exec_evo(Ps[i], 137, 0, 6) == false);
    assert(exec_evo(Ps[0], 137, 0, 6) == false);
    // Fill all 6 slots again, then insert 7th -> oldest (Ps[0]) is evicted, Ps[1..6] preserved
    for (int i = 0; i < 6; i++) approve_cheat_evo(Ps[i], 137, 0, 233, 252, 20, 6);
    approve_cheat_evo(Ps[6], 137, 0, 233, 252, 20, 6);
    assert(exec_evo(Ps[0], 137, 0, 6) == true);   // Ps[0] (oldest) was evicted
    for (int i = 1; i < 7; i++) assert(exec_evo(Ps[i], 137, 0, 6) == false);

    // 9. Selective cleanup & recovery after cancellation
    approve_cheat_evo(PA, 137, 0, 233, 252, 20, 6);
    approve_cheat_evo(PB, 137, 0, 233, 252, 20, 6);
    // PA evolves via non-TradeHeldItem method (4) -> clears PA only, PB remains valid
    assert(exec_evo(PA, 137, 0, 4) == true);
    assert(exec_evo(PA, 137, 0, 6) == true);
    assert(exec_evo(PB, 137, 0, 6) == false);
    // Cancelled PA + CheckEvoCore with cheat OFF clears PA only, then re-approval works
    approve_cheat_evo(PA, 137, 0, 233, 252, 20, 6);
    approve_cheat_evo(PB, 137, 0, 233, 252, 20, 6);
    sv_cheat_trade_evo_set(false);
    rt_sv_evo_capture_species(PA, 137, 0);  // clears PA's pending approval
    assert(exec_evo(PA, 137, 0, 6) == true);
    assert(exec_evo(PB, 137, 0, 6) == false);
    sv_cheat_trade_evo_set(true);
    approve_cheat_evo(PA, 137, 0, 233, 252, 20, 6);
    assert(exec_evo(PA, 137, 0, 6) == false);

    // 10. Multi-threaded concurrency on atomic_flag + _Thread_local
    sv_cheats_reset();
    sv_cheat_trade_evo_set(true);
    pthread_t t1, t2;
    assert(pthread_create(&t1, NULL, thread_worker, (void *)(uintptr_t)0xA0000000u) == 0);
    assert(pthread_create(&t2, NULL, thread_worker, (void *)(uintptr_t)0xB0000000u) == 0);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);

    printf("ok   sv_cheats C unit tests (EC table, FIFO, TradeCore, 16 rules, concurrency, lifecycle)\n");
    return 0;
}
'''


def test_c_unit():
    cc = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    assert cc, 'no C compiler found'
    sv_src = (ROOT / 'runtime/hle/sv_cheats.c').read_text().replace('#include "../hle.h"', '')
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'test_sv_trade_evo.c'
        exe = Path(tmp) / 'test_sv_trade_evo'
        src.write_text(TEST_C.replace('__SV_CHEATS_SRC__', sv_src))
        subprocess.run([cc, '-std=c11', '-O2', '-Wall', '-Wextra', '-pthread', str(src), '-o', str(exe)],
                       check=True)
        subprocess.run([str(exe)], check=True)


def test_ui_and_settings_wiring():
    menu = (ROOT / 'runtime/ui/menu.mm').read_text()
    assert menu.count('static void sv_cheats_draw(') == 1
    assert 'sv_cheat_trade_evo_get()' in menu
    assert 'sv_cheat_trade_evo_set(on)' in menu
    assert 'case 11: sv_cheats_draw(scale); break;' in menu
    assert 'menu_la_tabs = in_game && g_game_is_la;' in menu

    settings_c = (ROOT / 'runtime/settings.c').read_text()
    assert 'trade_evo' not in settings_c
    print('ok   menu.mm F1 Cheats tab wiring & zero larecomp.ini persistence')


def test_sv_patch_sites_on_binaries():
    lz4_path = Path('/usr/lib64/liblz4.so.1')
    bins = [
        ('violet', '709bfd6611529864', Path('/var/home/dlima/.local/share/pokev-recomp/extracted/exefs/main')),
        ('scarlet', '421c5411b487eb4d', Path('/var/home/dlima/.local/share/pokev-recomp/games/scarlet/exefs/main')),
    ]
    if not lz4_path.exists() or not all(p.exists() for _, _, p in bins):
        print('SKIP: local Scarlet/Violet 4.0.0 binaries or liblz4 not present')
        return

    lz4 = ctypes.CDLL(str(lz4_path))
    lz4.LZ4_decompress_safe.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
    lz4.LZ4_decompress_safe.restype = ctypes.c_int

    for _, bid, path in bins:
        raw = path.read_bytes()
        tx_foff, _, tx_sz = struct.unpack_from('<III', raw, 0x10)
        tx_csz = struct.unpack_from('<I', raw, 0x60)[0]
        dst = ctypes.create_string_buffer(tx_sz)
        assert lz4.LZ4_decompress_safe(raw[tx_foff:tx_foff + tx_csz], dst, tx_csz, tx_sz) == tx_sz

        class FakeNso:
            image = dst.raw[:tx_sz]

        class FakeGen:
            base = 0x7000000000
            nso = FakeNso()

        table = sv_patches.sv_patches(bid)
        assert len(table) == 26, len(table)  # 19 + 4 Higher Shiny Rate (_sv_shiny_*) + 3 Tera Raid Shiny Cheat (_sv_tera_*)
        for addr in (0x7000bf40f8, 0x7000bf4c18, 0x7000bf55e8, 0x700186f754, 0x700186f660, 0x7001cf4964):
            c_code = table[addr](FakeGen(), addr)
            assert 'rt_sv_evo_' in c_code
    print('ok   sv_patches: all 6 trade-evo patch sites verified against Scarlet & Violet 4.0.0 main NSOs')


if __name__ == '__main__':
    test_c_unit()
    test_ui_and_settings_wiring()
    test_sv_patch_sites_on_binaries()
    print('test_sv_trade_evo: OK')
