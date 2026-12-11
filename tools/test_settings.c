// Exercise the actual parser/resolver/save path with isolated configuration files.
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "settings.h"

bool bind_settings_load(const char *key, const char *val) { (void)key; (void)val; return false; }
void bind_settings_save(FILE *file) { (void)file; }

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "upscaler-auto")) {  // "upscaler = auto" / no upscaler line: the GPU's default
        settings_load();
        assert(g_settings.upscaler_auto);
        settings_resolve_defaults(true);
        assert(g_settings.upscaler == UPSCALE_BILINEAR && g_default_upscaler == UPSCALE_BILINEAR);
        settings_resolve_defaults(false);
        assert(g_settings.upscaler == UPSCALE_SHARP);
        settings_save();  // (still "auto")
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "res-auto")) {  // "resolution = auto" / none: Match display on every GPU (Dynamic is no default yet)
        settings_load();
        assert(g_settings.res_auto);
        settings_resolve_defaults(true);
        assert(g_settings.res_mode == RES_MATCH && g_default_res_mode == RES_MATCH && g_gpu_integrated);
        settings_resolve_defaults(false);
        assert(g_settings.res_mode == RES_MATCH && !g_gpu_integrated);
        settings_save();  // (still "auto")
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "res-chosen")) {  // a saved resolution is kept on an integrated GPU
        settings_load();
        assert(!g_settings.res_auto);
        int mode = g_settings.res_mode;
        settings_resolve_defaults(true);
        assert(g_settings.res_mode == mode);
        settings_save();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "upscaler-chosen")) {  // a choice is kept on an integrated GPU
        settings_load();
        assert(!g_settings.upscaler_auto);
        settings_resolve_defaults(true);
        assert(g_settings.upscaler == UPSCALE_SHARP);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "colours")) {  // Cosmetics colour rows: palette names, #RRGGBB, older names
        settings_load();
        assert(g_settings.tunic.pick == 3);                                          // Yellow (older tunic) -> Gold
        assert(g_settings.hearts.pick == 9);                                         // Pink
        assert(g_settings.hair.pick == COL_CUSTOM && g_settings.hair.rgb == 0x12AB34);
        assert(g_settings.shield.pick == COL_DEFAULT);                               // unknown -> Default
        assert(g_settings.skin.pick == COL_RANDOM);
        settings_save();
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "rando-options")) {  // the New seed options (an opaque seed ID), kept as saved
        settings_load();
        assert(!strcmp(g_settings.rando_options, argv[2]));
        settings_save();
        return 0;
    }
    if (argc == 8 && !strcmp(argv[1], "world")) {  // World detail's parts: far objects, land, models, trees, buildings; world_detail
        settings_load();
        for (int i = 0; i < 5; i++) {
            if (g_settings.world_parts[i] != atoi(argv[2 + i]))
                fprintf(stderr, "part %d: %d, not %s\n", i, g_settings.world_parts[i], argv[2 + i]);
            assert(g_settings.world_parts[i] == atoi(argv[2 + i]));
        }
        assert(g_settings.world_detail == atoi(argv[7]));
        settings_save();
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "net-toggle")) {  // Nextendo Online (BETA) opt-in persistence: default 0, on/off roundtrip
        settings_load();
        assert(g_settings.net_enabled == (atoi(argv[2]) != 0));
        g_settings.net_enabled = (atoi(argv[3]) != 0);
        settings_save();
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "shiny-toggles")) {  // Shiny Cheats' runtime options: independent, default off
        settings_load();
        int want = atoi(argv[2]), set = atoi(argv[3]);  // bit 0 Higher Shiny Rate, bit 1 Tera Raid Shiny Cheat
        assert(g_settings.sv_higher_shiny_rate == ((want & 1) != 0));
        assert(g_settings.sv_tera_raid_shiny == ((want & 2) != 0));
        g_settings.sv_higher_shiny_rate = (set & 1) != 0;
        g_settings.sv_tera_raid_shiny = (set & 2) != 0;
        settings_save();
        return 0;
    }
    assert(argc == 3);
    settings_load();
    assert(!g_settings.upscaler_auto);
    assert(!strcmp(settings_language(), argv[1]));
    assert(!strcmp(g_settings.rando_seed, argv[2]));
    assert(g_settings.aspect == ASPECT_ORIGINAL);
    assert(g_settings.upscaler == UPSCALE_BILINEAR);
    assert(g_settings.prompts == PROMPTS_XBOX);
    assert(g_settings.volume == 1.25f);
    settings_save();
    return 0;
}
