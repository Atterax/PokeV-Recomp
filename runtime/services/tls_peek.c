// LARECOMP_NET_TLS_TRACE=1: the plaintext structure of the TLS handshake on the Nextendo/NPLN sockets (tls_peek.h).
// Why: the 2026-12-03 runs saw 213 bytes out, ~1920 in, 126 out, then the peer's FIN (RecvMMsg, room 6272, 0 bytes),
// and sizes alone cannot say which handshake messages those were. Only numbers and protocol names are logged.
#include "tls_peek.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "net_common.h"

#define TLSP_CAP 24576

struct TlsPeek {
    uint8_t rec[2][TLSP_CAP];  // bytes of records not yet complete
    size_t rlen[2];
    uint8_t hs[2][TLSP_CAP];  // handshake bytes not yet a complete message
    size_t hlen[2];
    bool stop[2];
};

bool tlsp_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_NET_TLS_TRACE");
        on = e && *e && strcmp(e, "0") != 0;
    }
    return on;
}

static const char *dname(int dir) { return dir ? "rx" : "tx"; }

static const char *hs_name(unsigned t) {
    switch (t) {
    case 1: return "ClientHello";
    case 2: return "ServerHello";
    case 4: return "NewSessionTicket";
    case 8: return "EncryptedExtensions";
    case 11: return "Certificate";
    case 12: return "ServerKeyExchange";
    case 13: return "CertificateRequest";
    case 14: return "ServerHelloDone";
    case 15: return "CertificateVerify";
    case 16: return "ClientKeyExchange";
    case 20: return "Finished";
    case 22: return "CertificateStatus";
    default: return "other";
    }
}

static unsigned u16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }
static size_t u24(const uint8_t *p) { return (size_t)p[0] << 16 | (size_t)p[1] << 8 | p[2]; }

// appends "a,b,c" of 16-bit values (hex) to out
static void list16(char *out, size_t cap, const uint8_t *p, size_t n) {
    size_t w = strlen(out);
    for (size_t i = 0; i + 1 < n && w + 8 < cap; i += 2) w += (size_t)snprintf(out + w, cap - w, "%s%04x", i ? "," : "", u16(p + i));
}

// the extensions block: numbers, and the few values that are protocol facts (ALPN, versions, groups, SNI length)
static void exts(int fd, int dir, const char *who, const uint8_t *p, size_t n) {
    char ids[512] = "", alpn[160] = "", vers[96] = "", groups[160] = "", sni[96] = "", sigs[400] = "", pf[48] = "", flags[96] = "";
    size_t w = 0;
    while (n >= 4) {
        unsigned t = u16(p), l = u16(p + 2);
        if (l > n - 4) break;
        const uint8_t *v = p + 4;
        w += (size_t)snprintf(ids + w, sizeof ids - w, "%s%u", w ? "," : "", t);
        if (w >= sizeof ids) w = sizeof ids - 1;
        if (t == 16 && l >= 2) {  // ALPN: protocol names (h2, grpc-exp...)
            size_t q = 2, aw = 0;
            while (q < l && aw + 24 < sizeof alpn) {
                unsigned nl = v[q++];
                if (q + nl > l) break;
                aw += (size_t)snprintf(alpn + aw, sizeof alpn - aw, "%s", aw ? "," : "");
                for (unsigned k = 0; k < nl && k < 16 && aw + 2 < sizeof alpn; k++)
                    alpn[aw++] = v[q + k] >= 0x21 && v[q + k] < 0x7f ? (char)v[q + k] : '?';
                alpn[aw] = 0;
                q += nl;
            }
        } else if (t == 43) {  // supported_versions: a list (client) or the one chosen (server)
            if (dir == 0 && l >= 1) list16(vers, sizeof vers, v + 1, v[0] <= l - 1 ? v[0] : l - 1);
            else if (l == 2) list16(vers, sizeof vers, v, 2);
        } else if (t == 13 && l >= 2) {  // signature_algorithms (client): the scheme numbers, in order
            list16(sigs, sizeof sigs, v + 2, u16(v) <= l - 2u ? u16(v) : l - 2u);
        } else if (t == 11 && l >= 1) {  // ec_point_formats
            size_t pw = 0;
            for (unsigned k = 0; k < v[0] && k + 1u < l && pw + 6 < sizeof pf; k++) pw += (size_t)snprintf(pf + pw, sizeof pf - pw, "%s%u", k ? "," : "", v[1 + k]);
        } else if (t == 23 || t == 35 || t == 22 || t == 65281 || t == 5) {  // EMS, ticket, ETM, reneg, status_request
            size_t fw = strlen(flags);
            snprintf(flags + fw, sizeof flags - fw, "%s%s(%u bytes)", fw ? "," : "",
                     t == 23 ? "extended_master_secret" : t == 35 ? "session_ticket" : t == 22 ? "encrypt_then_mac"
                     : t == 5 ? "status_request" : "renegotiation_info", l);
        } else if (t == 10 && l >= 2) {  // supported_groups
            list16(groups, sizeof groups, v + 2, u16(v) <= l - 2u ? u16(v) : l - 2u);
        } else if (t == 0 && l >= 5 && dir == 0) {  // SNI: its length and whether it is the original host - not the name
            size_t hl = u16(v + 3);
            if (hl <= l - 5u) {
                const char *suf = ".srv.nintendo.net";
                size_t sl = strlen(suf);
                bool nin = hl >= sl && !memcmp(v + 5 + hl - sl, suf, sl);
                snprintf(sni, sizeof sni, "%zu bytes, %s", hl, nin ? "the original *.srv.nintendo.net name" : "another name");
            }
        } else if (t == 0 && dir == 1) {
            snprintf(sni, sizeof sni, "acknowledged by the server");
        }
        p += 4 + l, n -= 4 + l;
    }
    LOG("[tls-peek] fd %d %s %s extensions [%s]%s%s%s%s%s%s%s%s%s%s%s%s%s%s\n", fd, dname(dir), who, ids, *alpn ? "; ALPN " : "",
        alpn, *vers ? "; versions " : "", vers, *groups ? "; groups " : "", groups, *sni ? "; SNI " : "", sni,
        *sigs ? "; signature_algorithms " : "", sigs, *pf ? "; point formats " : "", pf, *flags ? "; " : "", flags);
}

static void hello(int fd, int dir, unsigned type, const uint8_t *b, size_t n) {
    if (n < 2 + 32 + 1) return;
    unsigned ver = u16(b);
    size_t q = 34, sid = b[q];
    q += 1 + sid;
    char line[640] = "";
    if (type == 1) {
        if (q + 2 > n) return;
        size_t cl = u16(b + q);
        if (q + 2 + cl > n) return;
        list16(line, sizeof line, b + q + 2, cl);
        q += 2 + cl;
        if (q + 1 > n) return;
        q += 1 + b[q];  // compression methods
        LOG("[tls-peek] fd %d %s ClientHello: legacy version %04x, session id %zu bytes, %zu cipher suites [%s]\n", fd,
            dname(dir), ver, sid, cl / 2, line);
    } else {
        if (q + 3 > n) return;
        LOG("[tls-peek] fd %d %s ServerHello: legacy version %04x, cipher suite %04x, session id %zu bytes\n", fd, dname(dir),
            ver, u16(b + q), sid);
        q += 3;
    }
    if (q + 2 <= n && q + 2 + u16(b + q) <= n) exts(fd, dir, type == 1 ? "ClientHello" : "ServerHello", b + q + 2, u16(b + q));
}

static void handshake_msgs(TlsPeek *s, int fd, int dir) {
    size_t q = 0;
    uint8_t *h = s->hs[dir];
    while (s->hlen[dir] - q >= 4) {
        unsigned t = h[q];
        size_t l = u24(h + q + 1);
        if (l > s->hlen[dir] - q - 4) break;  // (more in the next record)
        const uint8_t *b = h + q + 4;
        if (t == 1 || t == 2) hello(fd, dir, t, b, l);
        else if (t == 11 && l >= 3) {
            size_t tot = u24(b), k = 3, c = 0;
            while (k + 3 <= 3 + tot && k + 3 <= l) k += 3 + u24(b + k), c++;
            LOG("[tls-peek] fd %d %s Certificate: %zu certificate(s)%s\n", fd, dname(dir), c, c ? "" : " (none: no client certificate)");
        } else if (t == 12 && l >= 4 && b[0] == 3)
            LOG("[tls-peek] fd %d %s ServerKeyExchange: ECDHE, named group %04x\n", fd, dname(dir), u16(b + 1));
        else if (t == 13) {
            LOG("[tls-peek] fd %d %s CertificateRequest: the server asks for a client certificate (%zu bytes)\n", fd, dname(dir), l);
        } else
            LOG("[tls-peek] fd %d %s handshake %s (%u), %zu bytes\n", fd, dname(dir), hs_name(t), t, l);
        q += 4 + l;
    }
    memmove(h, h + q, s->hlen[dir] - q);
    s->hlen[dir] -= q;
}

void tlsp_feed(TlsPeek **st, int fd, int dir, const void *data, size_t n) {
    if (!tlsp_enabled() || !data || !n || dir < 0 || dir > 1) return;
    if (!*st && !(*st = calloc(1, sizeof **st))) return;
    TlsPeek *s = *st;
    if (s->stop[dir]) return;
    if (n > TLSP_CAP - s->rlen[dir]) {
        LOG("[tls-peek] fd %d %s: more plaintext than tracked; stopped\n", fd, dname(dir));
        s->stop[dir] = true;
        return;
    }
    memcpy(s->rec[dir] + s->rlen[dir], data, n);
    s->rlen[dir] += n;
    size_t q = 0;
    uint8_t *r = s->rec[dir];
    while (s->rlen[dir] - q >= 5 && !s->stop[dir]) {
        unsigned ct = r[q], ver = u16(r + q + 1), rl = u16(r + q + 3);
        if (ct < 20 || ct > 24) {
            LOG("[tls-peek] fd %d %s: not a TLS record (type %u); stopped\n", fd, dname(dir), ct);
            s->stop[dir] = true;
            break;
        }
        if (rl > s->rlen[dir] - q - 5) break;
        const uint8_t *b = r + q + 5;
        if (ct == 22) {
            LOG("[tls-peek] fd %d %s record handshake, version %04x, %u bytes\n", fd, dname(dir), ver, rl);
            if (rl <= TLSP_CAP - s->hlen[dir]) {
                memcpy(s->hs[dir] + s->hlen[dir], b, rl);
                s->hlen[dir] += rl;
                handshake_msgs(s, fd, dir);
            }
        } else if (ct == 21 && rl == 2) {
            LOG("[tls-peek] fd %d %s record alert (plaintext): level %u, description %u\n", fd, dname(dir), b[0], b[1]);
        } else if (ct == 20) {
            LOG("[tls-peek] fd %d %s record ChangeCipherSpec; the rest of this direction is encrypted (%u bytes after it "
                "in this read, not parsed)\n", fd, dname(dir), (unsigned)(s->rlen[dir] - q - 5 - rl));
            // the encrypted records' types and sizes are still public
            size_t k = q + 5 + rl;
            while (s->rlen[dir] - k >= 5 && u16(r + k + 3) <= s->rlen[dir] - k - 5) {
                LOG("[tls-peek] fd %d %s encrypted record type %u, %u bytes (a Finished, if it follows ChangeCipherSpec)\n",
                    fd, dname(dir), r[k], u16(r + k + 3));
                k += 5 + u16(r + k + 3);
            }
            s->stop[dir] = true;
        } else {
            LOG("[tls-peek] fd %d %s record type %u (%s), %u bytes; not parsed further\n", fd, dname(dir), ct,
                ct == 23 ? "application data / encrypted" : ct == 21 ? "alert, encrypted" : "other", rl);
            s->stop[dir] = true;
        }
        q += 5 + rl;
    }
    if (q) {
        memmove(r, r + q, s->rlen[dir] - q);
        s->rlen[dir] -= q;
    }
    if (s->stop[dir]) memset(s->rec[dir], 0, TLSP_CAP), memset(s->hs[dir], 0, TLSP_CAP), s->rlen[dir] = s->hlen[dir] = 0;
}

void tlsp_free(TlsPeek *st) {
    if (!st) return;
    memset(st, 0, sizeof *st);  // (handshake bytes do not outlive the socket)
    free(st);
}
