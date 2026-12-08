// Opt-in Nextendo BCAT seed downloader (runtime/services/nextendo_bcat.c).
// Downloads the public BCAT ZIP bundle served by Nextendo for Pokémon Scarlet/Violet ONLY when Nextendo Online
// (net_enabled = 1) is enabled, validates every entry (TLS verification, strict HTTP/1.1 framing, ZIP/LFH/DEFLATE
// consistency, CRC-32, ZIP Slip, symlinks, ZIP Bomb, bcat.c naming/size limits), generates bcat_manifest.txt with
// real sizes and MD5 digests in an isolated staging directory, and atomically swaps it into place while preserving
// any previous valid cache on failure.
//
// Trust model: the bundle comes from one fixed host (nextendo.network, /api/bcat/<title id>) over TLS >= 1.2 with the
// certificate and host name verified against the system's trust store (not net_ca_file, which ssl.c uses for the game's TLS,
// nor net_redirect_host, which redirects the game's hostnames: this is the runtime's own request). Only HTTP 200 is accepted - a redirect is an error, so
// the host can't be changed from the server - and 204 / 404 mean "no bundle". The content has no signature of its own:
// TLS protects the transport, and the ZIP is trusted no further than its limits (size, entries, names, CRC, the same
// manifest rules bcat.c applies when it reads the cache).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NEXTENDO_BCAT_TITLE_VIOLET  0x01008f6008c5e000ull
#define NEXTENDO_BCAT_TITLE_SCARLET 0x0100a3d008c5c000ull

#define NEXTENDO_BCAT_MAX_ZIP_BYTES     (4u * 1024u * 1024u)
#define NEXTENDO_BCAT_MAX_ENTRIES       512u
#define NEXTENDO_BCAT_MAX_DIRS          100u
#define NEXTENDO_BCAT_MAX_FILES_PER_DIR 100u
#define NEXTENDO_BCAT_MAX_FILE_BYTES    (32ull * 1024ull * 1024ull)
#define NEXTENDO_BCAT_MAX_TOTAL_UNCOMP  (32ull * 1024ull * 1024ull)
#define NEXTENDO_BCAT_DEFAULT_TIMEOUT   15

typedef enum NextendoBcatStatus {
    NEXTENDO_BCAT_OK = 0,            // downloaded, verified, staged, and installed
    NEXTENDO_BCAT_CACHED,            // valid local cache already present (no network request made)
    NEXTENDO_BCAT_OFFLINE,           // net_enabled == 0 (no network request made)
    NEXTENDO_BCAT_CANCELLED,         // cancelled via CancelSyncDeliveryCacheRequest or reset
    NEXTENDO_BCAT_UNSUPPORTED_TITLE, // title_id is not Violet or Scarlet
    NEXTENDO_BCAT_NO_BUNDLE,         // HTTP 204 or 404 (fail-closed)
    NEXTENDO_BCAT_ERR_NET,           // DNS, TCP, timeout, or unexpected HTTP status/framing
    NEXTENDO_BCAT_ERR_TLS,           // TLS handshake, certificate, or hostname verification failure
    NEXTENDO_BCAT_ERR_ZIP,           // malformed/corrupt/truncated ZIP or unsupported method
    NEXTENDO_BCAT_ERR_CRC,           // CRC-32 mismatch
    NEXTENDO_BCAT_ERR_SECURITY,      // path traversal, symlink, non-regular entry, invalid name, duplicate/case collision
    NEXTENDO_BCAT_ERR_LIMIT,         // ZIP too large, too many entries/dirs, file too large, or ZIP bomb
    NEXTENDO_BCAT_ERR_IO,            // local staging/swap filesystem error
} NextendoBcatStatus;

const char *nextendo_bcat_status_name(NextendoBcatStatus st);
bool nextendo_bcat_title_supported(uint64_t title_id);

// Download, validate, and atomically install the BCAT bundle for title_id into dest_dir.
// If force_refresh is false and a valid local cache already exists at dest_dir, returns NEXTENDO_BCAT_CACHED without
// making any network request. If force_refresh is true, attempts a fresh download and preserves any existing valid
// cache at dest_dir on failure.
NextendoBcatStatus nextendo_bcat_fetch(uint64_t title_id, const char *dest_dir, bool force_refresh);
NextendoBcatStatus nextendo_bcat_fetch_ex(uint64_t title_id, const char *dest_dir, bool force_refresh,
                                          const volatile int *cancel_flag);

// Returns true if path is a Windows UNC path (\\server\share, //server/share), device prefix (\\?\, \\.\),
// or drive-relative path (C:rel). Exposed for cross-platform unit testing.
bool nextendo_bcat_path_is_unc_or_device(const char *path);

// Validate and install an in-memory ZIP buffer into dest_dir.
NextendoBcatStatus nextendo_bcat_install_zip(const uint8_t *zip_data, size_t zip_len, const char *dest_dir);

#ifdef NEXTENDO_BCAT_TESTING
typedef enum NextendoBcatTestFault {
    NB_FAULT_NONE = 0,
    NB_FAULT_STAGE_MKDIR = 1,
    NB_FAULT_FILE_WRITE = 2,
    NB_FAULT_STAGE_VALIDATE = 3,
    NB_FAULT_BACKUP_RENAME = 4,
    NB_FAULT_SWAP_RENAME = 5,
} NextendoBcatTestFault;

// Loopback HTTPS test configuration (never disables TLS verification; pass NULL host to reset to production defaults).
void nextendo_bcat_set_test_endpoint(const char *host, uint16_t port, const char *ca_pem, int timeout_sec);
// Optional test limit override (0 restores production defaults) for fast ZIP-bomb / oversized-file unit tests.
void nextendo_bcat_set_test_limits(size_t max_zip_bytes, uint64_t max_file_bytes, uint64_t max_total_uncomp);
// Fault injection for staging/swap recovery unit tests.
void nextendo_bcat_set_test_fault(NextendoBcatTestFault fault);
// Optional callback invoked immediately before the synchronized commit gate (to test toggle-OFF / cancel races).
void nextendo_bcat_set_test_before_commit_cb(void (*cb)(void));
// Destination lock table inspection & direct production lock/normalization test hooks (A3-MEDIUM-1).
int nextendo_bcat_test_active_dest_slots(void);
bool nextendo_bcat_test_normalize_dest_key(const char *path, char *out, size_t out_cap, bool win_semantics);
NextendoBcatStatus nextendo_bcat_test_dest_acquire(const char *dest_dir, const volatile int *cancel_flag,
                                                   bool require_online, uint64_t *out_token);
void nextendo_bcat_test_dest_release(uint64_t token);
#ifdef _WIN32
// Validate nb_load_windows_root_store() against the real Windows ROOT store (and optional TLS handshake probe).
// Returns >0 (loaded cert count) on success, -1 on store load failure, -2 on TLS verify failure, -3 on DNS/TCP unreachable.
int nextendo_bcat_test_windows_root_store(const char *tls_probe_host, uint16_t tls_probe_port);
#endif
#endif

#ifdef __cplusplus
}
#endif
