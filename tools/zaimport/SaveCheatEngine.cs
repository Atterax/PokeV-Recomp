using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using PKHeX.Core;

public static class SaveCheatEngine
{
    public const int MaxStackCount = 999;

    public sealed record CheatSpec(string Id, int Quantity, bool Remove = false);

    // MaxQuantity: the pouch's own limit where it is lower than 999 (Key Items hold 1; PKHeX ItemStorage9SV.GetMax).
    private sealed record ItemCheatDef(string Id, InventoryType Pouch, int ItemId, int MaxQuantity = MaxStackCount);

    // The Shiny Charm (item 632, Key Items, PKHeX 24.7.27 ItemStorage9SV.Pouch_Event_SV) is a toggle: it can be added
    // any time, but removed only while the Paldea Pokédex is known to be incomplete (a charm the player may have earned
    // from Jacq is never taken away; when the Pokédex can't be read with certainty, nothing is removed). Only the item is
    // touched: no event flag (FSYS_POKEDEX_SYOUJOU_ENABLE 0xF0D246CC / _EVENT 0xF7900D11, Jacq's diploma) is written,
    // and ApplyToBytes refuses any result whose boolean blocks differ from the original's.
    public const string ShinyCharmId = "shiny_charm";
    private const int ShinyCharmItem = 632;

    private static readonly Dictionary<string, ItemCheatDef> ItemCheats = new(StringComparer.OrdinalIgnoreCase)
    {
        ["master_ball"] = new("master_ball", InventoryType.Balls, 1),
        ["rare_candy"] = new("rare_candy", InventoryType.Items, 50),
        ["exp_candy_xs"] = new("exp_candy_xs", InventoryType.Items, 1124),
        ["exp_candy_s"] = new("exp_candy_s", InventoryType.Items, 1125),
        ["exp_candy_m"] = new("exp_candy_m", InventoryType.Items, 1126),
        ["exp_candy_l"] = new("exp_candy_l", InventoryType.Items, 1127),
        ["exp_candy_xl"] = new("exp_candy_xl", InventoryType.Items, 1128),
        ["gold_bottle_cap"] = new("gold_bottle_cap", InventoryType.Items, 796),
        ["ability_capsule"] = new("ability_capsule", InventoryType.Items, 645),
        ["ability_patch"] = new("ability_patch", InventoryType.Items, 1606),
        [ShinyCharmId] = new(ShinyCharmId, InventoryType.KeyItems, ShinyCharmItem, 1),
    };

    // Cheats that can be switched off with --remove (a toggle in the launcher).
    private static readonly HashSet<string> RemovableCheats = new(StringComparer.OrdinalIgnoreCase) { ShinyCharmId };

    public static int Run(string[] args)
    {
        string? savePath = null;
        string? gameSlot = null;
        string? queryId = null;
        var specs = new List<CheatSpec>();

        for (int i = 0; i < args.Length; i++)
        {
            string a = args[i];
            if (a == "--save" && i + 1 < args.Length)
                savePath = args[++i];
            else if (a == "--game" && i + 1 < args.Length)
                gameSlot = args[++i].Trim().ToLowerInvariant();
            else if (a == "--apply" && i + 1 < args.Length)
            {
                string raw = args[++i];
                if (!TryParseSpec(raw, out var spec, out var parseErr))
                {
                    Console.WriteLine($"error: {parseErr}");
                    return 1;
                }
                specs.Add(spec);
            }
            else if (a == "--remove" && i + 1 < args.Length)
            {
                string id = args[++i].Trim().ToLowerInvariant();
                if (!RemovableCheats.Contains(id))
                {
                    Console.WriteLine($"error: cheat '{id}' cannot be removed");
                    return 1;
                }
                specs.Add(new CheatSpec(id, 0, Remove: true));
            }
            else if (a == "--query" && i + 1 < args.Length)
            {
                queryId = args[++i].Trim().ToLowerInvariant();
            }
            else
            {
                Console.WriteLine($"error: unknown argument '{a}'");
                return 1;
            }
        }

        if (string.IsNullOrWhiteSpace(savePath))
        {
            Console.WriteLine("error: missing --save <path>");
            return 1;
        }
        if (queryId is not null)
        {
            // Read-only: the save is parsed from a copy of its bytes and never written.
            if (specs.Count != 0)
            {
                Console.WriteLine("error: --query cannot be combined with --apply/--remove");
                return 1;
            }
            var q = QueryFile(savePath, gameSlot, queryId);
            if (!q.Success)
            {
                Console.WriteLine($"error: {q.Message}");
                return 1;
            }
            Console.WriteLine(q.Message);
            return 0;
        }
        if (specs.Count == 0)
        {
            Console.WriteLine("error: no --apply <cheat:qty> specified");
            return 1;
        }
        if (specs.Select(s => s.Id).Distinct(StringComparer.OrdinalIgnoreCase).Count() != specs.Count)
        {
            Console.WriteLine("error: the same cheat was given more than once");
            return 1;
        }

        var result = ApplyToFile(savePath, gameSlot, specs);
        if (!result.Success)
        {
            Console.WriteLine($"error: {result.Message}");
            return 1;
        }

        Console.WriteLine($"ok: {result.Message}");
        return 0;
    }

    public static bool TryParseSpec(string raw, out CheatSpec spec, out string error)
    {
        spec = new CheatSpec("", 0);
        error = "";
        int colon = raw.IndexOf(':');
        string id = (colon >= 0 ? raw[..colon] : raw).Trim().ToLowerInvariant();
        int qty = 1;
        if (colon >= 0)
        {
            if (!int.TryParse(raw[(colon + 1)..], out qty))
            {
                error = $"invalid quantity in '{raw}'";
                return false;
            }
        }
        if (id != "all_tms" && !ItemCheats.ContainsKey(id))
        {
            error = $"unsupported cheat '{id}'";
            return false;
        }
        int max = ItemCheats.TryGetValue(id, out var d) ? d.MaxQuantity : MaxStackCount;
        if (qty < 1 || qty > max)
        {
            error = $"quantity for '{id}' must be between 1 and {max}";
            return false;
        }
        spec = new CheatSpec(id, qty);
        return true;
    }

    public readonly record struct ApplyResult(bool Success, string Message);

    // The Paldea Pokédex's state. Known is false whenever it can't be read with certainty (then nothing is removed).
    public readonly record struct DexStatus(bool Known, bool Complete, int Caught, int Total);

    public const int PaldeaDexSize = 400;

    // Paldea's Pokédex as the game keeps it: the species with a Paldea number (PersonalInfo9SV.DexPaldea, on any form:
    // as PKHeX's Zukan9.GetDexIndex looks it up; each species counted once, forms never), caught per Zukan9.GetCaught.
    // That reads the block the game uses: since 2.0.1 the old Paldea block (Zukan9.DexPaldea) is dummied out and every
    // Pokédex lives in the Kitakami block, so reading DexPaldea alone would see a stale (or empty) dex on updated saves.
    // Kitakami and Blueberry species are not counted (their DexPaldea is 0). Unknown unless the numbers found are
    // exactly 1..400, each once.
    public static DexStatus GetPaldeaDexStatus(SAV9SV sav)
    {
        try
        {
            var pt = sav.Personal;
            var numbers = new HashSet<ushort>();
            int caught = 0;
            for (ushort species = 1; species <= sav.MaxSpeciesID; species++)
            {
                if (!pt.IsSpeciesInGame(species))
                    continue;
                ushort num = 0;
                var pi = pt.GetFormEntry(species, 0);
                for (byte f = 0; f <= pi.FormCount && num == 0; f++)
                    num = pt.GetFormEntry(species, f).DexPaldea;
                if (num == 0)
                    continue;
                if (!numbers.Add(num))
                    return new DexStatus(false, false, caught, numbers.Count);
                if (sav.Zukan.GetCaught(species))
                    caught++;
            }
            bool exact = numbers.Count == PaldeaDexSize && numbers.Min() == 1 && numbers.Max() == PaldeaDexSize;
            if (!exact)
                return new DexStatus(false, false, caught, numbers.Count);
            return new DexStatus(true, caught == PaldeaDexSize, caught, numbers.Count);
        }
        catch
        {
            return new DexStatus(false, false, 0, 0);
        }
    }

    public static bool HasItem(SAV9SV sav, InventoryType pouchType, int itemId)
    {
        var pouch = sav.Inventory.FirstOrDefault(p => p.Type == pouchType);
        return pouch is not null && pouch.Items.Any(x => x.Index == itemId && x.Count > 0);
    }

    // One line for the launcher: "state: owned=1 pokedex_known=1 pokedex_complete=0 can_remove=1 caught=123/400".
    public static ApplyResult QueryBytes(byte[] bytes, string? expectedGameSlot, string id)
    {
        if (!string.Equals(id, ShinyCharmId, StringComparison.OrdinalIgnoreCase))
            return new ApplyResult(false, $"cheat '{id}' has no state to query");
        var (sav, err) = LoadChecked(bytes, expectedGameSlot);
        if (sav is null)
            return new ApplyResult(false, err);
        bool owned = HasItem(sav, InventoryType.KeyItems, ShinyCharmItem);
        var dex = GetPaldeaDexStatus(sav);
        bool canRemove = owned && dex.Known && !dex.Complete;
        static int B(bool v) => v ? 1 : 0;
        return new ApplyResult(true, $"state: owned={B(owned)} pokedex_known={B(dex.Known)} pokedex_complete={B(dex.Known && dex.Complete)} " +
                                     $"can_remove={B(canRemove)} caught={dex.Caught}/{dex.Total}");
    }

    public static ApplyResult QueryFile(string savePath, string? expectedGameSlot, string id)
    {
        if (!File.Exists(savePath))
            return new ApplyResult(false, $"save file not found: {savePath}");
        byte[] bytes;
        try
        {
            bytes = File.ReadAllBytes(savePath);
        }
        catch (Exception e)
        {
            return new ApplyResult(false, $"failed to read save file: {e.Message}");
        }
        if (bytes.Length == 0)
            return new ApplyResult(false, "save file is empty");
        try
        {
            return QueryBytes(bytes, expectedGameSlot, id);
        }
        catch (Exception e)
        {
            return new ApplyResult(false, $"failed to parse save file: {e.Message}");
        }
    }

    // Boolean blocks (event and system flags) as key -> type: an edit must leave every one as it was.
    private static Dictionary<uint, SCTypeCode> GetBoolBlocks(SAV9SV sav)
    {
        var map = new Dictionary<uint, SCTypeCode>();
        foreach (var b in sav.AllBlocks)
        {
            if (b.Type is SCTypeCode.Bool1 or SCTypeCode.Bool2 or SCTypeCode.Bool3)
                map[b.Key] = b.Type;
        }
        return map;
    }

    public static ApplyResult ApplyToFile(string savePath, string? expectedGameSlot, IReadOnlyList<CheatSpec> specs)
    {
        if (!File.Exists(savePath))
            return new ApplyResult(false, $"save file not found: {savePath}");

        byte[] originalBytes;
        try
        {
            originalBytes = File.ReadAllBytes(savePath);
        }
        catch (Exception e)
        {
            return new ApplyResult(false, $"failed to read save file: {e.Message}");
        }

        if (originalBytes.Length == 0)
            return new ApplyResult(false, "save file is empty");

        var res = ApplyToBytes(originalBytes, expectedGameSlot, specs, out byte[]? updatedBytes);
        if (!res.Success || updatedBytes is null)
            return res;

        string dir = Path.GetDirectoryName(Path.GetFullPath(savePath)) ?? ".";
        string tmpPath = Path.Combine(dir, $".{Path.GetFileName(savePath)}.tmp.{Environment.ProcessId}.{Guid.NewGuid():N}");
        try
        {
            using (var fs = new FileStream(tmpPath, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                fs.Write(updatedBytes, 0, updatedBytes.Length);
                fs.Flush(flushToDisk: true);
            }
            File.Move(tmpPath, savePath, overwrite: true);
        }
        catch (Exception e)
        {
            return new ApplyResult(false, $"failed to write save atomically: {e.Message}");
        }
        finally
        {
            try
            {
                if (File.Exists(tmpPath))
                    File.Delete(tmpPath);
            }
            catch
            {
                // Ignore cleanup failure on temp file
            }
        }

        return res;
    }

    private static SAV9SV? TryLoadSAV9SV(byte[] bytes)
    {
        // Note: PKHeX's SAV9SV(byte[]) / SaveUtil.GetVariantSAV(byte[]) may decrypt the buffer in-place via SwishCrypto.Decrypt,
        // so always validate on a clone to keep the caller's buffer untouched.
        byte[] copy = (byte[])bytes.Clone();
        var rawSav = SaveUtil.GetVariantSAV(copy);
        if (rawSav is SAV9SV sv)
            return sv;
        if (rawSav is not null)
            return null; // Valid save of a different Pokémon generation/title

        if (!SwishCrypto.GetIsHashValid(copy))
            return null;

        try
        {
            var candidate = new SAV9SV(copy);
            return candidate.ChecksumsValid ? candidate : null;
        }
        catch
        {
            return null;
        }
    }

    public static ApplyResult ApplyToBytes(byte[] originalBytes, string? expectedGameSlot, IReadOnlyList<CheatSpec> specs, out byte[]? updatedBytes)
    {
        updatedBytes = null;

        var (sav, loadErr) = LoadChecked(originalBytes, expectedGameSlot);
        if (sav is null)
            return new ApplyResult(false, loadErr);

        var boolsBefore = GetBoolBlocks(sav);
        var pouches = sav.Inventory;
        foreach (var spec in specs)
        {
            if (spec.Remove)
            {
                if (!RemovableCheats.Contains(spec.Id) || !ItemCheats.TryGetValue(spec.Id, out var rdef))
                    return new ApplyResult(false, $"cheat '{spec.Id}' cannot be removed");
                var dex = GetPaldeaDexStatus(sav);
                if (!dex.Known)
                    return new ApplyResult(false, "the Paldea Pokédex could not be read with certainty; refusing to remove the Shiny Charm");
                if (dex.Complete)
                    return new ApplyResult(false, "the Paldea Pokédex is complete; the Shiny Charm stays (refusing to remove it)");
                var rpouch = pouches.FirstOrDefault(p => p.Type == rdef.Pouch);
                if (rpouch is null)
                    return new ApplyResult(false, $"inventory pouch '{rdef.Pouch}' not found in save");
                RemoveItem(rpouch, rdef.ItemId); // (absent: nothing to do)
                continue;
            }

            int specMax = ItemCheats.TryGetValue(spec.Id, out var mdef) ? mdef.MaxQuantity : MaxStackCount;
            if (spec.Quantity < 1 || spec.Quantity > specMax)
                return new ApplyResult(false, $"quantity for '{spec.Id}' must be between 1 and {specMax}");

            if (spec.Id == "all_tms")
            {
                var tmPouch = pouches.FirstOrDefault(p => p.Type == InventoryType.TMHMs);
                if (tmPouch is null)
                    return new ApplyResult(false, "TM pouch not found in save");

                if (!SetAllLegalItems(tmPouch, spec.Quantity))
                    return new ApplyResult(false, "failed to unlock all TMs in TM pouch");
            }
            else if (ItemCheats.TryGetValue(spec.Id, out var def))
            {
                var pouch = pouches.FirstOrDefault(p => p.Type == def.Pouch);
                if (pouch is null)
                    return new ApplyResult(false, $"inventory pouch '{def.Pouch}' not found in save");

                if (!SetItemCount(pouch, def.ItemId, spec.Quantity))
                    return new ApplyResult(false, $"no free slot in pouch '{def.Pouch}' for item {def.ItemId}");
            }
            else
            {
                return new ApplyResult(false, $"unsupported cheat '{spec.Id}'");
            }
        }

        // Persist modified pouches back into SCBlocks and export with recalculated checksums/footer.
        sav.Inventory = pouches;
        byte[] candidate = sav.Write();

        // Post-write verification on an independent reload before touching disk.
        SAV9SV? verified;
        try
        {
            verified = TryLoadSAV9SV(candidate);
        }
        catch (Exception e)
        {
            return new ApplyResult(false, $"post-write save verification failed: {e.Message}");
        }

        if (verified is null || !verified.ChecksumsValid)
            return new ApplyResult(false, "post-write save checksum verification failed");

        var boolsAfter = GetBoolBlocks(verified);
        if (boolsAfter.Count != boolsBefore.Count || boolsBefore.Any(kv => !boolsAfter.TryGetValue(kv.Key, out var t) || t != kv.Value))
            return new ApplyResult(false, "post-write verification failed: an event flag changed");

        foreach (var spec in specs)
        {
            if (spec.Remove)
            {
                var rd = ItemCheats[spec.Id];
                if (HasItem(verified, rd.Pouch, rd.ItemId))
                    return new ApplyResult(false, $"post-write verification failed: '{spec.Id}' still present");
                continue;
            }
            if (spec.Id == "all_tms")
            {
                var tmPouch = verified.Inventory.FirstOrDefault(p => p.Type == InventoryType.TMHMs);
                if (tmPouch is null)
                    return new ApplyResult(false, "post-write TM pouch missing");

                foreach (ushort tmId in tmPouch.GetAllItems())
                {
                    var found = tmPouch.Items.FirstOrDefault(x => x.Index == tmId);
                    if (found is null || found.Count < spec.Quantity)
                        return new ApplyResult(false, $"post-write TM verification failed for item {tmId}");
                }
            }
            else
            {
                var def = ItemCheats[spec.Id];
                var pouch = verified.Inventory.FirstOrDefault(p => p.Type == def.Pouch);
                var found = pouch?.Items.FirstOrDefault(x => x.Index == def.ItemId);
                if (found is null || found.Count != spec.Quantity)
                    return new ApplyResult(false, $"post-write verification failed for '{spec.Id}'");
            }
        }

        updatedBytes = candidate;
        return new ApplyResult(true, $"applied {specs.Count} cheat(s) and verified save integrity");
    }

    private static (SAV9SV? Sav, string Error) LoadChecked(byte[] bytes, string? expectedGameSlot)
    {
        SAV9SV? sav;
        try
        {
            sav = TryLoadSAV9SV(bytes);
        }
        catch (Exception e)
        {
            return (null, $"failed to parse save file: {e.Message}");
        }

        if (sav is null)
            return (null, "save file is not a valid Pokémon Scarlet/Violet (SAV9SV) save");

        if (!sav.ChecksumsValid)
            return (null, "save file checksums are invalid before editing; refusing to modify");

        if (!string.IsNullOrEmpty(expectedGameSlot))
        {
            if (expectedGameSlot == "violet" && sav.Version == GameVersion.SL)
                return (null, "save belongs to Pokémon Scarlet, but Violet slot was selected");
            if (expectedGameSlot == "scarlet" && sav.Version == GameVersion.VL)
                return (null, "save belongs to Pokémon Violet, but Scarlet slot was selected");
            if (expectedGameSlot != "violet" && expectedGameSlot != "scarlet")
                return (null, $"invalid game slot '{expectedGameSlot}'");
        }
        return (sav, "");
    }

    // Drops every entry of the item from the pouch list; InventoryPouch9.SetPouch then clears its record (PouchNone).
    private static void RemoveItem(InventoryPouch pouch, int itemId)
    {
        foreach (var it in pouch.Items)
        {
            if (it.Index == itemId)
            {
                it.Index = 0;
                it.Count = 0;
            }
        }
    }

    private static bool SetItemCount(InventoryPouch pouch, int itemId, int quantity)
    {
        var items = pouch.Items;
        for (int i = 0; i < items.Length; i++)
        {
            if (items[i].Index == itemId)
            {
                items[i].Count = quantity;
                return true;
            }
        }
        for (int i = 0; i < items.Length; i++)
        {
            if (items[i].Index == 0 || items[i].Count == 0)
            {
                items[i].Index = itemId;
                items[i].Count = quantity;
                return true;
            }
        }
        return false;
    }

    private static bool SetAllLegalItems(InventoryPouch pouch, int minQuantity)
    {
        var legal = pouch.GetAllItems();
        if (legal.Length == 0)
            return false;

        var items = pouch.Items;
        foreach (ushort itemId in legal)
        {
            int idx = -1;
            int emptyIdx = -1;
            for (int i = 0; i < items.Length; i++)
            {
                if (items[i].Index == itemId)
                {
                    idx = i;
                    break;
                }
                if (emptyIdx < 0 && (items[i].Index == 0 || items[i].Count == 0))
                    emptyIdx = i;
            }
            if (idx >= 0)
            {
                if (items[idx].Count < minQuantity)
                    items[idx].Count = minQuantity;
            }
            else if (emptyIdx >= 0)
            {
                items[emptyIdx].Index = itemId;
                items[emptyIdx].Count = minQuantity;
            }
            else
            {
                return false;
            }
        }
        return true;
    }
}
