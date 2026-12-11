#!/usr/bin/env python3
"""Builds and runs the Scarlet / Violet shiny cheats' C tests (CI): tools/test_sv_shiny_rate.c (Higher Shiny Rate:
multipliers, Shiny Charm / Sparkling Power roll counts, off = the game's own), tools/test_sv_shiny_rate_log.c and
tools/test_sv_tera_raid_shiny.c (Tera Raid Shiny Cheat: eligibility filters, black / event / unknown dens, network,
off = the den's seed; its real-table part runs only with SV_RAID_TABLES_TXT, game data that CI doesn't have).
CC defaults to clang (as the build). Linux only (the Tera test maps a page inside the guest window).
    python3 tools/test_sv_shiny_c.py
"""
import os, shlex, shutil, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
TESTS = ['test_sv_shiny_rate.c', 'test_sv_shiny_rate_log.c', 'test_sv_tera_raid_shiny.c']


def main():
    cc = shlex.split(os.environ.get('CC', 'clang' if shutil.which('clang') else 'cc'))
    with tempfile.TemporaryDirectory() as d:
        for t in TESTS:
            exe = os.path.join(d, t[:-2])
            subprocess.run(cc + ['-std=gnu11', '-O2', '-UNDEBUG', '-I', os.path.join(ROOT, 'runtime'),
                                 os.path.join(ROOT, 'tools', t), '-lpthread', '-lm', '-o', exe], check=True)
            r = subprocess.run([exe], capture_output=True, text=True)
            sys.stdout.write(r.stdout)
            if r.returncode:
                sys.stderr.write(r.stderr)
                raise SystemExit(f'{t}: exit {r.returncode}')
    print('sv shiny C tests: passed')


if __name__ == '__main__':
    main()
