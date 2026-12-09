/* Independently implemented Nextendo desktop OAuth client. No tokens or
 * account identifiers are written to logs, URLs, or persistent storage. */
#include "nextendo_auth.h"

#include "net_common.h"
#include "nextendo_id_token.h"
#include "nextendo_experiment.h"
#include "nextendo_grpc_roots.h"
#include <pthread.h>
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#define AUTH_CLOSE closesocket
#define AUTH_ERR() WSAGetLastError()
#define AUTH_TIMED_OUT() (WSAGetLastError() == WSAETIMEDOUT)
#define AUTH_SLEEP(ms) Sleep(ms)
#define auth_strncasecmp _strnicmp
typedef int auth_socklen_t;
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/time.h>
#include <strings.h>
#define AUTH_CLOSE close
#define AUTH_ERR() errno
#define AUTH_TIMED_OUT() (errno == EAGAIN || errno == EWOULDBLOCK)
#define AUTH_SLEEP(ms) usleep((ms) * 1000)
#define auth_strncasecmp strncasecmp
typedef socklen_t auth_socklen_t;
#endif

#ifdef HAVE_OPENSSL
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

#define CLIENT_ID "nxc_OOLKqZIBIzRS"
#define AUTH_BASE "https://nextendo.network"
#define HTTP_LIMIT (256u * 1024u)
#define CALLBACK_LIMIT 8192u
#define FLOW_TIMEOUT 180
#define HTTP_CONNECT_TIMEOUT_SEC 15
#define HTTP_IO_TIMEOUT_SEC 30
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

typedef struct AuthState {
    pthread_mutex_t lock;
    NextendoAuthStatus status;
    int cancel;
    int worker_running;
    net_sock_t listener;
    char state[65];
    char verifier[96];
    char redirect[128];
    char authorize_url[NEXTENDO_AUTH_URL_CAP];
    char error[256];
    NextendoAuthSession session;
} AuthState;

static AuthState g = { PTHREAD_MUTEX_INITIALIZER, NEXTENDO_AUTH_IDLE, 0, 0,
                       NET_BAD_SOCK, {0}, {0}, {0}, {0}, {0}, {0} };
#ifdef NEXTENDO_AUTH_TESTING
/* tools/test_net_services.c only: signalled (under g.lock) when the sign-in worker has cleared worker_running. */
static pthread_cond_t worker_exit_cv = PTHREAD_COND_INITIALIZER;
#endif

void nextendo_auth_secure_clear(void *memory, size_t size) {
    if (!memory) return;
#ifdef HAVE_OPENSSL
    OPENSSL_cleanse(memory, size);
#else
    volatile unsigned char *p = (volatile unsigned char *)memory;
    while (size--) *p++ = 0;
#endif
}

static void set_error_locked(const char *message) {
    snprintf(g.error, sizeof g.error, "%s", message ? message : "Authentication failed");
    g.status = NEXTENDO_AUTH_FAILED;
}

static uint64_t unix_seconds(void) { return (uint64_t)time(NULL); }

#ifdef HAVE_OPENSSL
/* Small strict JSON tokenizer. Tokens reference the original input; strings
 * are decoded only when copied, and duplicate keys are rejected by lookup. */
typedef struct JsonToken { int start, end, parent, children; char type; } JsonToken;
typedef struct JsonDoc { const char *s; size_t n; JsonToken t[4096]; int count; } JsonDoc;

static void skip_ws(const char *s, size_t n, size_t *p) {
    while (*p < n && (s[*p]==' ' || s[*p]=='\n' || s[*p]=='\r' || s[*p]=='\t')) ++*p;
}
static int json_parse_value(JsonDoc *d, size_t *p, int parent, unsigned depth) {
    if (depth > 40 || d->count >= (int)ARRAY_LEN(d->t)) return -1;
    skip_ws(d->s,d->n,p); if (*p >= d->n) return -1;
    int ix=d->count++; JsonToken *t=&d->t[ix]; t->start=(int)*p; t->end=-1; t->parent=parent; t->children=0; t->type=d->s[*p];
    if (parent>=0) d->t[parent].children++;
    if (d->s[*p]=='{' || d->s[*p]=='[') {
        char close=d->s[*p]=='{'?'}':']'; ++*p; skip_ws(d->s,d->n,p);
        if (*p<d->n && d->s[*p]==close) ++*p;
        else for (;;) {
            if (*p>=d->n) return -1;
            if (d->s[*p]=='}' || d->s[*p]==']') { if(d->s[*p]!=close)return -1; ++*p; break; }
            if (d->s[*p]==',') { ++*p; skip_ws(d->s,d->n,p); continue; }
            if (d->s[*p]==':') { ++*p; skip_ws(d->s,d->n,p); continue; }
            if (json_parse_value(d,p,ix,depth+1)<0) return -1;
        }
    } else if (d->s[*p]=='"') {
        ++*p; while (*p<d->n) { unsigned char c=(unsigned char)d->s[(*p)++]; if(c=='"')break; if(c<0x20)return -1; if(c=='\\'){ if(*p>=d->n)return -1; char e=d->s[(*p)++]; if(e=='u'){ for(int k=0;k<4;k++){if(*p>=d->n || !((d->s[*p]>='0'&&d->s[*p]<='9')||(d->s[*p]>='a'&&d->s[*p]<='f')||(d->s[*p]>='A'&&d->s[*p]<='F')))return -1; ++*p;} } else if(!strchr("\\\"/bfnrt",e))return -1; } }
        if (*p>d->n || d->s[*p-1]!='"') return -1;
    } else {
        while (*p<d->n && d->s[*p]!=',' && d->s[*p]!=']' && d->s[*p]!='}' && d->s[*p]!=' ' && d->s[*p]!='\r' && d->s[*p]!='\n' && d->s[*p]!='\t') ++*p;
        if ((size_t)t->start==*p) return -1;
    }
    t->end=(int)*p; return ix;
}
static int json_parse(JsonDoc *d,const char *s,size_t n) { memset(d,0,sizeof *d); d->s=s;d->n=n;size_t p=0; if(json_parse_value(d,&p,-1,0)<0)return 0;skip_ws(s,n,&p);return p==n; }
static int token_next(const JsonDoc *d,int ix) { int end=d->t[ix].end; ++ix; while(ix<d->count && d->t[ix].start<end)++ix; return ix; }
static int token_eq(const JsonDoc *d,int ix,const char *s) { const JsonToken *t=&d->t[ix]; size_t n=strlen(s); return t->type=='"' && (size_t)(t->end-t->start-2)==n && !memcmp(d->s+t->start+1,s,n); }
static int json_get(const JsonDoc *d,int object,const char *key) {
    if(object<0 || d->t[object].type!='{')return -1; int found=-1;
    for(int i=object+1;i<d->count && d->t[i].start<d->t[object].end;) { if(d->t[i].parent==object && token_eq(d,i,key)){ if(found>=0)return -1; int v=i+1; if(v>=d->count || d->t[v].parent!=object)return -1; found=v; i=token_next(d,v); } else i=token_next(d,i); }
    return found;
}
static int json_copy_string(const JsonDoc *d,int ix,char *out,size_t cap) {
    if(ix<0 || d->t[ix].type!='"' || !out || cap<1)return 0; size_t p=(size_t)d->t[ix].start+1,end=(size_t)d->t[ix].end-1,w=0;
    while(p<end){ unsigned char c=(unsigned char)d->s[p++]; if(c=='\\'){ if(p>=end)return 0; char e=d->s[p++]; switch(e){case '"':case '\\':case '/':c=(unsigned char)e;break;case 'b':c='\b';break;case 'f':c='\f';break;case 'n':c='\n';break;case 'r':c='\r';break;case 't':c='\t';break;case 'u': return 0; default:return 0;} } if(w+1>=cap || c==0)return 0;out[w++]=(char)c; }
    out[w]=0;return 1;
}
static int json_u64(const JsonDoc*d,int ix,uint64_t*out){ if(ix<0 || d->t[ix].type=='{'||d->t[ix].type=='['||d->t[ix].type=='"')return 0; char b[32];size_t n=d->t[ix].end-d->t[ix].start;if(!n||n>=sizeof b)return 0;memcpy(b,d->s+d->t[ix].start,n);b[n]=0;char*e;unsigned long long v=strtoull(b,&e,10);if(*e||!v)return 0;*out=(uint64_t)v;return 1; }

static int b64url(const unsigned char *in,size_t n,char*out,size_t cap) {
    if(n>(size_t)INT_MAX)return 0; size_t need=4*((n+2)/3)+1; unsigned char *tmp=malloc(need);if(!tmp)return 0;int k=EVP_EncodeBlock(tmp,in,(int)n);if(k<0){free(tmp);return 0;}size_t w=0;for(int i=0;i<k;i++){char c=(char)tmp[i];if(c=='=')continue;if(c=='+')c='-';else if(c=='/')c='_';if(w+1>=cap){free(tmp);return 0;}out[w++]=c;}out[w]=0;nextendo_auth_secure_clear(tmp,need);free(tmp);return 1;
}
static int url_encode(const char *s,char*out,size_t cap){static const char h[]="0123456789ABCDEF";size_t w=0;for(;*s;s++){unsigned char c=(unsigned char)*s;if((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c=='.'||c=='~'){if(w+1>=cap)return 0;out[w++]=(char)c;}else{if(w+3>=cap)return 0;out[w++]='%';out[w++]=h[c>>4];out[w++]=h[c&15];}}out[w]=0;return 1;}

typedef struct HttpResponse { int status; char *body; size_t body_len; const char *failure; } HttpResponse;
static void http_response_free(HttpResponse*r){if(r->body){nextendo_auth_secure_clear(r->body,r->body_len);free(r->body);}memset(r,0,sizeof *r);}
static void http_raw_free(char *raw, size_t used) {
    if (!raw) return;
    nextendo_auth_secure_clear(raw, used);
    free(raw);
}
/* Chunked body: 1 complete (and, with body, decoded), -1 not all here yet, 0 malformed. Nothing may follow the last
 * chunk's trailers (the request says Connection: close). body NULL: only checks. */
static int http_decode_chunked(const char *src,size_t src_len,char **body,size_t *body_len){
    char *decoded=NULL;if(body){decoded=malloc(src_len+1);if(!decoded)return 0;}size_t pos=0,w=0;int rc=0;
    for(;;){
        size_t line=pos;while(pos+1<src_len&&(src[pos]!='\r'||src[pos+1]!='\n'))pos++;
        if(pos+1>=src_len){rc=-1;goto out;}
        size_t line_len=pos-line,hex_len=0;while(hex_len<line_len&&src[line+hex_len]!=';')hex_len++;
        if(!hex_len||hex_len>16)goto out;
        size_t chunk=0;for(size_t i=0;i<hex_len;i++){unsigned char c=(unsigned char)src[line+i];unsigned digit;
            if(c>='0'&&c<='9')digit=c-'0';else if(c>='a'&&c<='f')digit=c-'a'+10;else if(c>='A'&&c<='F')digit=c-'A'+10;else goto out;
            if(chunk>(SIZE_MAX-digit)/16)goto out;chunk=chunk*16+digit;
        }
        pos+=2;
        if(chunk==0){
            for(;;){size_t trailer=pos;while(pos+1<src_len&&(src[pos]!='\r'||src[pos+1]!='\n'))pos++;
                if(pos+1>=src_len){rc=-1;goto out;}size_t trailer_len=pos-trailer;pos+=2;
                if(!trailer_len){if(pos!=src_len)goto out;if(decoded){decoded[w]=0;*body=decoded;*body_len=w;}return 1;}
                if(!memchr(src+trailer,':',trailer_len))goto out;
            }
        }
        if(chunk>src_len-pos||src_len-pos-chunk<2){rc=-1;goto out;}
        if(src[pos+chunk]!='\r'||src[pos+chunk+1]!='\n')goto out;
        if(decoded)memcpy(decoded+w,src+pos,chunk);w+=chunk;pos+=chunk+2;
    }
out:if(decoded){nextendo_auth_secure_clear(decoded,src_len+1);free(decoded);}return rc;
}

/* Response head: 1 parsed, -1 the blank line has not arrived, 0 malformed (*failure says why). */
typedef struct { size_t body_off, expected; int status, chunked, have_length; } HttpHead;
static int http_parse_head(const char *raw,size_t used,HttpHead *h,const char **failure){
    memset(h,0,sizeof *h);size_t he=0;while(he+3<used&&memcmp(raw+he,"\r\n\r\n",4))he++;if(he+3>=used)return -1;
    const char *head_end=raw+he,*line_end=raw;while(line_end<head_end&&memcmp(line_end,"\r\n",2))line_end++;
    if(sscanf(raw,"HTTP/%*u.%*u %d",&h->status)!=1||h->status<100||h->status>599){*failure="HTTP status line was malformed";return 0;}
    h->body_off=he+4;
    for(const char*p=line_end+2;p<head_end;){const char*e=p;while(e<head_end&&memcmp(e,"\r\n",2))e++;size_t hn=(size_t)(e-p);
        if(hn>=18&&!auth_strncasecmp(p,"Transfer-Encoding:",18)){const char*q=p+18;while(q<e&&(*q==' '||*q=='\t'))q++;size_t vl=(size_t)(e-q);while(vl&&(q[vl-1]==' '||q[vl-1]=='\t'))vl--;if(vl!=7||auth_strncasecmp(q,"chunked",7)||h->chunked){*failure="Unsupported HTTP transfer encoding";return 0;}h->chunked=1;}
        if(hn>=15&&!auth_strncasecmp(p,"Content-Length:",15)){
            if(h->have_length){*failure="Duplicate HTTP content length";return 0;}h->have_length=1;const char*q=p+15;while(q<e&&(*q==' '||*q=='\t'))++q;if(q==e||*q<'0'||*q>'9'){*failure="Invalid HTTP content length";return 0;}size_t v=0;
            for(;q<e&&*q>='0'&&*q<='9';q++){unsigned digit=(unsigned)(*q-'0');if(v>(HTTP_LIMIT-digit)/10){*failure="HTTP content length exceeded the size limit";return 0;}v=v*10+digit;}
            while(q<e&&(*q==' '||*q=='\t'))++q;if(q!=e){*failure="Invalid HTTP content length";return 0;}h->expected=v;
        }p=e+2;
    }
    if(h->chunked&&h->have_length){*failure="Ambiguous HTTP response framing";return 0;}
    if(h->have_length&&h->body_off+h->expected>HTTP_LIMIT){*failure="HTTP content length exceeded the size limit";return 0;}
    return 1;
}
/* Body by the head's framing: 1 complete, -1 more to come (or, with neither length nor chunked, until the close), 0 bad */
static int http_body_state(const char *raw,size_t used,const HttpHead *h,const char **failure){
    size_t got=used-h->body_off;
    if(h->chunked){int c=http_decode_chunked(raw+h->body_off,got,NULL,NULL);if(!c)*failure="Malformed chunked HTTP response";return c;}
    if(h->have_length){if(got>h->expected){*failure="HTTP response was longer than its content length";return 0;}return got==h->expected?1:-1;}
    return -1;
}

/* Reads one response by its HTTP framing, not by the connection's end: it stops as soon as the headers and the
 * Content-Length bytes (or the last chunk and its trailers) are in. Until 2026-12-03 it read until a clean TLS close,
 * and a server that closes TCP without close_notify after a complete response (OpenSSL 3: SSL_ERROR_SSL,
 * SSL_R_UNEXPECTED_EOF_WHILE_READING) turned a delivered answer into "TLS response read failed" - the sign-in's token
 * exchange among them, its one-time code already spent. A close without close_notify is still a failure whenever the
 * framing is not complete: a short Content-Length body, a missing last chunk, or a body with no framing at all (only a
 * clean close ends that one). The log line says which, by class and byte counts only - never headers or body. */
static int https_read_response(SSL *ssl,const char *path,HttpResponse *out,const char **failure){
    char *raw=malloc(HTTP_LIMIT+1);if(!raw){*failure="HTTP response allocation failed";return 0;}
    size_t used=0;HttpHead h;int hs=-1,bs=-1,ok=0;const char *ending="complete framing",*f=NULL;raw[0]=0;
    time_t deadline=time(NULL)+HTTP_IO_TIMEOUT_SEC;
    for(;;){
        if(hs<0){hs=http_parse_head(raw,used,&h,&f);if(!hs)goto fail;}
        if(hs>0){bs=http_body_state(raw,used,&h,&f);if(!bs)goto fail;if(bs>0)break;}
        if(used>=HTTP_LIMIT){f="HTTP response exceeded the size limit";goto fail;}
        size_t want=HTTP_LIMIT-used;int k=SSL_read(ssl,raw+used,(int)(want>8192?8192:want));
        if(k>0){used+=(size_t)k;raw[used]=0;continue;}
        int e=SSL_get_error(ssl,k);
        if(e==SSL_ERROR_ZERO_RETURN){ending="clean TLS close";break;}
#ifndef _WIN32
        if(e==SSL_ERROR_SYSCALL&&AUTH_ERR()==EINTR&&time(NULL)<deadline)continue;
#endif
        if(e==SSL_ERROR_WANT_READ||e==SSL_ERROR_WANT_WRITE){
            if(!AUTH_TIMED_OUT()&&time(NULL)<deadline)continue;
            ending="read timed out";f="TLS response timed out";goto fail;
        }
        /* (the EOF reason is not always the queue's last entry: a system error such as EPIPE can follow it) */
        int unexpected_eof=(e==SSL_ERROR_SYSCALL&&k==0&&!ERR_peek_error());
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
        if(e==SSL_ERROR_SSL)for(unsigned long r;(r=ERR_get_error())!=0;)if(ERR_GET_LIB(r)==ERR_LIB_SSL&&ERR_GET_REASON(r)==SSL_R_UNEXPECTED_EOF_WHILE_READING)unexpected_eof=1;
#endif
        if(unexpected_eof){ending="close without TLS close_notify";
            if(hs<=0){f=used?"HTTP response headers were incomplete":"Connection closed before any HTTP response";goto fail;}
            if(h.chunked||h.have_length){f="HTTP response was truncated (connection closed before its declared end)";goto fail;}
            f="HTTP response without length ended without TLS close_notify (possibly truncated)";goto fail;}
        if(e==SSL_ERROR_SYSCALL&&AUTH_TIMED_OUT()){ending="read timed out";f="TLS response timed out";goto fail;}
        ending=e==SSL_ERROR_SYSCALL?"socket error":e==SSL_ERROR_SSL?"TLS protocol error":"other TLS error";
        f="TLS response read failed";goto fail;
    }
    if(hs<=0){f=used?"HTTP response headers were incomplete":"Connection closed before any HTTP response";goto fail;}
    if(bs<0&&(h.chunked||h.have_length)){f="HTTP response was truncated (connection closed before its declared end)";goto fail;}
    size_t blen=used-h.body_off;
    if(h.chunked){if(http_decode_chunked(raw+h.body_off,blen,&out->body,&out->body_len)!=1){f="Malformed chunked HTTP response";goto fail;}}
    else{out->body=malloc(blen+1);if(!out->body){f="HTTP response allocation failed";goto fail;}memcpy(out->body,raw+h.body_off,blen);out->body[blen]=0;out->body_len=blen;}
    out->status=h.status;ok=1;
fail:
    if(!ok)fprintf(stderr,"[nextendo] HTTPS %s: response failed: %s; %s after %zu bytes (headers %s, framing %s)\n",path,f,ending,used,
                   hs>0?"complete":hs<0?"incomplete":"malformed",hs<=0?"unknown":h.chunked?"chunked":h.have_length?"content-length":"none");
    ERR_clear_error();http_raw_free(raw,used);*failure=f;return ok;
}
#ifdef NEXTENDO_AUTH_TESTING
/* tools/test_net_services.c only: the reader above over a TLS session the test set up (a local socket pair). */
int nextendo_auth_test_read_response(SSL *ssl,int *status,char **body,size_t *body_len,const char **failure){
    HttpResponse r;memset(&r,0,sizeof r);int ok=https_read_response(ssl,"/test",&r,failure);*status=r.status;*body=r.body;*body_len=r.body_len;return ok;}
#endif
static void sanitize_path_for_log(const char *path, char *out, size_t cap) {
    if (!out || !cap) return;
    if (!path || !path[0]) { snprintf(out, cap, "/"); return; }
    size_t n = 0;
    while (path[n] && path[n] != '?' && path[n] != '#' && n + 1 < cap) {
        unsigned char c = (unsigned char)path[n];
        out[n] = (c >= 0x20 && c < 0x7f) ? (char)c : '_';
        n++;
    }
    out[n] = '\0';
}
#ifdef _WIN32
/* Included after OpenSSL headers so wincrypt.h's X509_NAME macro cannot collide with openssl/x509.h. */
#include <wincrypt.h>
#undef X509_NAME
#undef X509_EXTENSIONS
#ifndef szOID_ANY_ENHANCED_KEY_USAGE
#define szOID_ANY_ENHANCED_KEY_USAGE "2.5.29.37.0"
#endif

/* Checks Windows store-level EKU constraints on a ROOT certificate.
 * CRYPT_E_NOT_FOUND means no store-level EKU property is attached (valid for all purposes,
 * subject to the certificate's own X.509 extensions enforced by OpenSSL).
 * S_OK with cUsageIdentifier == 0 means explicitly disabled for all purposes in Windows. */
static int win_cert_allowed_for_server_auth(PCCERT_CONTEXT cert) {
    DWORD size = 0;
    SetLastError(0);
    if (!CertGetEnhancedKeyUsage(cert, CERT_FIND_PROP_ONLY_ENHKEY_USAGE_FLAG, NULL, &size)) {
        return GetLastError() == (DWORD)CRYPT_E_NOT_FOUND ? 1 : 0;
    }
    if (size == 0) {
        return GetLastError() == (DWORD)CRYPT_E_NOT_FOUND ? 1 : 0;
    }
    PCERT_ENHKEY_USAGE usage = (PCERT_ENHKEY_USAGE)malloc(size);
    if (!usage) return 0;
    int allowed = 0;
    SetLastError(0);
    if (CertGetEnhancedKeyUsage(cert, CERT_FIND_PROP_ONLY_ENHKEY_USAGE_FLAG, usage, &size)) {
        if (usage->cUsageIdentifier == 0) {
            allowed = (GetLastError() == (DWORD)CRYPT_E_NOT_FOUND) ? 1 : 0;
        } else {
            for (DWORD i = 0; i < usage->cUsageIdentifier; i++) {
                const char *oid = usage->rgpszUsageIdentifier[i];
                if (oid && (strcmp(oid, szOID_PKIX_KP_SERVER_AUTH) == 0 ||
                            strcmp(oid, szOID_ANY_ENHANCED_KEY_USAGE) == 0)) {
                    allowed = 1;
                    break;
                }
            }
        }
    }
    free(usage);
    return allowed;
}

/* Checks whether `cert` is present in any of the provided Windows Disallowed stores. */
static int win_cert_is_disallowed(PCCERT_CONTEXT cert, HCERTSTORE *disallowed_stores, size_t disallowed_count) {
    for (size_t i = 0; i < disallowed_count; i++) {
        if (!disallowed_stores[i]) continue;
        PCCERT_CONTEXT bad = CertFindCertificateInStore(
            disallowed_stores[i], X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_EXISTING, cert, NULL);
        if (bad) {
            CertFreeCertificateContext(bad);
            return 1;
        }
    }
    return 0;
}

/* Loads unique, EKU-eligible, non-disallowed X.509 certificates from `root_stores` into
 * OpenSSL's X509_STORE. Returns the number of unique certificates actually added. */
static int load_windows_cert_stores(SSL_CTX *ctx, HCERTSTORE *root_stores, size_t root_count,
                                    HCERTSTORE *disallowed_stores, size_t disallowed_count) {
    X509_STORE *store = SSL_CTX_get_cert_store(ctx);
    if (!store || !root_stores || root_count == 0) return 0;

    STACK_OF(X509_OBJECT) *objs_before = X509_STORE_get0_objects(store);
    int before = objs_before ? sk_X509_OBJECT_num(objs_before) : 0;
    if (before < 0) before = 0;

    for (size_t i = 0; i < root_count; i++) {
        if (!root_stores[i]) continue;
        PCCERT_CONTEXT cert = NULL;
        for (;;) {
            SetLastError(0);
            cert = CertEnumCertificatesInStore(root_stores[i], cert);
            if (!cert) {
                DWORD err = GetLastError();
                if (err != 0 && err != (DWORD)CRYPT_E_NOT_FOUND && err != (DWORD)ERROR_NO_MORE_ITEMS) {
                    fprintf(stderr, "[nextendo] Windows ROOT store[%zu] enumeration ended with error 0x%08lx\n",
                            i, (unsigned long)err);
                }
                break;
            }
            if ((cert->dwCertEncodingType & X509_ASN_ENCODING) == 0 || !cert->pbCertEncoded || cert->cbCertEncoded == 0)
                continue;
            if (win_cert_is_disallowed(cert, disallowed_stores, disallowed_count)) continue;
            if (!win_cert_allowed_for_server_auth(cert)) continue;

            const unsigned char *der = cert->pbCertEncoded;
            X509 *x = d2i_X509(NULL, &der, (long)cert->cbCertEncoded);
            if (!x) {
                ERR_clear_error();
                continue;
            }
            if (X509_STORE_add_cert(store, x) != 1) {
                /* OpenSSL 3.x returns 0 with X509_R_CERT_ALREADY_IN_HASH_TABLE on duplicates,
                 * while OpenSSL 4.x returns 1 without inserting a duplicate. Clear any error
                 * (duplicate or malformed entry) and measure unique additions via X509_STORE_get0_objects(). */
                ERR_clear_error();
            }
            X509_free(x);
        }
    }

    ERR_clear_error();
    STACK_OF(X509_OBJECT) *objs_after = X509_STORE_get0_objects(store);
    int after = objs_after ? sk_X509_OBJECT_num(objs_after) : 0;
    return (after > before) ? (after - before) : 0;
}

static HCERTSTORE open_windows_system_store_ro(DWORD location, LPCWSTR name) {
    return CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                         location | CERT_STORE_READONLY_FLAG | CERT_STORE_OPEN_EXISTING_FLAG,
                         name);
}

/* Explicitly opens both CurrentUser and LocalMachine ROOT and Disallowed stores read-only
 * via CertOpenStore() (CertOpenSystemStoreW only targets CurrentUser). */
static int load_windows_root_store(SSL_CTX *ctx) {
    static const DWORD locations[] = {
        CERT_SYSTEM_STORE_CURRENT_USER,
        CERT_SYSTEM_STORE_LOCAL_MACHINE
    };
    HCERTSTORE root_stores[ARRAY_LEN(locations)] = {0};
    HCERTSTORE disallowed_stores[ARRAY_LEN(locations)] = {0};

    for (size_t i = 0; i < ARRAY_LEN(locations); i++) {
        root_stores[i] = open_windows_system_store_ro(locations[i], L"ROOT");
        disallowed_stores[i] = open_windows_system_store_ro(locations[i], L"Disallowed");
    }

    int loaded = load_windows_cert_stores(ctx, root_stores, ARRAY_LEN(root_stores),
                                          disallowed_stores, ARRAY_LEN(disallowed_stores));

    for (size_t i = 0; i < ARRAY_LEN(locations); i++) {
        if (disallowed_stores[i]) CertCloseStore(disallowed_stores[i], 0);
        if (root_stores[i]) CertCloseStore(root_stores[i], 0);
    }
    return loaded;
}
#endif

static int auth_configure_tls_ctx(SSL_CTX *ctx, int use_system_roots, const char *ca_file, int *ca_loaded_out) {
    int loaded = 0;
    int trust_ok = 0;
    SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY);
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    if (ca_file != NULL) {
        if (ca_file[0] != '\0' && SSL_CTX_load_verify_locations(ctx, ca_file, NULL) == 1) {
            loaded = 1;
            trust_ok = 1;
        }
        ERR_clear_error();
        if (ca_loaded_out) *ca_loaded_out = loaded;
        return trust_ok;
    }
    if (!use_system_roots) {
        if (ca_loaded_out) *ca_loaded_out = 0;
        return 0;
    }
    /* Preserve explicit SSL_CERT_FILE / SSL_CERT_DIR overrides on all platforms. */
    int def_ok = SSL_CTX_set_default_verify_paths(ctx) == 1;
    const char *env_file = getenv("SSL_CERT_FILE");
    const char *env_dir = getenv("SSL_CERT_DIR");
    if (def_ok && env_file && env_file[0]) {
        FILE *f = fopen(env_file, "rb");
        if (f) {
            fclose(f);
            trust_ok = 1;
        }
    }
    if (def_ok && env_dir && env_dir[0]) trust_ok = 1;
#ifdef _WIN32
    /* On Windows, SSL_CTX_set_default_verify_paths() returns 1 even when MSYS2's compiled-in
     * cert.pem is absent from the standalone ZIP. Load the native Windows ROOT store explicitly. */
    int win_loaded = load_windows_root_store(ctx);
    loaded += win_loaded;
    if (win_loaded > 0) trust_ok = 1;
#elif defined(__linux__)
    static const char *const ca_files[] = {
        "/etc/ssl/cert.pem",
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem"
    };
    for (size_t i = 0; i < ARRAY_LEN(ca_files); i++) {
        FILE *f = fopen(ca_files[i], "rb");
        if (f) {
            fclose(f);
            if (SSL_CTX_load_verify_locations(ctx, ca_files[i], NULL) == 1) {
                loaded++;
                trust_ok = 1;
            }
        }
    }
    if (!trust_ok && def_ok) trust_ok = 1;
#else
    if (def_ok) trust_ok = 1;
#endif
    ERR_clear_error();
    if (ca_loaded_out) *ca_loaded_out = loaded;
    return trust_ok;
}

static int auth_tls_connect_fd(SSL_CTX *ctx, int fd, const char *host, const char *path, int ca_loaded,
                               SSL **ssl_out, const char **failure) {
    char spath[128];
    sanitize_path_for_log(path, spath, sizeof spath);
    SSL *ssl = SSL_new(ctx);
    if (!ssl) {
        *failure = "TLS session could not be created";
        return 0;
    }
    if (SSL_set_tlsext_host_name(ssl, host) != 1 ||
        X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), host, 0) != 1 ||
        SSL_set_fd(ssl, fd) != 1) {
        fprintf(stderr, "[nextendo] HTTPS %s: TLS session setup failed (ca_loaded=%d)\n", spath, ca_loaded);
        ERR_clear_error();
        SSL_free(ssl);
        *failure = "TLS setup failed";
        return 0;
    }
    ERR_clear_error();
    int rc = SSL_connect(ssl);
    long vr = SSL_get_verify_result(ssl);
    if (rc == 1 && vr == X509_V_OK) {
        *ssl_out = ssl;
        return 1;
    }
    int ssl_err = (rc == 1) ? SSL_ERROR_NONE : SSL_get_error(ssl, rc);
    unsigned long ossl_err = ERR_get_error();
    const char *reason = ossl_err ? ERR_reason_error_string(ossl_err) : NULL;
    const char *vstr = X509_verify_cert_error_string(vr);
    fprintf(stderr,
            "[nextendo] HTTPS %s: TLS handshake failed (connect_rc=%d, ssl_err=%d, verify_result=%ld [%s], openssl_reason=%s, ca_loaded=%d)\n",
            spath, rc, ssl_err, vr, vstr ? vstr : "unknown", reason ? reason : "none", ca_loaded);
    ERR_clear_error();
    SSL_free(ssl);
    *failure = "TLS handshake or certificate verification failed";
    return 0;
}

static int wait_socket(net_sock_t s,int write_side,int seconds){fd_set f;FD_ZERO(&f);FD_SET(s,&f);struct timeval tv={seconds,0};int r=select((int)(s+1),write_side?NULL:&f,write_side?&f:NULL,NULL,&tv);return r>0;}
static int tls_write_all(SSL*ssl,const char*b,size_t n){
    time_t deadline=time(NULL)+HTTP_IO_TIMEOUT_SEC;
    while(n){
        int k=SSL_write(ssl,b,(int)(n>INT_MAX?INT_MAX:n));
        if(k>0){b+=k;n-=(size_t)k;continue;}
        int e=SSL_get_error(ssl,k);
#ifndef _WIN32
        if(e==SSL_ERROR_SYSCALL&&AUTH_ERR()==EINTR&&time(NULL)<deadline)continue;
#endif
        if((e==SSL_ERROR_WANT_WRITE||e==SSL_ERROR_WANT_READ)&&!AUTH_TIMED_OUT()&&time(NULL)<deadline)continue;
        return 0;
    }
    return 1;
}
static int https_request(const char*method,const char*path,const char*content_type,const char*body,const char*bearer,HttpResponse*out){
    memset(out,0,sizeof *out); /* Account sign-in is independent of the game-network opt-in. */
    net_platform_init();struct addrinfo hints={0},*res=NULL;hints.ai_socktype=SOCK_STREAM;hints.ai_family=AF_UNSPEC;
    if(getaddrinfo("nextendo.network","443",&hints,&res)!=0){out->failure="DNS lookup for nextendo.network failed";return 0;}
    net_sock_t s=NET_BAD_SOCK;struct addrinfo*it;
    for(it=res;it;it=it->ai_next){s=socket(it->ai_family,it->ai_socktype,it->ai_protocol);if(s==NET_BAD_SOCK)continue;
#ifdef _WIN32
        u_long nb=1;ioctlsocket(s,FIONBIO,&nb);
#else
        int fl=fcntl(s,F_GETFL,0);if(fl>=0)fcntl(s,F_SETFL,fl|O_NONBLOCK);
#endif
        int cr=connect(s,it->ai_addr,(auth_socklen_t)it->ai_addrlen);if(cr!=0 && !wait_socket(s,1,HTTP_CONNECT_TIMEOUT_SEC)){AUTH_CLOSE(s);s=NET_BAD_SOCK;continue;}
        int soerr=0;auth_socklen_t sl=sizeof soerr;if(getsockopt(s,SOL_SOCKET,SO_ERROR,(char*)&soerr,&sl)!=0||soerr){AUTH_CLOSE(s);s=NET_BAD_SOCK;continue;}
#ifdef _WIN32
        nb=0;ioctlsocket(s,FIONBIO,&nb);
        DWORD timeout=HTTP_IO_TIMEOUT_SEC*1000u;setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,(const char*)&timeout,sizeof timeout);setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,(const char*)&timeout,sizeof timeout);
#else
        if(fl>=0)fcntl(s,F_SETFL,fl);
        struct timeval tv={HTTP_IO_TIMEOUT_SEC,0};setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof tv);setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof tv);
#endif
        break;
    }freeaddrinfo(res);if(s==NET_BAD_SOCK){out->failure="TCP connection to nextendo.network:443 failed";return 0;}
    SSL_CTX*ctx=SSL_CTX_new(TLS_client_method());SSL*ssl=NULL;int ok=0;char *wire=NULL;const char *failure="TLS setup failed";
    int ca_loaded=0;
    if(!ctx)goto done;
    if(!auth_configure_tls_ctx(ctx,1,NULL,&ca_loaded)){
        char spath[128];sanitize_path_for_log(path,spath,sizeof spath);
        fprintf(stderr,"[nextendo] HTTPS %s: TLS trust store unavailable (ca_loaded=%d)\n",spath,ca_loaded);
        failure="No usable system CA certificate bundle was found";goto done;
    }
    if(!auth_tls_connect_fd(ctx,(int)s,"nextendo.network",path,ca_loaded,&ssl,&failure))goto done;
    size_t bl=body?strlen(body):0;size_t cap=bl+65536;wire=malloc(cap);if(!wire)goto done;
    int n=snprintf(wire,cap,"%s %s HTTP/1.1\r\nHost: nextendo.network\r\nConnection: close\r\nAccept: application/json\r\n",method,path);
    if(n<0||(size_t)n>=cap)goto done;size_t w=(size_t)n;
    if(content_type){n=snprintf(wire+w,cap-w,"Content-Type: %s\r\n",content_type);if(n<0||(size_t)n>=cap-w)goto done;w+=(size_t)n;}
    if(bearer){n=snprintf(wire+w,cap-w,"Authorization: Bearer %s\r\n",bearer);if(n<0||(size_t)n>=cap-w)goto done;w+=(size_t)n;}
    n=snprintf(wire+w,cap-w,"Content-Length: %zu\r\n\r\n",bl);if(n<0||(size_t)n>=cap-w)goto done;w+=(size_t)n;if(bl){if(w+bl>cap)goto done;memcpy(wire+w,body,bl);w+=bl;}
    if(!tls_write_all(ssl,wire,w)){failure="TLS request write failed";goto done;}
    if(!https_read_response(ssl,path,out,&failure))goto done;
    ok=1;
done: if(wire){nextendo_auth_secure_clear(wire,cap);free(wire);}if(ssl)SSL_free(ssl);if(ctx)SSL_CTX_free(ctx);AUTH_CLOSE(s);if(!ok)out->failure=failure;return ok;
}
#ifdef NEXTENDO_AUTH_TESTING
int nextendo_auth_test_tls_connect(int fd, const char *host, const char *path, int use_system_roots,
                                   const char *ca_file, int *ca_loaded_out, const char **failure) {
    const char *f = "TLS setup failed";
    int ca_loaded = 0;
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) { if (failure) *failure = f; return 0; }
    if (!auth_configure_tls_ctx(ctx, use_system_roots, ca_file, &ca_loaded)) {
        char spath[128];
        sanitize_path_for_log(path, spath, sizeof spath);
        fprintf(stderr, "[nextendo] HTTPS %s: TLS trust store unavailable (ca_loaded=%d)\n", spath, ca_loaded);
        if (ca_loaded_out) *ca_loaded_out = ca_loaded;
        if (failure) *failure = "No usable system CA certificate bundle was found";
        SSL_CTX_free(ctx);
        return 0;
    }
    if (ca_loaded_out) *ca_loaded_out = ca_loaded;
    SSL *ssl = NULL;
    int ok = auth_tls_connect_fd(ctx, fd, host, path, ca_loaded, &ssl, &f);
    if (ssl) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    SSL_CTX_free(ctx);
    if (failure) *failure = ok ? NULL : f;
    return ok;
}

int nextendo_auth_test_live_tls(const char *host, const char *port, int *ca_loaded_out, const char **failure) {
    net_platform_init();
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host, port, &hints, &res) != 0) {
        if (failure) *failure = "DNS lookup failed";
        return 0;
    }
    net_sock_t s = NET_BAD_SOCK;
    for (struct addrinfo *it = res; it; it = it->ai_next) {
        s = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (s == NET_BAD_SOCK) continue;
        if (connect(s, it->ai_addr, (auth_socklen_t)it->ai_addrlen) == 0) break;
        AUTH_CLOSE(s);
        s = NET_BAD_SOCK;
    }
    freeaddrinfo(res);
    if (s == NET_BAD_SOCK) {
        if (failure) *failure = "TCP connection failed";
        return 0;
    }
    int ok = nextendo_auth_test_tls_connect((int)s, host, "/oauth/token", 1, NULL, ca_loaded_out, failure);
    AUTH_CLOSE(s);
    return ok;
}
#ifdef _WIN32
int nextendo_auth_test_load_win_stores(SSL_CTX *ctx, void **root_stores, size_t root_count,
                                       void **disallowed_stores, size_t disallowed_count) {
    if (!ctx) return 0;
    SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY);
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    return load_windows_cert_stores(ctx, (HCERTSTORE *)root_stores, root_count,
                                    (HCERTSTORE *)disallowed_stores, disallowed_count);
}

int nextendo_auth_test_tls_connect_ctx(SSL_CTX *ctx, int fd, const char *host, const char *path,
                                       int ca_loaded, const char **failure) {
    const char *f = "TLS setup failed";
    SSL *ssl = NULL;
    int ok = auth_tls_connect_fd(ctx, fd, host, path, ca_loaded, &ssl, &f);
    if (ssl) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    if (failure) *failure = ok ? NULL : f;
    return ok;
}
#endif
#endif

static int https_json(const char*method,const char*path,const char*ct,const char*body,const char*bearer,HttpResponse*out,JsonDoc*doc){if(!https_request(method,path,ct,body,bearer,out))return 0;if(!json_parse(doc,out->body,out->body_len)){http_response_free(out);return 0;}return 1;}
static int safe_host(const char*s){if(!s||!*s||strlen(s)>=NEXTENDO_AUTH_HOST_CAP)return 0;for(;*s;s++)if(!((*s>='a'&&*s<='z')||(*s>='A'&&*s<='Z')||(*s>='0'&&*s<='9')||*s=='.'||*s=='-'))return 0;return 1;}
static int pem_valid(const char*pem){BIO*b=BIO_new_mem_buf(pem,-1);if(!b)return 0;X509*x=PEM_read_bio_X509(b,NULL,NULL,NULL);BIO_free(b);if(!x)return 0;X509_free(x);return 1;}

static int callback_response(net_sock_t client,int code,const char*message){char body[512],head[768];int bn=snprintf(body,sizeof body,"<!doctype html><meta charset=utf-8><title>Nextendo sign-in</title><p>%s</p><p>You may close this tab.</p>",message);if(bn<0||(size_t)bn>=sizeof body)return 0;int hn=snprintf(head,sizeof head,"HTTP/1.1 %d %s\r\nConnection: close\r\nContent-Type: text/html; charset=utf-8\r\nContent-Security-Policy: default-src 'none'; style-src 'unsafe-inline'\r\nX-Content-Type-Options: nosniff\r\nCache-Control: no-store\r\nContent-Length: %d\r\n\r\n%s",code,code==200?"OK":"Bad Request",bn,body);if(hn<0||(size_t)hn>=sizeof head)return 0;size_t off=0;while(off<(size_t)hn){int n=(int)send(client,head+off,(int)((size_t)hn-off),0);if(n<=0)return 0;off+=(size_t)n;}return 1;}
static int hexval(char c){if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;if(c>='A'&&c<='F')return c-'A'+10;return -1;}
static int query_value(const char*q,const char*name,char*out,size_t cap){size_t nl=strlen(name);while(q&&*q){if(*q=='?'||*q=='&')++q;const char*eq=strchr(q,'=');if(!eq)return 0;const char*end=strchr(eq+1,'&');size_t kn=(size_t)(eq-q),vn=end?(size_t)(end-eq-1):strlen(eq+1);if(kn==nl&&!memcmp(q,name,nl)){size_t w=0;for(size_t i=0;i<vn;i++){unsigned char c=(unsigned char)eq[1+i];if(c=='+')c=' ';else if(c=='%'){if(i+2>=vn)return 0;int a=hexval(eq[2+i]),b=hexval(eq[3+i]);if(a<0||b<0)return 0;c=(unsigned char)((a<<4)|b);i+=2;}if(c<0x20||c==0||w+1>=cap)return 0;out[w++]=(char)c;}out[w]=0;return 1;}q=end?end+1:NULL;}return 0;}

static int callback_wait(char*code,size_t codecap){net_sock_t listener;char expected[65];pthread_mutex_lock(&g.lock);listener=g.listener;memcpy(expected,g.state,sizeof expected);pthread_mutex_unlock(&g.lock);time_t start=time(NULL);
    while(time(NULL)-start<FLOW_TIMEOUT){pthread_mutex_lock(&g.lock);int cancel=g.cancel;pthread_mutex_unlock(&g.lock);if(cancel)return -1;fd_set f;FD_ZERO(&f);FD_SET(listener,&f);struct timeval tv={0,250000};int r=select((int)(listener+1),&f,NULL,NULL,&tv);if(r<0){if(AUTH_ERR())continue;return 0;}if(!r)continue;struct sockaddr_storage peer;auth_socklen_t pl=sizeof peer;net_sock_t c=accept(listener,(struct sockaddr*)&peer,&pl);if(c==NET_BAD_SOCK)continue;
        char req[CALLBACK_LIMIT+1];size_t used=0;int complete=0;
        while(used<CALLBACK_LIMIT){int n=(int)recv(c,req+used,(int)(CALLBACK_LIMIT-used),0);if(n<=0)break;used+=(size_t)n;req[used]=0;if(strstr(req,"\r\n\r\n")){complete=1;break;}}
        if(!complete||used>=CALLBACK_LIMIT){callback_response(c,400,"Invalid sign-in response.");AUTH_CLOSE(c);nextendo_auth_secure_clear(req,sizeof req);return 0;}char method[8],target[4096];if(sscanf(req,"%7s %4095s",method,target)!=2||strcmp(method,"GET")||strncmp(target,"/callback?",10)){callback_response(c,400,"Invalid sign-in response.");AUTH_CLOSE(c);nextendo_auth_secure_clear(req,sizeof req);return 0;}
        const char *query=strchr(target,'?');
        if(!query){callback_response(c,400,"Invalid sign-in response.");AUTH_CLOSE(c);nextendo_auth_secure_clear(req,sizeof req);return 0;}
        ++query;
        char gotstate[128]={0},cberr[128]={0};int hasstate=query_value(query,"state",gotstate,sizeof gotstate);int hascode=query_value(query,"code",code,codecap);int haserr=query_value(query,"error",cberr,sizeof cberr);
        nextendo_auth_secure_clear(req,sizeof req);
        if(!hasstate||strlen(gotstate)!=strlen(expected)||CRYPTO_memcmp(gotstate,expected,strlen(expected))){callback_response(c,400,"Sign-in validation failed.");AUTH_CLOSE(c);nextendo_auth_secure_clear(gotstate,sizeof gotstate);nextendo_auth_secure_clear(cberr,sizeof cberr);return 0;}
        if(haserr){callback_response(c,200,"Sign-in was not completed.");AUTH_CLOSE(c);nextendo_auth_secure_clear(gotstate,sizeof gotstate);nextendo_auth_secure_clear(cberr,sizeof cberr);return -2;}
        if(!hascode||!code[0]){callback_response(c,400,"Invalid sign-in response.");AUTH_CLOSE(c);nextendo_auth_secure_clear(gotstate,sizeof gotstate);nextendo_auth_secure_clear(cberr,sizeof cberr);return 0;}
        callback_response(c,200,"Sign-in completed.");AUTH_CLOSE(c);nextendo_auth_secure_clear(gotstate,sizeof gotstate);nextendo_auth_secure_clear(cberr,sizeof cberr);return 1;
    }return 0;
}

static int token_exchange(const char*code,NextendoAuthSession*s,char*diagnostic,size_t diagnostic_cap){
    static const char *const paths[]={"/oauth/token","/api/oauth/token"};
    char ecode[4096]={0},ered[512]={0},ever[512]={0},form[10000]={0};int ok=0;
    if(diagnostic&&diagnostic_cap)snprintf(diagnostic,diagnostic_cap,"OAuth request could not be prepared");
    if(!url_encode(code,ecode,sizeof ecode)||!url_encode(g.redirect,ered,sizeof ered)||!url_encode(g.verifier,ever,sizeof ever))goto done;
    int n=snprintf(form,sizeof form,"grant_type=authorization_code&code=%s&redirect_uri=%s&client_id=%s&code_verifier=%s",ecode,ered,CLIENT_ID,ever);
    if(n<0||(size_t)n>=sizeof form)goto done;
    for(size_t i=0;i<ARRAY_LEN(paths);i++){
        HttpResponse r;JsonDoc d;
        if(!https_request("POST",paths[i],"application/x-www-form-urlencoded",form,NULL,&r)){
            if(diagnostic&&diagnostic_cap)snprintf(diagnostic,diagnostic_cap,"Token request: %s",r.failure?r.failure:"unknown HTTPS failure");
            goto done;
        }
        /* The developer portal shows /oauth/token; the published API guide
         * documents /api/oauth/token. Fall back only on a definite 404 so a
         * one-time authorization code is never submitted twice after an
         * ambiguous transport or server failure. */
        if(r.status==404&&i+1<ARRAY_LEN(paths)){http_response_free(&r);continue;}
        if(r.status!=200){if(diagnostic&&diagnostic_cap)snprintf(diagnostic,diagnostic_cap,"Nextendo token endpoint returned HTTP %d",r.status);http_response_free(&r);goto done;}
        if(!json_parse(&d,r.body,r.body_len)){if(diagnostic&&diagnostic_cap)snprintf(diagnostic,diagnostic_cap,"Nextendo token endpoint returned HTTP 200 with an unrecognized response");http_response_free(&r);goto done;}
        int a=json_get(&d,0,"access_token"),rf=json_get(&d,0,"refresh_token"),ex=json_get(&d,0,"expires_in");uint64_t expires=0;
        ok=json_copy_string(&d,a,s->access_token,sizeof s->access_token)&&json_copy_string(&d,rf,s->refresh_token,sizeof s->refresh_token)&&json_u64(&d,ex,&expires)&&expires>0&&expires<=86400*30;
        http_response_free(&r);
        if(ok){s->access_expires_at=unix_seconds()+expires;if(diagnostic&&diagnostic_cap)diagnostic[0]=0;}
        else if(diagnostic&&diagnostic_cap)snprintf(diagnostic,diagnostic_cap,"HTTP 200 response did not contain valid access_token, refresh_token, and expires_in fields");
        break;
    }
    if(!ok&&diagnostic&&diagnostic_cap&&!diagnostic[0])snprintf(diagnostic,diagnostic_cap,"OAuth token exchange failed");
done:nextendo_auth_secure_clear(ecode,sizeof ecode);nextendo_auth_secure_clear(ered,sizeof ered);nextendo_auth_secure_clear(ever,sizeof ever);nextendo_auth_secure_clear(form,sizeof form);return ok;
}
static int fetch_profile(NextendoAuthSession*s){HttpResponse r;JsonDoc d;if(!https_json("GET","/api/oauth/userinfo",NULL,NULL,s->access_token,&r,&d))return 0;int pid=json_get(&d,0,"pid"),user=json_get(&d,0,"username");uint64_t p=0;int ok=r.status==200&&json_u64(&d,pid,&p)&&json_copy_string(&d,user,s->username,sizeof s->username);http_response_free(&r);if(ok)s->pid=p;return ok;}
/* POST /api/nex-token with the access token (MKWMP v1.5.0 NextendoApi.cs GameTokenAsync and its NEXTENDO_API.md:
 * {nex_token:"nx2...", pid, expires_in}; 403 = the link lacks game.matchmaking). An older PokeV build used GET: tried
 * only when the server answers 404/405 to POST, which mints nothing. Returns 1 ok, 0 transient failure, -1 refused
 * (401/403: link again). The answer's pid must be the profile's; expires_in is required (never assumed). */
static int fetch_nex_token(NextendoAuthSession*s,char*diag,size_t diagcap){
    static const char *const methods[]={"POST","GET"};
    for(size_t i=0;i<ARRAY_LEN(methods);i++){
        HttpResponse r;JsonDoc d;
        if(!https_request(methods[i],"/api/nex-token",NULL,NULL,s->access_token,&r)){if(diag)snprintf(diag,diagcap,"Game token request: %s",r.failure?r.failure:"HTTPS failure");return 0;}
        if((r.status==404||r.status==405)&&i+1<ARRAY_LEN(methods)){http_response_free(&r);continue;}
        if(r.status==401||r.status==403){if(diag)snprintf(diag,diagcap,r.status==403?"Nextendo refused the game token (HTTP 403): the link lacks the game.matchmaking scope - enable it for this application and sign in again":"Nextendo refused the game token (HTTP 401): sign in again");http_response_free(&r);return -1;}
        if(r.status!=200||!json_parse(&d,r.body,r.body_len)){if(diag)snprintf(diag,diagcap,"Nextendo game token endpoint returned HTTP %d",r.status);http_response_free(&r);return 0;}
        int tk=json_get(&d,0,"nex_token"),pid=json_get(&d,0,"pid"),ex=json_get(&d,0,"expires_in");uint64_t p=0,e=0;
        char tok[NEXTENDO_AUTH_TOKEN_CAP];
        int ok=json_copy_string(&d,tk,tok,sizeof tok)&&json_u64(&d,pid,&p)&&p==s->pid&&strncmp(tok,"nx2.",4)==0&&json_u64(&d,ex,&e)&&e<=86400u*30;
        http_response_free(&r);
        if(ok){memcpy(s->nex_token,tok,sizeof tok);s->nex_expires_at=unix_seconds()+e;}
        else if(diag)snprintf(diag,diagcap,"Nextendo game token answer was incomplete (nex_token, pid or expires_in)");
        nextendo_auth_secure_clear(tok,sizeof tok);
        return ok;
    }
    return 0;
}
/* grant_type=refresh_token (MKWMP NEXTENDO_API.md section 1: access 1 h, refresh 30 d and rotating - keep the newest;
 * a server that sends none left the old one good). 1 ok, 0 transient, -1 refused (400/401: invalid_grant, revoked). */
static int refresh_access(NextendoAuthSession*s){
    char erf[NEXTENDO_AUTH_TOKEN_CAP*3]={0},form[NEXTENDO_AUTH_TOKEN_CAP*3+128]={0};int rc=0;
    if(!url_encode(s->refresh_token,erf,sizeof erf))goto done;
    int n=snprintf(form,sizeof form,"grant_type=refresh_token&refresh_token=%s&client_id=%s",erf,CLIENT_ID);
    if(n<0||(size_t)n>=sizeof form)goto done;
    HttpResponse r;JsonDoc d;
    if(!https_request("POST","/api/oauth/token","application/x-www-form-urlencoded",form,NULL,&r))goto done;
    if(r.status==400||r.status==401){http_response_free(&r);rc=-1;goto done;}
    if(r.status!=200||!json_parse(&d,r.body,r.body_len)){http_response_free(&r);goto done;}
    {int a=json_get(&d,0,"access_token"),rf=json_get(&d,0,"refresh_token"),ex=json_get(&d,0,"expires_in");uint64_t e=0;
     char acc[NEXTENDO_AUTH_TOKEN_CAP],ref[NEXTENDO_AUTH_TOKEN_CAP];ref[0]=0;
     int ok=json_copy_string(&d,a,acc,sizeof acc)&&json_u64(&d,ex,&e)&&e<=86400u*30&&(rf<0||json_copy_string(&d,rf,ref,sizeof ref));
     http_response_free(&r);
     if(ok){memcpy(s->access_token,acc,sizeof acc);if(ref[0])memcpy(s->refresh_token,ref,sizeof ref);s->access_expires_at=unix_seconds()+e;rc=1;}
     nextendo_auth_secure_clear(acc,sizeof acc);nextendo_auth_secure_clear(ref,sizeof ref);}
done:nextendo_auth_secure_clear(erf,sizeof erf);nextendo_auth_secure_clear(form,sizeof form);return rc;
}
static int fetch_network(NextendoAuthSession*s){HttpResponse r;JsonDoc d;if(!https_json("GET","/api/developers/network-config",NULL,NULL,s->access_token,&r,&d))return 0;int sh=json_get(&d,0,"server_host"),nh=json_get(&d,0,"nat_host"),ca=json_get(&d,0,"ca_pem"),np=json_get(&d,0,"npln");int ok=r.status==200&&json_copy_string(&d,sh,s->server_host,sizeof s->server_host)&&json_copy_string(&d,nh,s->nat_host,sizeof s->nat_host)&&json_copy_string(&d,ca,s->ca_pem,sizeof s->ca_pem)&&np>=0&&d.t[np].type=='{'&&safe_host(s->server_host)&&safe_host(s->nat_host)&&pem_valid(s->ca_pem);
    if(ok){size_t n=(size_t)(d.t[np].end-d.t[np].start);if(n>=sizeof s->npln_json)ok=0;else{memcpy(s->npln_json,d.s+d.t[np].start,n);s->npln_json[n]=0;}}
    http_response_free(&r);return ok;}

static void *auth_worker(void*unused){(void)unused;char code[4096]={0};int cr=callback_wait(code,sizeof code);pthread_mutex_lock(&g.lock);net_sock_t ls=g.listener;g.listener=NET_BAD_SOCK;if(ls!=NET_BAD_SOCK)AUTH_CLOSE(ls);if(g.cancel||!net_is_enabled()){if(g.status!=NEXTENDO_AUTH_IDLE)g.status=NEXTENDO_AUTH_CANCELLED;pthread_mutex_unlock(&g.lock);goto done;}if(cr==-2){set_error_locked("Authorization was denied or cancelled in the browser");pthread_mutex_unlock(&g.lock);goto done;}if(cr!=1){set_error_locked(cr==0?"Authorization callback timed out or was invalid":"Authorization was cancelled");pthread_mutex_unlock(&g.lock);goto done;}g.status=NEXTENDO_AUTH_EXCHANGING;pthread_mutex_unlock(&g.lock);
    NextendoAuthSession s;memset(&s,0,sizeof s);char token_error[256]={0};if(!token_exchange(code,&s,token_error,sizeof token_error)){pthread_mutex_lock(&g.lock);if(!g.cancel&&net_is_enabled())set_error_locked(token_error);pthread_mutex_unlock(&g.lock);goto fail;}
    pthread_mutex_lock(&g.lock);if(g.cancel||!net_is_enabled()){if(g.status!=NEXTENDO_AUTH_IDLE)g.status=NEXTENDO_AUTH_CANCELLED;pthread_mutex_unlock(&g.lock);goto fail;}g.status=NEXTENDO_AUTH_FETCHING_PROFILE;pthread_mutex_unlock(&g.lock);
    {char diag[256]="Nextendo profile or network configuration was incomplete";if(!fetch_profile(&s)||fetch_nex_token(&s,diag,sizeof diag)!=1||!fetch_network(&s)){pthread_mutex_lock(&g.lock);if(!g.cancel&&net_is_enabled())set_error_locked(diag);pthread_mutex_unlock(&g.lock);goto fail;}}
    s.config_valid=1;pthread_mutex_lock(&g.lock);if(g.cancel||!net_is_enabled()){if(g.status!=NEXTENDO_AUTH_IDLE)g.status=NEXTENDO_AUTH_CANCELLED;pthread_mutex_unlock(&g.lock);goto fail;}nextendo_auth_secure_clear(&g.session,sizeof g.session);memcpy(&g.session,&s,sizeof s);g.status=NEXTENDO_AUTH_READY;g.error[0]=0;pthread_mutex_unlock(&g.lock);
fail: nextendo_auth_secure_clear(&s,sizeof s);
done: nextendo_auth_secure_clear(code,sizeof code);pthread_mutex_lock(&g.lock);nextendo_auth_secure_clear(g.verifier,sizeof g.verifier);nextendo_auth_secure_clear(g.state,sizeof g.state);g.worker_running=0;
#ifdef NEXTENDO_AUTH_TESTING
    pthread_cond_broadcast(&worker_exit_cv);
#endif
    pthread_mutex_unlock(&g.lock);return NULL;}
#endif /* HAVE_OPENSSL */

int nextendo_auth_begin(char *url_out,size_t url_capacity){
    if(!url_out||!url_capacity)return 0;url_out[0]=0;
    if(!net_is_enabled()){pthread_mutex_lock(&g.lock);set_error_locked("Enable Nextendo Online (BETA) first.");pthread_mutex_unlock(&g.lock);return 0;}
#ifndef HAVE_OPENSSL
    pthread_mutex_lock(&g.lock);set_error_locked("OpenSSL support is required for secure Nextendo OAuth");pthread_mutex_unlock(&g.lock);return 0;
#else
    pthread_mutex_lock(&g.lock);if(g.worker_running){pthread_mutex_unlock(&g.lock);return 0;}nextendo_auth_secure_clear(&g.session,sizeof g.session);memset(g.error,0,sizeof g.error);g.cancel=0;g.listener=NET_BAD_SOCK;pthread_mutex_unlock(&g.lock);
    net_platform_init();unsigned char rnd[32],vr[48];if(RAND_bytes(rnd,sizeof rnd)!=1||RAND_bytes(vr,sizeof vr)!=1){pthread_mutex_lock(&g.lock);set_error_locked("Secure random generation failed");pthread_mutex_unlock(&g.lock);return 0;}
    char state[64],verifier[96],challenge[96];if(!b64url(rnd,sizeof rnd,state,sizeof state)||!b64url(vr,sizeof vr,verifier,sizeof verifier)){nextendo_auth_secure_clear(rnd,sizeof rnd);nextendo_auth_secure_clear(vr,sizeof vr);return 0;}unsigned char hash[EVP_MAX_MD_SIZE];unsigned int hn=0;if(!EVP_Digest(verifier,strlen(verifier),hash,&hn,EVP_sha256(),NULL)||!b64url(hash,hn,challenge,sizeof challenge)){nextendo_auth_secure_clear(rnd,sizeof rnd);nextendo_auth_secure_clear(vr,sizeof vr);return 0;}nextendo_auth_secure_clear(rnd,sizeof rnd);nextendo_auth_secure_clear(vr,sizeof vr);nextendo_auth_secure_clear(hash,sizeof hash);
    net_sock_t ls=socket(AF_INET,SOCK_STREAM,0);if(ls==NET_BAD_SOCK)return 0;struct sockaddr_in sa;memset(&sa,0,sizeof sa);sa.sin_family=AF_INET;sa.sin_addr.s_addr=htonl(INADDR_LOOPBACK);sa.sin_port=0;if(bind(ls,(struct sockaddr*)&sa,sizeof sa)!=0||listen(ls,4)!=0){AUTH_CLOSE(ls);return 0;}auth_socklen_t sl=sizeof sa;if(getsockname(ls,(struct sockaddr*)&sa,&sl)!=0){AUTH_CLOSE(ls);return 0;}snprintf(g.redirect,sizeof g.redirect,"http://127.0.0.1:%u/callback",(unsigned)ntohs(sa.sin_port));
    char er[512],st[128],ch[128],sc[128],url[NEXTENDO_AUTH_URL_CAP];if(!url_encode(g.redirect,er,sizeof er)||!url_encode(state,st,sizeof st)||!url_encode(challenge,ch,sizeof ch)||!url_encode("identity game.matchmaking",sc,sizeof sc)){AUTH_CLOSE(ls);return 0;}int n=snprintf(url,sizeof url,AUTH_BASE "/api/oauth/authorize?response_type=code&client_id=%s&redirect_uri=%s&code_challenge=%s&code_challenge_method=S256&scope=%s&state=%s",CLIENT_ID,er,ch,sc,st);if(n<0||(size_t)n>=sizeof url|| (size_t)n>=url_capacity){AUTH_CLOSE(ls);return 0;}
    pthread_mutex_lock(&g.lock);memcpy(g.state,state,strlen(state)+1);memcpy(g.verifier,verifier,strlen(verifier)+1);memcpy(g.authorize_url,url,(size_t)n+1);g.listener=ls;g.status=NEXTENDO_AUTH_WAITING_CALLBACK;g.worker_running=1;pthread_mutex_unlock(&g.lock);pthread_t th;if(pthread_create(&th,NULL,auth_worker,NULL)!=0){pthread_mutex_lock(&g.lock);g.worker_running=0;g.listener=NET_BAD_SOCK;set_error_locked("Could not start OAuth callback worker");pthread_mutex_unlock(&g.lock);AUTH_CLOSE(ls);return 0;}pthread_detach(th);memcpy(url_out,url,(size_t)n+1);return 1;
#endif
}

void nextendo_auth_get_status(NextendoAuthSnapshot*out){if(!out)return;pthread_mutex_lock(&g.lock);out->status=g.status;snprintf(out->error,sizeof out->error,"%s",g.error);pthread_mutex_unlock(&g.lock);}
int nextendo_auth_copy_session(NextendoAuthSession*out){if(!out)return 0;pthread_mutex_lock(&g.lock);int ok=g.status==NEXTENDO_AUTH_READY&&g.session.pid&&g.session.access_token[0]&&g.session.refresh_token[0]&&g.session.nex_token[0]&&g.session.config_valid;if(ok)memcpy(out,&g.session,sizeof *out);else memset(out,0,sizeof *out);pthread_mutex_unlock(&g.lock);return ok;}
int nextendo_auth_copy_config(NextendoAuthSession*out){if(!out)return 0;pthread_mutex_lock(&g.lock);int ok=g.status==NEXTENDO_AUTH_READY&&g.session.config_valid;if(ok)memcpy(out,&g.session,sizeof *out);else memset(out,0,sizeof *out);pthread_mutex_unlock(&g.lock);return ok;}
void nextendo_auth_cancel(void){pthread_mutex_lock(&g.lock);g.cancel=1;if(g.status==NEXTENDO_AUTH_WAITING_CALLBACK)g.status=NEXTENDO_AUTH_CANCELLED;pthread_mutex_unlock(&g.lock);}
void nextendo_auth_signout(void){nextendo_auth_cancel();pthread_mutex_lock(&g.lock);if(g.listener!=NET_BAD_SOCK){AUTH_CLOSE(g.listener);g.listener=NET_BAD_SOCK;}nextendo_auth_secure_clear(&g.session,sizeof g.session);nextendo_auth_secure_clear(g.state,sizeof g.state);nextendo_auth_secure_clear(g.verifier,sizeof g.verifier);g.error[0]=0;g.status=NEXTENDO_AUTH_IDLE;pthread_mutex_unlock(&g.lock);nextendo_id_token_clear();nxe_clear_network();ngr_clear();net_bsd_shutdown_all();}

/* ---- launcher -> runtime handoff (same process) and renewal ------------------------------------------------------ */
static void experiment_network(const NextendoAuthSession*s);
static int publish_locked_copy(const NextendoAuthSession*s){
    NextendoIdTokenIdentity id={0};id.pid=s->pid;id.account_username=s->username;id.nex_token=s->nex_token;id.nex_token_expires_at=s->nex_expires_at;
    int ok=nextendo_id_token_set_identity(&id)==NEXTENDO_ID_TOKEN_OK;
    if(ok&&nxe_profile()!=NXE_OFF)experiment_network(s);  /* (opt-in only; off, routing is untouched) */
    return ok;
}
int nextendo_auth_refresh(void){
#ifndef HAVE_OPENSSL
    return 0;
#else
    static pthread_mutex_t once=PTHREAD_MUTEX_INITIALIZER;  /* one renewal at a time (acc may ask from several threads) */
    pthread_mutex_lock(&once);
    NextendoAuthSession s;memset(&s,0,sizeof s);int ok=0,refused=0;
    if(!net_is_enabled()){nextendo_id_token_clear();goto out;}
    if(!nextendo_auth_copy_session(&s))goto out;
    uint64_t now=unix_seconds();
    if(s.nex_expires_at>now+3600){ok=net_is_enabled()&&publish_locked_copy(&s);if(!ok)fprintf(stderr,"[nextendo] runtime store refused the session: %s\n",nextendo_id_token_last_reject());goto out;}  /* renewed by another caller, or acc pulling a session it never got */
    if(s.access_expires_at<=now+60){int r=refresh_access(&s);if(r<0)refused=1;if(r!=1)goto out;}
    {char diag[256];int r=fetch_nex_token(&s,diag,sizeof diag);
     if(r==-1&&s.access_expires_at>now+60){int a=refresh_access(&s);if(a<0)refused=1;else if(a==1)r=fetch_nex_token(&s,diag,sizeof diag);}
     if(r==-1)refused=1;if(r!=1)goto out;}
    if(!net_is_enabled()){nextendo_id_token_clear();goto out;}
    pthread_mutex_lock(&g.lock);
    if(g.status==NEXTENDO_AUTH_READY&&g.session.pid==s.pid&&net_is_enabled()){
        memcpy(g.session.access_token,s.access_token,sizeof s.access_token);memcpy(g.session.refresh_token,s.refresh_token,sizeof s.refresh_token);
        memcpy(g.session.nex_token,s.nex_token,sizeof s.nex_token);g.session.access_expires_at=s.access_expires_at;g.session.nex_expires_at=s.nex_expires_at;ok=1;
    }
    pthread_mutex_unlock(&g.lock);
    if(ok&&net_is_enabled())ok=publish_locked_copy(&s);
    else{ok=0;nextendo_id_token_clear();}
out:
    if(refused){  /* revoked consent / expired refresh token: this run is signed out; the game sees no session */
        nextendo_auth_signout();
        pthread_mutex_lock(&g.lock);set_error_locked("Nextendo refused to renew the session; sign in again");pthread_mutex_unlock(&g.lock);
    }
    nextendo_auth_secure_clear(&s,sizeof s);pthread_mutex_unlock(&once);return ok;
#endif
}
static const char *status_name(NextendoAuthStatus st){
    switch(st){case NEXTENDO_AUTH_IDLE:return "idle";case NEXTENDO_AUTH_WAITING_CALLBACK:return "waiting-callback";case NEXTENDO_AUTH_EXCHANGING:return "exchanging";
    case NEXTENDO_AUTH_FETCHING_PROFILE:return "fetching-profile";case NEXTENDO_AUTH_READY:return "ready";case NEXTENDO_AUTH_CANCELLED:return "cancelled";case NEXTENDO_AUTH_FAILED:return "failed";}
    return "unknown";
}
/* Why there is no usable launcher session: generic, never an account value. NULL when there is one. */
static const char *session_problem(void){
    const char *why=NULL;pthread_mutex_lock(&g.lock);
    if(g.status!=NEXTENDO_AUTH_READY)why="launcher account not linked in this run";
    else if(!g.session.pid)why="session has no pid";
    else if(!g.session.access_token[0]||!g.session.refresh_token[0])why="session has no OAuth tokens";
    else if(!g.session.nex_token[0])why="session has no game token";
    else if(!g.session.config_valid)why="network configuration missing";
    pthread_mutex_unlock(&g.lock);return why;
}
void nextendo_auth_log_status(const char *where){
    NextendoAuthSnapshot a;nextendo_auth_get_status(&a);const char *p=session_problem();
    uint64_t now=unix_seconds(),exp=0;pthread_mutex_lock(&g.lock);exp=g.session.nex_expires_at;pthread_mutex_unlock(&g.lock);
    fprintf(stderr,"[nextendo] %s: launcher status %s; %s",where,status_name(a.status),p?p:"session complete");
    if(!p)fprintf(stderr,"; game token %s",exp>now+3600?"valid (>1 h left)":exp>now?"valid (<1 h left: renews)":"expired (renews)");
    fprintf(stderr,"\n");
}
NextendoLaunchBlock nextendo_auth_launch_block_reason(int net_enabled,NextendoAuthStatus status,int profile_compatible,int session_complete){
    if(!net_enabled)return NEXTENDO_LAUNCH_ALLOWED;
    if(status==NEXTENDO_AUTH_WAITING_CALLBACK||status==NEXTENDO_AUTH_EXCHANGING||status==NEXTENDO_AUTH_FETCHING_PROFILE)
        return NEXTENDO_LAUNCH_AUTH_IN_PROGRESS;
    if(status!=NEXTENDO_AUTH_READY)return NEXTENDO_LAUNCH_SIGNIN_REQUIRED;
    if(!profile_compatible)return NEXTENDO_LAUNCH_PROFILE_INCOMPATIBLE;
    if(!session_complete)return NEXTENDO_LAUNCH_CONFIG_INCOMPLETE;
    return NEXTENDO_LAUNCH_ALLOWED;
}
NextendoLaunchBlock nextendo_auth_check_launch_gate(void){
    if(!net_is_enabled())return NEXTENDO_LAUNCH_ALLOWED;
    int profile_ok=(nxe_profile()==NXE_NPLN_REFERENCE)?1:0;
    pthread_mutex_lock(&g.lock);
    NextendoAuthStatus st=g.status;
    /* Coherent with launcher_run() -> nextendo_auth_publish_to_runtime() -> boot() -> fs_init() -> ngr_prepare_layer():
     * all tokens, network hosts, and CA PEM must be present before the game boots so gRPC roots are staged in RomFS. */
    int complete=(st==NEXTENDO_AUTH_READY&&g.session.pid!=0&&g.session.access_token[0]!=0&&
                  g.session.refresh_token[0]!=0&&g.session.nex_token[0]!=0&&g.session.config_valid!=0&&
                  g.session.server_host[0]!=0&&g.session.nat_host[0]!=0&&g.session.ca_pem[0]!=0)?1:0;
    pthread_mutex_unlock(&g.lock);
    return nextendo_auth_launch_block_reason(1,st,profile_ok,complete);
}
void nextendo_auth_attach_runtime(void){nextendo_id_token_set_refresher(nextendo_auth_refresh);}
/* LARECOMP_NEXTENDO_EXPERIMENT only: network-config's hosts and CA to the runtime's routing (nextendo_experiment.h),
 * and the npln block's key NAMES (never values) to the log, to learn its schema. */
static void experiment_network(const NextendoAuthSession*s){
    nxe_set_network(s->server_host,s->nat_host,s->ca_pem);
    char keys[512]="";size_t w=0;
#ifdef HAVE_OPENSSL
    static JsonDoc d;
    if(s->npln_json[0]&&json_parse(&d,s->npln_json,strlen(s->npln_json))&&d.t[0].type=='{'){
        for(int i=1;i<d.count&&d.t[i].start<d.t[0].end;i=token_next(&d,token_next(&d,i))){
            if(d.t[i].parent!=0||d.t[i].type!='"')continue;
            int kl=d.t[i].end-d.t[i].start-2;if(kl<=0||kl>40||w+(size_t)kl+3>=sizeof keys)break;
            int sane=1;for(int k=0;k<kl;k++){char c=d.s[d.t[i].start+1+k];if(!(isalnum((unsigned char)c)||c=='_'||c=='-'))sane=0;}
            if(!sane)continue;
            if(w)keys[w++]=',';memcpy(keys+w,d.s+d.t[i].start+1,(size_t)kl);w+=(size_t)kl;keys[w]=0;
        }
    }
#endif
    fprintf(stderr,"[nextendo-exp] profile %s: network-config routing on (server and NAT hosts, CA %s); npln keys: %s\n",
            nxe_profile_name(nxe_profile()),s->ca_pem[0]?"present":"absent",w?keys:"(none)");
}
int nextendo_auth_publish_to_runtime(void){
    NextendoAuthSession s;const char *why;int ok=0;
    nextendo_auth_attach_runtime();
    if(!net_is_enabled()){why="online mode disabled (net_enabled=0)";nextendo_id_token_clear();goto report;}
    if((why=session_problem())){nextendo_id_token_clear();goto report;}
    if(!nextendo_auth_copy_session(&s)){why="session changed while handing over";nextendo_id_token_clear();goto report;}
    uint64_t exp=s.nex_expires_at;nextendo_auth_secure_clear(&s,sizeof s);
    if(exp<=unix_seconds()+3600){  /* (MKWMP: a token handed to the game has >= 1 h left) */
        ok=nextendo_auth_refresh();
        if(!ok)why=session_problem()?"renewal refused: signed out":"game token renewal failed (network or server)";
        goto report;
    }
    if(!nextendo_auth_copy_session(&s)){why="session changed while handing over";nextendo_id_token_clear();goto report;}
    ok=publish_locked_copy(&s);
    nextendo_auth_secure_clear(&s,sizeof s);
    if(!ok){why=nextendo_id_token_last_reject();nextendo_id_token_clear();}
report:
    fprintf(stderr,"[nextendo] publish to runtime: %s%s%s\n",ok?"ok":"failed",ok?"":" - ",ok?"":why?why:"unknown");
    return ok;
}

#ifdef NEXTENDO_AUTH_TESTING
/* tools/test_net_services.c only: wait until the sign-in worker has really exited (worker_running cleared, signalled
 * by the worker itself). Cancel and signout only ask it to stop - it can sit in its 250 ms select first - so the
 * status (IDLE / CANCELLED) says nothing about the thread. Returns 1 when no worker is running, 0 when timeout_ms
 * passed first (a bound that only turns a worker that never exits into a failure instead of a hang). */
int nextendo_auth_test_wait_worker_exit(unsigned timeout_ms){
    struct timespec until;clock_gettime(CLOCK_REALTIME,&until);
    until.tv_sec+=timeout_ms/1000;until.tv_nsec+=(long)(timeout_ms%1000)*1000000L;
    if(until.tv_nsec>=1000000000L){until.tv_sec++;until.tv_nsec-=1000000000L;}
    int ok=1;pthread_mutex_lock(&g.lock);
    while(g.worker_running){if(pthread_cond_timedwait(&worker_exit_cv,&g.lock,&until)!=0&&g.worker_running){ok=0;break;}}
    pthread_mutex_unlock(&g.lock);return ok;}
#endif

#ifdef NEXTENDO_AUTH_TESTING
/* tools/test_net_services.c only: put a session in as the sign-in worker would, without the network. */
void nextendo_auth_test_set_session(const NextendoAuthSession*s){pthread_mutex_lock(&g.lock);nextendo_auth_secure_clear(&g.session,sizeof g.session);memcpy(&g.session,s,sizeof *s);g.status=NEXTENDO_AUTH_READY;pthread_mutex_unlock(&g.lock);}
#endif
