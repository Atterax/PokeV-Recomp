# Pokémon Z-A HD texture pack, straight from your own game files (no playing through to dump them): every colour
# texture (albedo, emissive, UI art) upscaled 2x by Real-ESRGAN and stored as BC7 with mipmaps in
# textures/hd/<hash>.dds, which runtime/nvn/vulkan/textures.c draws in the game's texture's place (setting tex_hd /
# F1 > Textures: Original / HD). Normal maps and masks (roughness, AO, ...) keep the game's own: an upscaler's
# "detail" in those reads as lighting noise.
#
# Stages (all four by default; each skips what an earlier run did, so the pack can be built in sessions and topped up
# after a game update or a new mod):
#   extract - decode the colour textures' top level to build/hdwork/src/<hash>.png (+ meta.tsv)
#   upscale - Real-ESRGAN 4x (realesrgan-x4plus; realesrgan-ncnn-vulkan, put in tools/hdtools/realesrgan), kept at 2x
#   blend   - with back as much of the original's fine detail as the model smoothed away (grain: asphalt, stone);
#             the sky's cloud sprites also lose the game's compression blocks in their faint halo (CLOUD, below)
#   encode  - texconv (DirectXTex, tools/hdtools/texconv.exe): BC7 (sRGB when the game's was) with every mip level;
#             the cloud sprites RGBA8 .png
#   auto    - the four for the whole game, in batches of --batch textures, each batch's work files deleted once it is in
#             --out (the whole game at once would want ~40 GB of them): what the start screen runs (Files > HD
#             textures, runtime/ui/launcher.mm; frozen as zahd, tools/zahd.spec). Stopped at any point, it goes on
#             from there; --progress <file> holds "<done> <total>" for the start screen.
# Needs Pillow, numpy, texture2ddecoder; ooz as for prompt_textures.py; gcc (builds hd_native.c; the frozen helper
# carries it built).
# usage (from LASRecomp/): python tools/za/hd_pack.py --ooz <ooz.dll> [extract|upscale|encode ...] [--max 1024]
#                          [--only <regex on the texture name>] [--limit N]
import argparse, ctypes, os, re, shutil, subprocess, sys
import numpy as np
from PIL import Image, ImageFilter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import trinity

ap = argparse.ArgumentParser()
ap.add_argument('stages', nargs='*', default=['extract', 'upscale', 'blend', 'encode'])
ap.add_argument('--ooz', help='ooz shared library (extract)')
ap.add_argument('--romfs', default='extracted/romfs' if os.path.isdir('extracted/romfs') else 'extracted/romfs.bin')
ap.add_argument('--mods', default='mods')
ap.add_argument('--work', default='build/hdwork')
ap.add_argument('--out', default='textures/hd')
ap.add_argument('--tools', default=None, help="realesrgan/ and texconv.exe (default tools/hdtools; frozen: next to it)")
ap.add_argument('--batch', type=int, default=100, help='auto: textures a batch')
ap.add_argument('--progress', default=None, help='auto: "<done> <total>" kept in this file')
ap.add_argument('--max', type=int, default=1024, help="textures bigger than this (either side) keep the game's")
ap.add_argument('--min', type=int, default=16)
ap.add_argument('--only', default=None, help='only textures whose name matches this regex')
ap.add_argument('--limit', type=int, default=0, help='extract at most this many (tests)')
ap.add_argument('--detail', type=float, default=1.0, help="how much of the fine detail the upscaler smoothed away to put back")
ap.add_argument('--force', action='store_true', help='blend (and encode) again textures already done')
ap.add_argument('--old-hash', action='store_true', help="name textures by the hash LARECOMP_TEX_FASTHASH=0 uses")
ap.add_argument('--want', default=None, help='only these textures: a folder of <hash>.png (a dump: textures/dump) or '
                'a file of hashes, one a line')
args = ap.parse_args()
SRC, UP, FIN, ENC = (os.path.join(args.work, d) for d in ('src', 'up', 'final', 'enc'))
META = os.path.join(args.work, 'meta.tsv')
SKIP = os.path.join(args.work, 'skip.txt')  # (auto: textures that turned out to be data, not colour: not tried again)
CLOUDS = os.path.join(args.work, 'clouds.txt')  # (the sky's cloud sprites made with their soft halo: see CLOUD)
for d in (SRC, UP, FIN, ENC, args.out): os.makedirs(d, exist_ok=True)

# ------------------------------------------------------------------ native helpers
FROZEN = getattr(sys, 'frozen', False)  # (the release's zahd/: hd_native and ooz in _internal, the tools next to it)
HERE = os.path.dirname(os.path.abspath(sys.executable if FROZEN else __file__))
args.tools = args.tools or (os.path.join(HERE, 'tools') if FROZEN else 'tools/hdtools')
if not args.ooz:
    dirs = [getattr(sys, '_MEIPASS', HERE), HERE]
    args.ooz = next((p for p in (os.path.join(d, n) for d in dirs for n in ('ooz.dll', 'libooz.so', 'libooz.dylib'))
                     if os.path.exists(p)), None)
NATIVE = 'hd_native.dll' if os.name == 'nt' else 'hd_native.so'
if FROZEN:
    DLL = os.path.join(getattr(sys, '_MEIPASS', HERE), NATIVE)
else:
    DLL = os.path.join(args.work, NATIVE)
    if not os.path.exists(DLL) or os.path.getmtime(DLL) < os.path.getmtime(os.path.join(HERE, 'hd_native.c')):
        subprocess.check_call(['gcc', '-O2', '-shared', '-o', DLL, os.path.join(HERE, 'hd_native.c')])
nat = ctypes.CDLL(os.path.abspath(DLL))
nat.hash_full.restype = ctypes.c_uint64
nat.hash_full.argtypes = [ctypes.c_char_p, ctypes.c_uint64]
nat.tex_hash.restype = ctypes.c_uint64
nat.tex_hash.argtypes = [ctypes.c_char_p, ctypes.c_uint64]
# the name the runtime looks the texture up by (runtime/nvn/vulkan/textures.c: tex_hash_full unless
# LARECOMP_TEX_FASTHASH=0)
HASH = nat.hash_full if args.old_hash else nat.tex_hash
nat.deswizzle.argtypes = [ctypes.c_char_p, ctypes.c_uint64, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32]

# NX texture formats (high byte) -> (block width, height, bytes per block, decoder)
COLOUR = {0x1a: (4, 4, 8, 'bc1'), 0x1b: (4, 4, 16, 'bc2'), 0x1c: (4, 4, 16, 'bc3'), 0x20: (4, 4, 16, 'bc7'),
          0x0b: (1, 1, 4, 'rgba8')}
# name endings of data textures (not colour): normals, masks, lighting
DATA = re.compile(r'_(nrm|normal|n|msk|mask|lym|ao|rgn|mtl|pck|lgt|spc|specular|prb|arm|irradiancevolume|hgt|dpt|'
                  r'depth|flw|flow|noise|nse|vel|dist)(\^\w)?$|'
                  # Pokémon Scarlet / Violet: the terrain's layer weights (ter_<x>_<y>_splatmap[_low|_mid]: scaled up,
                  # the ground's grass / dirt / rock mix came out wrong - red and blue patches, speckled cliffs), the
                  # sky's cloud layers (data: the sky changed) and the depth of field's kernel
                  r'splatmap|cloud_layer|bokeh', re.I)
# Pokémon Scarlet / Violet's sky clouds (objects_un_dlc2_cloud01_plus01 - the base game's 512 one is the same texture -,
# the cloudtest sprites): a cloud's shape in alpha, its normals in RGB (the sky lights them). Their faint halo, alpha
# 1-40 of 255, carries the game's block compression: 4x4 steps, at 1-2 screen pixels a texel squares of 8-16 px around
# every cloud against the night sky (and kept by the 2x: the alpha is the original's, scaled). soft_halo blurs them out
# there, and they stay RGBA8 (.png): BC7 again brings the steps back (alpha off by up to 26). Packs made before
# (clouds.txt doesn't list them) make them again.
CLOUD = re.compile(r'^objects_un_\w*cloud', re.I)


def decode_top(t):
    """the texture's top level as an RGBA PIL image, or None"""
    bw, bh, bpb, kind = COLOUR[t.fmt >> 8]
    wb, hb = (t.w + bw - 1) // bw, (t.h + bh - 1) // bh
    row = wb * bpb
    lin = ctypes.create_string_buffer(row * hb)
    nat.deswizzle(t.data, len(t.data), lin, row, hb, t.bh)
    lin = lin.raw
    if kind == 'rgba8':
        return Image.frombytes('RGBA', (t.w, t.h), lin)
    import texture2ddecoder as td
    if kind == 'bc2': return None
    raw = getattr(td, 'decode_' + kind)(lin, wb * 4, hb * 4)  # (BGRA)
    im = Image.frombytes('RGBA', (wb * 4, hb * 4), raw, 'raw', 'BGRA')
    return im.crop((0, 0, t.w, t.h))


def looks_like_data(im):
    """normal maps (blue full, red / green around the middle; or blue empty: BC5-style XY) and flat greys"""
    a = np.asarray(im.convert('RGB').resize((32, 32)), np.float32)
    r, g, b = a[..., 0].mean(), a[..., 1].mean(), a[..., 2].mean()
    if b > 200 and abs(r - 128) < 30 and abs(g - 128) < 30: return True
    if b < 20 and 70 < r < 190 and 70 < g < 190: return True
    return False


def soft_halo(im, sigma=3.0, lo=24, hi=96):
    """a cloud sprite's faint halo (blurred alpha under lo: all blur; over hi: the sprite's own) without the game's
    compression blocks (sigma in pack texels: the game's 4x4 blocks are 8 here)"""
    a = np.asarray(im.convert('RGBA'), np.float32)
    r = int(3 * sigma + 0.5)
    x = np.arange(-r, r + 1)
    k = np.exp(-x * x / (2 * sigma * sigma))
    k /= k.sum()
    def blur(c):  # (wrapping: the game samples these with wrap; separable)
        p = np.pad(c, r, mode='wrap')
        p = sum(k[i] * p[:, i:i + c.shape[1]] for i in range(2 * r + 1))
        return sum(k[i] * p[i:i + c.shape[0], :] for i in range(2 * r + 1))
    b = np.stack([blur(a[..., c]) for c in range(4)], -1)
    t = np.clip((b[..., 3] - lo) / (hi - lo), 0, 1)
    w = (1 - t * t * (3 - 2 * t))[..., None]
    return Image.fromarray(np.clip(a * (1 - w) + b * w + 0.5, 0, 255).astype(np.uint8), 'RGBA')


def names():
    """hash -> texture name, from meta.tsv"""
    if not os.path.exists(META): return {}
    return {l.split('\t', 2)[0]: l.split('\t', 2)[1] for l in open(META, encoding='utf-8') if l.count('\t') >= 2}


def candidates(oodle):
    """(where, texture, hash) of each colour texture the pack would scale (by format, size and name)"""
    for where, t in trinity.all_textures(args.romfs, oodle, args.mods):
        if (t.fmt >> 8) not in COLOUR or t.layers != 1 or t.depth != 1: continue
        if max(t.w, t.h) > args.max or min(t.w, t.h) < args.min or DATA.search(t.name): continue
        if args.only and not re.search(args.only, t.name): continue
        yield where, t, '%016x' % HASH(t.data, len(t.data))


def keep_src(meta, im, where, t, h):
    im.save(os.path.join(SRC, h + '.png'))
    srgb = int((t.fmt & 0xFF) == 6)
    meta.write(f'{h}\t{t.name}\t{t.w}\t{t.h}\t{t.fmt:#x}\t{srgb}\t{where}\n')
    meta.flush()


def extract():
    done = set()
    if os.path.exists(META):
        for line in open(META, encoding='utf-8'): done.add(line.split('\t', 1)[0])
    meta = open(META, 'a', encoding='utf-8')
    oodle = trinity.Oodle(args.ooz)
    want = None
    if args.want:
        want = ({f[:16] for f in os.listdir(args.want) if f.endswith('.png')} if os.path.isdir(args.want) else
                {l.strip()[:16] for l in open(args.want) if l.strip()})
        print(f'extract: {len(want)} textures wanted')
    found = set()
    n = seen = 0
    for where, t, h in candidates(oodle):
        seen += 1
        if want is not None:
            if h not in want: continue
            found.add(h)
        if h in done: continue
        done.add(h)
        im = decode_top(t)
        if im is None or looks_like_data(im): continue
        keep_src(meta, im, where, t, h)
        n += 1
        if n % 200 == 0: print(f'extract: {n} new ({seen} colour textures seen)', flush=True)
        if args.limit and n >= args.limit: break
    print(f'extract: {n} new textures ({seen} colour textures in all)')
    if want is not None:
        print(f'extract: {len(found)} of the {len(want)} wanted found in the game files')
        with open(os.path.join(args.work, 'missing.txt'), 'w') as f:
            for h in sorted(want - found): f.write(h + '\n')


def esrgan():
    return os.path.join(args.tools, 'realesrgan', 'realesrgan-ncnn-vulkan' + ('.exe' if os.name == 'nt' else ''))


def texconv():
    t = os.path.join(args.tools, 'texconv.exe')
    return t if os.name == 'nt' and os.path.exists(t) else None


def upscale():
    """Real-ESRGAN 4x of each new texture, kept at 2x in up/ (the blend stage mixes it with the original)"""
    exe = esrgan()
    todo = [f for f in os.listdir(SRC) if f.endswith('.png') and not os.path.exists(os.path.join(UP, f))]
    print(f'upscale: {len(todo)} textures')
    batch, out4 = os.path.join(args.work, 'batch'), os.path.join(args.work, 'out4')
    for i in range(0, len(todo), 200):  # (in batches: a crash or a stop loses little)
        for d in (batch, out4):
            shutil.rmtree(d, ignore_errors=True)
            os.makedirs(d)
        part = todo[i:i + 200]
        for f in part:
            try: os.link(os.path.join(SRC, f), os.path.join(batch, f))
            except OSError: shutil.copy(os.path.join(SRC, f), os.path.join(batch, f))
        subprocess.run([exe, '-i', batch, '-o', out4, '-n', 'realesrgan-x4plus', '-s', '4', '-f', 'png',
                        '-m', os.path.join(os.path.dirname(exe), 'models')],
                       check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for f in part:
            p4 = os.path.join(out4, f)
            if not os.path.exists(p4): print('upscale: failed', f); continue
            src = Image.open(os.path.join(SRC, f))
            Image.open(p4).convert('RGBA').resize((src.width * 2, src.height * 2), Image.LANCZOS).save(os.path.join(UP, f))
        print(f'upscale: {min(i + 200, len(todo))}/{len(todo)}', flush=True)
    for d in (batch, out4): shutil.rmtree(d, ignore_errors=True)


def blend_one(f):
    """The pack's image: the upscaler's, with back as much of the original's fine detail as it smoothed away (it
    reads grain - asphalt, stone, fabric - as noise). Alpha: the original's, smooth (the model's can ring)."""
    src = Image.open(os.path.join(SRC, f)).convert('RGBA')
    ai = Image.open(os.path.join(UP, f)).convert('RGBA')
    lz = src.resize(ai.size, Image.LANCZOS)
    a, l = np.asarray(ai, np.float32), np.asarray(lz, np.float32)
    hp_l = l - np.asarray(lz.filter(ImageFilter.GaussianBlur(1.5)), np.float32)
    hp_a = a - np.asarray(ai.filter(ImageFilter.GaussianBlur(1.5)), np.float32)
    kept = hp_a[..., :3].std() / max(hp_l[..., :3].std(), 1e-3)
    d = min(max(1.0 - kept, 0.0), 1.0) * args.detail
    out = a + d * hp_l
    out[..., 3] = l[..., 3] if src.getextrema()[3][0] < 255 else 255
    return Image.fromarray(np.clip(out + 0.5, 0, 255).astype(np.uint8), 'RGBA')


def blend():
    todo = [f for f in os.listdir(UP) if f.endswith('.png') and (args.force or not os.path.exists(os.path.join(FIN, f)))]
    print(f'blend: {len(todo)} textures')
    name = names()
    for i, f in enumerate(todo):
        im = blend_one(f)
        if CLOUD.search(name.get(f[:-4], '')): im = soft_halo(im)
        im.save(os.path.join(FIN, f))
        if args.force:
            dds = os.path.join(args.out, f[:-4] + '.dds')
            if os.path.exists(dds): os.remove(dds)
        if i % 500 == 499: print(f'blend: {i + 1}/{len(todo)}', flush=True)


def encode():
    srgb = {}
    if os.path.exists(META):
        for line in open(META, encoding='utf-8'):
            p = line.rstrip('\n').split('\t')
            srgb[p[0]] = p[5] == '1'
    tc = texconv()
    todo = [f[:-4] for f in os.listdir(FIN) if f.endswith('.png') and not os.path.exists(os.path.join(args.out, f[:-4] + '.dds'))]
    name = names()
    cloud = [h for h in todo if CLOUD.search(name.get(h, ''))]
    if cloud:  # (RGBA8: see CLOUD. The .dds a pack made before goes: the runtime takes a .dds first)
        with open(CLOUDS, 'a') as cl:
            for h in cloud:
                shutil.copy(os.path.join(FIN, h + '.png'), os.path.join(ENC, h + '.png'))
                os.replace(os.path.join(ENC, h + '.png'), os.path.join(args.out, h + '.png'))
                if os.path.exists(os.path.join(args.out, h + '.dds')): os.remove(os.path.join(args.out, h + '.dds'))
                cl.write(h + '\n')
        todo = [h for h in todo if h not in set(cloud)]
    print(f'encode: {len(todo)} textures')
    if not tc:  # (no texconv: Linux / macOS, where it isn't built for. The runtime takes PNGs too: RGBA8, 4x the memory)
        for h in todo:
            shutil.copy(os.path.join(FIN, h + '.png'), os.path.join(ENC, h + '.png'))
            os.replace(os.path.join(ENC, h + '.png'), os.path.join(args.out, h + '.png'))
        return
    for s in (False, True):
        group = [h for h in todo if srgb.get(h, False) == s]
        for i in range(0, len(group), 200):
            lst = os.path.join(args.work, 'flist.txt')
            with open(lst, 'w') as f:
                for h in group[i:i + 200]: f.write(os.path.abspath(os.path.join(FIN, h + '.png')) + '\n')
            # (into enc/ first, then moved in whole: a game starting meanwhile never reads half a file)
            cmd = [tc, '-nologo', '-y', '-m', '0', '-f', 'BC7_UNORM_SRGB' if s else 'BC7_UNORM', '-o', ENC,
                   '-flist', lst] + (['-srgb'] if s else [])
            subprocess.run(cmd, check=False, stdout=subprocess.DEVNULL)
            for h in group[i:i + 200]:
                if os.path.exists(os.path.join(ENC, h + '.dds')):
                    os.replace(os.path.join(ENC, h + '.dds'), os.path.join(args.out, h + '.dds'))
            print(f'encode: {"sRGB" if s else "linear"} {min(i + 200, len(group))}/{len(group)}', flush=True)


def auto():
    """The whole game, batch by batch (see the top). A first pass counts the textures to do (~1-2 min: every pack
    file is decompressed), the second makes them."""
    if not os.path.exists(esrgan()): sys.exit(f'error: no Real-ESRGAN: {esrgan()}')
    if not args.ooz: sys.exit('error: no ooz library: pass --ooz')
    oodle = trinity.Oodle(args.ooz)
    skip = set(l.strip() for l in open(SKIP)) if os.path.exists(SKIP) else set()
    clouds = set(l.strip() for l in open(CLOUDS)) if os.path.exists(CLOUDS) else set()
    made = lambda h: h in skip or os.path.exists(os.path.join(args.out, h + '.dds')) or \
        os.path.exists(os.path.join(args.out, h + '.png'))

    def progress(done, total):
        print(f'auto: {done}/{total}', flush=True)
        if not args.progress: return
        with open(args.progress + '.tmp', 'w') as f: f.write(f'{done} {total}\n')
        os.replace(args.progress + '.tmp', args.progress)

    for d in (SRC, UP, FIN, ENC):  # (a stopped batch's leftovers: made again)
        for f in os.listdir(d): os.remove(os.path.join(d, f))
    # (the count kept for the next resume, with the game files' size and date: a new version or mod counts again)
    every, cache = set(), os.path.join(args.work, 'every.txt')
    key = ' '.join(str(int(os.stat(p).st_size)) + ':' + str(int(os.stat(p).st_mtime))
                   for p in [args.romfs] + [os.path.join(r, n) for r, _, ns in os.walk(args.mods) for n in ns]
                   if os.path.isfile(p)) if os.path.exists(args.romfs) else ''
    key += f' {args.min} {args.max} {args.only} {args.old_hash}'
    if os.path.exists(cache):
        lines = open(cache).read().split('\n')
        if lines[0] == key: every = set(l for l in lines[1:] if l)
    if not every:
        print('auto: counting the game\'s colour textures', flush=True)
        for _, _, h in candidates(oodle): every.add(h)
        with open(cache + '.tmp', 'w') as f: f.write(key + '\n' + '\n'.join(sorted(every)) + '\n')
        os.replace(cache + '.tmp', cache)
    total, done = len(every), sum(made(h) for h in every)
    progress(done, total)
    meta, seen, batch = open(META, 'a', encoding='utf-8'), set(), []

    def finish():
        upscale(); blend(); encode()
        for d in (SRC, UP, FIN, ENC):
            for f in os.listdir(d): os.remove(os.path.join(d, f))
        batch.clear()

    with open(SKIP, 'a') as sk:
        for where, t, h in candidates(oodle):
            if h in seen: continue
            seen.add(h)
            again = CLOUD.search(t.name) and h not in clouds and h not in skip and made(h)  # (a pack from before: CLOUD)
            if made(h) and not again: continue
            if again:
                for x in ('.dds', '.png'):
                    if os.path.exists(os.path.join(args.out, h + x)): os.remove(os.path.join(args.out, h + x))
                done -= 1  # (counted as made)
            im = decode_top(t)
            if im is None or looks_like_data(im):
                skip.add(h); sk.write(h + '\n'); sk.flush()
                done += 1
                continue
            keep_src(meta, im, where, t, h)
            batch.append(h)
            if len(batch) >= args.batch:
                n = len(batch)
                finish()
                done += n
                progress(done, total)
        if batch:
            finish()
    progress(total, total)
    print('auto: done', flush=True)


for st in args.stages: {'extract': extract, 'upscale': upscale, 'blend': blend, 'encode': encode, 'auto': auto}[st]()
