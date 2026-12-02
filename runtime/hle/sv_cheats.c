// Scarlet / Violet: session-only Trade Evolution -> Level Evolution cheat (F1 > Cheats, menu.mm).
// Purely volatile: always starts false on boot and resets on RT_ON_RESET; never persisted in larecomp.ini or saves.
#include "../hle.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum {
    EVO_METHOD_LEVEL = 4,
    EVO_METHOD_TRADE = 5,
    EVO_METHOD_TRADE_ITEM = 6,
    SPECIES_SLOWPOKE = 79,
    ITEM_KINGS_ROCK = 221,
    MAX_PENDING_EVOS = 6,
};

typedef struct {
    uint16_t species;             // National Dex ID
    uint8_t form;                 // Current form (0 = base/Kantonian, 1 = Alolan/Galarian)
    uint8_t min_level;            // Minimum level required to evolve
    uint16_t target_species;      // Evolved National Dex ID
    uint8_t target_form;          // Evolved form (preserved natively via routeIndex)
    uint16_t required_held_item;  // 0 = no item required; >0 = exact held item ID required
    bool consume_held_item;       // false = preserve in ExecuteEvolution; true = native consume
} TradeEvoRule;

typedef struct {
    bool valid;
    uint32_t ec;
    uint16_t species;
    uint8_t form;
    uint8_t rule_idx;
    bool preserve_item;
    uint64_t seq;
} PendingEvoApproval;

static _Atomic bool g_cheat_trade_evo_level = false;
static atomic_flag g_pending_lock = ATOMIC_FLAG_INIT;
static PendingEvoApproval g_pending[MAX_PENDING_EVOS];
static uint64_t g_pending_seq = 0;

static _Thread_local struct {
    uint64_t param;
    uint32_t ec;
    bool ec_valid;
    uint16_t species;
    uint16_t form;
    uint16_t held_item;
} tls_evo;

static _Thread_local struct {
    uint32_t ec;
    bool ec_valid;
    uint16_t species;
    uint16_t form;
} tls_exec;

// Verified against avalon/data/personal_array.bin (Scarlet & Violet 4.0.0).
static const TradeEvoRule k_trade_evos[] = {
    // Pure trade (no held item required)
    {93,  0, 36, 94,  0, 0,   false},  // Haunter -> Gengar
    {75,  0, 36, 76,  0, 0,   false},  // Graveler -> Golem
    {75,  1, 36, 76,  1, 0,   false},  // Graveler (Alolan) -> Golem (Alolan)
    {533, 0, 36, 534, 0, 0,   false},  // Gurdurr -> Conkeldurr
    {708, 0, 32, 709, 0, 0,   false},  // Phantump -> Trevenant
    // Trade with required held item
    {123, 0, 35, 212, 0, 233, false},  // Scyther -> Scizor (Metal Coat)
    {79,  0, 37, 199, 0, 221, true},   // Slowpoke (Kantonian) -> Slowking (King's Rock; consumed natively)
    {61,  0, 37, 186, 0, 221, false},  // Poliwhirl -> Politoed (King's Rock)
    {349, 0, 32, 350, 0, 537, false},  // Feebas -> Milotic (Prism Scale)
    {356, 0, 42, 477, 0, 325, false},  // Dusclops -> Dusknoir (Reaper Cloth)
    {117, 0, 40, 230, 0, 235, false},  // Seadra -> Kingdra (Dragon Scale)
    {125, 0, 40, 466, 0, 322, false},  // Electabuzz -> Electivire (Electirizer)
    {126, 0, 40, 467, 0, 323, false},  // Magmar -> Magmortar (Magmarizer)
    {112, 0, 48, 464, 0, 321, false},  // Rhydon -> Rhyperior (Protector)
    {137, 0, 20, 233, 0, 252, false},  // Porygon -> Porygon2 (Up-Grade; preserved)
    {233, 0, 32, 474, 0, 324, false},  // Porygon2 -> Porygon-Z (Dubious Disc; preserved)
};

static inline void pending_lock(void) {
    while (atomic_flag_test_and_set_explicit(&g_pending_lock, memory_order_acquire)) {}
}

static inline void pending_unlock(void) {
    atomic_flag_clear_explicit(&g_pending_lock, memory_order_release);
}

static inline bool valid_ptr(uint64_t p) {
    return p >= 0x10000ull && !(p & 7ull);
}

// pPokeParam + 112 -> CoreParam*; CoreParam + 16 -> PK9 data block; PK9 + 0 -> unencrypted u32 EC.
static bool read_ec_from_param(uint64_t param, uint32_t *out_ec) {
    if (!valid_ptr(param)) return false;
    uint64_t core = *(const uint64_t *)(uintptr_t)(param + 112);
    if (!valid_ptr(core)) return false;
    uint64_t pk9 = *(const uint64_t *)(uintptr_t)(core + 16);
    if (!valid_ptr(pk9)) return false;
    *out_ec = *(const uint32_t *)(uintptr_t)pk9;
    return true;
}

static void pending_invalidate_ec(uint32_t ec) {
    pending_lock();
    for (int i = 0; i < MAX_PENDING_EVOS; i++) {
        if (g_pending[i].valid && g_pending[i].ec == ec) g_pending[i].valid = false;
    }
    pending_unlock();
}

static void pending_invalidate_match(uint32_t ec, uint16_t species, uint8_t form, int rule_idx) {
    pending_lock();
    for (int i = 0; i < MAX_PENDING_EVOS; i++) {
        PendingEvoApproval *e = &g_pending[i];
        if (!e->valid || e->ec != ec) continue;
        if (e->species == species && e->form == form && (rule_idx < 0 || e->rule_idx == (uint8_t)rule_idx))
            e->valid = false;
    }
    pending_unlock();
}

static void pending_record(uint32_t ec, uint16_t species, uint8_t form, uint8_t rule_idx, bool preserve_item) {
    pending_lock();
    int slot = -1;
    int oldest = 0;
    for (int i = 0; i < MAX_PENDING_EVOS; i++) {
        if (g_pending[i].valid && g_pending[i].ec == ec && g_pending[i].species == species &&
            g_pending[i].form == form) {
            slot = i;
            break;
        }
        if (!g_pending[i].valid && slot < 0) slot = i;
        if (g_pending[i].valid && g_pending[i].seq < g_pending[oldest].seq) oldest = i;
    }
    if (slot < 0) {
        slot = oldest;  // deterministic FIFO eviction when all 6 party slots are occupied
    }
    g_pending[slot] = (PendingEvoApproval){
        .valid = true,
        .ec = ec,
        .species = species,
        .form = form,
        .rule_idx = rule_idx,
        .preserve_item = preserve_item,
        .seq = ++g_pending_seq,
    };
    pending_unlock();
}

static bool pending_consume(uint32_t ec, uint16_t species, uint8_t form, bool *out_preserve) {
    bool found = false;
    pending_lock();
    for (int i = 0; i < MAX_PENDING_EVOS; i++) {
        PendingEvoApproval *e = &g_pending[i];
        if (e->valid && e->ec == ec && e->species == species && e->form == form) {
            *out_preserve = e->preserve_item;
            e->valid = false;
            found = true;
            break;
        }
    }
    pending_unlock();
    return found;
}

RT_ON_RESET(sv_cheats_reset) {
    atomic_store_explicit(&g_cheat_trade_evo_level, false, memory_order_relaxed);
    pending_lock();
    memset(g_pending, 0, sizeof g_pending);
    g_pending_seq = 0;
    pending_unlock();
    memset(&tls_evo, 0, sizeof tls_evo);
    memset(&tls_exec, 0, sizeof tls_exec);
}

bool sv_cheat_trade_evo_get(void) {
    return atomic_load_explicit(&g_cheat_trade_evo_level, memory_order_relaxed);
}

void sv_cheat_trade_evo_set(bool on) {
    atomic_store_explicit(&g_cheat_trade_evo_level, on, memory_order_relaxed);
}

// Called from CheckEvoCore (0x7000bf40f8) before CanEvolve and the route loop.
void rt_sv_evo_capture_species(uint64_t param, uint16_t species, uint16_t form) {
    uint32_t ec = 0;
    bool ec_ok = read_ec_from_param(param, &ec);
    tls_evo.param = param;
    tls_evo.ec = ec;
    tls_evo.ec_valid = ec_ok;
    tls_evo.species = species;
    tls_evo.form = form;
    tls_evo.held_item = 0;

    if (ec_ok) {
        if (!sv_cheat_trade_evo_get()) {
            pending_invalidate_match(ec, species, (uint8_t)form, -1);
        } else {
            // Clear any leftover approval for this EC under a different species/form.
            pending_lock();
            for (int i = 0; i < MAX_PENDING_EVOS; i++) {
                PendingEvoApproval *e = &g_pending[i];
                if (e->valid && e->ec == ec && (e->species != species || e->form != (uint8_t)form))
                    e->valid = false;
            }
            pending_unlock();
        }
    }
}

// Called from CanEvolve (0x7000bf4c18) right after GetHeldItem(pPokeParam) returns.
void rt_sv_evo_capture_held_item(uint64_t param, uint16_t held_item) {
    if (tls_evo.param == param) tls_evo.held_item = held_item;
}

// Called from isSatisfyEvolutionConditionByLevelUp (0x7000bf55e8).
// Returns: -1 = run original check, 0 = force false, 1 = force true.
int rt_sv_evo_level_override(uint64_t param, uint16_t method, uint16_t next_species, uint32_t level) {
    if (!sv_cheat_trade_evo_get()) return -1;
    if (tls_evo.param != param) return -1;

    // Slowpoke (Kantonian, form 0) holding King's Rock at Lv 37+: suppress Route 0 (Slowbro)
    // so CheckEvoCore advances to Route 1 (Slowking).
    if (tls_evo.species == SPECIES_SLOWPOKE && tls_evo.form == 0 && method == EVO_METHOD_LEVEL &&
        tls_evo.held_item == ITEM_KINGS_ROCK && level >= 37) {
        return 0;
    }

    if (method != EVO_METHOD_TRADE && method != EVO_METHOD_TRADE_ITEM) return -1;

    for (size_t i = 0; i < sizeof k_trade_evos / sizeof k_trade_evos[0]; i++) {
        const TradeEvoRule *r = &k_trade_evos[i];
        if (r->species != tls_evo.species || r->form != tls_evo.form) continue;
        if (r->target_species != next_species) continue;
        if (level < r->min_level || (r->required_held_item != 0 && tls_evo.held_item != r->required_held_item)) {
            if (tls_evo.ec_valid) pending_invalidate_match(tls_evo.ec, tls_evo.species, (uint8_t)tls_evo.form, (int)i);
            return 0;
        }
        if (method == EVO_METHOD_TRADE_ITEM && !r->consume_held_item && tls_evo.ec_valid)
            pending_record(tls_evo.ec, tls_evo.species, (uint8_t)tls_evo.form, (uint8_t)i, true);
        return 1;
    }
    return -1;
}

// Called from TradeCore (0x7001cf4964): invalidates any pending level-up approval for this Pokémon
// so a native Link Trade can never inherit a cancelled cheat approval.
void rt_sv_evo_trade_enter(uint64_t param) {
    uint32_t ec = 0;
    if (read_ec_from_param(param, &ec)) pending_invalidate_ec(ec);
}

// Called from ExecuteEvolution (0x700186f660): captures EC and before_form for the Pokémon being evolved.
void rt_sv_evo_exec_capture(uint64_t param, uint16_t before_species, uint16_t before_form) {
    uint32_t ec = 0;
    tls_exec.ec_valid = read_ec_from_param(param, &ec);
    tls_exec.ec = ec;
    tls_exec.species = before_species;
    tls_exec.form = before_form;
}

// Called from ExecuteEvolution (0x700186f754) using w25 (beforeDevNo) and w20 (method).
// Returns false to skip SetHeldItem(CoreParam, 0) and preserve the held item.
bool rt_sv_evo_should_consume_item(uint16_t before_species, uint16_t method) {
    if (!tls_exec.ec_valid || tls_exec.species != before_species) return true;

    if (method != EVO_METHOD_TRADE_ITEM) {
        // Pokémon evolved via another method (e.g. Slowbro, Kleavor): drop any stale cheat approval.
        pending_invalidate_match(tls_exec.ec, before_species, (uint8_t)tls_exec.form, -1);
        return true;
    }

    bool preserve = false;
    if (pending_consume(tls_exec.ec, before_species, (uint8_t)tls_exec.form, &preserve)) {
        return !preserve;
    }
    return true;
}
