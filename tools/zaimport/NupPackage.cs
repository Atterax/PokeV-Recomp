// A .nup package (github.com/a55uka/nup, SPEC.md v1): the player's own unencrypted Switch dump - base game, updates
// and DLC as plain exefs/romfs trees - in one file, so no keys are involved anywhere. Read in place: the superblock and
// table of contents in memory (checked against their SHA-256 first), each file's bytes straight from the package when
// they're read (raw, or one zstd frame each: what the official tool writes by default, ZstdSharp decodes it).
using System.Security.Cryptography;
using System.Text;
using LibHac;
using LibHac.Fs;
using LibHac.Fs.Fsa;
using Microsoft.Win32.SafeHandles;

public sealed record NupPackageRecord(NupPackage File, ulong TitleId, uint RootDir, uint ExefsDir, uint RomfsDir,
                                      uint Version, byte Kind);

public sealed class NupPackage : IDisposable
{
    public const byte KindBase = 0, KindUpdate = 1, KindAddon = 2;
    public const uint NoDir = 0xFFFFFFFF;
    const int HeaderSize = 0x80, PkgSize = 0x40, DirSize = 0x18, FileSize = 0x50, TocHeadSize = 0x30;

    public readonly string Path;
    public readonly List<NupPackageRecord> Packages = new();
    readonly SafeFileHandle _h;
    readonly long _size, _blobOff;
    readonly byte[] _toc;
    readonly ulong _dirCount, _fileCount;
    readonly long _dirsOff, _filesOff, _childrenOff, _poolOff, _poolSize;

    // "NUP\x01" at offset 0 (what tells a .nup from an NSP/XCI, whatever the file is named)
    public static bool IsNup(string path)
    {
        try
        {
            using var f = File.OpenRead(path);
            var m = new byte[4];
            return f.Read(m, 0, 4) == 4 && m.AsSpan().SequenceEqual("NUP\x01"u8);
        }
        catch (IOException) { return false; }
        catch (UnauthorizedAccessException) { return false; }
    }

    public NupPackage(string path)
    {
        Path = path;
        string name = System.IO.Path.GetFileName(path);
        _h = File.OpenHandle(path, FileMode.Open, FileAccess.Read, FileShare.Read);
        _size = RandomAccess.GetLength(_h);
        var sb = new byte[HeaderSize];
        if (_size < HeaderSize || RandomAccess.Read(_h, sb, 0) != HeaderSize || !sb.AsSpan(0, 4).SequenceEqual("NUP\x01"u8))
            throw new InvalidDataException($"{name}: not a .nup package");
        ushort headerSize = BitConverter.ToUInt16(sb, 0x04);
        ulong tocOff = BitConverter.ToUInt64(sb, 0x08), tocSize = BitConverter.ToUInt64(sb, 0x10);
        ulong blobOff = BitConverter.ToUInt64(sb, 0x38), fileSize = BitConverter.ToUInt64(sb, 0x40);
        uint pkgCount = BitConverter.ToUInt32(sb, 0x48), flags = BitConverter.ToUInt32(sb, 0x4C);
        if (headerSize < HeaderSize || tocOff != headerSize || tocSize < TocHeadSize || tocSize > int.MaxValue ||
            (blobOff & 15) != 0 || blobOff < tocOff + tocSize || fileSize != (ulong)_size || pkgCount == 0 || flags != 0)
            throw new InvalidDataException($"{name}: damaged or unsupported .nup (header)");
        _blobOff = (long)blobOff;
        _toc = new byte[tocSize];
        if (RandomAccess.Read(_h, _toc, (long)tocOff) != _toc.Length)
            throw new InvalidDataException($"{name}: the .nup is cut short");
        if (!SHA256.HashData(_toc).AsSpan().SequenceEqual(sb.AsSpan(0x18, 32)))
            throw new InvalidDataException($"{name}: the .nup's table of contents is damaged (SHA-256 mismatch)");
        if (!_toc.AsSpan(0, 4).SequenceEqual("TOC\x01"u8) || BitConverter.ToUInt32(_toc, 4) != pkgCount)
            throw new InvalidDataException($"{name}: damaged .nup (table of contents)");
        _dirCount = BitConverter.ToUInt64(_toc, 0x08);
        _fileCount = BitConverter.ToUInt64(_toc, 0x10);
        _poolOff = (long)BitConverter.ToUInt64(_toc, 0x18);
        _poolSize = (long)BitConverter.ToUInt64(_toc, 0x20);
        _dirsOff = TocHeadSize + (long)pkgCount * PkgSize;
        if (_dirCount > tocSize / DirSize || _fileCount > tocSize / FileSize)
            throw new InvalidDataException($"{name}: damaged .nup (table of contents)");
        _filesOff = _dirsOff + (long)_dirCount * DirSize;
        _childrenOff = _filesOff + (long)_fileCount * FileSize;
        if (_childrenOff > _toc.Length || _poolOff < 0 || _poolSize < 0 || _poolOff + _poolSize > _toc.Length)
            throw new InvalidDataException($"{name}: damaged .nup (table of contents)");
        for (int i = 0; i < pkgCount; i++)
        {
            int o = TocHeadSize + i * PkgSize;
            var p = new NupPackageRecord(this, BitConverter.ToUInt64(_toc, o), BitConverter.ToUInt32(_toc, o + 0x08),
                                         BitConverter.ToUInt32(_toc, o + 0x0C), BitConverter.ToUInt32(_toc, o + 0x10),
                                         BitConverter.ToUInt32(_toc, o + 0x14), _toc[o + 0x18]);
            if (p.Kind >= 5) throw new InvalidDataException($"{name}: unknown package kind {p.Kind}");
            foreach (uint d in new[] { p.RootDir, p.ExefsDir, p.RomfsDir })
                if (d != NoDir && d >= _dirCount) throw new InvalidDataException($"{name}: damaged .nup (package record)");
            Packages.Add(p);
        }
    }

    string Str(uint off, uint len)
    {
        if ((long)off + len > _poolSize) throw new InvalidDataException($"{System.IO.Path.GetFileName(Path)}: damaged .nup (names)");
        return Encoding.UTF8.GetString(_toc, (int)(_poolOff + off), (int)len);
    }

    // Every file under directory dir, with its path below it ("arc/data.trpfs"): (path, file index)
    public IEnumerable<(string path, uint file)> Walk(uint dir, string prefix = "", int depth = 0)
    {
        if (depth > 64) throw new InvalidDataException($"{System.IO.Path.GetFileName(Path)}: damaged .nup (directory loop)");
        int o = (int)(_dirsOff + dir * DirSize);
        uint first = BitConverter.ToUInt32(_toc, o + 8), count = BitConverter.ToUInt32(_toc, o + 12);
        if (_childrenOff + ((long)first + count) * 4 > _toc.Length)
            throw new InvalidDataException($"{System.IO.Path.GetFileName(Path)}: damaged .nup (directory)");
        for (uint k = 0; k < count; k++)
        {
            uint node = BitConverter.ToUInt32(_toc, (int)(_childrenOff + (first + k) * 4L));
            if (node < _dirCount)
            {
                int d = (int)(_dirsOff + node * DirSize);
                string n = Str(BitConverter.ToUInt32(_toc, d), BitConverter.ToUInt32(_toc, d + 4));
                foreach (var e in Walk(node, prefix + n + "/", depth + 1)) yield return e;
            }
            else if (node - _dirCount < _fileCount)
            {
                uint fi = (uint)(node - _dirCount);
                int f = (int)(_filesOff + fi * FileSize);
                yield return (prefix + Str(BitConverter.ToUInt32(_toc, f), BitConverter.ToUInt32(_toc, f + 4)), fi);
            }
            else throw new InvalidDataException($"{System.IO.Path.GetFileName(Path)}: damaged .nup (directory)");
        }
    }

    // A file's bytes as a read-only LibHac file (RomFsBuilder takes these: nothing is unpacked to disk first).
    // Whoever reads it - ReadAll, CopyTo, RomFsBuilder - gets the same checks: the record's extent (spec 6.1.2:
    // inside the blob region and the package), then, as the bytes stream through, the exact length and the SHA-256 of
    // the uncompressed content (spec 3.4). path (the file's path in the package) is only for messages.
    public IFile OpenFile(uint file, string? path = null)
    {
        int f = (int)(_filesOff + file * FileSize);
        long size = (long)BitConverter.ToUInt64(_toc, f + 0x08), off = (long)BitConverter.ToUInt64(_toc, f + 0x10);
        long stored = (long)BitConverter.ToUInt64(_toc, f + 0x18);
        byte codec = _toc[f + 0x40];
        var sha = _toc.AsSpan(f + 0x20, 32).ToArray();
        string label = $"{System.IO.Path.GetFileName(Path)}: {(path == null ? "file #" + file : ZaImportLogic.Printable(path))}";
        if (codec > 1) throw new InvalidDataException($"{label}: unsupported compression (codec {codec})");
        if (size < 0 || off < 0 || stored < 0 || (stored > 0 && (off < _blobOff || off > _size || stored > _size - off)) ||
            (codec == 0 && stored != size) || (size == 0 && (codec != 0 || stored != 0)))
            throw new InvalidDataException($"{label}: damaged .nup (file record)");
        if (size == 0 && !SHA256.HashData(ReadOnlySpan<byte>.Empty).AsSpan().SequenceEqual(sha))
            throw new InvalidDataException($"{label}: damaged .nup (the empty file's SHA-256)");
        return new NupFile(_h, off, stored, size, codec == 1, sha, label);
    }

    // The file's whole verified content into dest, through a 1 MiB buffer (nothing is sized by the record: the
    // memory in use stays the same for a file of any size, declared or real)
    public void CopyTo(uint file, Stream dest, string? path = null)
    {
        using var f = OpenFile(file, path);
        f.GetSize(out long size).ThrowIfFailure();
        var buf = new byte[(int)Math.Min(1 << 20, Math.Max(size, 1))];
        for (long pos = 0; pos < size;)
        {
            f.Read(out long n, pos, buf.AsSpan(0, (int)Math.Min(buf.Length, size - pos))).ThrowIfFailure();
            if (n <= 0) throw new InvalidDataException($"{System.IO.Path.GetFileName(Path)}: the .nup is cut short");
            dest.Write(buf, 0, (int)n);
            pos += n;
        }
    }

    // The file's content in memory: for small files only (it grows with what is really read, never with the declared size)
    public byte[] ReadAll(uint file, string? path = null)
    {
        using var ms = new MemoryStream();
        CopyTo(file, ms, path);
        return ms.ToArray();
    }

    public void Dispose() => _h.Dispose();
}

// One file of a .nup, read front to back through ONE pipeline: stored bytes -> (zstd) -> SHA-256 -> caller.
// A read behind the pipeline restarts it; the SHA-256 and the exact length are checked when the last byte is delivered.
sealed class NupFile : IFile
{
    readonly SafeFileHandle _h;
    readonly long _off, _stored, _size;
    readonly bool _zstd;
    readonly byte[] _sha;
    readonly string _label;
    Stream? _src;
    IncrementalHash? _hash;
    long _pos;

    public NupFile(SafeFileHandle h, long off, long stored, long size, bool zstd, byte[] sha, string label) =>
        (_h, _off, _stored, _size, _zstd, _sha, _label) = (h, off, stored, size, zstd, sha, label);

    protected override Result DoRead(out long bytesRead, long offset, Span<byte> destination, in ReadOption option)
    {
        bytesRead = 0;
        if (offset >= _size) return Result.Success;
        int want = (int)Math.Min(destination.Length, _size - offset);
        try
        {
            if (_src == null || offset < _pos) Restart();
            if (offset > _pos)  // (skipped bytes are hashed too: the SHA-256 is of the whole file)
            {
                var skip = new byte[Math.Min(1 << 20, offset - _pos)];
                while (_pos < offset) Pull(skip.AsSpan(0, (int)Math.Min(skip.Length, offset - _pos)));
            }
            while (bytesRead < want) bytesRead += Pull(destination.Slice((int)bytesRead, want - (int)bytesRead));
            if (_pos == _size) Finish();
        }
        catch (InvalidDataException) { Close(); throw; }  // (a damaged file: nothing left open behind the error)
        return Result.Success;
    }

    void Restart()
    {
        Close();
        Stream ext = new ExtentStream(_h, _off, _stored);
        _src = _zstd ? new ZstdSharp.DecompressionStream(ext) : ext;
        _hash = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        _pos = 0;
    }

    int Pull(Span<byte> buf)
    {
        int n;
        try { n = _src!.Read(buf); }
        catch (Exception e) when (e is ZstdSharp.ZstdException or EndOfStreamException or InvalidDataException)
        { throw new InvalidDataException($"{_label}: the compressed data is damaged ({e.Message})", e); }
        if (n <= 0) throw new InvalidDataException($"{_label}: the data ends after {_pos} of {_size} bytes");
        _hash!.AppendData(buf[..n]);
        _pos += n;
        return n;
    }

    void Finish()
    {
        int extra;
        try { extra = _src!.ReadByte(); }
        catch (Exception e) when (e is ZstdSharp.ZstdException or EndOfStreamException or InvalidDataException)
        { throw new InvalidDataException($"{_label}: the compressed data goes on past the {_size} bytes declared ({e.Message})", e); }
        if (extra != -1) throw new InvalidDataException($"{_label}: the data is longer than the {_size} bytes declared");
        var got = _hash!.GetHashAndReset();
        Close();
        if (!got.AsSpan().SequenceEqual(_sha))
            throw new InvalidDataException($"{_label}: SHA-256 mismatch, the file's data is damaged (expected {Convert.ToHexString(_sha)[..16]}..., got {Convert.ToHexString(got)[..16]}...)");
    }

    void Close() { _src?.Dispose(); _src = null; _hash?.Dispose(); _hash = null; }

    protected override Result DoGetSize(out long size) { size = _size; return Result.Success; }
    protected override Result DoWrite(long offset, ReadOnlySpan<byte> source, in WriteOption option) => ResultFs.WriteUnpermitted.Log();
    protected override Result DoFlush() => Result.Success;
    protected override Result DoSetSize(long size) => ResultFs.WriteUnpermitted.Log();
    protected override Result DoOperateRange(Span<byte> outBuffer, OperationId operationId, long offset, long size,
                                             ReadOnlySpan<byte> inBuffer) => ResultFs.NotImplemented.Log();

    public override void Dispose() { Close(); base.Dispose(); }
}

// The stored bytes of one file, as a stream (reads at their own offsets: files never share a position)
sealed class ExtentStream : Stream
{
    readonly SafeFileHandle _h;
    readonly long _off, _len;
    long _pos;
    public ExtentStream(SafeFileHandle h, long off, long len) => (_h, _off, _len) = (h, off, len);
    public override int Read(byte[] buffer, int offset, int count) => Read(buffer.AsSpan(offset, count));
    public override int Read(Span<byte> buffer)
    {
        int n = (int)Math.Min(buffer.Length, _len - _pos);
        if (n <= 0) return 0;
        n = RandomAccess.Read(_h, buffer[..n], _off + _pos);
        _pos += n;
        return n;
    }
    public override bool CanRead => true;
    public override bool CanSeek => false;
    public override bool CanWrite => false;
    public override long Length => _len;
    public override long Position { get => _pos; set => throw new NotSupportedException(); }
    public override void Flush() { }
    public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
    public override void SetLength(long value) => throw new NotSupportedException();
    public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
}
