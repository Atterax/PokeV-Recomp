// Scarlet / Violet: how far town people and Pokémon keep their detailed models (F1 > People detail / Pokémon
// detail, settings npc_detail / pokemon_detail).
//
// Every person has three meshes (<name>.trmsh, _lod1, _lod2: chara/model_*), and the game swaps to the simpler ones
// by distance to the camera: the full model only within 8 m, then 15 m, then 30 m - walking up to a bench, its
// person changes model twice. Pokémon (wild and in towns) do the same at 10 / 20 / 30 m. Those distances are
// trinity_ModelLodSetting "chara_model" and "pokemon" (the field's own: 30-1500 m), loaded with the field into the
// model LOD manager. The LOD pick (f_7000b87474) compares the distance with factor[q][i] (manager + 0x90, all 1.0
// here) times the matching setting's distance i, and when the result differs from the model's cached thresholds it
// takes the new ones: a distance changed in the setting applies to every model on screen on its next pick.
//
// The manager: *(*(*(*(main+0x46d4e00)) + 0x38) + 0x50) (vtable main+0x44a00b8); its settings by name, +0x30: a
// hash map whose node list starts at +0x38 - node +0 next, +0x18 the name's chars, +0x20 its length, +0x58 three
// float distances. Each game frame (the frame clock patch, framepace.c rt_pla_frame_dt_ns) the two nodes' distances
// are set to the game's times their setting, and given back at "Game's"; a node the game wrote again (a new field
// loaded) is the game's own again. Found with a hardware read watch on the factor table (every LOD pick reads it),
// its callers' registers pointing at the settings.
//
// Pokémon Violet 4.0.0 only (runtime/game_identity.h); the manager is checked by its vtable and the node by its name
// before anything is written. LARECOMP_NPC_DETAIL=<n> / LARECOMP_POKEMON_DETAIL=<n> override the settings (1: the
// game's).
#include "../rt.h"
#include "../settings.h"
#include "panim.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define LOD_GLOBAL     0x46d4e00ull  // main + : -> -> the scene system; +0x38 -> +0x50: the model LOD manager
#define LOD_MGR_VTABLE 0x44a00b8ull  // main + : its vtable
#define LOD_MGR_FACTOR 0x90          // float[4][3]: the factors (quality level x step)
#define LOD_MGR_BYNAME 0x30          // the settings by name (a map)
#define MAP_FIRST      0x38          // its first node
#define NODE_NAME      0x18          // (chars; +0x20 the length)
#define NODE_DIST      0x58          // float[3]

static bool gptr(uint64_t p) { return p >= 0x7000000000ull && p < 0x8000000000ull && !(p & 7); }
#define G64(a) (*(volatile uint64_t *)(uintptr_t)(a))

// One named setting's distances times mul: the game's kept (a node the game wrote again is its own again), logged.
typedef struct { const char *name, *what; uint64_t node; float game[3], wrote[3], logged; } LodScale;

static void scale(uint64_t map, LodScale *t, float mul) {
    size_t len = strlen(t->name);
    uint64_t n = G64(map + MAP_FIRST), found = 0;
    for (int i = 0; i < 64 && gptr(n); i++, n = G64(n)) {
        uint64_t s = G64(n + NODE_NAME);
        if (G64(n + NODE_NAME + 8) == len && s >= 0x7000000000ull && s < 0x7fffffff00ull &&
            !memcmp((const void *)(uintptr_t)s, t->name, len)) {
            found = n;
            break;
        }
    }
    if (!found) return;
    volatile float *d = (volatile float *)(uintptr_t)(found + NODE_DIST);
    if (found != t->node || d[0] != t->wrote[0] || d[1] != t->wrote[1] || d[2] != t->wrote[2]) {  // (the game's own)
        if (!(d[0] > 0 && d[0] < d[1] && d[1] < d[2] && d[2] < 10000)) { t->node = 0; return; }  // (not distances)
        t->node = found;
        for (int i = 0; i < 3; i++) t->game[i] = t->wrote[i] = d[i];
    }
    for (int i = 0; i < 3; i++) {
        float to = t->game[i] * mul;
        if (d[i] != to) d[i] = t->wrote[i] = to;
    }
    if (t->logged != mul) {
        t->logged = mul;
        LOG("[npc] %s detail distances: %g / %g / %g m before World detail's factor (the game's: %g / %g / %g)\n", t->what, t->game[0] * mul,
            t->game[1] * mul, t->game[2] * mul, t->game[0], t->game[1], t->game[2]);
    }
}

static int mul_of(const char *env_name, int *env, int setting) {
    if (*env == -2) { const char *e = getenv(env_name); *env = e ? atoi(e) : -1; }
    int mul = *env >= 0 ? *env : setting;
    return mul < 1 ? 1 : mul > 16 ? 16 : mul;
}

// World detail (F1, settings world_detail): every model's LOD distances times n - the LOD manager's factor table
// (manager + 0x90: 4 quality levels x 3 steps, 1.0 here), which the LOD pick multiplies into every setting's
// distances (the field's 20-1500 m, buildings', rocks'...). The people's and Pokémon's own settings are divided by it,
// so that People detail / Pokémon detail stay what they say. Trees, bushes and rocks drawn in batches (instanced)
// pick their LODs on the GPU instead: exec.c translate_compute (rt_sv_world_detail) divides that pass's distance.
int rt_sv_world_detail(void) {  // (the highest part's level: settings_world_sync)
    static int env = -2;
    return mul_of("LARECOMP_WORLD_DETAIL", &env, g_settings.world_detail);
}
// The level the game's memory was sized for: World detail as it was at start (kernel.c extra_memory, hle/heaps.c's
// small-object allocator and range pool, all set once at boot). Streaming farther than that would run them out - a
// fast travel at 4x on the game's sizes crashed - so a higher level chosen in game applies from the next start.
int rt_sv_world_detail_boot(void) {
    static int boot;
    if (!boot) boot = rt_sv_world_detail();
    return boot;
}
// A World detail part's level, at most the boot level (the memory the game got): LOD (models' LOD distances),
// INSTANCED (trees, bushes, rocks: exec.c), TERRAIN (the detailed land's streaming distance), STANDINS (the far land
// stand-ins and the objects and groups streaming their pieces in: clod_thread), BUILDINGS (the far view's buildings
// among those objects: clod_thread far_object). Each part is a setting of its own (F1, world_detail_far_objects /
// _land / _models / _trees / _buildings): they cost very differently - on the game's threads at 3x in a town, the far
// objects (buildings then included) ~4 ms a frame of their CPU, the land ~2.5, the models ~0.9, the trees next to
// nothing (2026-12-01) - and all four at 3x were what kept a player's tour under 60 fps. LARECOMP_WORLD_DETAIL=<n>:
// every part at n; LARECOMP_WORLD_<part>=0: that one at the game's (to bisect a visual problem).
int rt_sv_world_part(const char *part) {
    char name[48];
    snprintf(name, sizeof name, "LARECOMP_WORLD_%s", part);
    const char *e = getenv(name);
    static const char *const parts[5] = {"STANDINS", "TERRAIN", "LOD", "INSTANCED", "BUILDINGS"};
    int own = 1;
    for (int i = 0; i < 5; i++) if (!strcmp(part, parts[i])) own = g_settings.world_parts[i];
    if (getenv("LARECOMP_WORLD_DETAIL")) own = rt_sv_world_detail();
    int n = own < 1 ? 1 : own > 16 ? 16 : own, boot = rt_sv_world_detail_boot();
    return e && atoi(e) == 0 ? 1 : n < boot ? n : boot;
}

// ...and the detailed land's distance. trinity_TerrainStreamingSetting (a resident scene, loaded at boot: 150 / 350 /
// 3300 / 150 / 800) is copied into an object the game's global main+0x4763b60 points at (vtable main+0x44a71a0,
// the five floats from +0x58); its fifth, 800 m, is how far the land's detailed pieces are streamed in - past it the
// hills and cliffs are their far stand-ins. Times n (3x: about 20% more draws at the Mesagoza lookout, 60 fps; the
// other four change nothing seen). Written from the first frames, before the field streams in; "Game's" puts 800
// back (for what streams in from then on).
#define TERRAIN_GLOBAL 0x4763b60ull
#define TERRAIN_VTABLE 0x44a71a0ull
#define TERRAIN_DIST   0x68
static void terrain_distance(int world) {
    static uint64_t obj;
    static float game, wrote;
    Module *m = &g_modules[0];
    if (TERRAIN_GLOBAL + 8 > m->data_off + m->data_size) return;
    uint64_t o = G64(m->base + TERRAIN_GLOBAL);
    if (!gptr(o) || G64(o) != m->base + TERRAIN_VTABLE) return;
    volatile float *d = (volatile float *)(uintptr_t)(o + TERRAIN_DIST);
    if (o != obj || *d != wrote) {  // (a new object, or the game wrote it again: the game's)
        if (!(*d > 10 && *d < 100000)) { obj = 0; return; }
        obj = o;
        game = wrote = *d;
    }
    float to = game * (float)world;
    if (*d != to) {
        *d = wrote = to;
        LOG("[npc] world detail: detailed land streamed within %g m (the game's %g)\n", to, game);
    }
}

// ...and the land's merged far stand-ins (trinity_CombineLODEntity: a hill's or cliff's pieces drawn as one simple
// model from 240-500 m on, by entity; vtable main+0x44a2ed8, {d^2, (d - 20)^2} at +0x808: back to the stand-in past d,
// to its pieces within d - 20 - read whenever its state is taken: changed, it shows at once). Times n, together with
// what brings their pieces that far:
// - the field's grid streaming groups (trinity_GridStreamingGroup, vtable main+0x44a4790, {load, unload} at +0x130,
//   read every frame: _s 220 m, _m 660, _l 1870, _xl 3135, _xxl 6110; not people / events / sounds, 95-120 m) load
//   the terrain tiles' scenes (ter_XX_YY_streaming_m...) that hold the pieces, and
// - each scene object of a group keeps itself shown only within its group's own object streaming settings (an
//   object's +0x6f8 points at them: {550, 605, 660, 715} for _m, steps of 55 m, then a 1 - read every frame). Past
//   them a piece hides although its tile is in: with only the stand-in pushed out it hid over nothing - a cliff south
//   of Mesagoza at 640 m left the bare ground under it showing in stripes. An object also copies the settings' last
//   value (715 m) to its +0x72c when it's made (0x7000d5af00: the largest of its streaming states'), and past that
//   it stops updating them at all (0x7000c3e478) - so the ones made before the settings were scaled, the tiles in at
//   the field's first load, stayed out past 715 m (the rocks below the peak east of that desert went missing at 4x).
//   Those are found by their +0x6f8 (a known settings block) and their +0x72c scaled the same.
//   The settings are shared, though: a medium group's block (715 m) is the one of every house, fence, shop, torch,
//   waterfall and sound emitter of the field - over 8000 objects at once in a Violet town - and times 4 the game kept
//   them all past 2.8 km: ~5-8 fps at World detail 4x in a town where nothing of it showed. So the small and medium
//   groups' blocks (below 1 km) stay the game's, and only the objects the far view is made of point at a private copy
//   times n (hle_alloc, the block's 0x80 bytes around it, read by the game as its own): what is seen of them - their
//   models (buildings, land, rocks), the field's scenes (terrain tiles, the far land plates: the mountains on the
//   horizon, towns, cities) and the environment lights (a city's lit windows) - known by their kind, a known vtable at
//   a fixed distance before the block pointer (no other word that happens to hold a block's address is touched). Their
//   collisions, animations, effects and sounds stay at the game's distance. The large groups' blocks (1.9 km and up:
//   few objects, big ones) are scaled as a whole. A Violet town at 4x: 49-55 -> ~58.5 fps; the lookout over Mesagoza
//   (the academy, the city's lit windows, the far mountains as before): 52.6 -> 56-58.
//   LARECOMP_WORLD_OBJECTS=all: every object farther (as before).
// All of them times n (at 4x the desert south of Mesagoza keeps every cliff and the marked rock is detailed - before,
// it stayed blurry; that much more drawn costs fps there: 55 at 4x, 58 at 3x, 60 before). A stand-in still never
// switches past its pieces' group load distance less 160 m (the game's own margin: a 1 km terrain tile's pieces lie that far past its
// stand-in's centre), its group known from the name it gives ({hash, name, length, group} at +0x810's first element:
// "ter_04_02_streaming_m", Mesagoza's "c01_both_01_field_streaming_m"...: _s 220 m, _m 660...).
//
// None of these have a list of their own to follow (the scene's tables mix them with everything else), so a
// low-priority thread looks for them in all writable guest memory (kernel_data_regions; read with self_read -
// ReadProcessMemory / process_vm_readv, which never fault if the game unmaps it meanwhile): back to back when the field first loads and for 20 s after the
// GlobalHeap grows by 64 MB at once (fast travel, a new area; 4 a second then - streaming farther, the heap keeps
// growing in steps and back-to-back passes took 45% of a core), every 2 s otherwise. A pass writes the groups first,
// then the settings, then the stand-ins (after what they rely on). Every value is written only while it still holds
// what was read or last written; the game's own are kept by address and put back at "Game's". Off:
// LARECOMP_WORLD_STANDINS=0.
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif
#include <pthread.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#include "../platform.h"
int kernel_data_regions(uint64_t *addr, uint64_t *size, int max);
// n bytes of this process's memory at a into `to` without faulting (false: not all of it readable); *got: how many
// (platform.h plat_self_read)
static bool self_read(uint64_t a, void *to, size_t n, size_t *got) { return plat_self_read(a, to, n, got); }
static bool rpm(uint64_t a, void *to, size_t n) {
    size_t got;
    return self_read(a, to, n, &got);
}
static uint64_t clod_ms(void) { return plat_now_ns() / 1000000; }
static void clod_sleep(unsigned ms) {
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
}
#define CLOD_VTABLE 0x44a2ed8ull
#define CLOD_DIST   0x808
#define GSG_VTABLE  0x44a4790ull
#define GSG_DIST    0x130
typedef struct { uint64_t at, game, wrote; } ClodSeen;
static ClodSeen clod_seen[16384];  // (open addressing by address; stale entries are checked by value)

static ClodSeen *clod_slot(uint64_t at) {
    uint32_t h = (uint32_t)((at >> 4) * 0x9E3779B1u) & 16383;
    for (int i = 0; i < 64; i++, h = (h + 1) & 16383)
        if (clod_seen[h].at == at || !clod_seen[h].at) return &clod_seen[h];
    return &clod_seen[h];  // (full around here: reuse)
}

// The game's pair at `at` (holding `pair` when read; kept: a new one, or one the game wrote again). False: not one
// (`ok` says what one looks like).
static ClodSeen *pair_game(uint64_t at, uint64_t pair, bool (*ok)(const float *)) {
    float d[2];
    memcpy(d, &pair, 8);
    ClodSeen *s = clod_slot(at);
    if (!(s->at == at && pair == s->wrote)) {
        if (!ok(d)) return NULL;
        s->at = at;
        s->game = s->wrote = pair;
    }
    return s;
}
static void pair_write(ClodSeen *s, uint64_t pair, float k) {
    float g[2];
    memcpy(g, &s->game, 8);
    float w[2] = {g[0] * k, g[1] * k};
    uint64_t to;
    memcpy(&to, w, 8);
    if (to != pair && __sync_bool_compare_and_swap((volatile uint64_t *)(uintptr_t)s->at, pair, to)) s->wrote = to;
}
static bool clod_ok(const float *d) { return d[0] > d[1] && d[1] > 100 && d[0] < 4.0e8f; }  // ({d^2, (d - 20)^2})
static bool group_ok(const float *d) { return d[0] >= 200 && d[1] > d[0] && d[1] < 20000; }  // (not people's...)

// A group's object streaming settings at `at` ({a, a + s, a + 2s, a + 3s} in whole metres, then 1, as read into `f`):
// the game's times n. True: some of the field's (shown within 200 m or more).
typedef struct { uint64_t at; float game[4], wrote[4]; } SetSeen;
static SetSeen set_seen[4096];
static int set_n;
static SetSeen *settings_game(uint64_t at, const float *f) {
    SetSeen *s = NULL;
    for (int i = 0; i < set_n && !s; i++)
        if (set_seen[i].at == at) s = &set_seen[i];
    if (!s || memcmp(f, s->wrote, 16)) {  // (new, or the game wrote it again: the game's)
        float st = f[1] - f[0];
        if (!(f[0] > 0 && f[0] == (float)(int)f[0] && st >= 10 && st <= 200 && f[2] - f[1] == st && f[3] - f[2] == st &&
              f[2] >= 200 && f[3] < 20000))
            return NULL;
        if (!s) {
            if (set_n >= 4096) return NULL;
            s = &set_seen[set_n++];
        }
        s->at = at;
        memcpy(s->game, f, 16);
        memcpy(s->wrote, f, 16);
    }
    return s;
}
// The known settings blocks by address (an object's +0x6f8 is one of them): set_seen's index + 1, 0 none.
static uint64_t set_key[4096];
static int set_val[4096];
static void set_index(void) {
    memset(set_key, 0, sizeof set_key);
    for (int i = 0; i < set_n; i++) {
        uint32_t h = (uint32_t)((set_seen[i].at >> 4) * 0x9E3779B1u) & 4095;
        while (set_key[h]) h = (h + 1) & 4095;
        set_key[h] = set_seen[i].at, set_val[h] = i + 1;
    }
}
static int set_find(uint64_t at) {
    if (!set_n) return 0;
    for (uint32_t h = (uint32_t)((at >> 4) * 0x9E3779B1u) & 4095; set_key[h]; h = (h + 1) & 4095)
        if (set_key[h] == at) return set_val[h];
    return 0;
}
// An object's own copy of its settings' last value (`v` read at `at`): the game's (the settings' own) times n.
static bool object_reach(uint64_t at, float v, const SetSeen *s, int n) {
    float g = s->game[3], m = v / g;
    if (!(m >= 1 && m <= 16 && m == (float)(int)m && v == g * m)) return false;  // (another state's: not ours)
    float to = g * (float)n;
    uint32_t from_u, to_u;
    memcpy(&from_u, &v, 4);
    memcpy(&to_u, &to, 4);
    if (to != v) __sync_bool_compare_and_swap((volatile uint32_t *)(uintptr_t)at, from_u, to_u);
    return true;
}
static void settings_write(SetSeen *s, const float *f, float k) {
    float w[4];
    for (int i = 0; i < 4; i++) w[i] = s->game[i] * k;
    if (!memcmp(w, f, 16)) return;
    volatile float *d = (volatile float *)(uintptr_t)s->at;
    if (w[3] >= f[3]) d[3] = w[3], d[2] = w[2], d[1] = w[1], d[0] = w[0];  // (farther: the far end first,
    else d[0] = w[0], d[1] = w[1], d[2] = w[2], d[3] = w[3];               //  nearer: the near end first)
    memcpy(s->wrote, w, 16);
}

// Its pieces' group load distance, from the name it gives (0: none known - the stand-in stays at the game's).
static float pieces_load(uint64_t entity) {
    uint64_t e0 = 0, name = 0, len = 0;
    char nm[64] = {0};
    if (!rpm(entity + CLOD_DIST + 8, &e0, 8) || !gptr(e0) || !rpm(e0 + 8, &name, 8) || !rpm(e0 + 16, &len, 8) || !len ||
        len >= sizeof nm || !rpm(name, nm, len))
        return 0;
    const char *k = strstr(nm, "streaming_");
    if (!k) return 0;
    k += 10;
    return !strcmp(k, "s") ? 220 : !strcmp(k, "m") ? 660 : !strcmp(k, "l") ? 1870 : !strcmp(k, "xl") ? 3135
         : !strcmp(k, "xxl") ? 6110 : 0;
}

// The far view's objects (see above): what is seen of an object whose block pointer is at `f` - its kind, a known vtable
// at a fixed distance before the pointer (model components keep two pointers, at +0x38 / +0x30 from their vtable).
// `cls`: whose level it takes (far_object, below) - FAR_BY_NAME the name's (far_building), FAR_BUILDING a city's lit
// windows whatever their name, FAR_SCENE the scenes and their streaming records: they hold land and buildings alike, and
// a scene kept nearer than its pieces hid the farther ones with it (a city's land, the far buildings of a terrain tile),
// so they go as far as the farther of the two.
enum { FAR_NO, FAR_LAND, FAR_BUILDING, FAR_SCENE, FAR_BY_NAME };
static const struct { uint32_t vt, off; int cls; } far_kinds[] = {
    {0x44a0340, 0xf0, FAR_BY_NAME},                                 // the field's scene objects (with their position)
    {0x44a1f38, 0x38, FAR_BY_NAME}, {0x44a1f38, 0x30, FAR_BY_NAME},  // model components: buildings, land, rocks, plants...
    {0x44a2ba0, 0x38, FAR_SCENE}, {0x44a2ba0, 0x30, FAR_SCENE},      // the field's scenes: terrain tiles, the far land
                                                                     // plates, towns, cities
    {0x44a1058, 0x310, FAR_SCENE},                                   // their streaming records
    {0x44a1fd8, 0x38, FAR_BUILDING}, {0x44a1fd8, 0x30, FAR_BUILDING}, // field environment lights (env/fel: lit windows)
};
// Its name: the components' at f-0x28 (their second block pointer's at f-0x20), the scene objects' at f-0x388, the
// streaming records' at f-0x2b8 - the first of them that reads as one ("" if none: unnamed ones, a few in a hundred).
static void far_name(uint64_t f, char *t, size_t n) {
    static const int at[4] = {0x28, 0x20, 0x388, 0x2b8};
    for (int k = 0; k < 4; k++) {
        uint64_t p = 0;
        memset(t, 0, n);
        if (!rpm(f - at[k], &p, 8) || (p >> 36) != 7 || !rpm(p, t, n - 1)) continue;
        for (size_t j = 0; j < n && t[j]; j++) if (t[j] < 32 || t[j] > 126) { t[j] = 0; break; }
        if (t[0] >= 'A' && t[0] <= 'z' && strlen(t) >= 3) return;
    }
    t[0] = 0;
}
// A name a building's (World detail: far buildings, a setting of its own). At a lookout over Mesagoza (2026-12-01) the
// far view's ~7500 objects named themselves plainly: man-made ones "objects_un_..." (houses, c01newcity1building..,
// tallbuilding, academy, gym, shops, fences, pots, street lights), the land "ground_un_region.._cliff.." /
// "ground_un_rock..", plants "plants_un_..". With the land stay the rocks and cliffs named as objects
// ("objects_un_nushi_a_w09_rock_large01", "objects_un_a_w23_world_cliff01") and the ruins out in the wild
// ("objects_un_ruin01_tower02_area21", "objects_un_plan_ruin01_..": the terrain tiles' stand-ins stand in for them).
// The stand-ins' pieces are named so too, after a prefix ("ins_clod_far001_objects_un_t04house01_shop_000_X00_Z00",
// "SceneObject_objects_un_gym01_01"). The two halves cost about the same there at 4x (the game's threads 4.0 / 4.8 ms
// a frame), and each alone held 59-60 fps, both 53-59.
static bool name_building(const char *n) {
    const char *o = strstr(n, "objects_");
    if (!o || strstr(n, "ground_") == n) return false;
    return !strstr(o, "_a_w") && !strstr(o, "_nushi_") && !strstr(o, "cliff") && !strstr(o, "_rock") && !strstr(o, "ruin");
}
// A far-view object's class by its name: the buildings', the land's (its families: "ground_", "plants_", the ruins,
// rocks and cliffs) or, for anything else, the higher of the two: the groups' parents among the scene objects are named
// "SceneObject", "t07"... (Mesagoza's academy gone with buildings 4x and the rest at the game's while its parent was
// taken for land: 2026-12-01), the rest waterfalls, signs, effects, event spots, unnamed ones (~1 in 8 of that view).
static int name_class(const char *n) {
    if (!n[0]) return FAR_SCENE;
    if (name_building(n)) return FAR_BUILDING;
    if (strstr(n, "ground_") || strstr(n, "plants_") || strstr(n, "ruin") || strstr(n, "cliff") || strstr(n, "_rock") ||
        strstr(n, "_a_w") || strstr(n, "_nushi_"))
        return FAR_LAND;
    return FAR_SCENE;
}
// (what far_object says: FAR_NO not the far view's, else whose level: the far objects', the buildings', both's higher)
static int far_object_read(uint64_t f, const uint64_t *w) {  // (w: the 0x390 bytes before f, read at once)
    uint64_t base = g_modules[0].base;
    for (size_t i = 0; i < sizeof far_kinds / sizeof far_kinds[0]; i++)
        if (w[(0x390 - far_kinds[i].off) / 8] == base + far_kinds[i].vt) {
            if (far_kinds[i].cls != FAR_BY_NAME) return far_kinds[i].cls;
            char t[96];
            far_name(f, t, sizeof t);
            return name_class(t);
        }
    return FAR_NO;
}
// A land stand-in's (CLOD entity at e) pieces' class: its piece list (+0x880 / +0x888, 0x28 a piece, the name's pointer
// at +0x10) - a terrain tile's are the land ("ground_un_region01_cliff52_03"; in 3 of 184 there, a gym or a house), a
// town's or a city's buildings (6 of 48 cliffs). A stand-in switched past its pieces' reach left a hole there - Mesagoza
// gone with the buildings at the game's and the rest at 4x, a tile's cliffs with the opposite (2026-12-01) - so it
// switches at its pieces' level, at the lower of the two if they are both or unnamed. Decided once per entity.
static int clod_class(uint64_t e) {
    static struct { uint64_t e, list; int cls; } seen[1024];
    uint64_t b = 0, en = 0;
    if (!rpm(e + 0x880, &b, 8) || !rpm(e + 0x888, &en, 8)) return FAR_NO;
    uint32_t h = (uint32_t)((e >> 4) * 0x9E3779B1u) >> 22;
    if (seen[h].e == e && seen[h].list == b) return seen[h].cls;
    int land = 0, bld = 0;
    for (uint64_t p = b; gptr(b) && p < en && p < b + 0x28 * 512; p += 0x28) {
        uint64_t np = 0;
        char t[96] = {0};
        if (!rpm(p + 0x10, &np, 8) || (np >> 36) != 7 || !rpm(np, t, sizeof t - 1)) continue;
        for (size_t j = 0; j < sizeof t && t[j]; j++) if (t[j] < 32 || t[j] > 126) { t[j] = 0; break; }
        if (strlen(t) < 3) continue;
        if (name_building(t)) bld++; else land++;
    }
    int r = bld && !land ? FAR_BUILDING : land && !bld ? FAR_LAND : FAR_NO;  // (FAR_NO here: the lower level)
    seen[h].e = e, seen[h].list = b, seen[h].cls = r;
    return r;
}
// Decided before, by the object's address and the words its kind hangs on (a new object there decides again): most of
// a pass's objects are the same as the last pass's (and the name is read only on a new one).
static struct { uint64_t f, k1, k2; int cls; } far_seen[65536];
static int far_object(uint64_t f) {
    uint64_t w[0x390 / 8];
    if (f < 0x390 || !rpm(f - 0x390, w, sizeof w)) return FAR_NO;
    uint64_t k1 = w[(0x390 - 0x38) / 8] ^ w[(0x390 - 0xf0) / 8] ^ w[(0x390 - 0x310) / 8], k2 = w[(0x390 - 0x30) / 8];
    uint32_t h = (uint32_t)((f >> 3) * 0x9E3779B1u) >> 16;
    if (far_seen[h].f == f && far_seen[h].k1 == k1 && far_seen[h].k2 == k2) return far_seen[h].cls;
    int r = far_object_read(f, w);
    far_seen[h].f = f, far_seen[h].k1 = k1, far_seen[h].k2 = k2, far_seen[h].cls = r;
    return r;
}
// The private copies of the small and medium groups' blocks (by the block's address, its game values and whose: the far
// objects' or the buildings', each at its own level), and which object blocks pointed at a copy (by address: they are
// put back at "Game's").
typedef struct { uint64_t orig, copy; float game[4]; int cls; } FarCopy;
static FarCopy far_copy[256];
static int far_ncopy;
static uint64_t copy_key[512];
static int copy_val[512];
static int copy_find(uint64_t a) {
    for (uint32_t h = (uint32_t)((a >> 4) * 0x9E3779B1u) & 511; copy_key[h]; h = (h + 1) & 511)
        if (copy_key[h] == a) return copy_val[h];
    return 0;
}
static FarCopy *copy_of(const SetSeen *s, int n, int cls) {
    for (int k = 0; k < far_ncopy; k++)
        if (far_copy[k].orig == s->at && far_copy[k].cls == cls && !memcmp(far_copy[k].game, s->game, 16)) return &far_copy[k];
    if (far_ncopy >= 256) return NULL;
    uint8_t *mem = hle_alloc(0x80);
    if (!rpm(s->at - 0x20, mem, 0x80)) return NULL;  // (the copy stays allocated: hle_alloc's are never freed)
    FarCopy *c = &far_copy[far_ncopy++];
    c->orig = s->at, c->copy = (uint64_t)(uintptr_t)(mem + 0x20), c->cls = cls;
    memcpy(c->game, s->game, 16);
    for (int i = 0; i < 4; i++) ((float *)(mem + 0x20))[i] = s->game[i] * (float)n;
    uint32_t h = (uint32_t)((c->copy >> 4) * 0x9E3779B1u) & 511;
    while (copy_key[h]) h = (h + 1) & 511;
    copy_key[h] = c->copy, copy_val[h] = far_ncopy;
    return c;
}

static volatile bool clod_hurry;  // (the game thread: a field is loading - look back to back for a while)

// (clod_thread) Which of the 4 words at p the scan looks at: a word that may be a guest pointer (the settings blocks,
// the vtables: 0x7_xxxx_xxxx) or one two words before a 32-bit 1 (a settings block's floats). The rest - nearly all of
// the ~4.6 GB in a town - is passed over 4 words at a time: word by word it was ~0.8 s of a ~1.3 s scan, a core's
// thread nearly always busy while a field streams in, ~1 fps at World detail 4x. Reads p[0..48).
#if defined(__x86_64__) || defined(_M_X64)
__attribute__((target("avx2"))) static inline unsigned clod_block(const uint8_t *p) {
    __m256i w = _mm256_loadu_si256((const __m256i *)p), w2 = _mm256_loadu_si256((const __m256i *)(p + 16));
    __m256i ptr = _mm256_cmpeq_epi64(_mm256_srli_epi64(w, 36), _mm256_set1_epi64x(7));
    __m256i one = _mm256_cmpeq_epi64(_mm256_and_si256(w2, _mm256_set1_epi64x(0xffffffff)), _mm256_set1_epi64x(1));
    return (unsigned)_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_or_si256(ptr, one)));
}
#else
static inline unsigned clod_block(const uint8_t *p) {
    unsigned m = 0;
    for (int k = 0; k < 4; k++) {
        uint64_t w, w2;
        memcpy(&w, p + k * 8, 8);
        memcpy(&w2, p + 16 + k * 8, 8);
        if ((w >> 36) == 7 || (uint32_t)w2 == 1) m |= 1u << k;
    }
    return m;
}
#endif

static void *clod_thread(void *unused) {
    { extern void plat_thread_name(const char *); plat_thread_name("npc detail"); }  // (the "[pc]" log line's busiest threads)
    (void)unused;
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#else
    if (nice(19) == -1) {}  // (Linux: this thread only)
#endif
    static uint8_t buf[(1 << 20) + 0x810];
    static uint64_t ra[1024], rs[1024];
    static struct { uint64_t at, pair; float load; } cand[8192], grp[1024];
    static struct { uint64_t at; float f[4]; } set[4096];
    static struct { uint64_t at; float v; int set; } obj[65536], cobj[65536];
    uint64_t fast_until = 0;
    int logged = -1, last_n = -1, nlog = 0;
    for (;;) {
        // The rest before a pass. A pass reads the ~4.6 GB of guest data (~0.55-0.85 s), and back to back - every 250 ms
        // for 20 s after each field load, which on a walk through the map is nearly all the time - it took the memory
        // bandwidth and the shared cache from the render thread and the shadow workers: a draw 2.83 -> 3.0-3.2 us in a
        // town (3.4-4.0 in a player's tour), and the game's own threads with them. Now two passes come 250 ms apart
        // after a load, as before (a new load cuts a rest short), but between loads within those 20 s a pass rests
        // three times its own length (at most a quarter of the time reading: 2.9 us a draw). LARECOMP_CLOD_PACE=0:
        // every 250 ms as before.
        static int pace = -1;
        if (pace < 0) pace = !getenv("LARECOMP_CLOD_PACE") || atoi(getenv("LARECOMP_CLOD_PACE")) != 0;
        static uint64_t pass_ms;
        static int fresh;  // (passes still to come 250 ms apart: two after each load - what it brings in is found at once)
        if (clod_hurry) { clod_hurry = false; fast_until = clod_ms() + 20000; fresh = 2; }
        uint64_t rest = clod_ms() < fast_until ? 250 : 2000;
        if (pace && rest == 250 && !fresh && pass_ms * 3 > rest) rest = pass_ms * 3;
        for (uint64_t t0 = clod_ms(), el; (el = clod_ms() - t0) < rest;) {  // (in slices: a load cuts a long rest short)
            if (pace && clod_hurry && el >= 250) break;
            clod_sleep(rest - el < 50 ? (unsigned)(rest - el) : 50);
        }
        if (clod_hurry) { clod_hurry = false; fast_until = clod_ms() + 20000; fresh = 2; }
        if (fresh > 0) fresh--;
        uint64_t pass_t0 = clod_ms();
        // The far objects' level and the far buildings' (by FAR_* class): each far-view object and land stand-in at its
        // own; what both rely on (the field's groups, the large settings blocks, the scenes) at the higher.
        int lv[4] = {1, rt_sv_world_part("STANDINS"), rt_sv_world_part("BUILDINGS"), 1};
        lv[FAR_SCENE] = lv[FAR_LAND] > lv[FAR_BUILDING] ? lv[FAR_LAND] : lv[FAR_BUILDING];
        int world = lv[FAR_SCENE], nr = kernel_data_regions(ra, rs, 1024), nc = 0, ng = 0, ns = 0, no = 0, n = 0;
        int nco = 0;
        static int all = -1;  // (LARECOMP_WORLD_OBJECTS=all: every object of the field farther, as before)
        if (all < 0) all = getenv("LARECOMP_WORLD_OBJECTS") && !strcmp(getenv("LARECOMP_WORLD_OBJECTS"), "all");
        uint64_t vt = g_modules[0].base + CLOD_VTABLE, vt_gsg = g_modules[0].base + GSG_VTABLE;
        bool block = (vt >> 36) == 7 && (vt_gsg >> 36) == 7;  // (clod_block's pointer test covers the vtables)
        for (int r = 0; r < nr; r++)
            for (uint64_t c = ra[r], end = ra[r] + rs[r]; c < end; c += 1 << 20) {
                size_t want = end - c < sizeof buf ? end - c : sizeof buf, got = 0;
                if (!self_read(c, buf, want, &got) || got < 0x810) continue;
                size_t last = got - 0x810 < (1 << 20) - 8 ? got - 0x810 : (1 << 20) - 8;  // (the last word looked at)
                for (size_t i0 = 0; i0 <= last; i0 += 32)
                for (unsigned m = block ? clod_block(buf + i0) : 15; m; m &= m - 1) {
                    size_t i = i0 + 8 * (size_t)__builtin_ctz(m);
                    if (i > last) break;
                    uint64_t q = *(uint64_t *)(buf + i);
                    int si = (q >> 36) == 7 && !(q & 15) ? set_find(q) : 0, ci = si || !far_ncopy ? 0 : copy_find(q);
                    if (ci) {  // (an object already pointing at a private copy)
                        if (nco < 65536) {
                            cobj[nco].at = c + i + 0x34, cobj[nco].set = ci - 1;
                            memcpy(&cobj[nco++].v, buf + i + 0x34, 4);
                        }
                    } else if (si) {  // (an object's +0x6f8: its +0x72c)
                        if (no < 65536) {
                            obj[no].at = c + i + 0x34, obj[no].set = si - 1;
                            memcpy(&obj[no++].v, buf + i + 0x34, 4);
                        }
                    } else if (q == vt) {
                        if (nc < 8192) cand[nc].at = c + i + CLOD_DIST, cand[nc].pair = *(uint64_t *)(buf + i + CLOD_DIST),
                            cand[nc++].load = pieces_load(c + i);
                    } else if (q == vt_gsg) {
                        if (ng < 1024) grp[ng].at = c + i + GSG_DIST, grp[ng++].pair = *(uint64_t *)(buf + i + GSG_DIST);
                    } else if (*(uint32_t *)(buf + i + 16) == 1 && (q >> 32) > (q & 0xffffffffu) &&
                               (q & 0xffffffffu) >= 0x3f800000u && ns < 4096 &&  // (two rising floats, then ... 1)
                               !copy_find(c + i) &&  // (not one of the private copies)
                               settings_game(c + i, (const float *)(buf + i))) {
                        set[ns].at = c + i;
                        memcpy(set[ns++].f, buf + i, 16);
                    }
                }
            }
        // Groups, then settings, then stand-ins.
        int gn = 0, sn = 0;
        for (int i = 0; i < ng; i++) {
            ClodSeen *s = pair_game(grp[i].at, grp[i].pair, group_ok);
            if (!s) continue;
            pair_write(s, grp[i].pair, (float)world);
            gn++;
        }
        for (int i = 0; i < ns; i++) {
            SetSeen *s = settings_game(set[i].at, set[i].f);
            if (!s) continue;
            settings_write(s, set[i].f, all || s->game[3] >= 1000 ? (float)world : 1.0f);
            sn++;
        }
        int on = 0;
        int nfar = 0, nbld = 0;
        for (int i = 0; i < no; i++) {
            SetSeen *ss = &set_seen[obj[i].set];
            uint64_t f = obj[i].at - 0x34;
            int k = world;
            if (!all && ss->game[3] < 1000) {  // (a small or medium group's: only the far view's objects, on a copy)
                FarCopy *cp;
                int cl = world > 1 ? far_object(f) : FAR_NO;
                k = 1;
                if (cl != FAR_NO && lv[cl] > 1 && (cp = copy_of(ss, lv[cl], cl)) &&
                    __sync_bool_compare_and_swap((volatile uint64_t *)(uintptr_t)f, ss->at, cp->copy))
                    k = lv[cl], nfar++, nbld += cl == FAR_BUILDING;
            }
            on += object_reach(obj[i].at, obj[i].v, ss, k);
        }
        for (int i = 0; i < nco; i++) {  // (on a copy: back on the game's block at "Game's" (or "all"))
            FarCopy *cp = &far_copy[cobj[i].set];
            uint64_t f = cobj[i].at - 0x34;
            SetSeen g = {cp->orig, {0}, {0}};
            memcpy(g.game, cp->game, 16);
            if (lv[cp->cls] > 1 && !all) {
                on += object_reach(cobj[i].at, cobj[i].v, &g, lv[cp->cls]);
                nfar++, nbld += cp->cls == FAR_BUILDING;
                continue;
            }
            if (__sync_bool_compare_and_swap((volatile uint64_t *)(uintptr_t)f, cp->copy, cp->orig))
                object_reach(cobj[i].at, cobj[i].v, &g, 1);
        }
        for (int k = 0; k < far_ncopy; k++) {  // (the copies follow World detail: the far objects', the buildings')
            volatile float *d = (volatile float *)(uintptr_t)far_copy[k].copy;
            float m = (float)lv[far_copy[k].cls];
            if (d[3] != far_copy[k].game[3] * m) {
                if (far_copy[k].game[3] * m >= d[3]) for (int j = 3; j >= 0; j--) d[j] = far_copy[k].game[j] * m;
                else for (int j = 0; j < 4; j++) d[j] = far_copy[k].game[j] * m;
            }
        }
        pass_ms = clod_ms() - pass_t0;  // (the scan's own time: the rest between loads is three times it)
        set_index();  // (the objects' blocks, for the next pass)
        for (int i = 0; i < nc; i++) {
            ClodSeen *s = cand[i].load > 0 ? pair_game(cand[i].at, cand[i].pair, clod_ok) : NULL;
            if (!s) continue;
            int cl = clod_class(cand[i].at - CLOD_DIST);
            int sw = cl != FAR_NO ? lv[cl] : lv[FAR_LAND] < lv[FAR_BUILDING] ? lv[FAR_LAND] : lv[FAR_BUILDING];
            float g[2], cap = cand[i].load * (float)sw - 160, k = (float)sw * (float)sw;
            memcpy(g, &s->game, 8);
            if (sw <= 1) k = 1.0f;  // (at the game's: its own, the cap never under it)
            else if (g[0] * k > cap * cap) k = cap * cap > g[0] ? cap * cap / g[0] : 1.0f;
            pair_write(s, cand[i].pair, k);
            n += k > 1.0f;
        }
        if ((logged != world * 32 + lv[1] || (n != last_n && (n == 0 || last_n <= 0 || n > last_n + last_n / 4 || n < last_n - last_n / 4))) &&
            nlog++ < 40)
            LOG("[npc] world detail: %d of %d far land stand-ins switch farther (up to x%d), with %d field streaming groups "
                "and %d object streaming settings (%d objects, %d of the far view: %d buildings' at x%d, the rest x%d)\n",
                n, nc, world, gn, sn, on, nfar, nbld, lv[2], lv[1]);
        logged = world * 32 + lv[1], last_n = n;
    }
    return 0;
}

// Far people animation (F1, settings people_anim_distance): how far town people (and the Pokémon walking with them,
// the same manager's) animate at full rate. Their animation is updated less often by distance to the camera, from the
// game's CharaAnimationInterval table (world/data/field/chara_animation_interval): on the field every frame within
// 24 m (or 32 m), then every 2nd, 4th and 6th update past 24 / 32 / 40 m (every 2nd, 3rd and 4th past 32 / 46 / 60 m) -
// and only so many of them at full rate at once: a quota the game sets for each frame (taken in the order it goes
// through them, not checked to be the nearest): 4 people at full rate, the next 4
// at least every 2nd update, 2 more every 4th, the rest slower still. So a student waving across the academy's square
// moves in jerks. f_70010358c8 (town people) and f_7000ef456c compare the distance (or its square) with a profile's
// thresholds; f_70010358c8 then raises each one's rate to its quota bucket's (the counters at manager + 0xbcc, copied
// each frame from + 0xc8) and the person's callback (f_7001ea6880, entity + 0x470) hands it to f_7000ef4890. All of
// it lives in an object the global main+0x473af30 points at (vtable main+0x4468fd8): from +0x38 two profiles (+0x28
// says which is in use: 1 on the field) of two tables of three {distance, distance^2, rate} - profile 0's 64 / 256 /
// 576 and 8 / 16 / 24, profile 1's 24 / 32 / 40 and 32 / 46 / 60 m - and from +0xc8 the quota, four {count, slowest
// rate}. Each game frame every distance there is set to the game's times the setting (its square times the square),
// and every count to the game's times the setting; each entry keeps the game's own value and what was written over it
// (hle/panim.h): one the game wrote since (a new manager, a load that rewrites only some of them - f_7001748ba8 writes
// a profile's tables and the quota in separate steps, 12 distances and 4 counts) is the game's own again, the others
// are left as they are. Found with write watches on a person's rate and the job that carries it (2026-12-03).
// LARECOMP_PEOPLE_ANIM=<n> overrides the setting (1: the game's); LARECOMP_PEOPLE_ANIM_LOG=1 logs each second how
// many people's updates ran at each rate.
#define PANIM_GLOBAL 0x473af30ull     // main + : -> the characters' animation rate manager
#define PANIM_VTABLE 0x4468fd8ull     // main + : its vtable
#define PANIM_TABLES 0x38             // 4 tables x 3 entries of {float distance, float distance^2, int rate}
#define PANIM_QUOTA  0xc8             // 4 x {int count, int rate}: how many people may be at most that rate a frame
#define PANIM_JOB    0x7001ea6880ull  // f_: a person's rate callback (hooked only to count, LARECOMP_PEOPLE_ANIM_LOG)
static int people_anim_mul(void) {
    static int env = -2;
    return mul_of("LARECOMP_PEOPLE_ANIM", &env, g_settings.people_anim_distance);
}
static _Atomic unsigned panim_rates[8];
static void panim_job(Cpu *c) {
    uint64_t job = G64(c->x[0]);
    unsigned r = gptr(job) ? *(volatile uint32_t *)(uintptr_t)(job + 0x30) : 7;
    panim_rates[r > 7 ? 7 : r]++;
    dispatch_lookup(PANIM_JOB)(c);
}
static void people_anim(Module *m) {
    static PanimState st;   // the manager written to, each entry's own value and what was written (panim.h)
    static int logged = -1, logn = -2;
    if (logn == -2) logn = getenv("LARECOMP_PEOPLE_ANIM_LOG") ? 0 : -1;  // (the counting hook: rt_sv_anim_boot)
    if (logn >= 0 && ++logn % 60 == 0) {
        unsigned r[8];
        for (int i = 0; i < 8; i++) r[i] = atomic_exchange(&panim_rates[i], 0);
        LOG("[npc] people's animation updates a second by rate: full %u, 2: %u, 3: %u, 4: %u, 5: %u, 6: %u, more %u\n",
            r[0] + r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    }
    if (PANIM_GLOBAL + 8 > m->data_off + m->data_size) return;
    uint64_t p = G64(m->base + PANIM_GLOBAL);
    if (!gptr(p) || G64(p) != m->base + PANIM_VTABLE) return;
    volatile AnimStep *t = (volatile AnimStep *)(uintptr_t)(p + PANIM_TABLES);
    volatile int *q = (volatile int *)(uintptr_t)(p + PANIM_QUOTA);
    int n = people_anim_mul();
    int r = panim_apply(&st, p, t, q, n);
    if (!(r & PANIM_ACTIVE)) { logged = -1; return; }
    if (r & (PANIM_NEW | PANIM_ADOPT)) logged = -1;  // (the game's own values are new: said again)
    if (logged != n) {
        logged = n;
        const float *game = st.game;
        const int *gq = st.gq;
        LOG("[npc] far people animation: on the field full rate within %g / %g m, slower past %g / %g / %g m (the game's: "
            "%g / %g / %g m); at full rate %d people at once, then %d at rate %d, %d at %d, %d at %d (the game's: %d / %d / %d "
            "/ %d)\n", game[6] * n, game[9] * n, game[6] * n, game[7] * n, game[8] * n, game[6], game[7], game[8], gq[0] * n,
            gq[1] * n, q[3], gq[2] * n, q[5], gq[3] * n, q[7], gq[0], gq[1], gq[2], gq[3]);
    }
}

// Far animation (F1, settings anim_distance): how far moving scenery (windmills, flags, signs...) animates smoothly.
// The game updates a field object's animation less often the farther it is: each object kind has a callback that
// picks its level (entity + 0x470, run every 3rd update by f_7000b43448), and for the field's scenery that is
// f_7002b7c4a8: level = (distance to the camera - the object's own radius (its vtable + 0xc8: +0x7b0)) / 50 m, 0 to
// 10. The level becomes the object's group's (+0x133), then the entity's (+0x2a0, clamped by f_7002d628a8), and its
// animation skips that many updates (f_70028df988 -> component +0x1fc -> f_70028b4a28) - a windmill ~430 m out of its
// radius at the edge of Artazon is at level 8 and turns in a jump every 9 frames. The callback is called through a
// pointer, so the runtime takes it over (hle_override): the same pick, with the 50 m step times the setting - full
// rate n times farther, and each slower level n times farther again. Its code is checked (a hash of its 164 bytes)
// before it is taken over, so another build runs the game's own. Found with write watches on the windmill's interval
// bytes, the level they are clamped to and the group's level (2026-12-03). LARECOMP_ANIM_DISTANCE=<n> overrides the
// setting (1: the game's step); LARECOMP_ANIM_LOG=1 logs some picks.
#define ANIM_PICK      0x7002b7c4a8ull         // f_: the field scenery's animation level pick
#define ANIM_PICK_HASH 0x8d813881aed7c11full  // FNV-1a 64 of its 0xa4 bytes (Pokémon Violet 4.0.0)
#define ANIM_STEP      50.0f                   // the game's metres per level
static bool anim_ok;
static int anim_mul(void) {
    static int env = -2;
    return mul_of("LARECOMP_ANIM_DISTANCE", &env, g_settings.anim_distance);
}
static void anim_pick(Cpu *c) {
    int n = anim_ok ? anim_mul() : 1;
    static int logn = -2;
    if (logn == -2) logn = getenv("LARECOMP_ANIM_LOG") ? 0 : -1;
    if (n <= 1 && logn < 0) { dispatch_lookup(ANIM_PICK)(c); return; }  // (the game's own)
    uint64_t self = c->x[0], obj = G64(c->x[1]);
    c->x[0] = obj;
    guest_call(c, G64(G64(obj) + 0x68));  // (its transform: the position at +0x30)
    volatile const float *pos = (volatile const float *)(uintptr_t)(c->x[0] + 0x30);
    volatile const float *cam = (volatile const float *)(uintptr_t)(G64(self) + 0xb170);
    float dx = pos[0] - cam[0], dy = pos[1] - cam[1], dz = pos[2] - cam[2], d = sqrtf(dx * dx + dy * dy + dz * dz), r;
    c->x[0] = obj;
    guest_call(c, G64(G64(obj) + 0xc8));  // (its radius, in s0)
    memcpy(&r, &c->v[0], 4);
    int game = (int)((d - r) / ANIM_STEP), lv = (int)((d - r) / (ANIM_STEP * (float)n));  // (fcvtzs: toward 0)
    game = game < 0 ? 0 : game > 10 ? 10 : game, lv = lv < 0 ? 0 : lv > 10 ? 10 : lv;
    if (logn >= 0 && logn < 400 && game >= 2) {
        logn++;
        LOG("[npc] far animation pick: object %llx at %.0f m, radius %.0f m: level %d (the game's %d)\n",
            (unsigned long long)obj, d, r, lv, game);
    }
    c->x[0] = (uint64_t)lv;
}
// Cutscenes drew their 3D scene at 65% of the resolution (a 1920x1080 image: 1248x702 of it, then scaled up - the
// first cutscene, Nemona and the director's close-ups looked soft, DLAA or not; the user's report, 2026-12-10). The game
// sets its render settings as named parameters ("3DBufferWidthScale" / "3DBufferHeightScale": f_70027b47f8 and others,
// through the parameter group's setter f_7002635264, called through its vtable), its cutscenes with 0.65 - the
// Switch's GPU budget, not a look. The runtime takes the setter over (hle_override) and those two never go below 1:
// the scene at the full resolution. Its code is checked first (a hash of its 0x54 bytes). LARECOMP_SCENE_SCALE=0: the
// game's own.
#define PARAM_SET      0x7002635264ull
#define PARAM_SET_LEN  0x54
#define PARAM_SET_HASH 0x2ee0795e3b4050c6ull   // FNV-1a 64 of its bytes (Pokémon Violet 4.0.0)
#define PARAM_3D_W     0x4aa9ba3dccea94eaull   // ("3DBufferWidthScale")
#define PARAM_3D_H     0x66e7a756352d0d9full   // ("3DBufferHeightScale")
static void scene_scale_set(Cpu *c) {  // (x0 the group, x1 the parameter's name - its hash first -, s0 the value)
    uint64_t name = gptr(c->x[1]) ? G64(c->x[1]) : 0;
    if (name == PARAM_3D_W || name == PARAM_3D_H) {
        float v;
        uint32_t bits = (uint32_t)c->v[0];
        memcpy(&v, &bits, 4);
        if (v > 0 && v < 1) {
            static int nl;
            if (nl++ < 4) LOG("[world] 3D scene scale %.2f asked for (%s): full resolution\n", v, name == PARAM_3D_W ? "width" : "height");
            v = 1.0f;
            memcpy(&bits, &v, 4);
            c->v[0] = bits;
        }
    }
    dispatch_lookup(PARAM_SET)(c);
}
static void scene_scale_boot(Module *m) {
    static bool registered;
    if (registered || !m->base || PARAM_SET - 0x7000000000ull + PARAM_SET_LEN > m->text_off + m->text_size) return;
    if (getenv("LARECOMP_SCENE_SCALE") && atoi(getenv("LARECOMP_SCENE_SCALE")) == 0) return;
    const uint8_t *p = (const uint8_t *)(uintptr_t)(m->base + (PARAM_SET - 0x7000000000ull));
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < PARAM_SET_LEN; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    if (h != PARAM_SET_HASH) { LOG("[world] 3D scene scale: not this build's code (%016llx) - the game's own\n", (unsigned long long)h); return; }
    registered = true;
    hle_override(PARAM_SET, scene_scale_set, "param_set_float");
    LOG("[world] 3D scene scale: never below 1 (cutscenes at the full resolution)\n");
}
// Trees, bushes and rocks' detailed meshes (World detail: trees, bushes, rocks - with exec.c's culling / LOD pass). An
// instanced group's GPU pass picks each instance's level of detail by distance (times n there), but it can only draw
// the meshes the CPU keeps loaded: the group asks for its levels from its distance to the camera - f_7002a641e0, through
// a pointer, for the scene entities (vtable main+0x44a5d80) that hold Kitakami's (and other) field trees: level 0
// within the entity's +0x7f4 (50 m), 1 within +0x7f8 (250-300 m), 2 within +0x7fc (500 m), else 3 - and the meshes of
// the levels it no longer asks for go: the group's record then says "level 2 at least" (+0x140 / +0x179.., read into
// the GPU record by f_7000b88fc0) and the GPU pass falls back to the simple model whatever its own distances. So in
// Kitakami the setting did nothing: walking back 20 m, the cliff-top trees swapped to their simple model at the game's
// distance at 1x and 4x alike (the user's report, 2026-12-09). The runtime takes the request over (hle_override) and
// gives it the entity's distances times n (the game's kept per entity, put back at "Game's"; an entity whose values
// changed since they were written is read as a new one); its code is checked first (a hash of its 0x2c0 bytes).
// (The other requests, f_7000b87474 / f_700189c144, take the model LOD manager's factors: World detail: models.)
// LARECOMP_TREES_LOD=0: the game's own.
#define TREES_REQ      0x7002a641e0ull
#define TREES_REQ_LEN  0x2c0
#define TREES_REQ_HASH 0x4a15bf06aab9165bull   // FNV-1a 64 of its bytes (Pokémon Violet 4.0.0)
#define TREES_VTABLE   0x44a5d80ull
#define TREES_DIST     0x7f4                   // {level 0, 1, 2} far ends, metres
typedef struct { uint64_t at; float game[3], wrote[3]; } TreesSeen;
static TreesSeen trees_seen[8192];             // (open addressing by entity; stale ones are told by their values)
static pthread_mutex_t trees_lk = PTHREAD_MUTEX_INITIALIZER;
static void trees_req(Cpu *c) {
    uint64_t e = gptr(c->x[0]) ? G64(c->x[0]) : 0;
    if (e && gptr(e) && G64(e) == g_modules[0].base + TREES_VTABLE) {
        int n = rt_sv_world_part("INSTANCED");
        volatile float *d = (volatile float *)(uintptr_t)(e + TREES_DIST);
        float cur[3] = {d[0], d[1], d[2]};
        pthread_mutex_lock(&trees_lk);
        uint32_t h = (uint32_t)((e >> 4) * 0x9E3779B1u) & 8191;
        TreesSeen *s = NULL;
        for (int i = 0; i < 64 && !s; i++, h = (h + 1) & 8191)
            if (trees_seen[h].at == e || !trees_seen[h].at) s = &trees_seen[h];
        if (!s) s = &trees_seen[h];  // (full around here: reuse)
        if (s->at != e || memcmp(cur, s->wrote, sizeof cur)) {  // (new, or the game wrote them again: the game's)
            if (cur[0] > 0 && cur[0] <= cur[1] && cur[1] <= cur[2] && cur[2] < 20000) {
                s->at = e;
                memcpy(s->game, cur, sizeof cur);
                memcpy(s->wrote, cur, sizeof cur);
            } else s = NULL;  // (not distances: left alone)
        }
        if (s) {
            float w[3] = {s->game[0] * (float)n, s->game[1] * (float)n, s->game[2] * (float)n};
            if (memcmp(w, s->wrote, sizeof w)) {
                d[0] = w[0], d[1] = w[1], d[2] = w[2];
                memcpy(s->wrote, w, sizeof w);
            }
        }
        pthread_mutex_unlock(&trees_lk);
    }
    dispatch_lookup(TREES_REQ)(c);
}
static void trees_boot(Module *m) {
    static bool registered;
    if (registered || !m->base || TREES_REQ - 0x7000000000ull + TREES_REQ_LEN > m->text_off + m->text_size) return;
    if (getenv("LARECOMP_TREES_LOD") && atoi(getenv("LARECOMP_TREES_LOD")) == 0) return;
    const uint8_t *p = (const uint8_t *)(uintptr_t)(m->base + (TREES_REQ - 0x7000000000ull));
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < TREES_REQ_LEN; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    if (h != TREES_REQ_HASH) { LOG("[world] trees' detailed meshes: not this build's code (%016llx) - the game's own\n", (unsigned long long)h); return; }
    registered = true;
    hle_override(TREES_REQ, trees_req, "trees_lod_request");
    LOG("[world] trees' detailed meshes: kept loaded x%d farther\n", rt_sv_world_part("INSTANCED"));
}

// At boot (main.c, after dispatch_init): take the pick over when its code is the one this was written for.
void rt_sv_anim_boot(void) {
    static bool registered;
    Module *m = &g_modules[0];
    scene_scale_boot(m);
    trees_boot(m);
    anim_ok = false;
    if (!registered && getenv("LARECOMP_PEOPLE_ANIM_LOG")) hle_override(PANIM_JOB, panim_job, "people_anim_job");
    if (!m->base || ANIM_PICK - 0x7000000000ull + 0xa4 > m->text_off + m->text_size) return;
    const uint8_t *p = (const uint8_t *)(uintptr_t)(m->base + (ANIM_PICK - 0x7000000000ull));
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 0xa4; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    if (h != ANIM_PICK_HASH) { LOG("[npc] far animation: not this build's code - the game's own\n"); return; }
    anim_ok = true;
    if (!registered) { registered = true; hle_override(ANIM_PICK, anim_pick, "anim_pick"); }
    LOG("[npc] far animation: full rate within %d m of an object's radius, then a level every %d m (the game's: 50 / 50 m)\n",
        (int)(ANIM_STEP * anim_mul()), (int)(ANIM_STEP * anim_mul()));
}

// LARECOMP_WORLD_DETAIL_AT=<frame>:<far objects>,<land>,<models>,<trees>,<buildings>[;<frame>:...] (frames ascending),
// a test: World detail's parts set to those levels from that presented frame on, as F1 would set them - so one load
// of a place shows many levels (LARECOMP_SHOT_AT for the images). Each part is still at most the start's level (the
// memory the game got: start with an ini at the highest wanted); the trees' only change from the next start (their
// shader is changed when it's translated: exec.c world_detail_cs). Called by the backends once a presented frame.
void rt_sv_world_detail_at(uint64_t frame) {
    static const char *next;
    static int init;
    if (!init) init = 1, next = getenv("LARECOMP_WORLD_DETAIL_AT");
    while (next && *next) {
        char *e;
        long at = strtol(next, &e, 10);
        if (*e != ':') { LOG("[npc] LARECOMP_WORLD_DETAIL_AT: no ':' after frame %ld - ignored from there\n", at); next = NULL; break; }
        if ((long)frame < at) break;
        const char *p = e + 1;
        int v[5];
        for (int i = 0; i < 5; i++) {
            v[i] = (int)strtol(p, (char **)&p, 10);
            g_settings.world_parts[i] = v[i] < 1 ? 1 : v[i] > 16 ? 16 : v[i];
            if (*p == ',') p++;
        }
        settings_world_sync();
        LOG("[npc] world detail at frame %llu: far objects %d, land %d, models %d, trees %d, buildings %d\n",
            (unsigned long long)frame, g_settings.world_parts[0], g_settings.world_parts[1], g_settings.world_parts[2],
            g_settings.world_parts[3], g_settings.world_parts[4]);
        next = *p == ';' ? p + 1 : NULL;
    }
}

void rt_sv_npc_detail(void) {
    static int env_people = -2, env_pokemon = -2;
    static bool clod_started;
    Module *m = &g_modules[0];
    if (m->base) terrain_distance(rt_sv_world_part("TERRAIN"));
    if (m->base) people_anim(m);
    if (m->base && 0x4763918ull + 0x40 <= m->data_off + m->data_size) {  // (a field loading: the GlobalHeap's use jumps - clod_thread looks back to back for a while)
        static uint64_t last_used;
        static int frames;
        uint64_t used = G64(m->base + 0x4763918ull + 0x38);
        static bool field;
        if (!field && used > (512ull << 20)) { field = true; clod_hurry = true; }  // (the field's first load)
        if (++frames % 30 == 0) {
            if (last_used && used > last_used + (64ull << 20)) clod_hurry = true;
            last_used = used;
        }
    }
    if (!clod_started && m->base && (rt_sv_world_part("STANDINS") > 1 || rt_sv_world_part("BUILDINGS") > 1)) {  // (started once anything is to change)
        clod_started = true;
        pthread_t th;
        if (!pthread_create(&th, NULL, clod_thread, NULL)) pthread_detach(th);
    }
    static LodScale people = {"chara_model", "people's", 0, {0}, {0}, -1};
    static LodScale pokemon = {"pokemon", "Pokémon's", 0, {0}, {0}, -1};
    static uint64_t fac_mgr;     // the manager whose factor table was written
    static float fac_game[12];   // its own factors
    static float fac_wrote;      // what was written there last
    if (!m->base || LOD_GLOBAL + 8 > m->data_off + m->data_size) return;
    uint64_t p = G64(m->base + LOD_GLOBAL);
    if (!gptr(p) || !gptr(p = G64(p)) || !gptr(p = G64(p + 0x38)) || !gptr(p = G64(p + 0x50))) return;
    if (G64(p) != m->base + LOD_MGR_VTABLE) return;
    uint64_t map = G64(p + LOD_MGR_BYNAME);
    if (!gptr(map)) return;
    int world = rt_sv_world_part("LOD");
    volatile float *fac = (volatile float *)(uintptr_t)(p + LOD_MGR_FACTOR);
    bool ours = p == fac_mgr;
    for (int i = 0; i < 12 && ours; i++) ours = fac[i] == fac_game[i] * fac_wrote;
    if (!ours) {  // (a new manager, or the game set its factors again: those are the game's)
        for (int i = 0; i < 12; i++) if (!(fac[i] > 0.01f && fac[i] < 100)) return;  // (not factors)
        fac_mgr = p;
        fac_wrote = 1;
        for (int i = 0; i < 12; i++) fac_game[i] = fac[i];
    }
    if (fac_wrote != (float)world) {
        for (int i = 0; i < 12; i++) fac[i] = fac_game[i] * (float)world;
        fac_wrote = (float)world;
        LOG("[npc] world detail: model LOD distances x%d (the game's factors %g / %g / %g)\n", world, fac_game[0],
            fac_game[1], fac_game[2]);
    }
    scale(map, &people, (float)mul_of("LARECOMP_NPC_DETAIL", &env_people, g_settings.npc_detail) / (float)world);
    scale(map, &pokemon, (float)mul_of("LARECOMP_POKEMON_DETAIL", &env_pokemon, g_settings.pokemon_detail) / (float)world);
}
