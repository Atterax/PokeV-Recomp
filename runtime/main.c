// PokeV-Recomp entry: load modules, set up the kernel, run nn::init::Start on the main thread.
#include <SDL3/SDL.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "game_addresses.h"
#include "gamelib.h"
#include "paths.h"
#include "game_identity.h"
#include "settings.h"
#include "hle.h"
#include "kernel.h"
#include "rando.h"
#include "platform.h"
#include "gamebuild.h"  // (gamelib_old_cpu)
#include <stdio.h>
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

const char *g_romfs_dir;

// The player's machine at the top of the log: what a slow or broken run report needs first (the CPU runs the
// recompiled game code; the GPU line comes from runtime/nvn/vulkan/device.c). No user or machine names, no paths.
static void cpu_name(char *buf, size_t size) {
    snprintf(buf, size, "unknown CPU");
#if defined(__x86_64__) || defined(__i386__)
    unsigned r[12], top = __get_cpuid_max(0x80000000, NULL);
    if (top >= 0x80000004) {
        for (unsigned i = 0; i < 3; i++) __get_cpuid(0x80000002 + i, &r[4 * i], &r[4 * i + 1], &r[4 * i + 2], &r[4 * i + 3]);
        char s[49];
        memcpy(s, r, 48);
        s[48] = 0;
        char *p = s;
        while (*p == ' ') p++;
        snprintf(buf, size, "%s", p);
    }
#elif defined(__APPLE__)
    size_t n = size;
    if (sysctlbyname("machdep.cpu.brand_string", buf, &n, NULL, 0) != 0) snprintf(buf, size, "Apple CPU");
#else
    FILE *f = fopen("/proc/cpuinfo", "r");
    char line[256];
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "model name", 10) || !strncmp(line, "Model", 5)) {
            char *v = strchr(line, ':');
            if (v) { v += 1 + (v[1] == ' '); v[strcspn(v, "\n")] = 0; snprintf(buf, size, "%s", v); break; }
        }
    if (f) fclose(f);
#endif
}
// The last session's log, kept in logs/sessions/ under the time it ended (play-YYYY-MM-DD_HH-MM-SS.log), before
// logs/play.log is reused: play.log and play-anterior.log alone left only two sessions to compare performance over
// (fps, slow frames, memory growth). The oldest go past LARECOMP_LOG_SESSIONS (default 20; 0: none kept).
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void log_keep_sessions(void) {
    const char *e = getenv("LARECOMP_LOG_SESSIONS");
    int keep = e ? atoi(e) : 20;
    SDL_PathInfo pi;
    if (keep <= 0 || !SDL_GetPathInfo("logs/play.log", &pi) || pi.size == 0) return;
    SDL_CreateDirectory("logs/sessions");
    time_t t = (time_t)SDL_NS_TO_SECONDS(pi.modify_time);
    struct tm tm;
    if (!localtime_r(&t, &tm)) return;
    char dst[96];
    strftime(dst, sizeof dst, "logs/sessions/play-%Y-%m-%d_%H-%M-%S.log", &tm);
    if (!SDL_CopyFile("logs/play.log", dst)) return;
    int n = 0;
    char **all = SDL_GlobDirectory("logs/sessions", "play-*.log", 0, &n);
    if (!all) return;
    qsort(all, (size_t)n, sizeof *all, cmp_str);  // (the names sort by time)
    for (int i = 0; i + keep < n; i++) {
        char p[300];
        snprintf(p, sizeof p, "logs/sessions/%s", all[i]);
        SDL_RemovePath(p);
    }
    SDL_free(all);
}

static void log_system(void) {
    extern const char *rt_version(void);  // runtime/ui/launcher.mm
    char cpu[128], os[160];
    cpu_name(cpu, sizeof cpu);
    plat_os_name(os, sizeof os);
    char feat[96] = "";
#if defined(__x86_64__)
    snprintf(feat, sizeof feat, ", AVX2 %s FMA %s BMI2 %s -> game code for x86-64-%s",
             __builtin_cpu_supports("avx2") ? "yes" : "no", __builtin_cpu_supports("fma") ? "yes" : "no",
             __builtin_cpu_supports("bmi2") ? "yes" : "no", gamelib_old_cpu() ? "v2" : "v3");
#endif
    LOG("[system] PokeV-Recomp %s | %s | CPU: %s (%d threads%s) | RAM %d GB\n", rt_version(), os, cpu,
        SDL_GetNumLogicalCPUCores(), feat, (SDL_GetSystemRAM() + 512) / 1024);
#ifdef _WIN32
    plat_run_begin();
#endif
}

// rtld normally passes these to nn::init::Start: run every module's init/fini arrays.
static void run_array(Cpu *c, uint64_t arr, uint64_t size) {
    for (uint64_t i = 0; i < size / 8; i++) {
        uint64_t fn = ((uint64_t *)arr)[i];
        if (fn) guest_call(c, fn);
    }
}

// nn::init::Start calls x2 right after nnosInitialize and x3 after nninitStartup, just before
// nnMain: SDK constructors run early, the game's run once nninitStartup has set up its heap.
// rtld runs a module's DT_INIT, which registers it (and its TLS template) with musl via
// __nnmusl_init_dso and then runs its init_array; fall back to the array if there is no DT_INIT.
static void module_init(Cpu *c, Module *m) {
    LOG("init %s (DT_INIT %llx, %llu init_array entries)\n", m->name, m->init, m->init_array_sz / 8);
    if (m->init) guest_call(c, m->init);
    else run_array(c, m->init_array, m->init_array_sz);
}

static void rtld_init_sdk(Cpu *c) { module_init(c, &g_modules[1]); }
static void rtld_init_main(Cpu *c) {  // (the subsdkN first: main depends on them)
    for (int i = 2; i < g_nmodules; i++) module_init(c, &g_modules[i]);
    module_init(c, &g_modules[0]);
}
static void rtld_fini(Cpu *c) { (void)c; LOG("nnMain returned\n"); }

// Claim the guest address range before anything else can map there. The host allocator places
// regions at random addresses in the same window; on a collision, re-exec for a fresh layout.
// LARECOMP_REEXEC_FORCE=1 (test): the first process skips the reservation once and starts again, as when the range is
// taken (the new process has LARECOMP_REEXEC set and reserves normally).
#define REEXEC_FORCED "forced by LARECOMP_REEXEC_FORCE"
__attribute__((constructor(101))) static void reserve_guest_space(void) {
    const char *force = getenv("LARECOMP_REEXEC_FORCE");
    bool forced = force && *force && strcmp(force, "0") && !getenv("LARECOMP_REEXEC");
    if (forced) setenv("LARECOMP_REEXEC_WHY", REEXEC_FORCED, 1);
    else if (plat_reserve_guest(GUEST_LO, GUEST_HI)) return;
    else setenv("LARECOMP_REEXEC_WHY", "", 0);  // (the platform may have said what holds the range; else nothing more)
    const char *tries = getenv("LARECOMP_REEXEC");
    int n = tries ? atoi(tries) : 0;
    if (n >= 20) {
        fprintf(stderr, "FATAL: guest address range %llx-%llx is not free\n", GUEST_LO, GUEST_HI);
        exit(1);
    }
    char buf[16];
    snprintf(buf, sizeof buf, "%d", n + 1);
    setenv("LARECOMP_REEXEC", buf, 1);
    plat_exec(NULL);
    perror("re-exec");
    exit(1);
}

// ------------------------------------------------------------------ boot / in-place reboot
// Switching seeds (or vanilla) and going back to the start screen reboot the game inside this process: the window,
// GPU device, settings and shader caches stay. rt_request_reboot (menu, any thread) makes ui_run return on the
// main thread, which then: stops every guest thread (kernel_stop_threads: each unwinds at its next svc / HLE call /
// wait), resets the renderer (textures, address-keyed caches) and all per-boot host state (RT_ON_RESET hooks:
// services, HLE features, seed data, audio), empties the kernel, wipes guest memory, and boots again.
static _Atomic int g_reboot;
void rt_request_reboot(int kind) {
    LOG("[reboot] requested (%s)\n", kind == RT_REBOOT_TITLE ? "start screen" : "boot");
    g_reboot = kind;
}
int rt_reboot_requested(void) { return g_reboot; }

// LARECOMP_REBOOT_AT=<frame>:<seed | vanilla | title>[,...] (test): at that presented frame, switch to the seed /
// vanilla in place, or go back to the start screen (with LARECOMP_LAUNCHER_AUTOPLAY it plays the saved choice).
// Frames count on across reboots. Called by the presenter every frame.
void reboot_test_frame(uint64_t frame) {
    static const char *next;
    static int init;
    if (!init) { init = 1; next = getenv("LARECOMP_REBOOT_AT"); }
    long at;
    char what[128];
    if (!next || !*next || sscanf(next, "%ld:%127[^,]", &at, what) != 2 || (long)frame < at) return;
    next = strchr(next, ',');
    if (next) next++;
    if (!strcmp(what, "title")) { rt_request_reboot(RT_REBOOT_TITLE); return; }
    // (a test run: the next boot's seed without saving it - larecomp.ini is the player's choice)
    strlcpy(g_settings.rando_seed, strcmp(what, "vanilla") ? what : "", sizeof g_settings.rando_seed);
    unsetenv("LARECOMP_RANDO_SEED");
    rt_request_reboot(RT_REBOOT_GAME);
}

#ifdef __APPLE__
extern const ResetFn __start_resets[] __asm__("section$start$__DATA$__rt_reset");
extern const ResetFn __stop_resets[] __asm__("section$end$__DATA$__rt_reset");
#elif defined(__linux__)
extern const ResetFn __start_resets[], __stop_resets[];  // (ELF: defined by the linker)
#else
// PE/COFF: .rst$a < .rst$m (entries, hle.h) < .rst$z (the linker sorts by the text after '$')
__attribute__((section(".rst$a"), used)) static const ResetFn __start_resets[1];
__attribute__((section(".rst$z"), used)) static const ResetFn __stop_resets[1];
#endif

void backend_reset(void);             // renderer: GPU idle, game textures and address-keyed caches dropped
void backend_guest_memory_reset(void);  // renderer: guest memory was replaced (re-wrap the heap)
void backend_clear_window(void);      // a black frame while the game is down
void backend_quit(void);              // quitting: the render thread stopped, the GPU idle, caches kept (before exit())

static void reboot_idle(void) {  // (main thread, while guest threads stop) keep the window alive
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_QUIT) { LOG("window closed\n"); backend_quit(); exit(0); }
}

static void teardown(void) {
    uint64_t t0 = plat_now_ns();
    kernel_stop_threads(reboot_idle);
    backend_clear_window();
    backend_reset();
    const ResetFn *start = __start_resets, *stop = __stop_resets;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    int n = 0;
    for (const ResetFn *p = start; p < stop; p++)
        if (*p) { (*p)(); n++; }
    kernel_reset();
    __atomic_store_n(&g_am_terminate_result, 0xFFFFFFFFu, __ATOMIC_RELAXED);  // (the next boot is a new process image for a report)
    if (!plat_reset_guest(GUEST_LO, GUEST_HI)) FATAL("cannot reset guest memory\n");
    backend_guest_memory_reset();
    g_nmodules = 0;
    g_reboot = RT_REBOOT_NONE;
    LOG("[reboot] game torn down in %llums (%d reset hooks)\n", (unsigned long long)((plat_now_ns() - t0) / 1000000), n);
}

static void boot(const char *root) {
    char exefs[1024], romfs[1024], npdm_path[1024];
    snprintf(exefs, sizeof exefs, "%s/exefs", root);
    snprintf(romfs, sizeof romfs, "%s/romfs", root);
    snprintf(npdm_path, sizeof npdm_path, "%s/main.npdm", exefs);
    if (!g_romfs_dir) g_romfs_dir = strdup(romfs);

#ifdef __linux__
    {   // the window and graphics device first (normally made by the start screen or ui_run), so the guest heap can be
        // the driver's memory before any game thread runs (runtime/nvn/vulkan/exec.c backend_guest_heap_prepare)
        extern void ui_window_init(void);
        extern void backend_guest_heap_prepare(void);
        ui_window_init();
        backend_guest_heap_prepare();
    }
#endif
    char why[512];
    if (!game_version_select(root, why, sizeof why)) FATAL("%s\n", why);  // (the address table: game_addresses.h)
    {
        extern void fs_set_save_root(const char *dir);
        extern void fs_set_game_slot(const char *slot);
        char save_root[128];
        const GameIdentity *gid = game_identity_for_dir(root);
        fs_set_save_root(game_identity_save_root(gid, save_root, sizeof save_root));
        fs_set_game_slot(gid && gid->slot ? gid->slot : "violet");
        if (gid) LOG("[main] game: %s %s (save root: %s)\n", gid->game, gid->version, save_root);
        // (the tv claim of LARECOMP_NEXTENDO_EXPERIMENT's candidate tokens: the version this build id is, not a guess)
        extern void nxe_set_title_version(const char *v);
        nxe_set_title_version(gid ? gid->version : NULL);
        extern void nxe_set_title_slot(const char *slot);
        nxe_set_title_slot(gid ? gid->slot : NULL);  // (npln-reference: app_id for Scarlet only)
    }
    if (!gamelib_load(root, why, sizeof why)) FATAL("%s\n", why);
    loader_load(exefs);
    rando_boot();  // the chosen seed's data patches go into the freshly loaded module
    { extern void settings_load(void); settings_load(); }
    {
        const char *rl_mode = getenv("RECOMPLAUNCHER_MODE");
        if (rl_mode && !strcmp(rl_mode, "bigpicture")) g_settings.fullscreen = true;
    }
    kernel_init();
    dispatch_init();
    { extern void ngr_install_getenv_hook(void); ngr_install_getenv_hook(); }  // (npln-reference only: gRPC's roots)
    { extern void rt_sv_anim_boot(void); rt_sv_anim_boot(); }  // (hle/npc_detail.c: F1 > Far animation)
    { extern void rt_fmt_boot(void); rt_fmt_boot(); }  // (hle/fmt.c: nn::util::SNPrintf on the host)

    uint32_t stack_size = 0x100000;
    int prio = 44;
    FILE *f = fopen(npdm_path, "rb");
    if (f) {
        uint8_t meta[0x80];
        if (fread(meta, 1, sizeof meta, f) == sizeof meta && !memcmp(meta, "META", 4)) {
            prio = meta[0xE];
            stack_size = *(uint32_t *)(meta + 0x1C);
            g_system_resource_size = *(uint32_t *)(meta + 0x14);
            uint8_t aci0[0x18];  // the program ID: ACI0 (offset at META+0x70) +0x10
            if (!fseek(f, *(uint32_t *)(meta + 0x70), SEEK_SET) && fread(aci0, 1, sizeof aci0, f) == sizeof aci0 &&
                !memcmp(aci0, "ACI0", 4))
                g_program_id = *(uint64_t *)(aci0 + 0x10);
        }
        fclose(f);
    }
    g_game_is_la = g_program_id == 0x01006BB00C6F0000ull;
    if (!g_game_is_la) LOG("not Link's Awakening: its game hooks are off\n");
    { extern void bcat_set_title_id(uint64_t program_id); bcat_set_title_id(g_program_id); }
    LOG("main thread: prio %d, stack 0x%x, program 0x%016llx\n", prio, stack_size, (unsigned long long)g_program_id);

    // nn::init::Start(thread_handle, args_region, init_sdk, init_main); newer SDKs (19: Pokémon Legends Z-A) add a
    // third callback, run after nnMain returns (the modules' finalizers: nothing to do here)
    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (!start) start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_");
    if (!start) FATAL("nn::init::Start not found\n");
    uint64_t init_fn = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t fini_fn = hle_register("<rtld_init_main>", rtld_init_main);
    uint64_t exit_fn = hle_register("<rtld_fini>", rtld_fini);
    KThread *t = kernel_create_main_thread(start, stack_size, prio);
    kernel_run_main(t, t->handle, 0, init_fn, fini_fn, exit_fn);
}

// The log's first line after the log's own: this build and the machine, for bug reports. Nothing that identifies the
// player (platform.h plat_system_info). Once per session: a restart of this process (the start screen re-executing
// itself for the game) appends to the same log and inherits LASRECOMP_INFO_LOGGED.
static void log_startup_info(void) {
    if (getenv("LASRECOMP_INFO_LOGGED")) return;
    setenv("LASRECOMP_INFO_LOGGED", "1", 1);
    extern const char *larecomp_version(void);  // runtime/ui/launcher.mm
    PlatSysInfo si = {0};
    plat_system_info(&si);
    char cores[96] = "";
    if (si.cores > 0) {
        int n = snprintf(cores, sizeof cores, " %d cores", si.cores);
        if (si.cores_detail[0]) n += snprintf(cores + n, sizeof cores - n, " (%s)", si.cores_detail);
        if (si.threads > si.cores) snprintf(cores + n, sizeof cores - n, " / %d threads", si.threads);
    } else if (si.threads > 0) snprintf(cores, sizeof cores, " %d threads", si.threads);
    unsigned long long tenths = (si.ram * 10 + (1ull << 29)) >> 30;  // (GB to a tenth; whole when it is: 64 GB, 14.5 GB)
    char ram[32] = "RAM unknown";
    if (si.ram && tenths % 10) snprintf(ram, sizeof ram, "%llu.%llu GB RAM", tenths / 10, tenths % 10);
    else if (si.ram) snprintf(ram, sizeof ram, "%llu GB RAM", tenths / 10);
    fprintf(stderr, "[info] PokeV-Recomp %s, %s, %s%s, %s%s%s\n", larecomp_version(), si.os[0] ? si.os : "unknown OS",
            si.cpu[0] ? si.cpu : "unknown CPU", cores, ram, si.package ? ", " : "", si.package ? si.package : "");
}

static const char *resolve_cli_path(const char *p, char *buf, size_t n) {
    if (!p || !*p) return NULL;
#ifdef PATH_MAX
    char tmp[PATH_MAX];
#else
    char tmp[4096];
#endif
    if (realpath(p, tmp)) {
        snprintf(buf, n, "%s", tmp);
        return buf;
    }
    snprintf(buf, n, "%s", p);
    return buf;
}

static bool take_flag_value(int argc, char **argv, int *idx, const char *name, const char **out) {
    size_t n = strlen(name);
    if (!strncmp(argv[*idx], name, n) && argv[*idx][n] == '=') {
        *out = argv[*idx] + n + 1;
        return true;
    }
    if (!strcmp(argv[*idx], name) && *idx + 1 < argc) {
        *out = argv[++(*idx)];
        return true;
    }
    return false;
}

int main(int argc, char **argv) {
    plat_init();
    log_startup_info();
    if (getenv("LARECOMP_REEXEC")) {  // (reserve_guest_space started this process again)
        const char *why = getenv("LARECOMP_REEXEC_WHY"), *n = getenv("LARECOMP_REEXEC");
        if (!why) LOG("[boot] started again (try %s) (LARECOMP_REEXEC set by the caller)\n", n);
        else if (!strcmp(why, REEXEC_FORCED)) LOG("[boot] started again (try %s): %s\n", n, why);
        else LOG("[boot] started again (try %s): the guest address range was in use%s%s\n", n, *why ? ": " : "", why);
    }
#ifdef _WIN32
    setvbuf(stderr, NULL, _IONBF, 0);  // the Windows CRT treats _IOLBF as full buffering
#else
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    const char *root = "extracted";  // (in the data root)
    bool explicit_root = false;
    const char *cli_game_slot = NULL;
    // LARECOMP_NO_LAUNCHER=1 (tools/game_slot.sh sets it for every test run): never the start screen - it can
    // delete game files, and a test's extracted/ may be a link to someone else's. Where it would come up (a forced
    // start screen, "Title screen" in game) the app exits instead. =0: off (start screen tests, scratch data root).
    const char *nl = getenv("LARECOMP_NO_LAUNCHER");
    bool no_launcher = nl && *nl && strcmp(nl, "0");
    bool skip_launcher = no_launcher || getenv("LARECOMP_INPUT");  // tests boot straight in
    if (getenv("LARECOMP_FORCE_LAUNCHER")) skip_launcher = false;  // (test: the start screen, then the scripted input)
#define MAX_PREP_DLCS 32
    static char arg_root[1024], prep_game_buf[1024], prep_upd_buf[1024], prep_keys_buf[1024], prep_tkeys_buf[1024];
    static char prep_dlc_bufs[MAX_PREP_DLCS][1024];
    bool prepare = false;
    const char *prep_game = NULL, *prep_upd = NULL, *prep_keys = NULL, *prep_tkeys = NULL, *v = NULL;
    const char *prep_dlcs[MAX_PREP_DLCS] = {0};
    int prep_dlc_count = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--play")) skip_launcher = true;
        else if (!strcmp(argv[i], "--prepare")) prepare = true;
        else if (take_flag_value(argc, argv, &i, "--game", &v))
            prep_game = resolve_cli_path(v, prep_game_buf, sizeof prep_game_buf);
        else if (take_flag_value(argc, argv, &i, "--update", &v))
            prep_upd = resolve_cli_path(v, prep_upd_buf, sizeof prep_upd_buf);
        else if (!strcmp(argv[i], "--dlc") || !strncmp(argv[i], "--dlc=", 6)) {
            if (!strcmp(argv[i], "--dlc")) {
                if (i + 1 >= argc || !argv[i + 1][0]) {
                    fprintf(stderr, "Missing path after --dlc.\n");
                    return 1;
                }
                v = argv[++i];
            } else {
                v = argv[i] + 6;
                if (!*v) {
                    fprintf(stderr, "Missing path in --dlc=.\n");
                    return 1;
                }
            }
            if (prep_dlc_count >= MAX_PREP_DLCS) {
                fprintf(stderr, "Too many --dlc arguments (max %d).\n", MAX_PREP_DLCS);
                return 1;
            }
            const char *resolved = resolve_cli_path(v, prep_dlc_bufs[prep_dlc_count], sizeof prep_dlc_bufs[prep_dlc_count]);
            if (resolved) prep_dlcs[prep_dlc_count++] = resolved;
        }
        else if (take_flag_value(argc, argv, &i, "--keys", &v))
            prep_keys = resolve_cli_path(v, prep_keys_buf, sizeof prep_keys_buf);
        else if (take_flag_value(argc, argv, &i, "--title-keys", &v))
            prep_tkeys = resolve_cli_path(v, prep_tkeys_buf, sizeof prep_tkeys_buf);
        else if (take_flag_value(argc, argv, &i, "--game-slot", &cli_game_slot)) {}
        else if (take_flag_value(argc, argv, &i, "--data", &v)) {
#ifdef _WIN32
            _putenv_s("LARECOMP_DATA_ROOT", v);
#else
            setenv("LARECOMP_DATA_ROOT", v, 1);
#endif
        }
        else if (argv[i][0] != '-' && !realpath(argv[i], arg_root)) { root = argv[i]; explicit_root = true; }  // (relative to where we started)
        else if (argv[i][0] != '-') { root = arg_root; explicit_root = true; }
    }
    rt_paths_init();  // the data root becomes the working directory (runtime/paths.h)
    static char resolved_root[1024];
    if (!explicit_root) {
        if (prepare) {
            if (cli_game_slot) {
                game_identity_resolve_dir(cli_game_slot, resolved_root, sizeof resolved_root);
                root = resolved_root;
            }
        } else {
            settings_load();
            const char *slot = game_identity_active_slot(g_settings.active_game, cli_game_slot);
            game_identity_resolve_dir(slot, resolved_root, sizeof resolved_root);
            root = resolved_root;
        }
    }
    if (prepare) {
        extern int launcher_prepare(const char *root, const char *game_path, const char *update_path,
                                    const char *const *dlc_paths, int dlc_count,
                                    const char *keys_path, const char *title_keys_path);
        return launcher_prepare(root, prep_game, prep_upd, prep_dlcs, prep_dlc_count, prep_keys, prep_tkeys);
    }
    {   // Pokémon Violet 4.0.0 (runtime/game_identity.h; until v0.0.24 this list was Z-A's and Arceus's builds, copied
        // over, and Violet's own wasn't in it): the start screen sets its files up from the player's packages
        // (zaimport). Started without a log redirect (a double click): the log goes to logs/play.log (the previous one:
        // logs/play-anterior.log).
        char mp[1100];
        uint8_t id[8] = {0};
        snprintf(mp, sizeof mp, "%s/exefs/main", root);
        if (game_identity_read(mp, id) && game_identity_supported(id)) {
            // (the start screen is ZA Recomp's own since v0.1.9: shown on every start, set up or not - Play,
            // Mods, Saves; --play still goes straight into the game)
#ifdef _WIN32
            extern int rt_stderr_is_console(void);
            if (rt_stderr_is_console()) {
                SDL_CreateDirectory("logs");
                log_keep_sessions();  // (logs/sessions/: the last 20 sessions' logs, for following performance over time)
                remove("logs/play-anterior.log");
                rename("logs/play.log", "logs/play-anterior.log");
                if (freopen("logs/play.log", "w", stderr)) {
                    setvbuf(stderr, NULL, _IONBF, 0);
                    extern void rt_log_moved(const char *path);
                    rt_log_moved("logs/play.log");  // (the crash dialog's "Log file:")
                }
            }
#endif
            // the button icons, if this copy never got them (set up before they existed): made aside for the next
            // start (runtime/ui/launcher.mm; not in scripted runs, which compare pictures)
            extern void launcher_prompts_kick(const char *root);
            if (skip_launcher && !getenv("LARECOMP_INPUT") && !getenv("LARECOMP_HOST_INPUT"))
                launcher_prompts_kick(root);
        }
    }
    log_system();
    char active_root[1024];
    snprintf(active_root, sizeof active_root, "%s", root);
    for (bool title = !skip_launcher;;) {
        if (title && no_launcher) {
            fprintf(stderr, "[main] LARECOMP_NO_LAUNCHER is set: not showing the start screen - exiting\n");
            exit(3);
        }
        if (title) {  // start screen (runtime/ui/launcher.mm): game files setup, seed choice, settings
            extern void launcher_run(char *root, size_t root_cap);
            launcher_run(active_root, sizeof active_root);
        }
        // the start screen's Nextendo session (PID, username, game token; never the OAuth tokens) to acc:u0, in
        // memory: the launcher and the game are this one process. Online off (net_enabled = 0): nothing is handed
        // over and no Nextendo request is made, but the refresher is installed so acc pulls the session itself if
        // online is on by the time the game asks (runtime/services/nextendo_auth.h). Logs a generic status line only.
        {
            extern int nextendo_auth_publish_to_runtime(void);
            extern void nextendo_auth_attach_runtime(void);
            extern void nextendo_auth_log_status(const char *where);
            extern void nextendo_id_token_clear(void);
            extern bool net_is_enabled(void);
            bool online = net_is_enabled();
            nextendo_auth_log_status(online ? "start screen closed (online on)" : "start screen closed (online off)");
            if (online) nextendo_auth_publish_to_runtime();
            else nextendo_id_token_clear(), nextendo_auth_attach_runtime();
        }
        boot(active_root);
        int kind = ui_run();  // window and input on the main thread; returns when a reboot is requested
        teardown();
        title = kind == RT_REBOOT_TITLE;
    }
}
