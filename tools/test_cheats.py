"""Regression tests for PokeV-Recomp Cheats section:
- PKHeX.Core (SAV9SV) save-editing engine (tools/zaimport --cheat):
  - Violet & Scarlet save compatibility
  - Master Balls, Rare Candies, Golden Bottle Caps, Ability Capsules, Ability Patches, All TMs
  - Unrelated save data preservation (OT, Money, unrelated items)
  - Failure handling (game mismatch, corrupt file, missing file, invalid qty) without modifying save
- Launcher UI wiring & backup/restore invariants
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def test_launcher_cheats_wiring():
    launcher = (ROOT / 'runtime/ui/launcher.mm').read_text()
    for needle in [
        'TAB_CHEATS',
        'g_cheats_slot',
        'cheats_slot_name()',
        'cheat_backup_save',
        'cheats_apply',
        'game_in_play()',
        'CHEAT_CAT_ALL',
        'CHEAT_CAT_ITEMS',
        'CHEAT_CAT_TRAINING',
        'CHEAT_CAT_TMS',
        'g_cheat_search',
        '"master_ball"',
        '"gold_bottle_cap"',
        '"rare_candy"',
        '"ability_capsule"',
        '"ability_patch"',
        '"all_tms"',
        'Apply all in category',
        'cheat_parse_clamp_qty',
        '"##qty_edit"',
        '"##qty_in"',
        '"##minus"',
        '"##plus"',
    ]:
        assert needle in launcher, f'missing {needle!r} in runtime/ui/launcher.mm'

    zaimport_prog = (ROOT / 'tools/zaimport/Program.cs').read_text()
    assert '--cheat' in zaimport_prog
    assert 'SaveCheatEngine.Run' in zaimport_prog
    print('ok   launcher.mm & zaimport --cheat wiring')


def test_cheat_qty_parser():
    # Extract cheat_parse_clamp_qty from runtime/ui/launcher.mm and test it directly with clang/gcc
    launcher = (ROOT / 'runtime/ui/launcher.mm').read_text()
    start = launcher.index('static int cheat_parse_clamp_qty(')
    end = launcher.index('\n}', start) + 2
    fn_src = launcher[start:end]

    c_src = fn_src + r'''
#include <assert.h>
int main(void) {
    /* Valid manual entries */
    assert(cheat_parse_clamp_qty("1", 99, 999) == 1);
    assert(cheat_parse_clamp_qty("5", 99, 999) == 5);
    assert(cheat_parse_clamp_qty("15", 99, 999) == 15);
    assert(cheat_parse_clamp_qty("25", 99, 999) == 25);
    assert(cheat_parse_clamp_qty("999", 99, 999) == 999);
    assert(cheat_parse_clamp_qty(" 25 ", 99, 999) == 25);

    /* Above limit clamps to max_qty */
    assert(cheat_parse_clamp_qty("1000", 25, 999) == 999);
    assert(cheat_parse_clamp_qty("999999999999", 25, 999) == 999);

    /* Invalid, negative, zero, empty preserve current_qty */
    assert(cheat_parse_clamp_qty("0", 25, 999) == 25);
    assert(cheat_parse_clamp_qty("-5", 25, 999) == 25);
    assert(cheat_parse_clamp_qty("", 25, 999) == 25);
    assert(cheat_parse_clamp_qty("   ", 25, 999) == 25);
    assert(cheat_parse_clamp_qty("abc", 25, 999) == 25);
    assert(cheat_parse_clamp_qty("12abc", 25, 999) == 25);
    assert(cheat_parse_clamp_qty(0, 25, 999) == 25);
    return 0;
}
'''
    cc = os.environ.get('CC', shutil.which('clang') or shutil.which('gcc') or 'cc')
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        src = tmp / 'test_qty.c'
        exe = tmp / 'test_qty'
        src.write_text(c_src)
        subprocess.run([cc, '-std=gnu11', str(src), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
    print('ok   cheat_parse_clamp_qty manual quantity validation & clamping')


def test_save_cheat_engine_pkhex():
    if not shutil.which('dotnet'):
        print('SKIP: dotnet not available for SaveCheatEngine PKHeX.Core tests')
        return

    cs_harness = r'''
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Security.Cryptography;
using PKHeX.Core;

static void Assert(bool cond, string msg)
{
    if (!cond) throw new Exception("Assertion failed: " + msg);
}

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

static byte[] MakeValidSave(GameVersion ver, uint money)
{
    var sizes = new Dictionary<uint, int>
    {
        [0x21C9BD44u] = 0xBB80,        // KItem
        [0xE3E89BD1u] = 0x68,          // KMyStatus
        [0x3AA1A9ADu] = 6 * 0x158,     // KParty
        [0x0D66012Cu] = 32 * 30 * 0x158, // KBox
        [0x19722C89u] = 0x600,         // KBoxLayout
        [0x4F35D0DDu] = 4,             // KMoney
        [0xEDAFF794u] = 4,             // KPlayTime
        [0xCAAC8800u] = 0x20000,       // KTeraRaidPaldea
        [0x100B93DAu] = 0x20000,       // KTeraRaidDLC
        [0x0C62D416u] = 0x20000,       // KTeraRaidBlueberry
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
        if (key == 0xE3E89BD1u) data[0x05] = (byte)ver;
        if (key == 0x4F35D0DDu)
        {
            BinaryPrimitives.WriteUInt32LittleEndian(data, money);
            blocks.Add(MakeBlock(key, SCTypeCode.UInt32, data));
            continue;
        }
        blocks.Add(MakeBlock(key, SCTypeCode.Object, data));
    }
    blocks.Sort((a, b) => a.Key.CompareTo(b.Key));
    byte[] raw = SwishCrypto.Encrypt(blocks);

    var sav = new SAV9SV(raw);
    sav.Version = ver;
    var pouches = sav.Inventory;
    var med = pouches.First(p => p.Type == InventoryType.Medicine);
    med.Items[0].Index = 17; // Potion
    med.Items[0].Count = 5;
    sav.Inventory = pouches;
    return sav.Write();
}

string tmp = args[0];
string zaimportDll = args[1];

// 1. Violet & Scarlet valid save edits
foreach (var (slot, ver) in new[] { ("violet", GameVersion.VL), ("scarlet", GameVersion.SL) })
{
    string savePath = Path.Combine(tmp, $"{slot}_main");
    File.WriteAllBytes(savePath, MakeValidSave(ver, 123456));

    var res = SaveCheatEngine.ApplyToFile(savePath, slot, new[]
    {
        new SaveCheatEngine.CheatSpec("master_ball", 99),
        new SaveCheatEngine.CheatSpec("rare_candy", 50),
        new SaveCheatEngine.CheatSpec("gold_bottle_cap", 25),
        new SaveCheatEngine.CheatSpec("ability_capsule", 10),
        new SaveCheatEngine.CheatSpec("ability_patch", 15),
        new SaveCheatEngine.CheatSpec("all_tms", 2),
    });
    Assert(res.Success, $"{slot} ApplyToFile failed: {res.Message}");

    byte[] outBytes = File.ReadAllBytes(savePath);
    Assert(SwishCrypto.GetIsHashValid(outBytes), $"{slot} SwishCrypto hash invalid after edit");
    var reloaded = new SAV9SV(outBytes);
    Assert(reloaded.ChecksumsValid, $"{slot} checksums invalid after edit");

    // Verify requested quantities
    int GetCount(InventoryType pt, int id) =>
        reloaded.Inventory.First(p => p.Type == pt).Items.First(i => i.Index == id).Count;

    Assert(GetCount(InventoryType.Balls, 1) == 99, $"{slot} Master Ball != 99");
    Assert(GetCount(InventoryType.Items, 50) == 50, $"{slot} Rare Candy != 50");
    Assert(GetCount(InventoryType.Items, 796) == 25, $"{slot} Gold Bottle Cap != 25");
    Assert(GetCount(InventoryType.Items, 645) == 10, $"{slot} Ability Capsule != 10");
    Assert(GetCount(InventoryType.Items, 1606) == 15, $"{slot} Ability Patch != 15");

    var tmPouch = reloaded.Inventory.First(p => p.Type == InventoryType.TMHMs);
    var legalTMs = tmPouch.GetAllItems();
    Assert(legalTMs.Length >= 200, $"{slot} expected >=200 TMs, got {legalTMs.Length}");
    foreach (ushort tmId in legalTMs)
    {
        var item = tmPouch.Items.FirstOrDefault(i => i.Index == tmId);
        Assert(item != null && item.Count >= 2, $"{slot} TM {tmId} missing or count < 2");
    }

    // Verify unrelated save data preserved
    Assert(reloaded.Version == ver, $"{slot} Version modified: {reloaded.Version}");
    Assert(reloaded.Money == 123456, $"{slot} Money modified: {reloaded.Money}");
    Assert(GetCount(InventoryType.Medicine, 17) == 5, $"{slot} unrelated Potion modified");
}

// 2. Game mismatch must fail without modifying save
{
    string scarletPath = Path.Combine(tmp, "mismatch_scarlet");
    byte[] orig = MakeValidSave(GameVersion.SL, 999);
    File.WriteAllBytes(scarletPath, orig);
    var res = SaveCheatEngine.ApplyToFile(scarletPath, "violet", new[] { new SaveCheatEngine.CheatSpec("master_ball", 10) });
    Assert(!res.Success, "expected Scarlet save with violet slot to fail");
    Assert(File.ReadAllBytes(scarletPath).SequenceEqual(orig), "mismatch modified save bytes");
}

// 3. Corrupt save must fail without modifying save
{
    string corruptPath = Path.Combine(tmp, "corrupt_main");
    byte[] junk = new byte[4096];
    RandomNumberGenerator.Fill(junk);
    File.WriteAllBytes(corruptPath, junk);
    var res = SaveCheatEngine.ApplyToFile(corruptPath, "violet", new[] { new SaveCheatEngine.CheatSpec("master_ball", 10) });
    Assert(!res.Success, "expected corrupt save to fail");
    Assert(File.ReadAllBytes(corruptPath).SequenceEqual(junk), "corrupt save bytes were modified");
}

// 4. Invalid specs & missing file
Assert(!SaveCheatEngine.TryParseSpec("master_ball:0", out _, out _), "qty 0 should fail");
Assert(!SaveCheatEngine.TryParseSpec("master_ball:1000", out _, out _), "qty 1000 should fail");
Assert(!SaveCheatEngine.TryParseSpec("unknown_cheat:1", out _, out _), "unknown cheat should fail");
Assert(!SaveCheatEngine.ApplyToFile(Path.Combine(tmp, "nonexistent"), "violet",
       new[] { new SaveCheatEngine.CheatSpec("master_ball", 1) }).Success, "missing file should fail");

Console.WriteLine("ok   PKHeX.Core SaveCheatEngine tests (Violet, Scarlet, TMs, preservation, failures)");
'''

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        # Build tools/zaimport first so we can reference its bin/Release/net8.0/zaimport.dll and PKHeX.Core.dll
        subprocess.run(['dotnet', 'build', 'tools/zaimport', '-c', 'Release', '--verbosity', 'quiet'],
                       cwd=ROOT, check=True)
        za_out = ROOT / 'tools/zaimport/bin/Release/net8.0'

        harness_dir = tmp / 'harness'
        harness_dir.mkdir()
        (harness_dir / 'Program.cs').write_text(cs_harness)
        (harness_dir / 'harness.csproj').write_text(f'''<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <OutputType>Exe</OutputType>
    <TargetFramework>net8.0</TargetFramework>
    <ImplicitUsings>enable</ImplicitUsings>
    <Nullable>enable</Nullable>
  </PropertyGroup>
  <ItemGroup>
    <Reference Include="zaimport">
      <HintPath>{za_out / "zaimport.dll"}</HintPath>
    </Reference>
    <Reference Include="PKHeX.Core">
      <HintPath>{za_out / "PKHeX.Core.dll"}</HintPath>
    </Reference>
  </ItemGroup>
</Project>
''')
        subprocess.run(['dotnet', 'run', '--project', str(harness_dir), '--verbosity', 'quiet', '--',
                        str(tmp), str(za_out / 'zaimport.dll')], check=True)

        # Also test the CLI entrypoint directly (`dotnet <zaimport.dll> --cheat ...`) with exact manual quantities (5, 15, 25, 999)
        for slot in ('violet', 'scarlet'):
            cli_save = tmp / f'cli_{slot}_main'
            shutil.copyfile(tmp / f'{slot}_main', cli_save)
            r = subprocess.run([
                'dotnet', str(za_out / 'zaimport.dll'),
                '--cheat', '--save', str(cli_save), '--game', slot,
                '--apply', 'master_ball:5',
                '--apply', 'rare_candy:15',
                '--apply', 'gold_bottle_cap:25',
                '--apply', 'ability_patch:999',
            ], capture_output=True, text=True, check=True)
            assert 'ok:' in r.stdout, r.stdout
        print('ok   zaimport --cheat CLI invocation (5, 15, 25, 999 for Violet & Scarlet)')


if __name__ == '__main__':
    test_launcher_cheats_wiring()
    test_cheat_qty_parser()
    test_save_cheat_engine_pkhex()
    print('test_cheats: OK')
