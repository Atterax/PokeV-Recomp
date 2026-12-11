#!/usr/bin/env python3
"""zaimport's .nup support (tools/zaimport/NupPackage.cs, ZaImportLogic.cs, Program.cs RunNup).

What it runs, all from temporary copies (CI runs the tests in parallel: nothing is built inside the tree, so no
shared obj/ or bin/):
  1. dotnet build -c Release of the WHOLE tools/zaimport project (what the release packaging publishes; nothing else in
     CI compiles Program.cs or NupPackage.cs).
  2. tools/zaimport_tests/ (the .nup writer and the checks), compiled together with NupPackage.cs and
     ZaImportLogic.cs: file name validation, SHA-256 / size / extent checks of every kind of damaged package, read
     restarts, bounded memory. Plain throwing checks: they also run in a Release build.
  3. End to end with the real zaimport executable: generated packages (no game data), good and hostile, imported with
     `zaimport --nup`; what is written (and what is not) is checked on disk.

dotnet is required where REQUIRE_DOTNET=1 (CI on Linux and Windows); without it, and without that variable, this
prints SKIP (a machine without the .NET SDK).
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ZI = ROOT / "tools" / "zaimport"
TESTS = ROOT / "tools" / "zaimport_tests"

ENV = dict(os.environ, DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1", DOTNET_SKIP_FIRST_TIME_EXPERIENCE="1",
           MSBUILDDISABLENODEREUSE="1", DOTNET_CLI_USE_MSBUILD_SERVER="0")
BUILD_FLAGS = ["-c", "Release", "-nodeReuse:false", "-p:UseSharedCompilation=false", "-v", "q", "-nologo"]


def text(marker, n):
    """The bytes NupFixture.Text(marker, n) makes."""
    s = ""
    while len(s) < n:
        s += marker + "|"
    return s[:n].encode("ascii")


def run(cmd, timeout=900, env=None, **kw):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, encoding="utf-8", errors="replace",
                          timeout=timeout, env=env or ENV, **kw)


def build(dotnet, project_dir, out_dir):
    r = run([dotnet, "build", *BUILD_FLAGS, "-o", out_dir], cwd=project_dir)
    if r.returncode != 0:
        print(r.stdout[-4000:], r.stderr[-2000:], sep="\n")
        raise SystemExit(f"FAIL: dotnet build of {project_dir.name} exited {r.returncode}")


def package_versions():
    cs = (ZI / "zaimport.csproj").read_text(encoding="utf-8")
    return dict(re.findall(r'<PackageReference Include="([^"]+)" Version="([^"]+)"', cs))


def main():
    # a few things that must stay as they are (no dotnet needed)
    prog = (ZI / "Program.cs").read_text(encoding="utf-8")
    nup = (ZI / "NupPackage.cs").read_text(encoding="utf-8")
    assert "ZaImportLogic.ValidateExefsNames" in prog and "ZaImportLogic.ResolveExefsOutputPath" in prog
    # (the one left is the NSP/XCI path's: names from a decrypted NCA, not from a .nup)
    assert prog.count('File.WriteAllBytes(Path.Combine(outDir, "exefs"') == 1, \
        "the .nup exefs path must not write package-supplied names with Path.Combine directly"
    assert "ReadAll(" not in prog, "exefs must be streamed (CopyTo), not read whole"
    assert "IncrementalHash" in nup and "SHA-256 mismatch" in nup

    dotnet = shutil.which("dotnet")
    if not dotnet:
        if os.environ.get("REQUIRE_DOTNET") == "1":
            raise SystemExit("FAIL: dotnet is required here (REQUIRE_DOTNET=1) and isn't on PATH")
        print("SKIP: dotnet not available for the zaimport .nup tests")
        return
    vers = package_versions()

    with tempfile.TemporaryDirectory(prefix="zaimport_nup_") as tmp:
        tmp = Path(tmp)
        # 1. the whole project, as shipped
        src = tmp / "zaimport"
        shutil.copytree(ZI, src, ignore=shutil.ignore_patterns("bin", "obj"))
        zi_out = tmp / "zaimport_bin"
        build(dotnet, src, zi_out)
        zi_dll = zi_out / "zaimport.dll"
        assert zi_dll.is_file(), "zaimport.dll was not built"
        print("ok   dotnet build -c Release of tools/zaimport")

        # 2. the checks, with the reader and the name logic compiled in
        tp = tmp / "nup_tests"
        tp.mkdir()
        for f in (ZI / "NupPackage.cs", ZI / "ZaImportLogic.cs", TESTS / "NupFixture.cs", TESTS / "NupTests.cs"):
            shutil.copy(f, tp / f.name)
        (tp / "nup_tests.csproj").write_text(
            '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup><OutputType>Exe</OutputType>'
            "<TargetFramework>net8.0</TargetFramework><ImplicitUsings>enable</ImplicitUsings><Nullable>enable</Nullable>"
            "</PropertyGroup><ItemGroup>"
            f'<PackageReference Include="LibHac" Version="{vers["LibHac"]}" />'
            f'<PackageReference Include="ZstdSharp.Port" Version="{vers["ZstdSharp.Port"]}" />'
            "</ItemGroup></Project>", encoding="utf-8")
        t_out = tmp / "nup_tests_bin"
        build(dotnet, tp, t_out)
        r = run([dotnet, t_out / "nup_tests.dll"], timeout=900)
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
        m = re.search(r"(\d+) checks passed, (\d+) failed", r.stdout)
        assert r.returncode == 0 and m and m.group(2) == "0", f"nup_tests failed (exit {r.returncode})"
        assert int(m.group(1)) >= 50, f"only {m.group(1)} checks ran"

        # 3. end to end
        fx = tmp / "fx"
        r = run([dotnet, t_out / "nup_tests.dll", "fixtures", fx])
        assert r.returncode == 0, r.stdout + r.stderr
        e2e(dotnet, zi_dll, fx, tmp)
    print("all zaimport .nup checks passed")


FAILS = []


def e2e(dotnet, zi_dll, fx, tmp):
    n = [0]

    def sandbox():
        """<tmp>/e2e/<n>/out: the only place zaimport is told to write; everything else beside it must stay as it is."""
        n[0] += 1
        box = tmp / "e2e" / str(n[0])
        (box / "out").mkdir(parents=True)
        return box, box / "out"

    def tree(p):
        return sorted(str(q.relative_to(p)) for q in p.rglob("*")) if p.exists() else []

    def zaimport(out, *files, env=None):
        r = run([dotnet, zi_dll, "--nup", out, *[fx / f for f in files]], env=env or ENV)
        lines = r.stdout.splitlines()
        return r.returncode, lines, r.stdout

    def check(name, fn):
        try:
            fn()
            print(f"ok   e2e {name}")
        except Exception as e:  # noqa: BLE001 - a failed check is reported, the others still run
            FAILS.append(name)
            print(f"FAIL e2e {name}: {type(e).__name__}: {e}")

    def no_leftovers(out):
        assert not [p for p in tree(out) if p.endswith(".part")], f".part left behind: {tree(out)}"

    def fails_cleanly(rc, lines, *parts):
        assert rc == 1, f"exit {rc}: {lines[-3:]}"
        errs = [l for l in lines if l.startswith("error:")]
        assert len(errs) == 1 and lines[-1] == errs[0], f"exactly one error line, the last: {lines[-5:]}"
        for p in parts:
            assert p in errs[0], f"{p!r} not in {errs[0]!r}"
        assert all(" " <= c < "\x7f" for c in errs[0]), f"non-printable in the error line: {errs[0]!r}"
        return errs[0]

    def valid():
        box, out = sandbox()
        rc, lines, _ = zaimport(out, "valid.nup")
        assert rc == 0 and lines[-1].startswith("done:"), lines[-3:]
        assert (out / "exefs" / "main").read_bytes() == text("EXEFS-MAIN-BASE", 3000)
        assert (out / "exefs" / "main.npdm").read_bytes() == text("EXEFS-NPDM-BASE", 400)
        assert (out / "exefs" / "rtld").read_bytes() == text("EXEFS-RTLD-BASE", 800)
        romfs = (out / "romfs.bin").read_bytes()
        assert text("ROMFS-A-BASE", 3000) in romfs and text("ROMFS-B-BASE", 3000) in romfs
        prog = [l.split() for l in lines if l.startswith("progress ")]
        assert prog and prog[-1][1] == prog[-1][2] and all(int(a[1]) <= int(a[2]) for a in prog), "progress lines"
        no_leftovers(out)
        assert sorted(os.listdir(box)) == ["out"]

    def update_overlay():
        for order in (("valid.nup", "update.nup"), ("update.nup", "valid.nup")):
            box, out = sandbox()
            rc, lines, _ = zaimport(out, *order)
            assert rc == 0, lines[-3:]
            assert (out / "exefs" / "main").read_bytes() == text("EXEFS-MAIN-UPDATE", 3000), "the update's exefs"
            assert (out / "exefs" / "rtld").exists() is False, "exefs is the update's alone"
            romfs = (out / "romfs.bin").read_bytes()
            assert text("ROMFS-A-UPDATE", 3000) in romfs and text("ROMFS-B-BASE", 3000) in romfs
            assert text("ROMFS-A-BASE", 3000) not in romfs, "the update's file replaces the base's"

    def bitflip_romfs():
        box, out = sandbox()
        rc, lines, _ = zaimport(out, "bitflip_romfs.nup")
        fails_cleanly(rc, lines, "SHA-256 mismatch", "romfs/data/b.bin", "bitflip_romfs.nup")
        assert not (out / "romfs.bin").exists()
        no_leftovers(out)

    def bitflip_exefs():
        box, out = sandbox()
        rc, lines, _ = zaimport(out, "bitflip_exefs.nup")
        fails_cleanly(rc, lines, "SHA-256 mismatch", "exefs/main.npdm")
        assert not (out / "exefs" / "main.npdm").exists(), "a damaged file is not left as the real one"
        no_leftovers(out)

    def truncated():
        box, out = sandbox()
        rc, lines, _ = zaimport(out, "truncated_zstd.nup")
        fails_cleanly(rc, lines, "romfs/data/a.bin")
        assert not (out / "romfs.bin").exists()
        no_leftovers(out)

    def hostile():
        box, out = sandbox()
        before = tree(box)
        rc, lines, _ = zaimport(out, "hostile.nup")
        fails_cleanly(rc, lines, "unsafe exefs file name")
        assert not any(l.startswith("error: this line") or l == "this line is not ours" for l in lines), "a name injected a line"
        assert tree(box) == before, f"something was written: {tree(box)}"   # not even exefs/: all names are checked first
        # and nothing outside the sandbox either
        assert sorted(p.name for p in (tmp / "e2e").iterdir()) == sorted(str(i) for i in range(1, n[0] + 1))

    def rejected_before_writing(nup, *parts):
        def f():
            box, out = sandbox()
            rc, lines, _ = zaimport(out, nup)
            fails_cleanly(rc, lines, *parts)
            assert tree(box) == ["out"], tree(box)
        return f

    def lying_size():
        box, out = sandbox()
        # a 1.5 GB size on a 5 KB file: with the heap capped far below that, allocating for it would be an OutOfMemory
        env = dict(ENV, DOTNET_GCHeapHardLimit="20000000")  # (hex: 512 MiB)
        rc, lines, _ = zaimport(out, "lying_size.nup", env=env)
        e = fails_cleanly(rc, lines, "exefs/main", "ends after 5000 of 1500000000")
        assert "OutOfMemory" not in e and "Exception of type" not in e
        assert not (out / "exefs" / "main").exists()
        no_leftovers(out)

    def symlinks():
        box, out = sandbox()
        (out / "exefs").mkdir()
        victim = box / "victim.txt"
        victim.write_bytes(b"VICTIM")
        victim2 = box / "victim2.txt"
        victim2.write_bytes(b"VICTIM2")
        os.symlink(victim, out / "exefs" / "main")           # a planted link where an exefs file goes
        os.symlink(victim2, out / "exefs" / "main.part")     # ... and where its temporary file goes
        rc, lines, _ = zaimport(out, "valid.nup")
        assert rc == 0, lines[-3:]
        assert victim.read_bytes() == b"VICTIM" and victim2.read_bytes() == b"VICTIM2", "written through a link"
        assert not (out / "exefs" / "main").is_symlink()
        assert (out / "exefs" / "main").read_bytes() == text("EXEFS-MAIN-BASE", 3000)

    check("a valid package: exefs, romfs, progress, no leftovers", valid)
    check("update over base (either order): the update's exefs, its files over the base's", update_overlay)
    check("romfs file with a flipped bit: refused, no image left", bitflip_romfs)
    check("exefs file with a flipped bit: refused, no file left", bitflip_exefs)
    check("truncated zstd file: refused, no image left", truncated)
    check("hostile exefs names: refused before anything is written, no log injection, nothing outside out/", hostile)
    check("exefs names equal but for case: refused before writing", rejected_before_writing("dupcase.nup", "two exefs files"))
    check("exefs name ending .part: refused before writing", rejected_before_writing("part_name.nup", ".part"))
    check("romfs path with ..: refused before writing", rejected_before_writing("romfs_dotdot.nup", "bad romfs file path"))
    check("a size declared 1.5 GB on a 5 KB file: no allocation for it, a clear error", lying_size)
    if sys.platform != "win32":
        check("links planted at the exefs file and its .part: replaced, never written through", symlinks)
    else:
        print("skip e2e links: symlinks need privileges on Windows")
    if FAILS:
        raise SystemExit(f"FAIL: {len(FAILS)} end-to-end check(s): {FAILS}")


if __name__ == "__main__":
    main()
