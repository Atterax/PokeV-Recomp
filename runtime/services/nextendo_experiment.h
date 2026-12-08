// Opt-in experiment: candidate BAAS id_token envelopes and Nextendo network routing for Scarlet/Violet.
// Controlled by net_enabled (the Launcher's Enable Nextendo Online BETA toggle): OFF -> NXE_OFF regardless of
// environment; ON -> NXE_NPLN_REFERENCE by default, unless LARECOMP_NEXTENDO_EXPERIMENT overrides it ("off",
// "npln-reference", "mkwmp-envelope", "nnex-tv"). Off, nothing here changes acc, DNS or TLS.
//
// Evidence (docs/investigations/NEXTENDO_BAAS_AUTH_BLOCKER.md, "Candidate harness"):
//   - MKWMP v1.5.0 (GPL-3.0; facts only, no code): its mod gives Mario Kart World a JWT {"alg":"RS256","typ":"JWT"}
//     with 64 random signature bytes and claims iss/aud/typ/sub/jti/di/bs:did/sn/hm/tv/iat/exp(3 h)/nnex; "only nnex
//     is trusted", "the server reads nnex and tv". iss/aud/sn are MKW's values: UNVERIFIED for Scarlet/Violet.
//   - NextendoNetwork/nextendo-nex authbinding.go: the server decodes the JWT payload unverified and reads nnex and tv.
//   - Scarlet/Violet 4.0.0's own code uses nn::npln::NsaIdTokenRetriever (Ensure -> Load -> GetNetworkServiceAccountId,
//     then /nn.npln.auth.v1.Auth/*) - the NPLN library MKW uses - and holds no baas.nintendo.com issuer of its own.
// Never logs a token, a claim, the PID or the username: profile name, stage and generic result only.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum NxeProfile {
    NXE_OFF = 0,
    NXE_MKWMP_ENVELOPE,  // "mkwmp-envelope": MKWMP's reference claim set (MKW iss/aud/sn), tv = this game's version
    NXE_NNEX_TV,         // "nnex-tv": typ/iat/exp/tv/nnex only - what nextendo-nex reads; one factor changed
    // "npln-reference": what Nextendo's own client does for Scarlet/Violet (Ryujinx-Nextendo v1.10.7, tag v1.10.7 =
    // commit 40f1d674, read for behaviour only - no code) and what wiki.nextendo.network/developers#sec-auth documents:
    // GetNetworkServiceAccountId = the Nextendo PID, an RS256-signed id_token (header typ id_token, claims below, 3 h),
    // app_id only for Scarlet (it shares Violet's NPLN tenant), and LoadNetworkServiceLicenseKindAsync -> Subscribed.
    // That last one is the reference client's answer, NOT a Nintendo Switch Online check: nothing verifies a licence.
    NXE_NPLN_REFERENCE,
} NxeProfile;

NxeProfile nxe_profile(void);                 // NXE_OFF when !net_is_enabled(); else NXE_NPLN_REFERENCE or LARECOMP_NEXTENDO_EXPERIMENT override
NxeProfile nxe_profile_from_name(const char *name);
const char *nxe_profile_name(NxeProfile p);

typedef struct NxeInput {
    uint64_t pid;               // the real PID of the launcher session
    const char *nex_token;      // the server-issued nx2 token (shape-checked by nextendo_id_token.c)
    const char *title_version;  // the running game's version from its build id (runtime/game_identity.h), e.g. "4.0.0"
    int64_t iat;                // Unix seconds
    uint8_t jti[16];            // random (a v4 UUID)
    uint8_t sig[64];            // random filler: MKWMP's evidence is that nobody verifies it
} NxeInput;

// Compact JWT, no NUL counted. 0 when a field is missing/unsafe or it does not fit `cap` (out then holds "").
size_t nxe_build(NxeProfile p, const NxeInput *in, char *out, size_t cap);

// GetNetworkServiceAccountId under the experiment: one stable non-zero id per PID (MKWMP: Pia's station id must
// differ between players; the NPLN server derives its own ids from the PID). PokeV's own tag, not MKWMP's.
uint64_t nxe_account_id(uint64_t pid);

// The running game's version (main.c boot), for the tv claim. NULL/empty until set.
void nxe_set_title_version(const char *v);
const char *nxe_title_version(void);
// The running game's slot (GameIdentity.slot: "violet" / "scarlet"), for app_id. NULL/empty until set.
void nxe_set_title_slot(const char *slot);
int nxe_title_is_scarlet(void);

// ---- npln-reference: the signed id_token (HAVE_OPENSSL builds; 0 / no key elsewhere)
// Header {"alg":"RS256","kid":"nextendo-baas-key-1","typ":"id_token"}; claims iss/aud/typ/sub/jti/di/bs:did/sn/hm/
// jku/[app_id]/tv/nnex/iat/exp(iat + 3 h). The RSA-2048 key is made in memory on first use, once per process, and
// never written anywhere (the reference client does the same when no key is injected; the wiki: "never ship a private
// key"). It is not Nextendo's key, so a verifier that fetches the jku JWKS would refuse it; for NPLN the wiki says only
// the nx2 in nnex is trusted. sub/di/bs:did/jti are fresh random values per token, as the reference does.
typedef struct NxeSignedInput {
    const char *nex_token;      // the server-issued nx2 (shape-checked by nextendo_id_token.c), never made up
    const char *title_version;  // "4.0.0"
    int scarlet;                // 1: add app_id 0100A3D008C5C000
    int64_t iat;                // Unix seconds
} NxeSignedInput;
size_t nxe_build_signed(const NxeSignedInput *in, char *out, size_t cap);
// The signing key's public half (DER SubjectPublicKeyInfo) - for tests and nothing else; 0 when there is no key.
size_t nxe_signing_public_der(uint8_t *out, size_t cap);

// ---- npln-reference network diagnostics and the "lost address" fallback (net_common.c, bsd.c)
// sfdnsres records a redirected NPLN/NCS host's resolved address here (an address, a class, never the name).
typedef enum NxeHostClass { NXE_HOST_OTHER = 0, NXE_HOST_NPLN, NXE_HOST_NCS, NXE_HOST_NINTENDO } NxeHostClass;
NxeHostClass nxe_host_class(const char *host);
const char *nxe_host_class_name(NxeHostClass c);
void nxe_note_resolved(NxeHostClass c, const void *sockaddr, size_t len);
// The class of an address sfdnsres resolved for a redirected host (NXE_HOST_OTHER when unknown).
NxeHostClass nxe_class_of(const void *sockaddr, size_t len);

// Independent NNCS1/NNCS2 classification for UDP NAT-check summaries (parallel to NxeHostClass so sharing an IP with
// the NPLN tenant never overwrites the NNCS1 tag). Matches (family, ip, port) first when port != 0, else wildcard port 0.
typedef enum NxeNncsServer { NXE_NNCS_NONE = 0, NXE_NNCS_1 = 1, NXE_NNCS_2 = 2 } NxeNncsServer;
NxeNncsServer nxe_nncs_server(const char *host);
void nxe_note_nncs_resolved(NxeNncsServer srv, const void *sockaddr, size_t len);
NxeNncsServer nxe_nncs_of(const void *sockaddr, size_t len);
void nxe_nncs_reset(void);
// npln-reference only: a TCP connect to an unspecified address (0.0.0.0 / ::) on port 443 after an NPLN host was
// resolved gets that resolved address (Nextendo's documented symptom: the game's gRPC loses the address, keeps the
// port). Rewrites *sockaddr in place (same family; v4 -> v4-mapped v6 on a v6 socket); 1 when it did.
int nxe_fix_lost_address(void *sockaddr, size_t len);

// Routing from the launcher's network-config (set by nextendo_auth_publish_to_runtime only while a profile is on).
void nxe_set_network(const char *server_host, const char *nat_host, const char *ca_pem);
void nxe_clear_network(void);
int nxe_network_active(void);
// MKWMP contract §5: nncs2-*.n.n.srv.nintendo.net -> nat host; other *.nintendo.net / *.nintendo.com /
// *.nintendo.co.jp (and the bare domains) -> server host; anything else unchanged. 1 when redirected.
int nxe_redirect(const char *host, char *out, size_t cap);
// The session CA (PEM) into out; 1 when there is one.
int nxe_copy_ca(char *out, size_t cap);

#ifdef __cplusplus
}
#endif
