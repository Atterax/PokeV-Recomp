#!/usr/bin/env python3
"""Compile and run standalone HLE BCAT service tests."""
import os
import shlex
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def main():
    cc = os.environ.get("CC")
    if not cc:
        zig = ROOT / "build" / "zig" / "zig"
        cc = f"{zig} cc" if zig.exists() else "clang"

    with tempfile.TemporaryDirectory() as td:
        exe = Path(td) / "test_bcat"
        srcs = [
            "runtime/ipc.c",
            "runtime/services/bcat.c",
            "tools/test_bcat.c",
        ]
        cmd = (
            shlex.split(cc)
            + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Iruntime"]
            + srcs
            + ["-o", str(exe), "-lpthread"]
        )
        subprocess.run(cmd, cwd=ROOT, check=True)
        subprocess.run([str(exe)], cwd=ROOT, check=True)


if __name__ == "__main__":
    main()
