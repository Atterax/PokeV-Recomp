"""Pokémon Scarlet & Violet's builds (tools/gen.py), apart from Arceus's (tools/pla_patches.py),
Z-A's (tools/za_patches.py) and Link's Awakening's (tools/patches.py)."""
import struct

# main's build ID (first 16 hex digits) -> version
# Binary diff of Scarlet 4.0.0 vs Violet 4.0.0 main NSOs: identical section sizes (.text/.rodata/.data/.bss),
# .data 0 differing bytes, .rodata differing only in the 20-byte GNU Build ID, and .text differing in only 2 mov
# immediates (0x700149b9c8, 0x700149b9d4). All 12 patch sites and 132-byte windows are byte-for-byte identical.
SV_BUILDS = {
    '709bfd6611529864': '4.0.0',  # Pokémon Violet v786432 (4.0.0; called 3.0.1 here until v0.0.28, issue #3)
    '421c5411b487eb4d': '4.0.0',  # Pokémon Scarlet v786432 (4.0.0)
}


def _sv_frame_clock(gen, a):
    # 0x7002b7a784: ldr d0, [x0, #8]
    # Master frame clock in f_7002b79f68: loads nanosecond duration of slot 0.
    # The value is converted to double (scvtf d0, d0), divided by 1e9 (fdiv d0, d0, d1) and float s0
    # is passed to f_7000c9cdfc to advance the game simulation.
    # Returning real wall-clock delta-time (16.67ms at 60 FPS) eliminates 2x speed-up and prevents slow-motion!
    #
    # The rest of the game steps by the clock manager's slots, not by this value: each frame (0x7002b7a8f4..) the
    # manager's SetSlotMode(slot, mode) (0x7002b7b308) copies the mode's duration from the table at 0x7003c2fba8
    # (16.67 / 33.3 / 50 / 66.7 / 83.3 ms) into slot i (manager + 8 + 16 i, duration at +8: GetSlot 0x7002b7b2fc), and
    # systems read slot 1 directly or as a speed factor, slot 1 / (table[mode] - 1) (0x7000b83d1c, 0x7000d96428). With
    # the 60 fps mode forced, the slots held 16.67 ms however long the frame took: below 60 fps the world, animations
    # and the character's walk moved in slow motion (~38 fps looked like 15-20; 30 fps ran smooth). x0 here is slot 0
    # (GetSlot(0)), and the simulation step (bl 0x7000c9cdfc) comes before SetSlotMode, so the real frame time written
    # into slots 0 and 1 now is what this frame's update reads; the table keeps its nominal 16.67 ms, so the factor
    # readers get real / nominal. Both slot classes seen have 2+ slots (GetSlotCount: 2, 7). rt_sv_slot_dt(): off with
    # LARECOMP_SV_SLOT_DT=0.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xfd400400, hex(w)  # ldr d0, [x0, #8]
    return ('{ extern uint64_t rt_pla_frame_dt_ns(uint32_t slot, uint64_t default_ns); extern _Bool rt_sv_slot_dt(void); '
            'uint64_t orig_ns = c->x[0] ? LD64(c->x[0] + 8) : 0x01fca056ull; '
            'uint64_t dt_ns = rt_pla_frame_dt_ns(0, orig_ns); '
            'if (c->x[0] && dt_ns != orig_ns && rt_sv_slot_dt()) { ST64(c->x[0] + 8, dt_ns); ST64(c->x[0] + 0x18, dt_ns); } '
            'c->v[0] = dt_ns; }'
            f'  /* {a:#x}: SV 4.0.0 dynamic frame clock delta-time (ns), into clock slots 0 and 1 */')


def _sv_slot_mode(gen, a):
    # SetSlotMode(slot, mode)'s table load, ldr x2, [x8, w2, sxtw #3] (x8: the duration table at 0x7003c2fba8): the
    # duration it hands SetSlotDuration for the slot. As Arceus's _pla_frame_dt_step (pla_patches.py, 0x7002783050 -
    # the same instruction; Arceus plays smooth at 45-50 fps): the 60 fps mode's 16.67 ms becomes the real frame time,
    # for every slot of every clock manager. Unlike Arceus it doesn't measure (the frame clock patch above already does,
    # once a frame: a second measuring call would see a few microseconds and drag the average down) - it takes the
    # frame time measured this frame (rt_sv_slot_duration). Three implementations call it: 0x7002b7b308 and
    # 0x7002b7b334 (two slots) and 0x700092dd20 (seven).
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xf862d902, hex(w)  # ldr x2, [x8, w2, sxtw #3]
    return ('{ extern uint64_t rt_sv_slot_duration(uint64_t table_ns); '
            'c->x[2] = rt_sv_slot_duration(LD64(c->x[8] + ((int64_t)(int32_t)c->x[2] << 3))); }'
            f'  /* {a:#x}: SV 4.0.0 clock slot duration: the real frame time in the 60 fps mode */')


def _sv_frame_pace(gen, a):
    # 0x7002b7a858: ldrsb w20, [x10, #0x20]
    # In Pokémon Scarlet & Violet 4.0.0, [x10 + 0x20] is the game's target frame mode (1 for 30 FPS, 0 for 60 FPS).
    # Setting w20 = 0 when 60fps is enabled causes:
    # 1. Present interval at 0x7002b7a874 (w20 + 1) to become 1 (60 FPS vsync presentation).
    # 2. Clock slots 0..3 to be set to mode 0 (16.666667 ms = 1/60s), eliminating 2x fast-forward speed-up!
    # We also keep entry 1 in the duration table (0x7003c2fbb0) synced to 16.67ms at 60fps.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x39c08154, hex(w)  # ldrsb w20, [x10, #0x20]
    return ('{ extern _Bool rt_pla_is_60fps(void); '
            '_Bool fps60 = rt_pla_is_60fps(); '
            'int8_t orig_mode = c->x[10] ? *(int8_t *)(c->x[10] + 0x20) : 1; '
            'c->x[20] = fps60 ? 0 : orig_mode; '
            '*(uint64_t *)0x7003c2fbb0ull = fps60 ? 0x00fe502bull : 0x01fca056ull; }'
            f'  /* {a:#x}: SV 4.0.0 60fps frame mode and delta-time */')


def _sv_proj_half_fovy(gen, a):
    # 0x7000cf1168 (branch 1) and 0x7000cf182c (branch 2) in f_7000cf0ef4: fmul s0, s0, s1 (half_fovy = fovy * 0.5).
    # x19 is the camera: [+0x18c] fovy, [+0x190] aspect. Through rt_sv_proj_half_fovy (runtime/hle/widescreen.c),
    # wider outputs (21:9, 32:9) keep half_fovy unchanged (Hor+); taller outputs widen it (Vert+).
    want = {
        a - 0x2c: 0xbd418e60,  # ldr s0, [x19, #0x18c]
        a - 0x28: 0x1e2c1001,  # fmov s1, #0.5
        a: 0x1e210800,         # fmul s0, s0, s1
    }
    for at, word in want.items():
        w = struct.unpack_from('<I', gen.nso.image, at - gen.base)[0]
        assert w == word, (hex(at), hex(w))
    return ('{ extern float rt_sv_proj_half_fovy(float, float); float fovy_, half_s_, a_; '
            'memcpy(&fovy_, &c->v[0], 4); memcpy(&half_s_, &c->v[1], 4); '
            'memcpy(&a_, (const void *)(uintptr_t)(c->x[19] + 0x190), 4); '
            'float h_ = rt_sv_proj_half_fovy(fovy_ * half_s_, a_); '
            'c->v[0] = 0; memcpy(&c->v[0], &h_, 4); }'
            f'  /* {a:#x}: fmul s0, s0, s1 (camera half_fovy) */')


def _sv_proj_aspect(gen, a, vreg, want_word):
    # ldr s<vreg>, [x19, #0x190] in f_7000cf0ef4: reads camera aspect for P00 = cot(fovy / 2) / aspect without
    # mutating [x19 + 0x190] in guest memory (0x70032d7b20 dirty-checks that field).
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == want_word, (hex(a), hex(w))
    return ('{ extern float rt_sv_proj_aspect(float); float a_; '
            'memcpy(&a_, (const void *)(uintptr_t)(c->x[19] + 0x190), 4); '
            'a_ = rt_sv_proj_aspect(a_); '
            f'c->v[{vreg}] = 0; memcpy(&c->v[{vreg}], &a_, 4); }}'
            f'  /* {a:#x}: ldr s{vreg}, [x19, #0x190] (camera aspect) */')


def _sv_proj_aspect_s16(gen, a):
    return _sv_proj_aspect(gen, a, 16, 0xbd419270)  # ldr s16, [x19, #0x190]


def _sv_proj_aspect_s4(gen, a):
    return _sv_proj_aspect(gen, a, 4, 0xbd419264)   # ldr s4, [x19, #0x190]


def _sv_lua_frame_time(gen, a):
    # 0x7000b46da0: lua_pushnumber's first instruction, ldr x8, [x0, #0x10] (L->top; the game's Lua is 5.4). The
    # scripts step by a frame time of their own, the global C075A638F130352C3.S44460EB93267F798, which they set to
    # 1/30 when they load and never change: at 60 fps every script that integrates with it moved twice as fast in
    # real time - the ride's jump (its velocity loses gravity * 1/30 a frame: 8.51 m/s at take-off, -0.633 a frame
    # at 30 and at 60 fps alike, so at 60 the leap lasted 0.45 s instead of 0.9 and rose half as high). The natives
    # push numbers into the scripts many times a frame, on the thread running them: rt_sv_lua_frame_time
    # (runtime/hle/framepace.c) writes this frame's time into that global once a frame, from there.
    # LARECOMP_SV_LUA_DT=0: left at 1/30.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xf9400808, hex(w)  # ldr x8, [x0, #0x10]
    return ('{ extern void rt_sv_lua_frame_time(uint64_t L); rt_sv_lua_frame_time(c->x[0]); '
            'c->x[8] = LD64(c->x[0] + 0x10); }'
            f'  /* {a:#x}: lua_pushnumber: the scripts\' frame time */')


def _sv_lua_clock_slot(gen, a):
    # 0x7000b92780: ldr x0, [x0], in the native (0x7000b926f0) that hands a script clock slot w21 (x19: the lua_State;
    # x0: the slot - its start, its duration at +8). The scripts' fixed-step loop (lines 278989-279004) adds slot 2's
    # duration to an object's time and counts the 1/30 s steps in it, then calls its update with them; the indoor
    # camera's update approaches its target by 40 % a step. At 60 fps a step came every other frame: the camera moved
    # at 30 Hz behind a character moving at 60 (its body shook on screen indoors). rt_sv_lua_clock_slot
    # (runtime/hle/framepace.c) gives that camera a step every frame, its approach scaled to the frame's time.
    # LARECOMP_SV_LUA_CAMERA=0: as before.
    want = {a: 0xf9400000, a + 4: 0xf9400501}  # ldr x0, [x0]; ldr x1, [x8, #8]
    for at, word in want.items():
        w = struct.unpack_from('<I', gen.nso.image, at - gen.base)[0]
        assert w == word, (hex(at), hex(w))
    return ('{ extern void rt_sv_lua_clock_slot(uint64_t L, uint64_t slot, uint64_t s); '
            'rt_sv_lua_clock_slot(c->x[19], c->x[21], c->x[0]); c->x[0] = LD64(c->x[0]); }'
            f'  /* {a:#x}: a script reads a clock slot: the indoor camera\'s steps */')


def _sv_timeline_time(gen, a):
    # 0x7000b83d94: add x0, x20, #0xe0, right after a sequence player's new time (s0: its position + this frame's step,
    # in 30 fps frames - s8) and before it plays its tracks to it (0x7000b84218). At 60 fps a one-frame clip (a camera
    # cut: on a Poké Ball throw, a frame of the sum of two cameras, the ground and tall grass near the catch gone)
    # was played again half a frame on: rt_sv_timeline_time (runtime/hle/framepace.c) plays such a moment as 30 fps
    # would. LARECOMP_SV_TIMELINE_SNAP=0: as before.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x91038280, hex(w)  # add x0, x20, #0xe0
    return ('{ extern float rt_sv_timeline_time(uint64_t player, float t, float step); float t_, st_; '
            'memcpy(&t_, &c->v[0], 4); memcpy(&st_, &c->v[8], 4); t_ = rt_sv_timeline_time(c->x[20], t_, st_); '
            'c->v[0] = 0; memcpy(&c->v[0], &t_, 4); c->x[0] = c->x[20] + 0xe0; }'
            f'  /* {a:#x}: a sequence player\'s new time: one-frame clips as moments */')


def _sv_evo_capture_species(gen, a):
    # 0x7000bf40f8: mov w25, w0 in CheckEvoCore (0x7000bf40b8)
    # x23 = pPokeParam, w24 = species (National Dex ID), w0 = form. Captures them in _Thread_local keyed by
    # pPokeParam before CanEvolve and the route loop run.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x2a0003f9, hex(w)  # mov w25, w0
    return ('{ extern void rt_sv_evo_capture_species(uint64_t param, uint16_t species, uint16_t form); '
            'rt_sv_evo_capture_species(c->x[23], (uint16_t)(c->x[24] & 0xffffu), (uint16_t)(c->x[0] & 0xffffu)); '
            'c->x[25] = (uint32_t)c->x[0]; }'
            f'  /* {a:#x}: SV 4.0.0 CheckEvoCore capture species/form */')


def _sv_evo_capture_held_item(gen, a):
    # 0x7000bf4c18: mov w1, #0xf in CanEvolve (0x7000bf4bf4)
    # x19 = pPokeParam, w0 = held_item returned by GetHeldItem (0x7000d974d8).
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x528001e1, hex(w)  # mov w1, #0xf
    return ('{ extern void rt_sv_evo_capture_held_item(uint64_t param, uint16_t held_item); '
            'rt_sv_evo_capture_held_item(c->x[19], (uint16_t)(c->x[0] & 0xffffu)); '
            'c->x[1] = 0xf; }'
            f'  /* {a:#x}: SV 4.0.0 CanEvolve capture held_item */')


def _sv_evo_level_override(gen, a):
    # 0x7000bf55e8: ldrb w8, [x19, #6] in isSatisfyEvolutionConditionByLevelUp (0x7000bf55c0)
    # x20 = pPokeParam, x19 = EvoRoute* (method +0, arg +2, nextSpecies +4, minLevel +6), w0 = current level.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x39401a68, hex(w)  # ldrb w8, [x19, #6]
    return ('{ extern int rt_sv_evo_level_override(uint64_t param, uint16_t method, uint16_t next_species, uint32_t level); '
            'int ov_ = rt_sv_evo_level_override(c->x[20], LD16(c->x[19]), LD16(c->x[19] + 4), (uint32_t)c->x[0]); '
            'if (ov_ >= 0) { c->x[21] = (uint64_t)ov_; goto L_7000bf5b68; } '
            'c->x[8] = LD8(c->x[19] + 6); }'
            f'  /* {a:#x}: SV 4.0.0 Trade Evolution -> Level Evolution override */')


def _sv_evo_consume_guard(gen, a):
    # 0x700186f754: tst x8, x9 in ExecuteEvolution (0x700186f62c)
    # w25 = beforeDevNo (species), w20 = method. Preserves held items when cheat rule says consume_held_item = false.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xea09011f, hex(w)  # tst x8, x9
    return ('{ extern _Bool rt_sv_evo_should_consume_item(uint16_t before_species, uint16_t method); '
            'if (!rt_sv_evo_should_consume_item((uint16_t)(c->x[25] & 0xffffu), (uint16_t)(c->x[20] & 0xffffu))) '
            'goto L_700186f798; '
            'uint64_t r_ = c->x[8] & c->x[9]; '
            'c->nzcv = (c->nzcv & ~0xF0000000u) | ((uint32_t)((r_ >> 63) & 1) << 31) | ((uint32_t)(r_ == 0) << 30); }'
            f'  /* {a:#x}: SV 4.0.0 TradeHeldItem item preservation guard */')


def _sv_evo_exec_capture(gen, a):
    # 0x700186f660: mov w22, w0 in ExecuteEvolution (0x700186f62c)
    # x19 = pPokeParam, w25 = beforeDevNo (species), w0 = beforeFormNo (form).
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x2a0003f6, hex(w)  # mov w22, w0
    return ('{ extern void rt_sv_evo_exec_capture(uint64_t param, uint16_t before_species, uint16_t before_form); '
            'rt_sv_evo_exec_capture(c->x[19], (uint16_t)(c->x[25] & 0xffffu), (uint16_t)(c->x[0] & 0xffffu)); '
            'c->x[22] = (uint32_t)c->x[0]; }'
            f'  /* {a:#x}: SV 4.0.0 ExecuteEvolution capture EC/species/form */')


def _sv_evo_trade_enter(gen, a):
    # 0x7001cf4964: mov x0, x3 in TradeCore (0x7001cf494c)
    # x3 = pPokeParam. Invalidates any pending level-up approval for this Pokémon's EC.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xaa0303e0, hex(w)  # mov x0, x3
    return ('{ extern void rt_sv_evo_trade_enter(uint64_t param); '
            'rt_sv_evo_trade_enter(c->x[3]); '
            'c->x[0] = c->x[3]; }'
            f'  /* {a:#x}: SV 4.0.0 TradeCore invalidate pending cheat approval */')


def _sv_move_arrival(gen, a):
    # 0x7000027b08: luaD_precall's C function path, just after n = f(L): mov x0, x19. The scripts' walk-to-a-point
    # action can walk past its target and on forever at 60 fps (issue #108): rt_sv_move_arrival
    # (runtime/hle/sv_move_arrival.c) makes it arrive once it has passed the target. LARECOMP_SV_MOVE_ARRIVAL=0: off.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xaa1303e0, hex(w)  # mov x0, x19
    return ('{ extern void rt_sv_move_arrival(uint64_t L, uint64_t f, uint64_t ci, uint64_t n); '
            'rt_sv_move_arrival(c->x[19], c->x[24], c->x[22], c->x[0]); c->x[0] = c->x[19]; }'
            f'  /* {a:#x}: luaD_precall: a scripted walk that passed its target arrives */')


def _sv_shiny_tag(gen, a):
    # 0x7001c38164: strb w0, [x9, x8] - the RollCount setter f_7001c380f0 (Lua f28857118), whose only script caller
    # is the wild spawn's roll count (bundle 04280, proto <0.7585>; docs/investigations/SHINY-RATE.md 3.8/3.9). The
    # store is kept as is; rt_sv_shiny_rolls_tag (runtime/hle/sv_shiny_rate.c) remembers {block, value} for the
    # generator call that follows on this thread. x8 is 0x37, or -1 if the class's offset table isn't set up.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x38286920, hex(w)  # strb w0, [x9, x8]
    return ('{ extern void rt_sv_shiny_rolls_tag(uint64_t, uint64_t, uint32_t); '
            'ST8(c->x[9] + c->x[8], (uint32_t)c->x[0]); rt_sv_shiny_rolls_tag(c->x[9], c->x[8], (uint32_t)c->x[0]); }'
            f'  /* {a:#x}: SV 4.0.0 Shiny Rate: wild RollCount tag */')


def _sv_shiny_gen_enter(gen, a):
    # 0x7000def2b8: sub sp, sp, #0xf0 - the PID generator's first instruction (x1: the 0x60-byte block). The option
    # applies only when x1 is the block the setter above just wrote, its +0x37 still holds that value and its mode
    # (+0x18) is 0x3_ffffffff (random with rolls): shiny lock (1), forced shiny (2, rarePercentage / re-created spawns)
    # and fixed PIDs are never touched. The block is read only once x1 matched (other callers' x1 isn't checked).
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0xd103c3ff, hex(w)  # sub sp, sp, #0xf0
    return ('{ extern int rt_sv_shiny_gen_begin(uint64_t); extern void rt_sv_shiny_gen_check(uint64_t, uint64_t, uint8_t); '
            'if (rt_sv_shiny_gen_begin(c->x[1])) rt_sv_shiny_gen_check(c->x[1], LD64(c->x[1] + 0x18), (uint8_t)LD8(c->x[1] + 0x37)); '
            'c->sp = c->sp - 0xf0ull; }'
            f'  /* {a:#x}: SV 4.0.0 Shiny Rate: generator entry */')


def _sv_shiny_rolls(gen, a):
    # 0x7000def480 (unseeded loop) / 0x7000defcf4 (seeded loop): ldrb w8, [sp, #0x3f] - RollCount (the block's +0x37,
    # copied to sp+8), reloaded as the loop bound after each non-shiny draw. rt_sv_shiny_rolls returns it times the
    # rate when the entry check passed, else unchanged. The first load (0x7000def434, "0 rolls: no loop") stays.
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x3940ffe8, hex(w)  # ldrb w8, [sp, #0x3f]
    return ('{ extern uint32_t rt_sv_shiny_rolls(uint32_t); c->x[8] = rt_sv_shiny_rolls((uint32_t)LD8(c->sp + 0x3full)); }'
            f'  /* {a:#x}: SV 4.0.0 Shiny Rate: roll count */')


def _sv_word(gen, a, want):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == want, (hex(a), hex(w))


def _sv_tera_raid_seed(gen, a):
    # 0x70018788a8: str x26, [sp, #0x10] - the raid builder f_7001878778 (Lua fB227A435, called by the crystal script
    # <0.2895> with the den's seed): the seed's only store into the generator spec (sp+0x10; +8 = "seeded", set just
    # before). By now SetupInitialSpec (0x7001878814) has filled species (+0x28), form (+0x2a) and level (+0x2e) from
    # the boss table. rt_sv_tera_raid_seed (runtime/hle/sv_tera_raid_shiny.c) returns the seed to store: the den's own
    # unless the Tera Raid Shiny Cheat is on and every eligibility check passed. x26 itself is left alone.
    _sv_word(gen, a, 0xf9000bfa)
    return ('{ extern uint64_t rt_sv_tera_raid_seed(uint64_t, uint32_t, uint32_t, uint32_t); '
            'ST64(c->sp + 0x10ull, rt_sv_tera_raid_seed(c->x[26], (uint32_t)LD16(c->sp + 0x38ull), '
            '(uint32_t)LD16(c->sp + 0x3aull), (uint32_t)LD8(c->sp + 0x3eull))); }'
            f'  /* {a:#x}: SV 4.0.0 Tera Raid Shiny Cheat: raid generation seed */')


def _sv_tera_block_load(gen, a):
    # 0x7002a0852c: and x19, x0, #0xff - the raid save data load (f_7002a082bc), right after the stream read of the
    # 0xCAAC8800 block (0xC98 bytes) into x22 = this+0x40. Only remembers where the block is (read-only use).
    _sv_word(gen, a, 0x92401c13)
    return ('{ extern void rt_sv_tera_block_seen(uint64_t); c->x[19] = c->x[0] & 0xffull; rt_sv_tera_block_seen(c->x[22]); }'
            f'  /* {a:#x}: SV 4.0.0 Tera Raid Shiny Cheat: raid block (load) */')


def _sv_tera_block_save(gen, a):
    # 0x70014cd9ec: mov x1, x22 - the raid save data write (f_70014cd6f8): x22 = the same block (this+0x40)
    _sv_word(gen, a, 0xaa1603e1)
    return ('{ extern void rt_sv_tera_block_seen(uint64_t); c->x[1] = c->x[22]; rt_sv_tera_block_seen(c->x[22]); }'
            f'  /* {a:#x}: SV 4.0.0 Tera Raid Shiny Cheat: raid block (save) */')


def sv_patches(build):
    if build.lower() in SV_BUILDS:
        return {
            0x7002b7a784: _sv_frame_clock,
            0x7002b7a858: _sv_frame_pace,
            0x7002b7b310: _sv_slot_mode,
            0x7002b7b33c: _sv_slot_mode,
            0x700092dd28: _sv_slot_mode,
            0x7000cf1168: _sv_proj_half_fovy,
            0x7000cf11e8: _sv_proj_aspect_s16,
            0x7000cf182c: _sv_proj_half_fovy,
            0x7000cf18a4: _sv_proj_aspect_s4,
            0x7000b46da0: _sv_lua_frame_time,
            0x7000b92780: _sv_lua_clock_slot,
            0x7000b83d94: _sv_timeline_time,
            0x7000bf40f8: _sv_evo_capture_species,
            0x7000bf4c18: _sv_evo_capture_held_item,
            0x7000bf55e8: _sv_evo_level_override,
            0x700186f754: _sv_evo_consume_guard,
            0x700186f660: _sv_evo_exec_capture,
            0x7001cf4964: _sv_evo_trade_enter,
            0x7000027b08: _sv_move_arrival,
            0x7001c38164: _sv_shiny_tag,
            0x7000def2b8: _sv_shiny_gen_enter,
            0x7000def480: _sv_shiny_rolls,
            0x7000defcf4: _sv_shiny_rolls,
            0x70018788a8: _sv_tera_raid_seed,
            0x7002a0852c: _sv_tera_block_load,
            0x70014cd9ec: _sv_tera_block_save,
        }
    return {}
