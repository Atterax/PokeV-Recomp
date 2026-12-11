// Start screen, shown before the game boots (user 2026-10-08, styled after Dusklight's launcher): PLAY (with
// ‹ Vanilla / seed › picker), SETTINGS, QUIT, game-files status at the lower left. Nothing of the game ships with
// LAS Recomp: on first launch the user picks the folder with their own game files (v1.0.0), we check the main
// module's build id, copy the files and build the game's data image; PLAY stays disabled until that worked. The background is a frame of the game's own title movie (from the user's files) once extracted.
//
// Skipped with --play, LARECOMP_NO_LAUNCHER=1, or any scripted test run (LARECOMP_INPUT): tests boot straight in.
// The in-game menu's "Title screen" comes back here without leaving the process (runtime/main.c reboots the game).
#ifdef __APPLE__
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <atomic>

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner)
#include "option_rows.h"
#include "osk.h"
#include "pad_nav.h"
#include "updater.h"
#include "../services/nextendo_auth.h"
#include "../services/net_common.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
#endif
#include "imgui_impl_sdl3.h"

extern "C" {
#include "platform.h"
#include "paths.h"
#include "path_overlap.h"
#include "game_identity.h"
#include "build_cache.h"
#include "gamebuild.h"
#include "gamelib.h"
#include "romfs_build.h"
#include "settings.h"
#include "input_bind.h"
#include "xbox_attack_layout.h"
#include "../nvn/hd_read.h"  // (hd_pack_check: the pack's texture hash)
#include "../nvn/tex_hash.h"
bool controls_ui_took_back(void);  // ui/controls_ui.mm: B went back a step on Configure inputs
void input_mouse_release(SDL_Window *w);   // runtime/hle/input.c
void ui_window_init(void);
SDL_Window *ui_window(void);
#ifdef __APPLE__
void *ui_metal_layer(void);
void *ui_metal_device(void);
#else
// runtime/nvn/vulkan: window frames and ImGui plumbing
bool vk_frame_begin(const float clear[4]);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
bool vk_imgui_backend_init(void);
void vk_imgui_backend_shutdown(void);
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
#endif
}
#ifdef __APPLE__
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

// (test) BGRA texture -> PNG (the game renderer's saver isn't up yet before the game boots)
static void save_png(id<MTLTexture> tex, const char *path) {
    size_t w = tex.width, h = tex.height;
    std::vector<uint8_t> px(w * h * 4);
    [tex getBytes:px.data() bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs,
                                             kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
    if (dest) {  // (NULL when the file can't be created, e.g. its folder isn't there: CFRelease(NULL) traps)
        CGImageDestinationAddImage(dest, img, NULL);
        CGImageDestinationFinalize(dest);
        CFRelease(dest);
    } else fprintf(stderr, "[launcher] can't write %s\n", path);
    CFRelease(url), CGImageRelease(img), CGContextRelease(ctx), CGColorSpaceRelease(cs);
}
#endif

// The version of a main module's build id: NULL = not Pokémon Violet 4.0.0 (runtime/game_identity.h). Link's
// Awakening, Z-A and Legends: Arceus builds used to pass here too, so another recomp's extracted/ in the data folder
// counted as set up ("Compile now" on Arceus's files, issue #1): they are refused now, by name.
static const char *build_version(const uint8_t id[8]) { return game_identity_supported(id); }
// Set up from the player's .xci / .nsp and keys by the bundled tools/zaimport (romfs.bin + aoc/, no romfs/ copy), or
// from an extracted exefs + romfs (a romfs/ folder): every supported build is a packaged one (no region_common/)
static bool build_is_za(const uint8_t id[8]) { return build_version(id) != NULL; }
// The release tag this build is (also names the release files; Makefile / tools/bundle_macos.sh / make_dmg.sh read
// it): PokeV-Recomp's v<major>.<minor>.<patch> (didslima/PokeV-Recomp releases).
#define LARECOMP_VERSION "v0.17.0-rc.1"
extern "C" const char *rt_version(void) { return LARECOMP_VERSION; }  // (runtime/main.c: the log's first line)
extern "C" const char *larecomp_version(void) { return LARECOMP_VERSION; }  // (the shader caches' tag)

// ------------------------------------------------------------------ language
// The start screen speaks English or Portuguese: settings ui_lang (the PT | EN switch in its top bar), auto = the
// system's language (Portuguese when it is, else English). TR("English", "Português") picks the line. Logs stay English.
// The F1 menu follows the same setting (UI_TR, runtime/settings.h).
static bool g_pt;
#define TR(en, pt) (g_pt ? (pt) : (en))
static void lang_update(void) { g_pt = settings_ui_portuguese(); }  // (runtime/settings.c: the F1 menu speaks it too)

// ------------------------------------------------------------------ update check
// The start screen asks GitHub for the project's releases once per launch (a background curl, which macOS and
// Windows 10+ ship) and offers the best one if it outranks this build: any v<x.y.z> above every beta, betas by
// number; other tags are ignored. Offline / no curl / anything unexpected: nothing is shown.
// (PokeV-Recomp's own releases: until v0.0.15 this asked ZA Recomp's, so the start screen offered another project's
// versions as updates)
#define RELEASE_PAGE "https://github.com/didslima/PokeV-Recomp/releases/tag/"

// "Beta 2" / "1.0.0" (with_word: "Version 1.0.0")
static std::string tag_label(const std::string &t, bool with_word) {
    int n;
    char end;
    if (sscanf(t.c_str(), "beta_%d%c", &n, &end) == 1) return "Beta " + std::to_string(n);
    std::string v = t.size() > 1 && t[0] == 'v' ? t.substr(1) : t;
    return with_word ? "Version " + v : v;
}

static std::string g_update_tag;  // a newer release's tag (g_update_lock)
static std::string g_update_url;  // its Windows zip (browser_download_url: the download counts on GitHub as a click)
static long long g_update_size;
static pthread_mutex_t g_update_lock = PTHREAD_MUTEX_INITIALIZER;
#define UPDATE_ASSET "PokeV-Recomp-windows-x64.zip"

// ------------------------------------------------------------------ updater (Windows, #75)
// "Update now" on the start screen: the release's zip from GitHub (its own download link - counted there like a click,
// no server of ours), unpacked by Windows' tar into <program folder>/_update, and its files moved over the program's.
// A file in use (this exe, its DLLs) can be renamed but not overwritten: the old one becomes <name>.old (deleted at
// the next start). The player's larecomp.ini is never replaced; the data folder (extracted game and its compiled code,
// saves, caches, mods) is elsewhere or not in the zip, untouched - only a release that changes the game code's id
// compiles it again. Then the program starts again. Any failure: a message, the files as they were, the download page.
enum { UPD_IDLE, UPD_DOWNLOAD, UPD_UNPACK, UPD_INSTALL, UPD_DONE, UPD_FAILED };
static std::atomic<int> g_upd_state{UPD_IDLE};
static std::string g_upd_error;  // (g_update_lock)
static std::string g_upd_zip;    // the download's path (progress: its size)
static bool g_update_go;         // "Update now" clicked (the start screen's thread)
static std::string g_updated_tag;  // this run follows an update to it ("Updated to version ..." on the bar; g_update_lock)

#ifdef _WIN32
#include <filesystem>
namespace fs = std::filesystem;
static fs::path u8p(const std::string &s) { return fs::u8path(s); }

static void upd_fail(const char *what) {
    fprintf(stderr, "[update] failed: %s\n", what);
    pthread_mutex_lock(&g_update_lock);
    g_upd_error = what;
    pthread_mutex_unlock(&g_update_lock);
    g_upd_state = UPD_FAILED;
}

static void *upd_thread(void *) {
    pthread_mutex_lock(&g_update_lock);
    std::string url = g_update_url, tag = g_update_tag;
    pthread_mutex_unlock(&g_update_lock);
    std::string dir = rt_exe_dir(), work = dir + "\\_update", zip = work + "\\" UPDATE_ASSET;
    std::error_code ec;
    fs::remove_all(u8p(work), ec);
    fs::create_directories(u8p(work), ec);
    if (ec) return upd_fail("can't create the _update folder next to the program"), (void *)NULL;
    const char *sr = getenv("SystemRoot");
    std::string sys = std::string(sr ? sr : "C:\\Windows") + "\\System32\\";
    fprintf(stderr, "[update] %s: %s -> %s\n", tag.c_str(), url.c_str(), zip.c_str());
    if (url.compare(0, 5, "file:") == 0) {
        fs::copy_file(u8p(url.substr(5)), u8p(zip), fs::copy_options::overwrite_existing, ec);
        if (ec) return upd_fail("can't copy the test zip"), (void *)NULL;
    } else {
        g_upd_zip = zip;
        std::string curl = sys + "curl.exe";
        const char *av[] = {curl.c_str(), "-fsSL", "--retry", "2", "--max-time", "1800", "-A", "PokeV-Recomp/" LARECOMP_VERSION,
                            "-o", zip.c_str(), url.c_str(), NULL};
        PlatProc p = plat_spawn(av, NULL, false);
        if (!p || plat_proc_wait(p, true) != 0) return upd_fail("the download didn't finish"), (void *)NULL;
    }
    g_upd_state = UPD_UNPACK;
    {
        std::string tar = sys + "tar.exe";
        const char *av[] = {tar.c_str(), "-xf", zip.c_str(), "-C", work.c_str(), NULL};
        PlatProc p = plat_spawn(av, NULL, false);
        if (!p || plat_proc_wait(p, true) != 0) return upd_fail("the zip couldn't be unpacked"), (void *)NULL;
    }
    fs::path src = u8p(work) / u8p("ZA Recomp");
    if (!fs::exists(src / "PokeV-Recomp.exe") && !fs::exists(src / "lasrecomp.exe")) return upd_fail("the zip isn't a PokeV-Recomp release"), (void *)NULL;
    g_upd_state = UPD_INSTALL;
    // every file first: a half-moved update would mix two versions - moves only once the list is complete
    std::vector<fs::path> files;
    for (auto it = fs::recursive_directory_iterator(src, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec)) files.push_back(fs::relative(it->path(), src, ec));
    if (ec || files.empty()) return upd_fail("the unpacked files can't be listed"), (void *)NULL;
    int moved = 0, kept = 0;
    for (const fs::path &rel : files) {
        fs::path to = u8p(dir) / rel, from = src / rel;
        if (rel == u8p("larecomp.ini") && fs::exists(to)) { kept++; continue; }  // (the player's settings)
        fs::create_directories(to.parent_path(), ec);
        if (fs::exists(to)) {
            fs::path old = to;
            old += ".old";
            fs::remove(old, ec);
            if (fs::exists(old)) {  // (an .old still in use: another name)
                old = to;
                old += "." + std::to_string((long long)time(NULL)) + ".old";
            }
            fs::rename(to, old, ec);
            if (ec) { fprintf(stderr, "[update] %s: %s\n", to.u8string().c_str(), ec.message().c_str()); return upd_fail("a program file couldn't be replaced (in use?)"), (void *)NULL; }
        }
        fs::rename(from, to, ec);
        if (ec) { fprintf(stderr, "[update] %s: %s\n", to.u8string().c_str(), ec.message().c_str()); return upd_fail("a new file couldn't be put in place"), (void *)NULL; }
        moved++;
    }
    fs::remove_all(u8p(work), ec);
    fprintf(stderr, "[update] %s installed: %d files (%d of the player's kept)\n", tag.c_str(), moved, kept);
    if (FILE *f = fopen((dir + "\\_updated.txt").c_str(), "wb")) { fputs(tag.c_str(), f); fclose(f); }  // (the next run says so)
    g_upd_state = UPD_DONE;
    return NULL;
}

// At start: the files an update renamed (<name>.old, <name>.<time>.old), no longer in use, and a left _update folder
static void *upd_cleanup(void *) {
    std::error_code ec;
    fs::path dir = u8p(rt_exe_dir());
    fs::remove_all(dir / "_update", ec);
    std::string note = (dir / "_updated.txt").u8string();
    if (FILE *f = fopen(note.c_str(), "rb")) {
        char tag[64] = {0};
        if (fgets(tag, sizeof tag, f)) {
            pthread_mutex_lock(&g_update_lock);
            g_updated_tag = tag;
            pthread_mutex_unlock(&g_update_lock);
            fprintf(stderr, "[update] this run follows the update to %s\n", tag);
        }
        fclose(f);
        remove(note.c_str());
    }
    int n = 0;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_directory(ec)) {
            std::string name = it->path().filename().u8string();
            if (name == "extracted" || name == "save" || name == "cache" || name == "mods" || name == "textures" || name == "logs")
                it.disable_recursion_pending();
            continue;
        }
        if (it->path().extension() == ".old" && fs::remove(it->path(), ec)) n++;
    }
    if (n) fprintf(stderr, "[update] %d replaced files deleted\n", n);
    return NULL;
}
#endif

// ------------------------------------------------------------------ game files
static std::string g_root;  // extracted game: <root>/exefs, <root>/romfs

static void ensure_dir_for_root(const std::string &r) {
    if (r.rfind("games/", 0) == 0 || r.rfind("games\\", 0) == 0) mkdir("games", 0755);
    mkdir(r.c_str(), 0755);
}

static std::string resolve_slot_dir(const char *slot) {
    char buf[256];
    return game_identity_resolve_dir(slot, buf, sizeof buf);
}

static const char *active_slot_name(void) {
    const GameIdentity *gid = game_identity_for_dir(g_root.c_str());
    if (gid && gid->slot) return gid->slot;
    if (g_root.rfind("games/scarlet", 0) == 0 || g_root.rfind("games\\scarlet", 0) == 0) return "scarlet";
    if (g_root.rfind("games/violet", 0) == 0 || g_root.rfind("games\\violet", 0) == 0) return "violet";
    return game_identity_active_slot(g_settings.active_game, NULL);
}

static bool file_exists(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

// The main module's build id (false: no such file)
static bool read_build_id(const std::string &main_path, uint8_t id[8]) {
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return false;
    memset(id, 0, 8);
    fseek(f, 0x40, SEEK_SET);
    size_t n = fread(id, 1, 8, f);
    fclose(f);
    return n == 8;
}

// The copied game files alone ("" = there), without the game code built from them
static std::string check_copied_files(const std::string &root) {
    uint8_t id[8];
    if (!read_build_id(root + "/exefs/main", id)) return "No game files";
    if (!build_version(id)) return "Wrong game version";
    // (the game data: romfs.bin - Pokémon Z-A's packages, read by zaimport - or the copied romfs/ folder, which
    // runtime/services/fs.c serves itself)
    if (!file_exists(root + "/romfs.bin") && !file_exists(root + (build_is_za(id) ? "/romfs" : "/romfs/region_common")))
        return "Game data missing";
    return "";
}

// "Nintendo Switch · v2.0.0" under the status line: the set-up files' version
static std::string game_version(const std::string &root) {
    uint8_t id[8];
    const char *v = read_build_id(root + "/exefs/main", id) ? build_version(id) : NULL;
    return v ? v : "?";
}

// "" = ready to play, else what is wrong
static std::string check_game_files(const std::string &root) {
    std::string why = check_copied_files(root);
    if (why.empty() && !gamelib_present(root.c_str())) return "Game code not built yet";
    return why;
}

// ------------------------------------------------------------------ setup (background thread)
// The player brings their own game files: a folder holding exefs/ and romfs/ (or Pokémon Z-A's .xci / .nsp packages,
// read by zaimport into exefs/ and romfs.bin). They're copied into the data root (APFS clones / hard links where the
// file system allows); the game reads romfs/ in place (runtime/services/fs.c).
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_src;           // the picked folder
static std::string g_job;           // current setup step / result for the status line
static std::string g_job_hint;      // a failure: what to do about it (shown under it)
static bool g_busy, g_job_failed;
static bool g_confirm_delete;       // game-files page: "Delete the game files?" shown

static void set_job(const std::string &s, bool failed = false, const std::string &hint = "") {
    pthread_mutex_lock(&g_lock);
    g_job = s;
    g_job_failed = failed;
    g_job_hint = hint;
    pthread_mutex_unlock(&g_lock);
}

// Setup failures: a short headline and what to do next (also LARECOMP_LAUNCHER_SHOT=<f>:fail<1-8>, screenshots). The
// job line keeps the English (the log, tests); the start screen shows fail_head / fail_hint in its language.
enum { FAIL_NOT_FOUND = 1, FAIL_UNUSABLE, FAIL_COPY, FAIL_VERSION, FAIL_MISSING, FAIL_BUILD, FAIL_KEYS, FAIL_IMPORT };
static int g_fail;                 // the last failure's kind (0: none)
static std::string g_fail_detail;  // (from zaimport or the check: technical, as it came)
static const char *fail_head(int k, bool pt) {
    static const char *const en[] = {"", "No game files found in that folder", "Those files can't be used",
                                     "Setup didn't finish", "Wrong version of the game", "Game files incomplete",
                                     "The game code didn't build", "prod.keys not found",
                                     "The game couldn't be read from your files"};
    static const char *const ptb[] = {"", "Nenhum arquivo do jogo nessa pasta", "Esses arquivos não servem",
                                      "A preparação não terminou", "Versão errada do jogo", "Arquivos do jogo incompletos",
                                      "O código do jogo não compilou", "prod.keys não encontrado",
                                      "Não deu para ler o jogo dos seus arquivos"};
    return k >= 1 && k <= 8 ? (pt ? ptb : en)[k] : "";
}
static const char *fail_hint(int k, bool pt) {
    static const char *const en[] = {
        "",
        "Choose the folder with your Pok\xc3\xa9mon Violet as a .nup (no keys needed), extracted (exefs and romfs "
        "folders), or as your dump (.xci / .nsp) with your prod.keys.",
        "Pok\xc3\xa9mon Violet's base game isn't among those files. Choose the folder with your own dump.",
        "Make sure there's about 12 GB free and try again.",
        "PokeV-Recomp runs version 4.0.0 of the game (base game + update v786432).",
        "Some files are missing. Choose the folder again; if it happens again, dump the game again.",
        "Make sure there's about 4 GB free and try again. If it keeps happening, report it on GitHub.",
        "Put the prod.keys (and title.keys) dumped from your own Switch in the folder with the game files. Any file "
        "name works (prod.keys.txt, keys.txt...): it is recognized by what is inside it.",
        "The full reason is in lasrecomp.log next to the program."};
    static const char *const ptb[] = {
        "",
        "Escolha a pasta com o seu Pokémon Violet em .nup (sem precisar de keys), extraído (pastas exefs e romfs), ou "
        "com o seu dump (.xci / .nsp) e o seu prod.keys.",
        "O jogo base de Pokémon Violet não está entre esses arquivos. Escolha a pasta com o seu próprio dump.",
        "Veja se há uns 12 GB livres e tente de novo.",
        "O PokeV-Recomp roda a versão 4.0.0 do jogo (jogo base + atualização v786432).",
        "Faltam arquivos. Escolha a pasta de novo; se acontecer outra vez, faça o dump do jogo de novo.",
        "Veja se há uns 4 GB livres e tente de novo. Se continuar, avise no GitHub.",
        "Coloque o prod.keys (e o title.keys) do seu próprio Switch na pasta dos arquivos do jogo. Qualquer nome serve "
        "(prod.keys.txt, keys.txt...): ele é reconhecido pelo conteúdo.",
        "O motivo completo está no lasrecomp.log, ao lado do programa."};
    return k >= 1 && k <= 8 ? (pt ? ptb : en)[k] : "";
}
static void set_failure(int k, const std::string &detail = "") {
    if (k < 1 || k > 8) return;
    g_fail = k, g_fail_detail = detail;
    set_job(fail_head(k, false), true, detail.empty() ? fail_hint(k, false) : detail + "\n" + fail_hint(k, false));
}

static bool is_dir(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// exefs: the folder with main and main.npdm; romfs: the folder with region_common (Link's Awakening's data root) or
// arc/data.trpfs (Pokémon Z-A's: its packs). Found in the picked folder or a few levels below it (some folder layouts
// nest them).
static void find_game(const std::string &dir, int depth, std::string &exefs, std::string &romfs, bool &unusable) {
    if (depth > 4 || (!exefs.empty() && !romfs.empty())) return;
    if (exefs.empty() && file_exists(dir + "/main") && file_exists(dir + "/main.npdm")) exefs = dir;
    if (romfs.empty() && (is_dir(dir + "/region_common") || file_exists(dir + "/arc/data.trpfs"))) romfs = dir;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (ext == ".xci" || ext == ".nsp" || ext == ".nca" || ext == ".nsz" || ext == ".xcz" || ext == ".nup")
            unusable = true;
        if (n != "region_common" && n != "arc" && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_game(s, depth + 1, exefs, romfs, unusable);
}

static bool build_id_ok(const std::string &main_path) {
    uint8_t id[8];
    return read_build_id(main_path, id) && build_version(id);
}

// A refused main module, for the failure panel: which game / version it is ("" when it can't be read)
static std::string build_id_detail(const std::string &main_path) {
    uint8_t id[8];
    if (!read_build_id(main_path, id)) return "";
    char what[128];
    game_identity_describe(id, what, sizeof what);
    fprintf(stderr, "[launcher] %s: %s, not Pok\xc3\xa9mon Violet 4.0.0 - refused\n", main_path.c_str(), what);
    return std::string(TR("These files are ", "Esses arquivos são de ")) + what + ".";
}

// ------------------------------------------------------------------ Z-A: the player's packages -> game files
// A .nup package (github.com/a55uka/nup): the player's own dump unencrypted - base game, update and DLC in one file -
// so zaimport --nup reads it without prod.keys or title.keys (tools/zaimport/NupPackage.cs)
static bool is_nup(const std::string &p) {
    std::string ext = p.size() > 4 ? p.substr(p.size() - 4) : "";
    for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
    return ext == ".nup";
}
static std::vector<std::string> only_nups(const std::vector<std::string> &pkgs, bool nup = true) {
    std::vector<std::string> out;
    for (auto &p : pkgs) if (is_nup(p) == nup) out.push_back(p);
    return out;
}

// Game packages (.xci / .nsp / .nup) in the picked folder or a few levels below it
// (compressed: .nsz / .xcz seen - NSZ's compressed packages, not readable here)
static void find_packages(const std::string &dir, int depth, std::vector<std::string> &out, int &compressed) {
    if (depth > 3) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
        else if (ext == ".xci" || ext == ".nsp" || ext == ".nup") out.push_back(dir + "/" + n);
        else if (ext == ".nsz" || ext == ".xcz") compressed++;
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_packages(s, depth + 1, out, compressed);
}

// The player's keys files, told apart by what is in them, whatever they are named (prod.keys, prod.keys.txt - Windows'
// hidden extensions -, "prod (1).keys", keys.txt...): a file named *.keys / *.key / *.txt (under 1 MB) is
// KEYS_PROD with a header_key line, KEYS_TITLE when its lines are "<rights id> = <title key>" (32 hex digits each).
enum { KEYS_NONE, KEYS_PROD, KEYS_TITLE };
static bool keys_file_name(std::string n) {
    for (auto &ch : n) ch = (char)tolower((unsigned char)ch);
    auto ends = [&](const char *x) { size_t k = strlen(x); return n.size() > k && !n.compare(n.size() - k, k, x); };
    return ends(".keys") || ends(".key") || ends(".txt");
}
static bool hex32(const std::string &s) {
    if (s.size() != 32) return false;
    for (char c : s)
        if (!isxdigit((unsigned char)c)) return false;
    return true;
}
static int keys_kind(const std::string &path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > (1 << 20)) return KEYS_NONE;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return KEYS_NONE;
    std::string s((size_t)st.st_size, 0);
    s.resize(fread(&s[0], 1, s.size(), f));
    fclose(f);
    for (auto &ch : s) ch = (char)tolower((unsigned char)ch);
    if (s.find("header_key") != std::string::npos) return KEYS_PROD;
    int title = 0;
    size_t at = 0;
    while (at < s.size()) {
        size_t end = s.find('\n', at);
        if (end == std::string::npos) end = s.size();
        std::string line;
        for (size_t i = at; i < end; i++)
            if (!isspace((unsigned char)s[i])) line += s[i];
        size_t eq = line.find('=');
        if (eq != std::string::npos && hex32(line.substr(0, eq)) && hex32(line.substr(eq + 1))) title++;
        at = end + 1;
    }
    return title ? KEYS_TITLE : KEYS_NONE;
}

// A keys file of that kind in dir (prod.keys / title.keys first), "" if none. bad: a keys-named file that is neither
// (for the error: the player sees which file was looked at).
static std::string keys_in_dir(const std::string &dir, int kind, std::string *bad) {
    std::string named = dir + (kind == KEYS_PROD ? "/prod.keys" : "/title.keys");
    if (keys_kind(named) == kind) return named;
    DIR *d = opendir(dir.c_str());
    if (!d) return "";
    std::vector<std::string> names;
    while (struct dirent *e = readdir(d))
        if (e->d_name[0] != '.' && keys_file_name(e->d_name)) names.push_back(e->d_name);
    closedir(d);
    std::sort(names.begin(), names.end());
    for (auto &n : names) {
        int k = keys_kind(dir + "/" + n);
        if (k == kind) return dir + "/" + n;
        if (k == KEYS_NONE && bad && bad->empty()) *bad = n;
    }
    return "";
}

// The player's prod.keys: in the picked folder (or a few levels below it), next to the app (keys/), or where emulators
// keep them
static std::string find_keys(const std::string &src, std::string *bad) {
    std::vector<std::string> stack = {src, src + "/keys"};
    for (int depth = 0; depth < 3; depth++) {
        std::vector<std::string> next;
        for (auto &dir : stack) {
            std::string k = keys_in_dir(dir, KEYS_PROD, bad);
            if (!k.empty()) return k;
            DIR *d = opendir(dir.c_str());
            if (!d) continue;
            while (struct dirent *e = readdir(d)) {
                std::string n = e->d_name;
                if (n[0] != '.' && is_dir(dir + "/" + n)) next.push_back(dir + "/" + n);
            }
            closedir(d);
        }
        std::sort(next.begin(), next.end());
        stack.swap(next);
    }
    std::vector<std::string> dirs = {src + "/..", "keys", "."};
    if (const char *a = getenv("APPDATA")) {
        dirs.push_back(std::string(a) + "/Ryujinx/system");
        dirs.push_back(std::string(a) + "/yuzu/keys");
    }
    if (const char *h = getenv("USERPROFILE")) dirs.push_back(std::string(h) + "/.switch");
    if (const char *h = getenv("HOME")) dirs.push_back(std::string(h) + "/.switch");
    for (auto &d : dirs) {
        std::string k = keys_in_dir(d, KEYS_PROD, NULL);
        if (!k.empty()) return k;
    }
    return "";
}

// title.keys (only needed for packages without their tickets): next to prod.keys or in the picked folder
static std::string find_title_keys(const std::string &src, const std::string &prod) {
    std::string dir = prod.substr(0, prod.find_last_of("/\\"));
    std::string k = keys_in_dir(dir, KEYS_TITLE, NULL);
    return k.empty() ? keys_in_dir(src, KEYS_TITLE, NULL) : k;
}

static std::atomic<unsigned long long> g_done, g_total;  // (progress: below)
static bool g_import_mode;                               // Z-A packages: the bar is the import, then the build

// zaimport (tools/zaimport, shipped as zaimport/zaimport.exe) writes <root>/exefs, romfs.bin, aoc/; its progress
// lines ("progress <done> <total>") go to the bar, its last line is the reason when it fails. Only .nup packages:
// --nup, and no keys (they're never read for those)
static bool import_packages(const std::vector<std::string> &pkgs, const std::string &keys, const std::string &title_keys,
                            std::string &err, bool aoc_only = false) {
    bool nup = !pkgs.empty() && only_nups(pkgs).size() == pkgs.size();
    char tool[1100];
    if (!rt_resource("zaimport/zaimport" PLAT_EXE_SUFFIX, "build/zaimport/zaimport" PLAT_EXE_SUFFIX,
                     tool, sizeof tool)) {
        err = "the game file importer is missing from this copy of PokeV-Recomp";
        return false;
    }
    std::string log = g_root + "/import.log";
    std::vector<const char *> argv = {tool};
    if (nup) argv.push_back("--nup");
    if (aoc_only) argv.push_back("--aoc-only");
    if (!nup && !title_keys.empty()) argv.push_back("--title-keys"), argv.push_back(title_keys.c_str());
    if (!nup) argv.push_back(keys.c_str());
    argv.push_back(g_root.c_str());
    for (auto &p : pkgs) argv.push_back(p.c_str());
    argv.push_back(NULL);
    PlatProc p = plat_spawn(argv.data(), log.c_str(), false);
    if (!p) { err = "the game file importer didn't start"; return false; }
    int r;
    char last[512] = "";
    for (;;) {
        r = plat_proc_wait(p, false);
        FILE *f = fopen(log.c_str(), "rb");
        if (f) {  // the newest progress line
            char buf[4096];
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, size > (long)sizeof buf - 1 ? size - (long)sizeof buf + 1 : 0, SEEK_SET);
            size_t k = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            buf[k] = 0;
            while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) buf[--k] = 0;
            char *nl = strrchr(buf, '\n');
            snprintf(last, sizeof last, "%s", nl ? nl + 1 : buf);
            unsigned long long d, t;
            const char *pl = NULL;
            for (const char *q = strstr(buf, "progress "); q; q = strstr(q + 1, "progress ")) pl = q;
            if (pl && sscanf(pl, "progress %llu %llu", &d, &t) == 2) g_total = t, g_done = d;
        }
        if (r >= 0) break;
        SDL_Delay(100);
    }
    fprintf(stderr, "[launcher] zaimport: exit %d, %s\n", r, last);
    if (r != 0) {
        err = !strncmp(last, "error: ", 7) ? last + 7 : last;
        return false;
    }
    remove(log.c_str());
    return true;
}

// Pokémon Z-A's button icons redrawn for the keyboard and the controllers (textures/prompts/<style>/, the one
// runtime/hle/pl.c picks at boot) from the player's own game files by zaprompts (tools/za/prompt_textures.py frozen,
// with ooz: GPLv3, a program of its own - third_party/ooz/README.ZARecomp.md). Each icon names the key or button bound
// to its input, so they are made for one set of bindings: textures/prompts/.made holds the stamp they were made for
// (PROMPTS_VERSION + a hash of the bindings), and they are made again when it differs - at the setup (waited for: the
// first boot has them), at a boot (runtime/main.c: a set-up copy skips this screen) and right after a rebind in the
// Controls tab (both in the background: from the next start). zaprompts --install draws them into textures/prompts.new
// and swaps that in whole itself (a game never sees half a set). Up to 3 tries per stamp (textures/prompts.tried):
// failing leaves the game's own icons. Log: textures/prompts.log.
#define PROMPTS_VERSION "4-xbox1"
static std::atomic<bool> g_prompts_busy{false};
static PlatProc g_prompts_proc;  // (the one left running: a newer rebind ends it and starts over)
static std::string prompts_stamp(void) {
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&](const void *p, size_t n) {
        for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 0x100000001b3ull;
    };
    mix(g_bind_pad, sizeof g_bind_pad);
    mix(g_bind_key, sizeof g_bind_key);
    // An imported/replaced game must regenerate its private resources too, even
    // when bindings did not change. Runtime still verifies the actual source bytes.
    for (const char *name : {"/romfs.bin", "/exefs/main"}) {
        struct stat sb;
        uint64_t identity[2] = {0, 0};
        if (!stat((g_root + name).c_str(), &sb)) identity[0] = sb.st_size, identity[1] = sb.st_mtime;
        mix(identity, sizeof identity);
    }
    uint8_t build_id[32] = {0};  // NSO build ID: updates with preserved size/mtime must not reuse old assets
    if (FILE *f = fopen((g_root + "/exefs/main").c_str(), "rb")) {
        if (!fseek(f, 0x40, SEEK_SET)) fread(build_id, 1, sizeof build_id, f);
        fclose(f);
    }
    mix(build_id, sizeof build_id);
    char s[48];
    snprintf(s, sizeof s, "%s-%016llx", PROMPTS_VERSION, (unsigned long long)h);
    return s;
}
// a marker file holding this stamp, and (textures/prompts.tried: "<stamp> <tries>") its count
static bool prompts_marked(const char *path, int *tries = NULL) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char v[48] = "";
    int n = 0;
    bool ok = fscanf(f, "%47s %d", v, &n) >= (tries ? 2 : 1) && prompts_stamp() == v;
    fclose(f);
    if (tries) *tries = ok ? n : 0;
    return ok;
}
// A negative preparation is remembered only for this game/helper stamp. An
// unsupported layout must not make every launch redraw all controller icons.
static bool xbox_layout_wanted(void) {
    int ready = 0;
    if (!prompts_marked(XBOX_ATTACK_STATUS, &ready)) return true;
    if (!ready) return false;
    if (ready != 1) return true;
    uint8_t bytes[XBOX_ATTACK_METADATA_SIZE];
    XboxAttackResource xr;
    FILE *f = fopen(XBOX_ATTACK_METADATA, "rb");
    if (!f) return true;
    bool ok = fread(bytes, 1, sizeof bytes, f) == sizeof bytes && fgetc(f) == EOF && !ferror(f) &&
              xbox_attack_resource(bytes, sizeof bytes, &xr);
    fclose(f);
    struct stat sb;
    return !ok || stat(XBOX_ATTACK_HOST, &sb) || (uint64_t)sb.st_size != xr.arc_size;
}
// (3 tries: a game closed before zaprompts is done may end it with the process)
static bool prompts_wanted(void) {
    char tool[1100];
    int tries = 0;
    prompts_marked("textures/prompts.tried", &tries);
    return rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool) &&
           file_exists(g_root + "/romfs.bin") && !prompts_marked("textures/prompts/.made") && tries < 3;
}
// wait: until made (the setup), else started and left running (a boot, a rebind)
static bool make_prompts(bool wait) {
    char tool[1100];
    if (g_prompts_busy.exchange(true)) return false;
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool)) {
        g_prompts_busy = false;
        return false;
    }
    if (g_prompts_proc && plat_proc_wait(g_prompts_proc, false) < 0) plat_proc_kill(g_prompts_proc);  // (made for old bindings)
    g_prompts_proc = 0;
    mkdir("textures", 0755);
    std::string stamp = prompts_stamp();
    int tries = 0;
    prompts_marked("textures/prompts.tried", &tries);
    if (FILE *f = fopen("textures/prompts.tried", "wb")) fprintf(f, "%s %d", stamp.c_str(), tries + 1), fclose(f);
    std::string romfs = g_root + "/romfs.bin";
    const char *ini = getenv("LARECOMP_SETTINGS");  // (as runtime/settings.c: the bindings the icons name)
    if (!ini || !*ini) ini = "larecomp.ini";
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--settings", ini, "--mods", "mods", "--out", "textures/prompts",
                          "--install", stamp.c_str(), NULL};
    PlatProc p = plat_spawn(argv, "textures/prompts.log", false);
    if (!wait || !p) {
        fprintf(stderr, "[launcher] button icons: %s\n", p ? "being made (zaprompts, textures/prompts.log)" : "zaprompts didn't start");
        g_prompts_proc = p;
        g_prompts_busy = false;
        return p != 0;
    }
    int r = plat_proc_wait(p, true);
    fprintf(stderr, "[launcher] button icons: %s (zaprompts exit %d; textures/prompts.log)\n", r == 0 ? "made" : "not made", r);
    g_prompts_busy = false;
    return r == 0;
}
// ---- HD textures (Files > HD textures): zahd (tools/za/hd_pack.py auto, frozen by tools/zahd.spec) scales the game's
// colour textures 2x on the graphics card (Real-ESRGAN, ncnn Vulkan) from the player's own romfs.bin into
// textures/hd/<hash>.dds, which runtime/nvn/vulkan/textures.c draws in the game's textures' place (F1 > Textures: HD).
// The whole game takes hours (Violet: ~18,000 distinct textures, ~12 h on an RTX 4060, ~30 GB), so it goes batch by
// batch, can be stopped at any point and goes on from there; it is stopped when a game starts (it would take the GPU
// from it) and resumed when this screen opens again while textures/hd.wanted says it was asked for and isn't done.
// textures/hd.progress: "<done> <total> <bytes still to write>" (zahd's), log textures/hd.log. textures/hd.status: how
// zahd's last run ended, "<code> <text>" (tools/za/hd_pack.py: 0 every texture made and checked, 3 some not made, 4
// Real-ESRGAN / texconv made nothing, 5 disk space, 6 a pack of another texture hash, 1 any other error): the pack is
// only shown ready on a 0. An error isn't resumed by itself (it would fail again): Continue, once its cause is fixed.
static PlatProc g_hd_proc;
static int g_hd_exit = -2;  // (the last run's exit code this session; -2: none)
static bool hd_tool(char *tool, size_t n) {
    return rt_resource("zahd/zahd" PLAT_EXE_SUFFIX, "build/helper/zahd/zahd" PLAT_EXE_SUFFIX, tool, n);
}
static bool hd_progress(long *done, long *total, double *left_bytes = NULL) {
    FILE *f = fopen("textures/hd.progress", "rb");
    if (!f) return false;
    double left = -1;
    bool ok = fscanf(f, "%ld %ld %lf", done, total, &left) >= 2 && *total > 0;
    fclose(f);
    if (left_bytes) *left_bytes = left;
    return ok;
}
// zahd's last run: its exit code (-1: no textures/hd.status - none yet, or a pack made before it) and text
static int hd_status(char *text, size_t n) {
    FILE *f = fopen("textures/hd.status", "rb");
    if (n) text[0] = 0;
    if (!f) return -1;
    int code = -1;
    if (fscanf(f, "%d ", &code) == 1 && n && fgets(text, (int)n, f)) text[strcspn(text, "\r\n")] = 0;
    fclose(f);
    return code;
}
static bool hd_running(void) {
    if (!g_hd_proc) return false;
    int r = plat_proc_wait(g_hd_proc, false);
    if (r < 0) return true;
    g_hd_proc = 0, g_hd_exit = r;
    remove("textures/hd.wanted");  // (done; or an error: not resumed by itself, see above)
    fprintf(stderr, "[launcher] HD textures: zahd exit %d (textures/hd.log)\n", r);
    return false;
}
static void hd_start(void) {
    char tool[1100];
    if (g_hd_proc || !hd_tool(tool, sizeof tool) || !file_exists(g_root + "/romfs.bin")) return;
    mkdir("textures", 0755);
    if (FILE *f = fopen("textures/hd.wanted", "wb")) fclose(f);
    // (the last run's outcome goes: a run that ends before zahd writes its own - zahd missing a library, killed -
    // would leave an earlier "0 done", read with a full textures/hd.progress as this run's Ready; zahd removes it too)
    remove("textures/hd.status");
    std::string romfs = g_root + "/romfs.bin";
    const char *argv[] = {tool, "auto", "--romfs", romfs.c_str(), "--mods", "mods", "--work", "textures/hd-work",
                          "--out", "textures/hd", "--progress", "textures/hd.progress", NULL};
    g_hd_proc = plat_spawn(argv, "textures/hd.log", true);
    g_hd_exit = -2;
    fprintf(stderr, "[launcher] HD textures: %s\n", g_hd_proc ? "being made (zahd, textures/hd.log)" : "zahd didn't start");
    if (g_hd_proc && !g_settings.tex_hd) g_settings.tex_hd = true, settings_save();  // (what they're made for)
}
// a pack zahd made before one of its fixes (tools/za/hd_pack.py FIXES, one line each in pack.txt): "alpha straight"
// (resize: the colour under alpha 0 went black - white eyes on Mudbray, Bonsly, Petilil...), "bc1 alpha" (bc1_alpha:
// BC1's 1-bit alpha read as opaque black - black boxes on the DLC title cards). Not ready: Continue makes again the
// textures a missing one got wrong (the rest stays)
static const char *const HD_PACK_FIXES[] = {"alpha straight", "bc1 alpha"};
static bool hd_alpha_old(void) {
    FILE *f = fopen("textures/hd/pack.txt", "rb");
    if (!f) return is_dir("textures/hd");
    char line[200];
    unsigned have = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        for (unsigned i = 0; i < sizeof HD_PACK_FIXES / sizeof *HD_PACK_FIXES; i++)
            if (!strcmp(line, HD_PACK_FIXES[i])) have |= 1u << i;
    }
    fclose(f);
    return have != (1u << (sizeof HD_PACK_FIXES / sizeof *HD_PACK_FIXES)) - 1;
}
// forget: not resumed at the next start either
static void hd_stop(bool forget) {
    if (g_hd_proc) plat_proc_kill(g_hd_proc);
    g_hd_proc = 0;
    if (forget) remove("textures/hd.wanted");
}

// The Xbox battle layout (only with its option on): zaprompts takes the one battle archive out of the game into
// mods/_XboxAttackLayout before the game mounts the RomFS. Only that archive, not the icons: a second or two.
static void xbox_layout_before_play(void) {
    if (!g_settings.xbox_attack_layout || !xbox_layout_wanted()) return;
    char tool[1100];
    if (!rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool) ||
        !file_exists(g_root + "/romfs.bin"))
        return;
    mkdir("textures", 0755);
    std::string stamp = prompts_stamp(), romfs = g_root + "/romfs.bin";
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--mods", "mods", "--install", stamp.c_str(),
                          "--xbox-attack-layout-only", NULL};
    PlatProc p = plat_spawn(argv, "textures/xbox-layout.log", false);
    int r = p ? plat_proc_wait(p, true) : -1;
    fprintf(stderr, "[launcher] Xbox battle layout: %s (zaprompts exit %d; textures/xbox-layout.log)\n",
            r == 0 ? "prepared" : "not prepared", r);
}
// runtime/main.c, a set-up copy booting straight into the game: the icons made in the background if they never were,
// or were made for other bindings
extern "C" void launcher_prompts_kick(const char *root) {
    g_root = root;
    settings_load();  // (the bindings: the boot loads them later, runtime/main.c boot)
    xbox_layout_before_play();
    if (prompts_wanted()) make_prompts(false);
}
// runtime/ui/controls_ui.mm, a binding changed (larecomp.ini saved): the icons made again for it, from the next start
extern "C" void launcher_prompts_refresh(void) {
    if (!g_root.empty() && prompts_wanted()) make_prompts(false);
}

// progress (the overlay's bar): the romfs copy, then the image build - each about the size of romfs/ (g_done, g_total)
// The bar: copying and the data image are the first tenth, building the game code (runtime/gamebuild.c) the rest
static unsigned long long g_phase_base;
static std::atomic<float> g_build_frac{-1};  // -1: not building
static std::atomic<bool> g_cancel_build{false};  // (the Play page's Cancel while compiling)
static bool build_cancelled(void) { return g_cancel_build.load(); }
static bool g_copy_skipped;                  // (only the game code to build: the bar is all of that)
static bool g_prep_stdout_progress = false;
static double g_prep_base = 0.0;
static void setup_progress(uint64_t done, uint64_t) { g_done = g_phase_base + done; }
static void build_progress(double f, const char *step) {
    g_build_frac = (float)f;
    static const char *last;
    if (step != last) last = step, set_job(step);
    if (g_prep_stdout_progress) {
        static const char *last_prep_step = NULL;
        static double last_prep_f = -1.0;
        double overall = g_prep_base + (0.93 - g_prep_base) * (f < 0 ? 0 : f > 1 ? 1 : f);
        if (step != last_prep_step || overall - last_prep_f >= 0.02 || f >= 1.0) {
            last_prep_step = step;
            last_prep_f = overall;
            printf("progress %.2f %s\n", overall, step && *step ? step : "Building game code...");
            fflush(stdout);
        }
    }
}
static float extract_progress(void) {
    unsigned long long t = g_total, d = g_done;
    float pre = g_import_mode ? 0.25f : 0.1f;  // (Z-A: reading the packages is a quarter of it)
    float b = g_build_frac, f = b >= 0 ? (g_copy_skipped ? b : pre + (1 - pre) * b) : t ? pre * (float)((double)d / (double)t) : 0;
    return f < 0 ? 0 : f > 0.99f ? 0.99f : f;
}

// Builds the game code from the copied files (a few minutes); false = failed (the job line says so)
static bool build_game_code(void) {
    int cores = SDL_GetNumLogicalCPUCores(), ram_gb = SDL_GetSystemRAM() / 1024;
    // Each compiler job needs ~2 GB RAM. Limit parallel jobs to prevent OOM termination:
    int ram_jobs = ram_gb >= 4 ? (ram_gb - 2) / 2 : 1;
    int jobs = cores < ram_jobs ? cores : ram_jobs;
    if (jobs < 1) jobs = 1;
    if (jobs > 10) jobs = 10;
    GameBuildOpts o = {build_progress, jobs, build_cancelled};
    // (only Pokémon Violet 4.0.0's code is ever compiled: every path here checked it already - this is the last
    // word, so no other game's files in the data folder can reach the generator, issue #1)
    if (!build_id_ok(g_root + "/exefs/main")) {
        set_failure(FAIL_VERSION, build_id_detail(g_root + "/exefs/main"));
        return false;
    }
    char why[256] = "";
    g_build_frac = 0;
    std::string shared = std::string(rt_data_root()) + "/cache/objects";
    gamebuild_set_shared_cache(shared.c_str());
    bool ok = gamebuild_run(g_root.c_str(), &o, why, sizeof why);
    if (!ok) {
        fprintf(stderr, "[launcher] game code: %s\n", why);
        if (g_cancel_build) set_job("Compilation cancelled. Completed files are kept.");
        else set_failure(FAIL_BUILD, gamebuild_killed() ? why : "");
    }
    return ok;
}

static void *extract_thread(void *) {
    std::string src;
    pthread_mutex_lock(&g_lock);
    src = g_src;
    pthread_mutex_unlock(&g_lock);
    g_done = 0, g_total = 0, g_phase_base = 0, g_build_frac = -1, g_copy_skipped = false, g_import_mode = false;
    g_fail = 0, g_fail_detail.clear();
    g_cancel_build = false;
    std::string exefs, romfs;
    std::vector<std::string> pkgs;
    bool unusable = false;  // (game packages rather than its files)
    {   // the data folder holds another recomp's game files (its folder used as PokeV-Recomp's: LARECOMP_DATA_ROOT,
        // data_root.txt, or started from inside it): nothing is deleted, imported over or compiled there (issue #1)
        char what[160];
        if (rt_game_files_foreign(g_root.c_str(), what, sizeof what)) {
            fprintf(stderr, "[launcher] %s holds %s's game files (another app's): not set up over them\n",
                    g_root.c_str(), what);
            set_failure(FAIL_VERSION, std::string(TR("The data folder holds ", "A pasta de dados tem os arquivos de ")) +
                                          what + TR("'s files, from another app: they are left as they are. Start "
                                                    "PokeV-Recomp with its own data folder.", ", de outro programa: eles "
                                                    "ficam como estão. Abra o PokeV-Recomp com a pasta de dados dele."));
            goto done;
        }
    }
    if (src.empty() && check_copied_files(g_root).empty()) {  // copied already (an update needs new game code)
        g_copy_skipped = true;
        if (!build_game_code()) goto done;
        goto check;
    }
    set_job("Looking for the game files...");
    find_game(src, 0, exefs, romfs, unusable);
    if (!is_dir(src) && is_nup(src)) unusable = true;  // (a .nup dropped on the window: that file)
    if ((exefs.empty() || romfs.empty()) && unusable) {  // packages: Pokémon Legends Z-A's (zaimport reads them)
        int compressed = 0;
        if (is_dir(src)) find_packages(src, 0, pkgs, compressed);
        else pkgs.push_back(src);
        if (pkgs.empty() && compressed) {
            set_failure(FAIL_UNUSABLE, TR("Your dump is compressed (.nsz / .xcz): decompress it to .nsp / .xci with "
                                          "NSZ first.", "O seu dump está comprimido (.nsz / .xcz): descomprima para .nsp / "
                                          ".xci com o NSZ antes."));
            goto done;
        }
        // a .nup there: the game from it (and any other .nup beside it: an update's), no keys; an .xci / .nsp in the
        // same folder isn't used
        std::vector<std::string> nups = only_nups(pkgs);
        if (!nups.empty()) pkgs = nups;
        std::string bad, keys = nups.empty() ? find_keys(src, &bad) : "", err;
        if (nups.empty() && keys.empty()) {
            set_failure(FAIL_KEYS, bad.empty() ? "" : "\"" + bad + TR("\" isn't a prod.keys: it has no header_key line.",
                                                                       "\" não é um prod.keys: não tem a linha header_key."));
            goto done;
        }
        std::string title_keys = keys.empty() ? "" : find_title_keys(src, keys);
        fprintf(stderr, "[launcher] %zu package(s)%s, keys %s, title keys %s\n", pkgs.size(), nups.empty() ? "" : " (.nup)",
                keys.empty() ? "-" : keys.c_str(), title_keys.empty() ? "-" : title_keys.c_str());
        rt_remove_game_files(g_root.c_str());
        ensure_dir_for_root(g_root);
        g_import_mode = true;
        set_job("Reading your game files...");
        if (!import_packages(pkgs, keys, title_keys, err)) {
            set_failure(err.find("base game") != std::string::npos || err.find("no game packages") != std::string::npos
                            ? FAIL_UNUSABLE : FAIL_IMPORT, err);
            goto done;
        }
        if (!build_id_ok(g_root + "/exefs/main")) {
            set_failure(FAIL_VERSION, build_id_detail(g_root + "/exefs/main"));
            goto done;
        }
        if (!build_game_code()) goto done;
        goto check;
    }
    if (exefs.empty() || romfs.empty()) { set_failure(unusable ? FAIL_UNUSABLE : FAIL_NOT_FOUND); goto done; }
    if (!build_id_ok(exefs + "/main")) { set_failure(FAIL_VERSION, build_id_detail(exefs + "/main")); goto done; }
    {
        // (the picked folder can't be LAS Recomp's own copy: setting up again deletes that first)
        char a[4096], b[4096];
        ensure_dir_for_root(g_root);
        if (realpath(exefs.c_str(), a) && realpath(g_root.c_str(), b) && !strncmp(a, b, strlen(b)) &&
            (a[strlen(b)] == '/' || a[strlen(b)] == '\\' || !a[strlen(b)])) {
            set_failure(FAIL_NOT_FOUND);
            goto done;
        }
        rt_remove_game_files(g_root.c_str());  // (an earlier or interrupted setup's; removes the folder too)
        ensure_dir_for_root(g_root);
        unsigned long long rbytes = romfs_dir_bytes(romfs.c_str());
        g_total = rbytes;
        set_job("Copying the game files...");
        if (!romfs_copy_tree(exefs.c_str(), (g_root + "/exefs").c_str(), NULL) ||
            !romfs_copy_tree(romfs.c_str(), (g_root + "/romfs").c_str(), setup_progress)) {
            set_failure(FAIL_COPY);
            goto done;
        }
        g_phase_base = rbytes, g_done = rbytes;
        // (no data image: runtime/services/fs.c serves the copied romfs/ folder itself.) Retrying a cancelled
        // compilation then uses the copied files and their build cache.
        pthread_mutex_lock(&g_lock);
        g_src.clear();
        pthread_mutex_unlock(&g_lock);
        if (!build_game_code()) goto done;
    }
check:
    {
        std::string why = check_game_files(g_root);
        if (why.empty() && prompts_wanted()) {
            set_job("Drawing the button icons for your controller...");
            make_prompts(true);
        }
        if (why.empty()) set_job("Game files ready.");
        else set_failure(why.find("version") != std::string::npos ? FAIL_VERSION : FAIL_MISSING);
    }
done:
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

// ------------------------------------------------------------------ folder dialog (SDL calls back on any thread)
static void SDLCALL picked(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_src = files[0];
    pthread_mutex_unlock(&g_lock);
}

// ------------------------------------------------------------------ a save from the player's Switch (or another copy)
// The game's save is its own files, as JKSV backs them up on a modded Switch (SD card: JKSV/<game>/<user - date>/,
// holding "main") and as save/save_0/ holds them here (runtime/services/fs.c): copied over as they are. The picked
// folder may be that backup, or one above it (the game's JKSV folder: its newest backup). The current save is moved
// to save/backup-<date>/ first.
static std::string g_save_pick, g_save_msg;
static bool g_save_failed;

static void SDLCALL picked_save(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_save_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}

// the folder holding "main" (the newest one, a few levels down)
static void find_save(const std::string &dir, int depth, std::string &best, time_t &best_t) {
    struct stat st;
    if (stat((dir + "/main").c_str(), &st) == 0 && S_ISREG(st.st_mode) && (best.empty() || st.st_mtime > best_t))
        best = dir, best_t = st.st_mtime;
    if (depth >= 3) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] != '.' && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    for (auto &s : sub) find_save(s, depth + 1, best, best_t);
}

// plain copies (never links: the game writes its save in place, the backup it came from stays as it was)
static bool copy_save_tree(const std::string &src, const std::string &dst) {
    mkdir(dst.c_str(), 0755);
    DIR *d = opendir(src.c_str());
    if (!d) return false;
    bool ok = true;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        std::string a = src + "/" + n, b = dst + "/" + n;
        if (is_dir(a)) { ok &= copy_save_tree(a, b); continue; }
        FILE *in = fopen(a.c_str(), "rb"), *out = in ? fopen(b.c_str(), "wb") : NULL;
        if (in && out) {
            char buf[65536];
            size_t k;
            while ((k = fread(buf, 1, sizeof buf, in)) > 0) ok &= fwrite(buf, 1, k, out) == k;
        } else {
            ok = false;
        }
        if (in) fclose(in);
        if (out && fclose(out) != 0) ok = false;
    }
    closedir(d);
    return ok;
}

static std::string system_tar(void);
static bool run_tool(const std::vector<const char *> &args, const char *log);
static std::string save_root_for_slot(const char *slot) {
    const char *sd = getenv("LARECOMP_SAVE_DIR");
    if (sd && *sd) return std::string(sd);
    return (slot && !strcmp(slot, "scarlet")) ? "save/scarlet" : "save";
}
static std::string save_slot0_for_slot(const char *slot) { return save_root_for_slot(slot) + "/save_0"; }
static std::string save_root_dir(void) {
    const char *sd = getenv("LARECOMP_SAVE_DIR");
    if (sd && *sd) return std::string(sd);
    char buf[128];
    const GameIdentity *gid = game_identity_for_dir(g_root.c_str());
    return game_identity_save_root(gid, buf, sizeof buf);
}
static std::string save_slot0_dir(void) { return save_root_dir() + "/save_0"; }
static void ensure_save_root(const std::string &root) {
    mkdir("save", 0755);
    if (root != "save") mkdir(root.c_str(), 0755);
}
static std::string g_saves_slot;  // independent game selected in Saves ("violet" / "scarlet")
static std::string g_files_slot;  // independent game selected in Files ("violet" / "scarlet")
static std::string g_cheats_slot; // independent game selected in Cheats ("violet" / "scarlet")
static const char *saves_slot_name(void) {
    if (g_saves_slot != "violet" && g_saves_slot != "scarlet") g_saves_slot = active_slot_name();
    return g_saves_slot.c_str();
}
static const char *files_slot_name(void) {
    if (g_files_slot != "violet" && g_files_slot != "scarlet") g_files_slot = active_slot_name();
    return g_files_slot.c_str();
}
static const char *cheats_slot_name(void) {
    if (g_cheats_slot != "violet" && g_cheats_slot != "scarlet") g_cheats_slot = active_slot_name();
    return g_cheats_slot.c_str();
}
static void import_save() {
    pthread_mutex_lock(&g_lock);
    std::string pick;
    pick.swap(g_save_pick);
    pthread_mutex_unlock(&g_lock);
    if (pick.empty()) return;
    g_save_failed = true;
    std::string sr = save_root_for_slot(saves_slot_name()), s0 = sr + "/save_0";
    ensure_save_root(sr);
    std::string tmp;
    if (!is_dir(pick)) {  // a file: a .zip of the save (JKSV can zip its backups), opened into <save_root>/.import
        tmp = sr + "/.import";
        plat_remove_tree(tmp.c_str());
        mkdir(tmp.c_str(), 0755);
        std::string tar = system_tar(), log = std::string(rt_data_root()) + "/" + sr + "/.import.log";
        if (!run_tool({tar.c_str(), "-x", "-f", pick.c_str(), "-C", tmp.c_str()}, log.c_str())) {
            plat_remove_tree(tmp.c_str());
            g_save_msg = TR("That file couldn't be opened: choose the save's folder, or a .zip of it.",
                            "Não deu para abrir esse arquivo: escolha a pasta do save, ou um .zip dela.");
            return;
        }
        remove(log.c_str());
    }
    std::string from;
    time_t t = 0;
    find_save(tmp.empty() ? pick : tmp, 0, from, t);
    if (from.empty()) {
        if (!tmp.empty()) plat_remove_tree(tmp.c_str());
        g_save_msg = TR("No save found there (a folder with the file \"main\").",
                        "Nenhum save aí (uma pasta com o arquivo \"main\").");
        return;
    }
    std::string backup;
    if (is_dir(s0.c_str())) {
        char name[64];
        time_t now = time(NULL);
        strftime(name, sizeof name, "backup-%Y%m%d-%H%M%S", localtime(&now));
        backup = sr + "/" + name;
        if (rename(s0.c_str(), backup.c_str()) != 0) {
            if (!tmp.empty()) plat_remove_tree(tmp.c_str());
            g_save_msg = TR("The current save couldn't be moved aside: nothing changed.",
                            "Não deu para guardar o save atual: nada mudou.");
            return;
        }
    }
    bool ok = copy_save_tree(from, s0);
    if (!tmp.empty()) plat_remove_tree(tmp.c_str());
    if (!ok) {
        g_save_msg = std::string(TR("The save couldn't be copied.", "Não deu para copiar o save.")) +
                     (backup.empty() ? "" : std::string(TR(" Your previous save is in ", " O seu save anterior está em ")) + backup + ".");
        return;
    }
    fprintf(stderr, "[launcher] save imported from %s%s%s\n", pick.c_str(), backup.empty() ? "" : ", previous one in ", backup.c_str());
    g_save_failed = false;
    g_save_msg = std::string(TR("Save imported.", "Save importado.")) +
                 (backup.empty() ? "" : std::string(TR(" Your previous save was kept as a backup.", " O seu save anterior virou um backup.")));
}

// ------------------------------------------------------------------ the user's own Nintendo fonts (not shipped)
// runtime/hle/pl.c loads fonts/ first, else a close substitute (Hiragino Sans). Import copies recognized files only.
static const char *FONT_STD[] = {"nintendo_udsg-r_std_003.bfttf", "nintendo_udsg-r_std_003.ttf",
                                 "nintendo_udsgr_std_003.ttf", "nintendo_udsgr_std_003.bfttf"};
static const char *FONT_EXT[] = {"nintendo_ext_003.bfttf", "nintendo_ext_003.ttf"};
static std::vector<std::string> g_font_picks;
static std::string g_font_msg;

static bool have_font(const char *const *names, int n) {
    for (int i = 0; i < n; i++)
        if (file_exists(std::string("fonts/") + names[i])) return true;
    return false;
}

static void SDLCALL picked_fonts(void *, const char *const *files, int) {
    if (!files) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; files[i]; i++) g_font_picks.push_back(files[i]);
    pthread_mutex_unlock(&g_lock);
}

static void import_fonts() {
    pthread_mutex_lock(&g_lock);
    std::vector<std::string> picks;
    picks.swap(g_font_picks);
    pthread_mutex_unlock(&g_lock);
    if (picks.empty()) return;
    mkdir("fonts", 0755);
    int ok = 0, skipped = 0;
    for (auto &src : picks) {
        std::string base = src.substr(src.find_last_of('/') + 1), low = base;
        for (auto &c : low) c = (char)tolower(c);
        bool known = false;
        for (auto n : FONT_STD) known |= low == n;
        for (auto n : FONT_EXT) known |= low == n;
        if (!known) { skipped++; continue; }
        FILE *in = fopen(src.c_str(), "rb"), *out = fopen(("fonts/" + low).c_str(), "wb");
        if (in && out) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
            ok++;
        }
        if (in) fclose(in);
        if (out) fclose(out);
    }
    g_font_msg = std::to_string(ok) + " font file(s) imported" + (skipped ? ", " + std::to_string(skipped) + " not recognized" : "") +
                 ". Used from the next game start.";
}

static void remove_fonts() {
    for (auto n : FONT_STD) unlink((std::string("fonts/") + n).c_str());
    for (auto n : FONT_EXT) unlink((std::string("fonts/") + n).c_str());
    g_font_msg = "Imported fonts removed: the substitute font is used.";
}

// ------------------------------------------------------------------ helpers for the Mods and Saves pages
// A system tool beside the OS: Windows 10+ ships bsdtar (libarchive: .zip, .rar, .7z) as System32\tar.exe; macOS's
// tar is bsdtar too; Linux: bsdtar when installed, else GNU tar (.tar archives only)
static std::string system_tar(void) {
#ifdef _WIN32
    const char *sr = getenv("SystemRoot");
    return std::string(sr ? sr : "C:\\Windows") + "\\System32\\tar.exe";
#else
    return file_exists("/usr/bin/bsdtar") ? "/usr/bin/bsdtar" : "/usr/bin/tar";
#endif
}
static bool run_tool(const std::vector<const char *> &args, const char *log) {
    std::vector<const char *> av = args;
    av.push_back(NULL);
    PlatProc p = plat_spawn(av.data(), log, false);
    return p && plat_proc_wait(p, true) == 0;
}
static std::string lower(std::string s) {
    for (auto &c : s) c = (char)tolower((unsigned char)c);
    return s;
}
static std::string base_name(const std::string &p) {
    std::string s = p;
    while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    size_t k = s.find_last_of("/\\");
    return k == std::string::npos ? s : s.substr(k + 1);
}
static bool is_archive(const std::string &p) {
    std::string l = lower(p);
    for (const char *x : {".zip", ".rar", ".7z", ".tar", ".tar.gz", ".tgz"})
        if (l.size() > strlen(x) && !l.compare(l.size() - strlen(x), strlen(x), x)) return true;
    return false;
}
static std::string strip_archive_ext(std::string n) {
    std::string l = lower(n);
    for (const char *x : {".tar.gz", ".tgz", ".zip", ".rar", ".7z", ".tar"})
        if (l.size() > strlen(x) && !l.compare(l.size() - strlen(x), strlen(x), x)) return n.substr(0, n.size() - strlen(x));
    return n;
}
// a folder name that works on every OS: no separators or reserved characters, no trailing dots / spaces
static std::string safe_name(std::string n) {
    std::string o;
    for (char c : n) o += strchr("<>:\"/\\|?*", c) || (unsigned char)c < 32 ? '_' : c;
    while (!o.empty() && (o.back() == '.' || o.back() == ' ')) o.pop_back();
    while (!o.empty() && (o[0] == '.' || o[0] == '_' || o[0] == ' ')) o.erase(0, 1);  // (fs.c: those are off)
    return o.empty() ? "mod" : o;
}
static int count_files(const std::string &dir, int depth = 0) {
    if (depth > 12) return 0;
    DIR *d = opendir(dir.c_str());
    if (!d) return 0;
    int n = 0;
    while (struct dirent *e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        std::string p = dir + "/" + e->d_name;
        n += is_dir(p) ? count_files(p, depth + 1) : 1;
    }
    closedir(d);
    return n;
}
// newest file time and total size under dir
static void tree_stat(const std::string &dir, time_t &newest, unsigned long long &bytes, int depth = 0) {
    DIR *d = depth < 8 ? opendir(dir.c_str()) : NULL;
    if (!d) return;
    while (struct dirent *e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        std::string p = dir + "/" + e->d_name;
        struct stat st;
        if (stat(p.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) tree_stat(p, newest, bytes, depth + 1);
        else bytes += (unsigned long long)st.st_size, newest = st.st_mtime > newest ? st.st_mtime : newest;
    }
    closedir(d);
}
static std::string fmt_time(time_t t) {
    char b[64];
    strftime(b, sizeof b, g_pt ? "%d/%m/%Y, %H:%M" : "%Y-%m-%d, %H:%M", localtime(&t));
    return b;
}
static std::string fmt_size(unsigned long long n) {
    char b[32];
    if (n >= (1ull << 30)) snprintf(b, sizeof b, "%.1f GB", n / 1073741824.0);
    else if (n >= (1ull << 20)) snprintf(b, sizeof b, "%.1f MB", n / 1048576.0);
    else snprintf(b, sizeof b, "%llu KB", (n + 1023) / 1024);
    std::string s = b;
    if (g_pt) for (auto &c : s) if (c == '.') c = ',';
    return s;
}

// ------------------------------------------------------------------ mods (mods/<name>/romfs: runtime/services/fs.c)
// The list in the order fs.c layers them (settings mods_order, the rest by name: the first one wins where two replace
// the same file), each on unless it's in mods_off. Installed from a downloaded archive (.zip / .rar / .7z, by the
// system's tar) or a folder: the folder holding a romfs/ (or an arc/ - a romfs without its own folder) in it becomes
// mods/<name>/romfs. Mods of the game's code (exefs, IPS patches, cheats) are refused: this port has no such layer.
struct ModEntry { std::string name; bool on; bool violet; bool scarlet; int files; };
static std::vector<ModEntry> g_mods;
static pthread_mutex_t g_mod_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_mod_pick, g_mod_msg;  // a pick waiting to install; the last install's result
static std::string g_mod_installed;        // its folder name, for the UI thread to put first (g_mod_lock)
static bool g_mod_failed;
static std::atomic<bool> g_mod_busy{false}, g_mods_changed{true};

// The Brazilian Portuguese translation by PKG Traduções (https://pkgtraducoes.com.br/): not shipped with the port (its
// files are the game's texts), installed like any mod from the archive they publish - the Mods page offers their
// download and credits them, as they asked in exchange for the permission. LARECOMP_PTBR_URL overrides the link.
#define PTBR_DOWNLOAD_URL "https://drive.google.com/drive/folders/1Z_AzEoPSfvaUxr23TY9Lq2DbLgGoBmES"
#define PTBR_SITE_URL "https://pkgtraducoes.com.br/"
static bool mod_is_ptbr(const std::string &n) {  // (a folder named after a Portuguese translation: "Tradução PT-BR"...)
    std::string l = n;
    for (auto &c : l) c = (char)tolower((unsigned char)c);
    return l.find("tradu") != std::string::npos || l.find("pt-br") != std::string::npos || l.find("ptbr") != std::string::npos;
}

static void mods_reload(void) {
    std::vector<std::string> names;
    if (DIR *d = opendir("mods")) {
        while (struct dirent *e = readdir(d))
            if (e->d_name[0] != '.' && e->d_name[0] != '_' && is_dir(std::string("mods/") + e->d_name + "/romfs"))
                names.push_back(e->d_name);
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    std::vector<std::string> ordered;
    for (const char *p = g_settings.mods_order; *p;) {  // (listed ones that still exist, in their order)
        const char *bar = strchr(p, '|');
        std::string n(p, bar ? (size_t)(bar - p) : strlen(p));
        if (std::find(names.begin(), names.end(), n) != names.end() &&
            std::find(ordered.begin(), ordered.end(), n) == ordered.end())
            ordered.push_back(n);
        if (!bar) break;
        p = bar + 1;
    }
    for (auto &n : names)
        if (std::find(ordered.begin(), ordered.end(), n) == ordered.end()) ordered.push_back(n);
    g_mods.clear();
    for (auto &n : ordered)
        g_mods.push_back({n, !settings_list_has(g_settings.mods_off, n.c_str()),
                          !settings_list_has(g_settings.mods_violet_off, n.c_str()),
                          !settings_list_has(g_settings.mods_scarlet_off, n.c_str()),
                          count_files("mods/" + n + "/romfs")});
}
static void mods_store(void) {
    std::string order, off, v_off, s_off;
    for (auto &m : g_mods) {
        order += (order.empty() ? "" : "|") + m.name;
        if (!m.on) off += (off.empty() ? "" : "|") + m.name;
        if (!m.violet) v_off += (v_off.empty() ? "" : "|") + m.name;
        if (!m.scarlet) s_off += (s_off.empty() ? "" : "|") + m.name;
    }
    snprintf(g_settings.mods_order, sizeof g_settings.mods_order, "%s", order.c_str());
    snprintf(g_settings.mods_off, sizeof g_settings.mods_off, "%s", off.c_str());
    snprintf(g_settings.mods_violet_off, sizeof g_settings.mods_violet_off, "%s", v_off.c_str());
    snprintf(g_settings.mods_scarlet_off, sizeof g_settings.mods_scarlet_off, "%s", s_off.c_str());
    settings_save();
}

// the mod's romfs inside dir (a few levels down): a folder named romfs, or one holding arc/ (Pokémon Z-A's packs).
// exefs: a folder named exefs was seen (a code mod).
static std::string find_mod_romfs(const std::string &dir, int depth, bool &exefs) {
    if (depth > 5) return "";
    if (is_dir(dir + "/arc")) return dir;
    DIR *d = opendir(dir.c_str());
    if (!d) return "";
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == ".." || !is_dir(dir + "/" + n)) continue;
        if (lower(n) == "romfs") { closedir(d); return dir + "/" + n; }
        if (lower(n) == "exefs") exefs = true;
        sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) {
        std::string r = find_mod_romfs(s, depth + 1, exefs);
        if (!r.empty()) return r;
    }
    return "";
}

static void *mod_install_thread(void *) {
    pthread_mutex_lock(&g_mod_lock);
    std::string pick;
    pick.swap(g_mod_pick);
    pthread_mutex_unlock(&g_mod_lock);
    std::string msg;
    bool ok = false;
    mkdir("mods", 0755);
    const std::string tmp = "mods/.install";  // (fs.c skips '.' folders)
    plat_remove_tree(tmp.c_str());
    std::string base = pick, name = safe_name(strip_archive_ext(base_name(pick)));
    bool archive = !is_dir(pick);
    if (archive) {
        mkdir(tmp.c_str(), 0755);
        std::string tar = system_tar(), log = std::string(rt_data_root()) + "/mods/.install.log";
        if (!run_tool({tar.c_str(), "-x", "-f", pick.c_str(), "-C", tmp.c_str()}, log.c_str())) {
            msg = TR("That file couldn't be opened (a .zip, .rar or .7z is expected).",
                     "Não deu para abrir esse arquivo (precisa ser .zip, .rar ou .7z).");
            goto done;
        }
        remove(log.c_str());
        base = tmp;
    }
    {
        bool exefs = false;
        std::string romfs = find_mod_romfs(base, 0, exefs);
        if (romfs.empty()) {
            msg = exefs ? TR("This mod changes the game's code (exefs/pchtxt). Performance mods like 60 FPS are already built into PokeV-Recomp! For visual mods, use RomFS.",
                             "Esse mod altera o código binário (exefs/pchtxt). Ajustes como 60 FPS já são nativos do PokeV-Recomp! Para texturas e modelos, use mods com RomFS.")
                        : TR("No romfs folder in it: this doesn't look like a mod of the game's files.",
                             "Não tem pasta romfs: não parece um mod dos arquivos do jogo.");
            goto done;
        }
        // the mod's name: the folder around its romfs (as mods come: "<Name>/romfs"), else the file / folder name
        std::string parent = romfs.substr(0, romfs.find_last_of('/'));
        if (lower(base_name(romfs)) == "romfs" && parent != base && parent.size() > base.size()) name = safe_name(base_name(parent));
        std::string dst = "mods/" + name;
        for (int i = 2; file_exists(dst); i++) dst = "mods/" + name + " (" + std::to_string(i) + ")";
        name = dst.substr(5);
        mkdir(dst.c_str(), 0755);
        ok = archive ? plat_rename(romfs.c_str(), (dst + "/romfs").c_str()) == 0 : copy_save_tree(romfs, dst + "/romfs");
        if (!ok) {
            plat_remove_tree(dst.c_str());
            msg = TR("The mod couldn't be copied into the mods folder (disk full?).",
                     "Não deu para copiar o mod para a pasta de mods (disco cheio?).");
            goto done;
        }
        msg = std::string(TR("Installed: ", "Instalado: ")) + name;
        fprintf(stderr, "[launcher] mod installed: %s -> %s\n", pick.c_str(), dst.c_str());
    }
done:
    if (archive) plat_remove_tree(tmp.c_str());
    if (!ok) fprintf(stderr, "[launcher] mod install from %s: %s\n", pick.c_str(), msg.c_str());
    pthread_mutex_lock(&g_mod_lock);
    g_mod_msg = msg, g_mod_failed = !ok;
    if (ok) g_mod_installed = name;
    pthread_mutex_unlock(&g_mod_lock);
    g_mods_changed = true;
    g_mod_busy = false;
    return NULL;
}
static void mod_install(const std::string &path) {
    if (path.empty() || g_mod_busy.exchange(true)) return;
    pthread_mutex_lock(&g_mod_lock);
    g_mod_pick = path, g_mod_msg = TR("Installing...", "Instalando...");
    g_mod_failed = false;
    pthread_mutex_unlock(&g_mod_lock);
    pthread_t t;
    if (pthread_create(&t, NULL, mod_install_thread, NULL) == 0) pthread_detach(t);
    else g_mod_busy = false;
}
static void SDLCALL picked_mod(void *, const char *const *files, int) {
    if (files && files[0]) mod_install(files[0]);
}

// ------------------------------------------------------------------ saves (save/save_0 for Violet, save/scarlet/save_0 for Scarlet)
struct SaveBackup { std::string dir; time_t when; };
static std::vector<SaveBackup> g_backups;
static time_t g_save_time;
static unsigned long long g_save_bytes;
static bool g_save_scanned;
static std::string g_export_pick;

static void saves_scan(void) {
    g_save_time = 0, g_save_bytes = 0;
    std::string sr = save_root_for_slot(saves_slot_name()), s0 = sr + "/save_0";
    if (is_dir(s0.c_str())) tree_stat(s0.c_str(), g_save_time, g_save_bytes);
    g_backups.clear();
    if (DIR *d = opendir(sr.c_str())) {
        while (struct dirent *e = readdir(d)) {
            int Y, M, D, h, m, sec;
            if (sscanf(e->d_name, "backup-%4d%2d%2d-%2d%2d%2d", &Y, &M, &D, &h, &m, &sec) != 6) continue;
            struct tm tm = {};
            tm.tm_year = Y - 1900, tm.tm_mon = M - 1, tm.tm_mday = D, tm.tm_hour = h, tm.tm_min = m, tm.tm_sec = sec;
            tm.tm_isdst = -1;
            g_backups.push_back({sr + "/" + e->d_name, mktime(&tm)});
        }
        closedir(d);
    }
    std::sort(g_backups.begin(), g_backups.end(), [](const SaveBackup &a, const SaveBackup &b) { return a.when > b.when; });
    g_save_scanned = true;
}
// the current save moved aside as a dated backup ("" when there was none; false: it couldn't be)
static bool save_set_aside(std::string &backup) {
    backup.clear();
    std::string sr = save_root_for_slot(saves_slot_name()), s0 = sr + "/save_0";
    if (!is_dir(s0.c_str())) return true;
    ensure_save_root(sr);
    char name[64];
    time_t now = time(NULL);
    strftime(name, sizeof name, "backup-%Y%m%d-%H%M%S", localtime(&now));
    std::string base = sr + "/" + name;
    backup = base;
    for (int i = 2; file_exists(backup); i++) backup = base + "-" + std::to_string(i);
    return rename(s0.c_str(), backup.c_str()) == 0;
}
static void save_restore(const std::string &dir) {
    std::string backup;
    g_save_failed = true;
    if (!save_set_aside(backup)) { g_save_msg = TR("The current save couldn't be moved aside: nothing changed.",
                                                   "Não deu para guardar o save atual: nada mudou."); return; }
    std::string sr = save_root_for_slot(saves_slot_name()), s0 = sr + "/save_0";
    ensure_save_root(sr);
    if (!copy_save_tree(dir, s0)) {
        g_save_msg = TR("The backup couldn't be copied.", "Não deu para copiar o backup.");
        return;
    }
    fprintf(stderr, "[launcher] save restored from %s%s%s\n", dir.c_str(), backup.empty() ? "" : ", previous one in ",
            backup.c_str());
    g_save_failed = false;
    g_save_msg = TR("Backup restored. The save it replaced is now a backup too.",
                    "Backup restaurado. O save que estava antes também virou backup.");
}
static void SDLCALL picked_export(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_export_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}
static void save_export(void) {
    pthread_mutex_lock(&g_lock);
    std::string out;
    out.swap(g_export_pick);
    pthread_mutex_unlock(&g_lock);
    if (out.empty()) return;
    if (lower(out).size() < 4 || lower(out).compare(lower(out).size() - 4, 4, ".zip")) out += ".zip";
    std::string sr = save_root_for_slot(saves_slot_name());
    std::string tar = system_tar(), log = std::string(rt_data_root()) + "/" + sr + "/.export.log";
    remove(out.c_str());
    // -a: the archive type from the name (.zip)
    bool ok = run_tool({tar.c_str(), "-a", "-c", "-f", out.c_str(), "-C", sr.c_str(), "save_0"}, log.c_str());
    if (ok) remove(log.c_str());
    g_save_failed = !ok;
    g_save_msg = ok ? std::string(TR("Save exported to ", "Save exportado para ")) + out
                    : TR("The save couldn't be exported (save/.export.log says why).",
                         "Não deu para exportar o save (o motivo está em save/.export.log).");
    fprintf(stderr, "[launcher] save export to %s: %s\n", out.c_str(), ok ? "ok" : "failed");
}

// ------------------------------------------------------------------ cheats (save-backed via zaimport --cheat / PKHeX.Core)
extern "C" int game_in_play(void);
enum { CHEAT_CAT_ALL = 0, CHEAT_CAT_ITEMS = 1, CHEAT_CAT_TRAINING = 2, CHEAT_CAT_TMS = 3, CHEAT_CAT_SHINY = 4, N_CHEAT_CATS };
struct CheatEntry {
    const char *id;
    int category;
    const char *name_en, *name_pt;
    const char *desc_en, *desc_pt;
    bool has_qty;
    int default_qty, max_qty;
    bool supported;
    int qty;
    bool applied;
    bool toggle;  // ON/OFF read from the save (zaimport --query), not a quantity; left out of "Apply all in category"
    bool runtime; // ON/OFF kept in the settings (larecomp.ini), not in the save: never sent to zaimport
};
static CheatEntry g_cheats[] = {
    {"master_ball", CHEAT_CAT_ITEMS, "Master Balls", "Master Balls",
     "Set Master Ball quantity in your Balls pocket (1-999).", "Define a quantidade de Master Balls na mochila (1-999).",
     true, 99, 999, true, 99, false},
    {"shiny_charm", CHEAT_CAT_SHINY, "Shiny Charm", "Shiny Charm",
     "Adds the Shiny Charm to your Key Items. Can be turned off only while the Paldea Pokédex is incomplete.",
     "Adiciona o Shiny Charm aos Itens-chave. Só pode ser desligado enquanto a Pokédex de Paldea estiver incompleta.",
     false, 1, 1, true, 1, false, true},
    {"gold_bottle_cap", CHEAT_CAT_ITEMS, "Golden Bottle Caps", "Tampas Douradas",
     "Set Gold Bottle Cap quantity for Hyper Training (1-999).", "Define a quantidade de Gold Bottle Caps para Hyper Training (1-999).",
     true, 99, 999, true, 99, false},
    {"rare_candy", CHEAT_CAT_TRAINING, "Rare Candies", "Rare Candies",
     "Set Rare Candy quantity in your Items pocket (1-999).", "Define a quantidade de Rare Candies na mochila (1-999).",
     true, 99, 999, true, 99, false},
    {"exp_candy_xs", CHEAT_CAT_TRAINING, "Exp. Candies XS", "Exp. Candies XS",
     "Set Exp. Candy XS quantity in your Items pocket (1-999); replaces the current amount, not added to it.",
     "Define a quantidade de Exp. Candy XS na mochila (1-999); substitui a quantidade atual, não soma.",
     true, 99, 999, true, 99, false},
    {"exp_candy_s", CHEAT_CAT_TRAINING, "Exp. Candies S", "Exp. Candies S",
     "Set Exp. Candy S quantity in your Items pocket (1-999); replaces the current amount, not added to it.",
     "Define a quantidade de Exp. Candy S na mochila (1-999); substitui a quantidade atual, não soma.",
     true, 99, 999, true, 99, false},
    {"exp_candy_m", CHEAT_CAT_TRAINING, "Exp. Candies M", "Exp. Candies M",
     "Set Exp. Candy M quantity in your Items pocket (1-999); replaces the current amount, not added to it.",
     "Define a quantidade de Exp. Candy M na mochila (1-999); substitui a quantidade atual, não soma.",
     true, 99, 999, true, 99, false},
    {"exp_candy_l", CHEAT_CAT_TRAINING, "Exp. Candies L", "Exp. Candies L",
     "Set Exp. Candy L quantity in your Items pocket (1-999); replaces the current amount, not added to it.",
     "Define a quantidade de Exp. Candy L na mochila (1-999); substitui a quantidade atual, não soma.",
     true, 99, 999, true, 99, false},
    {"exp_candy_xl", CHEAT_CAT_TRAINING, "Exp. Candies XL", "Exp. Candies XL",
     "Set Exp. Candy XL quantity in your Items pocket (1-999); replaces the current amount, not added to it.",
     "Define a quantidade de Exp. Candy XL na mochila (1-999); substitui a quantidade atual, não soma.",
     true, 99, 999, true, 99, false},
    {"ability_capsule", CHEAT_CAT_TRAINING, "Ability Capsules", "Cápsulas de Habilidade",
     "Set Ability Capsule quantity to switch standard abilities (1-999).", "Define a quantidade de Ability Capsules para trocar habilidades padrão (1-999).",
     true, 99, 999, true, 99, false},
    {"ability_patch", CHEAT_CAT_TRAINING, "Ability Patches", "Patches de Habilidade",
     "Set Ability Patch quantity to switch Hidden Abilities (1-999).", "Define a quantidade de Ability Patches para trocar habilidades ocultas (1-999).",
     true, 99, 999, true, 99, false},
    {"all_tms", CHEAT_CAT_TMS, "All TMs", "Todas as TMs",
     "Unlock all legal Technical Machines for your save revision with at least this quantity (1-999).",
     "Desbloqueia todas as TMs legais para a revisão do seu save com pelo menos esta quantidade (1-999).",
     true, 1, 999, true, 1, false},
    // Higher Shiny Rate: g_settings.sv_higher_shiny_rate (runtime/hle/sv_shiny_rate.c). Wild encounters only: Tera Raids,
    // eggs, fixed encounters, raid partners and shiny-locked Pokémon are never touched; the save isn't edited.
    {"higher_shiny_rate", CHEAT_CAT_SHINY, "Higher Shiny Rate", "Higher Shiny Rate",
     "Wild Pokémon only: 64x the shiny draws (192 with the Shiny Charm). Not raids, eggs or fixed encounters.",
     "Só Pokémon selvagens: 64x os sorteios de shiny (192 com o Shiny Charm). Não vale para raids, ovos ou encontros fixos.",
     false, 0, 0, true, 0, false, false, true},
    // Tera Raid Shiny Cheat: g_settings.sv_tera_raid_shiny (runtime/hle/sv_tera_raid_shiny.c). Normal offline Paldea
    // raids only: the generation uses another seed of the same encounter whose Pokémon is shiny (all of it from that
    // seed: legal); event and black raids, raid partners and the den's seed in the save are never touched.
    {"tera_raid_shiny", CHEAT_CAT_SHINY, "Tera Raid Shiny Cheat", "Tera Raid Shiny Cheat",
     "Normal Paldea Tera Raids, offline: the raid Pokémon is shiny. Same species, stars and Tera Type; its IVs, nature, "
     "ability and size are those of the shiny version. Not event or black raids.",
     "Tera Raids normais de Paldea, offline: o Pokémon da raid é shiny. Mesma espécie, estrelas e Tera Type; IVs, "
     "natureza, habilidade e tamanho são os da versão shiny. Não vale para raids de evento ou pretas.",
     false, 0, 0, true, 0, false, false, true},
};
// a runtime entry's setting (larecomp.ini)
static bool *cheat_runtime_flag(const CheatEntry &c) {
    if (!strcmp(c.id, "tera_raid_shiny")) return &g_settings.sv_tera_raid_shiny;
    return &g_settings.sv_higher_shiny_rate;
}
static void raid_tables_kick(void);
static int g_cheat_cat = CHEAT_CAT_ALL;
static char g_cheat_search[64] = "";
static std::string g_cheat_msg;
static bool g_cheat_failed;

// Parse a manually entered cheat quantity; rejects empty/non-digit/non-positive text (keeps current_qty)
// and clamps values above max_qty to max_qty.
static int cheat_parse_clamp_qty(const char *text, int current_qty, int max_qty) {
    if (!text) return current_qty;
    while (*text == ' ' || *text == '\t') text++;
    if (!*text) return current_qty;
    long long val = 0;
    for (const char *p = text; *p; p++) {
        if (*p == ' ' || *p == '\t') {
            while (*p == ' ' || *p == '\t') p++;
            if (*p) return current_qty;
            break;
        }
        if (*p < '0' || *p > '9') return current_qty;
        val = val * 10 + (*p - '0');
        if (val > max_qty) return max_qty;
    }
    if (val < 1) return current_qty;
    return (int)val;
}

// Copy current save_0 into backup-YYYYMMDD-HHMMSS without removing save_0 (so Saves tab can restore it anytime).
static bool cheat_backup_save(const std::string &slot, std::string &backup_dir) {
    backup_dir.clear();
    std::string sr = save_root_for_slot(slot.c_str()), s0 = sr + "/save_0";
    if (!is_dir(s0.c_str()) || !file_exists(s0 + "/main")) return false;
    ensure_save_root(sr);
    char name[64];
    time_t now = time(NULL);
    strftime(name, sizeof name, "backup-%Y%m%d-%H%M%S", localtime(&now));
    std::string base = sr + "/" + name;
    backup_dir = base;
    for (int i = 2; file_exists(backup_dir); i++) backup_dir = base + "-" + std::to_string(i);
    return copy_save_tree(s0, backup_dir);
}

// The Shiny Charm toggle's state, read from the save itself (zaimport --cheat --query shiny_charm: read-only) whenever
// the selected game or its save file changes, and after every edit. Nothing is offered while it can't be read: no OFF
// from a presumed state. can_remove comes from zaimport (owned, and the Paldea Pokédex known to be incomplete).
struct CheatToggleState {
    std::string key;  // slot | save size | save mtime: re-queried when it changes
    bool valid, owned, dex_known, dex_complete, can_remove;
    std::string err;
};
static CheatToggleState g_shiny_state;

// Parses "state: owned=1 pokedex_known=1 pokedex_complete=0 can_remove=1 ..."; false unless every field is there.
static bool cheat_parse_state(const char *line, CheatToggleState &st) {
    if (!line || strncmp(line, "state:", 6)) return false;
    struct { const char *name; bool *dst; } f[4] = {{"owned=", &st.owned}, {"pokedex_known=", &st.dex_known},
                                                    {"pokedex_complete=", &st.dex_complete}, {"can_remove=", &st.can_remove}};
    for (auto &e : f) {
        const char *p = strstr(line, e.name);
        if (!p) return false;
        p += strlen(e.name);
        if (*p != '0' && *p != '1') return false;
        *e.dst = *p == '1';
    }
    // (never trust a remove the helper didn't vouch for)
    if (st.can_remove && !(st.owned && st.dex_known && !st.dex_complete)) return false;
    return true;
}

// Runs the save helper with args (after "--cheat --save <main> --game <slot>"); returns its exit status (-1 when it
// couldn't start) and its last output line.
static int cheat_run_tool(const char *slot, const std::vector<const char *> &extra, std::string &last_line) {
    last_line.clear();
    std::string sr = save_root_for_slot(slot), main_path = sr + "/save_0/main";
    char tool[1100];
    if (!rt_resource("zaimport/zaimport" PLAT_EXE_SUFFIX, "build/zaimport/zaimport" PLAT_EXE_SUFFIX, tool, sizeof tool)) {
        last_line = "error: save editor helper (zaimport) is missing";
        return -1;
    }
    std::string log = sr + "/.cheat-query.log";
    std::vector<const char *> argv = {tool, "--cheat", "--save", main_path.c_str(), "--game", slot};
    for (const char *a : extra) argv.push_back(a);
    argv.push_back(NULL);
    PlatProc p = plat_spawn(argv.data(), log.c_str(), false);
    if (!p) {
        last_line = "error: failed to start the save editor helper";
        return -1;
    }
    int r = plat_proc_wait(p, true);
    if (FILE *f = fopen(log.c_str(), "rb")) {
        char buf[2048];
        size_t k = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[k] = 0;
        while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) buf[--k] = 0;
        char *nl = strrchr(buf, '\n');
        last_line = nl ? nl + 1 : buf;
    }
    remove(log.c_str());
    return r;
}

static void cheat_refresh_shiny(const char *slot, bool force) {
    std::string s0 = save_slot0_for_slot(slot), main_path = s0 + "/main";
    struct stat sb;
    std::string key = std::string(slot) + "|";
    if (stat(main_path.c_str(), &sb) == 0) key += std::to_string((long long)sb.st_size) + "|" + std::to_string((long long)sb.st_mtime);
    if (!force && key == g_shiny_state.key) return;
    CheatToggleState st = {};
    st.key = key;
    pthread_mutex_lock(&g_lock);
    bool job_busy = !g_job.empty();
    pthread_mutex_unlock(&g_lock);
    if (!file_exists(main_path)) {
        st.err = TR("No save file found for this game yet.", "Nenhum save encontrado para este jogo ainda.");
    } else if (game_in_play() || job_busy) {
        st.key.clear();  // (try again once the game is closed)
        st.err = TR("Close the game to read the save.", "Feche o jogo para ler o save.");
    } else {
        std::string last;
        int r = cheat_run_tool(slot, {"--query", "shiny_charm"}, last);
        if (r == 0 && cheat_parse_state(last.c_str(), st)) {
            st.valid = true;
        } else {
            st = {};
            st.key = key;
            st.err = std::string(TR("Couldn't read the save: ", "Não foi possível ler o save: ")) +
                     (!strncmp(last.c_str(), "error: ", 7) ? last.c_str() + 7 : (last.empty() ? "unknown error" : last.c_str()));
        }
        fprintf(stderr, "[launcher] shiny charm state (%s): %s\n", slot, last.c_str());
    }
    g_shiny_state = st;
}

static bool cheats_apply(const char *slot, const std::vector<int> &indices, const char *remove_id = NULL) {
    g_cheat_failed = true;
    if (indices.empty() && !remove_id) {
        g_cheat_msg = TR("No cheats selected in this view.", "Nenhum cheat selecionado nesta categoria.");
        return false;
    }
    pthread_mutex_lock(&g_lock);
    bool job_busy = !g_job.empty();
    pthread_mutex_unlock(&g_lock);
    if (game_in_play() || job_busy) {
        g_cheat_msg = TR("Close the game and wait for setup to finish before editing saves.",
                         "Feche o jogo e aguarde a preparação terminar antes de editar saves.");
        return false;
    }
    std::string sr = save_root_for_slot(slot), s0 = sr + "/save_0", main_path = s0 + "/main";
    if (!file_exists(main_path)) {
        g_cheat_msg = TR("No save file found for this game yet. Launch and save at least once first.",
                         "Nenhum arquivo de save encontrado para este jogo. Abra e salve pelo menos uma vez antes.");
        return false;
    }
    char tool[1100];
    if (!rt_resource("zaimport/zaimport" PLAT_EXE_SUFFIX, "build/zaimport/zaimport" PLAT_EXE_SUFFIX, tool, sizeof tool)) {
        g_cheat_msg = TR("Save editor helper (zaimport) is missing from this build.",
                         "O utilitário de edição de save (zaimport) não foi encontrado nesta build.");
        return false;
    }
    std::string backup_dir;
    if (!cheat_backup_save(slot, backup_dir)) {
        g_cheat_msg = TR("Could not create automatic save backup: nothing was modified.",
                         "Não foi possível criar o backup automático do save: nada foi alterado.");
        return false;
    }

    std::vector<std::string> specs;
    if (remove_id) specs.push_back(remove_id);
    for (int idx : indices) {
        if (idx < 0 || idx >= (int)(sizeof g_cheats / sizeof *g_cheats) || !g_cheats[idx].supported ||
            g_cheats[idx].runtime)
            continue;  // (a runtime option is a setting, not a save edit)
        int q = g_cheats[idx].qty;
        if (q < 1) q = 1;
        if (q > g_cheats[idx].max_qty) q = g_cheats[idx].max_qty;
        g_cheats[idx].qty = q;
        specs.push_back(std::string(g_cheats[idx].id) + ":" + std::to_string(q));
    }
    if (specs.empty()) {
        g_cheat_msg = TR("No supported cheats selected.", "Nenhum cheat suportado selecionado.");
        return false;
    }

    std::string log = sr + "/.cheat.log";
    std::vector<const char *> argv = {tool, "--cheat", "--save", main_path.c_str(), "--game", slot};
    for (auto &sp : specs) argv.push_back(remove_id ? "--remove" : "--apply"), argv.push_back(sp.c_str());
    argv.push_back(NULL);

    PlatProc p = plat_spawn(argv.data(), log.c_str(), false);
    if (!p) {
        g_cheat_msg = TR("Failed to start save editor helper.", "Falha ao iniciar o utilitário de edição de save.");
        return false;
    }
    int r = plat_proc_wait(p, true);
    char last[512] = "";
    if (FILE *f = fopen(log.c_str(), "rb")) {
        char buf[2048];
        size_t k = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[k] = 0;
        while (k && (buf[k - 1] == '\n' || buf[k - 1] == '\r')) buf[--k] = 0;
        char *nl = strrchr(buf, '\n');
        snprintf(last, sizeof last, "%s", nl ? nl + 1 : buf);
    }
    remove(log.c_str());

    if (r != 0) {
        const char *reason = !strncmp(last, "error: ", 7) ? last + 7 : (*last ? last : "unknown error");
        g_cheat_msg = std::string(TR("Save validation/edit failed (original save untouched): ",
                                     "Falha na validação/edição do save (save original intacto): ")) + reason;
        return false;
    }

    for (int idx : indices) {
        if (idx >= 0 && idx < (int)(sizeof g_cheats / sizeof *g_cheats) && g_cheats[idx].supported)
            g_cheats[idx].applied = true;
    }
    g_save_scanned = false;
    g_shiny_state.key.clear();  // (re-read from the edited save)
    g_cheat_failed = false;
    g_cheat_msg = std::string(TR("Applied and verified! Backup saved at: ",
                                 "Aplicado e verificado! Backup salvo em: ")) + backup_dir;
    return true;
}

// ------------------------------------------------------------------ screen
// ZA Recomp's start screen (2026-10-27, its own look - not LAS Recomp's): a top bar (logo, version, the pages Play,
// Mods, Saves, Settings and About, PT | EN), the page under it over a night city of our own (drawn here: nothing of
// the game's), a status bar at the bottom. Layout in 1280 x 720 units scaled to the window's height.
static ImFont *g_font_title, *g_font_menu, *g_font_small;  // (the in-game menu's tabs and the first-play questions)
static ImFont *F_BODY, *F_SMALL, *F_LABEL, *F_H2, *F_H1, *F_BTN;  // the start screen's own sizes
static float g_fb = 1;  // pixel size per unit of a font's nominal size (Baloo 2 runs small: 1.5)
static float g_s = 1;   // window pixels per layout unit
static ImVec2 g_o;      // the window's top left
static float W_ = 1280, H_ = 720;  // the window in layout units
extern "C" int g_start_screen;  // runtime/hle/warp.c: the start screen is up (no game loaded: don't read its memory)
void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float));  // menu.mm
void menu_tabs_focus(bool first_tab);
extern int g_tab_request_ext;
extern "C" void menu_apply_window_requests(void *sdl_window);
// The Randomizer tab's Play / Play Now on the start screen (rando_tab.mm, Link's Awakening): start with that seed
static bool g_play_pending;
extern "C" void launcher_play_seed(const char *seed) {
    snprintf(g_settings.rando_seed, sizeof g_settings.rando_seed, "%s", seed ? seed : "");
    g_play_pending = true;
}

static const ImU32 C_TEXT = IM_COL32(238, 243, 246, 255), C_SOFT = IM_COL32(194, 209, 219, 255),
                   C_MUTED = IM_COL32(159, 179, 194, 255), C_GOLD = IM_COL32(242, 181, 68, 255),
                   C_GOLD_HI = IM_COL32(255, 215, 122, 255), C_TEAL = IM_COL32(63, 208, 201, 255),
                   C_GREEN = IM_COL32(74, 208, 138, 255), C_RED = IM_COL32(255, 138, 112, 255),
                   C_INK = IM_COL32(27, 20, 5, 255), C_PANEL = IM_COL32(8, 19, 31, 218),
                   C_LINE = IM_COL32(255, 255, 255, 28), C_GLASS = IM_COL32(255, 255, 255, 16);

static ImVec2 P(float x, float y) { return ImVec2(g_o.x + x * g_s, g_o.y + y * g_s); }
// the last item is hovered, or has the keyboard / controller cursor while that cursor shows (not the focus a mouse
// user never sees)
static bool item_hot(void) { return ImGui::IsItemHovered() || (ImGui::IsItemFocused() && GImGui->NavCursorVisible); }
static ImVec2 S(float w, float h) { return ImVec2(w * g_s, h * g_s); }
// text of `size` units (the design's px at 720p); wrap: units, 0 = one line. Returns its size in units.
static ImVec2 text_size(ImFont *f, float size, const char *t, float wrap = 0) {
    ImVec2 v = f->CalcTextSizeA(size * g_fb * g_s, FLT_MAX, wrap * g_s, t);
    return ImVec2(v.x / g_s, v.y / g_s);
}
static ImVec2 text(ImDrawList *dl, ImFont *f, float size, float x, float y, ImU32 col, const char *t, float wrap = 0) {
    dl->AddText(f, size * g_fb * g_s, P(x, y), col, t, NULL, wrap * g_s);
    return text_size(f, size, t, wrap);
}
static void panel(ImDrawList *dl, float x, float y, float w, float h, ImU32 fill = C_PANEL, ImU32 border = C_LINE,
                  float r = 18) {
    dl->AddRectFilled(P(x, y), P(x + w, y + h), fill, r * g_s);
    if (border) dl->AddRect(P(x, y), P(x + w, y + h), border, r * g_s, 0, 1.2f * g_s);
}

// line icons, drawn (the fonts have none): size = the box's side in units, centred on cx, cy
enum Icon { IC_NONE, IC_PLAY, IC_FOLDER, IC_UP_ARROW, IC_DOWN_ARROW, IC_CHECK, IC_CHEV_UP, IC_CHEV_DOWN, IC_TRASH,
            IC_LAYERS, IC_SAVE, IC_RESTORE, IC_GLOBE };
static void icon(ImDrawList *dl, int k, float cx, float cy, float size, ImU32 col) {
    float u = size / 24, t = 2.0f * u * g_s;
    auto Q = [&](float x, float y) { return P(cx + (x - 12) * u, cy + (y - 12) * u); };
    auto L = [&](float x0, float y0, float x1, float y1) { dl->AddLine(Q(x0, y0), Q(x1, y1), col, t); };
    switch (k) {
    case IC_PLAY: dl->AddTriangleFilled(Q(7, 4), Q(20, 12), Q(7, 20), col); break;
    case IC_FOLDER: {
        ImVec2 p[] = {Q(3, 6), Q(9, 6), Q(11, 8), Q(21, 8), Q(21, 19), Q(3, 19)};
        dl->AddPolyline(p, 6, col, ImDrawFlags_Closed, t);
        break;
    }
    case IC_UP_ARROW: L(12, 16, 12, 4), L(7, 9, 12, 4), L(17, 9, 12, 4), L(4, 20, 20, 20); break;
    case IC_DOWN_ARROW: L(12, 4, 12, 16), L(7, 11, 12, 16), L(17, 11, 12, 16), L(4, 20, 20, 20); break;
    case IC_CHECK: L(5, 12, 10, 17), L(10, 17, 19, 7); break;
    case IC_CHEV_UP: L(6, 15, 12, 9), L(12, 9, 18, 15); break;
    case IC_CHEV_DOWN: L(6, 9, 12, 15), L(12, 15, 18, 9); break;
    case IC_TRASH: L(4, 7, 20, 7), L(9, 7, 9, 4), L(9, 4, 15, 4), L(15, 4, 15, 7), L(6, 7, 7, 20), L(7, 20, 17, 20),
                   L(17, 20, 18, 7); break;
    case IC_LAYERS: {
        ImVec2 a[] = {Q(12, 3), Q(21, 8), Q(12, 13), Q(3, 8)};
        dl->AddPolyline(a, 4, col, ImDrawFlags_Closed, t);
        L(3, 13, 12, 18), L(12, 18, 21, 13);
        break;
    }
    case IC_SAVE: {
        ImVec2 a[] = {Q(5, 3), Q(16, 3), Q(19, 6), Q(19, 21), Q(5, 21)};
        dl->AddPolyline(a, 5, col, ImDrawFlags_Closed, t);
        L(8, 3, 8, 9), L(8, 9, 16, 9), L(16, 9, 16, 3);
        break;
    }
    case IC_RESTORE:
        dl->PathArcTo(Q(12, 12), 8 * u * g_s, 3.14159f * 1.15f, 3.14159f * 2.95f, 20);
        dl->PathStroke(col, 0, t);
        L(4, 4, 4, 8), L(4, 8, 8, 8);
        break;
    case IC_GLOBE:
        dl->AddCircle(Q(12, 12), 9 * u * g_s, col, 24, t);
        dl->AddEllipse(Q(12, 12), ImVec2(4 * u * g_s, 9 * u * g_s), col, 0, 24, t);
        L(3, 12, 21, 12);
        break;
    }
}
// the project's mark: a hexagon with a Z (drawn: no image file)
static void logo(ImDrawList *dl, float x, float y, float size) {
    float u = size / 30;
    auto Q = [&](float a, float b) { return P(x + a * u, y + b * u); };
    dl->AddCircle(Q(15, 15), 13 * u, C_GOLD, 32, 2 * u * g_s);
    dl->AddLine(Q(15, 2), Q(15, 28), C_GOLD, 1.5f * u * g_s);
    dl->AddLine(Q(2, 15), Q(28, 15), C_GOLD, 1.5f * u * g_s);
    ImVec2 a_pts[] = {Q(9.5f, 22), Q(15, 8), Q(20.5f, 22)};
    dl->AddPolyline(a_pts, 3, C_TEXT, 0, 2.2f * u * g_s);
    dl->AddLine(Q(11.5f, 17), Q(18.5f, 17), C_TEXT, 2.0f * u * g_s);
}

// A button. kind: primary (gold), secondary (glass), ghost (text), tab. w <= 0: as wide as its text. True when pressed.
enum { BTN_PRIMARY, BTN_SECONDARY, BTN_GHOST, BTN_DANGER };
static bool button(const char *id, const char *label, float x, float y, float w, float h, int kind, bool enabled = true,
                   int ic = IC_NONE, ImFont *f = NULL, float fs = 15, bool default_focus = false) {
    if (!f) f = F_LABEL;
    float isz = fs * 1.15f, pad = h * 0.42f, tw = text_size(f, fs, label).x, gap = ic ? isz * 0.55f : 0;
    if (w <= 0) w = tw + 2 * pad + (ic ? isz + gap : 0);
    ImGui::SetCursorScreenPos(P(x, y));
    ImGui::BeginDisabled(!enabled);
    bool pressed = ui_invisible_button(id, S(w, h), ImGuiButtonFlags_EnableNav);
    if (default_focus) ImGui::SetItemDefaultFocus();
    bool hot = enabled && item_hot();
    ImGui::EndDisabled();
    if (hot && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float r = fminf(14, h * 0.3f);
    ImU32 fg = C_TEXT;
    if (!enabled && kind == BTN_GHOST) {
        fg = IM_COL32(159, 179, 194, 70);  // (an arrow with nowhere to go: just faded)
    } else if (!enabled) {
        dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 14), r * g_s);
        dl->AddRect(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 30), r * g_s, 0, 1.2f * g_s);
        fg = C_MUTED;
    } else if (kind == BTN_PRIMARY) {
        dl->AddRectFilled(P(x, y + 4), P(x + w, y + h + 6), IM_COL32(242, 181, 68, hot ? 70 : 40), r * g_s);  // (glow)
        dl->AddRectFilled(P(x, y), P(x + w, y + h), hot ? IM_COL32(255, 206, 102, 255) : C_GOLD, r * g_s);
        dl->AddRectFilled(P(x + 2, y + 2), P(x + w - 2, y + h * 0.48f), IM_COL32(255, 255, 255, hot ? 46 : 30), r * g_s,
                          ImDrawFlags_RoundCornersTop);
        fg = C_INK;
    } else if (kind == BTN_SECONDARY || kind == BTN_DANGER) {
        dl->AddRectFilled(P(x, y), P(x + w, y + h), hot ? IM_COL32(255, 255, 255, 34) : C_GLASS, r * g_s);
        dl->AddRect(P(x, y), P(x + w, y + h), kind == BTN_DANGER ? IM_COL32(255, 138, 112, hot ? 200 : 120)
                                              : IM_COL32(255, 255, 255, hot ? 90 : 42), r * g_s, 0, 1.2f * g_s);
        if (kind == BTN_DANGER) fg = C_RED;
    } else {
        if (hot) dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 22), r * g_s);
        fg = hot ? C_TEXT : C_SOFT;
    }
    float cx = x + (w - tw - (ic ? isz + gap : 0)) / 2, th = text_size(f, fs, label).y;
    if (ic) icon(dl, ic, cx + isz / 2, y + h / 2, isz, fg), cx += isz + gap;
    text(dl, f, fs, cx, y + (h - th) / 2, fg, label);
    return pressed;
}
// an on / off switch (a button: A / click flips it)
static bool toggle(const char *id, bool *v, float x, float y) {
    float w = 54, h = 30;
    ImGui::SetCursorScreenPos(P(x, y));
    bool pressed = ui_invisible_button(id, S(w, h), ImGuiButtonFlags_EnableNav);
    bool hot = item_hot();
    if (pressed) *v = !*v;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(P(x, y), P(x + w, y + h), *v ? IM_COL32(63, 191, 127, 255) : IM_COL32(255, 255, 255, hot ? 70 : 46),
                      h / 2 * g_s);
    float kx = *v ? x + w - h / 2 : x + h / 2;
    dl->AddCircleFilled(P(kx, y + h / 2), (h / 2 - 3) * g_s, *v ? IM_COL32(255, 255, 255, 255) : C_SOFT);
    return pressed;
}

// ---- the background: a night of our own for Pokémon Violet (a violet sky, an aurora, a crescent moon, a mountain with
// a crater and a cyan light rising from it through rings and hexagons, a town's lights on the hills), drawn to cover the
// window (a 1280 x 720 picture, cropped to the window's shape). No game artwork. tools/sv/make_icon.py draws the icon
// from the same picture.
static void draw_art(ImDrawList *dl, ImVec2 o, ImVec2 ds) {
    float k = fmaxf(ds.x / 1280, ds.y / 720);
    ImVec2 off(o.x + (ds.x - 1280 * k) / 2, o.y + (ds.y - 720 * k) / 2);
    auto A = [&](float x, float y) { return ImVec2(off.x + x * k, off.y + y * k); };
    auto band = [&](float y0, float y1, ImU32 a, ImU32 b) { dl->AddRectFilledMultiColor(A(0, y0), A(1280, y1), a, a, b, b); };
    auto poly = [&](const short (*p)[2], int n, ImU32 col) {  // (a silhouette: any shape, at most 24 points)
        ImVec2 v[24];
        for (int i = 0; i < n; i++) v[i] = A(p[i][0], p[i][1]);
        dl->AddConcavePolyFilled(v, n, col);
    };
    band(0, 360, IM_COL32(9, 6, 24, 255), IM_COL32(26, 15, 58, 255));
    band(360, 590, IM_COL32(26, 15, 58, 255), IM_COL32(52, 28, 96, 255));
    band(590, 720, IM_COL32(52, 28, 96, 255), IM_COL32(78, 44, 120, 255));
    for (int i = 0; i < 18; i++)  // (a soft violet aurora up left: stacked translucent discs)
        dl->AddCircleFilled(A(320, 150), (640 - i * 34) * k, IM_COL32(124, 92, 255, 3), 64);
    for (int i = 0; i < 12; i++)  // (its cyan edge)
        dl->AddCircleFilled(A(150, 60), (420 - i * 30) * k, IM_COL32(64, 224, 232, 2), 64);
    static const float stars[][4] = {{64, 48, 1.2f, .8f}, {142, 110, .9f, .6f}, {230, 36, 1.4f, .9f}, {318, 88, .8f, .5f},
                                     {402, 22, 1.1f, .7f}, {470, 140, .9f, .5f}, {556, 64, 1.3f, .8f}, {640, 30, .8f, .6f},
                                     {712, 118, 1, .6f}, {790, 52, 1.4f, .9f}, {860, 96, .9f, .5f}, {934, 28, 1.1f, .7f},
                                     {1180, 60, 1.2f, .8f}, {1240, 132, .9f, .6f}, {1112, 210, .8f, .5f}, {96, 190, 1, .5f},
                                     {276, 226, .8f, .4f}, {602, 198, .9f, .4f}, {760, 250, .8f, .4f}, {1004, 170, 1, .5f}};
    float tw = (float)ImGui::GetTime();
    for (int i = 0; i < 20; i++) {  // (a slow twinkle)
        float a = stars[i][3] * (0.75f + 0.25f * sinf(tw * 1.3f + i * 1.7f));
        dl->AddCircleFilled(A(stars[i][0], stars[i][1]), stars[i][2] * k * 1.2f, IM_COL32(232, 226, 250, (int)(a * 255)));
    }
    dl->AddCircleFilled(A(1060, 132), 38 * k, IM_COL32(244, 230, 191, 235), 48);  // crescent moon
    dl->AddCircleFilled(A(1076, 120), 35 * k, IM_COL32(14, 9, 34, 255), 48);
    static const short far_[][2] = {{0, 470}, {70, 440}, {150, 468}, {230, 420}, {300, 455}, {380, 430}, {470, 474},
                                    {540, 446}, {610, 470}, {700, 452}, {1100, 460}, {1180, 440}, {1230, 418}, {1280, 446},
                                    {1280, 720}, {0, 720}};
    poly(far_, 16, IM_COL32(36, 22, 78, 255));  // the far range
    for (int i = 0; i < 16; i++)  // a violet glow behind the mountain, low right
        dl->AddCircleFilled(A(880, 560), (560 - i * 32) * k, IM_COL32(124, 92, 255, 5), 64);
    dl->AddRectFilledMultiColor(A(872, 60), A(888, 440), IM_COL32(120, 226, 255, 0), IM_COL32(120, 226, 255, 0),
                                IM_COL32(120, 226, 255, 80), IM_COL32(120, 226, 255, 80));  // the light rising from the crater
    static const short massif[][2] = {{540, 720}, {560, 612}, {640, 560}, {700, 575}, {760, 500}, {800, 515}, {836, 440},
                                      {852, 452}, {866, 428}, {880, 446}, {894, 428}, {910, 455}, {930, 445}, {975, 520},
                                      {1010, 505}, {1070, 585}, {1120, 570}, {1210, 640}, {1280, 620}, {1280, 720}};
    poly(massif, 20, IM_COL32(20, 11, 48, 255));  // the mountain, a crater at its top
    static const short lit[][2] = {{866, 428}, {852, 452}, {836, 440}, {800, 515}, {824, 508}, {842, 470}, {856, 482},
                                   {872, 438}};
    poly(lit, 8, IM_COL32(46, 28, 98, 255));  // (its lit left face)
    for (int i = 0; i < 16; i++)  // the glow at the crater's mouth
        dl->AddCircleFilled(A(880, 440), (84 - i * 5) * k, IM_COL32(120, 226, 255, 5), 48);
    float ring_a = 0.75f + 0.25f * sinf(tw * 0.9f);  // (the rings widen as they rise, inside a faint hexagon; a slow pulse)
    dl->AddNgon(A(880, 300), 104 * k, IM_COL32(110, 230, 255, 34), 6, 1.5f * k);
    dl->AddEllipse(A(880, 404), ImVec2(34 * k, 7 * k), IM_COL32(110, 230, 255, (int)(215 * ring_a)), 0, 40, 2 * k);
    dl->AddEllipse(A(880, 352), ImVec2(48 * k, 10 * k), IM_COL32(110, 230, 255, (int)(150 * ring_a)), 0, 40, 2 * k);
    dl->AddEllipse(A(880, 292), ImVec2(64 * k, 13 * k), IM_COL32(110, 230, 255, (int)(100 * ring_a)), 0, 48, 2 * k);
    static const short hex[][4] = {{1012, 248, 22, 46}, {764, 214, 16, 38}, {1134, 330, 14, 34}, {690, 330, 10, 30}};
    for (auto &x : hex) dl->AddNgon(A(x[0], x[1]), x[2] * k, IM_COL32(110, 230, 255, x[3]), 6, 1.5f * k);
    dl->AddCircleFilled(A(880, 440), 4 * k, IM_COL32(214, 246, 255, 255));
    static const short mid[][2] = {{0, 560}, {120, 530}, {260, 556}, {400, 522}, {540, 560}, {700, 604}, {860, 640},
                                   {1280, 668}, {1280, 720}, {0, 720}};
    poly(mid, 10, IM_COL32(22, 13, 52, 255));  // the hills in front, a town's lit windows on them
    static const short win[][3] = {{96, 548, 8}, {116, 544, 5}, {134, 552, 7}, {236, 566, 6}, {258, 570, 9}, {282, 566, 5},
                                   {372, 540, 7}, {394, 536, 9}, {416, 544, 6}, {438, 552, 8}, {508, 568, 5}, {530, 574, 8},
                                   {596, 594, 6}, {640, 604, 7}};
    for (auto &w : win) dl->AddRectFilled(A(w[0], w[1]), A(w[0] + 5, w[1] + 7), IM_COL32(242, 199, 102, w[2] * 26));
    static const short near_[][2] = {{0, 640}, {160, 618}, {330, 646}, {520, 628}, {700, 655}, {900, 636}, {1080, 660},
                                     {1280, 632}, {1280, 720}, {0, 720}};
    poly(near_, 10, IM_COL32(9, 5, 24, 255));
    for (int i = 0; i < 11; i++)
        dl->AddCircleFilled(A(60 + i * 120.0f, i & 1 ? 696 : 690), 2 * k, IM_COL32(110, 230, 255, i & 1 ? 150 : 180));
}

// ---- first PLAY ever: the aspect ratio question, then how to open the in-game menu
static bool g_tip_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:tip / :aspect)
static bool g_video_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:video - the recommended video settings question)
static bool begin_question(const char *id, float s) {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.8f, 760 * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(36 * s, 28 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.03f, 0.07f, 0.12f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.95f, 0.71f, 0.27f, 0.5f));
    bool open = ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    if (open) ImGui::SetWindowFontScale(1.25f);
    return open;
}
static bool aspect_prompt(float s) {
    bool done = false;
    if (begin_question("##aspect", s)) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(TR("How would you like to play?", "Como você quer jogar?"));
        ImGui::Spacing();
        ImGui::TextDisabled("%s", TR("You can change this any time in Settings.", "Dá para mudar isso quando quiser em Configurações."));
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        float bw = 300 * s, gap = 20 * s;
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 2 * bw - gap) * 0.5f);
        int pick = -1;
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button(TR("Authentic 16:9", "16:9 original"), ImVec2(bw, 44 * s))) pick = ASPECT_ORIGINAL;
        ImGui::SameLine(0, gap);
        if (ImGui::Button(TR("Unlocked (fill the screen)", "Livre (tela toda)"), ImVec2(bw, 44 * s))) pick = ASPECT_UNLOCKED;
        if (pick >= 0) {
            g_settings.aspect = pick;
            g_settings.aspect_asked = true;
    settings_save();
            ImGui::CloseCurrentPopup();
            done = true;
        }
        ImGui::EndPopup();
    }
    return done;
}
// ---- first PLAY with a settings file from before the recommendation: offer this PC's video settings (settings.c
// settings_video_recommend). Either answer is kept (video_recommended = done): asked once.
static const char *res_label(int m) {
    static char b[2][24];
    static int k;
    char *o = b[k ^= 1];
    const char *n = settings_res_name(m);
    if (!strcmp(n, "match")) snprintf(o, 24, "%s", TR("the window's", "a da janela"));
    else snprintf(o, 24, "%s", n);
    return o;
}
static bool video_prompt(float s) {
    bool done = false;
    if (begin_question("##videorec", s)) {
        const VideoRec *r = &g_video_rec;
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(TR("Recommended video settings for your PC", "Configurações de vídeo recomendadas para o seu PC"));
        ImGui::Spacing();
        ImGui::TextDisabled("%s (%s %s)", r->gpu, TR("profile", "perfil"), video_profile_name(r->profile, g_pt));
        ImGui::Spacing();
        auto fps_text = [](bool fps60, bool lock) {
            return !fps60 ? "30 fps" : lock ? TR("60 fps (stays at 60)", "60 fps (sem cair para 30)")
                                            : TR("60 fps (drops to 30 when needed)", "60 fps (cai para 30 quando preciso)");
        };
        ImGui::Text("%s  %s %s, %s", TR("Recommended:", "Recomendado:"), TR("resolution", "resolução"), res_label(r->res_mode),
                    fps_text(r->fps60, r->fps60));
        ImGui::TextDisabled("%s  %s %s, %s", TR("Now:", "Agora:"), TR("resolution", "resolução"), res_label(g_settings.res_mode),
                            fps_text(g_settings.fps60, g_settings.fps60_lock));
        ImGui::Spacing();
        ImGui::TextDisabled("%s", TR("You can change this any time in Settings.", "Dá para mudar quando quiser em Configurações."));
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        float bw = 300 * s, gap = 20 * s;
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 2 * bw - gap) * 0.5f);
        int pick = -1;
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button(TR("Use the recommended", "Usar as recomendadas"), ImVec2(bw, 44 * s))) pick = 1;
        ImGui::SameLine(0, gap);
        if (ImGui::Button(TR("Keep mine", "Manter as minhas"), ImVec2(bw, 44 * s))) pick = 0;
        if (pick >= 0) {
            if (pick) settings_video_apply_recommended();
            fprintf(stderr, "[launcher] recommended video settings %s\n", pick ? "applied" : "declined");
            g_settings.video_rec = VREC_DONE;
    settings_save();
            ImGui::CloseCurrentPopup();
            done = true;
        }
        ImGui::EndPopup();
    }
    return done;
}
static bool menu_tip(float s) {
    bool go = false;
    if (begin_question("##menutip", s)) {
        // the controller's home button first (what players reach for: the PS button on a DualSense), the combo second
        static const char *const home_en[] = {"Home button", "Xbox button", "PlayStation button"};  // (bind_label_family)
        static const char *const home_pt[] = {"botão Home", "botão Xbox", "botão PlayStation"};
        static const char *const pad[] = {"Minus + Plus", "View + Menu", "Create + Options"};
        int fam = bind_label_family() % 3;
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(TR("PokeV-Recomp has its own menu for settings: F1 (or Minus+Plus on a controller).",
                                  "O PokeV-Recomp tem um menu próprio de configurações: F1 (ou Menos+Mais no controle)."));
        ImGui::Spacing();
        if (g_pt) ImGui::Text("Abra no jogo com F1 ou Esc, ou no controle com o %s (ou %s juntos).", home_pt[fam], pad[fam]);
        else ImGui::Text("Open it in game with F1 or Esc, or on a controller with the %s (or %s together).", home_en[fam], pad[fam]);
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 180 * s) * 0.5f);
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("OK", ImVec2(180 * s, 44 * s)) || ImGui::IsKeyPressed(ImGuiKey_Enter) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)) {
            g_settings.menu_tip_seen = true;
    settings_save();
            ImGui::CloseCurrentPopup();
            go = true;
        }
        ImGui::EndPopup();
    }
    return go;
}

// Controllers, as in the in-game menu (runtime/ui/menu.mm): read straight from SDL, confirm / back as the Controls
// tab's Confirm button says (pad_nav.h: the game's layout, or the controller's convention); d-pad / left stick move;
// L / R change pages. (ImGui's own SDL gamepad handling is switched off.)
static void launcher_pad_open_all(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) SDL_OpenGamepad(ids[i]);
    SDL_free(ids);
}
// true when the event was a controller event (handled here)
static bool launcher_pad_event(const SDL_Event &e) {
    ImGuiIO &io = ImGui::GetIO();
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        SDL_OpenGamepad(e.gdevice.which);
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        ImGuiKey k = ui_pad_key(e.gbutton.which, e.gbutton.button, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        if (k != ImGuiKey_None) io.AddKeyEvent(k, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        float v = e.gaxis.value / 32767.0f;
        // the left stick also works as the d-pad (ImGui moves between items with the d-pad only): pressed past half
        // way, released under 0.3
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            static bool held[4];  // left, right, up, down
            bool x = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX;
            int neg = x ? 0 : 2, pos = neg + 1;
            const ImGuiKey keys[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                                      ImGuiKey_GamepadDpadDown};
            for (int i : {neg, pos}) {
                float m = i == neg ? -v : v;
                bool now = held[i] ? m > 0.3f : m > 0.5f;
                if (now != held[i]) { held[i] = now; io.AddKeyEvent(keys[i], now); }
            }
        }
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickLeft, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickRight, v > 0.3f, v > 0.3f ? v : 0);
        } else if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, v > 0.3f, v > 0.3f ? v : 0);
        }
        return true;
    }
    default: return false;
    }
}

// Open a folder in Finder / Explorer (relative paths are in the data root, the working directory)
static void reveal_folder(const std::string &dir) {
    std::string path = dir;
    bool abs = !path.empty() && (path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':'));
    if (!abs) path = std::string(rt_data_root()) + "/" + path;
    std::string url = "file://";
    if (path[0] != '/') url += "/";  // (Windows: file:///C:/...)
    for (char ch : path) {
        if (ch == '\\') ch = '/';
        if (ch == ' ') url += "%20";
        else if (ch == '%') url += "%25";
        else if (ch == '#') url += "%23";
        else url += ch;
    }
    SDL_OpenURL(url.c_str());
}

// Settings' first tab, on the start screen only: the set-up game files (size, delete) and the player's own Switch
// fonts (import / back to the substitute)
static SDL_Window *g_launcher_win;
static bool g_files_deleted;

// ---- the pages
enum Tab { TAB_PLAY, TAB_MODS, TAB_SAVES, TAB_CHEATS, TAB_SETTINGS, TAB_ONLINE, TAB_FILES, TAB_ABOUT, N_TABS };
static int g_tab = TAB_PLAY;
static bool g_changing_folder;  // Play page: "Change game folder" pressed on a set-up copy
static bool g_focus_play;       // put the controller's cursor on PLAY (opening, back from a page)

// a status line's kind for the bottom bar
struct Status { ImU32 dot; std::string text; };

static void page_title(ImDrawList *dl, float x, float y, const char *kicker, const char *title) {
    if (kicker && *kicker) text(dl, F_SMALL, 13, x, y, C_TEAL, kicker), y += 24;
    text(dl, F_H1, 46, x, y, C_TEXT, title);
}

// chips under the Play page's title: version, mods on, the save's date
static float chip(ImDrawList *dl, float x, float y, int ic, const std::string &t) {
    float tw = text_size(F_BODY, 14, t.c_str()).x, w = tw + 30 + 22, h = 34;
    dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 18), h / 2 * g_s);
    dl->AddRect(P(x, y), P(x + w, y + h), IM_COL32(255, 255, 255, 32), h / 2 * g_s, 0, 1.2f * g_s);
    icon(dl, ic, x + 22, y + h / 2, 16, C_TEAL);
    text(dl, F_BODY, 14, x + 36, y + (h - text_size(F_BODY, 14, t.c_str()).y) / 2, C_TEXT, t.c_str());
    return w;
}

static int mods_on_count(void) {
    int n = 0;
    for (auto &m : g_mods) n += m.on;
    return n;
}
static int mods_on_for_active_count(void) {
    bool scarlet = !strcmp(active_slot_name(), "scarlet");
    int n = 0;
    for (auto &m : g_mods) n += (m.on && (scarlet ? m.scarlet : m.violet));
    return n;
}

// ------------------------------------------------------------------ "Your team" (the Play page, from the player's save)
// The party read straight out of save/save_0/main (read only), re-implemented from the format as PKHeX documents it:
// the file XORed with a 0x7F-byte pad (its last 32 bytes a SHA-256, not checked), then blocks of u32 key + type
// (+ size) + data, each XORed by a xorshift32 stream seeded by its key. The party is block 0x3AA1A9AD: 6 slots of
// 0x158, each a Gen 9 Pokémon (0x148 bytes LCG-encrypted from the encryption constant and shuffled in 4 blocks of
// 0x50, then the party stats, level at 0x148).
struct PartyMon { int species, form, level; bool egg, shiny; std::string name; };
static std::vector<PartyMon> g_party;
static std::string g_party_path;
static time_t g_party_time = -1;  // (path + mtime of the active save/main it was read for)
static void party_invalidate(void) {
    g_party.clear();
    g_party_path.clear();
    g_party_time = -1;
}

struct SaveXs {  // the blocks' xorshift32 stream: bytes LSB first, the state advanced popcount(key) times first
    uint32_t s;
    int c = 0;
    static uint32_t adv(uint32_t s) { s ^= s << 2; s ^= s >> 15; s ^= s << 13; return s; }
    explicit SaveXs(uint32_t key) : s(key) { for (int i = __builtin_popcount(key); i > 0; i--) s = adv(s); }
    uint8_t next(void) {
        uint8_t r = (uint8_t)(s >> (c * 8));
        if (c == 3) s = adv(s), c = 0;
        else c++;
        return r;
    }
    uint32_t next32(void) { uint32_t v = next(); v |= next() << 8; v |= next() << 16; return v | (uint32_t)next() << 24; }
};

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static bool party_block(std::vector<uint8_t> &p, std::vector<uint8_t> &out) {
    static const uint8_t pad[0x7F] = {
        0xA0, 0x92, 0xD1, 0x06, 0x07, 0xDB, 0x32, 0xA1, 0xAE, 0x01, 0xF5, 0xC5, 0x1E, 0x84, 0x4F, 0xE3, 0x53, 0xCA, 0x37,
        0xF4, 0xA7, 0xB0, 0x4D, 0xA0, 0x18, 0xB7, 0xC2, 0x97, 0xDA, 0x5F, 0x53, 0x2B, 0x75, 0xFA, 0x48, 0x16, 0xF8, 0xD4,
        0x8A, 0x6F, 0x61, 0x05, 0xF4, 0xE2, 0xFD, 0x04, 0xB5, 0xA3, 0x0F, 0xFC, 0x44, 0x92, 0xCB, 0x32, 0xE6, 0x1B, 0xB9,
        0xB1, 0x2E, 0x01, 0xB0, 0x56, 0x53, 0x36, 0xD2, 0xD1, 0x50, 0x3D, 0xDE, 0x5B, 0x2E, 0x0E, 0x52, 0xFD, 0xDF, 0x2F,
        0x7B, 0xCA, 0x63, 0x50, 0xA4, 0x67, 0x5D, 0x23, 0x17, 0xC0, 0x52, 0xE1, 0xA6, 0x30, 0x7C, 0x2B, 0xB6, 0x70, 0x36,
        0x5B, 0x2A, 0x27, 0x69, 0x33, 0xF5, 0x63, 0x7B, 0x36, 0x3F, 0x26, 0x9B, 0xA3, 0xED, 0x7A, 0x53, 0x00, 0xA4, 0x48,
        0xB3, 0x50, 0x9E, 0x14, 0xA0, 0x52, 0xDE, 0x7E, 0x10, 0x2B, 0x1B, 0x77, 0x6E};
    static const int width[18] = {0, 0, 0, 1, 0, 0, 0, 0, 1, 2, 4, 8, 1, 2, 4, 8, 4, 8};  // (types 8..17: numbers)
    if (p.size() < 64) return false;
    size_t n = p.size() - 32;
    for (size_t i = 0; i < n; i++) p[i] ^= pad[i % 0x7F];
    for (size_t o = 0; o + 5 <= n;) {
        uint32_t key = rd32(&p[o]);
        o += 4;
        SaveXs x(key);
        uint8_t t = p[o++] ^ x.next();
        uint64_t size;
        if (t == 1 || t == 2) continue;  // (a bool: no data)
        if (t == 4) {  // an object
            if (o + 4 > n) return false;
            size = rd32(&p[o]) ^ x.next32(), o += 4;
        } else if (t == 5) {  // an array of numbers
            if (o + 5 > n) return false;
            uint32_t cnt = rd32(&p[o]) ^ x.next32();
            uint8_t sub = p[o + 4] ^ x.next();
            o += 5;
            if (sub >= 18 || !width[sub]) return false;
            size = (uint64_t)cnt * width[sub];
        } else if (t < 18 && width[t]) size = width[t];
        else return false;  // (a type this doesn't know: the rest can't be walked)
        if (o + size > n) return false;
        if (key == 0x3AA1A9AD) {
            out.resize(size);
            for (uint64_t i = 0; i < size; i++) out[i] = p[o + i] ^ x.next();
            return true;
        }
        o += size;
    }
    return false;
}

static void party_decrypt(uint8_t *d) {  // one slot's first 0x158 bytes, in place
    static const uint8_t pos[96] = {0, 1, 2, 3, 0, 1, 3, 2, 0, 2, 1, 3, 0, 3, 1, 2, 0, 2, 3, 1, 0, 3, 2, 1, 1, 0, 2, 3, 1, 0,
                                    3, 2, 2, 0, 1, 3, 3, 0, 1, 2, 2, 0, 3, 1, 3, 0, 2, 1, 1, 2, 0, 3, 1, 3, 0, 2, 2, 1, 0, 3,
                                    3, 1, 0, 2, 2, 3, 0, 1, 3, 2, 0, 1, 1, 2, 3, 0, 1, 3, 2, 0, 2, 1, 3, 0, 3, 1, 2, 0, 2, 3,
                                    1, 0, 3, 2, 1, 0};
    uint32_t ec = rd32(d), seed = ec;
    for (int i = 8; i < 0x158; i += 2) {
        if (i == 0x148) seed = ec;  // (the party stats: their own run from the same seed)
        seed = 0x41C64E6D * seed + 0x6073;
        uint16_t v = (uint16_t)(d[i] | d[i + 1] << 8) ^ (uint16_t)(seed >> 16);
        d[i] = (uint8_t)v, d[i + 1] = (uint8_t)(v >> 8);
    }
    uint8_t src[0x140];
    memcpy(src, d + 8, sizeof src);
    int sv = (int)((ec >> 13) & 31) % 24;
    for (int b = 0; b < 4; b++) memcpy(d + 8 + 0x50 * b, src + 0x50 * pos[sv * 4 + b], 0x50);
}

static time_t file_mtime(const std::string &path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 ? st.st_mtime : 0;
}

static int party_model(int species);
static void party_load(const std::string &main_path, time_t mtime) {
    g_party.clear();
    g_party_path = main_path;
    g_party_time = mtime;
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return;
    std::vector<uint8_t> p, blk;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size > 0 && size < (64 << 20)) {
        p.resize(size);
        if (fread(p.data(), 1, size, f) != (size_t)size) p.clear();
    }
    fclose(f);
    if (!party_block(p, blk)) {
        if (!p.empty()) fprintf(stderr, "[launcher] team: no party in %s\n", main_path.c_str());
        return;
    }
    for (size_t i = 0; i + 0x158 <= blk.size() && i < 6 * 0x158; i += 0x158) {
        uint8_t d[0x158];
        memcpy(d, &blk[i], sizeof d);
        if (!rd32(d)) continue;  // (an empty slot)
        party_decrypt(d);
        PartyMon m;
        m.species = d[8] | d[9] << 8, m.form = d[0x24], m.level = d[0x148];
        m.egg = rd32(d + 0x8C) >> 30 & 1;
        uint32_t pid = rd32(d + 0x1C), id = rd32(d + 0x0C);
        m.shiny = ((pid >> 16) ^ (pid & 0xFFFF) ^ (id >> 16) ^ (id & 0xFFFF)) < 16;
        for (int k = 0; k < 13; k++) {  // the nickname (the species' name when not nicknamed), UTF-16 -> UTF-8
            unsigned c = d[0x58 + 2 * k] | d[0x59 + 2 * k] << 8;
            if (!c) break;
            if (c < 0x80) m.name += (char)c;
            else if (c < 0x800) m.name += (char)(0xC0 | c >> 6), m.name += (char)(0x80 | (c & 63));
            else m.name += (char)(0xE0 | c >> 12), m.name += (char)(0x80 | (c >> 6 & 63)), m.name += (char)(0x80 | (c & 63));
        }
        if (m.species <= 0 || m.species > 1025 || m.level > 100) continue;  // (not a Pokémon: a format this misreads)
        g_party.push_back(m);
    }
    fprintf(stderr, "[launcher] team: %d in the party\n", (int)g_party.size());
    for (auto &m : g_party)  // (what each card's icon is looked up by: party_icon)
        fprintf(stderr, "[launcher]   %s: species %d form %d model %d%s, level %d\n", m.egg ? "egg" : m.name.c_str(), m.species,
                m.form, party_model(m.species), m.shiny ? " shiny" : "", m.level);
}

// The icons: the game's own (pm<model>_<form>_00_00_<0|1>, 0 normal / 1 shiny), drawn from the player's romfs.bin into
// cache/party_icons/ by zaprompts --party-icons (tools/za/prompt_textures.py: ~10 s, in the background, once; never
// shipped). The model numbers are the National Dex ones up to Gen 5 and the game's own after that: Kalos in X / Y's
// development order, the later ones in theirs (matched by eye to the game's icons).
#define PARTY_ICONS "cache/party_icons"
static int party_model(int species) {
    static const short kalos[72] = {  // 650 Chespin ... 721 Volcanion
        720, 721, 722, 717, 718, 719, 723, 724, 725, 711, 712, 753, 754, 755, 706, 707, 708, 704, 705, 713, 714, 715, 728, 729,
        752, 730, 701, 733, 734, 744, 745, 746, 758, 759, 742, 743, 726, 727, 747, 748, 709, 710, 756, 757, 731, 732, 737, 738,
        739, 740, 767, 761, 741, 766, 763, 764, 765, 760, 702, 703, 735, 736, 749, 751, 716, 762, 768, 769, 770, 772, 774, 773};
    static const short later[][2] = {
        {739, 859}, {740, 860}, {767, 866}, {768, 867}, {769, 822}, {770, 823}, {778, 819}, {780, 856}, {801, 882},
        {802, 883}, {807, 888}, {808, 891}, {809, 892}, {821, 918}, {822, 919}, {823, 920}, {827, 901}, {828, 902},
        {848, 921}, {849, 922}, {850, 923}, {851, 923}, {852, 964}, {853, 965}, {876, 942}, {877, 941}, {920, 1002},
        {926, 1074}, {927, 1075}, {931, 1064}, {932, 1067}, {933, 1068}, {934, 1069}, {935, 1107}, {936, 1108},
        {937, 1109}, {942, 1076}, {943, 1077}, {951, 1042}, {952, 1043}, {957, 1104}, {958, 1105}, {959, 1106},
        {965, 1072}, {966, 1073}, {967, 1057}, {969, 1070}, {970, 1071}, {971, 1028}, {972, 1029}, {973, 1065},
        {977, 1035}, {978, 1056}, {979, 1114}, {996, 1053}, {997, 1054}, {998, 1055}, {999, 1080}, {1000, 1081}};
    if (species < 650) return species;
    if (species <= 721) return kalos[species - 650];
    for (auto &l : later)
        if (l[0] == species) return l[1];
    return -1;
}

struct PartySpeciesEntry { int species, form, model, mform; };
static std::vector<PartySpeciesEntry> g_party_species_map;
static bool g_party_species_map_loaded;
static void party_species_map_load(void) {
    if (g_party_species_map_loaded) return;
    g_party_species_map_loaded = true;
    g_party_species_map.clear();
    FILE *f = fopen(PARTY_ICONS "/species_map.txt", "rb");
    if (!f) return;
    int sp = 0, fm = 0, mdl = 0, mfm = 0;
    while (fscanf(f, "%d %d %d %d", &sp, &fm, &mdl, &mfm) == 4)
        g_party_species_map.push_back({sp, fm, mdl, mfm});
    fclose(f);
}
static bool party_resolve_icon_model(int species, int form, int *out_model, int *out_form) {
    party_species_map_load();
    for (const auto &e : g_party_species_map) {
        if (e.species == species && e.form == form) {
            *out_model = e.model;
            *out_form = e.mform;
            return true;
        }
    }
    if (form != 0) {
        for (const auto &e : g_party_species_map) {
            if (e.species == species && e.form == 0) {
                *out_model = e.model;
                *out_form = form;
                return true;
            }
        }
    }
    int m = party_model(species);
    if (m >= 0) {
        *out_model = m;
        *out_form = form;
        return true;
    }
    return false;
}

static PlatProc g_party_icons_proc;
static void party_icons_kick(void) {  // made when missing (3 tries: cache/party_icons.v2.tried)
    static std::string last_root;  // (once per game root)
    char tool[1100];
    if (last_root == g_root) return;
    last_root = g_root;
    // (the game's data: the RomFS image the setup makes, else a romfs/ folder extracted by the player)
    std::string romfs = file_exists(g_root + "/romfs.bin") ? g_root + "/romfs.bin" : g_root + "/romfs";
    if (file_exists(PARTY_ICONS "/.made") || !file_exists(romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "")) ||
        !rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        return;
    int tries = 0;
    if (FILE *f = fopen(PARTY_ICONS ".v2.tried", "rb")) tries = fscanf(f, "%d", &tries) == 1 ? tries : 0, fclose(f);
    if (tries >= 3) return;
    mkdir("cache", 0755);
    if (FILE *f = fopen(PARTY_ICONS ".v2.tried", "wb")) fprintf(f, "%d", tries + 1), fclose(f);
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--party-icons", PARTY_ICONS, NULL};
    g_party_icons_proc = plat_spawn(argv, PARTY_ICONS ".log", false);
    fprintf(stderr, "[launcher] team icons: %s\n", g_party_icons_proc ? "being made (" PARTY_ICONS ".log)" : "zaprompts didn't start");
}

// The Tera Raid Shiny Cheat's encounter tables (runtime/hle/sv_tera_raid_shiny.c): drawn from the player's romfs.bin
// into cache/sv_raid_tables.txt by zaprompts --raid-tables (tools/za/sv_raid_tables.py: a few seconds, in the
// background; never shipped). Made when the option is on and the file is missing (3 tries).
#define RAID_TABLES "cache/sv_raid_tables.txt"
static PlatProc g_raid_tables_proc;
static void raid_tables_kick(void) {
    static std::string last_root;  // (once per game root)
    char tool[1100];
    if (!g_settings.sv_tera_raid_shiny || last_root == g_root) return;
    std::string romfs = file_exists(g_root + "/romfs.bin") ? g_root + "/romfs.bin" : g_root + "/romfs";
    if (file_exists(RAID_TABLES) || !file_exists(romfs + (is_dir(romfs) ? "/arc/data.trpfs" : "")) ||
        !rt_resource("zaprompts/zaprompts" PLAT_EXE_SUFFIX, "build/helper/zaprompts/zaprompts" PLAT_EXE_SUFFIX, tool, sizeof tool))
        return;
    last_root = g_root;
    int tries = 0;
    if (FILE *f = fopen(RAID_TABLES ".tried", "rb")) tries = fscanf(f, "%d", &tries) == 1 ? tries : 0, fclose(f);
    if (tries >= 3) return;
    mkdir("cache", 0755);
    if (FILE *f = fopen(RAID_TABLES ".tried", "wb")) fprintf(f, "%d", tries + 1), fclose(f);
    const char *argv[] = {tool, "--romfs", romfs.c_str(), "--raid-tables", RAID_TABLES, NULL};
    g_raid_tables_proc = plat_spawn(argv, RAID_TABLES ".log", false);
    fprintf(stderr, "[launcher] raid tables: %s\n", g_raid_tables_proc ? "being made (" RAID_TABLES ".log)" : "zaprompts didn't start");
}

#ifdef __APPLE__
static uint64_t party_texture(const void *rgba, int w, int h) {
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:rgba bytesPerRow:w * 4];
    return (uint64_t)(__bridge_retained void *)t;
}
#else
static uint64_t party_texture(const void *rgba, int w, int h) { return vk_imgui_texture_rgba(rgba, w, h); }
#endif

static std::vector<std::pair<std::string, uint64_t>> g_party_icons;  // (mon -> texture, 0 = none: emptied when made)
static uint64_t party_icon(const PartyMon &m) {  // 0: none (yet)
    int model = 0, mform = 0;
    if (!m.egg && !party_resolve_icon_model(m.species, m.form, &model, &mform)) return 0;
    char name[64];
    snprintf(name, sizeof name, "%d/%d/%d/%d", model, mform, m.form, m.shiny);
    std::string key = name;
    for (auto &l : g_party_icons)
        if (l.first == key) return l.second;
    // the form's own icon (catalog form, raw form number, or 11 + it for species whose base form is 11: Vivillon, Furfrou...),
    // else the base form's; the shiny one, else the normal one. An all-grey icon is the game's own placeholder ball (no art
    // for that shiny form: Zygarde's 14 / 15, a grey ball on a shiny Zygarde's card): the next one is used instead
    uint64_t tex = 0;
    int forms[5] = {m.egg ? 0 : mform, m.egg ? 0 : m.form, m.egg ? 0 : 11 + m.form, 0, 11};
    for (int sh = m.shiny && !m.egg ? 1 : 0; sh >= 0 && !tex; sh--)
        for (int fi = 0; fi < 5; fi++) {
            int form = forms[fi];
            bool dup = false;
            for (int pj = 0; pj < fi && !dup; pj++) dup = forms[pj] == form;
            if (dup) continue;
            snprintf(name, sizeof name, PARTY_ICONS "/pm%04d_%02d_00_00_%d.png", model, form, sh);
            SDL_Surface *s0 = file_exists(name) ? SDL_LoadPNG(name) : NULL;
            if (!s0) continue;
            if (SDL_Surface *s = SDL_ConvertSurface(s0, SDL_PIXELFORMAT_ABGR8888)) {  // (R, G, B, A bytes)
                std::vector<uint8_t> px((size_t)s->w * s->h * 4);
                for (int y = 0; y < s->h; y++) memcpy(&px[(size_t)y * s->w * 4], (uint8_t *)s->pixels + (size_t)y * s->pitch, (size_t)s->w * 4);
                bool grey = true;
                for (size_t i = 0; i < px.size() && grey; i += 4)
                    grey = px[i + 3] < 16 || (px[i] == px[i + 1] && px[i + 1] == px[i + 2]);
                if (!grey) tex = party_texture(px.data(), s->w, s->h);
                SDL_DestroySurface(s);
            }
            SDL_DestroySurface(s0);
            if (tex) break;
        }
    g_party_icons.push_back({key, tex});
    return tex;
}

// the panel: up to six cards (icon, name, level) - or an empty state when the active game's save has no party
static float party_panel(ImDrawList *dl, float x, float y, float w) {
    std::string main_path = save_slot0_dir() + "/main";
    time_t mtime = file_mtime(main_path);
    if (g_party_path != main_path || g_party_time != mtime) party_load(main_path, mtime);
    text(dl, F_LABEL, 13, x, y, C_GOLD_HI, TR("YOUR TEAM", "SEU TIME"));
    y += 26;
    if (g_party.empty()) {
        float eh = 56;
        panel(dl, x, y, w, eh, IM_COL32(8, 19, 31, 160), C_LINE, 14);
        const char *msg = mtime ? TR("No Pokémon in your party yet.", "Nenhum Pokémon no seu time ainda.")
                                : TR("No save file yet for this game.", "Nenhum arquivo de save para este jogo ainda.");
        ImVec2 ts = text_size(F_BODY, 14, msg);
        text(dl, F_BODY, 14, x + 20, y + (eh - ts.y) / 2, C_MUTED, msg);
        return 26 + eh;
    }
    if (g_party_icons_proc && plat_proc_wait(g_party_icons_proc, false) >= 0)
        g_party_icons_proc = 0, g_party_icons.clear(), g_party_species_map_loaded = false;  // (made: looked for again)
    float gap = 10, cw = (w - gap * 5) / 6, ch = cw + 44;
    for (size_t i = 0; i < g_party.size(); i++) {
        const PartyMon &m = g_party[i];
        float cx = x + i * (cw + gap);
        panel(dl, cx, y, cw, ch, IM_COL32(8, 19, 31, 200), m.shiny ? IM_COL32(255, 215, 122, 110) : C_LINE, 14);
        float is = cw - 30;  // (inset: the art touched the card's border)
        if (uint64_t tex = party_icon(m))
            dl->AddImage((ImTextureID)tex, P(cx + 15, y + 12), P(cx + 15 + is, y + 12 + is));
        else {  // (no icon: a ball drawn in its place)
            ImVec2 c = P(cx + cw / 2, y + 12 + is / 2);
            float r = is * 0.3f * g_s;
            dl->AddCircleFilled(c, r, IM_COL32(255, 255, 255, 30), 32);
            dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), IM_COL32(255, 255, 255, 60), 2 * g_s);
            dl->AddCircle(c, r * 0.3f, IM_COL32(255, 255, 255, 60), 16, 2 * g_s);
        }
        if (m.shiny) {  // the sparkles mark (U+2728), drawn: one big four-pointed sparkle and two small ones (the start
                        // screen's font has neither U+2728 nor U+2605: a glyph showed "?")
            static const float sp[3][3] = {{-1.5f, 1.5f, 7.0f}, {5.0f, -5.0f, 3.4f}, {5.5f, 5.0f, 2.4f}};  // x, y, size
            for (const auto &q : sp) {
                ImVec2 c = P(cx + cw - 15 + q[0], y + 15 + q[1]), pts[8];
                for (int k = 0; k < 8; k++) {
                    float a = -1.5707963f + k * 0.7853982f, r = (k & 1 ? q[2] * 0.28f : q[2]) * g_s;
                    pts[k] = ImVec2(c.x + cosf(a) * r, c.y + sinf(a) * r);
                }
                dl->AddConcavePolyFilled(pts, 8, C_GOLD_HI);
            }
        }
        const char *nm = m.egg ? TR("Egg", "Ovo") : m.name.c_str();
        float nw = fminf(text_size(F_BODY, 13, nm).x, cw - 8);
        dl->PushClipRect(P(cx + 4, y), P(cx + cw - 4, y + ch), true);
        text(dl, F_BODY, 13, cx + (cw - nw) / 2, y + cw - 8, C_TEXT, nm);
        dl->PopClipRect();
        if (!m.egg) {
            char lv[24];
            snprintf(lv, sizeof lv, TR("Lv. %d", "Nv. %d"), m.level);
            text(dl, F_LABEL, 13, cx + (cw - text_size(F_LABEL, 13, lv).x) / 2, y + cw + 12, C_TEAL, lv);
        }
    }
    return 26 + ch;
}

extern "C" void launcher_run(char *root, size_t root_cap) {
    g_root = root;
    g_start_screen = 1;
    settings_load();
    lang_update();
    static bool update_checked;  // (once per launch, not again after a "Title screen" reboot)
    if (!update_checked) {
        update_checked = true;
        updater_configure(LARECOMP_VERSION, rt_data_root(), false, false);
        if (updater_get_snapshot().recovery_pending) {
            if (updater_launch_windows_recovery_and_exit_ready()) {
                updater_shutdown();
                exit(0);
            }
        }
        if (!updater_is_recovery_blocked()) updater_start_check(false);
#ifdef _WIN32
        pthread_t t;
        if (pthread_create(&t, NULL, upd_cleanup, NULL) == 0) pthread_detach(t);
#endif
    }
    ui_window_init();
    SDL_Window *win = ui_window();
    g_launcher_win = win;
    input_mouse_release(win);  // (back from the game: its mouse camera held the cursor)
    if (file_exists("textures/hd.wanted")) hd_start();  // (HD textures being made when a game started: on from there)
#ifdef __APPLE__
    CAMetalLayer *layer = (__bridge CAMetalLayer *)ui_metal_layer();
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    id<MTLCommandQueue> queue = [dev newCommandQueue];
#endif

    IMGUI_CHECKVERSION();
    ImGuiContext *prev_ctx = ImGui::GetCurrentContext();  // the in-game menu's, when back here after a reboot
    ImGuiContext *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = NULL;
    // fonts belong to this context: back here via "Title screen" (in-place reboot) the previous run's are gone with
    // its context, so load them again (a stale pointer here aborted in PushFont - user, 0.1 RC)
    g_font_small = g_font_menu = g_font_title = NULL;
    F_BODY = F_SMALL = F_LABEL = F_H2 = F_H1 = F_BTN = NULL;
    // Baloo 2 SemiBold (OFL, shipped: third_party/fonts/Baloo2) - rounded, game-like; it runs small, hence the sizes
    char baloo[1024];
    std::string own = rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo) ? baloo : "";
    const char *fonts[] = {getenv("LARECOMP_LAUNCHER_FONT") ? getenv("LARECOMP_LAUNCHER_FONT") : "",  // (test)
                           own.c_str(), "fonts/nintendo_udsgr_std_003.ttf", "/System/Library/Fonts/Avenir Next.ttc",
                           "/System/Library/Fonts/Helvetica.ttc", "C:/Windows/Fonts/segoeui.ttf"};
    // Latin-1 (Portuguese's accents) + ‹ › → ✓ ▸ — …
    static const ImWchar ranges[] = {0x20, 0xFF, 0x2014, 0x2014, 0x2026, 0x2026, 0x2039, 0x203A, 0x2192, 0x2192,
                                     0x2713, 0x2713, 0x25B8, 0x25B8, 0};
    for (const char *p : fonts) {
        if (g_font_menu || !*p || !file_exists(p)) continue;
        bool b2 = p == own.c_str() || getenv("LARECOMP_LAUNCHER_FONT");
        g_font_small = io.Fonts->AddFontFromFileTTF(p, 30 * (b2 ? 1.75f : 1), NULL, ranges);
        g_font_menu = io.Fonts->AddFontFromFileTTF(p, 52 * (b2 ? 1.85f : 1), NULL, ranges);
        // the start screen's own sizes, built at 1.5x the 720p layout (sharp up to about 1080p)
        g_fb = b2 ? 1.5f : 1;
        auto add = [&](float units) { return io.Fonts->AddFontFromFileTTF(p, units * g_fb * 1.5f, NULL, ranges); };
        F_SMALL = add(13), F_BODY = add(15), F_LABEL = add(17), F_H2 = add(26), F_BTN = add(28), F_H1 = add(56);
    }
    if (!g_font_menu) {
        g_font_small = g_font_menu = io.Fonts->AddFontDefault();
        F_BODY = F_SMALL = F_LABEL = F_H2 = F_H1 = F_BTN = g_font_small;
    }
    g_font_title = g_font_menu;
    ImGuiStyle &st = ImGui::GetStyle();
    st.Colors[ImGuiCol_Header] = ImVec4(0, 0, 0, 0);
    st.Colors[ImGuiCol_HeaderHovered] = ImVec4(1, 1, 1, 0.08f);
    st.Colors[ImGuiCol_HeaderActive] = ImVec4(1, 1, 1, 0.14f);
    st.Colors[ImGuiCol_NavCursor] = ImVec4(0.95f, 0.71f, 0.27f, 1);
    st.Colors[ImGuiCol_Button] = ImVec4(1, 1, 1, 0.07f);
    st.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.95f, 0.71f, 0.27f, 0.35f);
    st.Colors[ImGuiCol_ButtonActive] = ImVec4(0.95f, 0.71f, 0.27f, 0.55f);
    st.FrameRounding = st.WindowRounding = 10;
#ifdef __APPLE__
    ImGui_ImplSDL3_InitForMetal(win);
    ImGui_ImplMetal_Init(dev);
#else
    ImGui_ImplSDL3_InitForVulkan(win);
    vk_imgui_backend_init();
#endif
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, NULL, 0);  // (controllers: launcher_pad_event)
    launcher_pad_open_all();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

    std::string status = check_game_files(g_root);
    if (status.empty() && prompts_wanted()) make_prompts(false);  // (set up before the icons existed: made now, aside)
    g_tab = TAB_PLAY, g_focus_play = true, g_changing_folder = false;
    g_mods_changed = true, g_save_scanned = false;
    bool play = false;
    // LARECOMP_LAUNCHER_SHOT=<frame>[:<page>] (test): save build/launcher.png at that frame and exit; page: mods /
    // saves / about / cheats / settings[:<tab>] / askdelete / hdask (the HD textures' question) / setup / extracting /
    // fail<1-8> / tip / aspect; :pt or :en after it picks the language
    long shot_at = getenv("LARECOMP_LAUNCHER_SHOT") ? atol(getenv("LARECOMP_LAUNCHER_SHOT")) : 0, frame = 0;
    bool test_busy = false;
    if (shot_at) {
#ifdef __APPLE__
        layer.framebufferOnly = NO;
#endif
        const char *spec = getenv("LARECOMP_LAUNCHER_SHOT"), *pg = strchr(spec, ':');
        if (strstr(spec, ":pt")) g_settings.ui_lang = UI_LANG_PT, lang_update();
        if (strstr(spec, ":en")) g_settings.ui_lang = UI_LANG_EN, lang_update();
        if (pg && !strncmp(pg + 1, "mods", 4)) g_tab = TAB_MODS;
        if (pg && !strncmp(pg + 1, "saves", 5)) g_tab = TAB_SAVES;
        if (pg && !strncmp(pg + 1, "about", 5)) g_tab = TAB_ABOUT;
        if (pg && !strncmp(pg + 1, "cheats", 6)) g_tab = TAB_CHEATS, g_cheat_cat = CHEAT_CAT_ITEMS;
        if (pg && (!strncmp(pg + 1, "files", 5) || !strcmp(pg + 1, "askdelete") || !strncmp(pg + 1, "hdask", 5))) g_tab = TAB_FILES;
        if (pg && !strncmp(pg + 1, "settings", 8)) g_tab = TAB_SETTINGS, menu_tabs_focus(true);
        if (pg && !strncmp(pg + 1, "settings", 8) && pg[9] == ':' && isdigit((unsigned char)pg[10])) g_tab_request_ext = atoi(pg + 10);
        if (pg && !strncmp(pg + 1, "setup", 5)) g_changing_folder = true;
        if (pg && !strncmp(pg + 1, "extracting", 10)) test_busy = true;
        if (pg && !strncmp(pg + 1, "ready", 5)) status.clear();  // (the ready page without a built game library)
        if (pg && !strncmp(pg + 1, "fail", 4)) g_changing_folder = true, set_failure(atoi(pg + 5));  // (the failure messages)
        if (pg && !strncmp(pg + 1, "tip", 3)) g_settings.menu_tip_seen = false, g_tip_test = true;
        if (pg && !strncmp(pg + 1, "aspect", 6)) g_settings.aspect_asked = g_settings.menu_tip_seen = false, g_tip_test = true;
        if (pg && !strncmp(pg + 1, "video", 5)) g_settings.video_rec = VREC_ASK, g_video_test = true;
    }

    static int runs;  // (test: =once - only the first time, so a "Title screen" reboot lands on the start screen)
    const char *ap = getenv("LARECOMP_LAUNCHER_AUTOPLAY");
    if (ap && status.empty() && !(runs && !strcmp(ap, "once")) &&
        !updater_is_recovery_blocked() && nextendo_auth_check_launch_gate() == NEXTENDO_LAUNCH_ALLOWED)
        play = true;  // (test: PLAY at once, still subject to recovery and Nextendo launch gates)
    runs++;
    if (const char *t = getenv("LARECOMP_LAUNCHER_EXTRACT")) {  // (test) <folder>: set the game files up, log, exit
        g_src = t;
        g_busy = true;
        extract_thread(NULL);
        fprintf(stderr, "[launcher] setup: %s -> %s\n%s\n", g_job.c_str(),
                check_game_files(g_root).empty() ? "READY" : "NOT READY", g_job_hint.c_str());
        exit(0);
    }
    if (const char *t = getenv("LARECOMP_LAUNCHER_PROBE")) {  // (test) <folder>: what setup would find there, logged
        // (read only: no import, no copy, no compile, nothing written - the checks extract_thread starts with, for a
        // player's folder and keys before anything is set up)
        std::string src = t, exefs, romfs, bad;
        std::vector<std::string> pkgs;
        bool unusable = false;
        int compressed = 0;
        find_game(src, 0, exefs, romfs, unusable);
        find_packages(src, 0, pkgs, compressed);
        for (auto &p : pkgs) fprintf(stderr, "[launcher] probe: package %s\n", p.c_str());
        std::string keys = pkgs.empty() ? "" : find_keys(src, &bad);
        std::string title_keys = keys.empty() ? "" : find_title_keys(src, keys);
        fprintf(stderr, "[launcher] probe: %zu package(s), %d compressed, prod.keys %s, title.keys %s\n", pkgs.size(),
                compressed, keys.empty() ? (bad.empty() ? "-" : ("not a prod.keys: " + bad).c_str()) : keys.c_str(),
                title_keys.empty() ? "-" : title_keys.c_str());
        if (!exefs.empty()) {
            uint8_t id[8];
            char what[128] = "unreadable";
            if (read_build_id(exefs + "/main", id)) game_identity_describe(id, what, sizeof what);
            fprintf(stderr, "[launcher] probe: extracted exefs %s (%s, %s), romfs %s\n", exefs.c_str(), what,
                    build_id_ok(exefs + "/main") ? "supported" : "refused", romfs.empty() ? "-" : romfs.c_str());
        }
        exit(0);
    }
    if (const char *t = getenv("LARECOMP_LAUNCHER_SETUP")) {  // (test) <folder>: setup started on the start screen
        g_src = t;
        g_busy = true;
        pthread_t th;
        pthread_create(&th, NULL, extract_thread, NULL);
        pthread_detach(th);
    }
    if (const char *t = getenv("LARECOMP_LAUNCHER_IMPORT_SAVE")) {  // (test) <folder>: Import save, logged
        g_save_pick = t;
        import_save();
        fprintf(stderr, "[launcher] import save: %s\n", g_save_msg.c_str());
    }
    if (const char *t = getenv("LARECOMP_MOD_INSTALL")) {  // (test) <archive or folder>: install it, log, exit
        mod_install(t);
        while (g_mod_busy) SDL_Delay(50);
        fprintf(stderr, "[launcher] mod install: %s (%s)\n", g_mod_msg.c_str(), g_mod_failed ? "failed" : "ok");
        exit(g_mod_failed);
    }
    if (getenv("LARECOMP_LAUNCHER_DELETE")) {  // (test) what DELETE GAME FILES does, logged; then the start screen
        double gb = rt_game_files_size(g_root.c_str()) / 1e9;
        bool ok = rt_remove_game_files(g_root.c_str());
        status = check_game_files(g_root);
        fprintf(stderr, "[launcher] delete %.1f GB: %s -> %s\n", gb, ok ? "ok" : "refused", status.c_str());
    }
    static bool typed_before;
    while (!play) {
        menu_apply_window_requests(win);  // (the Video tab's Fullscreen)
        if (g_files_deleted) {  // (Settings > Prelaunch deleted them)
            g_files_deleted = false;
            status = check_game_files(g_root);
            if (!status.empty()) { bind_capture_cancel(); settings_save(); g_tab = TAB_PLAY; }
        }
        if (g_mods_changed.exchange(false)) {  // (an install finished, or a mod was deleted)
            pthread_mutex_lock(&g_mod_lock);
            std::string fresh;
            fresh.swap(g_mod_installed);
            pthread_mutex_unlock(&g_mod_lock);
            if (!fresh.empty()) {  // on and first: a mod just installed wins over the older ones
                std::string order = fresh + (g_settings.mods_order[0] ? "|" : "") + g_settings.mods_order;
                snprintf(g_settings.mods_order, sizeof g_settings.mods_order, "%s", order.c_str());
            }
            mods_reload();
            if (!fresh.empty()) mods_store();
        }
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy;
        pthread_mutex_unlock(&g_lock);
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (g_tab == TAB_SETTINGS && bind_capture_event(&e)) continue;  // (waiting for a new binding: controls_ui.mm)
            if (e.type == SDL_EVENT_DROP_FILE && e.drop.data) {
                // a file or folder dropped on the window: a mod on the Mods page, a save on the Saves page, the game's
                // folder on the Play page while it isn't set up
                std::string path = e.drop.data;
                if (g_tab == TAB_MODS) mod_install(path);
                else if (g_tab == TAB_SAVES) { pthread_mutex_lock(&g_lock); g_save_pick = path; pthread_mutex_unlock(&g_lock); }
                else if (g_tab == TAB_PLAY && !busy && (!status.empty() || g_changing_folder)) {
                    pthread_mutex_lock(&g_lock);
                    g_src = is_dir(path) || is_nup(path) ? path : path.substr(0, path.find_last_of("/\\"));
                    pthread_mutex_unlock(&g_lock);
                }
                continue;
            }
            if (!launcher_pad_event(e)) ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) { updater_shutdown(); exit(0); }
        }
        // setup finished: check again
        static bool was_busy;
        if (was_busy && !busy) {
            status = check_game_files(g_root);
            if (status.empty()) g_changing_folder = false, g_focus_play = true;
        }
        was_busy = busy;
        busy |= test_busy;
        // minimised, the window has no size: DisplaySize 0 made g_s 0 and every button zero-sized, and ImGui's assert
        // in InvisibleButton then stopped the start screen in the middle of a game code build (#39, #53). The build
        // and setup go on in their threads; nothing to draw until the window is back
        if (SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) { SDL_Delay(50); continue; }

#ifdef __APPLE__
        int w, h;
        SDL_GetWindowSizeInPixels(win, &w, &h);
        layer.drawableSize = CGSizeMake(w, h);
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            if (!drawable) { SDL_Delay(16); continue; }
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = drawable.texture;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.02, 0.04, 0.09, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            ImGui_ImplMetal_NewFrame(rp);
#else
        {
            // one frame per refresh of the window's display: the swapchain presents without waiting (mailbox, for the
            // game's own pacing: device.c), so the start screen alone would draw as fast as the GPU goes
            static uint64_t next_frame;
            const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
            uint64_t period = (uint64_t)(1e9 / (dm && dm->refresh_rate > 1 ? dm->refresh_rate : 60.0f)), now = plat_now_ns();
            bool on_time = next_frame > now && next_frame - now <= period;  // (else late, or the rate changed: start over)
            if (on_time) plat_sleep_until_ns(next_frame);
            next_frame = (on_time ? next_frame : now) + period;
            static const float clear_col[4] = {0.02f, 0.04f, 0.09f, 1};
            if (!vk_frame_begin(clear_col)) { SDL_Delay(16); continue; }
            ImGui_ImplVulkan_NewFrame();
#endif
            ImGui_ImplSDL3_NewFrame();
            // the backend (manual mode, no gamepads of its own) clears HasGamepad every frame, and ImGui then drops the
            // controller presses launcher_pad_event fed in and turns gamepad navigation off: set it again while a
            // controller is connected
            if (SDL_HasGamepad()) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            // LARECOMP_LAUNCHER_CLICK=<x>,<y>@<frame>[;...] (test, with LARECOMP_LAUNCHER_SHOT): a left click at that
            // point of the 1280 x 720 layout - the pointer is there from <frame>, presses one frame later, releases the
            // next (what a real click is to ImGui), whatever the window system does with synthetic input
            if (const char *ck = shot_at ? getenv("LARECOMP_LAUNCHER_CLICK") : NULL) {
                float sc = io.DisplaySize.y > 0 ? io.DisplaySize.y / 720.0f : 1;
                for (const char *p = ck; p && *p;) {
                    float cx = 0, cy = 0;
                    long cf = 0;
                    if (sscanf(p, "%f,%f@%ld", &cx, &cy, &cf) == 3) {
                        if (frame >= cf && frame <= cf + 2) io.AddMousePosEvent(cx * sc, cy * sc);  // (held: the backend
                        // queues the real pointer every frame)
                        if (frame == cf + 1) io.AddMouseButtonEvent(0, true);
                        if (frame == cf + 2) io.AddMouseButtonEvent(0, false), fprintf(stderr, "[launcher] test click %.0f,%.0f\n", cx, cy);
                    }
                    p = strchr(p, ';');
                    if (p) p++;
                }
            }
            ImGui::NewFrame();

            ImVec2 ds = io.DisplaySize;
            float s = ds.y / 720.0f;
            g_s = s, g_o = ImVec2(0, 0), W_ = ds.x / s, H_ = 720;
            io.FontGlobalScale = s * 0.5f;  // (the in-game menu's tabs and the questions: fonts built for ~2x)
            bool typing = typed_before || ui_text_busy();
            bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);

            ImDrawList *bg = ImGui::GetBackgroundDrawList();
            draw_art(bg, ImVec2(0, 0), ds);
            if (g_tab == TAB_PLAY) {  // the left side darkened under the text, the city open on the right
                float a = W_ * 0.42f, b = W_ * 0.72f;
                bg->AddRectFilledMultiColor(P(0, 0), P(a, H_), IM_COL32(4, 10, 19, 235), IM_COL32(4, 10, 19, 150),
                                            IM_COL32(4, 10, 19, 150), IM_COL32(4, 10, 19, 235));
                bg->AddRectFilledMultiColor(P(a, 0), P(b, H_), IM_COL32(4, 10, 19, 150), IM_COL32(4, 10, 19, 0),
                                            IM_COL32(4, 10, 19, 0), IM_COL32(4, 10, 19, 150));
            } else {
                bg->AddRectFilled(P(0, 0), P(W_, H_), IM_COL32(4, 10, 19, 150));
            }

            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ds);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::Begin("##launcher", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                                 ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::PopStyleVar();
            ImGui::SetScrollX(0), ImGui::SetScrollY(0);
            ImDrawList *dl = ImGui::GetWindowDrawList();

            // ---- top bar: logo, version, the pages, PT | EN
            dl->AddRectFilled(P(0, 0), P(W_, 64), IM_COL32(4, 10, 19, 150));
            dl->AddLine(P(0, 64), P(W_, 64), IM_COL32(255, 255, 255, 18), 1.2f * g_s);
            logo(dl, 26, 17, 30);
            float lx = 64 + text(dl, F_H2, 20, 64, 32 - text_size(F_H2, 20, "POKEV-RECOMP").y / 2, C_TEXT, "POKEV-RECOMP").x;
            text(dl, F_SMALL, 13, lx + 8, 32 - text_size(F_SMALL, 13, "v").y / 2 + 1, C_MUTED, LARECOMP_VERSION);
            const char *tab_names[N_TABS] = {TR("Play", "Jogar"), TR("Mods", "Mods"), TR("Saves", "Saves"),
                                             TR("Cheats", "Cheats"), TR("Settings", "Configurações"),
                                             TR("Online", "Online"),
                                             TR("Files", "Arquivos"), TR("About", "Sobre")};
            float tx = lx + 64;
            int prev_tab = g_tab;
            for (int i = 0; i < N_TABS; i++) {
                float lbl_w = text_size(F_LABEL, 15, tab_names[i]).x;
                bool is_online_tab = (i == TAB_ONLINE);
                float badge_w = is_online_tab ? (text_size(F_SMALL, 10, "BETA").x + 12) : 0;
                float tw = lbl_w + 28 + (is_online_tab ? badge_w + 6 : 0);
                bool cur = g_tab == i;
                ImGui::SetCursorScreenPos(P(tx, 12));
                ImGui::PushID(i);
                bool en = !busy || (i != TAB_SETTINGS && i != TAB_FILES && i != TAB_CHEATS);  // (stay put while a game is being set up)
                ImGui::BeginDisabled(!en);
                if (ui_invisible_button("##tab", S(tw, 40), ImGuiButtonFlags_EnableNav)) g_tab = i;
                ImGui::EndDisabled();
                bool hot = item_hot();
                ImGui::PopID();
                if (cur) {
                    dl->AddRectFilled(P(tx, 12), P(tx + tw, 52), IM_COL32(242, 181, 68, 40), 10 * g_s);
                    dl->AddRectFilled(P(tx + 10, 49), P(tx + tw - 10, 52), C_GOLD, 2 * g_s);
                } else if (hot) dl->AddRectFilled(P(tx, 12), P(tx + tw, 52), IM_COL32(255, 255, 255, 18), 10 * g_s);
                float th = text_size(F_LABEL, 15, tab_names[i]).y;
                text(dl, F_LABEL, 15, tx + 14, 32 - th / 2, cur ? C_GOLD_HI : !en ? IM_COL32(159, 179, 194, 110) : C_SOFT,
                     tab_names[i]);
                if (is_online_tab) {
                    float bx = tx + 14 + lbl_w + 6, by = 32 - 8, bh = 16;
                    dl->AddRectFilled(P(bx, by), P(bx + badge_w, by + bh), IM_COL32(242, 181, 68, 48), 8 * g_s);
                    float bth = text_size(F_SMALL, 10, "BETA").y;
                    text(dl, F_SMALL, 10, bx + 6, 32 - bth / 2, C_GOLD_HI, "BETA");
                }
                tx += tw + 4;
            }
            {  // PT | EN
                float sw = 92, sx = W_ - 24 - sw, sy = 17, sh = 30;
                dl->AddRectFilled(P(sx, sy), P(sx + sw, sy + sh), IM_COL32(255, 255, 255, 18), sh / 2 * g_s);
                for (int i = 0; i < 2; i++) {
                    bool on = (i == 0) == g_pt;
                    float bx = sx + 3 + i * (sw - 6) / 2, bw = (sw - 6) / 2;
                    ImGui::SetCursorScreenPos(P(bx, sy + 3));
                    ImGui::PushID(100 + i);
                    if (ui_invisible_button("##lang", S(bw, sh - 6), ImGuiButtonFlags_EnableNav)) {
                        g_settings.ui_lang = i == 0 ? UI_LANG_PT : UI_LANG_EN;
    settings_save();
                        lang_update();
                    }
                    bool hot = item_hot();
                    ImGui::PopID();
                    if (on) dl->AddRectFilled(P(bx, sy + 3), P(bx + bw, sy + sh - 3), C_TEXT, (sh - 6) / 2 * g_s);
                    else if (hot) dl->AddRectFilled(P(bx, sy + 3), P(bx + bw, sy + sh - 3), IM_COL32(255, 255, 255, 30), (sh - 6) / 2 * g_s);
                    const char *l = i == 0 ? "PT" : "EN";
                    ImVec2 ts = text_size(F_LABEL, 13, l);
                    text(dl, F_LABEL, 13, bx + (bw - ts.x) / 2, sy + (sh - ts.y) / 2, on ? IM_COL32(8, 19, 31, 255) : C_SOFT, l);
                }
            }
            // L / R (Q / E) change pages (not while typing, in a question, or setting a binding)
            int cap_dev;
            bind_capture_active(&cap_dev, NULL, NULL);
            if (!typing && !popup && cap_dev < 0 && !(busy && g_tab == TAB_PLAY)) {
                int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || (g_tab != TAB_SETTINGS && ImGui::IsKeyPressed(ImGuiKey_E, false)) ? 1
                         : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || (g_tab != TAB_SETTINGS && ImGui::IsKeyPressed(ImGuiKey_Q, false)) ? -1 : 0;
                if (g_tab == TAB_SETTINGS) step = 0;  // (L / R are the settings tabs' own there)
                if (step) g_tab = (g_tab + step + N_TABS) % N_TABS;
            }
            if (g_tab != prev_tab) {
                bind_capture_cancel();
    settings_save();
                if (g_tab == TAB_SETTINGS) { static bool opened; menu_tabs_focus(!opened); opened = true; }
                if (g_tab == TAB_SAVES) g_save_scanned = false;
                if (g_tab == TAB_MODS) g_mods_changed = true;
                if (g_tab == TAB_PLAY) g_focus_play = true;
            }
            // B / Esc on a page goes back to Play
            bool back_key = !typing && !popup && cap_dev < 0 &&
                            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false));

            pthread_mutex_lock(&g_lock);
            std::string src = g_src, job = g_job;
            bool failed = g_job_failed;
            pthread_mutex_unlock(&g_lock);
            bool ready = status.empty();
            Status bar = {C_GREEN, TR("All set · game files checked · game code built",
                                      "Tudo pronto · arquivos verificados · código do jogo compilado")};

            // ================= Play
            if (g_tab == TAB_PLAY) {
                float x = 72, w = fminf(640, W_ - 144);
                {   // Game selector: Pokémon Violet | Pokémon Scarlet (disabled while a build/setup is running)
                    const char *cur_slot = active_slot_name();
                    std::string v_dir = resolve_slot_dir("violet"), s_dir = resolve_slot_dir("scarlet");
                    bool v_ready = check_game_files(v_dir).empty(), s_ready = check_game_files(s_dir).empty();
                    float sw = 186, sh = 30, sy = 64;
                    struct { const char *slot, *label; bool ready; } opts[2] = {
                        {"violet",  "Pokémon Violet",  v_ready},
                        {"scarlet", "Pokémon Scarlet", s_ready},
                    };
                    panel(dl, x, sy, sw * 2 + 8, sh + 6, C_PANEL, IM_COL32(255, 255, 255, 34), 10);
                    for (int gi = 0; gi < 2; gi++) {
                        bool on = !strcmp(cur_slot, opts[gi].slot);
                        float bx = x + 3 + gi * (sw + 2);
                        ImGui::SetCursorScreenPos(P(bx, sy + 3));
                        char bid[32];
                        snprintf(bid, sizeof bid, "##game_%s", opts[gi].slot);
                        if (ImGui::InvisibleButton(bid, ImVec2(sw * g_s, sh * g_s)) && !busy && !on) {
                            g_settings.active_game = gi == 0 ? ACTIVE_GAME_VIOLET : ACTIVE_GAME_SCARLET;
    settings_save();
                            g_root = resolve_slot_dir(opts[gi].slot);
                            status = check_game_files(g_root);
                            ready = status.empty();
                            g_changing_folder = false;
                            g_save_scanned = false;
                            party_invalidate();
                            pthread_mutex_lock(&g_lock);
                            g_src.clear();
                            g_fail = 0;
                            g_fail_detail.clear();
                            g_job_hint.clear();
                            g_job_failed = false;
                            pthread_mutex_unlock(&g_lock);
                            fprintf(stderr, "[launcher] switched active game to %s (%s)\n", opts[gi].slot, g_root.c_str());
                        }
                        bool hov = ImGui::IsItemHovered() && !busy;
                        ImU32 bg = on ? (gi == 0 ? IM_COL32(138, 102, 224, 235) : IM_COL32(218, 86, 72, 235))
                                      : (hov ? IM_COL32(255, 255, 255, 24) : 0);
                        if (bg) dl->AddRectFilled(P(bx, sy + 3), P(bx + sw, sy + 3 + sh), bg, 8 * g_s);
                        ImVec2 ts = text_size(F_LABEL, 13, opts[gi].label);
                        text(dl, F_LABEL, 13, bx + (sw - ts.x) / 2, sy + 3 + (sh - ts.y) / 2,
                             on ? IM_COL32(255, 255, 255, 255) : (busy ? C_MUTED : C_SOFT), opts[gi].label);
                    }
                }
                if (busy) {
                    // ---- setting up: the steps, the bar, PLAY greyed out until it's done
                    float f = test_busy ? 0.62f : extract_progress();
                    bool building = g_build_frac >= 0, icons = job.find("button icons") != std::string::npos;
                    int step = icons ? 2 : building ? 1 : 0;
                    page_title(dl, x, 104, TR("FIRST TIME · ONLY ONCE", "PRIMEIRA VEZ · SÓ ACONTECE UMA VEZ"),
                               TR("Getting the game ready", "Preparando o jogo"));
                    text(dl, F_BODY, 16, x, 196, C_SOFT, TR("Your game files are read and the game's code is compiled for "
                                                            "your processor. You can leave this window open and do "
                                                            "something else.", "Os seus arquivos do jogo são lidos e o "
                                                            "código do jogo é compilado para o seu processador. Pode "
                                                            "deixar esta janela aberta e fazer outra coisa."), w);
                    float cy = 262, ch = 230;
                    panel(dl, x, cy, w, ch);
                    char pct[16];
                    snprintf(pct, sizeof pct, "%d%%", (int)(f * 100));
                    ImVec2 ps = text(dl, F_H2, 30, x + 24, cy + 16, C_GOLD_HI, pct);
                    const char *now_t = step == 0 ? TR("Reading your game files", "Lendo os seus arquivos do jogo")
                                      : step == 1 ? TR("Compiling the game's code", "Compilando o código do jogo")
                                                  : TR("Drawing the button icons", "Desenhando os ícones dos botões");
                    text(dl, F_BODY, 15, x + 34 + ps.x, cy + 16 + ps.y - text_size(F_BODY, 15, now_t).y - 4, C_SOFT, now_t);
                    float by = cy + 24 + ps.y;
                    dl->AddRectFilled(P(x + 24, by), P(x + w - 24, by + 12), IM_COL32(255, 255, 255, 22), 6 * g_s);
                    if (f > 0) dl->AddRectFilledMultiColor(P(x + 24, by), P(x + 24 + (w - 48) * f, by + 12), C_TEAL, C_GOLD,
                                                           C_GOLD, C_TEAL);
                    const char *steps[3] = {TR("Read your game files", "Ler os seus arquivos do jogo"),
                                            TR("Compile the game's code (the longest part)", "Compilar o código do jogo (a parte mais demorada)"),
                                            TR("Draw the button icons", "Desenhar os ícones dos botões")};
                    for (int i = 0; i < 3; i++) {
                        float ly = by + 30 + i * 34;
                        ImU32 c = i < step ? C_TEXT : i == step ? C_GOLD_HI : C_MUTED;
                        if (i < step) icon(dl, IC_CHECK, x + 36, ly + 10, 20, C_GREEN);
                        else if (i == step) {
                            float t = (float)ImGui::GetTime() * 5;
                            dl->AddCircle(P(x + 36, ly + 10), 8 * g_s, IM_COL32(255, 215, 122, 70), 24, 2 * g_s);
                            dl->PathArcTo(P(x + 36, ly + 10), 8 * g_s, t, t + 1.8f, 12);
                            dl->PathStroke(C_GOLD_HI, 0, 2.2f * g_s);
                        } else dl->AddCircle(P(x + 36, ly + 10), 8 * g_s, C_MUTED, 24, 1.6f * g_s);
                        text(dl, F_BODY, 15, x + 56, ly, c, steps[i]);
                    }
                    button("##play_wait", TR("PLAY", "JOGAR"), x, cy + ch + 26, 200, 60, BTN_PRIMARY, false, IC_PLAY, F_BTN, 24);
                    text(dl, F_BODY, 14, x + 220, cy + ch + 46, C_MUTED,
                         TR("After an update only what changed is compiled again.",
                            "Depois de atualizações, só o que mudou é compilado de novo."));
                    bar = {C_GOLD, TR("Setting up the game...", "Preparando o jogo...")};
                } else if (!ready || g_changing_folder) {
                    // ---- not set up (or choosing another dump): the folder with the dump + keys, then set up
                    bool rebuild = !ready && src.empty() && check_copied_files(g_root).empty();  // (an update: new code)
                    page_title(dl, x, 104, rebuild ? TR("AFTER AN UPDATE", "DEPOIS DE UMA ATUALIZAÇÃO")
                                                   : (!strcmp(active_slot_name(), "scarlet") ? "POKÉMON SCARLET" : "POKÉMON VIOLET"),
                               rebuild ? TR("The game code needs a rebuild", "O código do jogo precisa ser recompilado")
                                       : TR("Set up the game files to play", "Prepare os arquivos do jogo para jogar"));
                    const char *what = rebuild
                        ? TR("This version of PokeV-Recomp builds the game's code a little differently. Your game files "
                             "are already here: only the code is compiled again (a few minutes).",
                             "Esta versão do PokeV-Recomp compila o código do jogo de um jeito um pouco diferente. Os seus "
                             "arquivos do jogo já estão aqui: só o código é compilado de novo (alguns minutos).")
                        : TR("Choose the folder with your own copy of Pokémon Violet or Scarlet, either way:\n"
                             "· a .nup (one file with the game, its update and DLC, made with the NUP tool): no keys "
                             "needed;\n"
                             "· the game extracted (exefs and romfs folders, as an emulator or your Switch extracts them): "
                             "no keys needed;\n"
                             "· or your dump: the base game (.xci or .nsp), optionally the update and the DLC (.nsp), and "
                             "the prod.keys from your Switch.\n"
                             "You can also drop the folder (or the .nup) on this window. The game isn't included with "
                             "PokeV-Recomp.",
                             "Escolha a pasta com a sua própria cópia de Pokémon Violet ou Scarlet, de um destes jeitos:\n"
                             "· um .nup (um arquivo com o jogo, a atualização e a DLC, feito com a ferramenta NUP): sem "
                             "precisar de keys;\n"
                             "· o jogo extraído (pastas exefs e romfs, como um emulador ou o seu Switch extraem): sem "
                             "precisar de keys;\n"
                             "· ou o seu dump: o jogo base (.xci ou .nsp), se quiser a atualização e a DLC (.nsp), e o "
                             "prod.keys do seu Switch.\n"
                             "Também dá para arrastar a pasta (ou o .nup) para esta janela. O jogo não vem com o "
                             "PokeV-Recomp.");
                    float ty = 196 + text(dl, F_BODY, 16, x, 196, C_SOFT, what, w).y + 22;
                    if (!rebuild) {
                        panel(dl, x, ty, w, 64, C_PANEL);
                        icon(dl, IC_FOLDER, x + 30, ty + 32, 22, src.empty() ? C_MUTED : C_TEAL);
                        std::string shown = src.empty() ? TR("No folder chosen yet", "Nenhuma pasta escolhida ainda") : src;
                        dl->PushClipRect(P(x + 50, ty), P(x + w - 150, ty + 64), true);
                        text(dl, F_BODY, 15, x + 52, ty + 32 - text_size(F_BODY, 15, "A").y / 2, src.empty() ? C_MUTED : C_TEXT,
                             shown.c_str());
                        dl->PopClipRect();
                        if (button("##pick", TR("Choose...", "Escolher..."), x + w - 138, ty + 12, 124, 40, BTN_SECONDARY))
                            SDL_ShowOpenFolderDialog(picked, NULL, win, NULL, false);
                        ty += 84;
                    }
                    bool can = rebuild || !src.empty();
                    if (button("##setup", rebuild ? TR("Compile now", "Compilar agora") : TR("Set up the game", "Preparar o jogo"),
                               x, ty, 0, 54, BTN_PRIMARY, can, IC_PLAY, F_LABEL, 17, true)) {
                        pthread_mutex_lock(&g_lock);
                        g_busy = true;
                        pthread_mutex_unlock(&g_lock);
                        pthread_t t;
                        pthread_create(&t, NULL, extract_thread, NULL);
                        pthread_detach(t);
                    }
                    if (g_changing_folder && ready) {
                        if (button("##cancel_folder", TR("Cancel", "Cancelar"), x + 260, ty + 7, 0, 40, BTN_GHOST) || back_key)
                            g_changing_folder = false, g_focus_play = true;
                    }
                    ty += 74;
                    if (failed && g_fail) {  // what went wrong, and what to do
                        std::string hint = g_fail_detail.empty() ? fail_hint(g_fail, g_pt) : g_fail_detail + "\n" + fail_hint(g_fail, g_pt);
                        float hh = text_size(F_BODY, 14, hint.c_str(), w - 48).y;
                        panel(dl, x, ty, w, hh + 64, IM_COL32(40, 12, 10, 220), IM_COL32(255, 138, 112, 90));
                        text(dl, F_LABEL, 16, x + 24, ty + 14, C_RED, fail_head(g_fail, g_pt));
                        text(dl, F_BODY, 14, x + 24, ty + 42, C_SOFT, hint.c_str(), w - 48);
                    }
                    bar = failed && g_fail ? Status{C_RED, fail_head(g_fail, g_pt)}
                        : Status{C_GOLD, rebuild ? TR("The game code needs a rebuild", "O código do jogo precisa ser recompilado")
                                                 : TR("Set up the game files to play", "Prepare os arquivos do jogo para jogar")};
                } else {
                    // ---- ready
                    const GameIdentity *gid = game_identity_for_dir(g_root.c_str());
                    const char *title = (gid && strstr(gid->game, "Scarlet")) ? "POKÉMON SCARLET" : "POKÉMON VIOLET";
                    page_title(dl, x, 104, title, TR("Ready to play", "Pronto para jogar"));
                    float ty = 196 + text(dl, F_BODY, 17, x, 196, C_SOFT, TR("Your game files are set up and the game's code "
                                                                              "is compiled for this PC.", "Os seus arquivos do "
                                                                              "jogo estão configurados e o código já foi "
                                                                              "compilado para este PC."), w).y + 18;
                    time_t play_save_t = 0;
                    unsigned long long play_save_b = 0;
                    std::string play_s0 = save_slot0_dir();
                    if (is_dir(play_s0.c_str())) tree_stat(play_s0.c_str(), play_save_t, play_save_b);
                    float cx = x;
                    cx += chip(dl, cx, ty, IC_CHECK, std::string(TR("Version ", "Versão ")) + game_version(g_root) +
                                                      (is_dir(g_root + "/aoc") ? " + DLC" : "")) + 8;
                    int on = mods_on_for_active_count();
                    char mods_t[64];
                    snprintf(mods_t, sizeof mods_t, on == 1 ? TR("1 mod on", "1 mod ativo") : TR("%d mods on", "%d mods ativos"), on);
                    cx += chip(dl, cx, ty, IC_LAYERS, mods_t) + 8;
                    if (play_save_t) chip(dl, cx, ty, IC_SAVE, std::string(TR("Save from ", "Save de ")) + fmt_time(play_save_t));
                    ty += 34 + 34;
                    bool rec_blocked = updater_is_recovery_blocked();
                    NextendoLaunchBlock online_block = nextendo_auth_check_launch_gate();
                    bool online_blocked = online_block != NEXTENDO_LAUNCH_ALLOWED;
                    bool launch_blocked = rec_blocked || online_blocked;
                    if (rec_blocked) {
                        UpdaterSnapshot rs = updater_get_snapshot();
                        float bh = 112;
                        panel(dl, x, ty - 12, w, bh);
                        dl->AddRect(P(x, ty - 12), P(x + w, ty - 12 + bh), IM_COL32(255, 108, 108, 180), 14 * g_s, 0, 1.5f * g_s);
                        text(dl, F_LABEL, 14, x + 20, ty, C_RED,
                             TR("UPDATE RECOVERY REQUIRED · PLAY DISABLED",
                                "RECUPERAÇÃO DE ATUALIZAÇÃO NECESSÁRIA · JOGAR DESATIVADO"));
                        std::string rmsg = !rs.install_error.empty()
                            ? rs.install_error
                            : std::string(TR("An interrupted update left this installation incomplete. Restore .PokeV-Recomp.update.bak or reinstall.",
                                             "Uma atualização interrompida deixou esta instalação incompleta. Restaure .PokeV-Recomp.update.bak ou reinstale."));
                        text(dl, F_BODY, 14, x + 20, ty + 24, C_TEXT, rmsg.c_str(), w - 40);
                        ty += bh + 10;
                    } else if (online_blocked) {
                        const char *otitle = online_block == NEXTENDO_LAUNCH_AUTH_IN_PROGRESS
                            ? TR("NEXTENDO SIGN-IN IN PROGRESS · PLAY WAITING",
                                 "LOGIN NEXTENDO EM ANDAMENTO · AGUARDE PARA JOGAR")
                            : online_block == NEXTENDO_LAUNCH_PROFILE_INCOMPATIBLE
                            ? TR("NEXTENDO ONLINE PROFILE INCOMPATIBLE · PLAY DISABLED",
                                 "PERFIL NEXTENDO ONLINE INCOMPATÍVEL · JOGAR DESATIVADO")
                            : online_block == NEXTENDO_LAUNCH_CONFIG_INCOMPLETE
                            ? TR("NEXTENDO SESSION INCOMPLETE · SIGN IN AGAIN",
                                 "SESSÃO NEXTENDO INCOMPLETA · FAÇA LOGIN NOVAMENTE")
                            : TR("NEXTENDO ONLINE ENABLED · SIGN IN REQUIRED",
                                 "NEXTENDO ONLINE ATIVADO · LOGIN NECESSÁRIO");
                        const char *omsg = online_block == NEXTENDO_LAUNCH_AUTH_IN_PROGRESS
                            ? TR("Wait for Nextendo sign-in to finish before starting the game, or turn Nextendo Online OFF to play offline.",
                                 "Aguarde o login do Nextendo terminar antes de iniciar o jogo, ou desative o Nextendo Online para jogar offline.")
                            : online_block == NEXTENDO_LAUNCH_PROFILE_INCOMPATIBLE
                            ? TR("LARECOMP_NEXTENDO_EXPERIMENT overrides the profile away from npln-reference. Clear the override or turn Online OFF.",
                                 "LARECOMP_NEXTENDO_EXPERIMENT sobrescreveu o perfil fora de npln-reference. Remova o override ou desative o Online.")
                            : TR("Sign in on the Online tab so the game receives your session and TLS roots, or turn Nextendo Online OFF to play offline.",
                                 "Faça login na aba Online para o jogo receber sua sessão e certificados TLS, ou desative o Nextendo Online para jogar offline.");
                        float bh = 122;
                        panel(dl, x, ty - 12, w, bh);
                        dl->AddRect(P(x, ty - 12), P(x + w, ty - 12 + bh), IM_COL32(255, 196, 86, 185), 14 * g_s, 0, 1.5f * g_s);
                        text(dl, F_LABEL, 14, x + 20, ty, C_GOLD_HI, otitle);
                        text(dl, F_BODY, 13.5f, x + 20, ty + 22, C_TEXT, omsg, w - 40);
                        if (button("##go_online_tab", TR("Open Online tab", "Abrir aba Online"), x + 20, ty + 66, 180, 34, BTN_SECONDARY))
                            g_tab = TAB_ONLINE;
                        if (button("##play_offline_off", TR("Turn Online OFF (play offline)", "Desligar Online (jogar offline)"),
                                   x + 212, ty + 66, 250, 34, BTN_SECONDARY)) {
                            net_set_enabled(false);
                            nextendo_auth_signout();
                            settings_save();
                            online_block = NEXTENDO_LAUNCH_ALLOWED;
                            online_blocked = false;
                            launch_blocked = rec_blocked;
                        }
                        ty += bh + 10;
                    }
                    bool pressed = button("##play", TR("PLAY", "JOGAR"), x, ty, 0, 68, BTN_PRIMARY, !launch_blocked, IC_PLAY, F_BTN, 26);
                    if (g_focus_play && !launch_blocked) ImGui::SetKeyboardFocusHere(-1), g_focus_play = false;
                    float pw = ImGui::GetItemRectSize().x / g_s;
                    if (button("##chg", TR("Change game folder", "Trocar pasta do jogo"), x + pw + 14, ty + 8, 0, 52, BTN_SECONDARY,
                               true, IC_FOLDER)) {
                        g_changing_folder = true;
                        pthread_mutex_lock(&g_lock);
                        g_src.clear();
                        pthread_mutex_unlock(&g_lock);
                    }
                    float chg_w = ImGui::GetItemRectSize().x / g_s;
                    if (button("##rebuild", TR("Recompile game", "Recompilar jogo"), x + pw + 14 + chg_w + 14, ty + 8, 0, 52, BTN_SECONDARY,
                               true)) {
                        std::string lib = g_root + "/" + GAMELIB_NAME;
                        std::string lib_id = lib + ".id";
                        remove(lib.c_str());
                        remove(lib_id.c_str());
                        pthread_mutex_lock(&g_lock);
                        g_src = g_root;
                        pthread_t th;
                        pthread_create(&th, NULL, extract_thread, NULL);
                        pthread_detach(th);
                        pthread_mutex_unlock(&g_lock);
                    }
                    party_icons_kick();
                    raid_tables_kick();
                    party_panel(dl, x, ty + 68 + 34, w);
                    if (launch_blocked) {
                        pressed = false;
                        g_play_pending = false;
                        bar = rec_blocked
                            ? Status{C_RED, TR("Update recovery required — Play disabled",
                                               "Recuperação de atualização necessária — Jogar desativado")}
                            : Status{C_GOLD, online_block == NEXTENDO_LAUNCH_AUTH_IN_PROGRESS
                                                 ? TR("Nextendo sign-in in progress — Play waiting",
                                                      "Login Nextendo em andamento — aguardando")
                                                 : TR("Nextendo Online enabled — sign in or turn Online OFF to play",
                                                      "Nextendo Online ativado — faça login ou desligue o Online para jogar")};
                    }
                    if (!launch_blocked && g_play_pending) pressed = true, g_play_pending = false;
                    // (a settings file from before the recommendation that already holds it: nothing to offer)
                    if (g_settings.video_rec == VREC_ASK && g_video_rec.known && settings_video_matches_recommended())
                        g_settings.video_rec = VREC_DONE, settings_save();
                    bool offer_video = g_settings.video_rec == VREC_ASK && g_video_rec.known;
                    if (pressed && !launch_blocked) {  // first PLAY ever: this PC's video settings, the aspect ratio question, how to reach our menu
                        if (offer_video) ImGui::OpenPopup("##videorec");
                        else if (!g_settings.aspect_asked) ImGui::OpenPopup("##aspect");
                        else if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");
                        else play = true;
                    }
                    if (g_tip_test) ImGui::OpenPopup(g_settings.aspect_asked ? "##menutip" : "##aspect"), g_tip_test = false;
                    if (g_video_test && g_video_rec.known) ImGui::OpenPopup("##videorec"), g_video_test = false;
                    if (video_prompt(s)) {
                        if (!g_settings.aspect_asked) ImGui::OpenPopup("##aspect");
                        else if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");
                        else if (!launch_blocked) play = true;
                    }
                    if (aspect_prompt(s)) {
                        if (g_settings.menu_tip_seen) { if (!launch_blocked) play = true; }
                        else ImGui::OpenPopup("##menutip");
                    }
                    if (menu_tip(s) && !launch_blocked) play = true;
                }
            }

            // ================= Mods
            if (g_tab == TAB_MODS) {
                float x = 56, w = W_ - 112, y = 88;
                ImVec2 ts = text(dl, F_H1, 36, x, y, C_TEXT, TR("Mods", "Mods"));
                char cnt[64];
                snprintf(cnt, sizeof cnt, TR("%d of %d on", "%d de %d ativos"), mods_on_count(), (int)g_mods.size());
                float cw = text_size(F_LABEL, 13, cnt).x + 24;
                dl->AddRectFilled(P(x + ts.x + 14, y + ts.y / 2 - 13), P(x + ts.x + 14 + cw, y + ts.y / 2 + 13),
                                  IM_COL32(63, 208, 201, 40), 13 * g_s);
                text(dl, F_LABEL, 13, x + ts.x + 26, y + ts.y / 2 - text_size(F_LABEL, 13, cnt).y / 2, IM_COL32(127, 230, 224, 255), cnt);
                if (button("##openmods", TR("Open mods folder", "Abrir pasta de mods"), x + w - 220, y + 6, 220, 44, BTN_SECONDARY,
                           true, IC_FOLDER)) {
                    mkdir("mods", 0755);
                    reveal_folder("mods");
                }
                y += ts.y + 10;
                y += text(dl, F_BODY, 15, x, y, C_SOFT, TR("Shared mod library (mods/<name>/romfs): new mods apply to both "
                                                          "Violet and Scarlet by default (not a compatibility guarantee for "
                                                          "title-specific mods). Toggle global or per-game application below.",
                                                          "Biblioteca compartilhada (mods/<nome>/romfs): novos mods são "
                                                          "aplicados a Violet e Scarlet por padrão (sem garantia de "
                                                          "compatibilidade para mods exclusivos de uma versão)."), w).y + 16;
                {   // the PT-BR translation: PKG Traduções' download and their credit (installed: a pointer to its row)
                    bool have = false;
                    for (auto &m : g_mods) have |= mod_is_ptbr(m.name);
                    float ch = 92;
                    dl->AddRectFilled(P(x, y), P(x + w, y + ch), IM_COL32(242, 181, 68, 26), 14 * g_s);
                    dl->AddRect(P(x, y), P(x + w, y + ch), IM_COL32(242, 181, 68, 110), 14 * g_s, 0, 1.2f * g_s);
                    text(dl, F_LABEL, 17, x + 20, y + 14, C_GOLD_HI,
                         TR("Brazilian Portuguese translation - by PKG Traduções", "Tradução para português do Brasil - por PKG Traduções"));
                    text(dl, F_BODY, 13, x + 20, y + 42, C_SOFT,
                         have ? TR("Installed: switch it on or off in the list below. Translation credits: PKG Traduções "
                                   "(pkgtraducoes.com.br).", "Instalada: ligue ou desligue na lista abaixo. Créditos da tradução: "
                                   "PKG Traduções (pkgtraducoes.com.br).")
                              : TR("Download it, then drop the archive on this window (or use Install a mod below). "
                                   "Translation credits: PKG Traduções.", "Baixe e depois arraste o arquivo para esta janela (ou use "
                                   "Instalar um mod, aqui embaixo). Créditos da tradução: PKG Traduções."), w - 470);
                    if (!have && button("##ptbr_dl", TR("Download", "Baixar"), x + w - 432, y + 24, 200, 44, BTN_PRIMARY, true, IC_GLOBE)) {
                        const char *u = getenv("LARECOMP_PTBR_URL");
                        SDL_OpenURL(u && *u ? u : PTBR_DOWNLOAD_URL);
                    }
                    if (button("##ptbr_site", TR("PKG's site", "Site da PKG"), x + w - 220, y + 24, 200, 44, BTN_SECONDARY, true, IC_GLOBE))
                        SDL_OpenURL(PTBR_SITE_URL);
                    y += ch + 14;
                }
                float list_h = H_ - 48 - 24 - 112 - 16 - y;
                ImGui::SetCursorScreenPos(P(x, y));
                ImGui::BeginChild("##modlist", S(w, list_h), 0, ImGuiWindowFlags_NavFlattened);
                ImDrawList *cl = ImGui::GetWindowDrawList();
                int move_from = -1, move_to = -1, remove_at = -1;
                bool changed = false;
                if (g_mods.empty()) {
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    cl->AddText(F_BODY, 15 * g_fb * g_s, ImVec2(o.x, o.y + 10 * g_s), C_MUTED,
                                TR("No mods yet. Install one below, or drop a .zip / folder on this window.",
                                   "Nenhum mod ainda. Instale um aqui embaixo, ou arraste um .zip / pasta para esta janela."));
                }
                for (int i = 0; i < (int)g_mods.size(); i++) {
                    ModEntry &m = g_mods[i];
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    float rw = w - 16, rh = 64;
                    ImVec2 save_o = g_o;
                    g_o = ImVec2(o.x - 0, o.y);  // (row-local coordinates for the helpers)
                    cl->AddRectFilled(P(0, 0), P(rw, rh), m.on ? C_PANEL : IM_COL32(8, 19, 31, 170), 14 * g_s);
                    cl->AddRect(P(0, 0), P(rw, rh), C_LINE, 14 * g_s, 0, 1.2f * g_s);
                    cl->AddRectFilled(P(12, 10), P(56, 54), m.on ? IM_COL32(63, 208, 201, 36) : IM_COL32(255, 255, 255, 16), 10 * g_s);
                    std::string ini = m.name.substr(0, 2);
                    for (auto &c : ini) c = (char)toupper((unsigned char)c);
                    ImVec2 is = text_size(F_H2, 16, ini.c_str());
                    text(cl, F_H2, 16, 34 - is.x / 2, 32 - is.y / 2, m.on ? IM_COL32(127, 230, 224, 255) : C_MUTED, ini.c_str());
                    text(cl, F_LABEL, 17, 70, 10, m.on ? C_TEXT : C_SOFT, m.name.c_str());
                    char sub[224];
                    snprintf(sub, sizeof sub,
                             TR("%d files · mods/%s%s · Violet: %s · Scarlet: %s%s",
                                "%d arquivos · mods/%s%s · Violet: %s · Scarlet: %s%s"),
                             m.files, m.name.c_str(),
                             mod_is_ptbr(m.name) ? TR(" · by PKG Traduções", " · por PKG Traduções") : "",
                             (m.on && m.violet) ? TR("on", "sim") : TR("off", "não"),
                             (m.on && m.scarlet) ? TR("on", "sim") : TR("off", "não"),
                             m.on ? "" : TR(" · global off", " · desligado"));
                    text(cl, F_BODY, 13, 70, 36, C_MUTED, sub);
                    ImGui::PushID(i);
                    float bx = rw - 16 - 54 - 3 * 44 - 164;
                    if (button("##v", "Violet", bx, 16, 74, 32, (m.on && m.violet) ? BTN_PRIMARY : BTN_SECONDARY, m.on, 0,
                               F_LABEL, 12, false)) {
                        m.violet = !m.violet;
                        changed = true;
                    }
                    if (button("##s", "Scarlet", bx + 80, 16, 74, 32, (m.on && m.scarlet) ? BTN_PRIMARY : BTN_SECONDARY, m.on,
                               0, F_LABEL, 12, false)) {
                        m.scarlet = !m.scarlet;
                        changed = true;
                    }
                    float tx_on = bx + 164;
                    if (toggle("##on", &m.on, tx_on, 17)) changed = true;
                    if (button("##up", "", tx_on + 66, 14, 36, 36, BTN_GHOST, i > 0, IC_CHEV_UP)) move_from = i, move_to = i - 1;
                    if (button("##dn", "", tx_on + 106, 14, 36, 36, BTN_GHOST, i + 1 < (int)g_mods.size(), IC_CHEV_DOWN))
                        move_from = i, move_to = i + 1;
                    if (button("##rm", "", tx_on + 146, 14, 36, 36, BTN_GHOST, true, IC_TRASH)) remove_at = i;
                    ImGui::PopID();
                    g_o = save_o;
                    ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + (rh + 10) * g_s));
                    ImGui::Dummy(ImVec2(1, 0));
                }
                ImGui::EndChild();
                if (move_from >= 0) std::swap(g_mods[move_from], g_mods[move_to]), changed = true;
                static std::string confirm_name;
                if (remove_at >= 0) confirm_name = g_mods[remove_at].name, ImGui::OpenPopup("##rmmod");
                if (begin_question("##rmmod", s)) {
                    ImGui::PushTextWrapPos(0);
                    ImGui::Text(TR("Delete the mod \"%s\"?", "Apagar o mod \"%s\"?"), confirm_name.c_str());
                    ImGui::TextDisabled("%s", TR("Its folder in mods/ is deleted. To keep it, just switch it off.",
                                                 "A pasta dele em mods/ é apagada. Para guardar, é só desligar."));
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0, 10 * s));
                    if (ImGui::Button(TR("Delete", "Apagar"), ImVec2(220 * s, 44 * s))) {
                        plat_remove_tree(("mods/" + confirm_name).c_str());
                        fprintf(stderr, "[launcher] mod deleted: %s\n", confirm_name.c_str());
                        g_mods_changed = true;
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    ImGui::SetItemDefaultFocus();
                    if (ImGui::Button(TR("Cancel", "Cancelar"), ImVec2(220 * s, 44 * s)) ||
                        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                        ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                if (changed) mods_store();
                // install: a big drop zone (also a button: the file picker)
                float zy = H_ - 48 - 24 - 112;
                bool mbusy = g_mod_busy;
                static const SDL_DialogFileFilter mod_f[] = {{"Mods (.zip, .rar, .7z)", "zip;rar;7z"}};
                if (button("##install", "", x, zy, w - 236, 112, BTN_GHOST, !mbusy))
                    SDL_ShowOpenFileDialog(picked_mod, NULL, win, mod_f, 1, NULL, false);
                ImVec2 a = P(x, zy), b = P(x + w - 236, zy + 112);
                {  // the dashed border
                    float seg = 14 * g_s, gap = 8 * g_s;
                    for (float px = a.x; px < b.x; px += seg + gap) {
                        dl->AddLine(ImVec2(px, a.y), ImVec2(fminf(px + seg, b.x), a.y), IM_COL32(242, 181, 68, 130), 2 * g_s);
                        dl->AddLine(ImVec2(px, b.y), ImVec2(fminf(px + seg, b.x), b.y), IM_COL32(242, 181, 68, 130), 2 * g_s);
                    }
                    for (float py = a.y; py < b.y; py += seg + gap) {
                        dl->AddLine(ImVec2(a.x, py), ImVec2(a.x, fminf(py + seg, b.y)), IM_COL32(242, 181, 68, 130), 2 * g_s);
                        dl->AddLine(ImVec2(b.x, py), ImVec2(b.x, fminf(py + seg, b.y)), IM_COL32(242, 181, 68, 130), 2 * g_s);
                    }
                }
                icon(dl, IC_UP_ARROW, x + 46, zy + 56, 30, C_GOLD);
                text(dl, F_LABEL, 18, x + 78, zy + 26, C_TEXT, mbusy ? TR("Installing...", "Instalando...") : TR("Install a mod", "Instalar um mod"));
                text(dl, F_BODY, 14, x + 78, zy + 56, C_SOFT, TR("Drop a .zip, .rar, .7z or a folder here, or click to choose a file",
                                                                 "Arraste um .zip, .rar, .7z ou uma pasta para cá, ou clique para escolher"),
                     w - 236 - 100);
                if (button("##installdir", TR("Install a folder...", "Instalar pasta..."), x + w - 220, zy + 34, 220, 44,
                           BTN_SECONDARY, !mbusy, IC_FOLDER))
                    SDL_ShowOpenFolderDialog(picked_mod, NULL, win, NULL, false);
                pthread_mutex_lock(&g_mod_lock);
                std::string mm = g_mod_msg;
                bool mf = g_mod_failed;
                pthread_mutex_unlock(&g_mod_lock);
                bar = mbusy ? Status{C_GOLD, TR("Installing a mod...", "Instalando um mod...")}
                    : !mm.empty() ? Status{mf ? C_RED : C_GREEN, mm}
                    : Status{C_TEAL, TR("Changes apply from the next game start", "As mudanças valem a partir do próximo início do jogo")};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ================= Saves
            if (g_tab == TAB_SAVES) {
                import_save();  // (a folder picked or dropped: runs here, on the UI thread)
                save_export();
                static std::string last_msg;
                if (g_save_msg != last_msg) last_msg = g_save_msg, g_save_scanned = false;
                const char *cur_save_slot = saves_slot_name();
                if (!g_save_scanned) saves_scan();
                float x = 56, gap = 20, cw = (W_ - 112 - gap) / 2, y = 88, h = H_ - 48 - 24 - y;
                panel(dl, x, y, cw, h);
                float ly = y + 20;
                const char *s_title = !strcmp(cur_save_slot, "scarlet") ? TR("Saves · Scarlet", "Saves · Scarlet")
                                                                        : TR("Saves · Violet", "Saves · Violet");
                ly += text(dl, F_H1, 30, x + 26, ly, C_TEXT, s_title).y + 8;
                {   // Independent Violet | Scarlet selector for Saves (does not change Play selection)
                    float sw = (cw - 60) / 2, sh = 30;
                    struct { const char *slot, *label; } sopts[2] = {
                        {"violet", "Pokémon Violet"}, {"scarlet", "Pokémon Scarlet"},
                    };
                    panel(dl, x + 26, ly, cw - 52, sh + 6, IM_COL32(255, 255, 255, 10), IM_COL32(255, 255, 255, 34), 10);
                    for (int gi = 0; gi < 2; gi++) {
                        bool on = !strcmp(cur_save_slot, sopts[gi].slot);
                        float sbx = x + 29 + gi * (sw + 2);
                        ImGui::SetCursorScreenPos(P(sbx, ly + 3));
                        char bid[32];
                        snprintf(bid, sizeof bid, "##saves_game_%s", sopts[gi].slot);
                        if (ImGui::InvisibleButton(bid, ImVec2(sw * g_s, sh * g_s)) && !on) {
                            g_saves_slot = sopts[gi].slot;
                            g_save_scanned = false;
                            g_save_msg.clear();
                            cur_save_slot = saves_slot_name();
                            saves_scan();
                        }
                        bool hov = ImGui::IsItemHovered();
                        ImU32 bg = on ? (gi == 0 ? IM_COL32(138, 102, 224, 235) : IM_COL32(218, 86, 72, 235))
                                      : (hov ? IM_COL32(255, 255, 255, 24) : 0);
                        if (bg) dl->AddRectFilled(P(sbx, ly + 3), P(sbx + sw, ly + 3 + sh), bg, 8 * g_s);
                        ImVec2 ts = text_size(F_LABEL, 13, sopts[gi].label);
                        text(dl, F_LABEL, 13, sbx + (sw - ts.x) / 2, ly + 3 + (sh - ts.y) / 2,
                             on ? IM_COL32(255, 255, 255, 255) : C_SOFT, sopts[gi].label);
                    }
                    ly += sh + 14;
                }
                panel(dl, x + 26, ly, cw - 52, 92, IM_COL32(63, 208, 201, 26), IM_COL32(63, 208, 201, 90), 14);
                text(dl, F_SMALL, 12, x + 44, ly + 12, C_TEAL, TR("CURRENT SAVE", "SAVE ATUAL"));
                std::string cur = g_save_time ? std::string(TR("Saved ", "Salvo em ")) + fmt_time(g_save_time)
                                              : TR("No save yet", "Nenhum save ainda");
                text(dl, F_H2, 20, x + 44, ly + 30, C_TEXT, cur.c_str());
                text(dl, F_BODY, 13, x + 44, ly + 62, C_SOFT,
                     g_save_time ? (fmt_size(g_save_bytes) + " · " + save_slot0_for_slot(cur_save_slot)).c_str()
                                 : save_slot0_for_slot(cur_save_slot).c_str());
                ly += 106;
                float bx = x + 26;
                if (button("##import", TR("Import save...", "Importar save..."), bx, ly, 0, 44, BTN_PRIMARY, true, IC_UP_ARROW,
                           F_LABEL, 15, false))
                    SDL_ShowOpenFolderDialog(picked_save, NULL, win, NULL, false);
                bx += ImGui::GetItemRectSize().x / g_s + 10;
                static const SDL_DialogFileFilter zip_f[] = {{"Zip", "zip"}};
                std::string exp_name = std::string("PokeV-Recomp ") + cur_save_slot + " save.zip";
                if (button("##export", TR("Export (.zip)", "Exportar (.zip)"), bx, ly, 0, 44, BTN_SECONDARY, g_save_time != 0,
                           IC_DOWN_ARROW))
                    SDL_ShowSaveFileDialog(picked_export, NULL, win, zip_f, 1, exp_name.c_str());
                bx += ImGui::GetItemRectSize().x / g_s + 10;
                if (button("##opensave", TR("Open folder", "Abrir pasta"), bx, ly, 0, 44, BTN_SECONDARY, true, IC_FOLDER)) {
                    std::string sr = save_root_for_slot(cur_save_slot);
                    ensure_save_root(sr);
                    reveal_folder(sr);
                }
                ly += 58;
                const char *from = TR("Where from: a JKSV backup (modded Switch: JKSV/Pokémon Violet/...), a save from "
                                      "an emulator or from another copy of PokeV-Recomp. Choose the folder holding the file "
                                      "\"main\", or drop it (or a .zip) on this window. Your current save becomes a backup "
                                      "first, so nothing is lost. The save must be from the same game version or older.",
                                      "De onde: um backup do JKSV (Switch desbloqueado: JKSV/Pokémon Violet/...), um "
                                      "save de emulador ou de outra cópia do PokeV-Recomp. Escolha a pasta com o arquivo "
                                      "\"main\", ou arraste ela (ou um .zip) para esta janela. O save atual vira um backup "
                                      "antes, então nada se perde. O save precisa ser da mesma versão do jogo ou mais antiga.");
                float fh = text_size(F_BODY, 14, from, cw - 92).y;
                panel(dl, x + 26, ly, cw - 52, fh + 32, IM_COL32(255, 255, 255, 10), IM_COL32(255, 255, 255, 40), 14);
                text(dl, F_BODY, 14, x + 46, ly + 16, C_SOFT, from, cw - 92);
                ly += fh + 48;
                if (!g_save_msg.empty())
                    text(dl, F_BODY, 14, x + 26, ly, g_save_failed ? C_RED : C_GREEN, g_save_msg.c_str(), cw - 52);

                float rx = x + cw + gap;
                panel(dl, rx, y, cw, h);
                ImVec2 bt = text(dl, F_H2, 24, rx + 26, y + 22, C_TEXT, TR("Backups", "Backups"));
                text(dl, F_BODY, 13, rx + 36 + bt.x, y + 22 + bt.y - text_size(F_BODY, 13, "A").y - 4, C_MUTED,
                     TR("made on their own before an import or a restore", "feitos sozinhos antes de importar ou restaurar"));
                ImGui::SetCursorScreenPos(P(rx + 20, y + 30 + bt.y));
                ImGui::BeginChild("##backups", S(cw - 40, h - 46 - bt.y - 34), 0, ImGuiWindowFlags_NavFlattened);
                ImDrawList *cl = ImGui::GetWindowDrawList();
                static std::string confirm_dir;
                if (g_backups.empty()) {
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    cl->AddText(F_BODY, 14 * g_fb * g_s, ImVec2(o.x + 6 * g_s, o.y + 8 * g_s), C_MUTED,
                                TR("No backups yet.", "Nenhum backup ainda."));
                }
                for (size_t i = 0; i < g_backups.size(); i++) {
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    ImVec2 save_o = g_o;
                    g_o = o;
                    float rw = cw - 56, rh = 58;
                    cl->AddRectFilled(P(0, 0), P(rw, rh), IM_COL32(255, 255, 255, 13), 12 * g_s);
                    icon(cl, IC_RESTORE, 26, 29, 20, C_MUTED);
                    text(cl, F_LABEL, 15, 50, 9, C_TEXT, fmt_time(g_backups[i].when).c_str());
                    text(cl, F_BODY, 12, 50, 32, C_MUTED, g_backups[i].dir.c_str());
                    ImGui::PushID((int)i);
                    if (button("##restore", TR("Restore", "Restaurar"), rw - 128, 11, 116, 36, BTN_SECONDARY))
                        confirm_dir = g_backups[i].dir, ImGui::OpenPopup("##restore_q");
                    if (begin_question("##restore_q", s)) {
                        ImGui::PushTextWrapPos(0);
                        ImGui::TextUnformatted(TR("Restore this backup?", "Restaurar este backup?"));
                        ImGui::TextDisabled("%s", TR("The save you have now becomes a backup too.",
                                                     "O save que você tem agora também vira um backup."));
                        ImGui::PopTextWrapPos();
                        ImGui::Dummy(ImVec2(0, 10 * s));
                        if (ImGui::Button(TR("Restore", "Restaurar"), ImVec2(220 * s, 44 * s))) {
                            save_restore(confirm_dir);
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine();
                        ImGui::SetItemDefaultFocus();
                        if (ImGui::Button(TR("Cancel", "Cancelar"), ImVec2(220 * s, 44 * s)) ||
                            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                            ImGui::CloseCurrentPopup();
                        ImGui::EndPopup();
                    }
                    ImGui::PopID();
                    g_o = save_o;
                    ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + (rh + 8) * g_s));
                    ImGui::Dummy(ImVec2(1, 0));
                }
                ImGui::EndChild();
                bar = {C_TEAL, TR("Saves live in the save folder next to PokeV-Recomp", "Os saves ficam na pasta save, ao lado do PokeV-Recomp")};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ================= Cheats: safe save-backed cheats (PKHeX.Core via zaimport --cheat)
            if (g_tab == TAB_CHEATS) {
                float x = 36, y = 84, w = W_ - 72, h = H_ - 134;
                panel(dl, x, y, w, h);
                const char *cur_cheat_slot = cheats_slot_name();
                float ly = y + 22;
                text(dl, F_H1, 30, x + 26, ly, C_TEXT, TR("Cheats", "Cheats"));

                // Independent Violet | Scarlet selector (never changes Play selection)
                {
                    float sw = 180, sh = 30, sx = x + w - 26 - (sw * 2 + 8);
                    struct { const char *slot, *label; } copts[2] = {
                        {"violet", "Pokémon Violet"}, {"scarlet", "Pokémon Scarlet"},
                    };
                    panel(dl, sx - 3, ly, sw * 2 + 8, sh + 6, IM_COL32(255, 255, 255, 10), IM_COL32(255, 255, 255, 34), 10);
                    for (int gi = 0; gi < 2; gi++) {
                        bool on = !strcmp(cur_cheat_slot, copts[gi].slot);
                        float sbx = sx + gi * (sw + 2);
                        ImGui::SetCursorScreenPos(P(sbx, ly + 3));
                        char bid[32];
                        snprintf(bid, sizeof bid, "##cheats_game_%s", copts[gi].slot);
                        if (ImGui::InvisibleButton(bid, ImVec2(sw * g_s, sh * g_s)) && !on) {
                            g_cheats_slot = copts[gi].slot;
                            g_cheat_msg.clear();
                            cur_cheat_slot = cheats_slot_name();
                            for (auto &c : g_cheats) c.applied = false;
                        }
                        bool hov = ImGui::IsItemHovered();
                        ImU32 bg = on ? (gi == 0 ? IM_COL32(138, 102, 224, 235) : IM_COL32(218, 86, 72, 235))
                                      : (hov ? IM_COL32(255, 255, 255, 24) : 0);
                        if (bg) dl->AddRectFilled(P(sbx, ly + 3), P(sbx + sw, ly + 3 + sh), bg, 8 * g_s);
                        ImVec2 ts = text_size(F_LABEL, 13, copts[gi].label);
                        text(dl, F_LABEL, 13, sbx + (sw - ts.x) / 2, ly + 3 + (sh - ts.y) / 2,
                             on ? IM_COL32(255, 255, 255, 255) : C_SOFT, copts[gi].label);
                    }
                }
                ly += 44;

                std::string s0 = save_slot0_for_slot(cur_cheat_slot), main_path = s0 + "/main";
                bool has_save = file_exists(main_path);
                time_t st = 0;
                unsigned long long sb = 0;
                if (has_save) tree_stat(s0.c_str(), st, sb);
                panel(dl, x + 26, ly, w - 52, 52,
                      has_save ? IM_COL32(63, 208, 201, 20) : IM_COL32(242, 181, 68, 20),
                      has_save ? IM_COL32(63, 208, 201, 70) : IM_COL32(242, 181, 68, 70), 12);
                text(dl, F_LABEL, 14, x + 42, ly + 8, has_save ? C_TEAL : C_GOLD_HI,
                     has_save ? TR("Target save ready (automatic backup created before every edit)",
                                   "Save alvo pronto (backup automático criado antes de cada edição)")
                              : TR("No save file found for this game yet", "Nenhum save encontrado para este jogo ainda"));
                text(dl, F_BODY, 12, x + 42, ly + 28, C_SOFT,
                     has_save ? (main_path + " · " + fmt_size(sb) + " · " + fmt_time(st)).c_str() : main_path.c_str());
                ly += 64;

                // Category filter pills + search box + Apply All in Category
                const char *cat_names[N_CHEAT_CATS] = {TR("All", "Todos"), TR("Items", "Itens"), TR("Training", "Treino"), "TMs",
                                                       TR("Shiny Cheats", "Cheats de Shiny")};
                float cx = x + 26;
                for (int ci = 0; ci < N_CHEAT_CATS; ci++) {
                    float cw_btn = text_size(F_LABEL, 13, cat_names[ci]).x + 26;
                    bool on = g_cheat_cat == ci;
                    ImGui::SetCursorScreenPos(P(cx, ly));
                    ImGui::PushID(500 + ci);
                    if (ImGui::InvisibleButton("##cheat_cat", ImVec2(cw_btn * g_s, 32 * g_s))) g_cheat_cat = ci;
                    bool hov = ImGui::IsItemHovered();
                    ImGui::PopID();
                    dl->AddRectFilled(P(cx, ly), P(cx + cw_btn, ly + 32),
                                      on ? IM_COL32(63, 208, 201, 48) : (hov ? IM_COL32(255, 255, 255, 22) : IM_COL32(255, 255, 255, 10)),
                                      8 * g_s);
                    if (on) dl->AddRect(P(cx, ly), P(cx + cw_btn, ly + 32), C_TEAL, 8 * g_s, 0, 1.2f * g_s);
                    ImVec2 ts = text_size(F_LABEL, 13, cat_names[ci]);
                    text(dl, F_LABEL, 13, cx + (cw_btn - ts.x) / 2, ly + (32 - ts.y) / 2, on ? C_TEAL : C_SOFT, cat_names[ci]);
                    cx += cw_btn + 8;
                }

                float apply_all_w = 220;
                float search_w = (x + w - 26 - apply_all_w - 12) - (cx + 8);
                if (search_w < 160) search_w = 160;
                ImGui::SetCursorScreenPos(P(cx + 8, ly));
                ImGui::PushItemWidth(search_w * g_s);
                ImGui::InputTextWithHint("##cheat_search", TR("Search cheats...", "Buscar cheats..."),
                                         g_cheat_search, sizeof g_cheat_search);
                ImGui::PopItemWidth();

                std::vector<int> visible;
                std::string needle = lower(g_cheat_search);
                int n_cheats = (int)(sizeof g_cheats / sizeof *g_cheats);
                for (int i = 0; i < n_cheats; i++) {
                    if (g_cheat_cat != CHEAT_CAT_ALL && g_cheats[i].category != g_cheat_cat) continue;
                    if (!needle.empty()) {
                        std::string hay = lower(g_cheats[i].name_en) + " " + lower(g_cheats[i].name_pt) + " " +
                                          lower(g_cheats[i].desc_en) + " " + lower(g_cheats[i].desc_pt);
                        if (hay.find(needle) == std::string::npos) continue;
                    }
                    visible.push_back(i);
                }

                if (button("##apply_cat", TR("Apply all in category", "Aplicar tudo na categoria"),
                           x + w - 26 - apply_all_w, ly - 2, apply_all_w, 36, BTN_PRIMARY, has_save && !visible.empty(),
                           IC_CHECK, F_LABEL, 13, false)) {
                    std::vector<int> batch;  // (toggles only switch one at a time, from their own row)
                    for (int i : visible)
                        if (!g_cheats[i].toggle && !g_cheats[i].runtime) batch.push_back(i);
                    cheats_apply(cur_cheat_slot, batch);
                }
                ly += 46;

                float msg_h = g_cheat_msg.empty() ? 0 : 30;
                float list_h = (y + h - 18 - msg_h) - ly;
                if (list_h < 120) list_h = 120;
                ImGui::SetCursorScreenPos(P(x + 20, ly));
                ImGui::BeginChild("##cheats_list", S(w - 40, list_h), 0, ImGuiWindowFlags_NavFlattened);
                ImDrawList *cl = ImGui::GetWindowDrawList();
                if (visible.empty()) {
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    cl->AddText(F_BODY, 14 * g_fb * g_s, ImVec2(o.x + 8 * g_s, o.y + 10 * g_s), C_MUTED,
                                TR("No cheats match your filter.", "Nenhum cheat corresponde ao filtro."));
                }
                for (int idx : visible) {
                    CheatEntry &c = g_cheats[idx];
                    ImVec2 o = ImGui::GetCursorScreenPos();
                    ImVec2 save_o = g_o;
                    g_o = o;
                    float rw = w - 56, rh = 68;
                    cl->AddRectFilled(P(0, 0), P(rw, rh), IM_COL32(255, 255, 255, 13), 12 * g_s);
                    const char *cname = g_pt ? c.name_pt : c.name_en;
                    const char *cdesc = g_pt ? c.desc_pt : c.desc_en;
                    const char *ccat = cat_names[c.category >= 1 && c.category < N_CHEAT_CATS ? c.category : 0];

                    ImVec2 nt = text(cl, F_LABEL, 16, 18, 12, C_TEXT, cname);
                    text(cl, F_SMALL, 12, 28 + nt.x, 14, C_TEAL, ccat);
                    if (c.applied) {
                        const char *ok_lbl = TR("Applied", "Aplicado");
                        float bx_ok = 40 + nt.x + text_size(F_SMALL, 12, ccat).x;
                        float bw_ok = text_size(F_SMALL, 12, ok_lbl).x + 16;
                        cl->AddRectFilled(P(bx_ok, 11), P(bx_ok + bw_ok, 31), IM_COL32(78, 203, 138, 42), 6 * g_s);
                        text(cl, F_SMALL, 12, bx_ok + 8, 14, C_GREEN, ok_lbl);
                    }
                    text(cl, F_BODY, 13, 18, 38, C_SOFT, cdesc);

                    ImGui::PushID(idx);
                    float rx = rw - 126;
                    if (c.runtime) {
                        // A setting (larecomp.ini), not a save edit: no save needed; read by the game at each (wild /
                        // raid) generation, so it applies from the next encounter.
                        bool *flag = cheat_runtime_flag(c);
                        bool on = *flag;
                        float sww = 52, swh = 26, swx = rx + 112 - sww, swy = 21;  // (right-aligned where the Turn on/off button was)
                        ImGui::SetCursorScreenPos(P(swx, swy));
                        bool sw_pressed = ui_invisible_button("##runtime_switch", S(sww, swh), ImGuiButtonFlags_EnableNav);
                        bool sw_hot = item_hot();
                        if (sw_hot && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        cl->AddRectFilled(P(swx, swy), P(swx + sww, swy + swh),
                                          on ? IM_COL32(78, 203, 138, sw_hot ? 255 : 220) : IM_COL32(255, 255, 255, sw_hot ? 60 : 36),
                                          swh / 2 * g_s);
                        cl->AddCircleFilled(P(on ? swx + sww - swh / 2 : swx + swh / 2, swy + swh / 2), (swh / 2 - 3) * g_s,
                                            IM_COL32(255, 255, 255, 255));
                        const char *st_lbl = on ? "ON" : "OFF";
                        ImVec2 sts = text_size(F_SMALL, 12, st_lbl);
                        text(cl, F_SMALL, 12, swx - 10 - sts.x, 27, on ? C_GREEN : C_SOFT, st_lbl);
                        // (the switch is the only control: the Turn on / Turn off button beside it did the same thing)
                        if (sw_pressed) {
                            *flag = !on;
                            settings_save();
                            fprintf(stderr, "[launcher] %s: %s\n", c.id, on ? "off" : "on");
                            if (!on && flag == &g_settings.sv_tera_raid_shiny) raid_tables_kick();
                        }
                    } else if (c.toggle) {
                        // State from the save (g_shiny_state); a failed edit leaves it as the save says.
                        cheat_refresh_shiny(cur_cheat_slot, false);
                        const CheatToggleState &ts = g_shiny_state;
                        const char *st_lbl;
                        ImU32 st_col;
                        if (!ts.valid) st_lbl = TR("State unknown", "Estado desconhecido"), st_col = C_GOLD_HI;
                        else if (ts.owned && !ts.can_remove)
                            st_lbl = ts.dex_complete ? TR("ON · locked: Paldea Pokédex complete", "ON · bloqueado: Pokédex de Paldea completa")
                                                     : TR("ON · locked: Pokédex couldn't be verified", "ON · bloqueado: Pokédex não verificada"),
                            st_col = C_TEAL;
                        else if (ts.owned) st_lbl = "ON", st_col = C_GREEN;
                        else st_lbl = "OFF", st_col = C_SOFT;
                        bool turn_off = ts.valid && ts.owned;
                        bool enabled = has_save && c.supported && ts.valid && (!ts.owned || ts.can_remove);
                        // The switch itself is clickable (it was only drawn until 2026-12-01: clicking what looks like
                        // the toggle did nothing, only the button beside it acted), with the button's rules and action;
                        // since 2026-12-10 it is the only control (the redundant Turn on / Turn off button is gone).
                        float sww = 52, swh = 26, swx = rx + 112 - sww, swy = 21;  // (right-aligned where the Turn on/off button was)
                        ImGui::SetCursorScreenPos(P(swx, swy));
                        ImGui::BeginDisabled(!enabled);
                        bool sw_pressed = ui_invisible_button("##toggle_switch", S(sww, swh), ImGuiButtonFlags_EnableNav);
                        bool sw_hot = enabled && item_hot();
                        ImGui::EndDisabled();
                        if (sw_hot && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        bool on = ts.valid && ts.owned;
                        ImU32 track = !ts.valid ? IM_COL32(255, 255, 255, 18)
                                      : on ? (enabled ? IM_COL32(78, 203, 138, sw_hot ? 255 : 220) : IM_COL32(63, 208, 201, 120))
                                           : IM_COL32(255, 255, 255, sw_hot ? 60 : 36);
                        cl->AddRectFilled(P(swx, swy), P(swx + sww, swy + swh), track, swh / 2 * g_s);
                        float kx = on ? swx + sww - swh / 2 : swx + swh / 2;
                        cl->AddCircleFilled(P(kx, swy + swh / 2), (swh / 2 - 3) * g_s,
                                            enabled ? IM_COL32(255, 255, 255, 255) : IM_COL32(255, 255, 255, 120));
                        ImVec2 sts = text_size(F_SMALL, 12, st_lbl);
                        text(cl, F_SMALL, 12, swx - 10 - sts.x, 27, st_col, st_lbl);
                        // (the switch is the only control: the Turn on / Turn off button beside it did the same thing)
                        if (sw_pressed && enabled) {
                            fprintf(stderr, "[launcher] shiny charm toggle (%s): %s\n", cur_cheat_slot, turn_off ? "off" : "on");
                            if (turn_off) cheats_apply(cur_cheat_slot, {}, c.id);
                            else cheats_apply(cur_cheat_slot, {idx});
                            c.applied = false;
                            cheat_refresh_shiny(cur_cheat_slot, true);
                        }
                        if (!ts.valid && !ts.err.empty()) text(cl, F_SMALL, 11, 18, 56, C_GOLD_HI, ts.err.c_str(), rw - 160);
                    } else if (button("##apply_one", TR("Apply", "Aplicar"), rx, 16, 112, 36, BTN_SECONDARY,
                               has_save && c.supported, IC_CHECK, F_LABEL, 13, false)) {
                        cheats_apply(cur_cheat_slot, {idx});
                    }
                    if (c.has_qty) {
                        static int edit_idx = -1;
                        static char edit_buf[16] = "";
                        static bool edit_focus = false;
                        float qx = rx - 156;
                        if (button("##minus", "-", qx, 16, 32, 36, BTN_SECONDARY, c.qty > 1, IC_NONE, F_LABEL, 15, false)) {
                            c.qty = c.qty > 10 ? c.qty - 10 : 1;
                            if (edit_idx == idx) edit_idx = -1;
                        }
                        if (edit_idx == idx) {
                            cl->AddRectFilled(P(qx + 38, 16), P(qx + 106, 52), IM_COL32(0, 0, 0, 90), 8 * g_s);
                            cl->AddRect(P(qx + 38, 16), P(qx + 106, 52), C_TEAL, 8 * g_s, 0, 1.4f * g_s);
                            ImGui::SetCursorScreenPos(P(qx + 42, 20));
                            ImGui::PushItemWidth(60 * g_s);
                            if (edit_focus) {
                                ImGui::SetKeyboardFocusHere();
                                edit_focus = false;
                            }
                            bool enter = ImGui::InputText("##qty_in", edit_buf, sizeof edit_buf,
                                                          ImGuiInputTextFlags_CharsDecimal |
                                                          ImGuiInputTextFlags_EnterReturnsTrue |
                                                          ImGuiInputTextFlags_AutoSelectAll);
                            ImGui::PopItemWidth();
                            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                                edit_idx = -1;
                            } else if (enter || ImGui::IsItemDeactivatedAfterEdit() ||
                                       (!ImGui::IsItemActive() && ImGui::IsMouseClicked(0))) {
                                c.qty = cheat_parse_clamp_qty(edit_buf, c.qty, c.max_qty);
                                edit_idx = -1;
                            }
                        } else {
                            ImGui::SetCursorScreenPos(P(qx + 38, 16));
                            bool clicked = ui_invisible_button("##qty_edit", S(68, 36), ImGuiButtonFlags_EnableNav);
                            bool qhov = item_hot();
                            cl->AddRectFilled(P(qx + 38, 16), P(qx + 106, 52),
                                              qhov ? IM_COL32(255, 255, 255, 24) : IM_COL32(0, 0, 0, 60), 8 * g_s);
                            if (qhov) cl->AddRect(P(qx + 38, 16), P(qx + 106, 52), IM_COL32(255, 255, 255, 65), 8 * g_s, 0, 1.0f * g_s);
                            char qbuf[24];
                            snprintf(qbuf, sizeof qbuf, "x%d", c.qty);
                            ImVec2 qts = text_size(F_LABEL, 14, qbuf);
                            text(cl, F_LABEL, 14, qx + 38 + (68 - qts.x) / 2, 16 + (36 - qts.y) / 2, C_TEXT, qbuf);
                            if (clicked) {
                                edit_idx = idx;
                                snprintf(edit_buf, sizeof edit_buf, "%d", c.qty);
                                edit_focus = true;
                            }
                        }
                        if (button("##plus", "+", qx + 112, 16, 32, 36, BTN_SECONDARY, c.qty < c.max_qty, IC_NONE, F_LABEL, 15, false)) {
                            c.qty = c.qty + 10 <= c.max_qty ? c.qty + 10 : c.max_qty;
                            if (edit_idx == idx) edit_idx = -1;
                        }
                    }
                    ImGui::PopID();
                    g_o = save_o;
                    ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + (rh + 8) * g_s));
                    ImGui::Dummy(ImVec2(1, 0));
                }
                ImGui::EndChild();

                if (!g_cheat_msg.empty())
                    text(dl, F_BODY, 14, x + 26, y + h - 34, g_cheat_failed ? C_RED : C_GREEN, g_cheat_msg.c_str(), w - 52);

                bar = {C_TEAL, TR("Cheats edit your saved game safely via PKHeX.Core with automatic backups",
                                  "Os cheats editam o save com segurança via PKHeX.Core e backup automático")};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ================= Settings: global graphics, audio, controls & performance (shared across Violet & Scarlet)
            if (g_tab == TAB_SETTINGS) {
                float sc = ds.y / 1080.0f;
                ImGui::SetCursorScreenPos(P(40, 80));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.03f, 0.07f, 0.12f, 0.94f));
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 18 * g_s);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * sc, 22 * sc));
                ImGui::BeginChild("##settings", S(W_ - 80, H_ - 80 - 64), ImGuiChildFlags_AlwaysUseWindowPadding,
                                  ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor();
                ImGui::PushFont(g_font_small);
                menu_tabs_draw(sc, g_font_small, g_font_menu, false, NULL);
                ImGui::PopFont();
                ImGui::EndChild();
                bar = {C_TEAL, TR("Global settings apply to both Violet and Scarlet · in game: F1",
                                  "Configurações globais valem para Violet e Scarlet · no jogo: F1")};
                if (back_key && !controls_ui_took_back() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
                    bind_capture_cancel();
                    settings_save();
                    g_tab = TAB_PLAY, g_focus_play = true;
                }
            }

            // ================= Nextendo Online (BETA) (OAuth remains in the system browser; secrets never enter UI/logs)
            if (g_tab == TAB_ONLINE) {
                static bool browser_open_failed = false;
                float x = 72, w = fminf(760, W_ - 144), y = 100;
                panel(dl, x, y, w, H_ - y - 36);
                y += 28;
                y += text(dl, F_SMALL, 13, x + 28, y, C_TEAL, TR("NEXTENDO NETWORK", "NEXTENDO NETWORK")).y + 8;
                ImVec2 ts = text(dl, F_H1, 36, x + 28, y, C_TEXT, TR("Online", "Online"));
                float bw = text_size(F_LABEL, 13, "BETA").x + 24;
                dl->AddRectFilled(P(x + 28 + ts.x + 14, y + ts.y / 2 - 13),
                                  P(x + 28 + ts.x + 14 + bw, y + ts.y / 2 + 13),
                                  IM_COL32(242, 181, 68, 44), 13 * g_s);
                text(dl, F_LABEL, 13, x + 28 + ts.x + 26, y + ts.y / 2 - text_size(F_LABEL, 13, "BETA").y / 2,
                     C_GOLD_HI, "BETA");
                y += ts.y + 8;
                y += text(dl, F_BODY, 14, x + 28, y, C_GOLD_HI,
                          TR("Online features are experimental and may be unstable.",
                             "Os recursos online são experimentais e podem ser instáveis."), w - 56).y + 16;

                // Explicit opt-in toggle for Nextendo Online (BETA): OFF by default (net_enabled = 0).
                // Disabling signs out immediately, clears the in-memory session/runtime token, and saves net_enabled = 0.
                {
                    float row_h = 58;
                    dl->AddRectFilled(P(x + 28, y), P(x + w - 28, y + row_h), IM_COL32(255, 255, 255, 14), 10 * g_s);
                    text(dl, F_LABEL, 15, x + 44, y + 10, C_TEXT,
                         TR("Enable Nextendo Online (BETA)", "Ativar Nextendo Online (BETA)"));
                    text(dl, F_SMALL, 12, x + 44, y + 32, C_MUTED,
                         TR("Offline by default. Disabling signs out and blocks online session handoff.",
                            "Offline por padrão. Desativar encerra a sessão e impede envio ao jogo."));
                    bool was_on = net_is_enabled();
                    bool ui_on = was_on;
                    if (toggle("##nextendo_online_toggle", &ui_on, x + w - 28 - 16 - 54,
                               y + (row_h - 30) / 2)) {
                        net_set_enabled(ui_on);
                        if (was_on && !ui_on) {
                            browser_open_failed = false;
                            nextendo_auth_signout();
                        }
                        settings_save();
                    }
                    y += row_h + 18;
                }

                NextendoAuthSnapshot auth{};
                nextendo_auth_get_status(&auth);
                const char *state = g_settings.net_enabled
                                        ? TR("Not connected", "Não conectado")
                                        : TR("Offline mode (Nextendo Online disabled)",
                                             "Modo offline (Nextendo Online desativado)");
                ImU32 state_colour = C_MUTED;
                if (g_settings.net_enabled) {
                    switch (auth.status) {
                    case NEXTENDO_AUTH_WAITING_CALLBACK:
                        state = TR("Waiting for browser authorization…", "Aguardando autorização no navegador…");
                        state_colour = C_GOLD_HI;
                        break;
                    case NEXTENDO_AUTH_EXCHANGING:
                        state = TR("Exchanging the authorization code…", "Trocando o código de autorização…");
                        state_colour = C_GOLD_HI;
                        break;
                    case NEXTENDO_AUTH_FETCHING_PROFILE:
                        state = TR("Loading your Nextendo session…", "Carregando sua sessão Nextendo…");
                        state_colour = C_GOLD_HI;
                        break;
                    case NEXTENDO_AUTH_READY:
                        state = TR("Account linked for this run", "Conta conectada nesta execução");
                        state_colour = C_GREEN;
                        break;
                    case NEXTENDO_AUTH_CANCELLED:
                        state = TR("Sign-in cancelled", "Login cancelado");
                        break;
                    case NEXTENDO_AUTH_FAILED:
                        state = TR("Sign-in failed", "Falha no login");
                        state_colour = C_RED;
                        break;
                    default: break;
                    }
                }
                text(dl, F_H2, 20, x + 28, y, state_colour, state);
                y += 36;

                if (!g_settings.net_enabled) {
                    y += text(dl, F_BODY, 14, x + 28, y, C_SOFT,
                              TR("Turn on the toggle above to sign in with Nextendo and opt in to experimental online features. "
                                 "While off, no Nextendo connection or session handoff occurs.",
                                 "Ative a opção acima para entrar com o Nextendo e habilitar recursos online experimentais. "
                                 "Enquanto desativado, nenhuma conexão Nextendo ou publicação de sessão ocorre."),
                              w - 56).y + 18;
                } else if (auth.status == NEXTENDO_AUTH_READY) {
                    NextendoAuthSession session{};
                    if (nextendo_auth_copy_session(&session)) {
                        char profile[384];
                        snprintf(profile, sizeof profile, "%s · PID %llu",
                                 session.username, (unsigned long long)session.pid);
                        text(dl, F_BODY, 15, x + 28, y, C_SOFT, profile);
                        y += 28;
                        y += text(dl, F_BODY, 14, x + 28, y, C_MUTED,
                                  session.config_valid
                                      ? TR("Nextendo network configuration received (BETA). Union Circle P2P over LAN has been validated; WAN/TURN and other online modes are still in development.",
                                           "Configuração de rede Nextendo recebida (BETA). Union Circle P2P em LAN foi validado; WAN/TURN e outros modos online seguem em desenvolvimento.")
                                      : TR("Nextendo did not provide a usable game network configuration.",
                                           "O Nextendo não forneceu uma configuração de rede utilizável para o jogo."), w - 56).y + 14;
                        nextendo_auth_secure_clear(&session, sizeof session);
                    }
                } else {
                    text(dl, F_BODY, 14, x + 28, y, C_SOFT,
                         TR("Sign-in opens Nextendo in your browser. PokeV receives only the approved account session; "
                            "your password stays with Nextendo.",
                            "O login abre o Nextendo no navegador. O PokeV recebe somente a sessão autorizada; "
                            "sua senha fica com o Nextendo."), w - 56);
                    y += 48;
                }

                if (g_settings.net_enabled && auth.error[0]) {
                    y += text(dl, F_BODY, 14, x + 28, y, C_RED, auth.error, w - 56).y + 8;
                }
                if (g_settings.net_enabled && browser_open_failed) {
                    y += text(dl, F_BODY, 14, x + 28, y, C_RED,
                              TR("Could not open the system browser. Check your desktop URL handler and try again.",
                                 "Não foi possível abrir o navegador do sistema. Verifique o handler de links e tente novamente."),
                              w - 56).y + 8;
                }

                bool busy_auth = auth.status == NEXTENDO_AUTH_WAITING_CALLBACK ||
                                 auth.status == NEXTENDO_AUTH_EXCHANGING ||
                                 auth.status == NEXTENDO_AUTH_FETCHING_PROFILE;
                float bx = x + 28;
                if (!g_settings.net_enabled || auth.status != NEXTENDO_AUTH_READY) {
                    if (button("##nextendo_signin", TR("Sign in with Nextendo", "Entrar com Nextendo"), bx, y,
                               250, 44, BTN_PRIMARY, g_settings.net_enabled && !busy_auth, IC_GLOBE)) {
                        browser_open_failed = false;
                        char url[NEXTENDO_AUTH_URL_CAP] = {0};
                        if (nextendo_auth_begin(url, sizeof url)) {
                            if (!SDL_OpenURL(url)) {
                                browser_open_failed = true;
                                nextendo_auth_cancel();
                            }
                        } else nextendo_auth_get_status(&auth);
                    }
                    if (g_settings.net_enabled && busy_auth) {
                        bx += 264;
                        if (button("##nextendo_cancel", TR("Cancel", "Cancelar"), bx, y, 132, 44,
                                   BTN_SECONDARY, true)) nextendo_auth_cancel();
                    }
                } else if (button("##nextendo_signout", TR("Sign out", "Sair da conta"), bx, y,
                                  170, 44, BTN_SECONDARY, true)) {
                    nextendo_auth_signout();
                    net_set_enabled(false);
                    settings_save();
                }
                bar = {C_TEAL, TR("Nextendo Online (BETA) is opt-in; offline mode remains the default (net_enabled=0)",
                                  "Nextendo Online (BETA) é opcional; o modo offline continua sendo o padrão (net_enabled=0)")};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ================= Files: independent per-game file & DLC inspection/cleanup + shared fonts
            if (g_tab == TAB_FILES) {
                const char *cur_f_slot = files_slot_name();
                std::string f_dir = resolve_slot_dir(cur_f_slot);
                static std::string f_msg;
                static bool f_msg_err;
                float x = 56, gap = 20, cw = (W_ - 112 - gap) / 2, y = 88, h = H_ - 48 - 24 - y;
                panel(dl, x, y, cw, h);
                float ly = y + 20;
                const char *f_title = !strcmp(cur_f_slot, "scarlet") ? TR("Files · Scarlet", "Arquivos · Scarlet")
                                                                     : TR("Files · Violet", "Arquivos · Violet");
                ly += text(dl, F_H1, 30, x + 26, ly, C_TEXT, f_title).y + 8;
                {
                    float sw = (cw - 60) / 2, sh = 30;
                    struct { const char *slot, *label; } fopts[2] = {
                        {"violet", "Pokémon Violet"}, {"scarlet", "Pokémon Scarlet"},
                    };
                    panel(dl, x + 26, ly, cw - 52, sh + 6, IM_COL32(255, 255, 255, 10), IM_COL32(255, 255, 255, 34), 10);
                    for (int gi = 0; gi < 2; gi++) {
                        bool on = !strcmp(cur_f_slot, fopts[gi].slot);
                        float fbx = x + 29 + gi * (sw + 2);
                        ImGui::SetCursorScreenPos(P(fbx, ly + 3));
                        char bid[32];
                        snprintf(bid, sizeof bid, "##files_game_%s", fopts[gi].slot);
                        if (ImGui::InvisibleButton(bid, ImVec2(sw * g_s, sh * g_s)) && !on) {
                            g_files_slot = fopts[gi].slot;
                            cur_f_slot = files_slot_name();
                            f_dir = resolve_slot_dir(cur_f_slot);
                            f_msg.clear();
                        }
                        bool hov = ImGui::IsItemHovered();
                        ImU32 bg = on ? (gi == 0 ? IM_COL32(138, 102, 224, 235) : IM_COL32(218, 86, 72, 235))
                                      : (hov ? IM_COL32(255, 255, 255, 24) : 0);
                        if (bg) dl->AddRectFilled(P(fbx, ly + 3), P(fbx + sw, ly + 3 + sh), bg, 8 * g_s);
                        ImVec2 ts = text_size(F_LABEL, 13, fopts[gi].label);
                        text(dl, F_LABEL, 13, fbx + (sw - ts.x) / 2, ly + 3 + (sh - ts.y) / 2,
                             on ? IM_COL32(255, 255, 255, 255) : C_SOFT, fopts[gi].label);
                    }
                    ly += sh + 14;
                }
                std::string f_status = check_game_files(f_dir);
                const GameIdentity *fgid = game_identity_for_dir(f_dir.c_str());
                double f_gb = is_dir(f_dir.c_str()) ? rt_game_files_size(f_dir.c_str()) / 1e9 : 0.0;
                panel(dl, x + 26, ly, cw - 52, 118, IM_COL32(63, 208, 201, 20), IM_COL32(63, 208, 201, 75), 14);
                text(dl, F_SMALL, 12, x + 44, ly + 12, C_TEAL, TR("GAME INSTALLATION", "INSTALAÇÃO DO JOGO"));
                text(dl, F_H2, 19, x + 44, ly + 30, C_TEXT,
                     fgid ? (std::string(fgid->game) + " " + fgid->version).c_str()
                          : TR("Not set up yet", "Ainda não configurado"));
                char fmeta[256];
                snprintf(fmeta, sizeof fmeta, "%s · %.2f GB · %s", f_dir.c_str(), f_gb,
                         f_status.empty() ? TR("Ready", "Pronto") : f_status.c_str());
                text(dl, F_BODY, 13, x + 44, ly + 60, C_SOFT, fmeta);
                int dlc_cnt = 0;
                if (DIR *ad = opendir((f_dir + "/aoc").c_str())) {
                    while (struct dirent *ae = readdir(ad)) {
                        size_t al = strlen(ae->d_name);
                        if (al > 4 && !strcmp(ae->d_name + al - 4, ".bin")) dlc_cnt++;
                    }
                    closedir(ad);
                }
                char dmeta[128];
                snprintf(dmeta, sizeof dmeta, TR("DLC packages: %d · Shared cache: cache/objects",
                                                 "Pacotes DLC: %d · Cache compartilhado: cache/objects"), dlc_cnt);
                text(dl, F_BODY, 13, x + 44, ly + 84, C_MUTED, dmeta);
                ly += 132;
                float bx = x + 26;
                if (button("##openfiles", TR("Open folder", "Abrir pasta"), bx, ly, 0, 44, BTN_SECONDARY,
                           is_dir(f_dir.c_str()), IC_FOLDER))
                    reveal_folder(f_dir);
                bx += ImGui::GetItemRectSize().x / g_s + 10;
                if (button("##clearcache", TR("Clear build cache", "Limpar cache"), bx, ly, 0, 44, BTN_SECONDARY,
                           is_dir((f_dir + "/.gamebuild").c_str()) && !busy, 0)) {
                    char cwhy[256] = "";
                    f_msg_err = !build_cache_clear(f_dir.c_str(), cwhy, sizeof cwhy);
                    f_msg = f_msg_err ? cwhy : TR("Build cache cleared.", "Cache de build limpo.");
                }
                bx += ImGui::GetItemRectSize().x / g_s + 10;
                static bool shot_del = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":askdelete");
                if (button("##delfiles", TR("Delete files", "Apagar arquivos"), bx, ly, 0, 44, BTN_SECONDARY,
                           is_dir(f_dir.c_str()) && !busy, IC_TRASH) || shot_del) {
                    shot_del = false;
                    ImGui::OpenPopup("##delfiles_tab");
                }
                if (begin_question("##delfiles_tab", s)) {
                    ImGui::PushTextWrapPos(0);
                    ImGui::Text(TR("Delete %s game files (%.2f GB)?", "Apagar arquivos de %s (%.2f GB)?"),
                                !strcmp(cur_f_slot, "scarlet") ? "Pokémon Scarlet" : "Pokémon Violet", f_gb);
                    ImGui::TextDisabled("%s", TR("Saves, shared mods and global settings are kept.",
                                                 "Saves, mods compartilhados e configurações globais ficam."));
                    ImGui::PopTextWrapPos();
                    ImGui::Dummy(ImVec2(0, 10 * s));
                    if (ImGui::Button(TR("Delete", "Apagar"), ImVec2(220 * s, 44 * s))) {
                        bool ok = rt_remove_game_files(f_dir.c_str());
                        f_msg_err = !ok;
                        f_msg = ok ? TR("Game files deleted.", "Arquivos do jogo apagados.")
                                   : TR("Could not delete the game files.", "Não foi possível apagar os arquivos.");
                        if (ok && f_dir == g_root) status = check_game_files(g_root), ready = status.empty();
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    ImGui::SetItemDefaultFocus();
                    if (ImGui::Button(TR("Cancel", "Cancelar"), ImVec2(220 * s, 44 * s)) ||
                        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                        ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                ly += 58;
                if (!f_msg.empty())
                    text(dl, F_BODY, 14, x + 26, ly, f_msg_err ? C_RED : C_GREEN, f_msg.c_str(), cw - 52);

                float rx = x + cw + gap;
                panel(dl, rx, y, cw, h);
                float ry = y + 22;
                ry += text(dl, F_H2, 24, rx + 26, ry, C_TEXT, TR("Shared Game Font", "Fonte do Jogo (Compartilhada)")).y + 12;
                import_fonts();
                bool f_std = have_font(FONT_STD, 4), f_ext = have_font(FONT_EXT, 2);
                char ftxt[160];
                snprintf(ftxt, sizeof ftxt, TR("Text: %s · Button icons: %s", "Texto: %s · Ícones dos botões: %s"),
                         f_std ? TR("Nintendo font (imported)", "fonte da Nintendo (importada)") : TR("substitute", "substituta"),
                         f_ext ? TR("imported", "importados") : TR("substitute", "substitutos"));
                ry += text(dl, F_LABEL, 15, rx + 26, ry, C_TEXT, ftxt).y + 10;
                const char *fdesc = TR("Fonts aren't included. Import your own copies of nintendo_udsg-r_std_003.bfttf "
                                       "and nintendo_ext_003.bfttf (.ttf versions with the same names work too).",
                                       "As fontes não vêm junto. Importe suas próprias cópias de nintendo_udsg-r_std_003.bfttf "
                                       "e nintendo_ext_003.bfttf (versões .ttf com os mesmos nomes também servem).");
                ry += text(dl, F_BODY, 14, rx + 26, ry, C_SOFT, fdesc, cw - 52).y + 18;
                static const SDL_DialogFileFilter font_f[] = {{"Switch fonts", "bfttf;ttf"}};
                float fbx = rx + 26;
                if (button("##impfonts", TR("Import fonts", "Importar fontes"), fbx, ry, 0, 44, BTN_PRIMARY, true, IC_UP_ARROW,
                           F_LABEL, 15, false))
                    SDL_ShowOpenFileDialog(picked_fonts, NULL, win, font_f, 1, NULL, true);
                fbx += ImGui::GetItemRectSize().x / g_s + 10;
                if ((f_std || f_ext) && button("##rmfonts", TR("Use substitute font", "Usar fonte substituta"), fbx, ry, 0, 44,
                                               BTN_SECONDARY))
                    remove_fonts();
                if (!g_font_msg.empty())
                    text(dl, F_BODY, 14, rx + 26, ry + 58, C_SOFT, g_font_msg.c_str(), cw - 52);

                {   // HD textures (hd_start above: zahd scaling the game's textures on the GPU into textures/hd)
                    float hy = ry + 58 + 34;
                    hy += text(dl, F_H2, 24, rx + 26, hy, C_TEXT, TR("HD Textures", "Texturas HD")).y + 10;
                    char tool[1100];
                    bool have_tool = hd_tool(tool, sizeof tool), have_game = file_exists(g_root + "/romfs.bin");
                    bool run = hd_running();
                    long done = 0, total = 0;
                    double left_bytes = -1;
                    bool prog = hd_progress(&done, &total, &left_bytes);
                    char stext[300], why[400] = "";
                    int scode = run ? -2 : hd_status(stext, sizeof stext);
                    // (a finished pack this build can't use: made for another texture hash)
                    bool usable = !is_dir("textures/hd") ||
                                  hd_pack_check("textures/hd", "tex_hash_full", TEX_HASH_PACK_VERSION, why, sizeof why);
                    if (scode == 6) usable = false;  // (zahd found a pack of another hash: Continue would only stop again)
                    // (zahd's exit code this session, when it ended: a failure is one whatever the status file says)
                    if (scode == 0 && g_hd_exit != -2 && g_hd_exit != 0)
                        scode = 1, snprintf(stext, sizeof stext, "zahd ended with exit code %d (textures/hd.log)", g_hd_exit);
                    bool alpha_old = !run && prog && usable && hd_alpha_old();
                    bool ready = prog && done >= total && scode == 0 && usable && !alpha_old;
                    // (this run's rate, for the time left: from its first finished batch - not from its start, which
                    // first counts the game's textures for a minute or two with the last run's numbers in the file)
                    static double t0;
                    static long d0, dfirst = -1;
                    if (!run) t0 = 0, dfirst = -1;
                    else if (prog && dfirst < 0) dfirst = done;
                    else if (prog && t0 == 0 && done != dfirst) t0 = SDL_GetTicks() / 1000.0, d0 = done;
                    char st[200];
                    ImU32 sc_col = C_SOFT;
                    if (!have_tool)
                        snprintf(st, sizeof st, "%s", TR("Not in this build (zahd missing)", "Não incluído nesta versão (falta o zahd)"));
                    else if (run && !prog)
                        snprintf(st, sizeof st, "%s", TR("Starting: counting the game's textures...",
                                                         "Começando: contando as texturas do jogo..."));
                    else if (run) {
                        double el = t0 > 0 ? SDL_GetTicks() / 1000.0 - t0 : 0, rate = el > 30 && done > d0 ? (done - d0) / el : 0;
                        int left = rate > 0 ? (int)((total - done) / rate / 60) : -1;
                        if (left >= 0)
                            snprintf(st, sizeof st, TR("Creating: %ld / %ld (%d%%) · about %d h %02d min left",
                                                       "Criando: %ld / %ld (%d%%) · cerca de %d h %02d min restantes"),
                                     done, total, (int)(100 * done / total), left / 60, left % 60);
                        else
                            snprintf(st, sizeof st, TR("Creating: %ld / %ld (%d%%)", "Criando: %ld / %ld (%d%%)"), done,
                                     total, (int)(100 * done / total));
                        sc_col = C_TEAL;
                    } else if (!usable)
                        snprintf(st, sizeof st, "%s", TR("Made for another version: delete them and create them again",
                                                         "Feitas para outra versão: apague e crie de novo")), sc_col = C_RED;
                    else if (alpha_old && scode <= 0)
                        snprintf(st, sizeof st, "%s", TR("Made by an earlier version: Continue makes again the textures "
                                                         "it got wrong (white eyes on some Pokémon, black boxes on the "
                                                         "DLC titles)",
                                                         "Feitas por uma versão anterior: Continuar refaz as texturas que "
                                                         "ela errou (olhos brancos em alguns Pokémon, caixas pretas nos "
                                                         "títulos das DLCs)")), sc_col = C_RED;
                    else if (ready)
                        snprintf(st, sizeof st, TR("Ready: %ld textures, all checked", "Prontas: %ld texturas, todas conferidas"),
                                 total), sc_col = C_GREEN;
                    else if (scode == 3)
                        snprintf(st, sizeof st, TR("Incomplete: %ld textures couldn't be made (textures/hd.missing). Continue "
                                                   "tries them again.",
                                                   "Incompletas: %ld texturas não puderam ser feitas (textures/hd.missing). "
                                                   "Continuar tenta de novo."), total - done), sc_col = C_RED;
                    else if (scode == 4)
                        snprintf(st, sizeof st, "%s", TR("Stopped: Real-ESRGAN or texconv made nothing (a Vulkan graphics card it "
                                                         "can use? an antivirus?). See textures/hd.log.",
                                                         "Parou: o Real-ESRGAN ou o texconv não fez nada (uma placa com Vulkan "
                                                         "que ele possa usar? um antivírus?). Veja textures/hd.log.")), sc_col = C_RED;
                    else if (scode == 5)
                        snprintf(st, sizeof st, TR("Stopped: not enough disk space (%s)", "Parou: falta espaço em disco (%s)"),
                                 stext), sc_col = C_RED;
                    else if (scode == 6)
                        snprintf(st, sizeof st, "%s", TR("Made for another version: delete them and create them again",
                                                         "Feitas para outra versão: apague e crie de novo")), sc_col = C_RED;
                    else if (scode > 0 || g_hd_exit > 0)
                        snprintf(st, sizeof st, TR("Stopped by an error at %ld / %ld (see textures/hd.log)",
                                                   "Parou por um erro em %ld / %ld (veja textures/hd.log)"),
                                 done, total), sc_col = C_RED;
                    else if (prog && done >= total)  // (no status: made before the check - Continue checks them)
                        snprintf(st, sizeof st, "%s", TR("Made, not checked yet: Continue checks every texture",
                                                         "Feitas, ainda não conferidas: Continuar confere cada textura"));
                    else if (prog)
                        snprintf(st, sizeof st, TR("Paused at %ld / %ld", "Pausado em %ld / %ld"), done, total);
                    else
                        snprintf(st, sizeof st, "%s", TR("Not created", "Não criadas"));
                    hy += text(dl, F_LABEL, 15, rx + 26, hy, sc_col, st, cw - 52).y + 8;  // (wrapped: the errors are long)
                    if (prog) {  // (the bar)
                        float bw = cw - 52, f = total > 0 ? (float)done / total : 0;
                        dl->AddRectFilled(P(rx + 26, hy), P(rx + 26 + bw, hy + 8), IM_COL32(255, 255, 255, 30), 4 * g_s);
                        if (f > 0) dl->AddRectFilled(P(rx + 26, hy), P(rx + 26 + bw * fminf(f, 1), hy + 8), C_TEAL, 4 * g_s);
                        hy += 18;
                    }
                    const char *hdesc = TR("Scales the game's textures to twice their size with Real-ESRGAN on your graphics card, "
                                           "from your own game files. The whole game takes hours and ~30 GB (Violet on an RTX 4060: "
                                           "~12 h); small textures go first. It pauses while you play and goes on when this screen "
                                           "opens. Textures already made are used at the next start. Switch them in Settings > "
                                           "Textures (F1 in game).",
                                           "Amplia as texturas do jogo para o dobro do tamanho com o Real-ESRGAN na sua placa de "
                                           "vídeo, a partir dos seus arquivos do jogo. O jogo inteiro leva horas e ~30 GB (Violet numa "
                                           "RTX 4060: ~12 h); as texturas pequenas vêm primeiro. Pausa enquanto você joga e continua "
                                           "quando esta tela abre. As texturas já feitas valem no próximo início. Troque em "
                                           "Configurações > Texturas (F1 no jogo).");
                    hy += text(dl, F_BODY, 14, rx + 26, hy, C_SOFT, hdesc, cw - 52).y + 14;
                    float hbx = rx + 26;
                    static bool shot_hd = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":hdask");
                    if (!run) {
                        const char *lbl = prog && (done < total || alpha_old) ? TR("Continue", "Continuar") : TR("Create HD textures", "Criar texturas HD");
                        if (button("##hdmake", lbl, hbx, hy, 0, 44, BTN_PRIMARY, have_tool && have_game && !busy && !ready && usable,
                                   IC_PLAY, F_LABEL, 15, false) || shot_hd)
                            shot_hd = false, ImGui::OpenPopup("##hdmake_q");
                    } else if (button("##hdstop", TR("Pause", "Pausar"), hbx, hy, 0, 44, BTN_SECONDARY))
                        hd_stop(true);
                    hbx += ImGui::GetItemRectSize().x / g_s + 10;
                    if (button("##hddel", TR("Delete HD textures", "Apagar texturas HD"), hbx, hy, 0, 44, BTN_SECONDARY,
                               (prog || is_dir("textures/hd")) && !busy, IC_TRASH))
                        ImGui::OpenPopup("##hddel_q");
                    if (begin_question("##hdmake_q", s)) {  // (before hours of work: what it takes, and what it changes)
                        // (the disk: zahd's own figure once it has counted the game - the files still to write -, else
                        // the whole game's as measured; its work files on top)
                        double need = (left_bytes >= 0 ? left_bytes : 30e9) + 5e9, have = -1;
                        std::error_code ec;  // (std::filesystem: every platform - fs is Windows-only above)
                        std::filesystem::space_info sp = std::filesystem::space(std::filesystem::current_path(ec), ec);
                        if (!ec) have = (double)sp.available;
                        char q[700];
                        snprintf(q, sizeof q,
                                 TR("This takes hours: Violet took ~12 h on an RTX 4060 (slower cards take longer). It needs about "
                                    "%.0f GB free on this drive%s. Small textures are made first; you can pause at any time.\n\n"
                                    "It also turns on HD textures (Settings > Textures, F1 in game).",
                                    "Isto leva horas: o Violet levou ~12 h numa RTX 4060 (placas mais lentas levam mais). Precisa "
                                    "de cerca de %.0f GB livres neste disco%s. As texturas pequenas vêm primeiro; dá para pausar "
                                    "a qualquer momento.\n\nTambém liga as texturas HD (Configurações > Texturas, F1 no jogo)."),
                                 need / 1e9, have >= 0 ? (std::string(TR(" (now: ", " (agora: ")) +
                                                          std::to_string((long)(have / 1e9)) + " GB)").c_str() : "");
                        ImGui::PushTextWrapPos(0);
                        ImGui::TextUnformatted(q);
                        bool room = have < 0 || have >= need;
                        if (!room) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(C_RED));
                            ImGui::TextUnformatted(TR("Not enough free space on this drive.", "Não há espaço livre suficiente neste disco."));
                            ImGui::PopStyleColor();
                        }
                        ImGui::PopTextWrapPos();
                        ImGui::Dummy(ImVec2(0, 10 * s));
                        ImGui::BeginDisabled(!room);
                        if (ImGui::Button(TR("Start", "Começar"), ImVec2(220 * s, 44 * s))) {
                            hd_start();
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::EndDisabled();
                        ImGui::SameLine();
                        ImGui::SetItemDefaultFocus();
                        if (ImGui::Button(TR("Cancel", "Cancelar"), ImVec2(220 * s, 44 * s)) ||
                            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                            ImGui::CloseCurrentPopup();
                        ImGui::EndPopup();
                    }
                    if (begin_question("##hddel_q", s)) {
                        ImGui::PushTextWrapPos(0);
                        ImGui::TextUnformatted(TR("Delete the HD textures? Making them again takes hours.",
                                                  "Apagar as texturas HD? Fazê-las de novo leva horas."));
                        ImGui::PopTextWrapPos();
                        ImGui::Dummy(ImVec2(0, 10 * s));
                        if (ImGui::Button(TR("Delete", "Apagar"), ImVec2(220 * s, 44 * s))) {
                            hd_stop(true);
                            plat_remove_tree("textures/hd");
                            plat_remove_tree("textures/hd-work");
                            remove("textures/hd.progress");
                            remove("textures/hd.status");
                            remove("textures/hd.missing");
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine();
                        ImGui::SetItemDefaultFocus();
                        if (ImGui::Button(TR("Cancel", "Cancelar"), ImVec2(220 * s, 44 * s)) ||
                            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                            ImGui::CloseCurrentPopup();
                        ImGui::EndPopup();
                    }
                }

                bar = {C_TEAL, TR("Game files and DLC are managed independently per title",
                                  "Arquivos do jogo e DLC são gerenciados de forma independente por título")};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ================= About
            if (g_tab == TAB_ABOUT) {
                float x = 72, w = fminf(760, W_ - 144), y = 100;
                y += text(dl, F_H1, 40, x, y, C_TEXT, "PokeV-Recomp").y + 4;
                y += text(dl, F_LABEL, 16, x, y, C_GOLD_HI,
                          (std::string(TR("Version ", "Versão ")) + tag_label(LARECOMP_VERSION, false)).c_str()).y + 18;
                const char *about = TR("A PC port of Pokémon Scarlet & Violet made by static recompilation: the game's code is "
                                       "turned into native code for your PC, and the Switch's system and graphics are "
                                       "rebuilt around it. Built on LAS Recomp by Peiikai and its contributors, with "
                                       "Ryujinx as a reference.\n\nNo part of the game is included: you bring your own "
                                       "dump and keys. Pokémon and Nintendo Switch are trademarks of their owners; this "
                                       "project isn't affiliated with them.",
                                       "Um port para PC de Pokémon Violet e Scarlet feito por recompilação estática: o código "
                                       "do jogo vira código nativo para o seu PC, e o sistema e os gráficos do Switch são "
                                       "refeitos em volta dele. Feito sobre o LAS Recomp, do Peiikai e colaboradores, com "
                                       "o Ryujinx como referência.\n\nNenhuma parte do jogo vem junto: você usa o seu "
                                       "próprio dump e as suas chaves. Pokémon e Nintendo Switch são marcas dos seus donos; "
                                       "este projeto não tem ligação com eles.");
                y += text(dl, F_BODY, 16, x, y, C_SOFT, about, w).y + 26;
                if (button("##gh", TR("Project page (GitHub)", "Página do projeto (GitHub)"), x, y, 0, 48, BTN_SECONDARY))
                    SDL_OpenURL("https://github.com/didslima/PokeV-Recomp");
                float bx2 = x + ImGui::GetItemRectSize().x / g_s + 12;
                if (button("##issues", TR("Report a problem", "Relatar um problema"), bx2, y, 0, 48, BTN_SECONDARY))
                    SDL_OpenURL("https://github.com/didslima/PokeV-Recomp/issues");
                bx2 += ImGui::GetItemRectSize().x / g_s + 12;
                if (button("##logs", TR("Open the logs folder", "Abrir a pasta de logs"), bx2, y, 0, 48, BTN_SECONDARY, true, IC_FOLDER))
                    reveal_folder("logs");
                bar = {C_TEAL, TR("Thank you for playing!", "Obrigado por jogar!")};
                if (back_key) g_tab = TAB_PLAY, g_focus_play = true;
            }

            // ---- bottom bar: status, and a newer release when the update check found one
            dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(P(0, H_ - 48), P(W_, H_), IM_COL32(4, 10, 19, 185));
            dl->AddLine(P(0, H_ - 48), P(W_, H_ - 48), IM_COL32(255, 255, 255, 18), 1.2f * g_s);
            dl->AddCircleFilled(P(32, H_ - 24), 4.5f * g_s, bar.dot);
            text(dl, F_BODY, 14, 46, H_ - 24 - text_size(F_BODY, 14, "A").y / 2, C_SOFT, bar.text.c_str());
            {
                pthread_mutex_lock(&g_update_lock);
                std::string upd = g_update_tag, upd_url = g_update_url, upd_err = g_upd_error;
                long long upd_size = g_update_size;
                pthread_mutex_unlock(&g_update_lock);
                int ust = g_upd_state.load();
#ifdef _WIN32
                if (ust == UPD_DONE) {  // the new program, same command line; this one ends
                    fprintf(stderr, "[update] starting the new version\n");
                    if (plat_relaunch()) exit(0);
                    rt_paths_restart();  // (could not start it detached: the old way, waited for)
                }
                static bool auto_upd = getenv("LARECOMP_UPDATE_AUTO") != NULL;  // (test) no click
                if (!upd.empty() && !upd_url.empty() && ust == UPD_IDLE && (auto_upd || g_update_go)) {
                    g_update_go = false;
                    g_upd_state = UPD_DOWNLOAD;
                    pthread_t t;
                    if (pthread_create(&t, NULL, upd_thread, NULL) == 0) pthread_detach(t);
                    else g_upd_state = UPD_IDLE;
                    ust = g_upd_state.load();
                }
#else
                (void)upd_url, (void)upd_size;
#endif
                if (ust != UPD_IDLE && ust != UPD_DONE) {  // (updating: its progress instead of the link)
                    std::string msg;
                    float frac = -1;  // the bar: done part, or -1 (unknown: a moving segment)
                    if (ust == UPD_DOWNLOAD) {
                        long long got = 0;
                        if (FILE *f = fopen(g_upd_zip.c_str(), "rb")) { fseek(f, 0, SEEK_END); got = ftell(f); fclose(f); }
                        int pc = upd_size > 0 ? (int)(got * 100 / upd_size) : -1;
                        if (pc >= 0) frac = (pc > 100 ? 100 : pc) / 100.0f;
                        msg = std::string(TR("Downloading ", "Baixando a versão ")) + tag_label(upd, false) +
                              (pc >= 0 ? " — " + std::to_string(pc > 100 ? 100 : pc) + "%" : std::string("…"));
                    } else if (ust == UPD_UNPACK) msg = TR("Unpacking the update…", "Descompactando a atualização…");
                    else if (ust == UPD_INSTALL) msg = TR("Installing the update…", "Instalando a atualização…");
                    else msg = std::string(TR("Update failed (", "A atualização falhou (")) + upd_err +
                               TR(") — download it from the releases page", ") — baixe pela página de versões");
                    ImVec2 ms = text_size(F_LABEL, 14, msg.c_str());
                    float mx = W_ - 28 - ms.x, my = H_ - 24 - ms.y / 2;
                    if (ust != UPD_FAILED) {
                        float bw = 180, bx0 = mx - 16 - bw, by0 = H_ - 24 - 3;
                        dl->AddRectFilled(P(bx0, by0), P(bx0 + bw, by0 + 6), IM_COL32(255, 255, 255, 30), 3 * g_s);
                        if (frac >= 0) dl->AddRectFilled(P(bx0, by0), P(bx0 + bw * frac, by0 + 6), C_TEAL, 3 * g_s);
                        else {
                            float t = (float)fmod(SDL_GetTicks() / 1000.0, 1.4) / 1.4f, seg = bw * 0.3f, a = bx0 + (bw + seg) * t - seg;
                            float lo = a < bx0 ? bx0 : a, hi = a + seg > bx0 + bw ? bx0 + bw : a + seg;
                            if (hi > lo) dl->AddRectFilled(P(lo, by0), P(hi, by0 + 6), C_TEAL, 3 * g_s);
                        }
                    }
                    if (ust == UPD_FAILED) {
                        ImGui::SetCursorScreenPos(P(mx, my));
                        if (ui_invisible_button("##updfail", S(ms.x, ms.y), ImGuiButtonFlags_EnableNav)) SDL_OpenURL((RELEASE_PAGE + upd).c_str());
                        if (item_hot()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    }
                    text(dl, F_LABEL, 14, mx, my, ust == UPD_FAILED ? C_GOLD : C_SOFT, msg.c_str());
                    upd.clear();  // (no link meanwhile)
                }
                pthread_mutex_lock(&g_update_lock);
                std::string updated = g_updated_tag;
                pthread_mutex_unlock(&g_update_lock);
                float right_x = W_ - 28;
                UpdaterSnapshot us = updater_get_snapshot();
                auto draw_alert_triangle = [](ImDrawList *draw, ImVec2 center, float r, ImU32 fill_col, ImU32 excl_col) {
                    ImVec2 p0(center.x, center.y - r * 0.92f);
                    ImVec2 p1(center.x - r * 0.96f, center.y + r * 0.78f);
                    ImVec2 p2(center.x + r * 0.96f, center.y + r * 0.78f);
                    draw->AddTriangleFilled(p0, p1, p2, fill_col);
                    draw->AddTriangle(p0, p1, p2, fill_col, std::max(1.2f, r * 0.14f));
                    float bar_w = std::max(1.5f, r * 0.18f);
                    draw->AddLine(ImVec2(center.x, center.y - r * 0.34f),
                                  ImVec2(center.x, center.y + r * 0.22f), excl_col, bar_w);
                    draw->AddCircleFilled(ImVec2(center.x, center.y + r * 0.48f),
                                          std::max(1.1f, r * 0.12f), excl_col);
                };
                if (!(us.suppressed_by_launcher && !us.has_checked) && ust == UPD_IDLE) {
                    std::string link;
                    ImU32 col = C_MUTED;
                    ImU32 col_hi = C_TEXT;
                    bool open_notes_modal = false;
                    bool retry_click = false;

                    if (us.install_state == UPD_INST_DOWNLOADING) {
                        int pct = us.total_bytes > 0 ? (int)((us.downloaded_bytes * 100) / us.total_bytes) : -1;
                        link = std::string(TR("Downloading update", "Baixando atualização")) +
                               (pct >= 0 ? " (" + std::to_string(pct > 100 ? 100 : pct) + "%)" : "...") +
                               TR(" — details", " — detalhes");
                        col = C_TEAL;
                        col_hi = C_GOLD_HI;
                        open_notes_modal = true;
                    } else if (us.install_state == UPD_INST_VERIFYING) {
                        link = TR("Verifying SHA-256 checksum...", "Verificando checksum SHA-256...");
                        col = C_TEAL;
                        open_notes_modal = true;
                    } else if (us.install_state == UPD_INST_STAGED) {
                        link = TR("Update ready — Install & Restart", "Atualização pronta — Instalar e reiniciar");
                        col = C_GOLD;
                        col_hi = C_GOLD_HI;
                        open_notes_modal = true;
                    } else if (us.state == UPD_CHK_CHECKING) {
                        link = TR("Checking for updates...", "Verificando atualizações...");
                    } else if (us.state == UPD_CHK_AVAILABLE) {
                        link = std::string(TR("New version ", "Nova versão ")) +
                               updater_tag_label(us.latest_tag, false) +
                               TR(" available — release notes", " disponível — ver notas");
                        col = C_GOLD;
                        col_hi = C_GOLD_HI;
                        open_notes_modal = true;
                    } else if (us.state == UPD_CHK_UP_TO_DATE) {
                        link = TR("Up to date — Check for updates", "Atualizado — Verificar atualizações");
                        open_notes_modal = true;
                    } else if (us.state == UPD_CHK_RATE_LIMITED) {
                        link = TR("Update check rate-limited — Retry", "Limite da API atingido — Tentar de novo");
                        retry_click = true;
                    } else if (us.state == UPD_CHK_OFFLINE || us.state == UPD_CHK_HTTP_ERROR) {
                        link = TR("Update check offline/failed — Retry", "Sem conexão / erro — Tentar de novo");
                        retry_click = true;
                    } else if (!us.suppressed_by_launcher) {
                        link = TR("Check for updates", "Verificar atualizações");
                        retry_click = true;
                    }

                    if (!link.empty()) {
                        ImVec2 ls = text_size(F_LABEL, 14, link.c_str());
                        float lx2 = right_x - ls.x, ly2 = H_ - 24 - ls.y / 2;
                        ImGui::SetCursorScreenPos(P(lx2, ly2));
                        bool click = ui_invisible_button("##update", S(ls.x, ls.y), ImGuiButtonFlags_EnableNav);
                        bool hover = item_hot();
                        if (us.state == UPD_CHK_AVAILABLE) {
                            draw_alert_triangle(dl, P(lx2 - 14.0f, H_ - 24.0f), 7.5f * g_s,
                                                hover ? col_hi : col, IM_COL32(20, 22, 28, 255));
                        }
                        text(dl, F_LABEL, 14, lx2, ly2, hover ? col_hi : col, link.c_str());
                        if (hover) {
                            dl->AddLine(P(lx2, ly2 + ls.y), P(lx2 + ls.x, ly2 + ls.y), col_hi, 1.2f * g_s);
                            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        }
                        if (click) {
                            if (retry_click) updater_start_check(true);
                            else if (open_notes_modal) ImGui::OpenPopup("##updnotes");
                        }
                        right_x = lx2 - (us.state == UPD_CHK_AVAILABLE ? 36 : 24);
                    }
                }
                std::string done_tag = !updated.empty() ? updated : us.updated_from_tag;
                if (!done_tag.empty() && upd.empty() && ust == UPD_IDLE) {  // (just updated: left of checker status)
                    std::string m = std::string(TR("Updated to version ", "Atualizado para a versão ")) + tag_label(done_tag, false);
                    ImVec2 ms = text_size(F_LABEL, 14, m.c_str());
                    float mx = right_x - ms.x, my = H_ - 24 - ms.y / 2;
                    dl->AddCircleFilled(P(mx - 12, H_ - 24), 4.5f * g_s, C_TEAL);
                    text(dl, F_LABEL, 14, mx, my, C_TEAL, m.c_str());
                } else if (!us.update_notice.empty() && upd.empty() && ust == UPD_IDLE) {
                    const char *nm = TR("Update interrupted — previous version restored",
                                        "Atualização interrompida — versão anterior restaurada");
                    ImVec2 ms = text_size(F_LABEL, 14, nm);
                    float mx = right_x - ms.x, my = H_ - 24 - ms.y / 2;
                    dl->AddCircleFilled(P(mx - 12, H_ - 24), 4.5f * g_s, C_TEAL);
                    text(dl, F_LABEL, 14, mx, my, C_TEAL, nm);
                }

                float modal_w = std::min(880.0f, std::max(360.0f, W_ - 60.0f));
                float modal_h = std::min(580.0f, std::max(300.0f, H_ - 60.0f));
                ImGui::SetNextWindowPos(P(W_ / 2, H_ / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
                ImGui::SetNextWindowSize(S(modal_w, modal_h), ImGuiCond_Always);
                if (ImGui::BeginPopupModal("##updnotes", NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize)) {
                    UpdaterSnapshot ms = updater_get_snapshot();
                    ImGui::PushFont(g_font_menu);
                    if (ms.state == UPD_CHK_AVAILABLE) {
                        float tri_r = 9.5f * g_s;
                        ImVec2 cur = ImGui::GetCursorScreenPos();
                        float line_h = ImGui::GetTextLineHeight();
                        draw_alert_triangle(ImGui::GetWindowDrawList(),
                                            ImVec2(cur.x + tri_r, cur.y + line_h * 0.5f),
                                            tri_r, IM_COL32(255, 194, 82, 255), IM_COL32(24, 26, 32, 255));
                        ImGui::Dummy(ImVec2(tri_r * 2.2f, line_h));
                        ImGui::SameLine(0.0f, 8.0f * g_s);
                        ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.36f, 1.0f), "%s",
                                           (std::string(TR("Update Available: ", "Atualização disponível: ")) +
                                            updater_tag_label(ms.latest_tag, true)).c_str());
                    } else {
                        ImGui::Text("%s", TR("PokeV-Recomp Updates", "Atualizações do PokeV-Recomp"));
                    }
                    ImGui::PopFont();
                    if (ms.is_prerelease_channel) {
                        ImGui::Text(TR("Installed: %s   |   Latest pre-release: %s",
                                       "Instalada: %s   |   Último pré-lançamento: %s"),
                                    ms.current_version.c_str(),
                                    ms.latest_tag.empty() ? "-" : ms.latest_tag.c_str());
                    } else {
                        ImGui::Text(TR("Installed: %s   |   Latest stable: %s",
                                       "Instalada: %s   |   Última estável: %s"),
                                    ms.current_version.c_str(),
                                    ms.latest_tag.empty() ? "-" : ms.latest_tag.c_str());
                    }
                    if (!ms.error.empty())
                        ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s", ms.error.c_str());
                    if (!ms.install_error.empty())
                        ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s", ms.install_error.c_str());
                    ImGui::Spacing();
                    float body_h = std::max(140.0f * g_s,
                                            ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 2.7f);
                    ImGui::BeginChild("##upd_body", ImVec2(0.0f, body_h), true);
                    if (!ms.notes.empty()) {
                        std::vector<UpdaterMdBlock> blocks = updater_parse_markdown(ms.notes);
                        int link_id = 0;
                        auto render_spans = [&](const std::vector<UpdaterMdSpan> &spans, float indent_px, ImVec4 base_col) {
                            float start_x = ImGui::GetCursorPosX() + indent_px;
                            float max_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - 8.0f * g_s;
                            ImGui::SetCursorPosX(start_x);
                            bool first_on_line = true;
                            for (const UpdaterMdSpan &sp : spans) {
                                ImVec4 col_sp = base_col;
                                if (sp.kind == UPD_SPAN_BOLD) col_sp = ImVec4(1.0f, 0.95f, 0.78f, 1.0f);
                                else if (sp.kind == UPD_SPAN_CODE) col_sp = ImVec4(0.62f, 0.94f, 0.86f, 1.0f);
                                else if (sp.kind == UPD_SPAN_LINK) col_sp = ImVec4(0.45f, 0.82f, 1.0f, 1.0f);

                                const std::string &txt = sp.text;
                                size_t i = 0, n = txt.size();
                                while (i < n) {
                                    size_t j = i;
                                    while (j < n && txt[j] != ' ') ++j;
                                    while (j < n && txt[j] == ' ') ++j;
                                    std::string tok = txt.substr(i, j - i);
                                    i = j;
                                    if (tok.empty()) continue;

                                    float tok_w = ImGui::CalcTextSize(tok.c_str()).x;
                                    float cur_x = ImGui::GetCursorPosX();
                                    if (!first_on_line && cur_x + tok_w > max_x) {
                                        ImGui::NewLine();
                                        ImGui::SetCursorPosX(start_x);
                                        size_t lead = tok.find_first_not_of(' ');
                                        if (lead != std::string::npos) tok = tok.substr(lead);
                                        else continue;
                                        tok_w = ImGui::CalcTextSize(tok.c_str()).x;
                                        first_on_line = true;
                                    }

                                    if (sp.kind == UPD_SPAN_CODE) {
                                        ImVec2 p = ImGui::GetCursorScreenPos();
                                        float lh = ImGui::GetTextLineHeight();
                                        ImGui::GetWindowDrawList()->AddRectFilled(
                                            ImVec2(p.x - 2.0f, p.y),
                                            ImVec2(p.x + tok_w + 2.0f, p.y + lh),
                                            IM_COL32(36, 48, 56, 210), 3.0f);
                                    }

                                    if (sp.kind == UPD_SPAN_LINK) {
                                        ImVec2 p = ImGui::GetCursorScreenPos();
                                        float lh = ImGui::GetTextLineHeight();
                                        ImGui::PushID(link_id++);
                                        bool clicked = ImGui::InvisibleButton("##mdlnk", ImVec2(std::max(4.0f, tok_w), lh));
                                        bool hovered = ImGui::IsItemHovered();
                                        ImGui::PopID();
                                        ImU32 ucol = ImGui::GetColorU32(hovered ? ImVec4(0.68f, 0.92f, 1.0f, 1.0f) : col_sp);
                                        ImGui::GetWindowDrawList()->AddText(p, ucol, tok.c_str());
                                        ImGui::GetWindowDrawList()->AddLine(
                                            ImVec2(p.x, p.y + lh - 1.0f),
                                            ImVec2(p.x + tok_w, p.y + lh - 1.0f), ucol, 1.0f);
                                        if (hovered) {
                                            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                                            ImGui::SetTooltip("%s", sp.url.c_str());
                                        }
                                        if (clicked) SDL_OpenURL(sp.url.c_str());
                                    } else {
                                        ImGui::TextColored(col_sp, "%s", tok.c_str());
                                    }
                                    ImGui::SameLine(0.0f, 0.0f);
                                    first_on_line = false;
                                }
                            }
                            ImGui::NewLine();
                        };

                        for (size_t bi = 0; bi < blocks.size(); ++bi) {
                            const UpdaterMdBlock &b = blocks[bi];
                            if (b.kind == UPD_MD_HEADING1) {
                                if (bi > 0) ImGui::Spacing();
                                ImGui::PushFont(g_font_menu);
                                render_spans(b.spans, 0.0f, ImVec4(1.0f, 0.85f, 0.45f, 1.0f));
                                ImGui::PopFont();
                                ImGui::Separator();
                                ImGui::Spacing();
                            } else if (b.kind == UPD_MD_HEADING2) {
                                if (bi > 0) ImGui::Spacing();
                                ImGui::PushFont(g_font_menu);
                                render_spans(b.spans, 0.0f, ImVec4(0.45f, 0.92f, 0.88f, 1.0f));
                                ImGui::PopFont();
                            } else if (b.kind == UPD_MD_HEADING3) {
                                if (bi > 0) ImGui::Spacing();
                                render_spans(b.spans, 0.0f, ImVec4(0.95f, 0.95f, 1.0f, 1.0f));
                            } else if (b.kind == UPD_MD_BULLET) {
                                ImGui::TextColored(ImVec4(0.45f, 0.92f, 0.88f, 1.0f), "•");
                                ImGui::SameLine(0.0f, 6.0f * g_s);
                                render_spans(b.spans, 4.0f * g_s, ImVec4(0.90f, 0.92f, 0.95f, 1.0f));
                            } else if (b.kind == UPD_MD_QUOTE) {
                                ImVec2 qp = ImGui::GetCursorScreenPos();
                                float qy0 = qp.y + 2.0f;
                                ImGui::BeginGroup();
                                render_spans(b.spans, 14.0f * g_s, ImVec4(0.76f, 0.84f, 0.90f, 1.0f));
                                ImGui::EndGroup();
                                float qy1 = ImGui::GetItemRectMax().y - 2.0f;
                                ImGui::GetWindowDrawList()->AddRectFilled(
                                    ImVec2(qp.x + 2.0f, qy0),
                                    ImVec2(qp.x + 5.0f * g_s, std::max(qy0 + 6.0f, qy1)),
                                    IM_COL32(90, 210, 195, 220), 2.0f);
                                ImGui::Spacing();
                            } else if (b.kind == UPD_MD_CODE) {
                                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.68f, 0.92f, 0.85f, 1.0f));
                                if (!b.spans.empty())
                                    ImGui::TextWrapped("%s", b.spans[0].text.c_str());
                                ImGui::PopStyleColor();
                                ImGui::Spacing();
                            } else {
                                render_spans(b.spans, 0.0f, ImVec4(0.90f, 0.92f, 0.95f, 1.0f));
                            }
                        }
                    } else {
                        ImGui::TextDisabled("%s", TR("No release notes available.", "Nenhuma nota de lançamento disponível."));
                    }
                    ImGui::EndChild();
                    ImGui::Spacing();

                    if (ms.state == UPD_CHK_AVAILABLE) {
                        bool is_win_zip = (ms.install_kind == UPD_INSTALL_WINDOWS_ZIP);
                        bool is_lin_app = (ms.install_kind == UPD_INSTALL_LINUX_APPIMAGE);
                        if (is_lin_app || is_win_zip) {
                            const std::string &asset_url = is_win_zip ? ms.windows_asset_url : ms.linux_asset_url;
                            if (ms.install_state == UPD_INST_DOWNLOADING) {
                                float frac = ms.total_bytes > 0 ? (float)ms.downloaded_bytes / (float)ms.total_bytes : 0.0f;
                                if (frac > 1.0f) frac = 1.0f;
                                char pbuf[96];
                                if (ms.total_bytes > 0)
                                    snprintf(pbuf, sizeof pbuf, "%.1f / %.1f MB", ms.downloaded_bytes / 1e6, ms.total_bytes / 1e6);
                                else
                                    snprintf(pbuf, sizeof pbuf, "%.1f MB", ms.downloaded_bytes / 1e6);
                                ImGui::ProgressBar(frac, ImVec2(420 * g_s, 0), pbuf);
                                ImGui::SameLine();
                                if (ImGui::Button(TR("Cancel Download", "Cancelar download"), ImVec2(170 * g_s, 0)))
                                    updater_cancel_install();
                            } else if (ms.install_state == UPD_INST_VERIFYING) {
                                ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.85f, 1), "%s",
                                                   TR("Verifying SHA-256 checksum...", "Verificando checksum SHA-256..."));
                            } else if (ms.install_state == UPD_INST_STAGED) {
                                ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.85f, 1), "%s",
                                                   is_win_zip
                                                       ? TR("Verified (SHA-256 OK). Ready to install update and restart.",
                                                            "Verificado (SHA-256 OK). Pronto para instalar a atualização e reiniciar.")
                                                       : TR("Verified (SHA-256 OK). Ready to replace AppImage and restart.",
                                                            "Verificado (SHA-256 OK). Pronto para substituir o AppImage e reiniciar."));
                                if (ImGui::Button(TR("Install & Restart", "Instalar e reiniciar"), ImVec2(220 * g_s, 0))) {
                                    if (updater_launch_external_apply_and_exit_ready()) {
                                        updater_shutdown();
                                        exit(0);
                                    }
                                }
                                ImGui::SameLine();
                            } else if (!asset_url.empty() && !ms.sha256sums_url.empty()) {
                                if (ImGui::Button(TR("Download & Update", "Baixar e atualizar"), ImVec2(200 * g_s, 0)))
                                    ImGui::OpenPopup("##updconfirm_install");
                                ImGui::SameLine();
                            }
                        } else if (!ms.install_reason.empty()) {
                            ImGui::TextDisabled("%s", ms.install_reason.c_str());
                        }
                    }

                    ImGui::SetNextWindowPos(P(W_ / 2, H_ / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
                    if (ImGui::BeginPopupModal("##updconfirm_install", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
                        bool is_win_zip = (ms.install_kind == UPD_INSTALL_WINDOWS_ZIP);
                        uint64_t asset_sz = is_win_zip ? ms.windows_asset_size : ms.linux_asset_size;
                        ImGui::PushFont(g_font_menu);
                        ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s",
                                           (std::string(is_win_zip
                                                            ? TR("Update PokeV-Recomp to ", "Atualizar PokeV-Recomp para ")
                                                            : TR("Update AppImage to ", "Atualizar AppImage para ")) +
                                            updater_tag_label(ms.latest_tag, false) + "?").c_str());
                        ImGui::PopFont();
                        if (asset_sz > 0) {
                            ImGui::Text(is_win_zip
                                            ? TR("Downloads %.1f MB from GitHub, verifies SHA-256, backs up current app files and restarts.",
                                                 "Baixa %.1f MB do GitHub, verifica o SHA-256, faz backup dos arquivos atuais e reinicia.")
                                            : TR("Downloads %.1f MB from GitHub, verifies SHA-256, backs up your current AppImage and restarts.",
                                                 "Baixa %.1f MB do GitHub, verifica o SHA-256, faz backup do AppImage atual e reinicia."),
                                        asset_sz / 1e6);
                        } else {
                            ImGui::Text("%s", is_win_zip
                                                  ? TR("Downloads the update ZIP from GitHub, verifies SHA-256, backs up current app files and restarts.",
                                                       "Baixa o ZIP de atualização do GitHub, verifica o SHA-256, faz backup dos arquivos atuais e reinicia.")
                                                  : TR("Downloads the new AppImage from GitHub, verifies SHA-256, backs up the current one and restarts.",
                                                       "Baixa o novo AppImage do GitHub, verifica o SHA-256, faz backup do atual e reinicia."));
                        }
                        ImGui::TextDisabled("%s", TR("Saves, settings, mods and compiled game data are never modified.",
                                                     "Saves, configurações, mods e dados do jogo nunca são alterados."));
                        ImGui::Spacing();
                        if (ImGui::Button(TR("Confirm", "Confirmar"), ImVec2(180 * g_s, 0))) {
                            updater_start_install();
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine();
                        ImGui::SetItemDefaultFocus();
                        if (ImGui::Button(TR("Cancel", "Cancelar"), ImVec2(180 * g_s, 0)) ||
                            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                            ImGui::CloseCurrentPopup();
                        ImGui::EndPopup();
                    }

                    if (!ms.html_url.empty()) {
                        if (ImGui::Button(TR("Open GitHub Release", "Abrir no GitHub"), ImVec2(200 * g_s, 0)))
                            SDL_OpenURL(ms.html_url.c_str());
                        ImGui::SameLine();
                    }
                    if (ms.install_state != UPD_INST_DOWNLOADING && ms.install_state != UPD_INST_VERIFYING) {
                        if (ImGui::Button(ms.state == UPD_CHK_CHECKING ? TR("Checking...", "Verificando...") : TR("Check again", "Verificar novamente"),
                                          ImVec2(180 * g_s, 0)) && ms.state != UPD_CHK_CHECKING) {
                            updater_start_check(true);
                        }
                        ImGui::SameLine();
                    }
                    ImGui::SetItemDefaultFocus();
                    if (ImGui::Button(TR("Close", "Fechar"), ImVec2(140 * g_s, 0)) ||
                        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
                        ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
            }
            if (const char *f = getenv("LARECOMP_LAUNCHER_FONT")) {  // (test) which typeface this window shows
                const char *b = strrchr(f, '/');
                dl->AddText(P(8, 70), IM_COL32(255, 255, 255, 255), b ? b + 1 : f);
            }
            ImGui::End();
            ImGui::PopStyleColor();
            osk_draw(g_font_menu, s * 0.7f);  // (a text field activated with the controller)
            typed_before = ui_text_busy();
            // Final launch gate: no indirect path (popups, g_play_pending, autoplay) can exit launcher_run() in an
            // incompatible Nextendo Online state or during update recovery.
            if (play && (updater_is_recovery_blocked() || nextendo_auth_check_launch_gate() != NEXTENDO_LAUNCH_ALLOWED))
                play = false;

            ImGui::Render();
#ifdef __APPLE__
            ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
            [enc endEncoding];
            id<MTLTexture> shot = nil;
            if (shot_at && ++frame == shot_at) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:drawable.texture.pixelFormat
                                             width:drawable.texture.width height:drawable.texture.height mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                shot = [dev newTextureWithDescriptor:td];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl copyFromTexture:drawable.texture toTexture:shot];
                [bl endEncoding];
            }
            [cb presentDrawable:drawable];
            [cb commit];
            if (shot) {
                [cb waitUntilCompleted];
                save_png(shot, getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png");
                exit(0);
            }
#else
            ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)vk_frame_cmd());
            bool shot = shot_at && ++frame == shot_at;
            const char *shot_path = getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png";
            if (shot) remove(shot_path);  // (an old one mustn't pass for this one below)
            vk_frame_end(shot ? shot_path : NULL);
            if (shot) {  // (the PNG is written on a thread of its own: wait for it, or exit could cut it off)
                for (long last = -1, i = 0; i < 100; i++) {
                    SDL_Delay(50);
                    struct stat st;
                    long size = stat(shot_path, &st) == 0 ? (long)st.st_size : -1;
                    if (size > 0 && size == last) break;
                    last = size;
                }
                exit(0);
            }
#endif
        }
    }
    // play: hand the window to the game - fullscreen now, if that is the setting (the start screen always opens in a
    // window: ui_window_init and menu_apply_window_requests leave it windowed while g_start_screen is set)
    updater_shutdown();
    hd_stop(false);  // (the HD textures' scaling would take the GPU from the game: on again when this screen opens)
    if (root && root_cap) snprintf(root, root_cap, "%s", g_root.c_str());
    settings_save();
    xbox_layout_before_play();
    if (g_settings.fullscreen && !getenv("LARECOMP_WINDOW") && !getenv("LARECOMP_HIDDEN")) SDL_SetWindowFullscreen(win, true);
#ifdef __APPLE__
    ImGui_ImplMetal_Shutdown();
#else
    vk_imgui_backend_shutdown();
#endif
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev_ctx);
    g_start_screen = 0;
}

// ------------------------------------------------------------------ windowless --prepare (RecompLauncher setup step)
static std::string parent_dir_or_dot(const std::string &p) {
    size_t slash = p.find_last_of("/\\");
    return slash != std::string::npos ? p.substr(0, slash) : ".";
}

static bool resolve_prep_keys(const std::string &search_dir, const char *keys_path, const char *title_keys_path,
                              std::string &keys, std::string &tkeys) {
    std::string bad;
    keys = (keys_path && *keys_path) ? keys_path : find_keys(search_dir, &bad);
    if (keys.empty()) {
        fprintf(stderr, "%s\n",
                bad.empty() ? "prod.keys not found. Select your Switch prod.keys in Easy Setup or pass --keys=<path>."
                            : ("\"" + bad + "\" is not a valid prod.keys (missing header_key).").c_str());
        return false;
    }
    tkeys = (title_keys_path && *title_keys_path) ? title_keys_path : find_title_keys(search_dir, keys);
    return true;
}

static std::string dlc_stamp_for(const std::vector<std::string> &dlcs) {
    std::vector<std::string> sorted = dlcs;
    std::sort(sorted.begin(), sorted.end());
    std::string out;
    for (const auto &p : sorted) {
        struct stat sb;
        char line[1280];
        if (!stat(p.c_str(), &sb))
            snprintf(line, sizeof line, "%s|%llu|%llu\n", p.c_str(), (unsigned long long)sb.st_size,
                     (unsigned long long)sb.st_mtime);
        else
            snprintf(line, sizeof line, "%s|?|?\n", p.c_str());
        out += line;
    }
    return out;
}

static bool aoc_has_bins(const std::string &root) {
    DIR *d = opendir((root + "/aoc").c_str());
    if (!d) return false;
    bool found = false;
    while (struct dirent *e = readdir(d)) {
        size_t n = strlen(e->d_name);
        if (n > 4 && !strcmp(e->d_name + n - 4, ".bin")) {
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

static bool dlc_stamp_matches(const std::string &root, const std::vector<std::string> &dlcs) {
    if (dlcs.empty()) return true;
    if (!aoc_has_bins(root)) return false;
    FILE *f = fopen((root + "/aoc/.dlc_stamp").c_str(), "rb");
    if (!f) return false;
    std::string have;
    char buf[1024];
    size_t k;
    while ((k = fread(buf, 1, sizeof buf, f)) > 0) have.append(buf, k);
    fclose(f);
    return have == dlc_stamp_for(dlcs);
}

static void write_dlc_stamp(const std::string &root, const std::vector<std::string> &dlcs) {
    if (dlcs.empty()) return;
    mkdir((root + "/aoc").c_str(), 0755);
    FILE *f = fopen((root + "/aoc/.dlc_stamp").c_str(), "wb");
    if (!f) return;
    std::string stamp = dlc_stamp_for(dlcs);
    fwrite(stamp.data(), 1, stamp.size(), f);
    fclose(f);
}

static bool import_aoc_packages(const std::vector<std::string> &dlcs, const char *keys_path, const char *title_keys_path,
                                const char *game_path) {
    std::string search_dir = !dlcs.empty() ? parent_dir_or_dot(dlcs[0])
                                           : (game_path && *game_path ? parent_dir_or_dot(game_path) : ".");
    std::vector<std::string> nups = only_nups(dlcs), rest = only_nups(dlcs, false);  // (.nup DLC: no keys)
    std::string keys, tkeys, err;
    if (!rest.empty() && !resolve_prep_keys(search_dir, keys_path, title_keys_path, keys, tkeys)) return false;
    ensure_dir_for_root(g_root);
    for (auto *set : {&nups, &rest}) {
        if (!set->empty() && !import_packages(*set, keys, tkeys, err, true)) {
            fprintf(stderr, "%s\n", err.empty() ? "Failed to import DLC packages." : err.c_str());
            return false;
        }
    }
    write_dlc_stamp(g_root, dlcs);
    return true;
}

// A .nup game: the base game, its update and its DLC read from it by zaimport --nup, without keys, plus an update or
// DLC picked apart as a .nup. An .nsp / .xci update can't go over it (zaimport applies those to the base game's
// encrypted NCA, which a .nup doesn't have); DLC picked as .nsp / .xci are imported after it, with the keys.
static bool prepare_from_nup(const std::vector<std::string> &nups, const char *update_path,
                             const std::vector<std::string> &dlcs, const char *keys_path, const char *title_keys_path) {
    std::vector<std::string> pkgs = nups, other_dlcs = only_nups(dlcs, false);
    if (update_path && *update_path) {
        if (!is_nup(update_path)) {
            printf("wrong-input update An .nsp / .xci update can't be applied to a .nup game. Put the update in your "
                   ".nup (the NUP tool packs the base game, its update and DLC into one file), or choose the update as "
                   "a .nup.\n");
            fflush(stdout);
            return false;
        }
        pkgs.push_back(update_path);
    }
    for (const auto &d : only_nups(dlcs))
        if (std::find(pkgs.begin(), pkgs.end(), d) == pkgs.end()) pkgs.push_back(d);
    rt_remove_game_files(g_root.c_str());
    ensure_dir_for_root(g_root);
    printf("progress 0.05 Reading your .nup...\n");
    fflush(stdout);
    std::string err;
    if (!import_packages(pkgs, "", "", err)) {
        fprintf(stderr, "%s\n", err.empty() ? "Failed to read the .nup." : err.c_str());
        return false;
    }
    if (!other_dlcs.empty()) {
        printf("progress 0.15 Importing DLC packages...\n");
        fflush(stdout);
        if (!import_aoc_packages(other_dlcs, keys_path, title_keys_path, NULL)) return false;
    }
    write_dlc_stamp(g_root, dlcs);
    return true;
}

extern "C" int launcher_prepare(const char *root, const char *game_path, const char *update_path,
                                const char *const *dlc_paths, int dlc_count,
                                const char *keys_path, const char *title_keys_path) {
    g_root = root ? root : "extracted";
    settings_load();
    char foreign[160] = "";
    if (rt_game_files_foreign(g_root.c_str(), foreign, sizeof foreign)) {
        fprintf(stderr, "The data folder holds %s's files from another app; refusing to overwrite them.\n", foreign);
        return 1;
    }
    std::vector<std::string> dlcs;
    for (int i = 0; i < dlc_count; i++) {
        if (dlc_paths && dlc_paths[i] && *dlc_paths[i]) {
            std::string p = dlc_paths[i];
            if (std::find(dlcs.begin(), dlcs.end(), p) == dlcs.end()) dlcs.push_back(p);
        }
    }
    bool dlc_needed = !dlcs.empty() && !dlc_stamp_matches(g_root, dlcs);
    if (check_game_files(g_root).empty()) {
        if (dlc_needed) {
            printf("progress 0.05 Importing DLC packages...\n");
            fflush(stdout);
            if (!import_aoc_packages(dlcs, keys_path, title_keys_path, game_path)) return 1;
            if (prompts_wanted()) {
                printf("progress 0.94 Drawing controller button icons...\n");
                fflush(stdout);
                make_prompts(true);
            }
            printf("progress 1 Ready\n");
            fflush(stdout);
            return 0;
        }
        if (prompts_wanted()) {
            printf("progress 0.94 Drawing controller button icons...\n");
            fflush(stdout);
            make_prompts(true);
        }
        printf("progress 1 Already built\n");
        fflush(stdout);
        return 0;
    }
    bool copied_ready = check_copied_files(g_root).empty();
    g_prep_base = copied_ready ? 0.0 : 0.25;
    if (copied_ready) {
        if (dlc_needed) {
            printf("progress 0.05 Importing DLC packages...\n");
            fflush(stdout);
            if (!import_aoc_packages(dlcs, keys_path, title_keys_path, game_path)) return 1;
        }
    } else {
        if (!game_path || !*game_path) {
            fprintf(stderr, "No game path provided. Select your Pokémon Violet 4.0.0 copy or pass --game=<path>.\n");
            return 1;
        }
        printf("progress 0.01 Checking game files...\n");
        fflush(stdout);
        bool from_nup = false;
        if (is_dir(game_path)) {
            std::string exefs, romfs;
            bool unusable = false;
            find_game(game_path, 0, exefs, romfs, unusable);
            if (!exefs.empty() && !romfs.empty()) {
                if (!build_id_ok(exefs + "/main")) {
                    fprintf(stderr, "%s\n", build_id_detail(exefs + "/main").c_str());
                    return 1;
                }
                if (path_overlaps_dest(game_path, g_root.c_str()) || path_overlaps_dest(exefs.c_str(), g_root.c_str()) ||
                    path_overlaps_dest(romfs.c_str(), g_root.c_str())) {
                    fprintf(stderr, "Refusing to prepare: the source folder overlaps the data folder (%s).\n",
                            g_root.c_str());
                    return 1;
                }
                rt_remove_game_files(g_root.c_str());
                ensure_dir_for_root(g_root);
                printf("progress 0.05 Copying game files...\n");
                fflush(stdout);
                if (!romfs_copy_tree(exefs.c_str(), (g_root + "/exefs").c_str(), NULL) ||
                    !romfs_copy_tree(romfs.c_str(), (g_root + "/romfs").c_str(), NULL)) {
                    fprintf(stderr, "Failed to copy exefs/romfs into the data folder.\n");
                    return 1;
                }
                if (!dlcs.empty()) {
                    printf("progress 0.15 Importing DLC packages...\n");
                    fflush(stdout);
                    if (!import_aoc_packages(dlcs, keys_path, title_keys_path, game_path)) return 1;
                }
            } else {
                std::vector<std::string> pkgs;
                int compressed = 0;
                find_packages(game_path, 0, pkgs, compressed);
                if (pkgs.empty()) {
                    fprintf(stderr, "%s\n",
                            compressed ? "Your dump is compressed (.nsz / .xcz): decompress it to .nsp / .xci first."
                                       : "No Pokémon Violet or Scarlet game files (.nup, .nsp, .xci, or exefs+romfs) found in that folder.");
                    return 1;
                }
                std::vector<std::string> nups = only_nups(pkgs);
                if (path_overlaps_dest(game_path, g_root.c_str())) {
                    fprintf(stderr, "Refusing to prepare: the source folder overlaps the data folder (%s).\n",
                            g_root.c_str());
                    return 1;
                }
                if (!nups.empty()) {  // (a .nup there: the game from it, no keys; an .xci / .nsp beside it isn't used)
                    if (!prepare_from_nup(nups, update_path, dlcs, keys_path, title_keys_path)) return 1;
                    from_nup = true;
                } else {
                    for (const auto &d : dlcs) {
                        if (std::find(pkgs.begin(), pkgs.end(), d) == pkgs.end()) pkgs.push_back(d);
                    }
                    std::string keys, tkeys, err;
                    if (!resolve_prep_keys(game_path, keys_path, title_keys_path, keys, tkeys)) return 1;
                    rt_remove_game_files(g_root.c_str());
                    ensure_dir_for_root(g_root);
                    printf("progress 0.05 Importing game packages...\n");
                    fflush(stdout);
                    if (!import_packages(pkgs, keys, tkeys, err)) {
                        fprintf(stderr, "%s\n", err.empty() ? "Failed to import game packages." : err.c_str());
                        return 1;
                    }
                    write_dlc_stamp(g_root, dlcs);
                }
            }
        } else if (is_nup(game_path)) {  // (a .nup: unencrypted, so --keys / --title-keys aren't needed or read)
            if (!prepare_from_nup({game_path}, update_path, dlcs, keys_path, title_keys_path)) return 1;
            from_nup = true;
        } else {
            std::vector<std::string> pkgs = {game_path};
            if (update_path && *update_path) pkgs.push_back(update_path);
            for (const auto &d : dlcs) {
                if (std::find(pkgs.begin(), pkgs.end(), d) == pkgs.end()) pkgs.push_back(d);
            }
            std::string dir = parent_dir_or_dot(game_path);
            std::string keys, tkeys, err;
            if (!resolve_prep_keys(dir, keys_path, title_keys_path, keys, tkeys)) return 1;
            rt_remove_game_files(g_root.c_str());
            ensure_dir_for_root(g_root);
            printf("progress 0.05 Importing game packages...\n");
            fflush(stdout);
            if (!import_packages(pkgs, keys, tkeys, err)) {
                fprintf(stderr, "%s\n", err.empty() ? "Failed to import game packages." : err.c_str());
                return 1;
            }
            write_dlc_stamp(g_root, dlcs);
        }
        if (!build_id_ok(g_root + "/exefs/main")) {
            fprintf(stderr, "%s\n", build_id_detail(g_root + "/exefs/main").c_str());
            if (from_nup)  // (the launcher leaves --update out when the .nup holds one: the 4.0.0 one wasn't there)
                fprintf(stderr, "PokeV-Recomp needs the game updated to 4.0.0: put the 4.0.0 update in your .nup (the NUP "
                                "tool packs the base game, its update and DLC into one file), or choose the update as a "
                                ".nup.\n");
            return 1;
        }
    }
    printf("progress %.2f Building game code...\n", g_prep_base);
    fflush(stdout);
    g_prep_stdout_progress = true;
    bool built = build_game_code();
    g_prep_stdout_progress = false;
    if (!built) {
        fprintf(stderr, "%s\n", !g_fail_detail.empty() ? g_fail_detail.c_str() : "Failed to build game code.");
        return 1;
    }
    if (prompts_wanted()) {
        printf("progress 0.94 Drawing controller button icons...\n");
        fflush(stdout);
        make_prompts(true);
    }
    printf("progress 1 Ready\n");
    fflush(stdout);
    return 0;
}
