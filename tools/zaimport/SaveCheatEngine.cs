using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using PKHeX.Core;

public static class SaveCheatEngine
{
    public const int MaxStackCount = 999;

    public sealed record CheatSpec(string Id, int Quantity);

    private sealed record ItemCheatDef(string Id, InventoryType Pouch, int ItemId);

    private static readonly Dictionary<string, ItemCheatDef> ItemCheats = new(StringComparer.OrdinalIgnoreCase)
    {
        ["master_ball"] = new("master_ball", InventoryType.Balls, 1),
        ["rare_candy"] = new("rare_candy", InventoryType.Items, 50),
        ["gold_bottle_cap"] = new("gold_bottle_cap", InventoryType.Items, 796),
        ["ability_capsule"] = new("ability_capsule", InventoryType.Items, 645),
        ["ability_patch"] = new("ability_patch", InventoryType.Items, 1606),
    };

    public static int Run(string[] args)
    {
        string? savePath = null;
        string? gameSlot = null;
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
        if (specs.Count == 0)
        {
            Console.WriteLine("error: no --apply <cheat:qty> specified");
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
        if (qty < 1 || qty > MaxStackCount)
        {
            error = $"quantity for '{id}' must be between 1 and {MaxStackCount}";
            return false;
        }
        if (id != "all_tms" && !ItemCheats.ContainsKey(id))
        {
            error = $"unsupported cheat '{id}'";
            return false;
        }
        spec = new CheatSpec(id, qty);
        return true;
    }

    public readonly record struct ApplyResult(bool Success, string Message);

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

        SAV9SV? sav;
        try
        {
            sav = TryLoadSAV9SV(originalBytes);
        }
        catch (Exception e)
        {
            return new ApplyResult(false, $"failed to parse save file: {e.Message}");
        }

        if (sav is null)
            return new ApplyResult(false, "save file is not a valid Pokémon Scarlet/Violet (SAV9SV) save");

        if (!sav.ChecksumsValid)
            return new ApplyResult(false, "save file checksums are invalid before editing; refusing to modify");

        if (!string.IsNullOrEmpty(expectedGameSlot))
        {
            if (expectedGameSlot == "violet" && sav.Version == GameVersion.SL)
                return new ApplyResult(false, "save belongs to Pokémon Scarlet, but Violet slot was selected");
            if (expectedGameSlot == "scarlet" && sav.Version == GameVersion.VL)
                return new ApplyResult(false, "save belongs to Pokémon Violet, but Scarlet slot was selected");
            if (expectedGameSlot != "violet" && expectedGameSlot != "scarlet")
                return new ApplyResult(false, $"invalid game slot '{expectedGameSlot}'");
        }

        var pouches = sav.Inventory;
        foreach (var spec in specs)
        {
            if (spec.Quantity < 1 || spec.Quantity > MaxStackCount)
                return new ApplyResult(false, $"quantity for '{spec.Id}' must be between 1 and {MaxStackCount}");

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

        foreach (var spec in specs)
        {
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
