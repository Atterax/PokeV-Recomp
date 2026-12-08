// LARECOMP_NET_TLS_TRACE=1 only: the TLS handshake's plaintext structure on the Nextendo/NPLN sockets, for the log.
// Record types, handshake message types, versions, cipher suite and extension numbers, ALPN names and the curve -
// never bytes of a certificate, key share, random, session or application data, and of the SNI only its length and
// whether it names the original Nintendo host (the tenant id stays out). Parsing stops at the first ChangeCipherSpec
// or encrypted record: what follows is not readable here, by design.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct TlsPeek TlsPeek;

bool tlsp_enabled(void);
// dir: 0 = sent by the game, 1 = received. *st is allocated on first use; tlsp_free when the socket goes.
void tlsp_feed(TlsPeek **st, int fd, int dir, const void *data, size_t n);
void tlsp_free(TlsPeek *st);
