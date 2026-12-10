// Pokémon Scarlet / Violet 4.0.0: a scripted walk that never ends at 60 fps (issue #108).
//
// The scripts' walk-to-a-point action (class C2E087D86766D9B6C; its step coroutine, method FB9EEE315620F5E73, is the
// Lua function at line 183577 of the script library, 307 instructions) moves the actor once a frame along the way it
// faces, by step = (this frame's root motion) * moveSpeedRate, but at most the remaining distance:
//   pc 175  remaining = c7A48E3FC.f38BA082F(prev.x, prev.y, prev.z, target.x, target.y, target.z)   (prev: last frame)
//   pc 212  setPosition(prev + forward * min(step, remaining))
//   pc 213  arrived when min(step, remaining) == remaining (the step reaches the target), remaining <= 0.01, or the
//           action's own timeout -> pc 226 puts the actor on the target and the action ends.
// It never aims at the target again: it walks the way the actor faces. When that is off by a little, the actor passes
// the target at a distance d: arrival then needs a step >= d. A step is one frame of root motion - at 60 fps half the
// 30 fps one. In champ_0060 (Levincia, Nemona) the rival walks 9.06 to btpos_tr_f1 facing 0.23 degrees off: she
// passed it at 0.0357 with steps of 0.031 (rot-7 log), never arrived, walked on off the ledge, out of the event's
// range, and the rotations after it never complete: the event hangs (and errors for some).
//
// Fix: arrival also when the actor has passed the target. remaining(s) = |prev(s) - target| along the straight walk
// prev(s) = prev0 + s * forward has d remaining / ds = dot(prev - target, forward) / remaining: it grows exactly when
// dot(target - prev, forward) < 0, i.e. once prev is past the target's perpendicular plane. So when this frame's
// remaining is larger than last frame's while both are close (<= ARRIVE_NEAR), the closest point lay between the two
// frames: the remaining handed to the script is made 0, which takes its own arrival path (min(step, 0) == 0 at pc
// 213 -> pc 226, or at pc 70 -> 81 in the action's other mode, whose remaining is the call at pc 34): the actor is
// put on the target, exactly as on a normal arrival. Nothing else of the action changes; a walk that arrives today
// arrives as before (its remaining only shrinks until the step reaches it).
//
// Hook (tools/sv_patches.py): 0x7000027b08, in luaD_precall's C function path just after n = f(L) (x19 = L, x24 = f,
// x22 = the C function's CallInfo, w0 = n). One compare for every other C call. LARECOMP_SV_MOVE_ARRIVAL=0: off.
#include "../rt.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DIST_FN 0x7000b41690ull   // c7A48E3FC.f38BA082F (binding table 0x70044bf9b0): |a - b| of two xyz
#define STEP_LD 183577u           // the step coroutine's linedefined
#define STEP_SIZECODE 307u
#define STEP_PC_A 34              // its remaining-distance calls: mode 1 (pcs 3..136; arrival at pc 70 -> 81)
#define STEP_PC_B 175             //   and mode 2 (pcs 137..302; arrival at pc 213 -> 226)
#define ARRIVE_NEAR 0.5           // passes farther than this from the target are left alone
#define SLOTS 32

static int env = -1;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t L; double rem, t; } slot[SLOTS];

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static uint64_t rd64(uint64_t a) { return *(const uint64_t *)(uintptr_t)a; }

void rt_sv_move_arrival(uint64_t L, uint64_t f, uint64_t ci, uint64_t n) {
    if (f != DIST_FN || (uint32_t)n != 1) return;
    if (env < 0) {
        const char *e = getenv("LARECOMP_SV_MOVE_ARRIVAL");
        env = !(e && e[0] == '0');
        LOG("[sv] scripted walk arrival when passing the target: %s\n", env ? "on" : "off (LARECOMP_SV_MOVE_ARRIVAL=0)");
    }
    if (!env) return;
    // The calling Lua frame: ci->previous, a Lua call (callstatus bit 1 clear), its closure's proto.
    uint64_t prev = rd64(ci + 0x10);
    if (!prev || (*(const uint16_t *)(uintptr_t)(prev + 0x3e) & 2)) return;
    uint64_t p = rd64(rd64(rd64(prev)) + 0x18);
    if (*(const uint32_t *)(uintptr_t)(p + 0x2c) != STEP_LD || *(const uint32_t *)(uintptr_t)(p + 0x18) != STEP_SIZECODE)
        return;
    int64_t pc = (int64_t)(rd64(prev + 0x20) - rd64(p + 0x40)) / 4 - 1;
    if (pc != STEP_PC_A && pc != STEP_PC_B) return;
    uint64_t res = rd64(L + 0x10) - 16;  // (the one result, below L->top)
    if (*(const uint8_t *)(uintptr_t)(res + 8) != 0x13) return;  // (a float)
    double rem;
    memcpy(&rem, (const void *)(uintptr_t)res, 8);
    double t = now_s();
    pthread_mutex_lock(&lock);
    int k = -1, free_k = -1, old_k = 0;
    for (int i = 0; i < SLOTS; i++) {
        if (slot[i].L == L) { k = i; break; }
        if (!slot[i].L && free_k < 0) free_k = i;
        if (slot[i].t < slot[old_k].t) old_k = i;
    }
    int passed = 0;
    double last = -1;
    if (k >= 0 && t - slot[k].t < 0.25) {  // (the same walk: its previous frame)
        last = slot[k].rem;
        passed = last <= ARRIVE_NEAR && rem <= ARRIVE_NEAR && rem > last;
    }
    if (k < 0) k = free_k >= 0 ? free_k : old_k;
    slot[k].L = L, slot[k].rem = rem, slot[k].t = t;
    if (passed) slot[k].L = 0;  // (this walk ends here)
    pthread_mutex_unlock(&lock);
    if (passed) {
        double zero = 0;
        memcpy((void *)(uintptr_t)res, &zero, 8);
        LOG("[sv] scripted walk passed its target (closest %.4f, now %.4f): arrival\n", last, rem);
    }
}
