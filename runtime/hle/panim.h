// Far people animation's bookkeeping (hle/npc_detail.c people_anim; tools/test_panim.c): the characters' animation rate
// manager holds 12 distances ({float d, float d^2, int rate}: 2 profiles x 2 tables x 3 steps) and 4 quota counts
// ({int count, int rate}). The setting scales every distance (and its square) and every count by n. Each entry keeps
// the game's own value and the exact value written over it, entry by entry: what is found there is either what was
// written (ours: left alone) or a distance the game wrote since (its own: taken as the new original, then scaled again
// from it; a square alone that differs is never taken: it is made again from the distance). The game's loader (f_7001748ba8) writes whole profiles and the quota in separate steps - one load can leave
// some entries written and others not - so a single "ours / not ours" for all of them scaled the entries it had not
// rewritten twice. Nothing here reads a value it wrote as the game's: n times n cannot build up.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct { float d, d2; int rate; } AnimStep;

#define PANIM_STEPS  12  // 2 profiles x 2 tables x 3 steps, a table's steps farther and farther
#define PANIM_QUOTAS 4   // {count, rate} of the 8 ints from +0xc8

typedef struct {
    uint64_t mgr;                 // the manager this holds the values of (0: none yet)
    float game[PANIM_STEPS];      // each distance as the game has it
    float wrote[PANIM_STEPS];     // ...and what was written over it (its square: wrote2)
    float wrote2[PANIM_STEPS];
    int gq[PANIM_QUOTAS];         // each count as the game has it, and what was written over it
    int wq[PANIM_QUOTAS];
} PanimState;

// What panim_apply did, for the caller's log.
enum {
    PANIM_INERT = 0,  // not a plausible manager (yet): nothing touched
    PANIM_ACTIVE = 1, // the values are scaled by n
    PANIM_NEW = 2,    // a first look at a manager (or one made again): its values are taken as the game's
    PANIM_ADOPT = 4,  // the game wrote some entries since the last call: they are the new originals
};

static inline bool panim_step_ok(const volatile AnimStep *s, float prev_game, bool first) {
    float d = s->d, d2 = s->d2;
    return d > 0 && d < 10000 && fabsf(d2 - d * d) <= d * d * 0.001f && s->rate >= 0 && s->rate <= 60 &&
           (first || d > prev_game);
}
static inline bool panim_quota_ok(int count, int rate) { return count >= 0 && count <= 4096 && rate >= 0 && rate <= 60; }

// Scale the manager at `mgr` (its tables t[PANIM_STEPS], its quota q[2 * PANIM_QUOTAS]) by n (>= 1; 1: the game's own).
static inline int panim_apply(PanimState *s, uint64_t mgr, volatile AnimStep *t, volatile int *q, int n) {
    int r = PANIM_ACTIVE;
    if (s->mgr != mgr) s->mgr = 0;  // (another manager: all of this was another's)
    for (int i = 0; s->mgr && i < PANIM_STEPS; i++)  // (made again, at the same address: its constructor zeroes them)
        if (t[i].d == 0 && t[i].d2 == 0 && t[i].rate == 0) s->mgr = 0;
    if (!s->mgr) {  // (a first look: every entry must be a plausible game value, or nothing is touched)
        float g[PANIM_STEPS];
        for (int i = 0; i < PANIM_STEPS; i++) {
            if (!panim_step_ok(&t[i], i % 3 ? g[i - 1] : 0, i % 3 == 0)) return PANIM_INERT;
            g[i] = t[i].d;
        }
        for (int i = 0; i < PANIM_QUOTAS; i++) if (!panim_quota_ok(q[2 * i], q[2 * i + 1])) return PANIM_INERT;
        for (int i = 0; i < PANIM_STEPS; i++) s->game[i] = s->wrote[i] = t[i].d, s->wrote2[i] = t[i].d2;
        for (int i = 0; i < PANIM_QUOTAS; i++) s->gq[i] = s->wq[i] = q[2 * i];
        s->mgr = mgr;
        r |= PANIM_NEW;
    }
    for (int i = 0; i < PANIM_STEPS; i++) {
        float d = t[i].d, d2 = t[i].d2;
        if (d != s->wrote[i]) {  // (the game wrote the distance: unless it is half written, that is its value now)
            if (!panim_step_ok(&t[i], i % 3 ? s->game[i - 1] : 0, i % 3 == 0)) continue;  // (looked at again next time)
            s->game[i] = d, r |= PANIM_ADOPT;
        }
        // (the distance is ours: a square that differs is not a new original - the distance is the scaled one, taking it
        //  would scale it twice - it is made again from the distance below, as every frame it is not the one written)
        float w = s->game[i] * (float)n, w2 = w * w;
        if (d != w || d2 != w2) t[i].d = w, t[i].d2 = w2;
        s->wrote[i] = w, s->wrote2[i] = w2;
    }
    for (int i = 0; i < PANIM_QUOTAS; i++) {
        int c = q[2 * i];
        if (c != s->wq[i]) {
            if (!panim_quota_ok(c, q[2 * i + 1])) continue;
            s->gq[i] = c, r |= PANIM_ADOPT;
        }
        int w = s->gq[i] * n;
        if (c != w) q[2 * i] = w;
        s->wq[i] = w;
    }
    return r;
}
