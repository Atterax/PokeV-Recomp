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
#             from there; --progress <file> holds "<done> <total> <bytes still to write>" for the start screen.
#             Small textures first (up to 256 px: most of the count, little of the time), then the rest, so a stopped
#             run has the most textures for its time. It writes <out>/pack.txt first (the texture hash its files are
#             named by: runtime/nvn/tex_hash.h TEX_HASH_PACK_VERSION; the runtime uses no pack of another one), checks
#             the free disk space before it starts and before each batch, and at the end checks every texture the game
#             has is in --out (a .dds the runtime can read, or a whole .png) or known to be data. It ends with an exit code
#             and <out>.status "<code> <text>" for the start screen: 0 every texture made; 3 some not made (their
#             hashes in <out>.missing; running again tries them again); 4 Real-ESRGAN or texconv made nothing of a
#             batch (no Vulkan GPU it can use, blocked by an antivirus...: its output in the log); 5 not enough disk
#             space; 6 --out holds a pack of another texture hash. The tools' output goes to the log when they fail.
# Needs Pillow, numpy, texture2ddecoder; ooz as for prompt_textures.py; gcc (builds hd_native.c; the frozen helper
# carries it built).
# usage (from LASRecomp/): python tools/za/hd_pack.py --ooz <ooz.dll> [extract|upscale|encode ...] [--max 1024]
#                          [--only <regex on the texture name>] [--limit N]
import argparse, ctypes, errno, os, re, shutil, subprocess, sys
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
REPAIR_SEEN = os.path.join(args.work, 'repair.txt')  # (auto, a pack from before some FIXES: textures checked)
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
    srcs = [os.path.join(HERE, 'hd_native.c')] + [os.path.join(HERE, '..', '..', 'runtime', 'nvn', n) for n in
                                                    ('tex_hash.h', 'hd_read.c', 'hd_read.h')]
    if not os.path.exists(DLL) or os.path.getmtime(DLL) < max(os.path.getmtime(p) for p in srcs):
        subprocess.check_call(['gcc', '-O2', '-shared', '-fPIC', '-pthread'] + (['-static'] if os.name == 'nt' else []) +
                              ['-o', DLL, srcs[0]])
nat = ctypes.CDLL(os.path.abspath(DLL))
nat.hash_full.restype = ctypes.c_uint64
nat.hash_full.argtypes = [ctypes.c_char_p, ctypes.c_uint64]
nat.tex_hash.restype = ctypes.c_uint64
nat.tex_hash.argtypes = [ctypes.c_char_p, ctypes.c_uint64]
# the name the runtime looks the texture up by (runtime/nvn/vulkan/textures.c: tex_hash_full unless
# LARECOMP_TEX_FASTHASH=0)
HASH = nat.hash_full if args.old_hash else nat.tex_hash
nat.pack_hash_version.restype = ctypes.c_int
nat.dds_check.restype = ctypes.c_int
nat.dds_check.argtypes = [ctypes.c_char_p, ctypes.c_uint64, ctypes.c_uint64]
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


# ------------------------------------------------------------------ outcomes
EXIT_INCOMPLETE, EXIT_TOOL, EXIT_DISK, EXIT_PACK = 3, 4, 5, 6
STATUS, MISSING, MANIFEST = args.out.rstrip('/\\') + '.status', args.out.rstrip('/\\') + '.missing', \
    os.path.join(args.out, 'pack.txt')


class Stop(Exception):
    """the run ends here: the exit code and the start screen's text"""
    def __init__(self, code, text):
        super().__init__(text)
        self.code = code


def tool(cmd, what, show=False):
    """an external tool; its output goes to the log when it fails (or show: when the caller found it made nothing)"""
    r = subprocess.run(cmd, capture_output=True, text=True, errors='replace')
    if r.returncode or show:
        print(f'{what}: exit code {r.returncode}: {os.path.basename(cmd[0])}', flush=True)
        for line in (r.stdout + r.stderr).strip().splitlines()[-30:]: print(f'  {what}: {line}')
    return r


def dds_ok(path):
    """the file is a .dds the runtime takes (its own check: runtime/nvn/hd_read.c hd_dds_layout, in hd_native)"""
    try:
        with open(path, 'rb') as f: hdr = f.read(148)
        return nat.dds_check(hdr, len(hdr), os.path.getsize(path)) == 0
    except OSError:
        return False


def png_ok(path):
    """the file is a whole .png: its signature, an IHDR first (13 bytes, a size not 0) and an IEND last - an empty or
    cut one isn't (runtime/nvn/vulkan/textures.c decodes it whole when the game draws the texture)"""
    try:
        size = os.path.getsize(path)
        if size < 8 + 25 + 12: return False  # (signature, IHDR chunk, IEND chunk)
        with open(path, 'rb') as f:
            head = f.read(33)
            f.seek(size - 12)
            tail = f.read(12)
    except OSError:
        return False
    w, h = int.from_bytes(head[16:20], 'big'), int.from_bytes(head[20:24], 'big')
    return (head[:8] == b'\x89PNG\r\n\x1a\n' and head[8:16] == b'\0\0\0\x0dIHDR' and w > 0 and h > 0 and
            tail[:8] == b'\0\0\0\0IEND')


def pack_ok(path):
    return dds_ok(path) if path.endswith('.dds') else png_ok(path)


def gb(n): return f'{n / 1e9:.1f}'


def free_bytes():
    return shutil.disk_usage(os.path.abspath(args.out)).free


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
    if kind == 'bc1': im.putalpha(Image.fromarray(bc1_alpha(lin, wb, hb)))
    return im.crop((0, 0, t.w, t.h))


def bc1_alpha(lin, wb, hb):
    """a BC1 texture's 1-bit alpha (wb x hb blocks, linear): a block whose colour0 <= colour1 has three colours and
    index 3 transparent black. texture2ddecoder makes those texels opaque black: Pokémon Scarlet / Violet's DLC title
    cards (dlc_start_*: the letters and lines are BC1 cut out this way, up to 63% transparent) came out as black boxes"""
    b = np.frombuffer(lin, np.dtype([('c0', '<u2'), ('c1', '<u2'), ('i', '<u4')]), wb * hb).reshape(hb, wb)
    three = b['c0'] <= b['c1']
    a = np.full((hb, 4, wb, 4), 255, np.uint8)
    for j in range(16):  # (texel j: row j // 4, column j % 4; two bits each, from the low ones)
        a[:, j // 4, :, j % 4][three & (((b['i'] >> (2 * j)) & 3) == 3)] = 0
    return a.reshape(hb * 4, wb * 4)


def resize(im, size):
    """Lanczos with the alpha left alone: Pillow resizes RGBA premultiplied (as RGBa), which blacks out the colour under
    alpha 0 and rounds it off under a faint one. Pokémon Scarlet / Violet keep data there - the eyes' layer masks
    (pm<n>_eye_lym, red under alpha 0; the same bytes as pm0553_00_00_eye_id, a colour texture, so in the pack) came out
    black: white or off-colour eyes on Mudbray, Bonsly, Petilil... Each channel on its own instead (and texconv's
    mipmaps the same way: -sepalpha, in encode)"""
    return Image.merge(im.mode, [c.resize(size, Image.LANCZOS) for c in im.split()])


def alpha_hurt(im):
    """a pack made before resize / -sepalpha got this texture's colour wrong somewhere: its 2x resized premultiplied
    (as it was) and on its own differ by more than 16 in some texel (Violet: ~3,100 of the ~12,900 textures with any
    alpha under 255; the rest only under a faint alpha, rounding)"""
    if im.getextrema()[3][0] == 255: return False
    size = (im.width * 2, im.height * 2)
    was = np.asarray(im.convert('RGBA').resize(size, Image.LANCZOS), np.int16)[..., :3]
    now = np.asarray(resize(im.convert('RGBA'), size), np.int16)[..., :3]
    return int(np.abs(was - now).max()) > 16


# What a pack's textures were made with, one line each in its pack.txt. A pack made before one of them: auto makes
# again, once, the textures it got wrong (fix -> test on the texture and its top level), and the start screen shows it
# as made by an earlier version until then (runtime/ui/launcher.mm HD_PACK_FIXES: the same lines)
FIXES = {
    'alpha straight': lambda t, im: alpha_hurt(im),  # (resize, texconv -sepalpha)
    'bc1 alpha': lambda t, im: t.fmt >> 8 == 0x1a and im.getextrema()[3][0] < 255,  # (bc1_alpha)
}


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
    """Real-ESRGAN 4x of each new texture, kept at 2x in up/ (the blend stage mixes it with the original). The ones it
    didn't make: listed in the log (blend and encode skip them; auto's check at the end finds them)"""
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
        cmd = [exe, '-i', batch, '-o', out4, '-n', 'realesrgan-x4plus', '-s', '4', '-f', 'png',
               '-m', os.path.join(os.path.dirname(exe), 'models')]
        r = tool(cmd, 'upscale')
        made = 0
        for f in part:
            p4 = os.path.join(out4, f)
            if not os.path.exists(p4): print('upscale: not made', f); continue
            try:
                src = Image.open(os.path.join(SRC, f))
                resize(Image.open(p4).convert('RGBA'), (src.width * 2, src.height * 2)).save(os.path.join(UP, f))
                made += 1
            except (OSError, ValueError) as e:
                if isinstance(e, OSError) and e.errno == errno.ENOSPC: raise
                print(f'upscale: {f}: {e}')
        if part and not made:  # (none of a batch: the tool doesn't work here - no point going on for hours)
            if not r.returncode: tool(cmd, 'upscale', show=True)
            raise Stop(EXIT_TOOL, f'Real-ESRGAN made none of {len(part)} textures (a graphics card with Vulkan it can '
                                  'use? an antivirus blocking it?): see textures/hd.log')
        print(f'upscale: {min(i + 200, len(todo))}/{len(todo)}', flush=True)
    for d in (batch, out4): shutil.rmtree(d, ignore_errors=True)


def blend_one(f):
    """The pack's image: the upscaler's, with back as much of the original's fine detail as it smoothed away (it
    reads grain - asphalt, stone, fabric - as noise). Alpha: the original's, smooth (the model's can ring)."""
    src = Image.open(os.path.join(SRC, f)).convert('RGBA')
    ai = Image.open(os.path.join(UP, f)).convert('RGBA')
    lz = resize(src, ai.size)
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
        try:
            im = blend_one(f)
        except (OSError, ValueError) as e:
            if isinstance(e, OSError) and e.errno == errno.ENOSPC: raise
            print(f'blend: {f}: {e}')
            continue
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
            # (-sepalpha: the mipmaps' colour not weighted by alpha - see resize: the eyes' masks went black from
            # their second level down, the one a Pokémon's eye on screen samples)
            cmd = [tc, '-nologo', '-y', '-m', '0', '-sepalpha', '-f', 'BC7_UNORM_SRGB' if s else 'BC7_UNORM', '-o', ENC,
                   '-flist', lst] + (['-srgb'] if s else [])
            r = tool(cmd, 'encode')
            made = 0
            for h in group[i:i + 200]:
                e = os.path.join(ENC, h + '.dds')
                if not os.path.exists(e): print('encode: not made', h); continue
                if not dds_ok(e): print('encode: not a .dds the game takes', h); os.remove(e); continue
                os.replace(e, os.path.join(args.out, h + '.dds'))
                made += 1
            if not made:
                if not r.returncode: tool(cmd, 'encode', show=True)
                raise Stop(EXIT_TOOL, f'texconv made none of {len(group[i:i + 200])} textures (blocked by an '
                                      'antivirus?): see textures/hd.log')
            print(f'encode: {"sRGB" if s else "linear"} {min(i + 200, len(group))}/{len(group)}', flush=True)


def auto():
    """The whole game, batch by batch (see the top). A first pass counts the textures to do (~1-2 min: every pack
    file is decompressed), the second makes them."""
    if not os.path.exists(esrgan()): raise Stop(EXIT_TOOL, f'no Real-ESRGAN: {esrgan()}')
    if not args.ooz: raise Stop(EXIT_TOOL, 'no ooz library (pass --ooz)')
    oodle = trinity.Oodle(args.ooz)
    # (a file of the pack the runtime can't use - an empty or cut .png or .dds, from a run stopped while it wrote one -
    # is made again: counted as made by its name alone, a Continue would never redo it and end incomplete each time)
    for f in os.listdir(args.out):
        if f.endswith(('.dds', '.png')) and not pack_ok(os.path.join(args.out, f)):
            print(f'auto: {f} unusable, made again', flush=True)
            os.remove(os.path.join(args.out, f))
    skip = set(l.strip() for l in open(SKIP)) if os.path.exists(SKIP) else set()
    clouds = set(l.strip() for l in open(CLOUDS)) if os.path.exists(CLOUDS) else set()
    made = lambda h: h in skip or os.path.exists(os.path.join(args.out, h + '.dds')) or \
        os.path.exists(os.path.join(args.out, h + '.png'))
    # (bytes a texture's .dds takes: 2x, BC7 = a byte a texel, its mips a third more)
    dds_bytes = lambda w, h: (2 * w) * (2 * h) * 4 // 3
    left = 0

    def progress(done, total):
        print(f'auto: {done}/{total}', flush=True)
        if not args.progress: return
        with open(args.progress + '.tmp', 'w') as f: f.write(f'{done} {total} {left}\n')
        os.replace(args.progress + '.tmp', args.progress)

    # the pack's texture hash, first (a pack of another one: not mixed with this one)
    name, version = ('hash_full' if args.old_hash else 'tex_hash_full'), nat.pack_hash_version() if not args.old_hash else 1
    want = f'hash {name} {version}'
    lines = [l.strip() for l in open(MANIFEST)] if os.path.exists(MANIFEST) else []
    # (a pack made before some FIXES: the textures each missing one got wrong are made again, once; its line goes
    # into pack.txt when every texture has been checked. An empty pack has nothing to repair)
    missing = [x for x in FIXES if x not in lines] if any(f.endswith(('.dds', '.png')) for f in os.listdir(args.out)) else []
    old_alpha = bool(missing)
    if os.path.exists(MANIFEST):
        have = next((l for l in lines if l.startswith('hash ')), '(none)')
        if have != want:
            raise Stop(EXIT_PACK, f'textures/hd was made for another texture hash ({have}; this version: {want}): '
                                  'delete it and create it again')
    elif any(f.endswith(('.dds', '.png')) for f in os.listdir(args.out)) and want != 'hash tex_hash_full 1':
        raise Stop(EXIT_PACK, f'textures/hd was made before pack.txt (tex_hash_full 1; this version: {want}): delete it '
                              'and create it again')

    def manifest(fixed):
        with open(MANIFEST + '.tmp', 'w') as f:
            f.write(f'pokev-hd-pack\n{want}\n' + ''.join(x + '\n' for x in FIXES if fixed or x not in missing))
        os.replace(MANIFEST + '.tmp', MANIFEST)
    manifest(not old_alpha)
    # (the textures checked so far, for a resume: its first line names the fixes they were checked for)
    head = 'fixes: ' + ', '.join(missing)
    seen_lines = open(REPAIR_SEEN).read().split('\n') if old_alpha and os.path.exists(REPAIR_SEEN) else []
    alpha_seen = set(l for l in seen_lines[1:] if l) if seen_lines[:1] == [head] else set()
    if old_alpha:
        with open(REPAIR_SEEN, 'w') as f: f.write(head + '\n' + ''.join(h + '\n' for h in sorted(alpha_seen)))
        print(f'auto: a pack from before {", ".join(missing)}: the textures they got wrong are made again '
              f'({len(alpha_seen)} checked before)', flush=True)
    # (the start screen's bar: a texture counts once it is made - and, a pack from before some FIXES, checked: each one
    # it makes again is made again within its batch, so made alone stayed at 100% all through)
    counted = lambda h: made(h) and (not old_alpha or h in skip or h in alpha_seen)

    for d in (SRC, UP, FIN, ENC):  # (a stopped batch's leftovers: made again)
        for f in os.listdir(d): os.remove(os.path.join(d, f))
    # (the count kept for the next resume, with the game files' size and date: a new version or mod counts again)
    every, cache = set(), os.path.join(args.work, 'every.txt')
    key = ' '.join(str(int(os.stat(p).st_size)) + ':' + str(int(os.stat(p).st_mtime))
                   for p in [args.romfs] + [os.path.join(r, n) for r, _, ns in os.walk(args.mods) for n in ns]
                   if os.path.isfile(p)) if os.path.exists(args.romfs) else ''
    key += f' {args.min} {args.max} {args.only} {args.old_hash} sizes'
    size = {}  # (hash -> (w, h))
    if os.path.exists(cache):
        lines = open(cache).read().split('\n')
        if lines[0] == key:
            for l in lines[1:]:
                p = l.split()
                if len(p) == 3: size[p[0]] = (int(p[1]), int(p[2]))
    if not size:
        print('auto: counting the game\'s colour textures', flush=True)
        for _, t, h in candidates(oodle): size[h] = (t.w, t.h)
        with open(cache + '.tmp', 'w') as f: f.write(key + '\n' + '\n'.join(f'{h} {w} {hh}' for h, (w, hh) in sorted(size.items())) + '\n')
        os.replace(cache + '.tmp', cache)
    every = set(size)
    # (a .dds the runtime wouldn't take - cut short by a crash, a full disk; the check at the end lists them: made again)
    for h in sorted(every):
        d = os.path.join(args.out, h + '.dds')
        if os.path.exists(d) and not dds_ok(d): print(f'auto: {h}.dds unreadable: made again'); os.remove(d)
    total, done = len(every), sum(counted(h) for h in every)
    left = sum(dds_bytes(*size[h]) for h in every if not made(h))  # (an upper bound: some turn out to be data)
    progress(done, total)
    # (the batches' work files on top: up to ~36 MB a 1024 px texture, src + up + final)
    need = left + args.batch * 36_000_000 + 1_000_000_000
    if free_bytes() < need:
        raise Stop(EXIT_DISK, f'not enough disk space: about {gb(need)} GB needed on this drive, {gb(free_bytes())} GB '
                              'free')
    meta, batch = open(META, 'a', encoding='utf-8'), []

    def finish():
        work = sum(size.get(h, (1024, 1024))[0] * size.get(h, (1024, 1024))[1] * 36 for h in batch)
        if free_bytes() < work + 1_000_000_000:
            raise Stop(EXIT_DISK, f'the disk filled up: {gb(free_bytes())} GB free, a batch needs about '
                                  f'{gb(work + 1_000_000_000)} GB')
        upscale(); blend(); encode()
        for d in (SRC, UP, FIN, ENC):
            for f in os.listdir(d): os.remove(os.path.join(d, f))
        batch.clear()

    with open(SKIP, 'a') as sk, open(REPAIR_SEEN, 'a') as asn:
        for small in (True, False):  # (small textures first: see the top)
            seen = set()
            for where, t, h in candidates(oodle):
                if h in seen or (max(t.w, t.h) <= 256) != small: continue
                seen.add(h)
                again = CLOUD.search(t.name) and h not in clouds and h not in skip and made(h)  # (a pack from before: CLOUD)
                im = None
                if old_alpha and not again and h not in skip and h not in alpha_seen and made(h):
                    im = decode_top(t)
                    again = im is not None and any(FIXES[x](t, im) for x in missing)
                    alpha_seen.add(h); asn.write(h + '\n'); asn.flush()
                    if len(alpha_seen) % 1000 == 0: progress(sum(counted(x) for x in every), total)
                if made(h) and not again: continue
                if again:
                    for x in ('.dds', '.png'):
                        if os.path.exists(os.path.join(args.out, h + x)): os.remove(os.path.join(args.out, h + x))
                im = im or decode_top(t)
                if im is None or looks_like_data(im):
                    skip.add(h); sk.write(h + '\n'); sk.flush()
                    continue
                keep_src(meta, im, where, t, h)
                batch.append(h)
                if len(batch) >= args.batch:
                    finish()
                    done = sum(counted(x) for x in every)
                    left = sum(dds_bytes(*size[x]) for x in every if not made(x))
                    progress(done, total)
            if batch:
                finish()
    # every texture the game has: in the pack (a .dds the runtime reads, or a .png) or known to be data
    bad = [h for h in sorted(every) if h not in skip and not png_ok(os.path.join(args.out, h + '.png'))
           and not dds_ok(os.path.join(args.out, h + '.dds'))]
    left = sum(dds_bytes(*size[h]) for h in bad)
    progress(total - len(bad), total)
    if bad:
        with open(MISSING, 'w') as f: f.write('\n'.join(bad) + '\n')
        print(f'auto: {len(bad)} textures not made: ' + ' '.join(bad[:50]) + (' ...' if len(bad) > 50 else ''))
        raise Stop(EXIT_INCOMPLETE, f'{len(bad)} of {total} textures not made (textures/hd.missing, textures/hd.log); '
                                    'Continue tries them again')
    if os.path.exists(MISSING): os.remove(MISSING)
    if old_alpha:
        manifest(True)
        if os.path.exists(REPAIR_SEEN): os.remove(REPAIR_SEEN)
    print('auto: done, every texture checked', flush=True)


def status(code, text):
    if 'auto' not in args.stages: return
    with open(STATUS + '.tmp', 'w', encoding='utf-8') as f: f.write(f'{code} {text}\n')
    os.replace(STATUS + '.tmp', STATUS)


def run(stages):
    """the stages, and how they ended: <out>.status and the exit code. The last run's status goes first - a run that
    ends before it writes its own (killed: the start screen's Stop, a closed console) must not leave an earlier run's
    "0 done" for the start screen to read as this one's"""
    if 'auto' in args.stages and os.path.exists(STATUS): os.remove(STATUS)
    try:
        for st in stages: st()
    except Stop as e:
        print(f'error: {e}', flush=True)
        status(e.code, str(e))
        return e.code
    except OSError as e:
        if e.errno != errno.ENOSPC:
            status(1, f'stopped by an error: {e}')
            raise
        print(f'error: the disk is full: {e}', flush=True)
        status(EXIT_DISK, f'the disk filled up ({e.filename or ""})')
        return EXIT_DISK
    except KeyboardInterrupt:
        status(1, 'stopped (interrupted)')
        raise
    except SystemExit as e:  # (a sys.exit in a library or a stage: its text, or a code)
        code = e.code if isinstance(e.code, int) else 1
        status(code or 1, f'stopped: {e.code}')
        raise
    except Exception as e:  # (anything else: the start screen says it stopped, the log has the trace)
        status(1, f'stopped by an error: {type(e).__name__}: {e}')
        raise
    status(0, 'done')
    return 0


sys.exit(run([{'extract': extract, 'upscale': upscale, 'blend': blend, 'encode': encode, 'auto': auto}[st]
              for st in args.stages]))
