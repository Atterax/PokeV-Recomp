# BCAT Local Cache Contract (PokeV-Recomp)

This document describes the Horizon BCAT (`bcat:u`, `bcat:s`, `bcat:a`, `bcat:m`) contract implemented in [`runtime/services/bcat.c`](../runtime/services/bcat.c) and [`runtime/services/bcat.h`](../runtime/services/bcat.h).

> **Scope:** This stage implements **local, manifest-verified BCAT cache reading only**. Automatic downloading or installation of packages from remote servers is intentionally out of scope. Never commit Nintendo or BCAT payload files to this repository.

---

## 1. Horizon CMIF Interfaces Implemented

Verified directly against Pokémon Violet 4.0.0's `exefs/sdk` CMIF proxy instantiations (`sdk_015.c` + `DT_JMPREL`):

| Interface | Command | Wire Arguments | Behavior |
|---|---|---|---|
| `IServiceCreator` (`bcat:u/s/a/m`) | `0` (`CreateBcatService`) | — | Returns `IBcatService` |
| `IServiceCreator` | `1` (`CreateDeliveryCacheStorageService`) | — | Returns `IDeliveryCacheStorageService` |
| `IServiceCreator` | `2` (`CreateDeliveryCacheStorageServiceWithApplicationId`) | `u64 app_id` @ `data+0` | Returns `IDeliveryCacheStorageService` scoped to `app_id` |
| `IBcatService` | `10100` (`RequestSyncDeliveryCache`) | — | Returns `IDeliveryCacheProgressService` |
| `IBcatService` | `10101` (`RequestSyncDeliveryCacheWithDirectoryName`) | `char dir[32]` @ `data+0` | Validates `dir` (`0x27a` if invalid), returns `IDeliveryCacheProgressService` |
| `IBcatService` | `10200` (`CancelSyncDeliveryCacheRequest`) | — | Returns `0` |
| `IBcatService` | `20100` (`RequestSyncDeliveryCacheWithApplicationId`) | `u32 flags` @ `+0`, `u64 app_id` @ `+8` | Returns `IDeliveryCacheProgressService` (`0x27a` if `< 16` bytes) |
| `IBcatService` | `20101` (`RequestSyncDeliveryCacheWithApplicationIdAndDirectoryName`) | `char dir[32]` @ `+0`, `u32 flags` @ `+32`, `u64 app_id` @ `+40` | Validates `dir`, returns `IDeliveryCacheProgressService` (`0x27a` if `< 48` bytes) |
| `IBcatService` | `20300` (`GetDeliveryCacheStorageUpdateNotifier`) | `u64 app_id` @ `+0` | Returns `INotifierService` (single cached unsignaled event) |
| `IDeliveryCacheProgressService` | `0` (`GetEvent`) | — | Returns signaled `KEvent` copy handle |
| `IDeliveryCacheProgressService` | `1` (`GetImpl`) | OutBuf `>= 0x200` bytes | Writes `status = 9` (`Done`) @ `+0`, `nn::Result` @ `+4`, zeros `+8..+0x1ff` (`0x27a` if `< 0x200`) |
| `IDeliveryCacheStorageService` | `0` (`CreateFileService`) | — | Returns `IDeliveryCacheFileService` |
| `IDeliveryCacheStorageService` | `1` (`CreateDirectoryService`) | — | Returns `IDeliveryCacheDirectoryService` |
| `IDeliveryCacheStorageService` | `10` (`EnumerateDeliveryCacheDirectory`) | OutRaw `i32 count`, OutBuf `char[32][]` | Lists validated directory names |
| `IDeliveryCacheDirectoryService` | `0` (`Open`) | `char dir[32]` @ `data+0` | Opens validated directory (including existing empty directories) |
| `IDeliveryCacheDirectoryService` | `1` (`Read`) | OutRaw `i32 count`, OutBuf `BcatDirEntry[0x38][]` | Copies `name[32]` + `int64 size` + `uint8 md5[16]` entries |
| `IDeliveryCacheDirectoryService` | `2` (`GetCount`) | OutRaw `i32 count` | Entry count in open directory |
| `IDeliveryCacheFileService` | `0` (`Open`) | `char dir[32]` @ `+0`, `char file[32]` @ `+32` | Re-validates size + MD5 and opens regular file |
| `IDeliveryCacheFileService` | `1` (`Read`) | InRaw `i64 offset`, OutRaw `u64 read`, OutBuf | Checks live `fstat` size, reads at `offset` (`0` bytes if `offset >= size`) |
| `IDeliveryCacheFileService` | `2` (`GetSize`) | OutRaw `i64 size` | Verified byte length |
| `IDeliveryCacheFileService` | `3` (`GetDigest`) | OutRaw `u8[16]` | Verified 128-bit MD5 digest |

---

## 2. Result Code Decisions (`Module 122`)

| Constant | Hex | Horizon Code | Meaning & Policy |
|---|---|---|---|
| `RES_OK` | `0x0` | `0000-0000` | Success. Sync returns `0` **only** when `net_is_enabled()` is true **and** the local cache passes full manifest, path, symlink, size, and MD5 verification. `Directory::Open` returns `0` for an existing empty directory (`GetCount` = `0`, `Read` = `0`). |
| `BCAT_RESULT_INVALID_ARGUMENT` | `0x27a` | `2122-0001` | Malformed `DirectoryName`/`FileName`, negative `Read` offset, missing input payload, or invalid buffer/command. |
| `BCAT_RESULT_FAILED_OPEN_ENTITY` | `0x47a` | `2122-0002` | **Strictly** for genuinely missing directories or files (e.g., `stadium` / `encountOutbreak` absent from a valid cache). Never used to mask I/O errors, corruption, or symlink escapes, and never returned for an existing empty directory. |
| `BCAT_RESULT_ALREADY_OPEN` | `0xc7a` | `2122-0006` | `Open` called on an already-open directory or file handle. |
| `BCAT_RESULT_NOT_OPEN` | `0xe7a` | `2122-0007` | `Read` / `GetCount` / `GetSize` / `GetDigest` called on an unopened handle. |
| `BCAT_RESULT_INTERNET_DENIED` | `0x107a` | `2122-0008` | Sync requested while networking is disabled (`!net_is_enabled()`). Fail-closed even if a valid local cache exists. |
| `BCAT_RESULT_NO_CACHE` | `0x147a` | `2122-0010` | Sync requested while online when no local cache directory or `bcat_manifest.txt` is present. Fail-closed; never simulates success. |
| `BCAT_RESULT_IO_ERROR` | `0x1907a` | `2122-0200` | Real host I/O error (`EACCES`/`EIO`), malformed manifest, truncated file (pre- or post-`Open`), size mismatch, MD5 mismatch, limit overflow, or path traversal / symlink escape attempt. |

---

## 3. Local Cache Layout & Validation Rules

### Cache root resolution order
1. Programmatic override via `bcat_set_cache_dir(dir)` (used by tests).
2. Environment variable `LARECOMP_BCAT_DIR` (recommended for isolated test runs so user data is untouched).
3. Default relative to data root: `bcat/<16-hex-lowercase-title-id>` (e.g., `bcat/01008f6008c5e000` for Pokémon Violet, `bcat/0100a3d008c5c000` for Pokémon Scarlet).

### Manifest format (`bcat_manifest.txt`)
A regular file (`O_NOFOLLOW`, ≤ 256 KiB) at `<cache_root>/bcat_manifest.txt`:

```text
# Comments and blank lines are ignored.
# File entry: <dir>/<file> <decimal_size_bytes> <32_hex_md5>
raid/event_01.bin 128 0123456789abcdef0123456789abcdef
# Optional explicit empty directory declaration: <dir>/
empty_dir/
```

### Enforced limits & security checks
- `DirectoryName`: 1–31 ASCII chars in `[A-Za-z0-9_-]`.
- `FileName`: 1–31 ASCII chars in `[A-Za-z0-9_.]`, must not end in `.`.
- No backslashes, no `..`, no absolute paths, no nested subdirectories (`<dir>/<file>` only), no duplicate or case-colliding names.
- Package limits: ≤ 100 directories, ≤ 100 files per directory, ≤ 512 total file entries, ≤ 32 MiB per file, ≤ 32 MiB total package size; manifest must declare at least one directory.
- Symlink & traversal defense: rejects symlinks/reparse points on **every component** of the configured cache root path (both parent directories and the final directory, whether absolute or relative, including `.` and `..` traversal without following symlinks), as well as on the manifest, every cache subdirectory, and every file (`fstatat(..., AT_SYMLINK_NOFOLLOW)` + component-wise `openat(..., O_NOFOLLOW | O_DIRECTORY)` + inode-matched `realpath` containment on POSIX; component-wise `FILE_ATTRIBUTE_REPARSE_POINT` + `_fullpath` containment on Windows).
  - **Note on OS-level symlinks:** on hosts where top-level OS directories are symlinks (e.g., `/home -> /var/home` on Fedora Atomic/Silverblue or `/tmp -> /private/tmp` on macOS), an absolute `LARECOMP_BCAT_DIR` must use the canonical non-symlinked path (e.g., `/var/home/...` or `/private/tmp/...`), or use a relative path under the data root (such as the default `bcat/<title_id>`).
- Integrity: every file's byte count and 128-bit MD5 are verified against `bcat_manifest.txt` during package validation and re-verified on `IDeliveryCacheFileService::Open`; `Read` additionally checks live `fstat` size to catch post-`Open` truncation. Overlong configured cache paths fail closed with `BCAT_RESULT_IO_ERROR` instead of being silently truncated.

---

## 4. Preparing a Local Test Cache (Without Bundling Protected Content)

To test with your own lawfully obtained or synthetic local BCAT directory in a scratch folder (never inside the repository):

1. Place your directories (`<dir>/<file>`) inside a scratch directory, e.g. `/tmp/bcat-test`.
2. Generate `bcat_manifest.txt` inside that directory:

```bash
python3 - /tmp/bcat-test <<'PY'
import hashlib, sys
from pathlib import Path

root = Path(sys.argv[1]).resolve()
lines = ["# local test BCAT manifest"]
for d in sorted(p for p in root.iterdir() if p.is_dir() and not p.is_symlink()):
    files = sorted(f for f in d.iterdir() if f.is_file() and not f.is_symlink())
    if not files:
        lines.append(f"{d.name}/")
    for f in files:
        data = f.read_bytes()
        lines.append(f"{d.name}/{f.name} {len(data)} {hashlib.md5(data).hexdigest()}")
(root / "bcat_manifest.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
PY
```

3. Point a scratch test run at that directory via `LARECOMP_BCAT_DIR=/tmp/bcat-test` (without touching real saves, settings, or user caches).
