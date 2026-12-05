// LARECOMP_NEXTENDO_EXPERIMENT=npln-reference only: network-config's CA as the gRPC roots of Scarlet/Violet, through
// gRPC's own GRPC_DEFAULT_SSL_ROOTS_FILE_PATH (nextendo_grpc_roots.c has the evidence). Never a built-in certificate.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#define NGR_ENV_NAME "GRPC_DEFAULT_SSL_ROOTS_FILE_PATH"
#define NGR_LAYER_ROOT "cache/nextendo_grpc/romfs"            // (a RomFS layer of its own, under the data root)
#define NGR_REL_PATH "pokev_nextendo/grpc_roots.pem"         // the file inside the layer = inside the game's RomFS
#define NGR_GUEST_PATH "data:/" NGR_REL_PATH                 // as the game's fopen sees it (its RomFS mount "data")

// The policy: npln-reference, networking on, network-config routing on, and a CA from network-config.
bool ngr_active(void);
// fs.c, when it builds its layers: writes the CA to <root>/NGR_LAYER_ROOT/NGR_REL_PATH and returns the layer root
// to add; inactive, it removes that one file (only it: a regular file at that exact path) and returns false.
bool ngr_prepare_layer(const char *root, char *layer_out, size_t cap);
// The value the game's getenv(name) gets in place of its own: NGR_GUEST_PATH for NGR_ENV_NAME while active and
// prepared, otherwise NULL (the game's own getenv answers).
const char *ngr_getenv_value(const char *name);
// Clears the ready state and removes any staged CA file (e.g. when Nextendo Online is disabled).
void ngr_clear(void);
// main.c, after dispatch_init: routes the game's calls to getenv through ngr_getenv_value (only when active).
void ngr_install_getenv_hook(void);
