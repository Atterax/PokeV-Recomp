// ntc (network time correction): IStaticService and the IEnsureNetworkClockAvailabilityService it opens.
//
// Contract, from the SDK of Violet 4.0.0 (main build 709BFD66...; the client processors' template arguments in the
// SDK's GOT, and nn::ntc::detail::shim::EnsureNetworkClockAvailabilityClientImpl at 0x70083e0e50):
// - IStaticService cmd 0 OpenEnsureNetworkClockAvailabilityService: in raw 8 bytes = u32 mode (+0) and u32 nifm
//   client id (+4, nn::nifm::GetClientId()); out: one object (a new session), no raw data. 100/101 Suspend/
//   ResumeAutonomicTimeCorrection: nothing in, nothing out.
// - the object: 0 StartTask, 2 GetResult, 3 Cancel: nothing in or out (GetResult's answer is the result code);
//   1 GetFinishNotificationEvent: one copy handle; 4 IsProcessing: 1 raw byte; 5 GetServerTime: 8 raw bytes (the
//   shim's CorrectionNetworkClockAsyncTask::GetServerPosixTime: a PosixTime, i64 seconds).
// - Violet uses it through nn::time::AsyncEnsureNetworkClockAvailabilityTask (game fn 0x700014d100): StartTask, wait
//   on the finish event, GetResult. A non-zero result takes the game's own failure branch (it logs and goes on, no
//   abort); GetServerTime is not called by the game. The opening call alone runs GetFinishNotificationEvent, so the
//   object must exist even when the clock cannot be made available - the logging stub's "ok" without an object made
//   the SDK call through a null pointer (2026-12-03 crash, f_70083e0e50+0x23e).
//
// Clock policy. Nothing here talks to a time server. With networking on and LARECOMP_NEXTENDO_EXPERIMENT=npln-reference
// (the opt-in test profile), the task completes with success and the host's UTC clock stands as the network clock -
// the one time:* already answers StandardNetworkSystemClock from (runtime/services/time.c) - and the log says so: no
// Nintendo or Nextendo synchronisation took place. Anywhere else (offline, other profiles) the task completes with
// NTC_ERR_UNAVAILABLE: the game sees "network clock not available", as before it had nowhere to get one from. Either
// way the finish event is signalled, so no game thread waits on it forever.
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../ipc.h"
#include "../kernel.h"
#include "net_common.h"
#include "nextendo_experiment.h"

// (codes chosen here: Horizon's own ntc results are not known from this build. The game only tests "non-zero")
#define NTC_ERR_INVALID_ARGUMENT MAKE_RESULT(116, 1)
#define NTC_ERR_UNAVAILABLE MAKE_RESULT(116, 2)    // no source for a network clock (offline, profile off)
#define NTC_ERR_NOT_FINISHED MAKE_RESULT(116, 3)   // GetResult/GetServerTime before StartTask completed
#define NTC_ERR_CANCELLED MAKE_RESULT(116, 4)
#define NTC_ERR_NOT_IMPLEMENTED MAKE_RESULT(10, 221)

typedef enum { NTC_IDLE, NTC_DONE } NtcState;

typedef struct {
    pthread_mutex_t lock;
    KEvent *ev;
    uint32_t ev_w, ev_r;
    NtcState state;
    uint32_t result;
    int64_t server_time;
    uint32_t mode;
} NtcTask;

static bool g_autonomic_suspended;  // (100/101: nothing runs autonomously here; kept so Resume follows Suspend)

static void ntc_signal(NtcTask *t, bool on) {
    pthread_mutex_lock(&g_klock);
    if (on) kernel_signal(t->ev);
    else t->ev->signaled = false;
    pthread_mutex_unlock(&g_klock);
}

static bool ntc_policy_allows(void) { return net_is_enabled() && nxe_profile() == NXE_NPLN_REFERENCE; }

static void ntc_task_cmd(Service *s, IpcReq *req, IpcResp *resp) {
    NtcTask *t = s->state;
    if (net_trace_enabled()) LOG("[ntc] IEnsureNetworkClockAvailabilityService cmd %u\n", req->cmd);
    pthread_mutex_lock(&t->lock);
    switch (req->cmd) {
    case 0: {  // StartTask: completes before returning (no network work to wait for)
        ntc_signal(t, false);
        if (ntc_policy_allows()) {
            t->result = 0;
            t->server_time = (int64_t)time(NULL);
            LOG("[ntc] network clock: the host UTC clock stands in (npln-reference); no Nintendo/Nextendo time "
                "synchronisation took place\n");
        } else {
            t->result = NTC_ERR_UNAVAILABLE;
            t->server_time = 0;
            LOG("[ntc] network clock: not available (%s); the game is told so\n",
                net_is_enabled() ? "only the npln-reference test profile uses the host clock" : "networking off");
        }
        t->state = NTC_DONE;
        ntc_signal(t, true);
        break;
    }
    case 1:  // GetFinishNotificationEvent
        resp->copy_handles[resp->ncopy++] = t->ev_r;
        break;
    case 2:  // GetResult
        resp->result = t->state == NTC_DONE ? t->result : NTC_ERR_NOT_FINISHED;
        break;
    case 3:  // Cancel: a finished task keeps its result; an unstarted one finishes cancelled
        if (t->state != NTC_DONE) {
            t->result = NTC_ERR_CANCELLED;
            t->server_time = 0;
            t->state = NTC_DONE;
            ntc_signal(t, true);
        }
        break;
    case 4:  // IsProcessing (StartTask never leaves one running)
        OUT(uint8_t, 0) = 0;
        resp_size(resp, 1);
        break;
    case 5:  // GetServerTime: only after a successful task
        if (t->state != NTC_DONE) resp->result = NTC_ERR_NOT_FINISHED;
        else if (t->result) resp->result = t->result;
        else {
            OUT(int64_t, 0) = t->server_time;
            resp_size(resp, 8);
        }
        break;
    default:
        LOG("[ntc] IEnsureNetworkClockAvailabilityService cmd %u: not implemented\n", req->cmd);
        resp->result = NTC_ERR_NOT_IMPLEMENTED;
        break;
    }
    pthread_mutex_unlock(&t->lock);
}

static void ntc_task_close(Service *s) {
    NtcTask *t = s->state;
    if (!t) return;
    pthread_mutex_destroy(&t->lock);
    free(t);  // (the event object belongs to the kernel's handle table, as nifm's request events do)
    s->state = NULL;
}

static void ntc_static(Service *s, IpcReq *req, IpcResp *resp) {
    if (net_trace_enabled()) LOG("[ntc] %s cmd %u (enabled=%d)\n", s->name, req->cmd, net_is_enabled());
    switch (req->cmd) {
    case 0: {  // OpenEnsureNetworkClockAvailabilityService(u32 mode, u32 nifm client id) -> object
        if (req->data_size < 8) {
            resp->result = NTC_ERR_INVALID_ARGUMENT;
            return;
        }
        NtcTask *t = calloc(1, sizeof *t);
        if (!t) {
            resp->result = NTC_ERR_UNAVAILABLE;
            return;
        }
        pthread_mutex_init(&t->lock, NULL);
        memcpy(&t->mode, req->data, 4);
        t->state = NTC_IDLE;
        t->ev = kernel_create_event_pair(&t->ev_w, &t->ev_r);
        Service *o = service_new("ntc:IEnsureNetworkClockAvailabilityService", ntc_task_cmd, t);
        o->on_close = ntc_task_close;
        ipc_return_object(resp, o);
        return;
    }
    case 100:  // SuspendAutonomicTimeCorrection
    case 101:  // ResumeAutonomicTimeCorrection
        __atomic_store_n(&g_autonomic_suspended, req->cmd == 100, __ATOMIC_RELAXED);
        return;
    default:
        LOG("[ntc] %s cmd %u: not implemented\n", s->name, req->cmd);
        resp->result = NTC_ERR_NOT_IMPLEMENTED;
        return;
    }
}

SERVICE("ntc", ntc_svc) { ntc_static(s, req, resp); }
