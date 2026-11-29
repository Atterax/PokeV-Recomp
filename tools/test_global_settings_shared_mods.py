"""Regression tests for v0.5.0 launcher & runtime architecture:
- Global settings persistence across Violet/Scarlet switches
- Shared mod library with per-game preferences (mods_violet_off, mods_scarlet_off)
- v0.4.0 larecomp.ini migration (missing per-game keys default to enabled for both)
- Independent Saves and Files paths/roots
- Launcher/Menu wiring invariants
"""
import os
from pathlib import Path
import platform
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


def test_settings_and_per_game_mods():
    c_src = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "settings.h"

/* Minimal stubs for symbols referenced by settings.c / cosmetics_seed.c */
bool g_game_is_la = false;
int g_enemy_colour_seed_val = 0;
void bind_settings_load(const char *k, const char *v) { (void)k; (void)v; }
void bind_settings_save(FILE *f) { (void)f; }
const char *rando_seed_dir(const char *name) { (void)name; return NULL; }

int main(int argc, char **argv) {
    const char *ini = getenv("LARECOMP_SETTINGS");
    assert(ini && *ini);
    assert(argc == 2);

    if (strcmp(argv[1], "migrate_and_save") == 0) {
        /* 1. v0.4.0 migration: ini without mods_violet_off / mods_scarlet_off */
        FILE *f = fopen(ini, "w");
        assert(f);
        fprintf(f,
            "fps60 = 1\n"
            "resolution = 4x\n"
            "volume = 0.65\n"
            "active_game = violet\n"
            "mods_off = GlobalDisabled\n"
            "mods_order = ModA|ModB|GlobalDisabled\n");
        fclose(f);

        settings_load();
        assert(g_settings.fps60 == 1);
        assert(g_settings.res_mode == 4);
        assert(g_settings.volume > 0.64f && g_settings.volume < 0.66f);
        assert(g_settings.active_game == ACTIVE_GAME_VIOLET);
        assert(g_settings.mods_violet_off[0] == '\0');
        assert(g_settings.mods_scarlet_off[0] == '\0');

        /* Existing mods enabled on both games unless in mods_off */
        assert(settings_mod_enabled_for(&g_settings, "ModA", "violet") == true);
        assert(settings_mod_enabled_for(&g_settings, "ModA", "scarlet") == true);
        assert(settings_mod_enabled_for(&g_settings, "ModB", "violet") == true);
        assert(settings_mod_enabled_for(&g_settings, "ModB", "scarlet") == true);
        assert(settings_mod_enabled_for(&g_settings, "GlobalDisabled", "violet") == false);
        assert(settings_mod_enabled_for(&g_settings, "GlobalDisabled", "scarlet") == false);

        /* 2. Per-game preferences + global settings persistence across active_game switch */
        snprintf(g_settings.mods_violet_off, sizeof g_settings.mods_violet_off, "ModB");
        snprintf(g_settings.mods_scarlet_off, sizeof g_settings.mods_scarlet_off, "ModA");
        g_settings.active_game = ACTIVE_GAME_SCARLET;
        settings_save();
        return 0;
    }

    if (strcmp(argv[1], "reload_verify") == 0) {
        settings_load();

        /* Global settings preserved across game switch */
        assert(g_settings.fps60 == 1);
        assert(g_settings.res_mode == 4);
        assert(g_settings.volume > 0.64f && g_settings.volume < 0.66f);
        assert(g_settings.active_game == ACTIVE_GAME_SCARLET);
        assert(strcmp(g_settings.mods_order, "ModA|ModB|GlobalDisabled") == 0);

        /* Per-game filtering */
        assert(settings_mod_enabled_for(&g_settings, "ModA", "violet") == true);
        assert(settings_mod_enabled_for(&g_settings, "ModA", "scarlet") == false);
        assert(settings_mod_enabled_for(&g_settings, "ModB", "violet") == false);
        assert(settings_mod_enabled_for(&g_settings, "ModB", "scarlet") == true);
        /* Global off overrides per-game */
        assert(settings_mod_enabled_for(&g_settings, "GlobalDisabled", "violet") == false);
        assert(settings_mod_enabled_for(&g_settings, "GlobalDisabled", "scarlet") == false);
        /* Null / unknown slot behaves safely */
        assert(settings_mod_enabled_for(&g_settings, "ModA", NULL) == true);
        assert(settings_mod_enabled_for(&g_settings, "ModB", NULL) == true);
        return 0;
    }
    return 1;
}
'''
    cc = os.environ.get('CC', shutil.which('clang') or shutil.which('gcc') or 'cc')
    sdl_cflags, sdl_ldflags = sdl3_flags()
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        src = tmp / 'test_settings.c'
        exe = tmp / 'test_settings'
        ini = tmp / 'larecomp.ini'
        src.write_text(c_src)
        math_flags = ['-lm'] if os.name != 'nt' else []
        subprocess.run(
            [cc, '-std=gnu11', '-Iruntime', *sdl_cflags,
             str(src), 'runtime/settings.c', 'runtime/cosmetic_colour.c', 'runtime/cosmetics_seed.c',
             '-o', str(exe), *sdl_ldflags, *math_flags],
            cwd=ROOT, check=True,
        )
        env = dict(os.environ, LARECOMP_SETTINGS=str(ini))
        subprocess.run([str(exe), 'migrate_and_save'], env=env, check=True)
        subprocess.run([str(exe), 'reload_verify'], env=env, check=True)


def test_independent_save_roots_and_files_paths():
    c_src = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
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

int main(void) {
    char tmp[] = "/tmp/pokev_saves_files_XXXXXX";
    assert(mkdtemp(tmp));
    char root_v[512], root_s[512], save_v[512], save_s[512];
    const uint8_t v_id[8] = {0x70, 0x9b, 0xfd, 0x66, 0x11, 0x52, 0x98, 0x64};
    const uint8_t s_id[8] = {0x42, 0x1c, 0x54, 0x11, 0xb4, 0x87, 0xeb, 0x4d};

    snprintf(root_v, sizeof root_v, "%s/games", tmp);
    mkdir(root_v, 0755);
    snprintf(root_v, sizeof root_v, "%s/games/violet", tmp);
    snprintf(root_s, sizeof root_s, "%s/games/scarlet", tmp);
    put_main(root_v, v_id);
    put_main(root_s, s_id);

    const GameIdentity *gv = game_identity_for_dir(root_v);
    const GameIdentity *gs = game_identity_for_dir(root_s);
    assert(gv && strcmp(gv->slot, "violet") == 0);
    assert(gs && strcmp(gs->slot, "scarlet") == 0);

    assert(game_identity_save_root(gv, save_v, sizeof save_v));
    assert(game_identity_save_root(gs, save_s, sizeof save_s));
    assert(strcmp(save_v, "save") == 0);
    assert(strcmp(save_s, "save/scarlet") == 0);
    assert(strcmp(save_v, save_s) != 0);
    return 0;
}
'''
    cc = os.environ.get('CC', shutil.which('clang') or shutil.which('gcc') or 'cc')
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        src = tmp / 'test_paths.c'
        exe = tmp / 'test_paths'
        src.write_text(c_src)
        subprocess.run([cc, '-std=gnu11', '-Iruntime', str(src), '-o', str(exe)], cwd=ROOT, check=True)
        subprocess.run([str(exe)], check=True)


def test_launcher_and_menu_wiring():
    launcher = (ROOT / 'runtime/ui/launcher.mm').read_text()
    menu = (ROOT / 'runtime/ui/menu.mm').read_text()
    fs_c = (ROOT / 'runtime/services/fs.c').read_text()
    main_c = (ROOT / 'runtime/main.c').read_text()

    # Independent tabs & selectors
    for needle in [
        'TAB_FILES',
        'saves_slot_name()',
        'files_slot_name()',
        'save_root_for_slot',
        'mods_violet_off',
        'mods_scarlet_off',
        'menu_tabs_draw(sc, g_font_small, g_font_menu, false, NULL)',
    ]:
        assert needle in launcher, f'missing {needle!r} in launcher.mm'

    # Global Settings in menu.mm must not show in-game Quit when prelaunch is NULL
    assert 'if (ids[i] != 9 || in_game)' in menu
    assert 'prelaunch_tab(' not in launcher

    # Runtime fs.c per-game mod filtering and main.c wiring
    assert 'fs_set_game_slot' in fs_c
    assert 'settings_mod_enabled_for(&g_settings, e->d_name, g_game_slot)' in fs_c
    assert 'fs_set_game_slot(gid && gid->slot ? gid->slot : "violet")' in main_c


if __name__ == '__main__':
    test_settings_and_per_game_mods()
    test_independent_save_roots_and_files_paths()
    test_launcher_and_menu_wiring()
    print('test_global_settings_shared_mods: OK')
