#!/usr/bin/env python3
"""TEMPORARY research test (docs/investigations/SHINY-RATE.md, 4th round). No game code, no runtime: it checks
the shiny model reconstructed from the binary (f_7000def2b8) and from the Lua bundle (pack 04280, proto 0.7585 and
0.7713), with deterministic inputs only. Run: python3 tools/test_sv_shiny_model.py
"""
from fractions import Fraction

# ---- native generator f_7000def2b8, mode 0x3_ffffffff (loop 0x7000def44c..0x7000def48c) ----------------------------
def is_shiny(pid, id32):
    x = (pid >> 16) ^ (pid & 0xffff) ^ (id32 >> 16) ^ (id32 & 0xffff)
    return x < 16  # 0x7000def47c; the seeded loop tests <= 15, the same thing


def gen_mode3(rand32, roll_count, id32):
    """rand32: iterator of 32-bit RNG outputs. Total rolls = RollCount (+0x37); 0 -> loop skipped."""
    pid = 0xffffffff
    for _ in range(roll_count):
        pid = next(rand32)
        if is_shiny(pid, id32):
            break
    return pid


def gen_mode1_lock(rand32, id32):
    """mode 0x1_ffffffff (0x7000defb04): one PID, shiny -> pid ^= 0x10000000."""
    pid = next(rand32)
    if is_shiny(pid, id32):
        pid ^= 0x10000000
    return pid


# ---- Lua roll count (proto 0.7585, pcs 145..173) and outbreak bonus (proto 0.7713, thresholds 30/60) -----------------
def outbreak_bonus(ko_count):
    return (1 if 60 <= ko_count else 0) + (1 if 30 <= ko_count else 0)


def lua_roll_count(charm_count, sparkling_level, bonus):
    rc = 1
    if charm_count > 0:  # bag item 632
        rc = rc + 2
    rc = rc + sparkling_level  # meal power entry kind 7 whose type matches the species' type 1 or 2
    rc = rc + bonus            # outbreak bonus from the wild spawner (0 on the other callers)
    return rc & 0xff           # f_7001c380f0 stores one byte (ST8), no clamp


def p_shiny(rolls):
    p = Fraction(16, 65536)
    return 1 - (1 - p) ** rolls


def main():
    tid = 0x12345678
    # 1) the comparison boundary
    hi_lo = (tid >> 16) ^ (tid & 0xffff)
    assert is_shiny(((hi_lo ^ 15) << 16), tid)        # xor == 15
    assert not is_shiny(((hi_lo ^ 16) << 16), tid)    # xor == 16
    # 2) roll loop: stops at the first shiny, uses at most RollCount draws, 0 rolls keeps 0xffffffff
    shiny = (hi_lo ^ 3) << 16
    seq = [1, 2, shiny, 4]
    it = iter(seq)
    assert gen_mode3(it, 3, tid) == shiny and next(it) == 4
    assert gen_mode3(iter(seq), 2, tid) == 2
    assert gen_mode3(iter([]), 0, tid) == 0xffffffff
    # 3) lock: never shiny
    assert not is_shiny(gen_mode1_lock(iter([shiny]), tid), tid)
    # 4) roll count, observed sequences in the 2026-12-03 traces: off 1,1,1 / on 1,3,3,3
    assert lua_roll_count(0, 0, 0) == 1
    assert lua_roll_count(1, 0, 0) == 3
    assert [outbreak_bonus(k) for k in (0, 29, 30, 59, 60, 999)] == [0, 0, 1, 1, 2, 2]
    assert lua_roll_count(1, 3, outbreak_bonus(60)) == 8
    assert lua_roll_count(0, 3, outbreak_bonus(60)) == 6
    # 5) probabilities (1 in N)
    table = {1: 4096.0, 3: 1365.67, 4: 1024.38, 5: 819.6, 6: 683.08, 8: 512.44}
    for n, one_in in table.items():
        got = float(1 / p_shiny(n))
        assert abs(got - one_in) < 0.01, (n, got)
    print("sv shiny model: passed")


if __name__ == "__main__":
    main()
