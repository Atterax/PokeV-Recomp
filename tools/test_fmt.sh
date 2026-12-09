#!/bin/sh
# Native check of runtime/hle/fmt.c's formatter against the host's vsnprintf (see tools/test_fmt.c). fmt.c is compiled
# from a copy whose only change is its runtime include (a stub: no game, no kernel). x86_64 or arm64 host; this checks
# the formatting, not the AArch64 variadic ABI.
# usage: tools/test_fmt.sh
set -e
cd "$(dirname "$0")/.."
OUT=build/test_fmt
mkdir -p "$OUT"
sed 's|#include "../rt.h"|#include "rt_stub.h"|' runtime/hle/fmt.c > "$OUT/fmt_copy.c"
cat > "$OUT/rt_stub.h" <<'H'
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
typedef struct Cpu { uint64_t x[32]; uint64_t sp; __uint128_t v[32]; } Cpu;
typedef void (*GuestFn)(Cpu *);
typedef void (*HostFn)(Cpu *);
#define rt_log printf
static void game_own(Cpu *c) { c->x[0] = (uint64_t)(int64_t)-12345; }  // (the marker for "left to the game's own")
static GuestFn dispatch_lookup(uint64_t a) { (void)a; return game_own; }
static uint64_t loader_find_symbol(const char *s) { (void)s; return 1; }
static int n_override;  // (how many times fmt.c registered its override)
static void hle_override(uint64_t a, HostFn f, const char *n) { (void)a; (void)f; (void)n; n_override++; }
H
${CC:-cc} -O1 -w -I"$OUT" -o "$OUT/test_fmt" tools/test_fmt.c
"$OUT/test_fmt"
