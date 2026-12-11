// Tera Raid Shiny Cheat (runtime/hle/sv_tera_raid_shiny.c): the pure parts, shared with tools/test_sv_tera_raid_shiny.c
#pragma once
#include <stddef.h>
#include <stdint.h>

#define SV_RAID_STARS 6
#define SV_RAID_MAX_ENC 128
#define SV_RAID_BLOCK_SIZE 0xC98
#define SV_RAID_TABLES_FILE "cache/sv_raid_tables.txt"

typedef struct { uint8_t romver, rate, level, gem; uint16_t species, form; } SvRaidEnc;  // romver 0 both, 1 S, 2 V
#define SV_RAID_ROWS 5  // story-progress rows of raid_difficulty_lottery
#define SV_RAID_ROW_SLOTS 8
typedef struct {
    int n[SV_RAID_STARS];
    SvRaidEnc e[SV_RAID_STARS][SV_RAID_MAX_ENC];
    int rows, slots[SV_RAID_ROWS];
    uint8_t slot_stars[SV_RAID_ROWS][SV_RAID_ROW_SLOTS], slot_rate[SV_RAID_ROWS][SV_RAID_ROW_SLOTS];
} SvRaidTables;
typedef struct { uint32_t star_rand, rate_rand, ec, fake_id, pid; int entry; uint8_t tera, shiny; } SvTeraSeedInfo;

enum { SV_TERA_SUBSTITUTED = 0, SV_TERA_ALREADY_SHINY, SV_TERA_NO_STARS, SV_TERA_NOT_ENTRY, SV_TERA_GEM,
       SV_TERA_NONE_FOUND, SV_TERA_SEED_RANGE };
enum { SV_TERA_BLOCK_NORMAL = 0, SV_TERA_BLOCK_EXCLUDED, SV_TERA_BLOCK_AMBIGUOUS, SV_TERA_BLOCK_ABSENT };

int rt_sv_tera_tables_parse(SvRaidTables *t, const char *text, char *why, size_t why_n);
int rt_sv_tera_stars_of(const SvRaidTables *t, int row, uint32_t star_rand, int inclusive);
int rt_sv_tera_same_stars(const SvRaidTables *t, uint32_t a, uint32_t b);  // same stars in every row, either rule
int rt_sv_tera_star_table(const SvRaidTables *t, uint8_t level);  // 0-based star table for a level, -1 none/ambiguous
uint32_t rt_sv_tera_total(const SvRaidTables *t, int s, int violet);
void rt_sv_tera_describe(uint32_t seed, const SvRaidTables *t, int s, int violet, SvTeraSeedInfo *o);
int rt_sv_tera_pick(const SvRaidTables *t, int violet, uint64_t seed, uint16_t species, uint16_t form, uint8_t level,
                    uint32_t *out, SvTeraSeedInfo *orig_info, uint32_t *tried);
int rt_sv_tera_block_lookup(const uint8_t *blk, size_t n, uint32_t seed);
const char *rt_sv_tera_status_name(int st);
const char *rt_sv_tera_block_name(int b);
void rt_sv_tera_block_seen(uint64_t addr);
uint64_t rt_sv_tera_raid_seed(uint64_t seed, uint32_t species, uint32_t form, uint32_t level);
