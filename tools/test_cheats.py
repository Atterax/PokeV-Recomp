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
        '"exp_candy_xs"',
        '"exp_candy_s"',
        '"exp_candy_m"',
        '"exp_candy_l"',
        '"exp_candy_xl"',
        '"shiny_charm"',
        'cheat_parse_state',
        'cheat_refresh_shiny',
        '"--query"',
        '"##toggle_switch"',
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

    # the Shiny Charm toggle never joins "Apply all in category", and removes through --remove
    assert 'if (!g_cheats[i].toggle && !g_cheats[i].runtime) batch.push_back(i);' in launcher
    # Higher Shiny Rate: a Shiny Cheats entry backed by a setting, never a save edit, off by default, 64x
    assert '{"shiny_charm", CHEAT_CAT_SHINY, "Shiny Charm", "Shiny Charm",' in launcher  # (grouped with Higher Shiny Rate)
    assert '{"higher_shiny_rate", CHEAT_CAT_SHINY, "Higher Shiny Rate", "Higher Shiny Rate",' in launcher
    assert 'TR("Shiny Cheats", "Cheats de Shiny")' in launcher
    assert 'g_cheats[idx].runtime)\n            continue;' in launcher, 'a runtime option must never reach zaimport'
    row = launcher[launcher.index('if (c.runtime) {'):launcher.index('} else if (c.toggle) {')]
    assert 'bool *flag = cheat_runtime_flag(c);' in row and '*flag = !on;' in row and 'settings_save();' in row
    # each runtime entry has its own setting: Higher Shiny Rate and the Tera Raid Shiny Cheat are independent
    flag_fn = launcher[launcher.index('static bool *cheat_runtime_flag('):]
    flag_fn = flag_fn[:flag_fn.index('\n}\n')]
    assert 'if (!strcmp(c.id, "tera_raid_shiny")) return &g_settings.sv_tera_raid_shiny;' in flag_fn
    assert 'return &g_settings.sv_higher_shiny_rate;' in flag_fn
    assert '{"tera_raid_shiny", CHEAT_CAT_SHINY, "Tera Raid Shiny Cheat", "Tera Raid Shiny Cheat",' in launcher
    tera = launcher[launcher.index('{"tera_raid_shiny"'):]
    assert tera[:tera.index('},') + 2].rstrip().endswith('false, 0, 0, true, 0, false, false, true},')  # (runtime)
    assert 'ui_invisible_button("##runtime_switch"' in row and 'if (sw_pressed) {' in row
    settings_c = (ROOT / 'runtime/settings.c').read_text()
    assert '.sv_shiny_rate = 64,' in settings_c and '.sv_higher_shiny_rate' not in settings_c.split('settings_load')[0]
    assert '"sv_higher_shiny_rate"' in settings_c and 'fprintf(f, "sv_higher_shiny_rate = %d\\n"' in settings_c
    # Tera Raid Shiny Cheat: off by default (no initializer), loaded and saved like Higher Shiny Rate
    assert '.sv_tera_raid_shiny' not in settings_c.split('settings_load')[0]
    assert '"sv_tera_raid_shiny"' in settings_c and 'fprintf(f, "sv_tera_raid_shiny = %d\\n"' in settings_c
    assert 'remove_id ? "--remove" : "--apply"' in launcher
    # regression (2026-12-01): the ON/OFF switch was only drawn - clicking it did nothing. It must be a widget, gated
    # like the button, and run the same action as the button.
    row = launcher[launcher.index('if (c.toggle) {'):launcher.index('} else if (button("##apply_one"')]
    assert 'ui_invisible_button("##toggle_switch"' in row, 'the Shiny Charm switch is not clickable'
    assert row.index('ImGui::BeginDisabled(!enabled)') < row.index('"##toggle_switch"'), 'switch not gated by enabled'
    assert 'if (sw_pressed && enabled) {' in row, 'the switch must run the toggle action'
    # 2026-12-10: the switch is the only control of a toggle (Shiny Charm) or runtime (Higher Shiny Rate, Tera Raid
    # Shiny Cheat) entry: no Turn on / Turn off button doing the same thing beside it
    rows = launcher[launcher.index('if (c.runtime) {'):launcher.index('} else if (button("##apply_one"')]
    for gone in ('##toggle_one', '##runtime_one', 'bt_pressed', 'TR("Turn on", "Ligar")', 'TR("Turn off", "Desligar")'):
        assert gone not in rows, gone
    assert rows.count('cheats_apply(') == 2 and rows.count('settings_save();') == 1  # (the actions themselves kept)
    assert 'bool enabled = has_save && c.supported && ts.valid && (!ts.owned || ts.can_remove);' in row

    # the start screen's party cards mark a shiny with sparkles (U+2728, drawn as three four-pointed sparkles), no
    # longer a five-pointed star
    card = launcher[launcher.index('if (m.shiny) {  // the sparkles mark (U+2728)'):]
    card = card[:card.index('const char *nm = m.egg')]
    assert 'pts[8]' in card and 'AddConcavePolyFilled(pts, 8, C_GOLD_HI)' in card and card.count('{') >= 4
    assert 'five-pointed' not in card and 'pts[10]' not in launcher[launcher.index('struct PartyMon'):]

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


def test_cheat_parse_state():
    # Extract CheatToggleState + cheat_parse_state from launcher.mm and test them with a host C++ compiler
    launcher = (ROOT / 'runtime/ui/launcher.mm').read_text()
    a = launcher.index('struct CheatToggleState {')
    a_end = launcher.index('};', a) + 2
    b = launcher.index('static bool cheat_parse_state(')
    b_end = launcher.index('\n}', b) + 2
    src = '#include <string>\n#include <string.h>\n#include <assert.h>\n' + launcher[a:a_end] + '\n' + launcher[b:b_end] + r'''
int main() {
    CheatToggleState st = {};
    assert(cheat_parse_state("state: owned=1 pokedex_known=1 pokedex_complete=0 can_remove=1 caught=5/400", st));
    assert(st.owned && st.dex_known && !st.dex_complete && st.can_remove);
    st = {};
    assert(cheat_parse_state("state: owned=1 pokedex_known=1 pokedex_complete=1 can_remove=0", st));
    assert(st.owned && st.dex_complete && !st.can_remove);
    st = {};
    assert(cheat_parse_state("state: owned=0 pokedex_known=0 pokedex_complete=0 can_remove=0", st));
    assert(!st.owned && !st.can_remove);
    /* malformed, errors, missing fields */
    st = {};
    assert(!cheat_parse_state("error: save file not found", st));
    assert(!cheat_parse_state("", st));
    assert(!cheat_parse_state(NULL, st));
    assert(!cheat_parse_state("state: owned=1 pokedex_known=1 pokedex_complete=0", st));
    assert(!cheat_parse_state("state: owned=x pokedex_known=1 pokedex_complete=0 can_remove=1", st));
    /* a remove the facts don't support is rejected */
    assert(!cheat_parse_state("state: owned=1 pokedex_known=0 pokedex_complete=0 can_remove=1", st));
    assert(!cheat_parse_state("state: owned=1 pokedex_known=1 pokedex_complete=1 can_remove=1", st));
    assert(!cheat_parse_state("state: owned=0 pokedex_known=1 pokedex_complete=0 can_remove=1", st));
    return 0;
}
'''
    cxx = shutil.which('clang++') or shutil.which('g++') or shutil.which('c++')
    if not cxx:
        print('SKIP: no C++ compiler for cheat_parse_state')
        return
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        (tmp / 'p.cpp').write_text(src)
        subprocess.run([cxx, '-std=c++17', str(tmp / 'p.cpp'), '-o', str(tmp / 'p')], check=True)
        subprocess.run([str(tmp / 'p')], check=True)
    print('ok   cheat_parse_state (Shiny Charm toggle state from zaimport --query)')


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

static byte[] MakeValidSave(GameVersion ver, uint money, bool dlc = true)
{
    // without DLC: no Kitakami Pokédex block (0xF5D7C0E2), no Blueberry points (0x66A33824), no DLC raid block
    // (0x100B93DA): SAV9SV.SaveRevision 0, and Zukan9 reads the old Paldea block
    var noDlc = new HashSet<uint> { 0xF5D7C0E2u, 0x66A33824u, 0x100B93DAu };
    // Jacq's diploma flags as real boolean blocks: ENABLE true, EVENT false (an edit must leave both alone)
    var bools = new Dictionary<uint, SCTypeCode> { [0xF0D246CCu] = SCTypeCode.Bool2, [0xF7900D11u] = SCTypeCode.Bool1 };
    var sizes = new Dictionary<uint, int>
    {
        [0x21C9BD44u] = 0xBB80,        // KItem
        [0xE3E89BD1u] = 0x68,          // KMyStatus
        [0x3AA1A9ADu] = 6 * 0x158,     // KParty
        [0x0D66012Cu] = 32 * 30 * 0x158, // KBox
        [0x19722C89u] = 0x600,         // KBoxLayout
        [0x4F35D0DDu] = 4,             // KMoney
        [0x0DEAAEBDu] = 0x20 * 2048,   // KZukan (Paldea block, PokeDexEntry9Paldea.SIZE per internal species)
        [0xF5D7C0E2u] = 0x18 * 2048,   // KZukanT1 (Kitakami block, PokeDexEntry9Kitakami.SIZE)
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
        if (!dlc && noDlc.Contains(key)) continue;
        if (bools.TryGetValue(key, out var bt))
        {
            blocks.Add(MakeBlock(key, bt, Array.Empty<byte>()));
            continue;
        }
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
    var items = pouches.First(p => p.Type == InventoryType.Items);
    // Exp. Candy M already owned, to check SET (not add) semantics. SV pouches hold one fixed entry per permitted
    // item (overwriting another entry's Index is dropped on write), so set the count on 1126's own entry.
    items.Items.First(i => i.Index == 1126).Count = 3;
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
    Assert(new SAV9SV(File.ReadAllBytes(savePath)).Inventory.First(p => p.Type == InventoryType.Items)
               .Items.First(i => i.Index == 1126).Count == 3, $"{slot} fixture must start with Exp. Candy M x3");

    var res = SaveCheatEngine.ApplyToFile(savePath, slot, new[]
    {
        new SaveCheatEngine.CheatSpec("master_ball", 99),
        new SaveCheatEngine.CheatSpec("rare_candy", 50),
        new SaveCheatEngine.CheatSpec("exp_candy_xs", 1),
        new SaveCheatEngine.CheatSpec("exp_candy_s", 5),
        new SaveCheatEngine.CheatSpec("exp_candy_m", 25),
        new SaveCheatEngine.CheatSpec("exp_candy_l", 100),
        new SaveCheatEngine.CheatSpec("exp_candy_xl", 999),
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
    Assert(GetCount(InventoryType.Items, 1124) == 1, $"{slot} Exp. Candy XS != 1");
    Assert(GetCount(InventoryType.Items, 1125) == 5, $"{slot} Exp. Candy S != 5");
    Assert(GetCount(InventoryType.Items, 1126) == 25, $"{slot} Exp. Candy M != 25 (pre-existing 3 must be replaced)");
    Assert(reloaded.Inventory.First(p => p.Type == InventoryType.Items).Items.Count(i => i.Index == 1126) == 1,
           $"{slot} Exp. Candy M duplicated");
    Assert(GetCount(InventoryType.Items, 1127) == 100, $"{slot} Exp. Candy L != 100");
    Assert(GetCount(InventoryType.Items, 1128) == 999, $"{slot} Exp. Candy XL != 999");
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
foreach (var id in new[] { "exp_candy_xs", "exp_candy_s", "exp_candy_m", "exp_candy_l", "exp_candy_xl" })
{
    Assert(SaveCheatEngine.TryParseSpec(id + ":999", out _, out _), $"{id}:999 should parse");
    Assert(!SaveCheatEngine.TryParseSpec(id + ":0", out _, out _), $"{id} qty 0 should fail");
    Assert(!SaveCheatEngine.TryParseSpec(id + ":1000", out _, out _), $"{id} qty 1000 should fail");
}

// 5. Rare Candy alone keeps its behaviour and leaves an owned Exp. Candy untouched
{
    var bytes = MakeValidSave(GameVersion.VL, 1);
    var r = SaveCheatEngine.ApplyToBytes(bytes, "violet", new[] { new SaveCheatEngine.CheatSpec("rare_candy", 7) }, out var outB);
    Assert(r.Success && outB != null, $"rare_candy only failed: {r.Message}");
    var it = new SAV9SV(outB!).Inventory.First(p => p.Type == InventoryType.Items).Items;
    Assert(it.First(i => i.Index == 50).Count == 7, "Rare Candy != 7");
    Assert(it.First(i => i.Index == 1126).Count == 3, "Exp. Candy M changed by an unrelated cheat");
}
Assert(!SaveCheatEngine.ApplyToFile(Path.Combine(tmp, "nonexistent"), "violet",
       new[] { new SaveCheatEngine.CheatSpec("master_ball", 1) }).Success, "missing file should fail");

Console.WriteLine("ok   PKHeX.Core SaveCheatEngine tests (Violet, Scarlet, TMs, preservation, failures)");

// 6. Shiny Charm toggle (item 632, Key Items): add / remove / query, gated on the Paldea Pokédex
const int Charm = 632, Oval = 631;
const ushort Sprigatito = 906; // Paldea #1

static Dictionary<string, string> Q(byte[] bytes, string slot)
{
    var r = SaveCheatEngine.QueryBytes(bytes, slot, "shiny_charm");
    Assert(r.Success, $"query failed: {r.Message}");
    Assert(r.Message.StartsWith("state: "), $"query output: {r.Message}");
    return r.Message[7..].Split(' ').Select(kv => kv.Split('=')).ToDictionary(a => a[0], a => a[1]);
}

static byte[] MakeShinySave(GameVersion ver, bool dlc, bool owned, bool dexComplete)
{
    var sav = new SAV9SV(MakeValidSave(ver, 4242, dlc));
    var pouches = sav.Inventory;
    var key = pouches.First(p => p.Type == InventoryType.KeyItems);
    foreach (var it in key.Items)
    {
        if (it.Index == Charm) { if (owned) it.Count = 1; else { it.Index = 0; it.Count = 0; } }
        else if (it.Index == Oval) it.Count = 1;
    }
    sav.Inventory = pouches;
    sav.Zukan.CaughtAll();
    if (!dexComplete)
        sav.Zukan.ClearDexEntryAll(Sprigatito);
    return sav.Write();
}

static int KeyCount(byte[] bytes, int id)
{
    var key = new SAV9SV((byte[])bytes.Clone()).Inventory.First(p => p.Type == InventoryType.KeyItems);
    return key.Items.Where(i => i.Index == id).Sum(i => i.Count);
}

static int KeyEntries(byte[] bytes, int id) =>
    new SAV9SV((byte[])bytes.Clone()).Inventory.First(p => p.Type == InventoryType.KeyItems).Items.Count(i => i.Index == id && i.Count > 0);

// Every block other than the item block, as key -> (type, data): event flags and the Pokédex must not change.
static Dictionary<uint, string> NonItemBlocks(byte[] bytes)
{
    var sav = new SAV9SV((byte[])bytes.Clone());
    return sav.AllBlocks.Where(b => b.Key != 0x21C9BD44u)
              .ToDictionary(b => b.Key, b => b.Type + ":" + Convert.ToHexString(b.Data));
}

static string Inv(byte[] bytes, bool skipCharm)
{
    var sav = new SAV9SV((byte[])bytes.Clone());
    return string.Join(";", sav.Inventory.Select(p => p.Type + "=" + string.Join(",",
        p.Items.Where(i => i.Index != 0 && i.Count > 0 && !(skipCharm && i.Index == Charm))
               .OrderBy(i => i.Index).Select(i => $"{i.Index}x{i.Count}"))));
}

static byte[] Apply(byte[] bytes, string slot, SaveCheatEngine.CheatSpec spec, bool expectOk = true)
{
    var r = SaveCheatEngine.ApplyToBytes(bytes, slot, new[] { spec }, out var outB);
    Assert(r.Success == expectOk, $"{spec} expected success={expectOk}: {r.Message}");
    if (!expectOk) { Assert(outB is null, $"{spec} failed but returned bytes"); return bytes; }
    Assert(new SAV9SV((byte[])outB!.Clone()).ChecksumsValid, $"{spec} checksums invalid");
    Assert(SwishCrypto.GetIsHashValid(outB!), $"{spec} hash invalid");
    return outB!;
}

var add = new SaveCheatEngine.CheatSpec("shiny_charm", 1);
var rem = new SaveCheatEngine.CheatSpec("shiny_charm", 0, Remove: true);

foreach (var (slot, ver) in new[] { ("violet", GameVersion.VL), ("scarlet", GameVersion.SL) })
foreach (bool dlc in new[] { true, false })
{
    string tag = $"{slot}/{(dlc ? "dlc" : "base")}";
    Assert((new SAV9SV(MakeValidSave(ver, 1, dlc)).SaveRevision == 0) == !dlc, $"{tag} fixture revision");

    // the four states
    foreach (var (owned, complete) in new[] { (false, false), (true, false), (true, true), (false, true) })
    {
        var b = MakeShinySave(ver, dlc, owned, complete);
        var q = Q(b, slot);
        Assert(q["owned"] == (owned ? "1" : "0"), $"{tag} owned={owned} complete={complete}: {string.Join(' ', q)}");
        Assert(q["pokedex_known"] == "1", $"{tag} pokedex unknown: {string.Join(' ', q)}");
        Assert(q["pokedex_complete"] == (complete ? "1" : "0"), $"{tag} complete={complete}: {string.Join(' ', q)}");
        Assert(q["can_remove"] == (owned && !complete ? "1" : "0"), $"{tag} can_remove owned={owned} complete={complete}");
        Assert(q["caught"] == (complete ? "400/400" : "399/400"), $"{tag} caught {q["caught"]}");
        Assert(KeyCount(b, Oval) == 1, $"{tag} fixture Oval Charm");
    }

    // add to a save without it, then add again: one entry, count 1, nothing else changed
    var absent = MakeShinySave(ver, dlc, false, false);
    Assert(KeyEntries(absent, Charm) == 0, $"{tag} fixture should lack the charm");
    var added = Apply(absent, slot, add);
    Assert(KeyCount(added, Charm) == 1 && KeyEntries(added, Charm) == 1, $"{tag} add");
    Assert(Q(added, slot)["owned"] == "1", $"{tag} query after add");
    var added2 = Apply(added, slot, add);
    Assert(KeyCount(added2, Charm) == 1 && KeyEntries(added2, Charm) == 1, $"{tag} add twice duplicated");
    Assert(Inv(added2, false) == Inv(added, false), $"{tag} second add changed the inventory");
    Assert(Inv(added, true) == Inv(absent, true), $"{tag} add changed other items");
    Assert(KeyCount(added, Oval) == 1, $"{tag} Oval Charm changed by add");
    var before = NonItemBlocks(absent);
    var after = NonItemBlocks(added);
    Assert(before.Count == after.Count && before.All(kv => after[kv.Key] == kv.Value), $"{tag} add changed a non-item block");
    var sav0 = new SAV9SV((byte[])added.Clone());
    Assert(sav0.Accessor.GetBlock(0xF0D246CCu).Type == SCTypeCode.Bool2 && sav0.Accessor.GetBlock(0xF7900D11u).Type == SCTypeCode.Bool1,
           $"{tag} diploma flags changed");

    // remove with the Pokédex incomplete, then remove again
    var removed = Apply(added, slot, rem);
    Assert(KeyEntries(removed, Charm) == 0, $"{tag} remove");
    Assert(Q(removed, slot)["owned"] == "0", $"{tag} query after remove");
    var removed2 = Apply(removed, slot, rem);
    Assert(KeyEntries(removed2, Charm) == 0 && Inv(removed2, false) == Inv(removed, false), $"{tag} remove twice");
    Assert(Inv(removed, true) == Inv(added, true), $"{tag} remove changed other items");
    var afterRem = NonItemBlocks(removed);
    Assert(before.All(kv => afterRem[kv.Key] == kv.Value), $"{tag} remove changed a non-item block");

    // the Pokédex complete: the charm stays; adding when absent still works
    var earned = MakeShinySave(ver, dlc, true, true);
    Apply(earned, slot, rem, expectOk: false);
    var absentComplete = MakeShinySave(ver, dlc, false, true);
    var addedComplete = Apply(absentComplete, slot, add);
    Assert(KeyCount(addedComplete, Charm) == 1, $"{tag} add with complete Pokédex");
    Assert(Q(addedComplete, slot)["can_remove"] == "0", $"{tag} complete Pokédex must lock");

    // a query never writes
    string qp = Path.Combine(tmp, $"query_{slot}_{dlc}");
    File.WriteAllBytes(qp, added);
    Assert(SaveCheatEngine.QueryFile(qp, slot, "shiny_charm").Success, $"{tag} QueryFile");
    Assert(File.ReadAllBytes(qp).SequenceEqual(added), $"{tag} query modified the save");
    Assert(!SaveCheatEngine.QueryFile(qp, slot == "violet" ? "scarlet" : "violet", "shiny_charm").Success, $"{tag} wrong game query");
}

// Paldea only: Kitakami / Blueberry species don't count; forms aren't extra species; the active block is read
{
    var pt = new SAV9SV(MakeValidSave(GameVersion.VL, 1)).Personal;
    ushort kitaOnly = 0, formOnly = 0;
    for (ushort sp = 1; sp <= 1025; sp++)
    {
        if (!pt.IsSpeciesInGame(sp)) continue;
        var f0 = pt.GetFormEntry(sp, 0);
        bool anyPaldea = false;
        for (byte f = 0; f <= f0.FormCount; f++) anyPaldea |= pt.GetFormEntry(sp, f).DexPaldea != 0;
        if (kitaOnly == 0 && !anyPaldea && (f0.DexKitakami != 0 || f0.DexBlueberry != 0)) kitaOnly = sp;
        if (formOnly == 0 && f0.DexPaldea == 0 && anyPaldea) formOnly = sp;
    }
    Assert(kitaOnly != 0, "no Kitakami/Blueberry-only species found");
    var s = new SAV9SV(MakeValidSave(GameVersion.VL, 1));
    s.Zukan.CaughtAll();
    s.Zukan.ClearDexEntryAll(kitaOnly);
    var st = SaveCheatEngine.GetPaldeaDexStatus(s);
    Assert(st.Known && st.Complete && st.Total == 400, $"species {kitaOnly} (not Paldea) changed the result: {st}");
    if (formOnly != 0)
    {
        var s2 = new SAV9SV(MakeValidSave(GameVersion.VL, 1));
        s2.Zukan.CaughtAll();
        s2.Zukan.ClearDexEntryAll(formOnly);
        var st2 = SaveCheatEngine.GetPaldeaDexStatus(s2);
        Assert(st2.Known && !st2.Complete && st2.Caught == 399, $"species {formOnly} (Paldea by a form) not counted: {st2}");
        Console.WriteLine($"     (Paldea by a form only: species {formOnly})");
    }
    // DLC save: the old Paldea block full, the Kitakami block (the one the game uses since 2.0.1) empty -> incomplete
    var s3 = new SAV9SV(MakeValidSave(GameVersion.VL, 1));
    s3.Zukan.DexPaldea.CaughtAll();
    var st3 = SaveCheatEngine.GetPaldeaDexStatus(s3);
    Assert(st3.Known && !st3.Complete && st3.Caught == 0, $"stale Paldea block was read: {st3}");
    Console.WriteLine($"     (Kitakami/Blueberry-only species checked: {kitaOnly})");
}

// quantities and invalid saves
Assert(SaveCheatEngine.TryParseSpec("shiny_charm:1", out _, out _), "shiny_charm:1 should parse");
Assert(SaveCheatEngine.TryParseSpec("shiny_charm", out _, out _), "shiny_charm should parse");
Assert(!SaveCheatEngine.TryParseSpec("shiny_charm:0", out _, out _), "shiny_charm:0 should fail");
Assert(!SaveCheatEngine.TryParseSpec("shiny_charm:2", out _, out _), "shiny_charm:2 should fail");
Assert(!SaveCheatEngine.TryParseSpec("shiny_charm:999", out _, out _), "shiny_charm:999 should fail");
Assert(SaveCheatEngine.TryParseSpec("rare_candy:999", out _, out _), "rare_candy:999 must still parse");
{
    string junkPath = Path.Combine(tmp, "junk_query");
    byte[] junk = new byte[4096];
    RandomNumberGenerator.Fill(junk);
    File.WriteAllBytes(junkPath, junk);
    Assert(!SaveCheatEngine.QueryFile(junkPath, "violet", "shiny_charm").Success, "junk save query should fail");
    Assert(File.ReadAllBytes(junkPath).SequenceEqual(junk), "junk query modified bytes");
    Assert(!SaveCheatEngine.QueryFile(Path.Combine(tmp, "nonexistent"), "violet", "shiny_charm").Success, "missing save query should fail");
    var corruptRemove = SaveCheatEngine.ApplyToFile(junkPath, "violet", new[] { rem });
    Assert(!corruptRemove.Success && File.ReadAllBytes(junkPath).SequenceEqual(junk), "remove on junk save");
}
// CLI fixtures: Pokédex incomplete, charm absent
File.WriteAllBytes(Path.Combine(tmp, "shiny_violet_main"), MakeShinySave(GameVersion.VL, true, false, false));
File.WriteAllBytes(Path.Combine(tmp, "shiny_scarlet_main"), MakeShinySave(GameVersion.SL, true, false, false));
File.WriteAllBytes(Path.Combine(tmp, "shiny_violet_complete_main"), MakeShinySave(GameVersion.VL, true, true, true));
Console.WriteLine("ok   Shiny Charm toggle (Violet, Scarlet, with and without DLC, Pokédex gating, flags untouched)");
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
                '--apply', 'exp_candy_xs:5',
                '--apply', 'exp_candy_xl:999',
                '--apply', 'gold_bottle_cap:25',
                '--apply', 'ability_patch:999',
            ], capture_output=True, text=True, check=True)
            assert 'ok:' in r.stdout, r.stdout
        print('ok   zaimport --cheat CLI invocation (5, 15, 25, 999 for Violet & Scarlet)')

        def za(*a):
            return subprocess.run(['dotnet', str(za_out / 'zaimport.dll'), '--cheat', *a], capture_output=True, text=True)

        def state(path, slot):
            r = za('--save', str(path), '--game', slot, '--query', 'shiny_charm')
            assert r.returncode == 0 and r.stdout.strip().startswith('state: '), r.stdout
            return dict(kv.split('=') for kv in r.stdout.strip()[7:].split())

        for slot in ('violet', 'scarlet'):
            sp = tmp / f'shiny_{slot}_main'
            before = sp.read_bytes()
            st = state(sp, slot)
            assert st['owned'] == '0' and st['pokedex_complete'] == '0' and st['can_remove'] == '0', st
            assert sp.read_bytes() == before, 'query modified the save'
            for bad in ('shiny_charm:0', 'shiny_charm:2'):
                r = za('--save', str(sp), '--game', slot, '--apply', bad)
                assert r.returncode != 0 and r.stdout.startswith('error:'), r.stdout
                assert sp.read_bytes() == before, f'{bad} modified the save'
            r = za('--save', str(sp), '--game', slot, '--apply', 'shiny_charm:1')
            assert r.returncode == 0 and 'ok:' in r.stdout, r.stdout
            st = state(sp, slot)
            assert st['owned'] == '1' and st['can_remove'] == '1', st
            r = za('--save', str(sp), '--game', slot, '--remove', 'shiny_charm')
            assert r.returncode == 0 and 'ok:' in r.stdout, r.stdout
            assert state(sp, slot)['owned'] == '0'
            # wrong game, removing a non-toggle cheat, query mixed with an edit
            other = 'scarlet' if slot == 'violet' else 'violet'
            assert za('--save', str(sp), '--game', other, '--query', 'shiny_charm').returncode != 0
            assert za('--save', str(sp), '--game', slot, '--remove', 'rare_candy').returncode != 0
            assert za('--save', str(sp), '--game', slot, '--query', 'shiny_charm', '--apply', 'shiny_charm:1').returncode != 0
        # complete Pokédex: locked
        cp = tmp / 'shiny_violet_complete_main'
        before = cp.read_bytes()
        st = state(cp, 'violet')
        assert st['owned'] == '1' and st['pokedex_complete'] == '1' and st['can_remove'] == '0', st
        r = za('--save', str(cp), '--game', 'violet', '--remove', 'shiny_charm')
        assert r.returncode != 0 and 'complete' in r.stdout, r.stdout
        assert cp.read_bytes() == before, 'refused remove modified the save'
        # invalid save
        junk = tmp / 'junk_cli'
        junk.write_bytes(os.urandom(4096))
        r = za('--save', str(junk), '--game', 'violet', '--query', 'shiny_charm')
        assert r.returncode != 0 and r.stdout.startswith('error:'), r.stdout
        print('ok   zaimport --cheat --query/--apply/--remove shiny_charm CLI (Violet & Scarlet, locked, invalid)')


if __name__ == '__main__':
    test_launcher_cheats_wiring()
    test_cheat_qty_parser()
    test_cheat_parse_state()
    test_save_cheat_engine_pkhex()
    print('test_cheats: OK')
