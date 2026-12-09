#include <SDL3/SDL_filesystem.h>  // (the render profile's folder - before <cpuid.h>: SDL.h's intrinsics clash with it)
#include <SDL3/SDL_stdinc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <math.h>
#include <wctype.h>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <cpuid.h>
#endif

#include "perfmon.h"
#include "settings.h"
#include "rt.h"
#include <time.h>
#include "platform.h"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static PerfStats g_stats;
static int g_mode = 0;   // 0 off, 1 fps, 2 full

// ---- Frametime history & lows
static float g_ring[PERF_HISTORY];
static uint64_t g_ring_at[PERF_HISTORY];
static int g_ring_n, g_ring_pos;

#define LOW_BINS 1024
#define LOW_SLICES 10
static uint16_t g_low_hist[LOW_SLICES][LOW_BINS];
static int g_low_cur;
static uint64_t g_low_t0;

// ---- Per-frame engine counter window (0.5s average, matching TotK Recomp)
static struct {
    uint64_t t0, frames;
    double replay, gpu, pipe, xlate, tex_up;
} g_win;

static char g_gpu_name_cfg[96];
static uint8_t g_gpu_luid_cfg[8];
static int g_gpu_luid_ok;
static float g_vram_total_cfg = -1;
static float g_vram_used_vk = -1;

static uint64_t now_ns(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    return (uint64_t)((double)cnt.QuadPart * 1e9 / (double)freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

void perfmon_set_gpu(const char *name, const uint8_t *luid, float vram_total_mb) {
    pthread_mutex_lock(&g_lock);
    if (name) snprintf(g_gpu_name_cfg, sizeof g_gpu_name_cfg, "%s", name);
    g_gpu_luid_ok = (luid != NULL);
    if (luid) memcpy(g_gpu_luid_cfg, luid, 8);
    g_vram_total_cfg = vram_total_mb > 0 ? vram_total_mb : -1;
    pthread_mutex_unlock(&g_lock);
}

void perfmon_set_vram_used(float vram_used_mb) {
    pthread_mutex_lock(&g_lock);
    g_vram_used_vk = vram_used_mb > 0 ? vram_used_mb : -1;
    if (g_vram_used_vk > 0 && g_stats.vram_used_mb <= 0)
        g_stats.vram_used_mb = g_vram_used_vk;
    pthread_mutex_unlock(&g_lock);
}

void perfmon_set_picture(uint32_t win_w, uint32_t win_h, uint32_t img_w, uint32_t img_h,
                         uint32_t scene_w, uint32_t scene_h, int scaler) {
    pthread_mutex_lock(&g_lock);
    g_stats.win_w = win_w;
    g_stats.win_h = win_h;
    g_stats.image_w = img_w;
    g_stats.image_h = img_h;
    g_stats.scene_w = scene_w;
    g_stats.scene_h = scene_h;
    g_stats.scaler = scaler;
    pthread_mutex_unlock(&g_lock);
}

void perfmon_frame_ex(uint64_t interval_ns, double replay_ms, double gpu_ms,
                      double pipe_ms, double xlate_ms, double tex_uploads) {
    if (!g_mode && !g_settings.show_fps) return;
    uint64_t now = now_ns();
    pthread_mutex_lock(&g_lock);
    if (interval_ns > 0) {
        float ms = (float)(interval_ns / 1e6);
        g_ring[g_ring_pos] = ms;
        g_ring_at[g_ring_pos] = now;
        g_ring_pos = (g_ring_pos + 1) % PERF_HISTORY;
        if (g_ring_n < PERF_HISTORY) g_ring_n++;

        if (now - g_low_t0 >= 1000000000ull) {
            g_low_cur = (g_low_cur + 1) % LOW_SLICES;
            memset(g_low_hist[g_low_cur], 0, sizeof g_low_hist[0]);
            g_low_t0 = now;
        }
        uint64_t bin = interval_ns / 250000ull;
        uint16_t *h = &g_low_hist[g_low_cur][bin < LOW_BINS ? bin : LOW_BINS - 1];
        if (*h < 65535) (*h)++;
    }
    if (!g_win.t0) g_win.t0 = now;
    g_win.frames++;
    if (replay_ms >= 0) g_win.replay += replay_ms;
    if (gpu_ms >= 0) g_win.gpu += gpu_ms;
    if (pipe_ms >= 0) g_win.pipe += pipe_ms;
    if (xlate_ms >= 0) g_win.xlate += xlate_ms;
    if (tex_uploads >= 0) g_win.tex_up += tex_uploads;
    pthread_mutex_unlock(&g_lock);
}

void perfmon_frame(uint64_t interval_ns) {
    perfmon_frame_ex(interval_ns, -1, -1, -1, -1, -1);
}

static void frames_summary(PerfStats *s, uint64_t now) {
    double sum = 0, mx = 0;
    int n = 0;
    for (int i = 0; i < g_ring_n; i++) {
        int k = (g_ring_pos - 1 - i + PERF_HISTORY) % PERF_HISTORY;
        if (now - g_ring_at[k] > 1000000000ull) break;  // last 1 second
        sum += g_ring[k];
        if (g_ring[k] > mx) mx = g_ring[k];
        n++;
    }
    s->fps = n && sum > 0 ? (float)(n * 1000.0 / sum) : 0;
    s->frame_ms_avg = n ? (float)(sum / n) : 0;
    s->frame_ms_max = (float)mx;
    for (int i = 0; i < PERF_HISTORY; i++) {
        int age = PERF_HISTORY - 1 - i;
        s->frame_ms[i] = age < g_ring_n ? g_ring[(g_ring_pos - 1 - age + 2 * PERF_HISTORY) % PERF_HISTORY] : 0;
    }
}

static void lows_summary(PerfStats *s) {
    uint32_t total = 0;
    for (int k = 0; k < LOW_SLICES; k++)
        for (int b = 0; b < LOW_BINS; b++) total += g_low_hist[k][b];
    s->low1_fps = s->low01_fps = -1;
    if (total < 60) return;
    uint32_t cut1 = (total + 99) / 100, cut01 = (total + 999) / 1000, acc = 0;
    for (int b = LOW_BINS - 1; b >= 0 && s->low1_fps < 0; b--) {
        for (int k = 0; k < LOW_SLICES; k++) acc += g_low_hist[k][b];
        float fps = 1000.0f / ((b + 1) * 0.25f);
        if (s->low01_fps < 0 && acc >= cut01) s->low01_fps = fps;
        if (acc >= cut1) s->low1_fps = fps;
    }
}

static void counters_summary(PerfStats *s, uint64_t now) {
    if (now - g_win.t0 < 500000000ull) return;
    lows_summary(s);
    if (g_win.t0 && g_win.frames) {
        double n = (double)g_win.frames;
        s->replay_ms = (float)(g_win.replay / n);
        s->gpu_ms = g_win.gpu > 0 ? (float)(g_win.gpu / n) : -1;
        s->pipe_wait_ms = (float)(g_win.pipe / n);
        s->xlate_ms = (float)(g_win.xlate / n);
        s->tex_uploads = (float)(g_win.tex_up / n);
    }
    g_win.t0 = now;
    g_win.frames = 0;
    g_win.replay = g_win.gpu = g_win.pipe = g_win.xlate = g_win.tex_up = 0;
}

#ifdef _WIN32
// ---- NVML (NVIDIA Dynamic Loader)
typedef struct { unsigned gpu, memory; } NvmlUtil;
typedef struct { unsigned long long total, free, used; } NvmlMem;
static struct {
    int tried, ok;
    HMODULE lib;
    void *dev;
    int (*util)(void *, NvmlUtil *);
    int (*temp)(void *, int, unsigned *);
    int (*mem)(void *, NvmlMem *);
    int (*power)(void *, unsigned *);
    int (*clock)(void *, int, unsigned *);
} nv;

static void nvml_open(const char *hint) {
    nv.tried = 1;
    nv.lib = LoadLibraryA("nvml.dll");
    if (!nv.lib) nv.lib = LoadLibraryA("C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll");
    if (!nv.lib) return;

    int (*init)(void) = (int (*)(void))GetProcAddress(nv.lib, "nvmlInit_v2");
    int (*count)(unsigned *) = (int (*)(unsigned *))GetProcAddress(nv.lib, "nvmlDeviceGetCount_v2");
    int (*handle)(unsigned, void **) = (int (*)(unsigned, void **))GetProcAddress(nv.lib, "nvmlDeviceGetHandleByIndex_v2");
    int (*name)(void *, char *, unsigned) = (int (*)(void *, char *, unsigned))GetProcAddress(nv.lib, "nvmlDeviceGetName");
    nv.util = (int (*)(void *, NvmlUtil *))GetProcAddress(nv.lib, "nvmlDeviceGetUtilizationRates");
    nv.temp = (int (*)(void *, int, unsigned *))GetProcAddress(nv.lib, "nvmlDeviceGetTemperature");
    nv.mem = (int (*)(void *, NvmlMem *))GetProcAddress(nv.lib, "nvmlDeviceGetMemoryInfo");
    nv.power = (int (*)(void *, unsigned *))GetProcAddress(nv.lib, "nvmlDeviceGetPowerUsage");
    nv.clock = (int (*)(void *, int, unsigned *))GetProcAddress(nv.lib, "nvmlDeviceGetClockInfo");

    if (!init || !count || !handle || init() != 0) return;
    unsigned n = 0;
    if (count(&n) != 0 || !n) return;
    for (unsigned i = 0; i < n && !nv.dev; i++) {
        void *d = NULL;
        char nm[96] = "";
        if (handle(i, &d) != 0 || !name || name(d, nm, sizeof nm) != 0 || !nm[0]) continue;
        if (hint && hint[0] && (strstr(hint, nm) || strstr(nm, hint))) nv.dev = d;
    }
    nv.ok = nv.dev != NULL;
}

static void nvml_sample(PerfStats *s) {
    if (!nv.ok) return;
    NvmlUtil u;
    NvmlMem m;
    unsigned v;
    if (s->gpu_pct < 0 && nv.util && nv.util(nv.dev, &u) == 0) s->gpu_pct = (float)u.gpu;
    if (nv.mem && nv.mem(nv.dev, &m) == 0) {
        if (s->vram_used_mb < 0) s->vram_used_mb = (float)(m.used >> 20);
        s->vram_total_mb = (float)(m.total >> 20);
    }
    if (nv.temp && nv.temp(nv.dev, 0, &v) == 0) s->gpu_temp_c = (float)v;
    if (nv.power && nv.power(nv.dev, &v) == 0) s->gpu_power_w = v / 1000.0f;
    if (nv.clock && nv.clock(nv.dev, 0, &v) == 0) s->gpu_clock_mhz = (float)v;
}

// ---- PDH Array GPU & Thermal Query (Exact TotK Recomp implementation for Intel Arc / AMD / NVIDIA)
typedef PDH_STATUS(WINAPI *PdhOpenQueryW_t)(LPCWSTR, DWORD_PTR, PDH_HQUERY *);
typedef PDH_STATUS(WINAPI *PdhAddEnglishCounterW_t)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER *);
typedef PDH_STATUS(WINAPI *PdhCollectQueryData_t)(PDH_HQUERY);
typedef PDH_STATUS(WINAPI *PdhGetFormattedCounterArrayW_t)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_W);
typedef PDH_STATUS(WINAPI *PdhCloseQuery_t)(PDH_HQUERY);

static struct {
    int tried;
    HMODULE lib;
    PdhOpenQueryW_t open;
    PdhAddEnglishCounterW_t add;
    PdhCollectQueryData_t collect;
    PdhGetFormattedCounterArrayW_t get;
    PdhCloseQuery_t close;
    PDH_HQUERY q_gpu, q_thermal;
    PDH_HCOUNTER c_gpu_util, c_gpu_mem, c_thermal;
    wchar_t luid[40];
} pdh;

static void pdh_init(const uint8_t *gpu_luid) {
    pdh.tried = 1;
    pdh.lib = LoadLibraryA("pdh.dll");
    if (!pdh.lib) return;
    pdh.open = (PdhOpenQueryW_t)(void *)GetProcAddress(pdh.lib, "PdhOpenQueryW");
    pdh.add = (PdhAddEnglishCounterW_t)(void *)GetProcAddress(pdh.lib, "PdhAddEnglishCounterW");
    pdh.collect = (PdhCollectQueryData_t)(void *)GetProcAddress(pdh.lib, "PdhCollectQueryData");
    pdh.get = (PdhGetFormattedCounterArrayW_t)(void *)GetProcAddress(pdh.lib, "PdhGetFormattedCounterArrayW");
    pdh.close = (PdhCloseQuery_t)(void *)GetProcAddress(pdh.lib, "PdhCloseQuery");
    if (!pdh.open || !pdh.add || !pdh.collect || !pdh.get || !pdh.close) return;

    pdh.luid[0] = 0;
    if (gpu_luid) {
        uint32_t lo, hi;
        memcpy(&lo, gpu_luid, 4);
        memcpy(&hi, gpu_luid + 4, 4);
        swprintf(pdh.luid, sizeof pdh.luid / sizeof *pdh.luid, L"luid_0x%08x_0x%08x", hi, lo);
    }
    if (pdh.open(NULL, 0, &pdh.q_gpu) == ERROR_SUCCESS) {
        if (pdh.add(pdh.q_gpu, L"\\GPU Engine(*)\\Utilization Percentage", 0, &pdh.c_gpu_util) != ERROR_SUCCESS)
            pdh.c_gpu_util = NULL;
        if (pdh.add(pdh.q_gpu, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &pdh.c_gpu_mem) != ERROR_SUCCESS)
            pdh.c_gpu_mem = NULL;
        pdh.collect(pdh.q_gpu);
    }
    if (pdh.open(NULL, 0, &pdh.q_thermal) == ERROR_SUCCESS) {
        if (pdh.add(pdh.q_thermal, L"\\Thermal Zone Information(*)\\Temperature", 0, &pdh.c_thermal) != ERROR_SUCCESS)
            pdh.c_thermal = NULL;
        pdh.collect(pdh.q_thermal);
    }
}

static PDH_FMT_COUNTERVALUE_ITEM_W *pdh_items(PDH_HCOUNTER c, DWORD *count) {
    DWORD size = 0;
    *count = 0;
    if (!c || pdh.get(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, count, NULL) != PDH_MORE_DATA || !size) return NULL;
    PDH_FMT_COUNTERVALUE_ITEM_W *items = (PDH_FMT_COUNTERVALUE_ITEM_W *)malloc(size);
    if (items && pdh.get(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, count, items) == ERROR_SUCCESS) return items;
    free(items);
    *count = 0;
    return NULL;
}

static void inst_luid(const wchar_t *name, wchar_t *out) {
    const wchar_t *p = wcsstr(name, L"luid_");
    size_t n = 0;
    while (p && p[n] && n < 26 && n < 39) out[n] = (wchar_t)towlower(p[n]), n++;
    out[n] = 0;
}

static void pdh_sample_gpu(float *load_pct, float *vram_used_mb) {
    *load_pct = *vram_used_mb = -1;
    if (!pdh.q_gpu || pdh.collect(pdh.q_gpu) != ERROR_SUCCESS) return;
    enum { TYPES = 32 };
    struct { wchar_t luid[40], type[32]; double sum; } t[TYPES];
    int nt = 0;
    DWORD n = 0;
    PDH_FMT_COUNTERVALUE_ITEM_W *it = pdh_items(pdh.c_gpu_util, &n);
    for (DWORD i = 0; it && i < n; i++) {
        if (it[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA) continue;
        wchar_t lu[40];
        inst_luid(it[i].szName, lu);
        if (pdh.luid[0] && wcscmp(lu, pdh.luid)) continue;
        const wchar_t *ty = wcsstr(it[i].szName, L"engtype_");
        ty = ty ? ty + 8 : L"";
        int k = 0;
        while (k < nt && (wcscmp(t[k].luid, lu) || wcsncmp(t[k].type, ty, 31))) k++;
        if (k == nt) {
            if (nt == TYPES) continue;
            wcscpy(t[k].luid, lu);
            wcsncpy(t[k].type, ty, 31);
            t[k].type[31] = 0;
            t[k].sum = 0;
            nt++;
        }
        t[k].sum += it[i].FmtValue.doubleValue;
    }
    free(it);
    for (int k = 0; k < nt; k++)
        if (t[k].sum > *load_pct) *load_pct = (float)(t[k].sum > 100 ? 100 : t[k].sum);

    it = pdh_items(pdh.c_gpu_mem, &n);
    double sum = 0, best = -1;
    for (DWORD i = 0; it && i < n; i++) {
        if (it[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA) continue;
        wchar_t lu[40];
        inst_luid(it[i].szName, lu);
        if (pdh.luid[0] ? !wcscmp(lu, pdh.luid) : 0) sum += it[i].FmtValue.doubleValue;
        if (it[i].FmtValue.doubleValue > best) best = it[i].FmtValue.doubleValue;
    }
    if (it && (pdh.luid[0] ? sum > 0 : best >= 0))
        *vram_used_mb = (float)((pdh.luid[0] ? sum : best) / 1048576.0);
    free(it);
}

static void pdh_sample_thermal(float *temp_c) {
    *temp_c = -1;
    DWORD n = 0;
    PDH_FMT_COUNTERVALUE_ITEM_W *it;
    if (pdh.q_thermal && pdh.collect(pdh.q_thermal) == ERROR_SUCCESS && (it = pdh_items(pdh.c_thermal, &n))) {
        for (DWORD i = 0; i < n; i++) {
            double c = it[i].FmtValue.doubleValue - 273.15;
            if (it[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA && c > *temp_c && c < 150) *temp_c = (float)c;
        }
        free(it);
    }
}

static uint64_t ft64(FILETIME ft) { return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; }
#endif

static struct {
    int want, alive;
    pthread_t thread;
} g_smp;
static int g_log_on = -1;  // (the "[pc]" log line: -1 not decided yet; perfmon_log_frame)

static void machine_clear(PerfStats *s) {
    s->cpu_total_pct = s->cpu_game_pct = s->cpu_temp_c = -1;
    s->ram_used_mb = s->ram_total_mb = s->ram_game_mb = -1;
    s->gpu_pct = s->gpu_temp_c = s->gpu_power_w = s->gpu_clock_mhz = s->vram_used_mb = s->vram_total_mb = -1;
}

static void *sampler_thread(void *arg) {
    { extern void plat_thread_name(const char *); plat_thread_name("perf sampler"); }  // (the "[pc]" log line's busiest threads)
    (void)arg;
#ifdef _WIN32
    uint64_t last_idle = 0, last_kern = 0, last_user = 0, last_proc = 0;
    pthread_mutex_lock(&g_lock);
    char gpu_name[96];
    snprintf(gpu_name, sizeof gpu_name, "%s", g_gpu_name_cfg);
    uint8_t luid[8];
    int have_luid = g_gpu_luid_ok;
    memcpy(luid, g_gpu_luid_cfg, 8);
    pthread_mutex_unlock(&g_lock);

    if (!nv.tried) nvml_open(gpu_name);
    if (!pdh.tried) pdh_init(have_luid ? luid : NULL);

    char cpu_brand[64] = "CPU";
    unsigned r[12], top = __get_cpuid_max(0x80000000, NULL);
    if (top >= 0x80000004) {
        for (unsigned i = 0; i < 3; i++) __get_cpuid(0x80000002 + i, &r[4 * i], &r[4 * i + 1], &r[4 * i + 2], &r[4 * i + 3]);
        char brand[49] = {0};
        memcpy(brand, r, 48);
        char *p = brand;
        while (*p == ' ') p++;
        snprintf(cpu_brand, sizeof cpu_brand, "%s", p);
    }
#endif

    while (1) {
        pthread_mutex_lock(&g_lock);
        if (!g_smp.want) {
            g_smp.alive = 0;
            pthread_mutex_unlock(&g_lock);
            break;
        }
        pthread_mutex_unlock(&g_lock);

#ifdef _WIN32
        PerfStats cur;
        memset(&cur, 0, sizeof cur);
        machine_clear(&cur);
        snprintf(cur.cpu_name, sizeof cur.cpu_name, "%s", cpu_brand);

        FILETIME idle, kern, user, cr, ex, pk, pu;
        if (GetSystemTimes(&idle, &kern, &user) && GetProcessTimes(GetCurrentProcess(), &cr, &ex, &pk, &pu)) {
            uint64_t i = ft64(idle), k = ft64(kern), u = ft64(user), p = ft64(pk) + ft64(pu);
            uint64_t total = (k - last_kern) + (u - last_user);
            if (last_kern && total) {
                cur.cpu_total_pct = 100.0f * (float)(total - (i - last_idle)) / (float)total;
                cur.cpu_game_pct = 100.0f * (float)(p - last_proc) / (float)total;
                if (cur.cpu_total_pct > 100.0f) cur.cpu_total_pct = 100.0f;
                if (cur.cpu_game_pct > 100.0f) cur.cpu_game_pct = 100.0f;
            }
            last_idle = i; last_kern = k; last_user = u; last_proc = p;
        }
        pdh_sample_thermal(&cur.cpu_temp_c);

        MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
        if (GlobalMemoryStatusEx(&ms)) {
            cur.ram_total_mb = (float)(ms.ullTotalPhys >> 20);
            cur.ram_used_mb = (float)((ms.ullTotalPhys - ms.ullAvailPhys) >> 20);
        }
        PROCESS_MEMORY_COUNTERS pmc;
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) {
            cur.ram_game_mb = (float)(pmc.WorkingSetSize >> 20);
        }

        pdh_sample_gpu(&cur.gpu_pct, &cur.vram_used_mb);
        cur.vram_total_mb = g_vram_total_cfg;
        snprintf(cur.gpu_name, sizeof cur.gpu_name, "%s", g_gpu_name_cfg);
        nvml_sample(&cur);

        pthread_mutex_lock(&g_lock);
        if (cur.vram_used_mb <= 0 && g_vram_used_vk > 0)
            cur.vram_used_mb = g_vram_used_vk;
        memcpy(g_stats.cpu_name, cur.cpu_name, sizeof g_stats.cpu_name);
        memcpy(g_stats.gpu_name, cur.gpu_name, sizeof g_stats.gpu_name);
        g_stats.cpu_total_pct = cur.cpu_total_pct;
        g_stats.cpu_game_pct = cur.cpu_game_pct;
        g_stats.cpu_temp_c = cur.cpu_temp_c;
        g_stats.ram_used_mb = cur.ram_used_mb;
        g_stats.ram_total_mb = cur.ram_total_mb;
        g_stats.ram_game_mb = cur.ram_game_mb;
        g_stats.gpu_pct = cur.gpu_pct;
        g_stats.gpu_temp_c = cur.gpu_temp_c;
        g_stats.gpu_power_w = cur.gpu_power_w;
        g_stats.gpu_clock_mhz = cur.gpu_clock_mhz;
        g_stats.vram_used_mb = cur.vram_used_mb;
        g_stats.vram_total_mb = cur.vram_total_mb;
        pthread_mutex_unlock(&g_lock);
#endif

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        // 500ms with the full overlay on; 5 s when only the "[pc]" log line reads it (its averages are over the 5 s)
        long wait_ms = g_mode == 2 ? 500 : 5000;
        ts.tv_sec += wait_ms / 1000;
        ts.tv_nsec += (wait_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&g_lock);
        if (g_smp.want) pthread_cond_timedwait(&g_cv, &g_lock, &ts);
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

void perfmon_mode(int mode) {
    pthread_mutex_lock(&g_lock);
    g_mode = mode;
    if (mode == 2) {
        g_smp.want = 1;
        if (!g_smp.alive) {
            machine_clear(&g_stats);
            g_smp.alive = (pthread_create(&g_smp.thread, NULL, sampler_thread, NULL) == 0);
            if (g_smp.alive) pthread_detach(g_smp.thread);
        }
    } else {
        g_smp.want = g_log_on > 0;  // (the "[pc]" log line keeps the sampler)
        pthread_cond_signal(&g_cv);
    }
    if (!mode) {
        g_ring_n = g_ring_pos = 0;
        memset(g_low_hist, 0, sizeof g_low_hist);
        g_low_t0 = 0;
        memset(&g_win, 0, sizeof g_win);
    }
    pthread_mutex_unlock(&g_lock);
}

int perfmon_get_mode(void) {
    return g_mode;
}

void perfmon_cycle_mode(void) {
    int next = (g_mode + 1) % 3;
    perfmon_mode(next);
}

void perfmon_snapshot(PerfStats *out) {
    uint64_t now = now_ns();
    pthread_mutex_lock(&g_lock);
    frames_summary(&g_stats, now);
    counters_summary(&g_stats, now);
    *out = g_stats;
    pthread_mutex_unlock(&g_lock);
}

// ---- The "[pc]" log line: every 10 s of play (LARECOMP_PC_LOG=<seconds>; 0: off), what a session's log needs to
// find where it lost frames: the fps with its 1% low and worst frame, the time per frame the GPU, the render thread and
// the game's presenting thread spent (which one held the frame back), the machine (CPU / RAM / GPU load, heat, power,
// clocks, video memory: the overlay's sampler, kept running at a 5 s pace for this) and where the camera was (the
// lighting pass's camera position, world units; perfmon_set_camera).
static float g_cam[3];
static uint64_t g_cam_frame;
void perfmon_set_camera(const float *pos, uint64_t frame) {
    memcpy(g_cam, pos, sizeof g_cam);  // (render thread; read once per 10 s on the game thread: a torn read is harmless)
    __atomic_store_n(&g_cam_frame, frame, __ATOMIC_RELEASE);
}

static int cmp_float_desc(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? 1 : x > y ? -1 : 0;
}

// ---- The "[slow]" line's busy threads (LARECOMP_PC_THREADS=1): the CPU time each thread of a set (made at every
// "[pc]" line) used in the frame, sampled at every present (~40 threads, ~40 us a frame; slowframe.c asks for the text
// of a slow one). Off by default: that's a system call per thread every frame. Where plat_threads_cpu has nothing
// (Linux, macOS: a stub) or it's off, the line says "threads -".
enum { FT_MAX = 64 };
typedef struct { void *h; uint64_t prev; char label[48]; } FtThread;
static FtThread g_ft[FT_MAX];
static int g_ft_n;
static bool g_ft_skip;  // (a sample was skipped: the next one only starts the frame again)
// (the set is rebuilt on the "perf line" thread with no lock held - its labels take the kernel's locks, its handles
// are opened one by one - and swapped in under g_ft_mu, which the frame's thread only tries: busy, that frame's
// sample is skipped rather than waited for)
static pthread_mutex_t g_ft_mu = PTHREAD_MUTEX_INITIALIZER;
static bool pc_threads_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_PC_THREADS"); on = e && atoi(e) != 0; }
    return on;
}
void perfmon_slow_threads(char *out, size_t n) {
    if (out && n) snprintf(out, n, "-");
    if (!pc_threads_on()) return;
    struct { int i; double ms; } top[4];
    int nt = 0;
    if (pthread_mutex_trylock(&g_ft_mu)) { g_ft_skip = true; return; }
    if (!g_ft_n) { pthread_mutex_unlock(&g_ft_mu); return; }  // (none yet, or none on this system: "-")
    bool restart = g_ft_skip;
    g_ft_skip = false;
    for (int i = 0; i < g_ft_n; i++) {
        uint64_t c = plat_thread_open_cpu_ns(g_ft[i].h);
        double ms = c >= g_ft[i].prev ? (c - g_ft[i].prev) / 1e6 : 0;
        g_ft[i].prev = c;
        if (!out || restart || ms < 1) continue;
        int at = nt;
        while (at > 0 && top[at - 1].ms < ms) at--;
        if (at >= 4) continue;
        if (nt < 4) nt++;
        memmove(&top[at + 1], &top[at], (size_t)(nt - 1 - at) * sizeof *top);
        top[at].i = i, top[at].ms = ms;
    }
    if (out && !restart) {
        out[0] = 0;
        size_t len = 0;
        for (int k = 0; k < nt && len < n; k++) {
            int w = snprintf(out + len, n - len, "%s%s %.0f", k ? ", " : "", g_ft[top[k].i].label, top[k].ms);
            if (w > 0) len += (size_t)w;
        }
    }
    pthread_mutex_unlock(&g_ft_mu);
}
// (the "perf line" thread) the set the frames sample from now on: nft's n entries, built with no lock held. Only the
// swap is under g_ft_mu; the old set's handles are closed after it.
static void ft_swap(FtThread *nft, int n) {
    static FtThread old[FT_MAX];
    pthread_mutex_lock(&g_ft_mu);
    int nold = g_ft_n;
    memcpy(old, g_ft, (size_t)nold * sizeof *old);
    memcpy(g_ft, nft, (size_t)n * sizeof *nft);
    g_ft_n = n;
    g_ft_skip = true;  // (the new set's start times were read before the swap: its first frame isn't one)
    pthread_mutex_unlock(&g_ft_mu);
    for (int i = 0; i < nold; i++) plat_thread_close(old[i].h);
}

#ifdef PERFMON_TEST  // (tools/test_perfmon_threads.c: a set of its own, and the lock to hold)
void perfmon_test_ft_set(void *const *h, const char *const *labels, int n) {
    static FtThread t[FT_MAX];
    for (int i = 0; i < n; i++) {
        t[i].h = h[i], t[i].prev = plat_thread_open_cpu_ns(h[i]);
        snprintf(t[i].label, sizeof t[i].label, "%s", labels[i]);
    }
    ft_swap(t, n);
}
pthread_mutex_t *perfmon_test_ft_mu(void) { return &g_ft_mu; }
#endif

// a game thread's waits per frame as " +wait 4.8 (address 3.1, render queue 1.2)": the total and its two longest kinds
// (kernel.h KW_*); "" for a thread that is not the game's (wait < 0) or hardly waited
enum { KWN = 7 };
static const char *const kw_name[KWN] = {"lock", "condvar", "address", "handles", "sleep", "render queue", "pacing"};
static void wait_text(char *buf, size_t sz, double wait, const double *wk) {
    buf[0] = 0;
    if (wait < 0.1) return;
    int k1 = 0, k2 = -1;
    for (int k = 1; k < KWN; k++) if (wk[k] > wk[k1]) k1 = k;
    for (int k = 0; k < KWN; k++) if (k != k1 && (k2 < 0 || wk[k] > wk[k2])) k2 = k;
    if (k2 >= 0 && wk[k2] >= 0.1) snprintf(buf, sz, " +wait %.1f (%s %.1f, %s %.1f)", wait, kw_name[k1], wk[k1], kw_name[k2], wk[k2]);
    else snprintf(buf, sz, " +wait %.1f (%s)", wait, kw_name[k1]);
}

// The "[pc]" line's own work, on a thread of its own ("perf line"): every 10 s it snapshots every thread of the system
// (plat_threads_cpu: CreateToolhelp32Snapshot, then each of the game's ~150 opened), reads the game's thread labels
// and waits, may start a profile, and writes the line. On the frame's own thread (vk_frame_end) that cost a frame its
// vsync every 10 s: at 30 fps on a 60 Hz display, an image shown for 50 ms and the next for 17 - a still character's
// frame-time graph never flat (2026-12-01; gone with LARECOMP_PC_LOG=0). The frame's thread now only notes its frame
// times and hands them over (a line still being written when the next is due: that one is left out).
typedef struct {
    double t, target_fps, span;
    uint64_t gpu_ns, render_ns, game_ns, now, gpu0, ren0, game0;
    int nf;
    float ft[4096];
} PcJob;
// The vertex cache's state for the line (vulkan/exec.c vk_vcache_stats, set when the Vulkan backend loads; NULL on
// Metal - a weak reference instead didn't link on macOS)
void (*perfmon_vcache_stats)(char *out, size_t n, int frames);
bool (*perfmon_lat_summary)(char *out, size_t n);  // (the Vulkan backend's controller latency: device.c vk_lat_summary; NULL on Metal)
static void pc_line(PcJob *J) {
    double t = J->t, target_fps = J->target_fps, span = J->span;
    uint64_t gpu_ns = J->gpu_ns, render_ns = J->render_ns, game_ns = J->game_ns, now = J->now;
    uint64_t gpu0 = J->gpu0, ren0 = J->ren0, game0 = J->game0;
    int nf = J->nf;
    float *ft = J->ft;
    (void)now;
    static uint64_t cam_seen;
#ifdef _WIN32
    static uint64_t idle0, kern0, user0, proc0;
#endif
    double frame_ms = span * 1000.0 / nf;
    qsort(ft, (size_t)nf, sizeof *ft, cmp_float_desc);
    float worst = ft[0], p99 = ft[nf / 100];  // (the 1% low: the frame time 1% of frames were slower than)
    double g = gpu_ns >= gpu0 ? (gpu_ns - gpu0) / 1e6 / nf : -1;
    double r = render_ns >= ren0 ? (render_ns - ren0) / 1e6 / nf : -1;
    double m = game_ns >= game0 ? (game_ns - game0) / 1e6 / nf : -1;
    double fps = nf / span;
    float median = ft[nf / 2];
    int hitches = 0;  // (frames over 50 ms: the "[slow]" lines' threshold)
    while (hitches < nf && ft[hitches] > 50.0f) hitches++;
    // the busiest threads: each thread's CPU time since the last line, per frame (plat_threads_cpu), named by
    // kernel_thread_label (the game's) or plat_thread_name (ours)
    enum { MAXT = 512, TOP = 5 };
    extern bool kernel_thread_label(uint32_t tid, char *out, size_t n);
    static PlatThreadCpu tprev[MAXT], tcur[MAXT];
    static int ntprev;
    int ntcur = plat_threads_cpu(tcur, MAXT);
    // a game thread's time blocked per frame since the last line, by kind (kernel_thread_waits; kernel.h KW_*)
    extern bool kernel_thread_waits(uint32_t tid, uint64_t out[KWN]);
    static struct { uint32_t tid; uint64_t w[KWN]; } wprev[MAXT], wcur[MAXT];
    static int nwprev;
    int nwcur = 0;
    for (int i = 0; i < ntcur && nwcur < MAXT; i++)
        if (kernel_thread_waits(tcur[i].tid, wcur[nwcur].w)) wcur[nwcur++].tid = tcur[i].tid;
    struct { uint32_t tid; double ms; const char *name; double wait, wk[KWN]; } top[TOP];
    int ntop = 0;
    for (int i = 0; i < ntcur; i++) {
        double d = -1;
        for (int k = 0; k < ntprev; k++)
            if (tprev[k].tid == tcur[i].tid) { d = tcur[i].cpu_ns >= tprev[k].cpu_ns ? (tcur[i].cpu_ns - tprev[k].cpu_ns) / 1e6 / nf : -1; break; }
        if (d < 0.2) continue;  // (new since the last line, or idle)
        int at = ntop;
        while (at > 0 && top[at - 1].ms < d) at--;
        if (at >= TOP) continue;
        if (ntop < TOP) ntop++;
        memmove(&top[at + 1], &top[at], (size_t)(ntop - 1 - at) * sizeof *top);
        top[at].tid = tcur[i].tid, top[at].ms = d, top[at].name = tcur[i].name, top[at].wait = -1;
    }
    for (int i = 0; i < ntop; i++)
        for (int c = 0; c < nwcur; c++) {
            if (wcur[c].tid != top[i].tid) continue;
            for (int p = 0; p < nwprev; p++) {
                if (wprev[p].tid != top[i].tid) continue;
                top[i].wait = 0;
                for (int k = 0; k < KWN; k++) {
                    top[i].wk[k] = wcur[c].w[k] >= wprev[p].w[k] ? (wcur[c].w[k] - wprev[p].w[k]) / 1e6 / nf : 0;
                    top[i].wait += top[i].wk[k];
                }
                break;
            }
            break;
        }
    memcpy(wprev, wcur, (size_t)nwcur * sizeof *wcur);
    nwprev = nwcur;
    char thr[900] = "", *tw = thr;
    size_t tleft = sizeof thr;
    for (int i = 0; i < ntop; i++) {
        char lab[64];
        if (!kernel_thread_label(top[i].tid, lab, sizeof lab))
            snprintf(lab, sizeof lab, "%s", top[i].name[0] ? top[i].name : "other");
        char wt[96];
        wait_text(wt, sizeof wt, top[i].wait, top[i].wk);
        int k = snprintf(tw, tleft, "%s%s %.1f%s", i ? ", " : "", lab, top[i].ms, wt);
        if (k > 0 && (size_t)k < tleft) tw += k, tleft -= (size_t)k;
    }
    // the threads the "[slow]" line samples every frame (perfmon_slow_threads): the game's, ours that have a name, and
    // any other that worked since the last line - kept open until the next line
    if (pc_threads_on()) {
        static FtThread nft[FT_MAX];
        int nn = 0;
        for (int i = 0; i < ntcur && nn < FT_MAX; i++) {
            double d = -1;
            for (int k = 0; k < ntprev; k++)
                if (tprev[k].tid == tcur[i].tid) { d = tcur[i].cpu_ns >= tprev[k].cpu_ns ? (tcur[i].cpu_ns - tprev[k].cpu_ns) / 1e6 / nf : 0; break; }
            char lab[48];
            bool game = kernel_thread_label(tcur[i].tid, lab, sizeof lab);
            if (!game && !tcur[i].name[0] && d < 0.2) continue;
            if (!game) snprintf(lab, sizeof lab, "%s", tcur[i].name[0] ? tcur[i].name : "other");
            if (!strcmp(lab, "perf sampler") || !strcmp(lab, "perf line")) continue;
            void *h = plat_thread_open(tcur[i].tid);
            if (!h) continue;
            nft[nn].h = h, nft[nn].prev = plat_thread_open_cpu_ns(h);
            snprintf(nft[nn].label, sizeof nft[nn].label, "%s", lab);
            nn++;
        }
        ft_swap(nft, nn);
    }
    memcpy(tprev, tcur, (size_t)ntcur * sizeof *tcur);
    ntprev = ntcur;
    // what held the frame back, from the median frame (a few hitches don't move it: they are counted apart): none when
    // the fps is at its target; "hitches" when the median frame is on time; else whichever of the GPU and the busiest
    // thread was busy for most of the median frame, or, neither near it, waits (threads handing work to each other)
    char lim[200] = "none (at target)";
    if (fps < target_fps * 0.97) {
        double target_ms = 1000.0 / target_fps;
        if (median <= target_ms * 1.05) snprintf(lim, sizeof lim, "hitches");
        else {
            double busy = g;
            const char *who = "GPU";
            char lab[64];
            if (ntop && top[0].ms > busy) {
                busy = top[0].ms;
                if (!kernel_thread_label(top[0].tid, lab, sizeof lab)) snprintf(lab, sizeof lab, "%s", top[0].name[0] ? top[0].name : "other");
                who = lab;
            }
            if (busy >= median * 0.8) snprintf(lim, sizeof lim, "%s (%.1f of %.1f ms)", who, busy, median);
            else {  // (the busiest thread's own waits name what it stood still for, when it is a game thread)
                char wt[96] = "";
                if (busy != g) wait_text(wt, sizeof wt, top[0].wait, top[0].wk);
                snprintf(lim, sizeof lim, "waits (busiest: %s %.1f of %.1f ms%s)", who, busy, median, wt);
            }
        }
    }
    char cpu[64] = "";
#ifdef _WIN32
    FILETIME idle, kern, user, cr, ex, pk, pu;
    if (GetSystemTimes(&idle, &kern, &user) && GetProcessTimes(GetCurrentProcess(), &cr, &ex, &pk, &pu)) {
        uint64_t i = ft64(idle), k = ft64(kern), u = ft64(user), p = ft64(pk) + ft64(pu);
        uint64_t total = (k - kern0) + (u - user0);
        if (kern0 && total)
            snprintf(cpu, sizeof cpu, "CPU %.0f%% (game %.0f%%)", 100.0 * (double)(total - (i - idle0)) / (double)total,
                     100.0 * (double)(p - proc0) / (double)total);
        idle0 = i, kern0 = k, user0 = u, proc0 = p;
    }
#endif
    pthread_mutex_lock(&g_lock);
    PerfStats s = g_stats;
    pthread_mutex_unlock(&g_lock);
    char mach[256], *w = mach;
    size_t left = sizeof mach;
#define PUT(...) do { int n_ = snprintf(w, left, __VA_ARGS__); if (n_ > 0 && (size_t)n_ < left) w += n_, left -= (size_t)n_; } while (0)
    mach[0] = 0;
    PUT("%s", cpu[0] ? cpu : "CPU ?");
    // (no CPU temperature: Windows' thermal zone is the board's ACPI sensor, a constant 17 C on a Ryzen 7 5700X)
    if (s.ram_used_mb > 0) PUT(" | RAM %.1f/%.0f GB (game %.1f GB)", s.ram_used_mb / 1024, s.ram_total_mb / 1024, s.ram_game_mb / 1024);
    if (s.gpu_pct >= 0) PUT(" | GPU %.0f%%", s.gpu_pct);
    else PUT(" | GPU ?");
    if (s.gpu_temp_c > 0) PUT(" %.0fC", s.gpu_temp_c);
    if (s.gpu_power_w > 0) PUT(" %.0f W", s.gpu_power_w);
    if (s.gpu_clock_mhz > 0) PUT(" %.0f MHz", s.gpu_clock_mhz);
    if (s.vram_used_mb > 0) PUT(", VRAM %.1f/%.1f GB", s.vram_used_mb / 1024, s.vram_total_mb > 0 ? s.vram_total_mb / 1024 : 0);
#undef PUT
    char cam[80] = "camera -";  // (no lighting pass since the last line: a menu, a loading screen)
    uint64_t cf = __atomic_load_n(&g_cam_frame, __ATOMIC_ACQUIRE);
    if (cf != cam_seen) snprintf(cam, sizeof cam, "camera %.0f %.0f %.0f", g_cam[0], g_cam[1], g_cam[2]);
    cam_seen = cf;
    // the render profile: while the render thread works 12 ms a frame or more (a town; the "[pc]" line's own render
    // figure), its call stacks for 8 s into logs/profiles/render-<session start>-t<seconds>.txt, at most 4 a session,
    // 45 s apart - the same spot early and late in a session shows what got dearer per draw after a tour (2026-11-27:
    // 2.8 us a draw at a Pokémon Center just loaded, 3.4 after a tour through the map). Off unless
    // LARECOMP_PC_PROFILE=1 (with the game's, below): sampling stops and resumes the threads thousands of times in
    // those 8 s, and the files grow (~3 MB each). The last 40 profiles are kept.
    {
        static int on = -1, taken;
        static double last = -1e9;
        static char stamp[32];
        if (on < 0) {
            const char *e = getenv("LARECOMP_PC_PROFILE");
            on = e && atoi(e) != 0;
            time_t now0 = time(NULL);
            struct tm tm0;
            if (localtime_r(&now0, &tm0)) strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", &tm0);
        }
        if (on && t >= 40 && r >= 12.0 && taken < 4 && t - last >= 45) {
            char path[160];
            SDL_CreateDirectory("logs/profiles");
            snprintf(path, sizeof path, "logs/profiles/render-%s-t%04.0f.txt", stamp, t);
            if (plat_profile_focus(8.0, path)) {
                taken++, last = t;
                LOG("[pc] render profile for 8 s from t=%.0f (render %.1f ms a frame, camera %s) -> %s\n", t, r, cam + 7, path);
                int n = 0;
                char **all = SDL_GlobDirectory("logs/profiles", "*.txt", 0, &n);  // (render-* and game-*: the last 40 kept, by name)
                if (all) {
                    for (int i = 0; i + 1 < n; i++)  // (oldest first: after its kind - render-/game- - a name sorts by session and time)
                        for (int k = i + 1; k < n; k++) {
                            const char *a = strchr(all[i], '-'), *b = strchr(all[k], '-');
                            if (strcmp(a ? a : all[i], b ? b : all[k]) > 0) { char *x = all[i]; all[i] = all[k]; all[k] = x; }
                        }
                    for (int i = 0; i + 40 < n; i++) {
                        char q[300];
                        snprintf(q, sizeof q, "logs/profiles/%s", all[i]);
                        SDL_RemovePath(q);
                    }
                    SDL_free(all);
                }
            }
        }
    }
    // the game profile: the call stacks of the game's busiest threads (MainThread, its job threads...) for 8 s into
    // logs/profiles/game-<session start>-t<seconds>[-ref].txt - once at 60 fps as the reference, and on slow
    // stretches (the median frame over the target: steady, not hitches) up to 3 a session, 60 s apart. A player's
    // tour at 51 fps in a town had the render thread waiting for work 8 % of the frame: the game's own chain set the
    // frame time (2026-11-30). Off unless LARECOMP_PC_PROFILE=1 (with the render's).
    {
        static int on = -1, slow_taken;
        static bool ref_taken;
        static double last = -1e9;
        static char stamp[32];
        if (on < 0) {
            const char *e = getenv("LARECOMP_PC_PROFILE");
            on = e && atoi(e) != 0;
            time_t now0 = time(NULL);
            struct tm tm0;
            if (localtime_r(&now0, &tm0)) strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", &tm0);
        }
        double target_ms = 1000.0 / target_fps;
        bool at_target = fps >= target_fps * 0.99, slow = fps < target_fps * 0.97 && median > target_ms * 1.05;
        uint32_t tids[4];
        const char *labs[4];
        static char lab_store[4][48];
        int ng = 0;
        for (int i = 0; i < ntop && ng < 4; i++)
            if (kernel_thread_label(top[i].tid, lab_store[ng], sizeof lab_store[ng])) tids[ng] = top[i].tid, labs[ng] = lab_store[ng], ng++;
        bool want = on && t >= 40 && ng && ((!ref_taken && at_target) || (slow && slow_taken < 3 && t - last >= 60));
        static int at = -2;  // (LARECOMP_PC_PROFILE_AT=<s>: one more at that second, whatever the fps - a scripted run's
        static bool at_taken;  //  steady state, past the automatic ones)
        if (at == -2) at = getenv("LARECOMP_PC_PROFILE_AT") ? atoi(getenv("LARECOMP_PC_PROFILE_AT")) : -1;
        bool forced = at >= 0 && !at_taken && t >= at && ng;
        if (forced) want = true, at_taken = true;
        if (want) {
            char path[160];
            SDL_CreateDirectory("logs/profiles");
            snprintf(path, sizeof path, "logs/profiles/game-%s-t%04.0f%s.txt", stamp, t, slow ? "" : "-ref");
            if (plat_profile_threads(8.0, tids, labs, ng, path)) {
                if (forced) {} else if (slow) slow_taken++, last = t; else ref_taken = true;
                LOG("[pc] game profile for 8 s from t=%.0f (%.1f fps, median %.1f ms, %d threads: %s%s%s%s%s%s%s, camera %s) -> %s\n", t, fps,
                    median, ng, labs[0], ng > 1 ? ", " : "", ng > 1 ? labs[1] : "", ng > 2 ? ", " : "", ng > 2 ? labs[2] : "",
                    ng > 3 ? ", " : "", ng > 3 ? labs[3] : "", cam + 7, path);
            }
        }
    }
    char vcs[160] = "";  // (the vertex cache: exec.c)
    if (perfmon_vcache_stats) perfmon_vcache_stats(vcs, sizeof vcs, nf);
    LOG("[pc] t=%.0f %.1f fps (median %.1f ms, 1%% low %.1f, worst %.0f ms, %d hitches) | per frame %.1f ms: GPU %.1f, render %.1f,"
        " present thread %.1f -> limit: %s | threads ms/frame: %s | %s | %s | %s\n", t, fps, median, p99 > 0 ? 1000.0 / p99 : 0,
        worst, hitches, frame_ms, g, r, m, lim, thr[0] ? thr : "-", mach, cam, vcs[0] ? vcs : "vcache -");
    char lat[600];
    if (perfmon_lat_summary && perfmon_lat_summary(lat, sizeof lat)) LOG("[pc] latency t=%.0f: %s\n", t, lat);
}
static PcJob pc_job;
static pthread_mutex_t pc_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pc_cv = PTHREAD_COND_INITIALIZER;
static int pc_pending, pc_started;
static void *pc_thread(void *unused) {
    (void)unused;
    { extern void plat_thread_name(const char *); plat_thread_name("perf line"); }
    pthread_mutex_lock(&pc_mu);
    for (;;) {
        while (!pc_pending) pthread_cond_wait(&pc_cv, &pc_mu);
        pthread_mutex_unlock(&pc_mu);
        pc_line(&pc_job);
        pthread_mutex_lock(&pc_mu);
        pc_pending = 0;
    }
    return NULL;
}

void perfmon_log_frame(double t, double target_fps, uint64_t gpu_ns, uint64_t render_ns, uint64_t game_ns) {
    static double iv;
    if (g_log_on < 0) {
        const char *e = getenv("LARECOMP_PC_LOG");
        iv = e ? atof(e) : 10.0;
        g_log_on = iv > 0;
        if (g_log_on) {
            pthread_mutex_lock(&g_lock);
            g_smp.want = 1;
            if (!g_smp.alive) {
                machine_clear(&g_stats);
                g_smp.alive = (pthread_create(&g_smp.thread, NULL, sampler_thread, NULL) == 0);
                if (g_smp.alive) pthread_detach(g_smp.thread);
            }
            pthread_mutex_unlock(&g_lock);
        }
    }
    if (!g_log_on) return;
    enum { MAXF = 4096 };
    static float ft[MAXF];
    static int nf;
    static uint64_t t0, prev, gpu0, ren0, game0;
    uint64_t now = now_ns();
    if (!t0) {
        t0 = prev = now, gpu0 = gpu_ns, ren0 = render_ns, game0 = game_ns;
        return;
    }
    if (nf < MAXF) ft[nf++] = (float)((now - prev) / 1e6);
    prev = now;
    double span = (now - t0) / 1e9;
    if (span < iv || !nf) return;

    pthread_mutex_lock(&pc_mu);
    if (!pc_started) {
        pthread_t th;
        pc_started = pthread_create(&th, NULL, pc_thread, NULL) == 0 ? 1 : -1;
        if (pc_started > 0) pthread_detach(th);
    }
    if (pc_started > 0 && !pc_pending) {
        PcJob *J = &pc_job;
        J->t = t, J->target_fps = target_fps, J->span = span, J->now = now;
        J->gpu_ns = gpu_ns, J->render_ns = render_ns, J->game_ns = game_ns, J->gpu0 = gpu0, J->ren0 = ren0, J->game0 = game0;
        J->nf = nf < 4096 ? nf : 4096;
        memcpy(J->ft, ft, (size_t)J->nf * sizeof *ft);
        pc_pending = 1;
        pthread_cond_signal(&pc_cv);
    }
    pthread_mutex_unlock(&pc_mu);
    nf = 0;
    t0 = now, gpu0 = gpu_ns, ren0 = render_ns, game0 = game_ns;
}
