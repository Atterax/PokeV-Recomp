// Checks for the .nup reader (tools/zaimport/NupPackage.cs) and the package-name handling (ZaImportLogic.cs).
// Run by tools/test_zaimport_nup.py:  nup_tests unit   (all the checks, exit 1 on a failure)
//                                     nup_tests fixtures <dir>   (the packages its end-to-end checks import)
// Plain checks that throw (never Debug.Assert: that is compiled out of a Release build).
using System.Diagnostics;
using System.Security.Cryptography;
using LibHac;
using LibHac.Fs;
using LibHac.Fs.Fsa;
using LibHac.Tools.FsSystem.RomFs;
using Path = System.IO.Path;

if (args.Length >= 2 && args[0] == "fixtures") { E2eFixtures.Write(args[1]); return 0; }
return Tests.RunAll();

static class T
{
    public static void True(bool c, string what) { if (!c) throw new Exception("not true: " + what); }
    public static void Eq(byte[] a, byte[] b, string what) { if (!a.AsSpan().SequenceEqual(b)) throw new Exception($"{what}: bytes differ ({a.Length} vs {b.Length} long)"); }
    // the code throws InvalidDataException (or InvalidOperationException) and its message holds every one of parts
    public static void Fails(Action a, params string[] parts)
    {
        try { a(); }
        catch (Exception e) when (e is InvalidDataException or InvalidOperationException)
        {
            foreach (var p in parts)
                if (!e.Message.Contains(p, StringComparison.Ordinal)) throw new Exception($"error is \"{e.Message}\", should hold \"{p}\"");
            return;
        }
        throw new Exception("did not fail");
    }
}

static class Tests
{
    const ulong Violet = 0x01008F6008C5E000;
    static string _tmp = "";
    static int _fail, _ok;
    static (byte[], byte[])? _big;

    static void Check(string name, Action a)
    {
        try { a(); _ok++; Console.WriteLine($"ok   {name}"); }
        catch (Exception e) { _fail++; Console.WriteLine($"FAIL {name}: {e.GetType().Name}: {e.Message}"); }
    }
    static void Skip(string name, string why) => Console.WriteLine($"skip {name}: {why}");

    // a package written to a file, opened (the first package record's trees found by path)
    sealed class Pkg : IDisposable
    {
        public readonly NupPackage P; public readonly string File;
        public Pkg(byte[] nup, Action<byte[]>? tamper = null)
        {
            tamper?.Invoke(nup);
            File = Path.Combine(_tmp, Guid.NewGuid().ToString("N") + ".nup");
            System.IO.File.WriteAllBytes(File, nup);
            P = new NupPackage(File);
        }
        public uint Romfs(string path) => P.Walk(P.Packages[0].RomfsDir).First(e => e.path == path).file;
        public uint Exefs(string path) => P.Walk(P.Packages[0].ExefsDir).First(e => e.path == path).file;
        public byte[] ReadRomfs(string path) => P.ReadAll(Romfs(path), "romfs/" + path);
        public IFile Open(string path) => P.OpenFile(Romfs(path), "romfs/" + path);
        public void Dispose() => P.Dispose();
    }

    static byte[] OneRomfs(FileSpec f) => NupFixture.Build(Violet, 0, 0, Array.Empty<FileSpec>(), new[] { f });
    static Pkg OneRomfsPkg(FileSpec f) => new(OneRomfs(f));
    static byte[] Slice(IFile f, long off, int n) { var b = new byte[n]; f.Read(out long r, off, b).ThrowIfFailure(); return b[..(int)r]; }

    public static int RunAll()
    {
        _tmp = Path.Combine(Path.GetTempPath(), "nup_tests_" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(_tmp);
        try
        {
            Names(); F2Valid(); F2Corrupt(); F2Size(); F2Restart(); F2Dispose(); F3(); Streaming();
        }
        finally { try { Directory.Delete(_tmp, true); } catch (IOException) { } catch (UnauthorizedAccessException) { } }
        Console.WriteLine($"{_ok} checks passed, {_fail} failed");
        return _fail == 0 ? 0 : 1;
    }

    // ---------------- F1: names ----------------
    static void Names()
    {
        var vec = new (string name, bool ok)[] {
          ("main", true), ("main.npdm", true), ("rtld", true), ("sdk", true), ("subsdk0", true), ("subsdk9", true), ("a-b_c.1", true),
          ("", false), (".", false), ("..", false), ("...", false), (".hidden", false), ("trail.", false), ("a b", false), ("a\\b", false),
          ("..\\evil.bin", false), ("..\\..\\evil2.bin", false), ("C:\\x.bin", false), ("C:x.bin", false), ("\\\\srv\\share\\x.bin", false),
          ("\\\\?\\C:\\x", false), ("/abs.bin", false), ("a/b.bin", false), ("../x", false), ("main:ads", false), ("main::$DATA", false),
          ("CON", false), ("con", false), ("Nul.txt", false), ("COM1.bin", false), ("LPT9", false), ("aux.", false), ("x\ny", false), ("x\0y", false),
          ("na\u00efve", false), ("\uFF23\uFF2F\uFF2E", false), ("\u202eexe", false), (new string('a', 101), false), (new string('a', 100), true) };
        Check($"F1 WhyUnsafeFileName: {vec.Length} vectors", () =>
        {
            T.True(vec.Length == 39, "39 vectors");
            var bad = vec.Where(v => (ZaImportLogic.WhyUnsafeFileName(v.name) == null) != v.ok).Select(v => ZaImportLogic.Printable(v.name)).ToList();
            T.True(bad.Count == 0, "wrong answer for " + string.Join(", ", bad));
        });
        Check("F1 every refusal says why", () =>
        {
            foreach (var (n, ok) in vec) if (!ok) T.True(!string.IsNullOrEmpty(ZaImportLogic.WhyUnsafeFileName(n)), ZaImportLogic.Printable(n));
        });
        Check("F1 Printable: one line, ASCII, short", () =>
        {
            var p = ZaImportLogic.Printable("a\nerror: x\r\"\\\u202e\0" + new string('z', 100));
            T.True(p.All(c => c >= ' ' && c < '\u007f'), "ASCII only: " + p);
            T.True(!p.Contains('\n') && !p.Contains('\r'), "no line breaks");
            T.True(p.Length < 150, "cut short");
            T.True(ZaImportLogic.Printable("main") == "\"main\"", "plain names stay readable");
        });
        Check("F1 ValidateExefsNames: real names pass, hostile ones fail", () =>
        {
            ZaImportLogic.ValidateExefsNames(new[] { "main", "main.npdm", "rtld", "sdk", "subsdk0", "subsdk1" });
            ZaImportLogic.ValidateExefsNames(Array.Empty<string>());
            T.Fails(() => ZaImportLogic.ValidateExefsNames(new[] { "main", "..\\evil.bin" }), "unsafe exefs file name", "\\u005c");
            T.Fails(() => ZaImportLogic.ValidateExefsNames(new[] { "main", "x.part" }), ".part");
        });
        Check("F1 ValidateExefsNames: names equal but for case are refused", () =>
            T.Fails(() => ZaImportLogic.ValidateExefsNames(new[] { "main", "rtld", "MAIN" }), "\"main\"", "\"MAIN\""));
        Check("F1 ResolveExefsOutputPath: <out>/exefs/<name>, nothing else", () =>
        {
            foreach (var outDir in new[] { Path.Combine(_tmp, "out"), Path.Combine(_tmp, "out") + Path.DirectorySeparatorChar, "rel_out" })
                foreach (var n in new[] { "main", "main.npdm", "subsdk0" })
                {
                    var r = ZaImportLogic.ResolveExefsOutputPath(outDir, n);
                    T.True(Path.IsPathRooted(r), "full path");
                    T.True(Path.GetFileName(r) == n, "the name");
                    T.True(Path.GetFileName(Path.GetDirectoryName(r)) == "exefs", "in exefs/");
                    T.True(Path.GetDirectoryName(Path.GetDirectoryName(r)) == Path.GetFullPath(outDir).TrimEnd(Path.DirectorySeparatorChar), "under out/");
                }
        });
        Check("F1 ResolveExefsOutputPath: no hostile name resolves", () =>
        {
            foreach (var (n, ok) in vec)
                if (!ok) T.Fails(() => ZaImportLogic.ResolveExefsOutputPath(Path.Combine(_tmp, "out"), n), "exefs file name");
        });
        Check("F1 WhyUnsafeRomfsPath", () =>
        {
            foreach (var good in new[] { "data/a.bin", "a", "arc/x y/z.trpfs", "a\\b" }) T.True(ZaImportLogic.WhyUnsafeRomfsPath(good) == null, good);
            foreach (var bad in new[] { "", "a//b", "/a", "a/", "a/../b", "..", ".", "a/./b" }) T.True(ZaImportLogic.WhyUnsafeRomfsPath(bad) != null, bad);
        });
        if (OperatingSystem.IsWindows())
            Check("F1 Windows: why Path.Combine/GetFileName alone cannot be trusted", () =>
            {
                string root = Path.Combine(_tmp, "out", "exefs");
                foreach (var n in new[] { "\\evil", "/evil", "C:\\evil", "C:evil", "\\\\srv\\share\\evil" })
                    T.True(Path.IsPathRooted(n), n + " is rooted (Path.Combine drops the folder)");
                T.True(Path.GetFileName("main:ads") == "main:ads", "an NTFS stream name passes a GetFileName check");
                foreach (var n in new[] { "main:ads", "..\\x", "C:x", "NUL" })
                    T.Fails(() => ZaImportLogic.ResolveExefsOutputPath(_tmp, n), "exefs file name");
                T.True(!File.Exists(Path.Combine(root, "main")), "nothing written");
            });
        else Skip("F1 Windows path semantics", "Windows only");
    }

    // ---------------- F2: reading, verification ----------------
    static void F2Valid()
    {
        var text = NupFixture.Text("VALID", 5000);
        foreach (var codec in new[] { 0, 1 })
            Check($"F2 valid {(codec == 0 ? "raw" : "zstd")} file reads back and verifies", () =>
            {
                using var p = OneRomfsPkg(new FileSpec("data/a.bin", text, codec));
                T.Eq(p.ReadRomfs("data/a.bin"), text, "content");
            });
        Check("F2 valid empty file", () =>
        {
            using var p = OneRomfsPkg(new FileSpec("data/empty.bin", Array.Empty<byte>()));
            T.True(p.ReadRomfs("data/empty.bin").Length == 0, "empty");
            using var f = p.Open("data/empty.bin"); f.GetSize(out long s).ThrowIfFailure(); T.True(s == 0, "size 0");
        });
        Check("F2 valid files through RomFsBuilder (the image the import writes)", () =>
        {
            var a = NupFixture.Text("IMG-A", 70000); var b = NupFixture.Noise(30000, 5);
            using var p = new Pkg(NupFixture.Build(Violet, 0, 0, Array.Empty<FileSpec>(), new[] {
                new FileSpec("d/a.bin", a, 1), new FileSpec("d/b.bin", b, 0), new FileSpec("d/c.bin", b, 1), new FileSpec("e.bin", Array.Empty<byte>()) }));
            var rb = new RomFsBuilder();
            foreach (var n in new[] { "d/a.bin", "d/b.bin", "d/c.bin", "e.bin" }) rb.AddFile("/" + n, p.Open(n));
            var img = rb.Build(); img.GetSize(out long size).ThrowIfFailure();
            var all = new byte[size]; img.Read(0, all).ThrowIfFailure();
            T.True(all.AsSpan().IndexOf(a) >= 0 && all.AsSpan().IndexOf(b) >= 0, "the files are in the image");
        });
    }

    static void F2Corrupt()
    {
        var text = NupFixture.Text("CORRUPT", 4000); var noise = NupFixture.Noise(4000, 3);
        Check("F2 raw file corrupted, table of contents unchanged: refused, file named", () =>
        {
            var nup = OneRomfs(new FileSpec("data/a.bin", text));
            nup[^100] ^= 1;
            using var p = new Pkg(nup);
            T.Fails(() => p.ReadRomfs("data/a.bin"), "SHA-256 mismatch", "romfs/data/a.bin", ".nup");
        });
        Check("F2 zstd file corrupted (a raw block: zstd itself cannot see it): refused", () =>
        {
            var nup = OneRomfs(new FileSpec("data/a.bin", noise, 1));
            nup[nup.Length / 2 + 300] ^= 0x10;  // inside the (single, raw) block
            using var p = new Pkg(nup);
            T.Fails(() => p.ReadRomfs("data/a.bin"), "SHA-256 mismatch", "romfs/data/a.bin");
        });
        Check("F2 corrupted file refused through RomFsBuilder too", () =>
        {
            var nup = OneRomfs(new FileSpec("data/a.bin", text)); nup[^10] ^= 0x80;
            using var p = new Pkg(nup);
            var rb = new RomFsBuilder(); rb.AddFile("/data/a.bin", p.Open("data/a.bin"));
            var img = rb.Build(); img.GetSize(out long size).ThrowIfFailure();
            T.Fails(() => img.Read(0, new byte[size]).ThrowIfFailure(), "SHA-256 mismatch");
        });
        foreach (var codec in new[] { 0, 1 })
            Check($"F2 wrong SHA-256 in the record ({(codec == 0 ? "raw" : "zstd")}): refused", () =>
            {
                using var p = OneRomfsPkg(new FileSpec("data/a.bin", text, codec) { Hash = new byte[32] });
                T.Fails(() => p.ReadRomfs("data/a.bin"), "SHA-256 mismatch");
            });
        Check("F2 truncated zstd data: refused, file named", () =>
        {
            var z = NupFixture.Zstd(noise);
            using var p = OneRomfsPkg(new FileSpec("data/a.bin", noise, 1) { Stored = z[..(z.Length / 2)] });
            T.Fails(() => p.ReadRomfs("data/a.bin"), "romfs/data/a.bin", "damaged");
        });
        Check("F2 garbage where a zstd frame should be: refused", () =>
        {
            using var p = OneRomfsPkg(new FileSpec("data/a.bin", text, 1) { Stored = NupFixture.Noise(500, 9) });
            T.Fails(() => p.ReadRomfs("data/a.bin"), "romfs/data/a.bin", "damaged");
        });
        Check("F2 data after the zstd frame: refused", () =>
        {
            var z = NupFixture.Zstd(text).Concat(new byte[32]).ToArray();
            using var p = OneRomfsPkg(new FileSpec("data/a.bin", text, 1) { Stored = z });
            T.Fails(() => p.ReadRomfs("data/a.bin"), "romfs/data/a.bin");
        });
        Check("F2 two zstd frames in one extent: refused (one frame per file, spec 4.1)", () =>
        {
            var z = NupFixture.Zstd(text).Concat(NupFixture.Zstd(text)).ToArray();
            using var p = OneRomfsPkg(new FileSpec("data/a.bin", text, 1) { Stored = z });
            T.Fails(() => p.ReadRomfs("data/a.bin"), "romfs/data/a.bin");
        });
    }

    static void F2Size()
    {
        var text = NupFixture.Text("SIZE", 4000);
        Check("F2 zstd: declared size larger than the data: refused", () =>
        {
            using var p = OneRomfsPkg(new FileSpec("data/a.bin", text, 1) { DeclSize = (ulong)text.Length + 100 });
            T.Fails(() => p.ReadRomfs("data/a.bin"), "romfs/data/a.bin", "ends after");
        });
        Check("F2 zstd: declared size smaller than the data: refused (never silently cut)", () =>
        {
            using var p = OneRomfsPkg(new FileSpec("data/a.bin", text, 1) { DeclSize = (ulong)text.Length - 100 });
            T.Fails(() => p.ReadRomfs("data/a.bin"), "romfs/data/a.bin", "longer than");
        });
        foreach (var d in new[] { 100L, -100L })
            Check($"F2 raw: size {d:+0;-0} off the extent's: refused", () =>
            {
                using var p = OneRomfsPkg(new FileSpec("data/a.bin", text) { DeclSize = (ulong)(text.Length + d) });
                T.Fails(() => p.ReadRomfs("data/a.bin"), "damaged .nup (file record)");
            });
        Check("F2 raw: size and extent both say less than what is there: SHA-256 refuses", () =>
        {
            using var p = OneRomfsPkg(new FileSpec("data/a.bin", text) { DeclSize = 3000, DeclStored = 3000 });
            T.Fails(() => p.ReadRomfs("data/a.bin"), "SHA-256 mismatch");
        });
        Check("F2 empty file with a wrong SHA-256 / with data / compressed: refused at open", () =>
        {
            using (var p = OneRomfsPkg(new FileSpec("e.bin", Array.Empty<byte>()) { Hash = new byte[32] }))
                T.Fails(() => p.Open("e.bin"), "damaged", "romfs/e.bin");
            using (var p = OneRomfsPkg(new FileSpec("e.bin", Array.Empty<byte>(), 1)))
                T.Fails(() => p.Open("e.bin"), "damaged .nup (file record)");
            using (var p = OneRomfsPkg(new FileSpec("e.bin", Array.Empty<byte>()) { Stored = new byte[16] }))
                T.Fails(() => p.Open("e.bin"), "damaged .nup (file record)");
        });
        foreach (var codec in new[] { 2, 3, 255 })
            Check($"F2 unsupported codec {codec}: refused", () =>
            {
                using var p = OneRomfsPkg(new FileSpec("data/a.bin", text, codec));
                T.Fails(() => p.Open("data/a.bin"), "unsupported compression", "romfs/data/a.bin");
            });
    }

    static void F2Restart()
    {
        var text = NupFixture.Text("RESTART", 300_000);
        foreach (var codec in new[] { 0, 1 })
        {
            string k = codec == 0 ? "raw" : "zstd";
            Check($"F2 {k}: a partial read, then the whole file from 0 (the hash starts over)", () =>
            {
                using var p = OneRomfsPkg(new FileSpec("a.bin", text, codec));
                using var f = p.Open("a.bin");
                T.Eq(Slice(f, 0, 100), text[..100], "first 100");
                T.Eq(Slice(f, 100_000, 50), text[100_000..100_050], "skipping ahead");
                T.Eq(Slice(f, 0, 300_000), text, "all of it, again");   // restart: would fail the SHA-256 if the old state stayed
                T.Eq(Slice(f, 0, 300_000), text, "and again, after the end");
            });
            Check($"F2 {k}: reads starting past 0, in odd sizes", () =>
            {
                using var p = OneRomfsPkg(new FileSpec("a.bin", text, codec));
                using var f = p.Open("a.bin");
                var got = new List<byte>(); long off = 123_456; var rest = text[(int)off..];
                got.AddRange(Slice(f, off, 1)); off += 1;
                while (off < text.Length) { var s = Slice(f, off, 7001); got.AddRange(s); off += s.Length; }
                T.Eq(got.ToArray(), rest, "tail");   // (a file read from the middle to its end is still checked in full)
            });
            Check($"F2 {k}: seven bytes at a time to the end, then again", () =>
            {
                var small = text[..2000];
                using var p = OneRomfsPkg(new FileSpec("a.bin", small, codec));
                using var f = p.Open("a.bin");
                for (int pass = 0; pass < 2; pass++)
                {
                    var got = new List<byte>();
                    for (long off = 0; off < small.Length;) { var s = Slice(f, off, 7); got.AddRange(s); off += s.Length; }
                    T.Eq(got.ToArray(), small, "pass " + pass);
                }
            });
            Check($"F2 {k}: reads past the end return nothing", () =>
            {
                using var p = OneRomfsPkg(new FileSpec("a.bin", text[..1000], codec));
                using var f = p.Open("a.bin");
                T.True(Slice(f, 1000, 10).Length == 0 && Slice(f, 5000, 10).Length == 0, "nothing past the end");
            });
        }
        Check("F2 a failed read can be tried again (and fails again)", () =>
        {
            var nup = OneRomfs(new FileSpec("a.bin", NupFixture.Text("X", 3000))); nup[^5] ^= 1;
            using var p = new Pkg(nup); using var f = p.Open("a.bin");
            for (int i = 0; i < 2; i++) T.Fails(() => Slice(f, 0, 3000), "SHA-256 mismatch");
        });
    }

    static void F2Dispose()
    {
        Check("F2 disposing half-read files (zstd and raw), twice, is fine; the package file can be deleted after", () =>
        {
            var text = NupFixture.Text("DISPOSE", 100_000);
            var p = OneRomfsPkg(new FileSpec("a.bin", text, 1));
            var f = p.Open("a.bin"); Slice(f, 0, 10); f.Dispose(); f.Dispose();
            var f2 = p.Open("a.bin"); f2.Dispose();
            p.Dispose();
            File.Delete(p.File);   // (fails on Windows while a handle is still open)
            T.True(!File.Exists(p.File), "deleted");
        });
    }

    // ---------------- F3: extents ----------------
    static void F3()
    {
        var text = NupFixture.Text("EXTENT", 2000);
        Check("F3 extent starting inside the table of contents: refused", () =>
        {
            using var p = OneRomfsPkg(new FileSpec("a.bin", text) { ExtOffOverride = 0x90 });
            T.Fails(() => p.Open("a.bin"), "damaged .nup (file record)", "romfs/a.bin");
        });
        Check("F3 extent starting at 0 (not an empty file): refused", () =>
        {
            using var p = OneRomfsPkg(new FileSpec("a.bin", text) { ExtOffOverride = 0 });
            T.Fails(() => p.Open("a.bin"), "damaged .nup (file record)");
        });
        Check("F3 extent running past the end of the package: refused", () =>
        {
            var nup = OneRomfs(new FileSpec("a.bin", text));
            using var p = OneRomfsPkg(new FileSpec("a.bin", text) { ExtOffOverride = (ulong)nup.Length - 100 });
            T.Fails(() => p.Open("a.bin"), "damaged .nup (file record)");
        });
        Check("F3 extent starting past the end: refused", () =>
        {
            using var p = OneRomfsPkg(new FileSpec("a.bin", text) { ExtOffOverride = 1UL << 40 });
            T.Fails(() => p.Open("a.bin"), "damaged .nup (file record)");
        });
        foreach (var (off, name) in new[] { ((ulong)long.MaxValue - 5, "offset + size overflowing"), (ulong.MaxValue - 5, "a negative offset") })
            Check($"F3 {name}: refused (no wrap-around)", () =>
            {
                using var p = OneRomfsPkg(new FileSpec("a.bin", text) { ExtOffOverride = off });
                T.Fails(() => p.Open("a.bin"), "damaged .nup (file record)");
            });
        Check("F3 extent size larger than the package: refused", () =>
        {
            using var p = OneRomfsPkg(new FileSpec("a.bin", text, 1) { DeclStored = 1UL << 50 });
            T.Fails(() => p.Open("a.bin"), "damaged .nup (file record)");
        });
        Check("F3 files sharing one extent (spec 3.6 dedup) are valid, raw and zstd", () =>
        {
            foreach (var codec in new[] { 0, 1 })
            {
                var a = new FileSpec("d/a.bin", text, codec); var b = new FileSpec("d/b.bin", text, codec) { DedupOf = a };
                var nup = NupFixture.Build(Violet, 0, 0, Array.Empty<FileSpec>(), new[] { a, b });
                T.True(nup.Length < NupFixture.Build(Violet, 0, 0, Array.Empty<FileSpec>(), new[] { a, new FileSpec("d/b.bin", text, codec) }).Length, "one extent stored");
                using var p = new Pkg(nup);
                T.Eq(p.ReadRomfs("d/a.bin"), text, "a"); T.Eq(p.ReadRomfs("d/b.bin"), text, "b");
            }
        });
        Check("F3 superblock: blob region overlapping the table of contents: refused", () =>
        {
            var nup = OneRomfs(new FileSpec("a.bin", text));
            T.Fails(() => new Pkg(nup, n => BitConverter.TryWriteBytes(n.AsSpan(0x38), 0x90UL)), "damaged or unsupported .nup (header)");
        });
        Check("F3 superblock: file size not the package's size: refused", () =>
        {
            var nup = OneRomfs(new FileSpec("a.bin", text));
            T.Fails(() => new Pkg(nup, n => BitConverter.TryWriteBytes(n.AsSpan(0x40), (ulong)n.Length + 16)), "damaged or unsupported .nup (header)");
        });
        Check("F3 table of contents changed after hashing: refused", () =>
        {
            var nup = OneRomfs(new FileSpec("a.bin", text));
            T.Fails(() => new Pkg(nup, n => n[0x80 + 0x40 + 3] ^= 1), "table of contents is damaged");
        });
    }

    // ---------------- streaming: bounded memory ----------------
    static void Streaming()
    {
        const int Big = 128 << 20;
        long Alloc() => GC.GetTotalAllocatedBytes(true);
        // 128 MiB of zeros as one zstd frame (a few KB), made once
        (byte[] stored, byte[] hash) BigZeros()
        {
            if (_big == null) { var zeros = new byte[Big]; _big = (NupFixture.Zstd(zeros), SHA256.HashData(zeros)); }
            GC.Collect();
            return _big.Value;
        }
        Check("streaming: a 128 MiB zstd file is read and verified with bounded memory", () =>
        {
            var (stored, hash) = BigZeros();
            GC.Collect();
            using var p = OneRomfsPkg(new FileSpec("big.bin", Array.Empty<byte>(), 1) { Stored = stored, DeclSize = Big, Hash = hash });
            long before = Alloc(), total = 0;
            using var f = p.Open("big.bin");
            var buf = new byte[1 << 20];
            for (long off = 0; off < Big; off += buf.Length) { f.Read(out long n, off, buf).ThrowIfFailure(); total += n; }
            long used = Alloc() - before;
            T.True(total == Big, "all of it read");
            T.True(used < 48L << 20, $"allocated {used >> 20} MiB reading {Big >> 20} MiB");
        });
        Check("streaming: CopyTo of the same file, same bound", () =>
        {
            var (stored, hash) = BigZeros();
            using var p = OneRomfsPkg(new FileSpec("big.bin", Array.Empty<byte>(), 1) { Stored = stored, DeclSize = Big, Hash = hash });
            GC.Collect(); long before = Alloc();
            var sink = new CountingStream();
            p.P.CopyTo(p.Romfs("big.bin"), sink, "romfs/big.bin");
            long used = Alloc() - before;
            T.True(sink.Count == Big, "all of it written");
            T.True(used < 48L << 20, $"allocated {used >> 20} MiB copying {Big >> 20} MiB");
        });
        Check("streaming: a large file with a wrong SHA-256 is refused (at its end), still bounded", () =>
        {
            var (stored, _) = BigZeros();
            using var p = OneRomfsPkg(new FileSpec("big.bin", Array.Empty<byte>(), 1) { Stored = stored, DeclSize = Big, Hash = new byte[32] });
            GC.Collect(); long before = Alloc();
            var sink = new CountingStream();
            T.Fails(() => p.P.CopyTo(p.Romfs("big.bin"), sink, "romfs/big.bin"), "SHA-256 mismatch", "romfs/big.bin");
            T.True(sink.Count >= Big - (1 << 20) && sink.Count < Big, "all but the last chunk went through before the hash was known; the last never does");
            T.True(Alloc() - before < 48L << 20, "bounded");
        });
        Check("streaming: a file declaring 1.5 GB but holding 5 KB allocates nothing for it", () =>
        {
            var text = NupFixture.Text("LIE", 5000);
            using var p = OneRomfsPkg(new FileSpec("lie.bin", text, 1) { DeclSize = 1_500_000_000 });
            long before = Alloc();
            T.Fails(() => p.P.CopyTo(p.Romfs("lie.bin"), new CountingStream(), "romfs/lie.bin"), "ends after 5000 of 1500000000", "romfs/lie.bin");
            T.Fails(() => p.P.ReadAll(p.Romfs("lie.bin"), "romfs/lie.bin"), "ends after");
            T.True(Alloc() - before < 48L << 20, $"allocated {(Alloc() - before) >> 20} MiB");
        });
    }

    sealed class CountingStream : Stream
    {
        public long Count;
        public override void Write(byte[] buffer, int offset, int count) => Count += count;
        public override bool CanRead => false; public override bool CanSeek => false; public override bool CanWrite => true;
        public override long Length => Count; public override long Position { get => Count; set => throw new NotSupportedException(); }
        public override void Flush() { }
        public override int Read(byte[] buffer, int offset, int count) => throw new NotSupportedException();
        public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long value) => throw new NotSupportedException();
    }
}

// The packages tools/test_zaimport_nup.py imports with the real zaimport (names, markers: see that file)
static class E2eFixtures
{
    const ulong Violet = 0x01008F6008C5E000, VioletUpdate = 0x01008F6008C5E800;

    static byte[] Base(Action<List<FileSpec>, List<FileSpec>>? edit = null, bool exefsRaw = false)
    {
        var ex = new List<FileSpec> {
            new("main", NupFixture.Text("EXEFS-MAIN-BASE", 3000), exefsRaw ? 0 : 1),
            new("main.npdm", NupFixture.Text("EXEFS-NPDM-BASE", 400)), new("rtld", NupFixture.Text("EXEFS-RTLD-BASE", 800), 1) };
        var rf = new List<FileSpec> {
            new("data/a.bin", NupFixture.Text("ROMFS-A-BASE", 3000), 1), new("data/b.bin", NupFixture.Text("ROMFS-B-BASE", 3000)),
            new("data/empty.bin", Array.Empty<byte>()) };
        edit?.Invoke(ex, rf);
        return NupFixture.Build(Violet, 0, 0, ex, rf);
    }

    public static void Write(string dir)
    {
        Directory.CreateDirectory(dir);
        void W(string name, byte[] b) => File.WriteAllBytes(Path.Combine(dir, name), b);
        W("valid.nup", Base());
        W("update.nup", NupFixture.Build(VioletUpdate, 1, 65536,
            new[] { new FileSpec("main", NupFixture.Text("EXEFS-MAIN-UPDATE", 3000), 1) },
            new[] { new FileSpec("data/a.bin", NupFixture.Text("ROMFS-A-UPDATE", 3000), 1) }));
        // a romfs file (raw) with one bit flipped, table of contents as it was
        var flipRomfs = Base((ex, rf) => rf[1] = new FileSpec("data/b.bin", NupFixture.Text("ROMFS-B-FLIPPED", 3000)));
        int at = flipRomfs.AsSpan().IndexOf("ROMFS-B-FLIPPED"u8); flipRomfs[at] ^= 1; W("bitflip_romfs.nup", flipRomfs);
        // an exefs file (raw) with one bit flipped
        var flipExefs = Base((ex, rf) => ex[1] = new FileSpec("main.npdm", NupFixture.Text("EXEFS-NPDM-FLIPPED", 400)));
        at = flipExefs.AsSpan().IndexOf("EXEFS-NPDM-FLIPPED"u8); flipExefs[at] ^= 1; W("bitflip_exefs.nup", flipExefs);
        // a zstd romfs file cut in half
        W("truncated_zstd.nup", Base((ex, rf) =>
        {
            var z = NupFixture.Zstd(NupFixture.Noise(3000, 4));
            rf[0] = new FileSpec("data/a.bin", NupFixture.Noise(3000, 4), 1) { Stored = z[..(z.Length / 2)] };
        }));
        // hostile exefs names, one of them trying to add a line of its own to the program's output
        W("hostile.nup", Base((ex, rf) =>
        {
            ex.Add(new("..\\evil.bin", new byte[] { 9 })); ex.Add(new("C:\\x.bin", new byte[] { 9 }));
            ex.Add(new("\\\\srv\\share\\x.bin", new byte[] { 9 })); ex.Add(new("main:ads", new byte[] { 9 }));
            ex.Add(new("..", new byte[] { 9 })); ex.Add(new("x\nerror: this line is not ours", new byte[] { 9 }));
        }));
        W("dupcase.nup", Base((ex, rf) => ex.Add(new("MAIN", new byte[] { 9 }))));
        W("part_name.nup", Base((ex, rf) => ex.Add(new("main.part", new byte[] { 9 }))));
        W("romfs_dotdot.nup", Base((ex, rf) => rf.Add(new("data/../a.bin", new byte[] { 9 }))));
        // an exefs file declaring 1.5 GB (it holds 5 KB): nothing may be allocated for the declared size
        W("lying_size.nup", Base((ex, rf) => ex[0] = new FileSpec("main", NupFixture.Text("LIE", 5000), 1) { DeclSize = 1_500_000_000 }));
    }
}
