# HD textures: how the pack is made, and what the release ships for it

**Files > HD Textures** on the start screen makes an HD texture pack from the player's own game files. The helper
`zahd` (`tools/za/hd_pack.py`, frozen by `tools/zahd.spec`) reads the game's colour textures out of `romfs.bin`. It
scales each one 2x with Real-ESRGAN on the graphics card, encodes it as BC7 with its mip levels, and writes it to
`textures/hd/<hash>.dds`. The runtime then draws that file in place of the game's texture
(`runtime/nvn/vulkan/textures.c`, `runtime/nvn/hd_read.c`).

Nothing of the game is shipped: the pack is made on the player's machine, from their files.

## What the run checks

- **`textures/hd/pack.txt`** records the texture hash that names the files (`hash tex_hash_full 1`). A change to
  `tex_hash_full` (`runtime/nvn/tex_hash.h`) has to raise `TEX_HASH_PACK_VERSION`. `tools/test_tex_hash.py` fails until
  it does: it compares fixed values with both the runtime's hash and `hd_native`'s. The runtime won't use a pack made
  for another hash and logs why, and the start screen asks the player to make the pack again.
- **Errors from the tools go to `textures/hd.log`.** If Real-ESRGAN or texconv makes nothing for a whole batch (no
  Vulkan GPU it can use, an antivirus blocking it), the run stops at once with exit code 4. It doesn't go on for hours
  making nothing.
- **Free disk space is checked** before the run starts (the files still to write, plus the work files) and again before
  each batch. If there isn't enough, the run stops with exit code 5.
- **Every texture is checked at the end.** Each one must be in `textures/hd` as a `.dds` that the runtime's own parser
  accepts (`hd_dds_layout`, built into `hd_native`) or as a `.png`, unless it is known to be data rather than colour.
  If any are missing, the run exits with code 3 and lists them in `textures/hd.missing`, and Continue tries them again.
  On a resume, any `.dds` that isn't readable is made again.
- **`textures/hd.status`** holds how the last run ended. The start screen only shows the pack as ready after a run
  that ended with 0.
- **Small textures come first** (up to 256 px). They are most of the count but little of the time.

## What it takes

These figures were measured once: Pokémon Violet on an RTX 4060, Ryzen 7 5700X.

- **Time:** about 11.6 h without a break, with the GPU at about 95%.
- **Disk:** about 30 GB for the pack, which has 15,961 `.dds` files. A further 2,279 textures were skipped as data. The
  4,320 textures that are 1024 px or larger come out at 2048 px, and they make up most of the size.

These are observations, not guarantees. Before it starts, the start screen asks for confirmation. It says how much
free space the run needs on that drive, how much the drive has, and that the run turns on HD textures in Settings >
Textures.

## Components shipped in `zahd/` (Windows release)

Every file taken from the official releases is pinned by SHA-256 in `tools/za/hdtools.sha256`, licences included.

- `tools/za/dist.sh` stops if any download or cached copy doesn't match, and checks the copies it puts in `zahd/tools`
  again.
- `build-all.yml` checks the same files inside the release ZIP.
- texconv's hash is the one GitHub lists for the release asset.
- Real-ESRGAN's 2022 release lists no hash, so its zip is pinned as first fetched. Its size matches the release's
  listing: 45,474,481 bytes.

| Component | Version and source | Licence | Licence file shipped |
|---|---|---|---|
| Real-ESRGAN ncnn Vulkan (`realesrgan-ncnn-vulkan.exe`) | `realesrgan-ncnn-vulkan-20220424-windows.zip` from [Real-ESRGAN v0.2.5.0](https://github.com/xinntao/Real-ESRGAN/releases/tag/v0.2.5.0); the program is [Real-ESRGAN-ncnn-vulkan](https://github.com/xinntao/Real-ESRGAN-ncnn-vulkan) v0.2.0 | MIT | `zahd/tools/realesrgan/LICENSE-realesrgan-ncnn-vulkan.txt` |
| ncnn (inside that program) | [Tencent/ncnn](https://github.com/Tencent/ncnn) 20220420 | BSD 3-Clause | `zahd/tools/realesrgan/LICENSE-ncnn.txt` |
| `realesrgan-x4plus` model (`models/realesrgan-x4plus.bin`, `.param`) | the same zip | BSD 3-Clause (Real-ESRGAN) | `zahd/tools/realesrgan/LICENSE.txt` |
| `vcomp140.dll` (OpenMP runtime the program needs) | the same zip | Microsoft Visual C++ redistributable | (shipped in the official zip as it is) |
| texconv (`texconv.exe`) | [DirectXTex may2026](https://github.com/microsoft/DirectXTex/releases/tag/may2026) | MIT | `zahd/tools/texconv-LICENSE.txt` |
| ooz (`ooz.dll`: reads the game's Oodle-compressed packs) | `third_party/ooz` ([powzix/ooz](https://github.com/powzix/ooz) 05038060) | GPL v3 or later | `zahd/COPYING-GPLv3.txt` |
| `hd_native` (the hash, the `.dds` check, the deswizzle) | `tools/za/hd_native.c` (this repository) | MIT (`LICENSE`) | - |
| zahd's Python and its packages (frozen by PyInstaller) | Pillow, numpy, texture2ddecoder (pinned in `dist.sh`) | MIT-CMU (Pillow), BSD 3-Clause (numpy), MIT (texture2ddecoder); PyInstaller's bootloader: GPL v2 with its exception for frozen programs | - |

Because ooz is inside it, `zahd` is distributed under the GPL v3, like `zaprompts`. Its complete source is this
repository: `tools/za/hd_pack.py`, `tools/za/trinity.py`, `tools/za/hd_native.c`, `tools/zahd.spec` and
`third_party/ooz`. PokeV-Recomp itself doesn't link or load it: the start screen runs it as its own process.

## Not covered

- **Linux and macOS** don't get the pack maker in their releases. The tools are only bundled for Windows. Run from
  source, `hd_pack.py` works there with a Real-ESRGAN build in `tools/hdtools/realesrgan`. Without texconv it writes
  `.png` files instead of BC7, which take 4x the GPU memory.
