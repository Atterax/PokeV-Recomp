// Tera Raid Shiny Cheat: are the substitute seeds' Pokémon legal, and the same encounter as the den's? Offline test.
// Input: lines "orig sub species stars game" (tools/test_sv_tera_raid_shiny.c SV_TERA_PKHEX_LIST; species = the game's
// internal number, as the raid tables; game = violet / scarlet). For each line:
//   1. the den's encounter = PKHeX's Paldea templates with that species (converted to National) and stars that
//      CanBeEncountered(orig) for that game's interval (exactly one, or the line fails);
//   2. the Pokémon of BOTH seeds, built as EncounterTera9.ConvertToPKM does with a given seed (GenerateData +
//      GetTeraType; no field edited afterwards), written as a stored PK9 and read back;
//   3. LegalityAnalysis on each: must be legal, matched to that same template; the substitute must be shiny, its Tera
//      the den's, its EC sub + 0x229D6A5B and Tera9RNG.GetOriginalSeed(pk) == sub;
//   4. negative control per line: the substitute's file with its PID replaced by the den's own PID adapted shiny
//      (the "rewrite the PID" approach this cheat does NOT use) must be ILLEGAL.
// "check <file.pk9> ...": LegalityAnalysis of caught Pokémon (the gameplay test).
// Trainer: TID 12345 / SID 54321 (SimpleTrainerInfo), the line's game, English, OT "PokeV".
using System.Reflection;
using PKHeX.Core;

if (args.Length >= 3 && args[0] == "save")  // save <copy of main> <out dir> <seed> ...: finds, exports and checks
{
    var sav = SaveUtil.GetSaveFile(File.ReadAllBytes(args[1])) as SAV9SV;  // (a copy; never written back)
    if (sav is null) { Console.WriteLine("not a Scarlet/Violet save"); return 2; }
    var want = args.Skip(3).Select(x => Convert.ToUInt32(x, 16)).ToHashSet();
    Directory.CreateDirectory(args[2]);
    int found = 0, bad = 0;
    var all = sav.PartyData.Select((pk, i) => ($"party {i + 1}", pk))
        .Concat(sav.BoxData.Select((pk, i) => ($"box {i / 30 + 1} slot {i % 30 + 1}", pk)));
    Console.WriteLine($"save: {sav.Version} OT {sav.OT} TID {sav.DisplayTID} party {sav.PartyCount}");
    foreach (var (where, pk) in all)
    {
        if (pk is not PK9 c || c.Species == 0) continue;
        uint sd = Tera9RNG.GetOriginalSeed(c);
        bool raid = c.MetLocation == Locations.TeraCavern9 || c.EncryptionConstant - 0x229D6A5Bu == sd;
        if (!want.Contains(sd)) continue;
        found++;
        var path = Path.Combine(args[2], $"captured-{sd:x8}.pk9");
        var buf = new byte[0x148];
        c.WriteDecryptedDataStored(buf);
        File.WriteAllBytes(path, buf);
        var la = new LegalityAnalysis(c);
        Console.WriteLine($"== {where}: {path}");
        Console.WriteLine($"   species {c.Species} form {c.Form} met level {c.MetLevel} level {c.CurrentLevel} met location {c.MetLocation} ball {c.Ball} OT {c.OriginalTrainerName} {(raid ? "" : "")}");
        Console.WriteLine($"   {Line(c)} PID-xor {c.ShinyXor} ID32 {c.ID32:x8}");
        Console.WriteLine($"   seed from EC {sd:x8}; LEGAL = {la.Valid}; encounter: {la.EncounterMatch.GetType().Name} \"{la.EncounterMatch.Name}\"" +
                          (la.EncounterMatch is EncounterTera9 m ? $" species {m.Species} {m.Stars}* gem {m.TeraType} minVL {m.RandRateMinViolet}" : ""));
        foreach (var line in la.Report(true).Split('\n')) Console.WriteLine("   | " + line.TrimEnd());
        if (!la.Valid) bad++;
    }
    Console.WriteLine($"found {found} Pokémon from the given seeds; {bad} not legal");
    return found > 0 && bad == 0 ? 0 : 1;
}
if (args.Length >= 2 && args[0] == "check")  // check <file.pk9|.pk9 ...>: a caught Pokémon, exported from the game's save
{
    int bad = 0;
    foreach (var f in args.Skip(1))
    {
        var c = EntityFormat.GetFromBytes(File.ReadAllBytes(f)) as PK9;
        if (c is null) { Console.WriteLine($"== {f}: not a PK9"); bad++; continue; }
        var la = new LegalityAnalysis(c);
        uint sd = Tera9RNG.GetOriginalSeed(c);
        Console.WriteLine($"== {f}: species {c.Species} form {c.Form} level {c.MetLevel} {Line(c)}");
        Console.WriteLine($"   seed from EC {sd:x8}; LEGAL = {la.Valid}; encounter: {la.EncounterMatch.GetType().Name} \"{la.EncounterMatch.Name}\"");
        foreach (var line in la.Report(true).Split('\n')) Console.WriteLine("   | " + line.TrimEnd());
        if (!la.Valid) bad++;
    }
    return bad == 0 ? 0 : 1;
}
if (args.Length < 2) { Console.Error.WriteLine("usage: <list> <out dir> [max lines] | check <file.pk9> ..."); return 2; }
var outDir = args[1];
Directory.CreateDirectory(outDir);
int max = args.Length > 2 ? int.Parse(args[2]) : int.MaxValue;
var teraBase = (EncounterTera9[])typeof(EncounterTera9).Assembly.GetType("PKHeX.Core.Encounters9")!
    .GetField("TeraBase", BindingFlags.Static | BindingFlags.NonPublic | BindingFlags.Public)!.GetValue(null)!;
int ok = 0, fail = 0, controlsIllegal = 0;

PK9? Make(EncounterTera9 enc, ITrainerInfo tr, uint seed, string tag)
{
    var pk = (PK9)enc.ConvertToPKM(tr, EncounterCriteria.Unrestricted);
    var pi = PersonalTable.SV[enc.Species, enc.Form];
    var param = new GenerateParam9(enc.Species, pi.Gender, enc.FlawlessIVCount, 1, 0, 0, 0, 0, enc.Ability, enc.Shiny);
    if (!Encounter9RNG.GenerateData(pk, param, EncounterCriteria.Unrestricted, seed)) return null;
    pk.TeraTypeOriginal = (MoveType)Tera9RNG.GetTeraType(seed, enc.TeraType, enc.Species, enc.Form);
    pk.RefreshAbility(pk.AbilityNumber >> 1);
    pk.ResetPartyStats();
    pk.RefreshChecksum();
    var path = Path.Combine(outDir, $"{tag}.pk9");
    var buf = new byte[0x148];
    pk.WriteDecryptedDataStored(buf);
    File.WriteAllBytes(path, buf);
    return EntityFormat.GetFromBytes(File.ReadAllBytes(path)) as PK9;
}

string Line(PK9 p) => $"EC {p.EncryptionConstant:x8} PID {p.PID:x8} shiny {p.IsShiny} IVs {p.IV_HP}/{p.IV_ATK}/{p.IV_DEF}/{p.IV_SPA}/{p.IV_SPD}/{p.IV_SPE} " +
                      $"ability #{p.AbilityNumber} nature {p.Nature} gender {p.Gender} scale {p.Scale} Tera {p.TeraTypeOriginal}";

foreach (var raw in File.ReadLines(args[0]).Take(max))
{
    var f = raw.Split(' ', StringSplitOptions.RemoveEmptyEntries);
    if (f.Length < 5) continue;
    uint orig = Convert.ToUInt32(f[0], 16), sub = Convert.ToUInt32(f[1], 16);
    ushort species = SpeciesConverter.GetNational9(ushort.Parse(f[2]));
    byte stars = byte.Parse(f[3]);
    bool violet = f[4] == "violet";
    var tr = new SimpleTrainerInfo(violet ? GameVersion.VL : GameVersion.SL) { OT = "PokeV", Language = (int)LanguageID.English };
    var encs = teraBase.Where(e => e.Species == species && e.Stars == stars && e.Map == TeraRaidMapParent.Paldea &&
                                   (violet ? e.RandRateMinViolet : e.RandRateMinScarlet) >= 0 && e.CanBeEncountered(orig))
                       .ToArray();
    // (CanBeEncountered accepts either game's interval: keep the templates whose interval for THIS game holds the draw)
    encs = encs.Where(e => {
        var r = new Xoroshiro128Plus(orig); r.NextInt(100);
        var tot = violet ? EncounterTera9.GetRateTotalVL(stars, TeraRaidMapParent.Paldea) : EncounterTera9.GetRateTotalSL(stars, TeraRaidMapParent.Paldea);
        var rr = (int)r.NextInt((uint)tot); var min = violet ? e.RandRateMinViolet : e.RandRateMinScarlet;
        return (uint)(rr - min) < e.RandRate; }).ToArray();
    string head = $"{orig:x8} -> {sub:x8} species {species} {stars}* {(violet ? "violet" : "scarlet")}";
    if (encs.Length != 1) { Console.WriteLine($"FAIL {head}: {encs.Length} templates for the den"); fail++; continue; }
    var enc = encs[0];
    var po = Make(enc, tr, orig, $"{orig:x8}-orig");
    var ps = Make(enc, tr, sub, $"{orig:x8}-sub-{sub:x8}");
    if (po is null || ps is null) { Console.WriteLine($"FAIL {head}: generation"); fail++; continue; }
    var lo = new LegalityAnalysis(po);
    var ls = new LegalityAnalysis(ps);
    bool sameEnc = ls.EncounterMatch is EncounterTera9 m && m.Species == enc.Species && m.Stars == enc.Stars &&
                   m.Index == enc.Index && m.RandRateMinViolet == enc.RandRateMinViolet && m.RandRateMinScarlet == enc.RandRateMinScarlet;
    bool good = lo.Valid && ls.Valid && sameEnc && ps.IsShiny && !po.IsShiny && ps.TeraTypeOriginal == po.TeraTypeOriginal &&
                ps.EncryptionConstant == unchecked(sub + 0x229D6A5Bu) && Tera9RNG.GetOriginalSeed(ps) == sub &&
                ps.Species == po.Species && ps.Form == po.Form && ps.MetLevel == po.MetLevel;
    // negative control: the den's own Pokémon with its PID made shiny (what rewriting the PID would give)
    var ctl = (PK9)po.Clone();
    ctl.PID = ShinyUtil.GetShinyPID(ctl.TID16, ctl.SID16, ctl.PID, 1);
    ctl.RefreshChecksum();
    bool ctlIllegal = ctl.IsShiny && !new LegalityAnalysis(ctl).Valid;
    if (ctlIllegal) controlsIllegal++;
    Console.WriteLine($"{(good ? "OK  " : "FAIL")} {head} template \"{enc.Name}\" minVL {enc.RandRateMinViolet} minSL {enc.RandRateMinScarlet}");
    Console.WriteLine($"     den : LEGAL {lo.Valid} {Line(po)}");
    Console.WriteLine($"     sub : LEGAL {ls.Valid} same-encounter {sameEnc} {Line(ps)} seed-from-EC {Tera9RNG.GetOriginalSeed(ps):x8}");
    Console.WriteLine($"     control (den's PID rewritten shiny): shiny {ctl.IsShiny} LEGAL {!ctlIllegal}");
    if (!ls.Valid) foreach (var line in ls.Report(true).Split('\n')) Console.WriteLine("     | " + line.TrimEnd());
    if (good) ok++; else fail++;
}
Console.WriteLine($"total: {ok} ok, {fail} failed; negative controls illegal: {controlsIllegal}");
return fail == 0 ? 0 : 1;
