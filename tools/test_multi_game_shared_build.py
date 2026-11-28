"""Regression tests for multi-game Violet/Scarlet selection, directory resolution,
safe path guards, and content-addressed shared object compilation."""
import ctypes as ct
import os
from pathlib import Path
import platform
import shlex
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def sdl3_flags():
    arch = 'aarch64' if platform.machine() in ('arm64', 'aarch64') else 'x86_64'
    candidates = [
        ROOT / f'build/linux/{arch}/deps',
        ROOT / 'build/deps-linux',
        ROOT / 'build/deps',
        ROOT / 'build/deps-win',
        Path('/opt/homebrew/opt/sdl3'),
        Path('/usr/local/opt/sdl3'),
    ]
    cflags, ldflags = [], []
    for prefix in candidates:
        if (prefix / 'include/SDL3').is_dir():
            cflags.append(f'-I{prefix / "include"}')
            lib = prefix / 'lib'
            if lib.is_dir() and any(lib.glob('*SDL3*')):
                ldflags.append(f'-L{lib}')
                if os.name != 'nt':
                    ldflags.append(f'-Wl,-rpath,{lib}')
            break
    ldflags.append('-lSDL3')
    return cflags, ldflags


def test_identity_and_directory_resolution():
    c_src = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "game_identity.h"

static void put_main(const char *dir, const uint8_t id[8]) {
    char p[512];
    mkdir(dir, 0755);
    snprintf(p, sizeof p, "%s/exefs", dir);
    mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/exefs/main", dir);
    uint8_t buf[0x80] = {'N', 'S', 'O', '0'};
    memcpy(buf + 0x40, id, 8);
    FILE *f = fopen(p, "wb");
    assert(f);
    fwrite(buf, 1, sizeof buf, f);
    fclose(f);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    assert(chdir(argv[1]) == 0);
    const uint8_t violet[8]  = {0x70, 0x9b, 0xfd, 0x66, 0x11, 0x52, 0x98, 0x64};
    const uint8_t scarlet[8] = {0x42, 0x1c, 0x54, 0x11, 0xb4, 0x87, 0xeb, 0x4d};
    char out[256];

    // 1. Fresh directory: Violet -> extracted, Scarlet -> games/scarlet
    assert(!strcmp(game_identity_resolve_dir("violet", out, sizeof out), "extracted"));
    assert(!strcmp(game_identity_resolve_dir("scarlet", out, sizeof out), "games/scarlet"));
    assert(!strcmp(game_identity_active_slot(0, NULL), "violet"));

    // 2. Legacy v0.3.0 Violet install in extracted/: Violet keeps extracted, Scarlet gets games/scarlet
    put_main("extracted", violet);
    assert(!strcmp(game_identity_resolve_dir("violet", out, sizeof out), "extracted"));
    assert(!strcmp(game_identity_resolve_dir("scarlet", out, sizeof out), "games/scarlet"));
    assert(!strcmp(game_identity_active_slot(0, NULL), "violet"));
    assert(!strcmp(game_identity_active_slot(2, NULL), "scarlet"));
    assert(!strcmp(game_identity_active_slot(1, "scarlet"), "scarlet"));

    // 3. Legacy v0.3.0 Scarlet install in extracted/: Scarlet keeps extracted, Violet gets games/violet
    mkdir("scarlet_only", 0755);
    assert(chdir("scarlet_only") == 0);
    put_main("extracted", scarlet);
    assert(!strcmp(game_identity_resolve_dir("scarlet", out, sizeof out), "extracted"));
    assert(!strcmp(game_identity_resolve_dir("violet", out, sizeof out), "games/violet"));
    assert(!strcmp(game_identity_active_slot(0, NULL), "scarlet"));
    return 0;
}
'''
    cc = shlex.split(os.environ.get('CC', 'clang'))
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / 'test_dir.c'
        exe = td / ('test_dir.exe' if os.name == 'nt' else 'test_dir')
        src.write_text(c_src, encoding='utf-8')
        subprocess.run(cc + ['-std=gnu11', '-Wall', '-Werror', f'-I{ROOT / "runtime"}', str(src), '-o', str(exe)],
                       check=True)
        scratch = td / 'scratch'
        scratch.mkdir()
        subprocess.run([str(exe), str(scratch)], check=True)
    print('ok   multi-game directory resolution & backward compatibility')


def test_shared_object_cache_across_games():
    BRIDGE = r'''
#include "platform.h"
#include <filesystem>
#include <string>
#include <cstdio>
static std::string root;
static intptr_t (*start_cb)(const char *const *, const char *, bool);
static int (*wait_cb)(intptr_t, bool);
static void (*kill_cb)(intptr_t);
extern "C" void test_init(const char *r, intptr_t (*s)(const char *const *,const char *,bool),
                          int (*w)(intptr_t,bool), void (*k)(intptr_t)) { root=r;start_cb=s;wait_cb=w;kill_cb=k; }
extern "C" bool rt_resource(const char *,const char *dev,char *out,size_t n) {
    if(!dev)return false;
    std::string p=root+"/"+dev;
    return std::filesystem::exists(std::filesystem::u8path(p)) && snprintf(out,n,"%s",p.c_str())<(int)n;
}
extern "C" bool rt_dev_mode() { return false; }
extern "C" bool gamelib_old_cpu() { return false; }
extern "C" uint64_t plat_now_ns() { return 0; }
extern "C" void plat_sleep_until_ns(uint64_t) {}
extern "C" intptr_t plat_spawn(const char *const *argv,const char *log,bool append) { return start_cb(argv,log,append); }
extern "C" int plat_proc_wait(intptr_t h,bool block) { return wait_cb(h,block); }
extern "C" void plat_proc_kill(intptr_t h) { kill_cb(h); }
extern "C" bool plat_is_symlink(const char *p) { return std::filesystem::is_symlink(std::filesystem::symlink_status(p)); }
extern "C" bool plat_remove_tree(const char *p) { std::error_code e; std::filesystem::remove_all(p, e); return !e; }
'''
    GEN = r'''
import pathlib, sys
name, source, base, out = sys.argv[1:5]
out = pathlib.Path(out); out.mkdir(parents=True, exist_ok=True)
data = pathlib.Path(source).read_bytes()
diff_tag = b'SCARLET' in data
for i in range(3):
    val = (99 if (name == 'main' and i == 1 and diff_tag) else i)
    (out / f'{name}_{i:03}.c').write_text(f'int {name}_{i:03}(void) {{ return {val}; }}\n')
    print(f'{name}: progress {i+1}/3 files {i+1}', file=sys.stderr, flush=True)
(out / f'{name}_table.c').write_text(f'int {name}_table(void) {{ return 3; }}\n')
'''
    cc = shlex.split(os.environ.get('CC', 'clang'))
    cxx = shlex.split(os.environ.get('CXX', 'clang++'))
    compiler = shutil.which(cc[0])
    assert compiler
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td).resolve()
        resources = tmp / 'resources'
        (resources / 'runtime/hle').mkdir(parents=True)
        (resources / 'tools').mkdir()
        for name in ('cpu.h', 'simd.h', 'simd_fp.h', 'gamelib.h'):
            (resources / 'runtime' / name).write_text('/* shared header */\n')
        (resources / 'tools/gamelib_entry.c').write_text(
            'const char *entry_id(void) { return GAMELIB_ID; }\n'
        )
        (resources / 'runtime/hle/hle_symbols.txt').write_text('fixture\n')
        gen = tmp / 'gen.py'
        gen.write_text(GEN)

        violet_dir = tmp / 'data/extracted'
        scarlet_dir = tmp / 'data/games/scarlet'
        shared_dir = tmp / 'data/cache/objects'
        (violet_dir / 'exefs').mkdir(parents=True)
        (scarlet_dir / 'exefs').mkdir(parents=True)
        (violet_dir / 'exefs/main').write_bytes(b'NSO0' + bytes(0x3c) + bytes.fromhex('709bfd6611529864') + bytes(0x18) + b'VIOLET')
        (violet_dir / 'exefs/sdk').write_bytes(b'SHARED_SDK')
        (scarlet_dir / 'exefs/main').write_bytes(b'NSO0' + bytes(0x3c) + bytes.fromhex('421c5411b487eb4d') + bytes(0x18) + b'SCARLET')
        (scarlet_dir / 'exefs/sdk').write_bytes(b'SHARED_SDK')

        obj = tmp / 'gamebuild.o'
        subprocess.run(cc + ['-std=gnu11', '-fPIC', '-Iruntime', '-DGAMELIB_ID="shared-fixture"',
                             '-DGAMELIB_CFLAGS="-O0 -fPIC"', '-DGAMELIB_SHARED="-shared"',
                             '-c', 'runtime/gamebuild.c', '-o', str(obj)], cwd=ROOT, check=True)
        bridge = tmp / 'bridge.cpp'
        bridge.write_text(BRIDGE)
        libfile = tmp / ('sched.dll' if os.name == 'nt' else 'sched.so')
        sdl_cflags, sdl_ldflags = sdl3_flags()
        subprocess.run(cxx + ['-shared', '-fPIC', '-pthread', '-std=c++17', '-Iruntime'] + sdl_cflags +
                       ['-x', 'c++', str(bridge), 'runtime/build_cache.cpp', '-x', 'none', str(obj), '-o', str(libfile)] +
                       sdl_ldflags, cwd=ROOT, check=True)

        os.environ['LARECOMP_GEN'] = str(gen)
        os.environ['LARECOMP_CC'] = compiler
        lib = ct.CDLL(str(libfile))
        SPAWN = ct.CFUNCTYPE(ct.c_ssize_t, ct.POINTER(ct.c_char_p), ct.c_char_p, ct.c_bool)
        WAIT = ct.CFUNCTYPE(ct.c_int, ct.c_ssize_t, ct.c_bool)
        KILL = ct.CFUNCTYPE(None, ct.c_ssize_t)
        PROGRESS = ct.CFUNCTYPE(None, ct.c_double, ct.c_char_p)
        CANCEL = ct.CFUNCTYPE(ct.c_bool)

        class Options(ct.Structure):
            _fields_ = [('progress', PROGRESS), ('jobs', ct.c_int), ('cancelled', CANCEL)]

        procs, launched, next_id = {}, [], 0

        @SPAWN
        def spawn(args, log, append):
            nonlocal next_id
            cmd, i = [], 0
            while args[i]:
                cmd.append(args[i].decode())
                i += 1
            launched.append(cmd)
            argv = ['python3', cmd[0], *cmd[1:]] if cmd[0] == str(gen) else cmd
            lf = open(log.decode(), 'ab' if append else 'wb')
            p = subprocess.Popen(argv, stdout=lf, stderr=subprocess.STDOUT)
            lf.close()
            next_id += 1
            procs[next_id] = p
            return next_id

        @WAIT
        def wait(pid, block):
            r = procs[pid].wait() if block else procs[pid].poll()
            if r is None:
                return -1
            del procs[pid]
            return r

        @KILL
        def kill(pid):
            procs.pop(pid).kill()

        @PROGRESS
        def progress(f, s):
            pass

        @CANCEL
        def cancelled():
            return False

        lib.test_init.argtypes = [ct.c_char_p, SPAWN, WAIT, KILL]
        lib.test_init(str(resources).encode(), spawn, wait, kill)
        lib.gamebuild_set_shared_cache.argtypes = [ct.c_char_p]
        lib.gamebuild_set_shared_cache(str(shared_dir).encode())
        lib.gamebuild_run.argtypes = [ct.c_char_p, ct.POINTER(Options), ct.c_void_p, ct.c_size_t]
        lib.gamebuild_run.restype = ct.c_bool

        opts = Options(progress, 2, cancelled)
        why = ct.create_string_buffer(1024)

        def run_build(gdir):
            launched.clear()
            why.value = b''
            assert lib.gamebuild_run(str(gdir).encode(), ct.byref(opts), why, len(why)), why.value
            return [c for c in launched if '-c' in c]

        # 1. Violet first: compiles all 8 chunks + gamelib_entry = 9 compiles
        c1 = run_build(violet_dir)
        assert len(c1) == 9, f'expected 9 compiles for Violet, got {len(c1)}'
        assert '709BFD6611529864' in (violet_dir / 'lasgame.so.id').read_text()

        # 2. Scarlet second: reuses 7 common chunks, compiles ONLY gamelib_entry + main_001 = 2 compiles!
        c2 = run_build(scarlet_dir)
        assert len(c2) == 2, f'expected 2 compiles for Scarlet (7 reused), got {len(c2)}'
        assert '421C5411B487EB4D' in (scarlet_dir / 'lasgame.so.id').read_text()
        # Verify chunk compiles did NOT receive -DGAMELIB_ID
        chunk_cmds = [c for c in c2 if 'gamelib_entry' not in ' '.join(c)]
        assert len(chunk_cmds) == 1 and not any('-DGAMELIB_ID' in a for a in chunk_cmds[0])

        # 3. Third run (Scarlet again, or Violet): reuses all 8 chunks, compiles ONLY gamelib_entry = 1 compile!
        c3 = run_build(violet_dir)
        assert len(c3) == 1, f'expected 1 compile on repeat Violet build, got {len(c3)}'

        # 4. Corrupt one shared .o in cache/objects -> detected by SHA-256 and recompiled!
        env_dirs = list(shared_dir.iterdir())
        assert len(env_dirs) == 1
        any_o = next(env_dirs[0].glob('*.o'))
        any_o.write_bytes(b'corrupted')
        c4 = run_build(scarlet_dir)
        assert len(c4) == 2, f'expected 2 compiles after corrupting 1 shared .o, got {len(c4)}'

        # 5. Header change -> new env_hash, all 9 objects recompiled safely!
        (resources / 'runtime/cpu.h').write_text('/* changed ABI */\n')
        c5 = run_build(scarlet_dir)
        assert len(c5) == 9, f'expected 9 compiles after header change, got {len(c5)}'
        assert len(list(shared_dir.iterdir())) == 2
    print('ok   shared object cache: reuse, Build ID isolation, corruption recovery & header invalidation')


if __name__ == '__main__':
    test_identity_and_directory_resolution()
    test_shared_object_cache_across_games()
    print('all multi-game shared build checks passed')
