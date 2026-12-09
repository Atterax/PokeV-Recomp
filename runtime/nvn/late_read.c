// The late controller read's steering (see objects.c's late read comment for what the wait does and why). Steered by
// the presenting thread's time from its call returning to its next present, over the last 60: its own ~2 ms while the
// game's frame is ready when it wants it, longer by however late the frame was. The wait creeps up 0.1 ms a frame
// while their 90th percentile is within 1 ms of their median, eases 0.2 ms a frame when it's over 2 ms, and drops 2 ms
// at once for a present 3 ms over the median.
// Those judge each gap against the others, so a lateness every frame shares - the game's work steady enough that a
// wait past the frame's room makes them all late by about the same - moves the median with it and goes unseen: the
// wait crept on to LR_WAIT_MAX_NS with every frame late (tools/test_late_read.py, "regular presenter, typical work").
// So the knee too, every 30 frames (~1 s), from the median of those 30 (m): the presenting thread's own time is known
// from a block whose median the wait didn't move - it went up or down 1 ms or more and m stayed within 0.4 ms of the
// last block's -, or one with no wait at all (then nothing of the gap is the wait's); each such block moves it a
// quarter of the way (a median of 30 still wanders a few tenths of a ms), one 1 ms under it all the way. A player's
// route changes it: a longer own time first reads as lateness, the wait comes down, m doesn't follow - and that is
// the new one. A median more than 0.8 ms over it is the frame's lateness: the wait comes down by that and 1 ms more. Not known, a median that went up with the wait by at least half as much (and 0.5 ms) is the same: the wait goes
// back to the last block's less 1 ms. Either way it creeps no higher than that for 300 frames. A frame that always
// fits shows neither: there the wait stays at LR_WAIT_MAX_NS (a loading screen's).
#include "late_read.h"
#include <stdlib.h>
#include <string.h>

static int u64cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

void lr_reset(LrSteer *s) { s->n = 0, s->blk = 0, s->blk_p50 = 0, s->own = 0; }

int64_t lr_step(LrSteer *s, uint64_t gap, int *what) {
    int did = LR_HOLD;
    int64_t w = s->wait;
    s->ring[s->at] = gap, s->at = (s->at + 1) % 60;
    if (s->n < 60) s->n++;
    if (s->cap_frames > 0 && --s->cap_frames == 0) s->cap = 0;
    if (s->n >= 30) {
        uint64_t v[60];
        memcpy(v, s->ring, (size_t)s->n * sizeof *v);
        qsort(v, (size_t)s->n, sizeof *v, u64cmp);
        uint64_t p50 = v[s->n / 2], p90 = v[s->n * 9 / 10];
        if (gap > p50 + 3000000) w -= 2000000, did = LR_DROP;   // (this one waited for the game's frame)
        else if (p90 > p50 + 2000000) w -= 200000, did = LR_EASE;  // (often a little late)
        else if (p90 < p50 + 1000000 && (!s->cap || w + 100000 <= s->cap)) w += 100000, did = LR_CREEP;  // (never: room)
    }
    if (++s->blk == 30) {  // (the knee: this block's median against the last one's)
        uint64_t v[30];
        for (int i = 0; i < 30; i++) v[i] = s->ring[(s->at + 60 - 30 + i) % 60];
        qsort(v, 30, sizeof *v, u64cmp);
        uint64_t m = v[15];
        int64_t dw = s->wait - s->blk_wait, dm = s->blk_p50 ? (int64_t)m - (int64_t)s->blk_p50 : 0;
        if (s->own && m + 1000000 < s->own) s->own = m;
        else if (s->wait == 0 || (s->blk_p50 && (dw >= 1000000 || dw <= -1000000) && dm < 400000 && dm > -400000))
            s->own = s->own ? (3 * s->own + m) / 4 : m;  // (the wait didn't move it: the presenting thread's own time)
        int64_t late = s->own ? (int64_t)m - (int64_t)s->own : 0;
        if (s->n >= 30 && late > 800000) {  // (every frame late by about the same: past the frame's room)
            w = s->wait - late - 1000000, did = LR_KNEE;
            s->cap = w > 0 ? w : 0, s->cap_frames = 300;
        } else if (s->n >= 30 && !s->own && dw >= 1000000 && dm >= 500000 && dm * 2 >= dw) {
            w = s->blk_wait - 1000000, did = LR_KNEE;
            s->cap = w > 0 ? w : 0, s->cap_frames = 300;
        }
        s->blk = 0, s->blk_p50 = m, s->blk_wait = w < 0 ? 0 : w;
    }
    w = w < 0 ? 0 : w > LR_WAIT_MAX_NS ? LR_WAIT_MAX_NS : w;
    s->wait = w;
    if (what) *what = did;
    return w;
}
