"""Regression tests for Issue 1: Pokémon team display isolation between Violet and Scarlet.
Verifies:
- launcher.mm keys party cache on (main_path, mtime) instead of TAB_SAVES's g_save_time
- party_invalidate() is called when switching active games on TAB_PLAY
- Empty-party / missing-save states are handled cleanly without leaking the other game's team
- Real SwishCrypto SCBlock (0x3AA1A9AD) party_block parsing across Violet (1 mon) -> Scarlet (0 mons) -> Violet
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def test_launcher_party_cache_wiring():
    launcher = (ROOT / 'runtime/ui/launcher.mm').read_text()
    for needle in [
        'static std::string g_party_path;',
        'party_invalidate();',
        'party_load(main_path, mtime);',
        'if (g_party_path != main_path || g_party_time != mtime)',
        'mods_on_for_active_count()',
        'No Pokémon in your party yet.',
        'No save file yet for this game.',
        'i < 6 * 0x158; i += 0x158',
    ]:
        assert needle in launcher, f'missing {needle!r} in runtime/ui/launcher.mm'
    assert 'if (g_party_time != g_save_time)' not in launcher
    assert '0x1E0' not in launcher
    print('ok   launcher.mm party cache, 0x158 stride & empty-state wiring')


def test_party_isolation_and_empty_state():
    if not shutil.which('dotnet'):
        print('SKIP: dotnet not available for SAV9SV party fixture test')
        return

    launcher = (ROOT / 'runtime/ui/launcher.mm').read_text()
    start = launcher.index('struct PartyMon {')
    end = launcher.index('// The icons: the game\'s own', start)
    # Extract PartyMon, SaveXs, rd32, party_block, party_decrypt
    snippet_start = launcher.index('struct PartyMon {')
    snippet_end = launcher.index('static int party_model(int species);')
    party_helpers = launcher[snippet_start:snippet_end]

    # Build a Violet save (Fuecoco species 909, lv 5) and a Scarlet save (empty party) with PKHeX.Core
    cs_gen = r'''
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using PKHeX.Core;

static SCBlock MakeBlock(uint key, SCTypeCode type, byte[] data)
{
    byte[] buf = new byte[4 + 1 + (type == SCTypeCode.Object ? 4 : 0) + data.Length];
    BinaryPrimitives.WriteUInt32LittleEndian(buf, key);
    buf[4] = (byte)type;
    int pos = 5;
    if (type == SCTypeCode.Object)
    {
        BinaryPrimitives.WriteInt32LittleEndian(buf.AsSpan(5), data.Length);
        pos = 9;
    }
    data.CopyTo(buf, pos);
    var rng = new SCXorShift32(key);
    for (int i = 4; i < buf.Length; i++)
        buf[i] ^= rng.Next();
    int off = 0;
    return SCBlock.ReadFromOffset(buf, ref off);
}

static byte[] MakeSav(GameVersion ver, (ushort species, byte level, string name)[] mons)
{
    var sizes = new Dictionary<uint, int>
    {
        [0x21C9BD44u] = 0xBB80,
        [0xE3E89BD1u] = 0x68,
        [0x3AA1A9ADu] = 6 * 0x1E0,
        [0x0D66012Cu] = 32 * 30 * 0x158,
        [0x19722C89u] = 0x600,
        [0x4F35D0DDu] = 4,
        [0xEDAFF794u] = 4,
        [0xCAAC8800u] = 0x20000,
        [0x100B93DAu] = 0x20000,
        [0x0C62D416u] = 0x20000,
    };
    var seen = new HashSet<uint>();
    var blocks = new List<SCBlock>();
    foreach (var f in typeof(SaveBlockAccessor9SV).GetFields(BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static))
    {
        if (f.FieldType != typeof(uint)) continue;
        uint key = (uint)f.GetValue(null)!;
        if (!seen.Add(key)) continue;
        int sz = sizes.TryGetValue(key, out int s) ? s : 0x2000;
        var data = new byte[sz];
        if (key == 0x4F35D0DDu) { blocks.Add(MakeBlock(key, SCTypeCode.UInt32, data)); continue; }
        blocks.Add(MakeBlock(key, SCTypeCode.Object, data));
    }
    blocks.Sort((a, b) => a.Key.CompareTo(b.Key));
    var sav = new SAV9SV(SwishCrypto.Encrypt(blocks));
    sav.Version = ver;
    for (int i = 0; i < mons.Length; i++)
    {
        var (sp, lv, nm) = mons[i];
        var pk = new PK9
        {
            Species = sp,
            CurrentLevel = lv,
            EncryptionConstant = (uint)(0x12345678 + i * 0x111111),
            PID = (uint)(0xAABBCCDD + i * 0x222222),
            Nickname = nm,
        };
        pk.RefreshChecksum();
        sav.SetPartySlotAtIndex(pk, i, PKMImportSetting.Skip, PKMImportSetting.Skip);
    }
    return sav.Write();
}

string outDir = args[0];
File.WriteAllBytes(Path.Combine(outDir, "violet_1"), MakeSav(GameVersion.VL, new[] { ((ushort)909, (byte)5, "Fuecoco") }));
File.WriteAllBytes(Path.Combine(outDir, "violet_3"), MakeSav(GameVersion.VL, new[] {
    ((ushort)909, (byte)5, "Fuecoco"), ((ushort)921, (byte)8, "Pawmi"), ((ushort)915, (byte)6, "Lechonk")
}));
File.WriteAllBytes(Path.Combine(outDir, "violet_6"), MakeSav(GameVersion.VL, new[] {
    ((ushort)909, (byte)5, "Fuecoco"), ((ushort)921, (byte)8, "Pawmi"), ((ushort)915, (byte)6, "Lechonk"),
    ((ushort)25, (byte)12, "Pikachu"), ((ushort)906, (byte)10, "Sprigatito"), ((ushort)912, (byte)11, "Quaxly")
}));
File.WriteAllBytes(Path.Combine(outDir, "scarlet_0"), MakeSav(GameVersion.SL, Array.Empty<(ushort, byte, string)>()));
File.WriteAllBytes(Path.Combine(outDir, "scarlet_2"), MakeSav(GameVersion.SL, new[] {
    ((ushort)906, (byte)5, "Sprigatito"), ((ushort)928, (byte)7, "Smoliv")
}));
'''

    cpp_test = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <sys/stat.h>

''' + party_helpers + r'''

static std::vector<PartyMon> read_party_for(const std::string &main_path) {
    std::vector<PartyMon> out;
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return out;
    std::vector<uint8_t> p, blk;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz > 0) {
        p.resize(sz);
        if (fread(p.data(), 1, sz, f) != (size_t)sz) p.clear();
    }
    fclose(f);
    if (!party_block(p, blk)) return out;
    for (size_t i = 0; i + 0x158 <= blk.size() && i < 6 * 0x158; i += 0x158) {
        uint8_t d[0x158];
        memcpy(d, &blk[i], sizeof d);
        if (!rd32(d)) continue;
        party_decrypt(d);
        PartyMon m;
        m.species = d[8] | d[9] << 8;
        m.form = d[0x24];
        m.level = d[0x148];
        for (int k = 0; k < 13; k++) {
            unsigned c = d[0x58 + 2 * k] | d[0x59 + 2 * k] << 8;
            if (!c) break;
            if (c < 0x80) m.name += (char)c;
        }
        if (m.species <= 0 || m.species > 1025 || m.level > 100) continue;
        out.push_back(m);
    }
    return out;
}

static void load_if_needed(const std::string &path) {
    time_t mt = file_mtime(path);
    if (g_party_path != path || g_party_time != mt) {
        g_party = read_party_for(path);
        g_party_path = path;
        g_party_time = mt;
    }
}

int main(int argc, char **argv) {
    assert(argc == 7);
    std::string v1 = argv[1], v3 = argv[2], v6 = argv[3];
    std::string s0 = argv[4], s2 = argv[5], missing = argv[6];

    // Violet 1
    load_if_needed(v1);
    assert(g_party.size() == 1 && g_party[0].species == 909 && g_party[0].level == 5);

    // Violet 3
    load_if_needed(v3);
    assert(g_party.size() == 3);
    assert(g_party[0].species == 909 && g_party[1].species == 954 && g_party[2].species == 915);
    assert(g_party[1].level == 8 && g_party[2].level == 6);

    // Violet 6 (all 6 slots in order)
    load_if_needed(v6);
    assert(g_party.size() == 6);
    const int exp_sp[6] = {909, 954, 915, 25, 906, 912};
    const int exp_lv[6] = {5, 8, 6, 12, 10, 11};
    for (int i = 0; i < 6; i++) {
        assert(g_party[i].species == exp_sp[i]);
        assert(g_party[i].level == exp_lv[i]);
    }

    // Switch Violet -> Scarlet (empty party)
    party_invalidate();
    load_if_needed(s0);
    assert(g_party.empty());

    // Scarlet with 2 Pokemon
    load_if_needed(s2);
    assert(g_party.size() == 2);
    assert(g_party[0].species == 906 && g_party[0].level == 5);
    assert(g_party[1].species == 935 && g_party[1].level == 7);

    // Switch Scarlet -> Violet (3 Pokemon)
    party_invalidate();
    load_if_needed(v3);
    assert(g_party.size() == 3 && g_party[2].species == 915);

    // Missing save
    party_invalidate();
    load_if_needed(missing);
    assert(g_party.empty());
    return 0;
}
'''

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        subprocess.run(['dotnet', 'build', 'tools/zaimport', '-c', 'Release', '--verbosity', 'quiet'],
                       cwd=ROOT, check=True)
        za_out = ROOT / 'tools/zaimport/bin/Release/net8.0'
        gen_dir = tmp / 'gen'
        gen_dir.mkdir()
        (gen_dir / 'Program.cs').write_text(cs_gen)
        (gen_dir / 'gen.csproj').write_text(f'''<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <OutputType>Exe</OutputType>
    <TargetFramework>net8.0</TargetFramework>
    <ImplicitUsings>enable</ImplicitUsings>
    <Nullable>enable</Nullable>
  </PropertyGroup>
  <ItemGroup>
    <Reference Include="PKHeX.Core">
      <HintPath>{za_out / "PKHeX.Core.dll"}</HintPath>
    </Reference>
  </ItemGroup>
</Project>
''')
        subprocess.run(['dotnet', 'run', '--project', str(gen_dir), '--verbosity', 'quiet', '--', str(tmp)], check=True)

        cxx = os.environ.get('CXX', shutil.which('clang++') or shutil.which('g++') or 'c++')
        cpp_file = tmp / 'test_party.cpp'
        exe = tmp / 'test_party'
        cpp_file.write_text(cpp_test)
        subprocess.run([cxx, '-std=c++17', str(cpp_file), '-o', str(exe)], check=True)
        subprocess.run([
            str(exe),
            str(tmp / 'violet_1'), str(tmp / 'violet_3'), str(tmp / 'violet_6'),
            str(tmp / 'scarlet_0'), str(tmp / 'scarlet_2'), str(tmp / 'missing_main'),
        ], check=True)
    print('ok   Violet/Scarlet party isolation & empty-state lifecycle')


def test_party_sprite_lookup_and_fallbacks():
    launcher = (ROOT / 'runtime/ui/launcher.mm').read_text()
    for needle in [
        'party_species_map_load',
        'party_resolve_icon_model',
        'species_map.txt',
        'party_icons.v2.tried',
        'g_party_species_map_loaded = false',
    ]:
        assert needle in launcher, f'missing {needle!r} in runtime/ui/launcher.mm'

    s_start = launcher.index('static int party_model(int species) {')
    s_end = launcher.index('static PlatProc g_party_icons_proc;')
    model_code = launcher[s_start:s_end]

    i_start = launcher.index('static std::vector<std::pair<std::string, uint64_t>> g_party_icons;')
    i_end = launcher.index('// the panel: up to six cards', i_start)
    icon_code = launcher[i_start:i_end]

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        icons_dir = tmp / 'party_icons'
        icons_dir.mkdir()
        (icons_dir / 'species_map.txt').write_text(
            '25 0 25 0\n'
            '25 1 25 11\n'
            '909 0 1013 0\n'
            '954 0 1058 0\n'
        )
        # Minimal valid markers; our mock SDL_LoadPNG reads 1 byte ('C' = colored, 'G' = all-grey)
        (icons_dir / 'pm1013_00_00_00_0.png').write_bytes(b'C')
        (icons_dir / 'pm0025_11_00_00_0.png').write_bytes(b'C')
        (icons_dir / 'pm1058_00_00_00_0.png').write_bytes(b'G')

        model_code = model_code.replace('PARTY_ICONS', f'"{icons_dir}"')
        icon_code = icon_code.replace('PARTY_ICONS', f'"{icons_dir}"')

        cpp = f'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

struct PartyMon {{
    int species = 0, form = 0, level = 0;
    bool shiny = false, egg = false;
    std::string name;
}};

struct SDL_Surface {{ int w, h, pitch; uint8_t *pixels; }};
#define SDL_PIXELFORMAT_ABGR8888 1
static int g_load_calls = 0;
static uint64_t g_next_tex = 100;
static bool file_exists(const char *p) {{
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}}
static SDL_Surface *SDL_LoadPNG(const char *p) {{
    FILE *f = fopen(p, "rb");
    if (!f) return nullptr;
    int ch = fgetc(f);
    fclose(f);
    g_load_calls++;
    auto *s = new SDL_Surface{{2, 2, 8, new uint8_t[16]}};
    for (int i = 0; i < 4; i++) {{
        if (ch == 'C') {{
            s->pixels[i*4+0] = 240; s->pixels[i*4+1] = 80; s->pixels[i*4+2] = 40; s->pixels[i*4+3] = 255;
        }} else {{
            s->pixels[i*4+0] = 128; s->pixels[i*4+1] = 128; s->pixels[i*4+2] = 128; s->pixels[i*4+3] = 255;
        }}
    }}
    return s;
}}
static SDL_Surface *SDL_ConvertSurface(SDL_Surface *s, int) {{
    auto *c = new SDL_Surface{{s->w, s->h, s->pitch, new uint8_t[16]}};
    memcpy(c->pixels, s->pixels, 16);
    return c;
}}
static void SDL_DestroySurface(SDL_Surface *s) {{
    if (s) {{ delete[] s->pixels; delete s; }}
}}
static uint64_t party_texture(const void *, int, int) {{ return ++g_next_tex; }}

{model_code}
{icon_code}

int main() {{
    int mdl = -1, mfm = -1;
    assert(party_resolve_icon_model(909, 0, &mdl, &mfm) && mdl == 1013 && mfm == 0);
    assert(party_resolve_icon_model(25, 1, &mdl, &mfm) && mdl == 25 && mfm == 11);
    assert(!party_resolve_icon_model(9999, 0, &mdl, &mfm));

    // Fuecoco loads and caches
    PartyMon fuecoco{{909, 0, 5, false, false, "Fuecoco"}};
    uint64_t t1 = party_icon(fuecoco);
    assert(t1 == 101);
    int loads_after_1 = g_load_calls;
    assert(party_icon(fuecoco) == t1);
    assert(g_load_calls == loads_after_1);

    // Pikachu form 1 shiny falls back to non-shiny form 11
    PartyMon pika{{25, 1, 12, true, false, "Pikachu"}};
    uint64_t t2 = party_icon(pika);
    assert(t2 == 102);

    // All-grey placeholder falls back to 0 (Poké Ball)
    PartyMon pawmi_grey{{954, 0, 8, false, false, "Pawmi"}};
    assert(party_icon(pawmi_grey) == 0);

    // Unknown species / missing egg falls back to 0
    PartyMon unk{{9999, 0, 1, false, false, "Unknown"}};
    assert(party_icon(unk) == 0);
    PartyMon egg{{909, 0, 1, false, true, "Egg"}};
    assert(party_icon(egg) == 0);
    return 0;
}}
'''
        cxx = os.environ.get('CXX', shutil.which('clang++') or shutil.which('g++') or 'c++')
        cpp_file = tmp / 'test_icons.cpp'
        exe = tmp / 'test_icons'
        cpp_file.write_text(cpp)
        subprocess.run([cxx, '-std=c++17', str(cpp_file), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
    print('ok   party sprite species_map lookup, caching & Poké Ball fallbacks')


def test_prompt_textures_bc2_and_sv_names():
    pt_src = (ROOT / 'tools/za/prompt_textures.py').read_text()
    for needle in ['_decode_bc2_rgba', '_try_parse_trpmcatalog', 'species_map.txt', '0x1b', '0x1c', '0x20']:
        assert needle in pt_src, f'missing {needle!r} in tools/za/prompt_textures.py'
    try:
        import numpy as np
    except ImportError:
        print('ok   prompt_textures.py BC2/SV wiring (numpy not on host, skipping numeric BC2 check)')
        return
    start = pt_src.index('def _decode_bc2_rgba(')
    end = pt_src.index('def _try_parse_trpmcatalog(')
    ns = {'np': np}
    exec(pt_src[start:end], ns)
    # 1 block (4x4): alpha=0xF0 (px0=0, px1=255), c0=0xF800 (red), c1=0x001F (blue), idx all 2 ((2*red+blue+1)//3 = [170,0,85])
    blk = bytes([0xF0] + [0xFF] * 7 + [0x00, 0xF8, 0x1F, 0x00, 0xAA, 0xAA, 0xAA, 0xAA])
    rgba = ns['_decode_bc2_rgba'](blk, 4, 4)
    assert rgba.shape == (4, 4, 4)
    assert tuple(rgba[0, 0]) == (170, 0, 85, 0)
    assert tuple(rgba[0, 1]) == (170, 0, 85, 255)
    print('ok   prompt_textures.py BC2 decoder & SV icon wiring')


if __name__ == '__main__':
    test_launcher_party_cache_wiring()
    test_party_isolation_and_empty_state()
    test_party_sprite_lookup_and_fallbacks()
    test_prompt_textures_bc2_and_sv_names()
    print('test_team_isolation: OK')
