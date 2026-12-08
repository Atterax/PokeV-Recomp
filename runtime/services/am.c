// Applet manager (appletOE), apm, and lm.
#include <stdlib.h>
#include <string.h>

#include "../diag.h"
#include "../hle.h"
#include "../ipc.h"
#include "../settings.h"

#define AM_NO_MESSAGE MAKE_RESULT(128, 3)
#define AM_NO_DATA MAKE_RESULT(128, 2)
#define AM_APPLET_TERMINATED MAKE_RESULT(128, 22)  // 0x2c80: am::ResultLibraryAppletTerminated (Canceled)
#define AM_APPLET_WEB 0x13u

static uint32_t msg_event_r, msg_event_w;
static KEvent *msg_event;
static uint32_t msg_queue[16];
static int msg_count;

static bool preselected_popped;
RT_ON_RESET(am_reset) {  // (reboot: the message queue starts over with FocusStateChanged)
    msg_event = NULL;
    msg_event_r = msg_event_w = 0;
    msg_count = 0;
    preselected_popped = false;
}

static void am_init_once(void) {
    if (msg_event) return;
    msg_event = kernel_create_event_pair(&msg_event_w, &msg_event_r);
    msg_queue[msg_count++] = 15;  // FocusStateChanged
    pthread_mutex_lock(&g_klock);
    kernel_signal(msg_event);
    pthread_mutex_unlock(&g_klock);
}

static uint32_t new_event(void) {
    uint32_t w, r;
    kernel_create_event_pair(&w, &r);
    return r;
}

uint32_t g_am_terminate_result = 0xFFFFFFFFu;  // (runtime/diag.h: svcBreak's report quotes it)

// An unimplemented command is answered with success, as always; what changed is the log line (which command is
// named when it is known, whether it is one that is harmless to skip, which thread) and that a repeating one is
// logged at its 1st, 10th, 100th and 1000th call instead of every time (runtime/diag.c).
static void am_unhandled(const char *iface, const IpcReq *req) {
    uint32_t count;
    bool shared;
    if (!diag_hle_note(iface, req->cmd, &count, &shared)) return;
    char line[256];
    diag_hle_line(line, sizeof line, iface, req->cmd, diag_am_cmd_kind(iface, req->cmd), kernel_current_thread_id(), count,
                  shared);
    LOG("[am] %s\n", line);
}
#define UNHANDLED(iface) am_unhandled(iface, req)

static uint32_t new_signaled_event(void) {
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    pthread_mutex_unlock(&g_klock);
    return r;
}

// The mode the game is told: docked (1080p, performance boost) or handheld (720p, normal). Handheld draws far fewer pixels, which is what
// a Steam Deck's GPU can carry (docked: ~140 ms of GPU per frame in the city at 1920x1080, 1600 MHz).
bool am_handheld(void) {   // (also the render scale's: runtime/nvn/output_scale.c)
    static int v = -1;
    extern int settings_on_steam_deck(void);
    if (v < 0) {
        const char *e = getenv("LARECOMP_OPERATION_MODE");
        v = e ? !strcmp(e, "handheld") : g_settings.opmode == 2 || (g_settings.opmode == 0 && settings_on_steam_deck());
        LOG("[am] game mode: %s (%s)\n", v ? "handheld" : "docked", e ? "LARECOMP_OPERATION_MODE" : g_settings.opmode ? "chosen" : "auto");
    }
    return v;
}

static void common_state_getter(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = msg_event_r; break;  // GetEventHandle
    case 1:  // ReceiveMessage
        pthread_mutex_lock(&g_klock);
        if (msg_count) {
            OUT(uint32_t, 0) = msg_queue[0];
            memmove(msg_queue, msg_queue + 1, --msg_count * sizeof(uint32_t));
            if (!msg_count) msg_event->signaled = false;
            resp_size(resp, 4);
        } else {
            resp->result = AM_NO_MESSAGE;
        }
        pthread_mutex_unlock(&g_klock);
        break;
    case 5: OUT(uint8_t, 0) = am_handheld() ? 0 : 1; resp_size(resp, 1); break;   // GetOperationMode: docked (handheld: LARECOMP_OPERATION_MODE=handheld, operation_mode in the ini)
    case 6: OUT(uint32_t, 0) = am_handheld() ? 0 : 1; resp_size(resp, 4); break;  // GetPerformanceMode: boost (handheld: normal)
    case 8: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;   // GetBootMode
    case 9: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;   // GetCurrentFocusState: in focus
    case 13: case 61: resp->copy_handles[resp->ncopy++] = new_event(); break;
    case 60: {  // GetDefaultDisplayResolution
        int h = am_handheld() ? 720 : 1080, w = getenv("LARECOMP_DISPLAY_W") ? atoi(getenv("LARECOMP_DISPLAY_W")) : h * 16 / 9;
        LOG("[am] GetDefaultDisplayResolution -> %dx%d (%s)\n", w, h, am_handheld() ? "handheld" : "docked");
        OUT(int32_t, 0) = w; OUT(int32_t, 4) = h; resp_size(resp, 8); break;
    }
    default: UNHANDLED("ICommonStateGetter");
    }
}

static void self_controller(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: LOG("[am] application requested exit\n"); exit(0);
    case 9: resp->copy_handles[resp->ncopy++] = new_signaled_event(); break;  // GetLibraryAppletLaunchableEvent
    case 40: OUT(uint64_t, 0) = 1; resp_size(resp, 8); break;  // CreateManagedDisplayLayer
    case 69: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    default: UNHANDLED("ISelfController");
    }
}

static void window_controller(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1: OUT(uint64_t, 0) = 0x1234; resp_size(resp, 8); break;  // GetAppletResourceUserId
    default: UNHANDLED("IWindowController");
    }
}

static void generic_ok(Service *s, IpcReq *req, IpcResp *resp) {
    LOG("[am] %s cmd %u (ok)\n", s->name, req->cmd);
    resp_size(resp, 0x10);
}

// ------------------------------------------------------------------ IStorage / IStorageAccessor
typedef struct { uint8_t *data; uint64_t size; } AmStorage;

static void storage_accessor(Service *s, IpcReq *req, IpcResp *resp) {
    AmStorage *st = s->state;
    switch (req->cmd) {
    case 0: OUT(int64_t, 0) = (int64_t)st->size; resp_size(resp, 8); break;  // GetSize
    case 10: {  // Write(offset, A)
        int64_t off = IN(int64_t, 0);
        IpcBuf *a = in_buf(req, 0);
        uint64_t n = a->size;
        if ((uint64_t)off + n > st->size) n = st->size - (uint64_t)off;
        memcpy(st->data + off, (void *)(uintptr_t)a->addr, n);
        break;
    }
    case 11: {  // Read(offset, B)
        int64_t off = IN(int64_t, 0);
        IpcBuf *b = out_buf(req, 0);
        uint64_t n = b->size;
        if ((uint64_t)off + n > st->size) n = st->size - (uint64_t)off;
        memcpy((void *)(uintptr_t)b->addr, st->data + off, n);
        break;
    }
    default: LOG("[am] IStorageAccessor cmd %u (ok)\n", req->cmd);
    }
}

static void am_storage(Service *s, IpcReq *req, IpcResp *resp) {
    if (req->cmd == 0) ipc_return_object(resp, service_new("IStorageAccessor", storage_accessor, s->state));
    else LOG("[am] IStorage cmd %u (ok)\n", req->cmd);
}

static Service *new_am_storage(const void *data, uint64_t size) {
    AmStorage *st = calloc(1, sizeof *st);
    st->data = calloc(1, size);
    st->size = size;
    if (data) memcpy(st->data, data, size);
    return service_new("IStorage", am_storage, st);
}

extern const uint8_t g_user_id[16];

static void application_functions(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1:  // PopLaunchParameter(kind)
        if (IN(uint32_t, 0) == 2 && !preselected_popped) {  // PreselectedUser
            uint8_t p[0x88] = {0};
            *(uint32_t *)p = 0xC79497CA;
            *(uint32_t *)(p + 4) = 1;
            memcpy(p + 8, g_user_id, 16);
            preselected_popped = true;
            ipc_return_object(resp, new_am_storage(p, sizeof p));
        } else {
            resp->result = AM_NO_DATA;
        }
        break;
    case 20: OUT(uint64_t, 0) = 0; resp_size(resp, 8); break;  // EnsureSaveData
    case 21: {  // GetDesiredLanguage: the game's text language (settings: runtime/settings.c, "language")
        char lang[8] = {0};
        snprintf(lang, sizeof lang, "%s", settings_language());
        memcpy(resp->data, lang, 8);
        resp_size(resp, 8);
        break;
    }
    case 23: memcpy(resp->data, "1.0.0", 6); resp_size(resp, 0x10); break;
    case 40: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // NotifyRunning
    case 130: case 140: resp->copy_handles[resp->ncopy++] = new_event(); break;
    case 22:  // SetTerminateResult(Result): only recorded (still answered ok, as before), for a later svcBreak's report
        // (data_size is raw_words * 4 - 32 for a CMIF request (runtime/ipc.c): it counts the message's padding, so it
        // is only a bound - on a domain session it is 16 more - and a call without the argument could read padding.
        // The read stays inside the message buffer. Atomic: any thread calls this and svcBreak's report reads it on
        // another.)
        if (req->data_size >= 4) __atomic_store_n(&g_am_terminate_result, IN(uint32_t, 0), __ATOMIC_RELAXED);
        UNHANDLED("IApplicationFunctions");
        break;
    default: UNHANDLED("IApplicationFunctions");
    }
}

static void library_applet_accessor(Service *s, IpcReq *req, IpcResp *resp) {
    uint32_t applet_id = (uint32_t)(uintptr_t)s->state;
    if (ENV("LARECOMP_NET_TRACE")) {
        LOG("[am] ILibraryAppletAccessor(0x%x) cmd %u\n", applet_id, req->cmd);
    }
    switch (req->cmd) {
    case 0:    // GetAppletStateChangedEvent
    case 105:  // GetPopOutDataEvent
    case 106:  // GetPopInteractiveOutDataEvent
        resp->copy_handles[resp->ncopy++] = new_signaled_event();
        break;
    case 1:  // IsCompleted
        OUT(uint8_t, 0) = 1;
        resp_size(resp, 1);
        break;
    case 100:  // PushInData
        // The error applet's (0xe) argument: which error the game shows, numbers only (with LARECOMP_NET_TRACE). The
        // SDK builds 0x14 bytes with a header word 0x100 at +0 (Violet 4.0.0 SDK): nn::err::ShowError(Result)
        // (0x7008182920) puts the Result at +0x10 and leaves +5..+7 zero; ShowError(ErrorCode) (0x70081829b0) puts
        // the ErrorCode (u32 category, u32 number) at +8 and a 1 at +6. (ShowError(ErrorResultVariant), 0x7008182a90,
        // the one Violet calls, picks one of the two by the variant's kind.) ShowApplicationError (0x7008182c30) passes
        // a 0x1014-byte ApplicationErrorArg (ctor 0x70081837bc/d4: u16 header 0x102 at +0, u32 error_code_number at +8,
        // dialog/fullscreen text at +0x14/+0x814). Only the numeric codes are logged; message text is never logged.
        if (applet_id == 0xe && ENV("LARECOMP_NET_TRACE") && req->nin_objs > 0 && req->in_objs[0] &&
            req->in_objs[0]->handler == am_storage) {
            const AmStorage *st = req->in_objs[0]->state;
            if (st->size == 0x14) {
                uint32_t hdr, w8, wc, w10;
                memcpy(&hdr, st->data, 4), memcpy(&w8, st->data + 8, 4), memcpy(&wc, st->data + 12, 4);
                memcpy(&w10, st->data + 0x10, 4);
                if (st->data[6] == 1)
                    LOG("[am] error applet arg: header 0x%x, ErrorCode %04u-%04u\n", hdr, w8, wc);
                else
                    LOG("[am] error applet arg: header 0x%x, Result 0x%x (%04u-%04u)\n", hdr, w10, 2000 + (w10 & 0x1ff),
                        (w10 >> 9) & 0x1fff);
            } else if (st->size == 0x1014) {
                uint16_t hdr16;
                uint32_t code;
                memcpy(&hdr16, st->data, 2), memcpy(&code, st->data + 8, 4);
                LOG("[am] error applet arg: header 0x%x, ApplicationErrorCode %u (0x%x)\n", hdr16, code, code);
            } else {
                LOG("[am] error applet arg: storage of 0x%llx bytes (not the 0x14 error form)\n",
                    (unsigned long long)st->size);
            }
        }
        break;
    case 10:   // Start
    case 20:   // RequestExit
    case 25:   // RequestForAppletToGetForeground
    case 102:  // PushExtraStorage
    case 103:  // PushInteractiveInData
        break;
    case 30:  // GetResult
        // LibraryAppletId::Web (0x13): there is no embedded browser applet on PC. Returning 0 here makes
        // nn::web::common::CommonApi::JoinAndFinishLibraryApplet (Violet 4.0.0 sdk 0x700817e004) demand a 0x2000-byte
        // WebPageReturnValue from PopOutData and AbortImpl when PopOutData answers AM_NO_DATA. Returning Horizon's
        // am::ResultLibraryAppletTerminated (0x2c80) makes nn::applet::JoinLibraryApplet (0x700803a6f0) report
        // LibraryAppletExitReason::Canceled (1), so JoinAndFinishLibraryApplet skips PopOutData and nn::web::ShowWebPage
        // returns nn::web::ResultTerminated (0x2d2) cleanly without fabricating browser output. Other applets (notably
        // ErrorViewer 0xe) keep returning 0.
        if (applet_id == AM_APPLET_WEB) {
            resp->result = AM_APPLET_TERMINATED;
            if (ENV("LARECOMP_NET_TRACE"))
                LOG("[am] web applet (0x13) GetResult -> 0x%x (terminated/canceled)\n", resp->result);
        }
        break;
    case 101:  // PopOutData
    case 104:  // PopInteractiveOutData
        resp->result = AM_NO_DATA;
        break;
    default:
        UNHANDLED("ILibraryAppletAccessor");
        break;
    }
}

static void library_applet_creator(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (ENV("LARECOMP_NET_TRACE")) {
        uint32_t arg0 = req->data_size >= 4 ? IN(uint32_t, 0) : 0;
        uint32_t arg1 = req->data_size >= 8 ? IN(uint32_t, 4) : 0;
        LOG("[am] ILibraryAppletCreator cmd %u (arg0=0x%x, arg1=0x%x, in=%u)\n", req->cmd, arg0, arg1, req->data_size);
    }
    if (req->cmd == 0) {  // CreateLibraryApplet(u32 id, u32 mode)
        uint32_t applet_id = req->data_size >= 4 ? IN(uint32_t, 0) : 0;
        ipc_return_object(resp, service_new("ILibraryAppletAccessor", library_applet_accessor,
                                            (void *)(uintptr_t)applet_id));
        return;
    }
    if (req->cmd == 10 && req->data_size >= 8) {  // CreateStorage(i64 size)
        int64_t sz = IN(int64_t, 0);
        if (sz > 0 && sz <= (16 << 20)) {
            ipc_return_object(resp, new_am_storage(NULL, (uint64_t)sz));
            return;
        }
    }
    resp_size(resp, 0x10);
}

static void application_proxy(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    static const struct { int cmd; const char *name; ServiceHandler h; } subs[] = {
        {0, "ICommonStateGetter", common_state_getter},
        {1, "ISelfController", self_controller},
        {2, "IWindowController", window_controller},
        {3, "IAudioController", generic_ok},
        {4, "IDisplayController", generic_ok},
        {10, "IProcessWindingController", generic_ok},
        {11, "ILibraryAppletCreator", library_applet_creator},
        {20, "IApplicationFunctions", application_functions},
        {1000, "IDebugFunctions", generic_ok},
    };
    for (unsigned i = 0; i < sizeof subs / sizeof *subs; i++) {
        if (subs[i].cmd == (int)req->cmd) {
            ipc_return_object(resp, service_new(subs[i].name, subs[i].h, NULL));
            return;
        }
    }
    UNHANDLED("IApplicationProxy");
}

SERVICE("appletOE", applet_oe) {
    (void)s;
    am_init_once();
    if (req->cmd == 0) ipc_return_object(resp, service_new("IApplicationProxy", application_proxy, NULL));
    else UNHANDLED("appletOE");
}

// ------------------------------------------------------------------ apm
static void apm_session(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 1) { OUT(uint32_t, 0) = 0x92220008; resp_size(resp, 4); }  // GetPerformanceConfiguration
}

SERVICE("apm", apm) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("apm:ISession", apm_session, NULL));
    else if (req->cmd == 1) { OUT(uint32_t, 0) = 1; resp_size(resp, 4); }
}

// ------------------------------------------------------------------ lm (guest log output)
static void lm_logger(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s; (void)resp;
    if (req->cmd != 0) return;
    IpcBuf *b = in_buf(req, 0);
    if (!b || !b->size) return;
    // Log packets are TLV chunks after a 0x18-byte header; print the string chunks.
    const uint8_t *p = (const uint8_t *)(uintptr_t)b->addr, *end = p + b->size;
    p += 0x18;
    char line[1024];
    int n = 0;
    while (p + 2 <= end) {
        uint8_t key = p[0], len = p[1];
        p += 2;
        if (p + len > end) break;
        if (key == 2 || key == 4 || key == 5 || key == 6 || key == 7) {  // message, file, function, module, thread
            n += snprintf(line + n, sizeof line - n, "%s%.*s", n ? " | " : "", len, (const char *)p);
            if (n >= (int)sizeof line) break;
        }
        p += len;
    }
    if (n) LOG("[lm] %s\n", line);
}

SERVICE("lm", lm) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("lm:ILogger", lm_logger, NULL));
}
