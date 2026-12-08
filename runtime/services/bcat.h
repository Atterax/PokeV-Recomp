// Local validated BCAT (Background Content Delivery) service: bcat:u / bcat:s / bcat:a / bcat:m.
// Serves an offline-prepared, manifest-verified delivery cache directory through Horizon's CMIF interfaces
// (IServiceCreator, IBcatService, IDeliveryCacheProgressService, IDeliveryCacheStorageService,
// IDeliveryCacheDirectoryService, IDeliveryCacheFileService). Never downloads or installs packages automatically.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../hle.h"

#define BCAT_PROGRESS_DONE 9

// Horizon Module 122 (nn::bcat) result codes, verified against Violet 4.0.0's SDK (sdk_015.c).
#define BCAT_RESULT_INVALID_ARGUMENT   MAKE_RESULT(122, 1)    // 0x27a  (2122-0001)
#define BCAT_RESULT_FAILED_OPEN_ENTITY MAKE_RESULT(122, 2)    // 0x47a  (2122-0002): missing dir or file only
#define BCAT_RESULT_ALREADY_OPEN       MAKE_RESULT(122, 6)    // 0xc7a  (2122-0006)
#define BCAT_RESULT_NOT_OPEN           MAKE_RESULT(122, 7)    // 0xe7a  (2122-0007)
#define BCAT_RESULT_INTERNET_DENIED    MAKE_RESULT(122, 8)    // 0x107a (2122-0008): sync while networking is off
#define BCAT_RESULT_NO_CACHE           MAKE_RESULT(122, 10)   // 0x147a (2122-0010): sync online with no local cache
#define BCAT_RESULT_CANCELLED          MAKE_RESULT(122, 100)  // 0xc87a (2122-0100): sync cancelled by CancelSyncDeliveryCacheRequest / reset
#define BCAT_RESULT_IO_ERROR           MAKE_RESULT(122, 200)  // 0x1907a (2122-0200): real I/O, integrity, or path/symlink error

#define BCAT_NAME_SIZE         32u
#define BCAT_MAX_NAME_LEN      31u
#define BCAT_MAX_DIRS          100u
#define BCAT_MAX_FILES_PER_DIR 100u
#define BCAT_MAX_TOTAL_ENTRIES 512u
#define BCAT_MAX_FILE_SIZE     (32ull * 1024ull * 1024ull)
#define BCAT_MAX_TOTAL_SIZE    (32ull * 1024ull * 1024ull)
#define BCAT_MAX_MANIFEST_SIZE (256u * 1024u)
#define BCAT_MANIFEST_FILENAME "bcat_manifest.txt"

// Wire layout of nn::bcat::DeliveryCacheDirectoryEntry (0x38 bytes, verified from sdk f_70080a9ea8).
typedef struct {
    char name[BCAT_NAME_SIZE];  // +0x00: NUL-padded FileName
    int64_t size;               // +0x20: byte length
    uint8_t digest[16];         // +0x28: 128-bit MD5 digest
} BcatDirEntry;

// Set the active title's 64-bit program ID (called from runtime/main.c after reading main.npdm).
// Default cache root when LARECOMP_BCAT_DIR is unset: "bcat/<16-hex-lowercase-title-id>".
void bcat_set_title_id(uint64_t program_id);

// Programmatic cache directory override (primarily for tests). NULL or "" restores env/default resolution.
void bcat_set_cache_dir(const char *dir);

// Name validators matching Violet 4.0.0 SDK (DirectoryName::IsValid f_70080a3690, FileName::IsValid f_70080a3614).
bool bcat_dirname_valid(const char raw[BCAT_NAME_SIZE], char out[BCAT_NAME_SIZE]);
bool bcat_filename_valid(const char raw[BCAT_NAME_SIZE], char out[BCAT_NAME_SIZE]);

// Self-contained RFC 1321 MD5 helper (exposed for tests).
void bcat_md5(const uint8_t *data, size_t len, uint8_t out[16]);

// Full cache directory validation using bcat.c's exact manifest, symlink, size, and MD5 rules.
bool bcat_cache_dir_valid(const char *root);

// Optional opt-in cache fetch hook invoked ONLY when net_is_enabled() is true and the sync finds no usable local cache:
// none at all, or one whose content is invalid (bad manifest, missing file, size/MD5 mismatch). A valid cache is never
// downloaded over, and neither is one that is merely unreadable (permissions, symlink, I/O error): those report an error.
// The same rule applies to the cancel-aware variant below. Returns true if a validated cache was installed at dest_dir
// so bcat can load it; on failure the previous (damaged) folder is left in place.
typedef bool (*BcatFetchHook)(uint64_t title_id, const char *dest_dir);
void bcat_set_fetch_hook(BcatFetchHook fn);

// Cancel-aware fetch hook distinguishing committed install, offline abort, cancellation, and error.
typedef enum {
    BCAT_FETCH_FAILED = 0,
    BCAT_FETCH_OK = 1,
    BCAT_FETCH_OFFLINE = 2,
    BCAT_FETCH_CANCELLED = 3,
} BcatFetchOutcome;
typedef BcatFetchOutcome (*BcatFetchHookEx)(uint64_t title_id, const char *dest_dir, const volatile int *cancel_flag);
void bcat_set_fetch_hook_ex(BcatFetchHookEx fn);

// Local-only (never network) orphan backup recovery / tmp cleanup hook invoked when cache root is missing.
typedef void (*BcatRecoverHook)(const char *dest_dir);
void bcat_set_recover_hook(BcatRecoverHook fn);

#ifdef NEXTENDO_BCAT_TESTING
void bcat_test_reset(void);
int bcat_test_active_worker_count(void);
void bcat_test_set_spawn_fail(bool fail);
#endif
