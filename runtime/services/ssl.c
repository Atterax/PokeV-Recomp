// ssl (Horizon OS TLS service, backed by OpenSSL when HAVE_OPENSSL is defined).
// Opt-in via net_is_enabled(): when disabled, handshakes fail with SSL offline error.
// Uses net_redirect_hostname() for SNI/hostname verification and net_ca_path() for an optional extra CA.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "net_common.h"
#include "nextendo_experiment.h"

#ifdef HAVE_OPENSSL
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

#define SSL_ERR_INTERNAL     MAKE_RESULT(123, 200)
#define SSL_ERR_WOULD_BLOCK  MAKE_RESULT(123, 204)
#define SSL_ERR_VERIFY_FAIL  MAKE_RESULT(123, 207)
#define SSL_ERR_INVALID_ARG  MAKE_RESULT(123, 102)
#define SSL_ERR_NO_SOCKET    MAKE_RESULT(123, 103)

// Horizon OS SslOptionType (switchbrew/libnx nx/include/switch/services/ssl.h:173-178)
enum {
    SSL_OPT_DO_NOT_CLOSE_SOCKET  = 0,
    SSL_OPT_GET_SERVER_CERT_CHAIN = 1,
    SSL_OPT_SKIP_DEFAULT_VERIFY  = 2,
    SSL_OPT_ENABLE_ALPN          = 3,  // SetOption only (not valid for GetOption)
};

// Horizon OS SslAlpnProtoState (switchbrew/libnx nx/include/switch/services/ssl.h:187-193)
enum {
    SSL_ALPN_STATE_NO_SUPPORT = 0,
    SSL_ALPN_STATE_NEGOTIATED = 1,
    SSL_ALPN_STATE_NO_OVERLAP = 2,
};

typedef struct {
#ifdef HAVE_OPENSSL
    SSL_CTX *ctx;
#endif
    uint32_t version;
    int conn_count;
} SslContext;

typedef struct {
    SslContext *parent;
#ifdef HAVE_OPENSSL
    SSL *ssl;
#endif
    int32_t bsd_fd;
    uint32_t verify_opt;  // bit 0: PeerCa, bit 1: HostName (default: both)
    uint32_t io_mode;     // 1 = blocking, 2 = nonblocking
    uint8_t opt_do_not_close_socket;
    uint8_t opt_get_server_cert_chain;
    uint8_t opt_skip_default_verify;
    uint8_t opt_enable_alpn;
    uint8_t alpn_protos[256];
    uint32_t alpn_protos_len;
    char orig_host[256];
    char sni_host[256];
} SslConn;

static bool ssl_validate_alpn_list(const uint8_t *buf, size_t len) {
    if (!buf || len < 2 || len > 256) return false;
    size_t pos = 0;
    while (pos < len) {
        uint8_t plen = buf[pos++];
        if (plen == 0 || pos + plen > len) return false;
        pos += plen;
    }
    return pos == len;
}

static void ssl_conn_close(Service *s) {
    SslConn *c = (SslConn *)s->state;
    if (!c) return;
#ifdef HAVE_OPENSSL
    if (c->ssl) SSL_free(c->ssl);
#endif
    free(c);
    s->state = NULL;
}

static void ssl_ctx_close(Service *s) {
    SslContext *ctx = (SslContext *)s->state;
    if (!ctx) return;
#ifdef HAVE_OPENSSL
    if (ctx->ctx) SSL_CTX_free(ctx->ctx);
#endif
    free(ctx);
    s->state = NULL;
}

static void ssl_conn_handler(Service *s, IpcReq *req, IpcResp *resp) {
    SslConn *c = (SslConn *)s->state;
    bool on = net_is_enabled();
    if (net_trace_enabled()) LOG("[ssl] IConnection cmd %u (enabled=%d)\n", req->cmd, on);

    switch (req->cmd) {
    case 0: {  // SetSocketDescriptor(i32 fd) -> out i32 fd
        int32_t fd = IN(int32_t, 0);
        c->bsd_fd = fd;
        net_sock_t hs = net_bsd_get_host_socket(fd);
        if (hs == NET_BAD_SOCK) {
            resp->result = SSL_ERR_NO_SOCKET;
            return;
        }
#ifdef HAVE_OPENSSL
        if (c->ssl) SSL_set_fd(c->ssl, (int)hs);
#endif
        OUT(int32_t, 0) = fd;
        resp_size(resp, 4);
        break;
    }
    case 1: {  // SetHostName(in_buf hostname)
        IpcBuf *b = in_buf(req, 0);
        if (!b || !b->addr || !b->size) { resp->result = SSL_ERR_INVALID_ARG; return; }
        size_t n = b->size < sizeof c->orig_host - 1 ? b->size : sizeof c->orig_host - 1;
        memcpy(c->orig_host, (const void *)(uintptr_t)b->addr, n);
        c->orig_host[n] = 0;
        bool redir = net_redirect_hostname(c->orig_host, c->sni_host, sizeof c->sni_host);
        // Nextendo routes by the ORIGINAL Nintendo name (NextendoNetwork/sni-router; MKWMP contract §5 "keeps the original
        // SNI"): under the experiment only the address changes (DNS); SNI and hostname check stay the game's name
        if (redir && nxe_network_active()) snprintf(c->sni_host, sizeof c->sni_host, "%s", c->orig_host), redir = false;
        if (net_trace_enabled()) LOG("[ssl] SetHostName '%s' -> '%s' (redirected=%d)\n", c->orig_host, c->sni_host, redir);
#ifdef HAVE_OPENSSL
        if (c->ssl && c->sni_host[0]) {
            SSL_set_tlsext_host_name(c->ssl, c->sni_host);
            X509_VERIFY_PARAM *vp = SSL_get0_param(c->ssl);
            struct in_addr ia4;
            struct in6_addr ia6;
            if (inet_pton(AF_INET, c->sni_host, &ia4) == 1 || inet_pton(AF_INET6, c->sni_host, &ia6) == 1) {
                X509_VERIFY_PARAM_set1_ip_asc(vp, c->sni_host);
            } else {
                X509_VERIFY_PARAM_set1_host(vp, c->sni_host, strlen(c->sni_host));
            }
        }
#endif
        break;
    }
    case 2:  // SetVerifyOption(u32 opt)
        c->verify_opt = IN(uint32_t, 0);
#ifdef HAVE_OPENSSL
        if (c->ssl) {
            // Never disable certificate verification; always keep SSL_VERIFY_PEER active.
            SSL_set_verify(c->ssl, SSL_VERIFY_PEER, NULL);
        }
#endif
        break;
    case 3:  // SetIoMode(u32 mode)
        c->io_mode = IN(uint32_t, 0);
        if (c->bsd_fd >= 0) net_bsd_set_nonblocking(c->bsd_fd, c->io_mode == 2);
        break;
    case 4:  // GetSocketDescriptor
        OUT(int32_t, 0) = c->bsd_fd;
        resp_size(resp, 4);
        break;
    case 5: { // GetHostName
        IpcBuf *b = out_buf(req, 0);
        if (b && b->addr && b->size) snprintf((char *)(uintptr_t)b->addr, b->size, "%s", c->sni_host);
        OUT(uint32_t, 0) = (uint32_t)strlen(c->sni_host);
        resp_size(resp, 4);
        break;
    }
    case 6:  // GetVerifyOption
        OUT(uint32_t, 0) = c->verify_opt;
        resp_size(resp, 4);
        break;
    case 7:  // GetIoMode
        OUT(uint32_t, 0) = c->io_mode;
        resp_size(resp, 4);
        break;
    case 8:    // DoHandshake
    case 9: {  // DoHandshakeGetServerCert
        if (!on) { resp->result = SSL_ERR_INTERNAL; return; }
#ifdef HAVE_OPENSSL
        if (!c->ssl) { resp->result = SSL_ERR_INTERNAL; return; }
        int r = SSL_connect(c->ssl);
        if (r == 1) {
            if (req->cmd == 9) {
                IpcBuf *b = out_buf(req, 0);
                X509 *cert = SSL_get1_peer_certificate(c->ssl);
                uint32_t cert_len = 0, cert_cnt = 0;
                if (cert && b && b->addr && b->size) {
                    int der_len = i2d_X509(cert, NULL);
                    if (der_len > 0 && (uint64_t)der_len <= b->size) {
                        uint8_t *p = (uint8_t *)(uintptr_t)b->addr;
                        i2d_X509(cert, &p);
                        cert_len = (uint32_t)der_len;
                        cert_cnt = 1;
                    }
                }
                if (cert) X509_free(cert);
                OUT(uint32_t, 0) = cert_len;
                OUT(uint32_t, 4) = cert_cnt;
                resp_size(resp, 8);
            }
            break;
        }
        int err = SSL_get_error(c->ssl, r);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            resp->result = SSL_ERR_WOULD_BLOCK;
        } else if (SSL_get_verify_result(c->ssl) != X509_V_OK) {
            LOG("[ssl] handshake verify failed: %s\n", X509_verify_cert_error_string(SSL_get_verify_result(c->ssl)));
            resp->result = SSL_ERR_VERIFY_FAIL;
        } else {
            LOG("[ssl] handshake failed (ssl_err=%d)\n", err);
            resp->result = SSL_ERR_INTERNAL;
        }
#else
        resp->result = SSL_ERR_INTERNAL;
#endif
        break;
    }
    case 10: { // Read(out_buf) -> i32 bytes
        if (!on) { resp->result = SSL_ERR_INTERNAL; return; }
        IpcBuf *b = out_buf(req, 0);
        if (!b || !b->addr) { resp->result = SSL_ERR_INVALID_ARG; return; }
#ifdef HAVE_OPENSSL
        int r = c->ssl ? SSL_read(c->ssl, (void *)(uintptr_t)b->addr, (int)b->size) : -1;
        if (r > 0) {
            OUT(int32_t, 0) = r;
            resp_size(resp, 4);
        } else {
            int err = c->ssl ? SSL_get_error(c->ssl, r) : SSL_ERROR_SSL;
            if (err == SSL_ERROR_ZERO_RETURN) {
                OUT(int32_t, 0) = 0;
                resp_size(resp, 4);
            } else if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                resp->result = SSL_ERR_WOULD_BLOCK;
            } else {
                resp->result = SSL_ERR_INTERNAL;
            }
        }
#else
        resp->result = SSL_ERR_INTERNAL;
#endif
        break;
    }
    case 11: { // Write(in_buf) -> i32 bytes
        if (!on) { resp->result = SSL_ERR_INTERNAL; return; }
        IpcBuf *b = in_buf(req, 0);
        if (!b || !b->addr) { resp->result = SSL_ERR_INVALID_ARG; return; }
#ifdef HAVE_OPENSSL
        int r = c->ssl ? SSL_write(c->ssl, (const void *)(uintptr_t)b->addr, (int)b->size) : -1;
        if (r > 0) {
            OUT(int32_t, 0) = r;
            resp_size(resp, 4);
        } else {
            int err = c->ssl ? SSL_get_error(c->ssl, r) : SSL_ERROR_SSL;
            resp->result = (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
                               ? SSL_ERR_WOULD_BLOCK : SSL_ERR_INTERNAL;
        }
#else
        resp->result = SSL_ERR_INTERNAL;
#endif
        break;
    }
    case 12: { // Pending() -> i32 bytes
#ifdef HAVE_OPENSSL
        OUT(int32_t, 0) = c->ssl ? SSL_pending(c->ssl) : 0;
#else
        OUT(int32_t, 0) = 0;
#endif
        resp_size(resp, 4);
        break;
    }
    case 13: { // Peek(out_buf) -> i32 bytes
        if (!on) { resp->result = SSL_ERR_INTERNAL; return; }
        IpcBuf *b = out_buf(req, 0);
        if (!b || !b->addr) { resp->result = SSL_ERR_INVALID_ARG; return; }
#ifdef HAVE_OPENSSL
        int r = c->ssl ? SSL_peek(c->ssl, (void *)(uintptr_t)b->addr, (int)b->size) : -1;
        if (r > 0) {
            OUT(int32_t, 0) = r;
            resp_size(resp, 4);
        } else {
            int err = c->ssl ? SSL_get_error(c->ssl, r) : SSL_ERROR_SSL;
            if (err == SSL_ERROR_ZERO_RETURN) { OUT(int32_t, 0) = 0; resp_size(resp, 4); }
            else if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) resp->result = SSL_ERR_WOULD_BLOCK;
            else resp->result = SSL_ERR_INTERNAL;
        }
#else
        resp->result = SSL_ERR_INTERNAL;
#endif
        break;
    }
    case 14: { // Poll(u32 poll_event, u32 timeout_ms) -> u32 out_events
        if (!on) { resp->result = SSL_ERR_INTERNAL; return; }
        uint32_t ev_in = IN(uint32_t, 0);
        int32_t timeout_ms = req->data_size >= 8 ? IN(int32_t, 4) : 0;
        uint32_t ev_out = 0;
#ifdef HAVE_OPENSSL
        if ((ev_in & 1u) && c->ssl && SSL_pending(c->ssl) > 0) ev_out |= 1u;
#endif
        if (!ev_out && c->bsd_fd >= 0) {
            net_sock_t hs = net_bsd_get_host_socket(c->bsd_fd);
            if (hs != NET_BAD_SOCK) {
#ifdef _WIN32
                WSAPOLLFD pfd = {.fd = hs, .events = (short)(((ev_in & 1u) ? POLLIN : 0) | ((ev_in & 4u) ? POLLOUT : 0))};
                int pr = WSAPoll(&pfd, 1, timeout_ms);
#else
                struct pollfd pfd = {.fd = hs, .events = (short)(((ev_in & 1u) ? POLLIN : 0) | ((ev_in & 4u) ? POLLOUT : 0))};
                int pr = poll(&pfd, 1, timeout_ms);
#endif
                if (pr > 0) {
                    if (pfd.revents & (POLLIN | POLLHUP)) ev_out |= 1u;
                    if (pfd.revents & POLLOUT) ev_out |= 4u;
                    if (pfd.revents & (POLLERR | POLLNVAL)) ev_out |= 8u;
                }
            }
        }
        OUT(uint32_t, 0) = ev_out;
        resp_size(resp, 4);
        break;
    }
    case 15: { // GetVerifyCertError
#ifdef HAVE_OPENSSL
        long vr = c->ssl ? SSL_get_verify_result(c->ssl) : X509_V_ERR_UNSPECIFIED;
        if (vr != X509_V_OK) resp->result = SSL_ERR_VERIFY_FAIL;
#else
        resp->result = SSL_ERR_INTERNAL;
#endif
        break;
    }
    case 22: { // SetOption(u8 flag, pad[3], u32 SslOptionType) -> no out (libnx ssl.c:128-136, 798-803)
        if (!req->data || req->data_size < 8) {
            resp->result = SSL_ERR_INVALID_ARG;
            return;
        }
        uint8_t flag = req->data[0] ? 1u : 0u;
        uint32_t opt = 0;
        memcpy(&opt, req->data + 4, 4);
        switch (opt) {
        case SSL_OPT_DO_NOT_CLOSE_SOCKET:
            // libnx ssl.h:174: only available if SetSocketDescriptor wasn't used yet.
            if (c->bsd_fd >= 0) { resp->result = SSL_ERR_INVALID_ARG; return; }
            c->opt_do_not_close_socket = flag;
            break;
        case SSL_OPT_GET_SERVER_CERT_CHAIN:
            c->opt_get_server_cert_chain = flag;
            break;
        case SSL_OPT_SKIP_DEFAULT_VERIFY:
            // Recorded for GetOption fidelity; peer certificate verification (SSL_VERIFY_PEER) is never disabled.
            c->opt_skip_default_verify = flag;
            break;
        case SSL_OPT_ENABLE_ALPN:
            c->opt_enable_alpn = flag;
            break;
        default:
            resp->result = SSL_ERR_INVALID_ARG;
            return;
        }
        break;
    }
    case 23: { // GetOption(u32 SslOptionType) -> u8 flag (libnx ssl.c:805-814)
        if (!req->data || req->data_size < 4) {
            resp->result = SSL_ERR_INVALID_ARG;
            return;
        }
        uint32_t opt = 0;
        memcpy(&opt, req->data, 4);
        uint8_t val = 0;
        switch (opt) {
        case SSL_OPT_DO_NOT_CLOSE_SOCKET:
            val = c->opt_do_not_close_socket;
            break;
        case SSL_OPT_GET_SERVER_CERT_CHAIN:
            val = c->opt_get_server_cert_chain;
            break;
        case SSL_OPT_SKIP_DEFAULT_VERIFY:
            val = c->opt_skip_default_verify;
            break;
        default:
            // SSL_OPT_ENABLE_ALPN (3) is SetOption-only (libnx ssl.h:177); unknown options also fail.
            resp->result = SSL_ERR_INVALID_ARG;
            return;
        }
        OUT(uint8_t, 0) = val;
        resp_size(resp, 1);
        break;
    }
    case 26: { // SetNextAlpnProto(in_buf) [9.0.0+] (libnx ssl.c:846-857)
        IpcBuf *b = in_buf(req, 0);
        if (!b || !b->addr || !ssl_validate_alpn_list((const uint8_t *)(uintptr_t)b->addr, (size_t)b->size)) {
            resp->result = SSL_ERR_INVALID_ARG;
            return;
        }
        memcpy(c->alpn_protos, (const void *)(uintptr_t)b->addr, (size_t)b->size);
        c->alpn_protos_len = (uint32_t)b->size;
#ifdef HAVE_OPENSSL
        if (c->ssl) {
            if (SSL_set_alpn_protos(c->ssl, c->alpn_protos, c->alpn_protos_len) != 0) {
                resp->result = SSL_ERR_INTERNAL;
                return;
            }
        }
#endif
        break;
    }
    case 27: { // GetNextAlpnProto(out_buf) -> {u32 SslAlpnProtoState, u32 len} [9.0.0+] (libnx ssl.c:859-875)
        IpcBuf *b = out_buf(req, 0);
        if (!b || !b->addr || !b->size) {
            resp->result = SSL_ERR_INVALID_ARG;
            return;
        }
        uint32_t state = SSL_ALPN_STATE_NO_SUPPORT;
        uint32_t len = 0;
#ifdef HAVE_OPENSSL
        if (c->ssl) {
            const unsigned char *proto = NULL;
            unsigned int plen = 0;
            SSL_get0_alpn_selected(c->ssl, &proto, &plen);
            if (proto && plen > 0) {
                if (b->size < plen) {
                    resp->result = SSL_ERR_INVALID_ARG;
                    return;
                }
                memcpy((void *)(uintptr_t)b->addr, proto, plen);
                state = SSL_ALPN_STATE_NEGOTIATED;
                len = plen;
            }
        }
#endif
        OUT(uint32_t, 0) = state;
        OUT(uint32_t, 4) = len;
        resp_size(resp, 8);
        break;
    }
    default:
        LOG("[ssl] IConnection unhandled cmd %u\n", req->cmd);
        resp_size(resp, 0x10);
        break;
    }
}

static void ssl_ctx_handler(Service *s, IpcReq *req, IpcResp *resp) {
    SslContext *ctx = (SslContext *)s->state;
    if (net_trace_enabled()) LOG("[ssl] IContext cmd %u\n", req->cmd);
    switch (req->cmd) {
    case 0:  // SetOption
    case 1:  // GetOption
        OUT(int32_t, 0) = 0;
        resp_size(resp, 4);
        break;
    case 2: {  // CreateConnection
        SslConn *c = calloc(1, sizeof *c);
        c->parent = ctx;
        c->bsd_fd = -1;
        c->verify_opt = 3;  // PeerCa | HostName
        c->io_mode = 1;     // blocking
#ifdef HAVE_OPENSSL
        if (ctx->ctx) c->ssl = SSL_new(ctx->ctx);
#endif
        ctx->conn_count++;
        Service *cs = service_new("ssl:IConnection", ssl_conn_handler, c);
        cs->on_close = ssl_conn_close;
        ipc_return_object(resp, cs);
        break;
    }
    case 3:  // GetConnectionCount
        OUT(uint32_t, 0) = (uint32_t)ctx->conn_count;
        resp_size(resp, 4);
        break;
    case 4: {  // ImportServerPki(u32 cert_format, in_buf) -> u64 id
        IpcBuf *b = in_buf(req, 0);
        uint32_t fmt = IN(uint32_t, 0);  // 1 = PEM, 2 = DER
#ifdef HAVE_OPENSSL
        if (ctx->ctx && b && b->addr && b->size) {
            X509_STORE *store = SSL_CTX_get_cert_store(ctx->ctx);
            if (fmt == 2) {
                const unsigned char *p = (const unsigned char *)(uintptr_t)b->addr;
                X509 *x = d2i_X509(NULL, &p, (long)b->size);
                if (x) { X509_STORE_add_cert(store, x); X509_free(x); }
            } else {
                BIO *bio = BIO_new_mem_buf((const void *)(uintptr_t)b->addr, (int)b->size);
                if (bio) {
                    X509 *x;
                    while ((x = PEM_read_bio_X509(bio, NULL, NULL, NULL)) != NULL) {
                        X509_STORE_add_cert(store, x);
                        X509_free(x);
                    }
                    BIO_free(bio);
                }
            }
        }
#else
        (void)b; (void)fmt;
#endif
        OUT(uint64_t, 0) = 1;
        resp_size(resp, 8);
        break;
    }
    case 8:  // RegisterInternalPki
        OUT(uint64_t, 0) = 1;
        resp_size(resp, 8);
        break;
    default:
        LOG("[ssl] IContext unhandled cmd %u\n", req->cmd);
        resp_size(resp, 0x10);
        break;
    }
}

// ---- LARECOMP_NEXTENDO_EXPERIMENT=npln-reference only: ISslService GetCertificates (2) / GetCertificateBufSize (3), the
// system's built-in CA certificates. Scarlet/Violet's gRPC runs TLS in the game's own OpenSSL and loads its roots
// through these calls (the Citron fork's log: the game asks for them right after resolving its NPLN tenant). The wiki
// (developers, "Switch 2 emulators and recomps"): such a game reads its authorities from the built-in certificates,
// "so serve ca_pem there too". So: CaCertificateId 2 (Nintendo Class 2 CA - G3) is the network-config CA with that
// subject - Nextendo's own "generated by Nextendo" root for NPLN hosts - and every other id answers status Removed with
// no data: PokeV ships no Nintendo certificate and makes none up. Layout (switchbrew BuiltInCertificateInfo, 0x18
// bytes): {s32 id, s32 status, u64 der_size, u64 der_offset from the buffer start}, one per id, an {All, Invalid}
// terminator, then the DER data. Off (or offline, or no network-config CA): the old unhandled answer.
#define CA_NINTENDO_CLASS2_G3 2
#define CERT_STATUS_REMOVED 0
#define CERT_STATUS_TRUSTED 1
static size_t class2_der(uint8_t *out, size_t cap) {
    size_t n = 0;
#ifdef HAVE_OPENSSL
    static char pem[32768];
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lk);
    if (nxe_network_active() && nxe_copy_ca(pem, sizeof pem)) {
        BIO *bio = BIO_new_mem_buf(pem, -1);
        for (X509 *x; !n && bio && (x = PEM_read_bio_X509(bio, NULL, NULL, NULL)); X509_free(x)) {
            char cn[128] = {0};
            X509_NAME_get_text_by_NID(X509_get_subject_name(x), NID_commonName, cn, sizeof cn);
            int len = strstr(cn, "Nintendo Class 2 CA - G3") ? i2d_X509(x, NULL) : 0;
            if (len > 0 && (size_t)len <= cap) {
                unsigned char *p = out;
                if (i2d_X509(x, &p) == len) n = (size_t)len;
            }
        }
        if (bio) BIO_free(bio);
        ERR_clear_error();
    }
    pthread_mutex_unlock(&lk);
#else
    (void)out, (void)cap;
#endif
    return n;
}

static bool builtin_certs(IpcReq *req, IpcResp *resp) {
    if (nxe_profile() != NXE_NPLN_REFERENCE || !net_is_enabled() || !nxe_network_active()) return false;
    IpcBuf *ib = in_buf(req, 0);
    if (!ib || !ib->addr || ib->size < 4) return false;
    size_t nid = ib->size / 4;
    if (nid > 64) nid = 64;
    const int32_t *ids = (const int32_t *)(uintptr_t)ib->addr;
    static uint8_t der[8192];
    static pthread_mutex_t dl = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&dl);
    size_t dlen = class2_der(der, sizeof der);
    size_t entries = 0, data = 0;
    for (size_t i = 0; i < nid; i++) {
        bool c2 = ids[i] == CA_NINTENDO_CLASS2_G3 || ids[i] == -1;  // (All: the one this profile has)
        entries++;
        if (c2 && dlen) data += dlen;
    }
    size_t need = (entries + 1) * 0x18 + data;
    char idlist[160] = {0};
    for (size_t i = 0, w = 0; i < nid && w + 12 < sizeof idlist; i++) w += (size_t)snprintf(idlist + w, sizeof idlist - w, "%s%d", i ? "," : "", ids[i]);
    if (req->cmd == 3) {  // GetCertificateBufSize -> u32
        OUT(uint32_t, 0) = (uint32_t)need;
        resp_size(resp, 4);
        LOG("[npln-stage] tls built-in CA size request: ids %s -> %zu bytes (Class 2 G3 from network-config: %s)\n", idlist, need,
            dlen ? "yes" : "no");
    } else {  // GetCertificates(in ids, out buffer) -> u32 entries
        IpcBuf *ob = out_buf(req, 0);
        if (!ob || !ob->addr || ob->size < need) {
            pthread_mutex_unlock(&dl);
            resp->result = MAKE_RESULT(123, 211);  // (buffer too small; logged below)
            LOG("[npln-stage] tls built-in CA request: game buffer too small (%zu < %zu)\n", ob ? (size_t)ob->size : 0, need);
            return true;
        }
        uint8_t *o = (uint8_t *)(uintptr_t)ob->addr;
        memset(o, 0, need);
        uint64_t off = (entries + 1) * 0x18;
        for (size_t i = 0; i < nid; i++) {
            uint8_t *e = o + i * 0x18;
            bool c2 = (ids[i] == CA_NINTENDO_CLASS2_G3 || ids[i] == -1) && dlen;
            int32_t id = ids[i] == -1 ? CA_NINTENDO_CLASS2_G3 : ids[i], st = c2 ? CERT_STATUS_TRUSTED : CERT_STATUS_REMOVED;
            uint64_t sz = c2 ? dlen : 0, at = c2 ? off : 0;
            memcpy(e, &id, 4), memcpy(e + 4, &st, 4), memcpy(e + 8, &sz, 8), memcpy(e + 16, &at, 8);
            if (c2) memcpy(o + off, der, dlen), off += dlen;
        }
        int32_t all = -1, inval = -1;  // terminator {All, Invalid, 0, 0}
        memcpy(o + entries * 0x18, &all, 4), memcpy(o + entries * 0x18 + 4, &inval, 4);
        OUT(uint32_t, 0) = (uint32_t)entries;
        resp_size(resp, 4);
        LOG("[npln-stage] tls built-in CA request: ids %s -> %zu entr%s, Class 2 G3 %s\n", idlist, entries,
            entries == 1 ? "y" : "ies", dlen ? "served from network-config (others: Removed)" : "unavailable (all Removed)");
    }
    pthread_mutex_unlock(&dl);
    return true;
}

SERVICE("ssl", ssl_service) {
    (void)s;
    if (net_trace_enabled()) LOG("[ssl] ISslService cmd %u (enabled=%d)\n", req->cmd, net_is_enabled());
    switch (req->cmd) {
    case 0: {  // CreateContext(u32 version, u64 pid)
        SslContext *ctx = calloc(1, sizeof *ctx);
        ctx->version = IN(uint32_t, 0);
#ifdef HAVE_OPENSSL
        ctx->ctx = SSL_CTX_new(TLS_client_method());
        if (ctx->ctx) {
            SSL_CTX_set_default_verify_paths(ctx->ctx);
            SSL_CTX_set_verify(ctx->ctx, SSL_VERIFY_PEER, NULL);
            const char *ca = net_ca_path();
            if (ca && *ca) {
                if (!SSL_CTX_load_verify_locations(ctx->ctx, ca, NULL)) {
                    LOG("[ssl] warning: failed to load net_ca_file '%s'\n", ca);
                }
            }
            // LARECOMP_NEXTENDO_EXPERIMENT: network-config's ca_pem trusted too (added to the system roots; peer and
            // hostname verification stay on)
            static char pem[32768];
            static pthread_mutex_t pem_lock = PTHREAD_MUTEX_INITIALIZER;
            pthread_mutex_lock(&pem_lock);
            if (nxe_network_active() && nxe_copy_ca(pem, sizeof pem)) {
                BIO *bio = BIO_new_mem_buf(pem, -1);
                X509_STORE *store = SSL_CTX_get_cert_store(ctx->ctx);
                int added = 0;
                for (X509 *x; bio && (x = PEM_read_bio_X509(bio, NULL, NULL, NULL)); X509_free(x))
                    added += X509_STORE_add_cert(store, x) == 1;
                if (bio) BIO_free(bio);
                ERR_clear_error();  // (the end of the PEM reads as an error)
                LOG("[nextendo-exp] tls: %d Nextendo CA certificate(s) trusted for this context\n", added);
            }
            pthread_mutex_unlock(&pem_lock);
        }
#endif
        Service *cs = service_new("ssl:IContext", ssl_ctx_handler, ctx);
        cs->on_close = ssl_ctx_close;
        ipc_return_object(resp, cs);
        break;
    }
    case 2:  // GetCertificates
    case 3:  // GetCertificateBufSize
        if (builtin_certs(req, resp)) break;
        LOG("[ssl] ISslService unhandled cmd %u\n", req->cmd);  // (unchanged when the profile is off)
        resp_size(resp, 0x10);
        break;
    case 5:  // SetInterfaceVersion
    case 6:  // FlushSessionCache
        break;
    default:
        LOG("[ssl] ISslService unhandled cmd %u\n", req->cmd);
        resp_size(resp, 0x10);
        break;
    }
}
