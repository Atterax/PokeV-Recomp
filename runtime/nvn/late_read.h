// The late controller read's steering (late_read.c): how long a frame's first controller read waits, at 30 fps, from
// the presenting thread's time to each present (objects.c nvnQueuePresentTexture). Backend- and game-free, so its
// behaviour runs in tools/test_late_read.py against simulated frames.
#pragma once
#include <stdint.h>

#define LR_WAIT_MAX_NS 25000000ll  // (the wait's bound: the frame's ~33 ms less the presenting thread's and the read's own)

enum { LR_HOLD, LR_CREEP, LR_EASE, LR_DROP, LR_KNEE };  // what one present did to the wait

typedef struct {
    uint64_t ring[60];  // the presenting thread's last gaps (ns)
    int at, n;
    int64_t wait;       // ns
    // the knee (late_read.c): the last block's median gap and the wait then, and the wait the creep stops at for now
    int blk;
    uint64_t blk_p50;
    int64_t blk_wait, cap;
    int cap_frames;
    uint64_t own;  // the presenting thread's own time (a block's median the wait didn't move), 0: not known
} LrSteer;

// one present's gap (the presenting thread's time from its call returning to this present, ns): the wait after it.
// *what: LR_* (NULL: not wanted)
int64_t lr_step(LrSteer *s, uint64_t gap, int *what);
// the steering starts over (not at 30 fps, a gap it can't use): the wait kept, the gaps forgotten
void lr_reset(LrSteer *s);
