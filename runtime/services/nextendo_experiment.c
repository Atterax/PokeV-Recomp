// Opt-in Nextendo experiment (nextendo_experiment.h): candidate id_token envelopes and routing. Independent
// implementation; MKWMP (GPL-3.0) and Nextendo's PolyForm repositories were read for protocol facts only.
#include "nextendo_experiment.h"
#include "net_common.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// The BAAS issuer, audience and serial: first read in MKWMP v1.5.0, and since confirmed as the values Nextendo documents
// for every Switch game (wiki.nextendo.network/developers#sec-auth, the id_token claim table) - not Mario Kart World's own.
#define MKW_ISS "https://e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com"
#define MKW_AUD "ed9e2f05d286f7b8"
#define MKW_SN "XAW10000000000"
#define TOKEN_LIFE (3 * 60 * 60)  // exp = iat + 3 h (the wiki: "RS256, valid 3 hours")

NxeProfile nxe_profile_from_name(const char *name) {
    if (!name || !*name) return NXE_OFF;
    if (!strcmp(name, "mkwmp-envelope")) return NXE_MKWMP_ENVELOPE;
    if (!strcmp(name, "nnex-tv")) return NXE_NNEX_TV;
    if (!strcmp(name, "npln-reference")) return NXE_NPLN_REFERENCE;
    return NXE_OFF;
}

NxeProfile nxe_profile(void) {
    if (!net_is_enabled()) return NXE_OFF;
    const char *e = getenv("LARECOMP_NEXTENDO_EXPERIMENT");
    if (!e || !*e) return NXE_NPLN_REFERENCE;
    if (!strcmp(e, "off")) return NXE_OFF;
    NxeProfile p = nxe_profile_from_name(e);
    static int warned;
    if (p == NXE_OFF && !warned) {
        warned = 1;
        fprintf(stderr, "[nextendo-exp] unknown profile (known: npln-reference, mkwmp-envelope, nnex-tv, off): experiment off\n");
    }
    return p;
}

const char *nxe_profile_name(NxeProfile p) {
    switch (p) {
    case NXE_MKWMP_ENVELOPE: return "mkwmp-envelope";
    case NXE_NNEX_TV: return "nnex-tv";
    case NXE_NPLN_REFERENCE: return "npln-reference";
    default: return "off";
    }
}

static size_t b64url(const uint8_t *in, size_t n, char *out, size_t cap) {
    static const char k[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t w = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        int chars = i + 2 < n ? 4 : i + 1 < n ? 3 : 2;
        for (int c = 0; c < chars; c++) {
            if (w + 1 >= cap) return 0;
            out[w++] = k[(v >> (18 - 6 * c)) & 63];
        }
    }
    out[w] = 0;
    return w;
}

// a stable 64-bit value per (pid, tag): splitmix64 rounds. Only "the same every token of one account" is wanted (a
// console's sub and device id do not change); not a secret, not reversible on purpose
static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}
static uint64_t pid_tag(uint64_t pid, uint64_t tag) { return mix(mix(pid ^ tag) + tag); }

static int printable_token(const char *s) {  // (nextendo_id_token.c checked the nx2 shape; this guards JSON)
    if (!s || !*s) return 0;
    for (; *s; s++)
        if ((unsigned char)*s < 0x21 || (unsigned char)*s > 0x7e || *s == '"' || *s == '\\') return 0;
    return 1;
}
static int safe_version(const char *s) {
    if (!s || !*s || strlen(s) > 16) return 0;
    for (; *s; s++)
        if (!isdigit((unsigned char)*s) && *s != '.') return 0;
    return 1;
}

size_t nxe_build(NxeProfile p, const NxeInput *in, char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!out || !in || p == NXE_OFF || !in->pid || in->iat <= 0 || !printable_token(in->nex_token) ||
        !safe_version(in->title_version))
        return 0;
    static const char header[] = "{\"alg\":\"RS256\",\"typ\":\"JWT\"}";
    size_t tl = strlen(in->nex_token);
    size_t ccap = tl + 1024;
    char *claims = malloc(ccap);
    if (!claims) return 0;
    char jti[37];
    const uint8_t *u = in->jti;
    snprintf(jti, sizeof jti, "%02x%02x%02x%02x-%02x%02x-4%01x%02x-%01x%01x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1],
             u[2], u[3], u[4], u[5], u[6] & 15, u[7], 8 | (u[8] & 3), u[8] >> 4 & 15, u[9], u[10], u[11], u[12], u[13],
             u[14], u[15]);
    long long iat = (long long)in->iat, exp = iat + TOKEN_LIFE;
    int n;
    if (p == NXE_MKWMP_ENVELOPE) {
        char sub[17], di[17];
        snprintf(sub, sizeof sub, "%016llx", (unsigned long long)pid_tag(in->pid, 0x737562 /* "sub" */));
        snprintf(di, sizeof di, "%016llx", (unsigned long long)pid_tag(in->pid, 0x6469 /* "di" */));
        n = snprintf(claims, ccap,
                     "{\"iss\":\"" MKW_ISS "\",\"aud\":\"" MKW_AUD "\",\"typ\":\"id_token\",\"sub\":\"%s\",\"jti\":\"%s\","
                     "\"di\":\"%s\",\"bs:did\":\"%s\",\"sn\":\"" MKW_SN "\",\"hm\":true,\"tv\":\"%s\",\"iat\":%lld,"
                     "\"exp\":%lld,\"nnex\":\"%s\"}",
                     sub, jti, di, di, in->title_version, iat, exp, in->nex_token);
    } else {
        n = snprintf(claims, ccap, "{\"typ\":\"id_token\",\"jti\":\"%s\",\"tv\":\"%s\",\"iat\":%lld,\"exp\":%lld,\"nnex\":\"%s\"}",
                     jti, in->title_version, iat, exp, in->nex_token);
    }
    size_t w = 0, k;
    int ok = n > 0 && (size_t)n < ccap;
    if (ok && (k = b64url((const uint8_t *)header, sizeof header - 1, out, cap))) w = k; else ok = 0;
    if (ok && w + 1 < cap) out[w++] = '.'; else ok = 0;
    if (ok && (k = b64url((const uint8_t *)claims, (size_t)n, out + w, cap - w))) w += k; else ok = 0;
    if (ok && w + 1 < cap) out[w++] = '.'; else ok = 0;
    if (ok && (k = b64url(in->sig, sizeof in->sig, out + w, cap - w))) w += k; else ok = 0;
    volatile char *vc = claims;  // (the nx2 was in it)
    for (size_t i = 0; i < ccap; i++) vc[i] = 0;
    free(claims);
    if (!ok) {
        volatile char *vo = out;
        for (size_t i = 0; i < cap; i++) vo[i] = 0;
        return 0;
    }
    out[w] = 0;
    return w;
}

uint64_t nxe_account_id(uint64_t pid) {
    // npln-reference: the Nextendo PID itself (the wiki's integration guide: "The NSA (account id) presented to the game
    // is the pid", Animal Crossing excepted; Ryujinx-Nextendo v1.10.7 ManagerServer.NetworkServiceAccountIdFor agrees).
    if (nxe_profile() == NXE_NPLN_REFERENCE) return pid;
    // the older candidate profiles: "PV" in the top 16 bits over the low 48 of the pid (PokeV's own guess, which the
    // documentation contradicts - kept only so those profiles stay what they were)
    return pid ? 0x5056ull << 48 | (pid & 0xffffffffffffull) : 0;
}

// ---- title version and network routing (in memory, under one lock)
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_tv[24];
static char g_server[256], g_nat[256];
static char *g_ca;

void nxe_set_title_version(const char *v) {
    pthread_mutex_lock(&g_lock);
    snprintf(g_tv, sizeof g_tv, "%s", v && safe_version(v) ? v : "");
    pthread_mutex_unlock(&g_lock);
}
const char *nxe_title_version(void) { return g_tv[0] ? g_tv : NULL; }  // (set once at boot, before any game thread)

static int g_scarlet;  // (set once at boot, like g_tv)
void nxe_set_title_slot(const char *slot) { g_scarlet = slot && !strcmp(slot, "scarlet"); }
int nxe_title_is_scarlet(void) { return g_scarlet; }

// ---- npln-reference: the RS256 id_token (header and claims: wiki.nextendo.network/developers#sec-auth and
// /integration step 4; kid and jku as Nextendo's reference client sends them)
#define BAAS_ISS "https://e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com"
#define BAAS_JKU BAAS_ISS "/1.0.0/certificates"
#define SCARLET_APP_ID "0100A3D008C5C000"

#ifdef HAVE_OPENSSL
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

static EVP_PKEY *g_key;
static pthread_once_t g_key_once = PTHREAD_ONCE_INIT;
static void make_key(void) {  // RSA-2048, in memory only, once per process
    EVP_PKEY_CTX *k = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    EVP_PKEY *key = NULL;
    if (k && EVP_PKEY_keygen_init(k) == 1 && EVP_PKEY_CTX_set_rsa_keygen_bits(k, 2048) == 1 && EVP_PKEY_keygen(k, &key) == 1)
        g_key = key;
    EVP_PKEY_CTX_free(k);
}
static EVP_PKEY *signing_key(void) {
    pthread_once(&g_key_once, make_key);
    return g_key;
}

static int rand_hex(char *out, size_t nbytes) {  // nbytes random bytes as lower-case hex (out: 2 * nbytes + 1)
    uint8_t b[32];
    if (nbytes > sizeof b || RAND_bytes(b, (int)nbytes) != 1) return 0;
    for (size_t i = 0; i < nbytes; i++) snprintf(out + 2 * i, 3, "%02x", b[i]);
    return 1;
}

size_t nxe_build_signed(const NxeSignedInput *in, char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    EVP_PKEY *key = signing_key();
    if (!out || !in || !key || in->iat <= 0 || !printable_token(in->nex_token) || !safe_version(in->title_version))
        return 0;
    static const char header[] = "{\"alg\":\"RS256\",\"kid\":\"nextendo-baas-key-1\",\"typ\":\"id_token\"}";
    char sub[33], di[33], did[33];
    uint8_t u[16];
    if (!rand_hex(sub, 16) || !rand_hex(di, 16) || !rand_hex(did, 16) || RAND_bytes(u, sizeof u) != 1) return 0;
    char jti[37];
    snprintf(jti, sizeof jti, "%02x%02x%02x%02x-%02x%02x-4%01x%02x-%01x%01x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2],
             u[3], u[4], u[5], u[6] & 15, u[7], 8 | (u[8] & 3), u[8] >> 4 & 15, u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    size_t ccap = strlen(in->nex_token) + 1024;
    char *claims = malloc(ccap);
    if (!claims) return 0;
    long long iat = (long long)in->iat;
    int n = snprintf(claims, ccap,
                     "{\"iss\":\"" BAAS_ISS "\",\"aud\":\"" MKW_AUD "\",\"typ\":\"id_token\",\"sub\":\"%s\",\"jti\":\"%s\","
                     "\"di\":\"%s\",\"bs:did\":\"%s\",\"sn\":\"" MKW_SN "\",\"hm\":true,\"jku\":\"" BAAS_JKU "\",%s"
                     "\"tv\":\"%s\",\"nnex\":\"%s\",\"iat\":%lld,\"exp\":%lld}",
                     sub, jti, di, did, in->scarlet ? "\"app_id\":\"" SCARLET_APP_ID "\"," : "", in->title_version,
                     in->nex_token, iat, iat + TOKEN_LIFE);
    size_t w = 0, k;
    int ok = n > 0 && (size_t)n < ccap;
    if (ok && (k = b64url((const uint8_t *)header, sizeof header - 1, out, cap))) w = k; else ok = 0;
    if (ok && w + 1 < cap) out[w++] = '.'; else ok = 0;
    if (ok && (k = b64url((const uint8_t *)claims, (size_t)n, out + w, cap - w))) w += k; else ok = 0;
    uint8_t sig[512];
    size_t siglen = sizeof sig;
    if (ok) {  // RS256 = RSASSA-PKCS1-v1_5 over SHA-256 of "<header>.<payload>" (the b64url text)
        EVP_MD_CTX *md = EVP_MD_CTX_new();
        ok = md && EVP_DigestSignInit(md, NULL, EVP_sha256(), NULL, key) == 1 &&
             EVP_DigestSign(md, sig, &siglen, (const unsigned char *)out, w) == 1;
        EVP_MD_CTX_free(md);
    }
    if (ok && w + 1 < cap) out[w++] = '.'; else ok = 0;
    if (ok && (k = b64url(sig, siglen, out + w, cap - w))) w += k; else ok = 0;
    volatile char *vc = claims;  // (the nx2 was in it)
    for (size_t i = 0; i < ccap; i++) vc[i] = 0;
    free(claims);
    if (!ok) {
        volatile char *vo = out;
        for (size_t i = 0; i < cap; i++) vo[i] = 0;
        return 0;
    }
    out[w] = 0;
    return w;
}

size_t nxe_signing_public_der(uint8_t *out, size_t cap) {
    EVP_PKEY *key = signing_key();
    int n = key ? i2d_PUBKEY(key, NULL) : 0;
    if (n <= 0 || !out || (size_t)n > cap) return 0;
    unsigned char *p = out;
    return i2d_PUBKEY(key, &p) == n ? (size_t)n : 0;
}
#else
size_t nxe_build_signed(const NxeSignedInput *in, char *out, size_t cap) {  // no OpenSSL: no signing, no token
    (void)in;
    if (out && cap) out[0] = 0;
    return 0;
}
size_t nxe_signing_public_der(uint8_t *out, size_t cap) { (void)out, (void)cap; return 0; }
#endif

void nxe_set_network(const char *server_host, const char *nat_host, const char *ca_pem) {
    pthread_mutex_lock(&g_lock);
    snprintf(g_server, sizeof g_server, "%s", server_host ? server_host : "");
    snprintf(g_nat, sizeof g_nat, "%s", nat_host ? nat_host : "");
    free(g_ca);
    g_ca = ca_pem && *ca_pem ? strdup(ca_pem) : NULL;
    pthread_mutex_unlock(&g_lock);
}
void nxe_clear_network(void) { nxe_set_network(NULL, NULL, NULL); }
int nxe_network_active(void) {
    pthread_mutex_lock(&g_lock);
    int on = g_server[0] && g_nat[0];
    pthread_mutex_unlock(&g_lock);
    return on;
}

static int ends_ci(const char *s, size_t n, const char *suf) {
    size_t m = strlen(suf);
    return n >= m && !strncasecmp(s + n - m, suf, m);
}

int nxe_redirect(const char *host, char *out, size_t cap) {
    if (!host || !*host || !out || !cap) return 0;
    size_t n = strlen(host);
    if (n && host[n - 1] == '.') n--;  // (a trailing dot does not matter)
    int nat = n > 6 && !strncasecmp(host, "nncs2-", 6) && ends_ci(host, n, ".n.n.srv.nintendo.net");
    int nintendo = nat || ends_ci(host, n, ".nintendo.net") || ends_ci(host, n, ".nintendo.com") ||
                   ends_ci(host, n, ".nintendo.co.jp") || (n == 12 && !strncasecmp(host, "nintendo.net", 12)) ||
                   (n == 12 && !strncasecmp(host, "nintendo.com", 12)) || (n == 14 && !strncasecmp(host, "nintendo.co.jp", 14));
    if (!nintendo) return 0;
    pthread_mutex_lock(&g_lock);
    const char *to = nat ? g_nat : g_server;
    int ok = to[0] != 0;
    if (ok) snprintf(out, cap, "%s", to);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int nxe_copy_ca(char *out, size_t cap) {
    pthread_mutex_lock(&g_lock);
    int ok = g_ca && strlen(g_ca) < cap;
    if (ok) memcpy(out, g_ca, strlen(g_ca) + 1);
    pthread_mutex_unlock(&g_lock);
    return ok;
}
