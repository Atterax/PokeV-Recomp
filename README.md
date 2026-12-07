<div align="center">

<img src="docs/icon/icon_1024.png" alt="PokeV-Recomp icon" width="140">

<a href="https://recomplauncher.com/game/pokev-recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

# PokeV-Recomp (SV Recomp)

**A native PC port and static recompiler for *Pokémon Violet* and *Pokémon Scarlet* (v4.0.0), running directly on Vulkan.**

[![Release v0.13.0](https://img.shields.io/badge/release-v0.13.0-f5c84c?style=flat-square)](https://github.com/didslima/PokeV-Recomp/releases/tag/v0.13.0)
[![Platforms](https://img.shields.io/badge/platforms-Windows%20x64%20%7C%20Linux%20x86__64-2563eb?style=flat-square)](#downloads)
[![License: MIT](https://img.shields.io/badge/license-MIT-10b981?style=flat-square)](LICENSE)

**English** · [Português (Brasil)](README.pt-BR.md)

[Downloads](#downloads) ·
[What's New](#whats-new--v0130) ·
[Features](#features) ·
[Getting Started](#quick-start) ·
[Report an issue](../../issues) ·
[Releases](../../releases)

</div>

---

> [!WARNING]
> **Work in progress: expect bugs and crashes.**
> PokeV-Recomp is still at an early stage. Even in my own testing and my friends', there are graphical glitches,
> performance drops and crashes, and you will probably run into others. Please be patient, and help us by
> [reporting bugs and crashes](../../issues) (with your `logs/play.log` file when you can): every report helps
> improve the project.
>
> I inherited this project from [fabioschmidt01](https://github.com/fabioschmidt01), since he was going to focus on Legends Arceus. Big thanks @fabioschmidt01, it has been a great project.

## What's New — v0.13.0

**PokeV-Recomp v0.13.0** ([release notes](docs/releases/v0.13.0.md)) delivers **end-to-end Nextendo Online Tera Raid Battles** between two independent instances ([#106](../../pull/106)):

- **Online Tera Raid Multiplayer Validated (2 Independent Instances, Link Code):**
  - Validated end-to-end on Pokémon Violet 4.0.0 between two independent PokeV-Recomp instances with separate Nextendo accounts: private Link Code room creation, client join, synchronized battle start and completion, and Pokémon capture (**offline mode / `net_enabled = 0` remains the default**).
  - *Not yet validated:* public/random matchmaking, 3–4 player groups, cross-network (WAN) multiplayer, Link Trade, Link Battle, Surprise Trade, Poké Portal News, or Pokémon Scarlet online.
- **Networking & TLS/SNI Fixes (`sfdnsres`, `ssl`, `nsd`):**
  - Implemented `sfdnsres` `GetHostByNameRequestWithOptions` (`cmd 10`) and `GetHostByNameRequest` (`cmd 2`) with Horizon OS `hostent` IPv4 serialization.
  - Fixed `ssl:IConnection` ABI command IDs (`cmd 22/23` = `SetOption`/`GetOption`, `cmd 26/27` = `SetNextAlpnProto`/`GetNextAlpnProto`) while preserving full TLS peer and hostname verification.
  - Added Horizon OS `%` → `lp1` expansion in `nsd:u` and preserved the original Nintendo SNI under Nextendo (`sni-router`).
- **Clean-Room Synthetic `NgWord2` (`0100000000000823`) System Data Fallback (`fs`, `romfs_build`):**
  - Eliminates the `2002-1001` / `svcBreak` abort in `nn::ngc::ProfanityFilter` at raid battle start by serving an in-memory 3,164-byte RomFS (`2,616 B <= 0x2000` mount cache) with `version.dat` and 51 shared 24-byte RFC 1952 GZIP empty Aho-Corasick automata — zero Nintendo copyrighted data, prioritizing any user-provided `systemdata/0100000000000823.bin`, and leaving DLC/AOC completely independent.

*(Earlier improvements from [`v0.12.0`](docs/releases/v0.12.0.md) — Plug-and-Play Nextendo Online, Launcher Play Gate, Union Circle validation, RecompLauncher Verified Copies — and prior releases remain included; `GAMELIB_ID` (`65ac11c64c56a0bb`) is unchanged so existing generated game code does not need to be rebuilt.)*

## Downloads

| Platform | Package | Notes |
|---|---|---|
| **Linux x86_64** | [`PokeV-Recomp-linux-x86_64.AppImage`](https://github.com/didslima/PokeV-Recomp/releases/download/v0.13.0/PokeV-Recomp-linux-x86_64.AppImage) | Portable AppImage (`GLIBC_2.35` baseline), includes `zaimport` & `zaprompts` |
| **Windows x64** | [`PokeV-Recomp-windows-x64.zip`](https://github.com/didslima/PokeV-Recomp/releases/download/v0.13.0/PokeV-Recomp-windows-x64.zip) | Portable ZIP built with MSYS2 UCRT64 & .NET 8 |
| **Checksums** | [`SHA256SUMS`](https://github.com/didslima/PokeV-Recomp/releases/download/v0.13.0/SHA256SUMS) | Verify download integrity |
| **Release Notes** | [`docs/releases/v0.13.0.md`](docs/releases/v0.13.0.md) | Full changelog, BETA notice & known limitations |

> [!NOTE]
> Release downloads are published for **Linux x86_64** and **Windows x64**. macOS (Apple Silicon) builds are validated in CI, but no downloadable macOS release package is published yet.

<p align="center">
  <img src="docs/start_screen.jpg" alt="PokeV-Recomp launcher and start screen" width="820">
</p>

<details>
<summary><strong>Previous release history (v0.0.23 – v0.8.0)</strong></summary>

> - **[v0.6.0](../../releases/tag/v0.6.0):**
>   - **Cheats Section (`PKHeX.Core`, [#76](../../pull/76)):** Dedicated **Cheats** tab in the launcher with
>     independent **Pokémon Violet** / **Pokémon Scarlet** selection, categories, search filter, clickable inline
>     manual quantity editing (`1–999`, plus `±10` buttons), **Apply** / **Apply all in category**, automatic
>     dated backups (`backup-YYYYMMDD-HHMMSS`), and `SwishCrypto` checksum validation for **Master Balls**,
>     **Golden Bottle Caps**, **Rare Candies**, **Ability Capsules**, **Ability Patches**, and **All TMs**.
> - **[v0.5.0](../../releases/tag/v0.5.0):**
>   - **Independent Saves & Files Tabs ([#75](../../pull/75)):** `Saves` and `Files` each have their own
>     **Pokémon Violet** / **Pokémon Scarlet** selector independent of `Play` (managing `save/` vs `save/scarlet/`,
>     backups, import/export, per-game directories, build cache, DLC count, and shared `Game Font`).
>   - **Shared Mods with Per-Game Preferences:** `mods/<name>/romfs` remains a shared library with deterministic
>     load order (`mods_order`), a global toggle (`mods_off`), and independent per-game toggles (`mods_violet_off`,
>     `mods_scarlet_off` in `larecomp.ini`, backward-compatible with `v0.4.0`).
>   - **Global Settings:** graphics, audio, controls, performance, and interface settings apply globally across both games.
> - **[v0.4.0](../../releases/tag/v0.4.0):**
>   - **Native Violet / Scarlet Selector & Coexistence ([#74](../../pull/74)):** Choose between **Pokémon Violet 4.0.0**
>     and **Pokémon Scarlet 4.0.0** directly in the launcher (`active_game` in `larecomp.ini`, `--game-slot`) within the
>     same data root, with independent saves (`save/save_0` vs `save/scarlet/save_0`) and DLC (`aoc/<title_id>.bin`),
>     and non-destructive backward compatibility with existing `v0.3.0` installations.
>   - **Shared Content-Addressed Compilation Cache:** Common generated C chunks are compiled once into
>     `cache/objects/<env_hash>/<source_hash>.o` and reused across both games (~99.88% object reuse in real-dump
>     benchmarks, `gamebuild` `473s` → `111s`).
> - **[v0.3.0](../../releases/tag/v0.3.0):** Added **Pokémon Scarlet 4.0.0** (`421C5411B487EB4D`) support ([#73](../../pull/73))
>   with isolated saves (`save/scarlet/save_0`).
> - **[v0.2.0](../../releases/tag/v0.2.0):**
>   - **Graphics & Rendering:** DLAA object-motion vector fixes for black lines on Tera Raid bosses ([#66](../../pull/66));
>     Tera Raid catch camera and 60 fps timeline/indoor camera fixes ([#65](../../pull/65), [#59](../../pull/59),
>     [#61](../../pull/61)); Poké Ball ground depth clamp ([#57](../../pull/57)), facial expression storage-snapshot fix
>     ([#60](../../pull/60)), and kernel wait-spin optimization ([#58](../../pull/58)); ultrawide rendering and
>     cinematic presentation improvements preserving native 16:9 aspect ratio with opaque black pillarbox/letterbox bars
>     for pre-rendered and planar Bink cinematics on 32:9, 21:9, and 16:10 displays while gameplay stays full-width
>     ([#67](../../pull/67), [#69](../../pull/69); `LARECOMP_WIDE_MOVIE_BOX=0` disables).
>   - **Linux Support & Cross-Platform:** Updated `PokeV-Recomp-linux-x86_64.AppImage` distribution with `SHA256SUMS`
>     verification, Windows ZIP auto-updater ([#63](../../pull/63)), continued RecompLauncher integration work (*in
>     development*: opt-in support merged in [#50](../../pull/50) and validated on Linux, with full cross-platform
>     validation still in progress), and ongoing cross-platform compatibility work for Linux, Windows, and macOS
>     (Linux and Windows builds are published in [Releases](../../releases); macOS builds are not yet released).
>   - **Upgrading from v0.1.0/v0.1.1 triggers a one-time game-code recompilation (`GAMELIB_ID` updated for 60 fps fixes).**
> - **[v0.1.1](../../releases/tag/v0.1.1):** Async GitHub update checker & release notes modal ([#54](../../pull/54),
>   [#62](../../pull/62)), pre-release channel option ([#56](../../pull/56)), and one-click Linux AppImage auto-updater
>   with SHA-256 verification ([#55](../../pull/55)).
> - **v0.1.0:** RecompLauncher integration (*in development*; `recomplauncher.json`, `--prepare` / `--play`, save and data-root
>   support; [#50](../../pull/50)), water reflections (SSPR & planar) with F1 water options and waterfall/distance
>   fixes ([#44](../../pull/44)), Miraidon/Koraidon 60 fps jump fix ([#48](../../pull/48)), long-session frame-rate &
>   DLAA mirror fixes ([#45](../../pull/45)), map place-name missing-letter / storage-overlap fix ([#46](../../pull/46)),
>   and compute UBO staging from secondary guest memory pools ([#43](../../pull/43), [#27](../../issues/27)).
>   **The game code is recompiled once (10-30 min) when upgrading from v0.0.30.**
> - **v0.0.30:** a workaround for the GPU stop on NVIDIA when a Terastallized Water-type move plays its effect
>   (`GPU did not finish submission ...`, kernel Xid 109; seen with Kyogre's Water Spout): one particle draw of that
>   effect now uses the equivalent vertex shader of the draw before it ([#22](../../issues/22),
>   [details](docs/issue-22-gpu-hang.md); `LARECOMP_ISSUE22_FIX=0` turns it off). The cause is not known, and it was
>   tested only on an NVIDIA RTX 5070 Ti on Linux. The game-code generator now resolves jump tables whose bounds check
>   is far from the jump, the likely cause of the `no function at 7001d1e7a8` / `...8c8` crashes ([#42](../../pull/42),
>   for [#18](../../issues/18) / [#19](../../issues/19); not yet confirmed in play). **The game code is recompiled
>   once (10-30 min) when upgrading from v0.0.29.**
> - **v0.0.29:** F1 > World detail and high-detail frame-rate optimizations ([#17](../../pull/17), [#25](../../pull/25)),
>   black / see-through frames after pressing "Battle" fixed ([#26](../../pull/26)), title-screen sound via `hwopus` +
>   `libopus` ([#28](../../pull/28)), DLAA per-object character motion vectors, fade-grid fix and post-resolve UI
>   ([#29](../../pull/29)), resilient Windows `lasgame.dll` replacement ([#31](../../pull/31)), AMD GPU write-hazard and
>   automatic GPU slow-frame diagnostics ([#35](../../pull/35), [#36](../../pull/36)), and standalone `PokeV-Recomp`
>   packaging & cross-platform CI ([#30](../../pull/30), [#32](../../pull/32)–[#40](../../pull/40)). **No game-code
>   recompilation is needed when upgrading from v0.0.28.**
> - **v0.0.28, 12 community pull requests:** a crash entering cities fixed, black / stretched triangles around NPCs and in
>   the sandstorm and fog gone, NPCs keep their eyebrows up close, smooth sky, UI animations at the right speed at
>   60 fps, working ambient occlusion and indirect light, controller stick dead zone (map magnifier / fast travel),
>   NVIDIA DLAA, 32:9 ultrawide, and F1 options for how many people are shown and how far models keep full detail
>   (by [Atterax](https://github.com/Atterax) and [didslima](https://github.com/didslima), #5 to #16).
> - **Hair no longer glows purple / cyan** (found and fixed by [Atterax](https://github.com/Atterax), [#4](../../pull/4)).
>   Some safeguards in this fix are still to be added.
> - **Normal game speed below 60 fps**: no more slow motion at 40-50 fps.
> - **No more white specks** along triangle edges on Intel and AMD GPUs.
> - **Linux**: PokeV-Recomp's own data folder, and other games' files are refused instead of being compiled over
>   (by [didslima](https://github.com/didslima), [#2](../../pull/2)).
> - The supported game version is shown correctly as **4.0.0** (reported by Atterax, [#3](../../issues/3)).

</details>

**PokeV-Recomp** (SV Recomp) turns the Nintendo Switch code of *Pokémon Violet* and *Pokémon Scarlet* into a native 64-bit program for Windows and Linux.
The game's ARM64 machine code is translated ahead of time into C and compiled for x86-64 on your own PC. The Switch's
operating system services, file system, audio and NVN graphics are re-implemented on top of Vulkan.

**No emulator runs while you play.** The game's code executes natively on your CPU and GPU.

> [!IMPORTANT]
> **You need your own copy of the game.** PokeV-Recomp does not include any game code, ROM, asset, texture, font or
> encryption key, and never will. You provide the files from the game you own; the recompilation happens locally on
> your machine.

---

## Current status

This is an early, in-development port. The game boots, loads a save and is playable in the open world, but it is not
finished and has only been tested on one machine (Intel Arc B580, Xeon E5-2650 v4, Windows 10).

**Known issues**

- The frame rate is unsteady in the open world (around 40 fps on the test machine, with drops), and there are hitches
  the first time each shader is compiled.
- Both *Pokémon Violet* 4.0.0 and *Pokémon Scarlet* 4.0.0 are supported through the same executable and can coexist
  in the same data folder using the launcher's **Pokémon Violet | Pokémon Scarlet** selector:
  - Existing v0.3.0 installations in `extracted/` are preserved in place without migration; the second game is stored
    in `games/scarlet/` (or `games/violet/` if `extracted/` already holds Scarlet).
  - Saves (`save/save_0` for Violet, `save/scarlet/save_0` for Scarlet) and DLC (`aoc/<title_id>.bin`) are isolated.
  - Common compiled chunk objects are shared in `cache/objects/<env_hash>/<source_hash>.o` (keyed by compiler, flags,
    headers, and generated C SHA-256), while `gamelib_entry` and `lasgame` stay per-game — preparing the second game
    reuses ~99.9% of compiled objects.
  - `mods/` and `larecomp.ini` remain shared across the data folder.
- **Linux is barely tested.** Releases include an AppImage built automatically from the same code. A contributor
  started it and checked the setup on Bazzite (RTX 5070 Ti); nobody has reported a full play session yet. Reports are welcome ([docs/linux.md](docs/linux.md) lists what to include).
- **Character profile photograph aspect ratio distortion** (*Open / Needs investigation*):
  - **Location**: Uva Academy Enrollment Application screen, early game.
  - **Description & reproduction**: During character creation at the beginning of the game, the character profile photograph appears squashed/distorted.
  - **Comparison & classification**: Reproduces identically both with and without `LARECOMP_WIDE_MOVIE_BOX=0` (pre-existing issue, unrelated to the ultrawide pre-rendered cutscene fix).
  - **Suggested investigation**: Trace the profile image texture dimensions, upload path, and rendering viewport/scaling behavior.

Every fix and its validation state is logged in
[HISTORICO_CORRECOES_E_DESENVOLVIMENTO.md](HISTORICO_CORRECOES_E_DESENVOLVIMENTO.md) (in Portuguese).

---

## Features

### Launcher & Game Management
- **Pokémon Scarlet & Violet Support (`v0.3.0`–`v0.4.0`)**: Native **Pokémon Violet | Pokémon Scarlet** selector in RecompLauncher (`4.0.0` + DLC) within one data root, sharing ~99.9% of compiled C object chunks (`cache/objects/`).
- **Pokémon Party Display (Improved in `v0.6.1`)**: Displays all 6 party slots (`PK9` `0x158` stride) with per-game save isolation, runtime-extracted RomFS sprites (`trpmcatalog` + BC2/BC3/BC7 decoding), form mapping, and Poké Ball fallback.
- **Cheat Management (Introduced in `v0.6.0`)**: Dedicated **Cheats** tab powered by `PKHeX.Core` with independent Violet/Scarlet selection, categories, search, inline quantity editing (`1–999` + `±10`), batch apply, automatic dated backups, and `SwishCrypto` checksum validation for Master Balls, Rare Candies, Golden Bottle Caps, Ability Capsules/Patches, and legal TMs.
- **Exp. Candies & Shiny Charm (Added in `v0.7.0`)**: Exp. Candy XS–XL quantities (`1–999`) and a Shiny Charm ON/OFF toggle read from the save. Turning it off is allowed only while the Paldea Pokédex is incomplete, and it never changes event flags.
- **Trade Evolution → Level Evolution (Added in `v0.8.0`)**: Session-only **F1 → Cheats** gameplay toggle (starts off, never saved to config or saves, separate from the launcher's offline save editor) enabling all 16 trade-evolution routes by level-up, preserving held items except King's Rock on Kantonian Slowpoke → Slowking.
- **Save Management (`v0.5.0`)**: Independent **Saves** and **Files** tabs managing `save/` (Violet) and `save/scarlet/` (Scarlet), dated backups, import/export, and per-game directories.
- **Mod Management (`v0.5.0`)**: Shared `mods/<name>/romfs` library layered over game files with deterministic load order (`mods_order`), a global toggle (`mods_off`), and independent per-game toggles (`mods_violet_off`, `mods_scarlet_off`). A Brazilian Portuguese translation by [PKG Traduções](https://pkgtraducoes.com.br/) installs this way (not included: get it from them).
- **Global Settings & Automatic Updates**: Graphics, audio, controls, performance, and interface settings apply globally; async update checker supports SHA-256 verified updates on Linux AppImage and Windows ZIP.

### Performance & Graphics (F1 Menu)
- **Performance**: 30 or 60 fps target, internal resolution scale with optional dynamic resolution, and multi-threaded texture unpacking scaled to CPU thread count.
- **Graphics**: Bilinear, AMD FSR 1, Intel XeSS, AMD FSR 2 (temporal), SMAA, ambient occlusion (XeGTAO), indirect light, water reflections (SSPR & planar), shadow controls, HDR output, and HD texture pack (`textures/hd/`) toggle.
- **Controls**: Gamepads via SDL3 (Xbox, DualShock 4, DualSense, Switch Pro Controller, Steam Deck) plus keyboard and mouse with rebindable keys.

---

## Supported versions

| Game | Title ID | Version | `main` build ID | Status |
|---|---|---|---|---|
| **Pokémon Violet** | `01008F6008C5E000` | **4.0.0** (update v786432) | `709BFD6611529864` | Supported |
| **Pokémon Scarlet** | `0100A3D008C5C000` | **4.0.0** (update v786432) | `421C5411B487EB4D` | Supported |

---

## Requirements

| Component | Expected minimum (not tested) | Tested |
|---|---|---|
| **Operating system** | Windows 10/11 64-bit, or Linux x86-64 with glibc 2.35+ | Windows 10 |
| **Processor** | x86-64 with AVX2, 4 cores | Intel Xeon E5-2650 v4 (12 cores / 24 threads) |
| **Graphics card** | Vulkan 1.3, 4 GB of video memory | Intel Arc B580 (12 GB) |
| **Memory** | 8 GB | 16 GB |
| **Storage** | ~15 GB free | SSD |

---

## Quick start

1. Download `PokeV-Recomp-windows-x64.zip` from the [Releases](../../releases) page (Linux:
   `PokeV-Recomp-linux-x86_64.AppImage`, untested - make it executable and run it; the steps below are the same).
2. Extract it into a folder you can write to (for example `C:\Games\PokeV-Recomp`).
3. Have your own copy of the game ready, in one of these forms:
   - the game extracted (`exefs` and `romfs` folders) at version **4.0.0** - no keys needed; or
   - your dump: the base game (`.xci` or `.nsp`), the **4.0.0 update** (`.nsp`) and the `prod.keys` from your own
     console.
4. Run `PokeV-Recomp.exe`.
5. On the start screen, choose the folder with your game files and click **Set up the game**.
   The game's version is checked first: only Pokémon Violet 4.0.0 and Pokémon Scarlet 4.0.0 are set up (other versions
   and other games' files are refused, with the reason on screen). On Linux, the game files, saves and settings live in
   `~/.local/share/pokev-recomp` (see [docs/linux.md](docs/linux.md)); `prod.keys` is also found in `~/.switch`.
6. The first setup recompiles the game's code on your PC. It takes 10 to 30 minutes depending on the CPU and happens
   once (again only when an update changes how the code is generated).
7. Click **Play**.

---

## Controls

Keyboard movement is on **W / A / S / D** and the camera follows the mouse. Every key and button can be seen and
changed in the F1 menu.

| Key | Action |
|---|---|
| F1 | Settings menu |
| F9 | Dump the next frame's render passes into `build/` (diagnostics) |
| F10 | Performance overlay |
| F11 | Toggle fullscreen |
| F12 | Save a screenshot to `screenshots/` |

---

## Contributors

Thank you to everyone who reported problems and sent fixes: without them these bugs would not have been found.

- **[Atterax](https://github.com/Atterax)**: found and fixed the purple / cyan hair - the shader translator ignored
  the condition code of branches, so the lighting took the wrong path for hair ([#4](../../pull/4)); reported that the
  supported update is the game's 4.0.0, not 3.0.1 ([#3](../../issues/3)); added `LARECOMP_CLOCK` for repeatable tests.
  In v0.0.28: NPC eyebrows / eyelashes ([#5](../../pull/5)), stick dead zone ([#6](../../pull/6)), banded sky
  ([#7](../../pull/7)), crash entering a city ([#8](../../pull/8)), stretched triangles in sandstorm / fog
  ([#9](../../pull/9)), black triangles following NPCs ([#10](../../pull/10)), UI animations at 60 fps
  ([#11](../../pull/11)), NVIDIA DLAA ([#12](../../pull/12)), ambient occlusion and indirect light
  ([#13](../../pull/13)), F1 > People shown ([#15](../../pull/15)) and People / Pokémon detail ([#16](../../pull/16)).
  In v0.0.29: F1 > World detail and high-detail frame-rate work ([#17](../../pull/17), [#25](../../pull/25)), battle
  black / see-through frames fixed ([#26](../../pull/26)), `hwopus` audio ([#28](../../pull/28)) and DLAA motion / UI
  fixes ([#29](../../pull/29)). In v0.1.0: water reflections & F1 water options ([#44](../../pull/44)), long-session
  frame-rate & DLAA mirror fixes ([#45](../../pull/45)), map text storage-overlap copies ([#46](../../pull/46)), and
  Miraidon's 60 fps jump fix ([#48](../../pull/48)). In v0.2.0: Poké Ball ground depth clamp ([#57](../../pull/57)),
  kernel wait-spin optimization ([#58](../../pull/58)), 60 fps catch & Tera Raid camera fixes ([#59](../../pull/59),
  [#65](../../pull/65)), neutral-pose face fix ([#60](../../pull/60)), 60 fps indoor camera ([#61](../../pull/61)), and
  Tera Raid boss DLAA motion-vector lines fix ([#66](../../pull/66)).
- **[didslima](https://github.com/didslima)**: tested the Linux AppImage on Bazzite, reported that it shared Legends:
  Arceus's data folder ([#1](../../issues/1)) and fixed it: PokeV-Recomp's own data folder, only Pokémon Violet's
  files accepted, PokeV-Recomp names in the AppImage, with tests ([#2](../../pull/2)). In v0.0.28: 32:9 ultrawide
  support - Hor+ camera and the HUD, menus and title art kept at 16:9 ([#14](../../pull/14)). In v0.0.29: standalone
  `PokeV-Recomp` identity ([#30](../../pull/30), [#32](../../pull/32), [#34](../../pull/34)), resilient `lasgame.dll`
  cache replacement ([#31](../../pull/31)), AMD GPU write & automatic slow-frame diagnostics ([#35](../../pull/35),
  [#36](../../pull/36)), Metal/runtime fixes ([#39](../../pull/39)), and cross-platform CI + 57-run test suite
  ([#33](../../pull/33), [#37](../../pull/37), [#38](../../pull/38), [#40](../../pull/40)). In v0.0.30: the Terastallized
  Water move GPU-hang workaround ([#22](../../issues/22)) and distant-guard jump tables in the generator
  ([#42](../../pull/42)). In v0.1.0: compute UBO staging from secondary guest memory pools ([#43](../../pull/43),
  [#27](../../issues/27)) and RecompLauncher integration ([#50](../../pull/50)). In v0.1.1: async update checker &
  release notes UX ([#54](../../pull/54), [#62](../../pull/62)), pre-release channel ([#56](../../pull/56)), and Linux
  AppImage auto-updater ([#55](../../pull/55)). In v0.2.0: Windows ZIP auto-updater ([#63](../../pull/63)) and
  ultrawide cinematic aspect preservation & pillarboxing ([#67](../../pull/67), [#69](../../pull/69)).

Reports and pull requests are welcome: see [CONTRIBUTING.md](CONTRIBUTING.md).

---

## Credits & acknowledgements

- **Peiikai**: creator of [LAS Recomp](https://github.com/peiikai/LASRecomp) - the static recompiler, the runtime
  architecture and the Maxwell shader translator this project is built on.
- **Hexveil404**: creator of [PokeZ-ARecomp](https://github.com/Hexveil404/PokeZ-ARecomp), which brought the Switch OS
  services and the Pokémon engine support.
- **fabioschmidt01 & Antigravity**: architecture, Intel Xeon multi-threading, Intel Arc B580 tuning, Intel XeSS
  integration, and the Pokémon Violet & Arceus ports.
- **Ryujinx project**: behavioural reference for the Switch kernel and the NVN GPU.
- **[PKG Traduções](https://pkgtraducoes.com.br/)**: the Brazilian Portuguese translation mod (distributed by them).
- **Open-source libraries**: SDL3, FFmpeg, Dear ImGui, Vulkan Memory Allocator, Shaderc, XeGTAO, LibHac, Intel XeSS SDK.

PokeV-Recomp's own code is under the [MIT license](LICENSE); the components in `third_party/` keep their own licenses.

---

## Legal notice

*PokeV-Recomp* is a fan-made research and preservation project. It is **not** endorsed by, affiliated with or sponsored
by Nintendo, Game Freak, Creatures Inc. or The Pokémon Company. *Pokémon*, *Pokémon Scarlet* and *Pokémon Violet* are
trademarks of their respective owners. No Nintendo code, game binary, texture, model or font is distributed in this
repository or in its releases.
