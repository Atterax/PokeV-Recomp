using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Text;

public readonly record struct GameDef(ulong Id, string Name);

public readonly record struct NcaEntry(ulong TitleId, bool IsProgram, bool IsPatch, bool IsPublicData);

public sealed record ClassifyResult(
    ulong BaseTitleId,
    string? GameName,
    int BaseIndex,
    int UpdateIndex,
    IReadOnlyList<int> DlcIndices,
    string? Error);

public static class ZaImportLogic
{
    // The games set up from their packages (update: +0x800, DLC: +0x1000 + n); the first one found among them is taken
    public static readonly GameDef[] SupportedGames =
    {
        new(0x01008F6008C5E000, "Pokémon Violet"),
        new(0x0100A3D008C5C000, "Pokémon Scarlet"),
        new(0x0100F43008C44000, "Pokémon Legends Z-A"),
        new(0x01001F5010DFA000, "Pokémon Legends Arceus"),
    };

    public static ClassifyResult Classify(IReadOnlyList<NcaEntry> entries, bool aocOnly)
    {
        if (entries.Count == 0)
            return new ClassifyResult(0, null, -1, -1, Array.Empty<int>(), "no game packages found");

        ulong zaBase = SupportedGames.Select(g => g.Id).FirstOrDefault(id => entries.Any(e => e.TitleId == id));
        if (zaBase == 0 && aocOnly)
        {
            zaBase = SupportedGames
                .Select(g => g.Id)
                .FirstOrDefault(id => entries.Any(e => e.IsPublicData && (e.TitleId & ~0x1FFFUL) == id));
        }

        if (zaBase == 0)
        {
            string names = string.Join(" or ", SupportedGames.Select(g => g.Name));
            string err = aocOnly
                ? $"no DLC packages for {names} found in these files"
                : $"the base game of {names} isn't among these files";
            return new ClassifyResult(0, null, -1, -1, Array.Empty<int>(), err);
        }

        string gameName = SupportedGames.First(g => g.Id == zaBase).Name;
        int baseIdx = -1, updIdx = -1;
        var dlcByTitle = new Dictionary<ulong, int>();
        var dlcOrder = new List<ulong>();

        for (int i = 0; i < entries.Count; i++)
        {
            var e = entries[i];
            if ((e.TitleId & ~0x1FFFUL) != zaBase) continue;
            if (e.IsProgram)
            {
                if (e.IsPatch) updIdx = i;
                else if (e.TitleId == zaBase) baseIdx = i;
            }
            else if (e.IsPublicData)
            {
                if (!dlcByTitle.ContainsKey(e.TitleId)) dlcOrder.Add(e.TitleId);
                dlcByTitle[e.TitleId] = i;
            }
        }

        if (!aocOnly && baseIdx < 0)
        {
            string names = string.Join(" or ", SupportedGames.Select(g => g.Name));
            return new ClassifyResult(zaBase, gameName, -1, updIdx, Array.Empty<int>(),
                $"the base game of {names} isn't among these files");
        }

        var dlcIndices = dlcOrder.Select(tid => dlcByTitle[tid]).ToList();
        if (aocOnly && dlcIndices.Count == 0)
        {
            return new ClassifyResult(zaBase, gameName, baseIdx, updIdx, Array.Empty<int>(),
                $"no {gameName} DLC packages found in these files");
        }

        return new ClassifyResult(zaBase, gameName, baseIdx, updIdx, dlcIndices, null);
    }

    public static string ResolveAocOutputPath(string outDir, ulong titleId)
    {
        string aocRoot = Path.GetFullPath(Path.Combine(outDir, "aoc"));
        string target = Path.GetFullPath(Path.Combine(aocRoot, $"{titleId:x16}.bin"));
        string prefix = aocRoot.EndsWith(Path.DirectorySeparatorChar)
            ? aocRoot
            : aocRoot + Path.DirectorySeparatorChar;
        if (!target.StartsWith(prefix, StringComparison.Ordinal))
            throw new InvalidOperationException($"Refusing to write AOC outside {aocRoot}");
        return target;
    }

    // ---- File names that come from a package (a .nup's names are labels, never paths: NUP spec 6.1.5) ----

    static readonly HashSet<string> ReservedDeviceNames = new(StringComparer.OrdinalIgnoreCase)
    {
        "CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
    };

    // null when name is safe as ONE file name on Windows, Linux and macOS, else why not. Pure string logic (no
    // System.IO.Path: its answers depend on the platform, and a Windows-style name must be refused on Linux too).
    // Allowed: letters, digits, '.', '_', '-' (what exefs names are: main, main.npdm, rtld, sdk, subsdk0...), 1-100
    // characters, no leading or trailing dot, not a Windows device name (CON, NUL.txt, COM1...).
    public static string? WhyUnsafeFileName(string name)
    {
        if (name.Length == 0) return "it is empty";
        if (name.Length > 100) return "it is too long";
        foreach (char c in name)
            if (!(c is >= 'a' and <= 'z' or >= 'A' and <= 'Z' or >= '0' and <= '9' or '.' or '_' or '-'))
                return $"it has the character U+{(int)c:X4}";
        if (name[0] == '.') return "it starts with a dot";
        if (name[^1] == '.') return "it ends with a dot";
        if (ReservedDeviceNames.Contains(name.Split('.')[0])) return "it is a reserved Windows device name";
        return null;
    }

    // A package-supplied string for a message: printable ASCII in quotes, the rest as \uXXXX, cut at 64 characters
    // (the launcher reads this program's output line by line: a name must not be able to add lines to it)
    public static string Printable(string s)
    {
        var sb = new StringBuilder("\"");
        foreach (char c in s.Length > 64 ? s[..64] : s)
            sb.Append(c is >= ' ' and < '\u007f' && c != '"' && c != '\\' ? c.ToString() : $"\\u{(int)c:x4}");
        return sb.Append(s.Length > 64 ? "...\"" : "\"").ToString();
    }

    // A romfs path (a/b/c) only names a file inside the image, but LibHac folds "a/../b" into "/b" (one file
    // silently shadowing another) and throws on "." and "..": refuse empty, "." and ".." components.
    public static string? WhyUnsafeRomfsPath(string path)
    {
        if (path.Length == 0) return "it is empty";
        foreach (var part in path.Split('/'))
        {
            if (part.Length == 0) return "it has an empty component";
            if (part is "." or "..") return "it has a . or .. component";
        }
        return null;
    }

    // Every exefs file name about to be written, checked together before any file is: each one safe (above), none
    // taking another's place on a case-insensitive file system (NTFS, APFS), none ending in ".part" (what the
    // files are written through). Throws InvalidDataException; the message is safe to print.
    public static void ValidateExefsNames(IEnumerable<string> names)
    {
        var seen = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (var name in names)
        {
            var why = WhyUnsafeFileName(name);
            if (why == null && name.EndsWith(".part", StringComparison.OrdinalIgnoreCase))
                why = "it ends in .part, which the import uses for its temporary files";
            if (why != null) throw new InvalidDataException($"the .nup has an unsafe exefs file name {Printable(name)}: {why}");
            if (seen.TryGetValue(name, out var other))
                throw new InvalidDataException($"the .nup has two exefs files that are one file on Windows and macOS: " +
                                               $"{Printable(other)} and {Printable(name)}");
            seen[name] = name;
        }
    }

    // <outDir>/exefs/<name> for a package-supplied name: checked as a name, then the full path must come out as
    // exactly that folder plus that name (the same containment check as ResolveAocOutputPath, on top of the name check)
    public static string ResolveExefsOutputPath(string outDir, string name)
    {
        var why = WhyUnsafeFileName(name);
        if (why != null) throw new InvalidDataException($"the .nup has an unsafe exefs file name {Printable(name)}: {why}");
        string root = Path.GetFullPath(Path.Combine(outDir, "exefs"))
                          .TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar);
        string target = Path.GetFullPath(Path.Combine(root, name));
        var cmp = OperatingSystem.IsWindows() || OperatingSystem.IsMacOS() ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;
        if (!string.Equals(Path.GetDirectoryName(target), root, cmp) || !string.Equals(Path.GetFileName(target), name, cmp))
            throw new InvalidOperationException($"Refusing to write exefs file {Printable(name)} outside {root}");
        return target;
    }
}
