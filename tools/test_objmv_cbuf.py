"""Per-draw constant-buffer capture (exec.c objmv_capture / mo_cbuf). No GPU is needed.

Extracts MvCbuf, mo_cbuf, and the cbuf capture block from runtime/nvn/vulkan/exec.c,
hooks realloc() to inject allocation failures, and verifies:
- Successful allocation and capture of all constant buffers.
- realloc() failure on the first allocation.
- realloc() failure midway through the 18-buffer copy loop.
- Subsequent frame never treating partially updated entries as valid previous-frame data.
- Recovery on a later successful capture.
- Separate entries per (mesh, program, draw_index) up to 8 draws.
- Wind-animated draws (Violet's grass, mo_wind_keep): the kept constant buffers are never stored as last frame's,
  and last frame's are valid without the characters' mirror conditions.
- The shared 2048-entry table: a full table gives no entry to a new draw (no room, logged), and entries not drawn
  in the last 2 frames are taken over, so a character drawn after a frame of many grass draws still gets one.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'runtime/nvn/vulkan/exec.c').read_text()

cbuf_start = source.index('typedef struct { uint64_t key, size, frame[2];')
cbuf_mid = source.index('\nstatic bool objmv_on(', cbuf_start)
mo_cbuf_start = source.index('static MvCbuf *mo_cbuf(', cbuf_mid)
cbuf_end = source.index('\nstatic void objmv_capture(', mo_cbuf_start)
cbuf_defs = source[cbuf_start:cbuf_mid] + '\n' + source[mo_cbuf_start:cbuf_end]

cap_start = source.index('    uint32_t mask = pr->vi->cbuf_mask & 0x3FFF8u;', cbuf_end)
cap_end = source.index('    if (!have_prev) { mo.no_prev++; goto out; }', cap_start)
cap_block = source[cap_start:cap_end]

harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail_after = -1;  // (-1: never fail; 0: fail next realloc; >0: decrement per call)
static void *test_realloc(void *ptr, size_t size) {
    if (g_fail_after == 0) { g_fail_after = -1; return NULL; }
    if (g_fail_after > 0) g_fail_after--;
    return realloc(ptr, size);
}
#define realloc test_realloc

#define LOG(...) ((void)0)

typedef struct { uint64_t addr, size; } Range;
typedef struct { uint32_t cbuf_mask; } VertexInfo;
typedef struct { VertexInfo *vi; } Prog;

static struct {
    Range ubuf[1][18];
} st;

static uint64_t xm_moves = 1;
static uint32_t g_wkeep;  // (run_capture's draw: a wind draw's kept constant buffers, 0 for a character's)
static struct {
    uint64_t prev_frame, prev_moves;
    uint64_t captured, no_prev, wind, noroom;
} mo;

''' + cbuf_defs + r'''

static bool run_capture(uint64_t addr, Prog *pr, uint64_t f, uint64_t v0_size, bool *out_have_prev, MvCbuf **out_entry) {
    Range v0 = { addr, v0_size };
    uint32_t wkeep = g_wkeep;  // (0: not a wind-animated draw; else mo_wind_keep's constant buffers kept this frame's)
    bool wind = wkeep != 0;
    if (out_have_prev) *out_have_prev = false;
    bool ok = false;
''' + cap_block + r'''
    if (out_have_prev) *out_have_prev = have_prev;
    ok = true;
out:
    if (out_entry) *out_entry = e;
    return ok;
}

int main(void) {
    VertexInfo vi = { .cbuf_mask = (1u << 3) | (1u << 4) | (1u << 5) };  // (slots 3, 4, 5 -> st.ubuf[0][0..2])
    Prog pr1 = { .vi = &vi }, pr2 = { .vi = &vi };

    uint8_t buf0[32], buf1[32], buf2[32];
    st.ubuf[0][0] = (Range){ (uint64_t)(uintptr_t)buf0, sizeof buf0 };
    st.ubuf[0][1] = (Range){ (uint64_t)(uintptr_t)buf1, sizeof buf1 };
    st.ubuf[0][2] = (Range){ (uint64_t)(uintptr_t)buf2, sizeof buf2 };

    // 1. realloc() failure on the very first allocation (frame 1) -> frame 2 must NOT see have_prev
    memset(buf0, 0x11, sizeof buf0);
    memset(buf1, 0x12, sizeof buf1);
    memset(buf2, 0x13, sizeof buf2);
    g_fail_after = 0;
    bool have_prev = true;
    MvCbuf *e = NULL;
    mo.prev_frame = 0; mo.prev_moves = 1;
    assert(!run_capture(0x100000, &pr1, 1, 1024, &have_prev, &e));
    assert(e != NULL && e->frame[1] == 0);

    mo.prev_frame = 1;
    assert(run_capture(0x100000, &pr1, 2, 1024, &have_prev, &e));
    assert(!have_prev);  // (frame 1 failed, so frame 2 has no valid previous frame)
    assert(e->frame[0] == 2);

    // 2. Successful capture on frame 2 -> frame 3 sees valid previous frame
    memset(buf0, 0x21, sizeof buf0);
    memset(buf1, 0x22, sizeof buf1);
    memset(buf2, 0x23, sizeof buf2);
    mo.prev_frame = 2;
    assert(run_capture(0x100000, &pr1, 3, 1024, &have_prev, &e));
    assert(have_prev);
    assert(e->frame[1] == 3);

    // 3. realloc() failure midway through frame 4 (slot 3 & 4 grow and succeed, slot 5 fails realloc):
    //    must NOT mark e->frame[0] = 4, so frame 5 must NOT see frame 4 as valid previous data
    //    and must NOT expose stale slot 5 from frame 2!
    uint8_t big0[64], big1[64], big2[64];
    memset(big0, 0x41, sizeof big0);
    memset(big1, 0x42, sizeof big1);
    memset(big2, 0x43, sizeof big2);
    st.ubuf[0][0] = (Range){ (uint64_t)(uintptr_t)big0, sizeof big0 };
    st.ubuf[0][1] = (Range){ (uint64_t)(uintptr_t)big1, sizeof big1 };
    st.ubuf[0][2] = (Range){ (uint64_t)(uintptr_t)big2, sizeof big2 };

    g_fail_after = 2;  // (slot 3 succeeds, slot 4 succeeds, slot 5 fails)
    mo.prev_frame = 3;
    assert(!run_capture(0x100000, &pr1, 4, 1024, &have_prev, &e));
    assert(e->frame[0] == 2);  // (still 2 from earlier, NOT 4)

    mo.prev_frame = 4;
    assert(run_capture(0x100000, &pr1, 5, 1024, &have_prev, &e));
    assert(!have_prev);  // (partially updated frame 4 rejected)
    assert(e->frame[1] == 5);

    // 4. Recovery on frame 6 after successful frame 5
    mo.prev_frame = 5;
    assert(run_capture(0x100000, &pr1, 6, 1024, &have_prev, &e));
    assert(have_prev);
    assert(e->len[0][3] == sizeof big0 && e->data[0][3][0] == 0x41);
    assert(e->len[0][4] == sizeof big1 && e->data[0][4][0] == 0x42);
    assert(e->len[0][5] == sizeof big2 && e->data[0][5][0] == 0x43);

    // 5. Two programs on the same mesh + 8-draw cap per (mesh, program)
    MvCbuf *ep1 = NULL, *ep2 = NULL;
    mo.prev_frame = 9;
    assert(run_capture(0x200000, &pr1, 10, 512, &have_prev, &ep1));
    assert(run_capture(0x200000, &pr2, 10, 512, &have_prev, &ep2));
    assert(ep1 != NULL && ep2 != NULL && ep1 != ep2);
    for (int k = 1; k < 8; k++) {
        MvCbuf *ek = NULL;
        assert(run_capture(0x200000, &pr1, 10, 512, &have_prev, &ek));
        assert(ek != NULL);
    }
    MvCbuf *e9 = NULL;
    assert(!run_capture(0x200000, &pr1, 10, 512, &have_prev, &e9));
    assert(e9 == NULL);

    // 6. A wind draw (grass): slot 4 kept this frame's (mask bit 4 | bit 31, as mo_wind_init makes it) - never
    //    stored; last frame's are valid whatever the characters' mirror (mo.prev_frame, xm_moves) says
    g_wkeep = 1u << 4 | 1u << 31;
    memset(buf0, 0x61, sizeof buf0);
    memset(buf1, 0x62, sizeof buf1);
    memset(buf2, 0x63, sizeof buf2);
    st.ubuf[0][0] = (Range){ (uint64_t)(uintptr_t)buf0, sizeof buf0 };
    st.ubuf[0][1] = (Range){ (uint64_t)(uintptr_t)buf1, sizeof buf1 };
    st.ubuf[0][2] = (Range){ (uint64_t)(uintptr_t)buf2, sizeof buf2 };
    MvCbuf *ew = NULL;
    mo.prev_frame = 0, xm_moves = 99;  // (the mirror not last frame's: a character would have no previous)
    assert(run_capture(0x300000, &pr1, 20, 256, &have_prev, &ew));
    assert(!have_prev && ew->len[0][3] == sizeof buf0 && ew->len[0][5] == sizeof buf2);
    assert(!ew->data[0][4] || !ew->len[0][4] || ew->data[0][4][0] != 0x62);  // (slot 4 not copied: a reused entry may keep an old one, never read - objmv_capture skips wkeep's slots)
    assert(run_capture(0x300000, &pr1, 21, 256, &have_prev, &ew));
    assert(have_prev);  // (wind: no mirror condition)
    assert(ew->data[0][3][0] == 0x61 && ew->data[0][5][0] == 0x63);
    assert(!ew->data[1][4] || !ew->len[1][4] || ew->data[1][4][0] != 0x62);
    g_wkeep = 0;
    MvCbuf *ec = NULL;
    assert(run_capture(0x310000, &pr1, 21, 256, &have_prev, &ec) && !have_prev);
    assert(run_capture(0x310000, &pr1, 22, 256, &have_prev, &ec));
    assert(!have_prev);  // (a character: the mirror still not last frame's)
    xm_moves = 1;

    // 7. The shared table under pressure: frames 30 and 31 take every entry (grass draws, each its own key), so a
    //    character's new draw at 31 finds no room; at 34 those are 3 frames old and taken over
    g_wkeep = 1u << 4 | 1u << 31;
    int got = 0;
    for (uint64_t i = 0; i < 2048; i++) {
        MvCbuf *eg = NULL;
        if (run_capture(0x10000000 + i * 0x1000, &pr2, 30 + (i & 1), 256, NULL, &eg)) got++;
    }
    int used = 0;
    for (int i = 0; i < 2048; i++) used += mo_cb[i].key != 0;
    assert(used == 2048);
    g_wkeep = 0;
    MvCbuf *eh = NULL;
    assert(!run_capture(0x20000000, &pr1, 31, 256, &have_prev, &eh) && eh == NULL);  // (no room: logged)
    assert(run_capture(0x20000000, &pr1, 34, 256, &have_prev, &eh) && eh != NULL && !have_prev);
    assert(got > 2000);  // (the earlier cases' entries, still fresh at 30-31, take the rest)

    printf("PASS: objmv_cbuf realloc failure, recovery, per-draw key, wind and full-table tests\n");
    return 0;
}
'''

cc = os.environ.get('CC', 'clang')
with tempfile.TemporaryDirectory() as d:
    c = Path(d) / 'test_objmv_cbuf.c'
    exe = Path(d) / 'test_objmv_cbuf'
    c.write_text(harness)
    subprocess.run(shlex.split(cc) + ['-std=c11', '-Wall', '-Wextra', '-Werror', str(c), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
