// HD texture pack files: a .dds file's layout, and the queue of pack files read ahead (hd_read.h).
// A pack texture (a 2048 x 2048 BC7 with its mips: 5.6 MB) was read from disk, copied twice and its image made on the
// render thread as the game uploaded the texture: a player's tour with the whole game's pack had the render thread at
// 42 ms on average in its slow frames, 16 without the pack. Now the upload asks for the file (hdq_ask) and uploads the
// game's own image as if there were no pack; reader threads read the file straight into an upload buffer of its own
// and make its image (the backend's read), and between frames (hdq_frame, from the present) the textures waiting for it
// get that image and its copy - at most frame_max bytes a frame, and at most ahead_max read ahead (host memory). A
// texture can so show the game's image for a frame or a few; a file already read (another texture with the same
// contents asked for it) is used on the spot. A file that can't be read or is malformed leaves the game's image (or the
// .png of the same name, on the spot); GPU memory near its budget (the backend's read: HDQ_NO_ROOM) too, and no new
// requests for HDQ_NO_ROOM_PAUSE_NS.
// The requests are read oldest first (a load's first textures don't wait behind its last), and the render thread's
// work on them (the backend's install, fallback and free: Vulkan commands) runs without the queue's lock, so the
// readers never wait for it.
// Checked by tools/test_hd_read.py.
#include "hd_read.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ================================================================== .dds layout
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

uint32_t hd_dds_level_dim(uint32_t d, uint32_t lv) { return lv < 32 && d >> lv ? d >> lv : 1; }

uint64_t hd_dds_level_bytes(const HdDds *o, uint32_t lv) {
    uint64_t bw = ((uint64_t)hd_dds_level_dim(o->w, lv) + 3) / 4, bh = ((uint64_t)hd_dds_level_dim(o->h, lv) + 3) / 4;
    return bw * bh * o->bpb;
}

int hd_dds_layout(const uint8_t *d, size_t len, uint64_t file_len, HdDds *o) {
    memset(o, 0, sizeof *o);
    // (the magic, and the header's own size field: 124)
    if (len < 128 || memcmp(d, "DDS ", 4) || rd32(d + 4) != 124) return HD_DDS_NOT_DDS;
    o->h = rd32(d + 12), o->w = rd32(d + 16), o->levels = rd32(d + 28);
    uint32_t fourcc = rd32(d + 84), dxgi = 0;
    o->off = 128, o->bpb = 16;
    if (!memcmp(&fourcc, "DX10", 4)) {
        if (len < HD_DDS_HEADER) return HD_DDS_NOT_DDS;
        dxgi = rd32(d + 128);
        // (one 2D texture: resource dimension 3, array size 1 - a cube or an array isn't a pack texture)
        if (rd32(d + 132) != 3 || rd32(d + 140) != 1) return HD_DDS_FORMAT;
        o->off = HD_DDS_HEADER;
    } else if (!memcmp(&fourcc, "DXT1", 4)) dxgi = HD_DXGI_BC1;
    else if (!memcmp(&fourcc, "DXT5", 4)) dxgi = HD_DXGI_BC3;
    switch (dxgi) {
    case HD_DXGI_BC7: case HD_DXGI_BC7_SRGB: case HD_DXGI_BC3: case HD_DXGI_BC3_SRGB: break;
    case HD_DXGI_BC1: case HD_DXGI_BC1_SRGB: o->bpb = 8; break;
    default: return HD_DDS_FORMAT;
    }
    o->dxgi = dxgi;
    if (!o->w || !o->h || o->w > HD_DDS_MAX_DIM || o->h > HD_DDS_MAX_DIM) return HD_DDS_SIZE;
    // (the levels a full chain has at this size, at most: 0 in the header is one)
    uint32_t full = 1;
    for (uint32_t m = o->w > o->h ? o->w : o->h; m > 1; m >>= 1) full++;
    if (!o->levels) o->levels = 1;
    if (o->levels > HD_DDS_MAX_LEVELS || o->levels > full) return HD_DDS_LEVELS;
    for (uint32_t lv = 0; lv < o->levels; lv++) o->total += hd_dds_level_bytes(o, lv);  // (<= ~358 MB: no overflow)
    if (o->off + o->total > file_len) return HD_DDS_TRUNCATED;
    return HD_DDS_OK;
}

const char *hd_dds_why(int err) {
    switch (err) {
    case HD_DDS_OK: return "ok";
    case HD_DDS_NOT_DDS: return "not a DDS file";
    case HD_DDS_FORMAT: return "unsupported DDS format (BC7 / BC1 / BC3, one 2D image)";
    case HD_DDS_SIZE: return "width or height out of range";
    case HD_DDS_LEVELS: return "more mip levels than its size has";
    case HD_DDS_TRUNCATED: return "truncated";
    default: return "?";
    }
}

// ================================================================== a pack folder's index
static int hd_cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }

int hd_set_scan(HdSet *s, const char *dir) {
    free(s->h);
    memset(s, 0, sizeof *s);
    snprintf(s->dir, sizeof s->dir, "%s", dir);
    DIR *d = opendir(dir);
    if (!d) return 0;
    int cap = 0;
    for (struct dirent *de; (de = readdir(d));) {
        unsigned long long h;
        char ext[8] = "";
        if (strlen(de->d_name) != 20 || sscanf(de->d_name, "%16llx.%4s", &h, ext) != 2 || (strcmp(ext, "png") && strcmp(ext, "dds")))
            continue;
        if (s->n == cap) {
            int c = cap ? cap * 2 : 1024;
            uint64_t *nh = realloc(s->h, c * sizeof *nh);
            if (!nh) break;  // (out of memory: the ones so far)
            s->h = nh, cap = c;
        }
        s->h[s->n++] = h;
    }
    closedir(d);
    if (!s->n) return 0;
    qsort(s->h, s->n, sizeof *s->h, hd_cmp);
    int k = 0;
    for (int i = 0; i < s->n; i++) if (!k || s->h[i] != s->h[k - 1]) s->h[k++] = s->h[i];
    return s->n = k;
}

bool hd_set_has(const HdSet *s, uint64_t h) { return s->n && bsearch(&h, s->h, s->n, sizeof h, hd_cmp); }

// ================================================================== a pack's manifest
bool hd_pack_check(const char *dir, const char *hash_name, int version, char *why, size_t why_len) {
    char path[300], line[200], name[64] = "tex_hash_full";
    int ver = 1, has_hash = 0;
    snprintf(path, sizeof path, "%s/pack.txt", dir);
    FILE *f = fopen(path, "rb");
    if (f) {
        has_hash = -1;
        while (fgets(line, sizeof line, f)) {
            char n[64];
            int v;
            if (sscanf(line, "hash %63s %d", n, &v) == 2) snprintf(name, sizeof name, "%s", n), ver = v, has_hash = 1;
        }
        fclose(f);
    }
    if (has_hash < 0) {
        snprintf(why, why_len, "%s has no \"hash\" line", path);
        return false;
    }
    if (strcmp(name, hash_name) || ver != version) {
        snprintf(why, why_len, "made for texture hash %s version %d, this build looks textures up by %s version %d - "
                 "delete it and create it again (Files > HD Textures)", name, ver, hash_name, version);
        return false;
    }
    snprintf(why, why_len, "%s version %d%s", name, ver, has_hash ? "" : " (no pack.txt: a pack made before it)");
    return true;
}

// ================================================================== the read-ahead queue
void hdq_init(HdQueue *q, const HdOps *ops, int readers, uint64_t ahead_max, uint64_t frame_max) {
    memset(q, 0, sizeof *q);
    q->ops = ops;
    q->readers = readers < 1 ? 1 : readers > 4 ? 4 : readers;
    q->ahead_max = ahead_max, q->frame_max = frame_max;
    pthread_mutex_init(&q->mu, NULL);
    pthread_cond_init(&q->cv, NULL);
}

static void *hdq_reader(void *arg) {
    HdQueue *q = arg;
    pthread_mutex_lock(&q->mu);
    for (;;) {
        if (q->stop) break;
        HdReq *r = q->head;
        while (r && r->state != HDQ_QUEUED) r = r->next;
        if (!r || q->ahead >= q->ahead_max) { pthread_cond_wait(&q->cv, &q->mu); continue; }
        r->state = HDQ_READING;
        pthread_mutex_unlock(&q->mu);
        int st = q->ops->read(q->ops->u, r);
        pthread_mutex_lock(&q->mu);
        r->state = st == HDQ_READ || st == HDQ_NO_ROOM ? st : HDQ_FAILED;
        if (r->state == HDQ_READ) q->ahead += r->o.total;
        else if (r->state == HDQ_NO_ROOM) q->no_room++, q->no_room_until = q->ops->now(q->ops->u) + HDQ_NO_ROOM_PAUSE_NS;
        else q->failed++;
    }
    pthread_mutex_unlock(&q->mu);
    return NULL;
}

// (mu held) r leaves the list; the caller frees it (without mu)
static void hdq_unlink(HdQueue *q, HdReq *r) {
    HdReq *prev = NULL;
    for (HdReq *p = q->head; p; prev = p, p = p->next) {
        if (p != r) continue;
        if (prev) prev->next = r->next;
        else q->head = r->next;
        if (q->tail == r) q->tail = prev;
        break;
    }
    if (r->state == HDQ_READ) q->ahead -= r->o.total;
    pthread_cond_broadcast(&q->cv);  // (room read ahead again)
}

static void hdq_free(HdQueue *q, HdReq *r) {
    q->ops->free(q->ops->u, r);
    free(r);
}

bool hdq_ask(HdQueue *q, void *tex, uint64_t h, const char *path) {
    const HdOps *o = q->ops;
    if (o->now(o->u) < q->no_room_until) { q->skipped++; return false; }
    for (int i = 0; i < q->wait_n; i++)
        if (q->wait[i].tex == tex && q->wait[i].r->h == h) return false;  // (asked already)
    if (q->wait_n == q->wait_cap) {  // (room for the wait first: a request is never left with nobody waiting)
        int cap = q->wait_cap ? q->wait_cap * 2 : 256;
        HdWait *w = realloc(q->wait, cap * sizeof *w);
        if (!w) return false;
        q->wait = w, q->wait_cap = cap;
    }
    pthread_mutex_lock(&q->mu);
    HdReq *r = q->head;
    while (r && r->h != h) r = r->next;
    int st = r ? r->state : -1;
    if (st == HDQ_READ || st == HDQ_FAILED || st == HDQ_NO_ROOM) {
        // (done: given now - r stays listed, and only this thread frees, so it can't go meanwhile)
        pthread_mutex_unlock(&q->mu);
        if (st == HDQ_READ) {
            bool ok = o->install(o->u, tex, r);
            if (ok) q->given++, q->given_bytes += r->o.total;
            return ok;
        }
        return st == HDQ_FAILED && o->fallback(o->u, tex, h);
    }
    if (!r) {
        r = calloc(1, sizeof *r);
        if (!r) { pthread_mutex_unlock(&q->mu); return o->fallback(o->u, tex, h); }
        r->h = h;
        snprintf(r->path, sizeof r->path, "%s", path);
        if (q->tail) q->tail->next = r;
        else q->head = r;
        q->tail = r;
        pthread_cond_signal(&q->cv);
    }
    r->refs++;
    q->wait[q->wait_n++] = (HdWait){tex, r};
    while (q->started < q->readers) {  // (the readers start with the first request)
        if (pthread_create(&q->th[q->started], NULL, hdq_reader, q)) break;
        q->started++;
    }
    pthread_mutex_unlock(&q->mu);
    return false;
}

void hdq_frame(HdQueue *q) {
    if (!q->wait_n) return;
    const HdOps *o = q->ops;
    // which waits are done, under the lock (the states); the work on them without it
    int n = 0, k = 0;
    uint64_t bytes = 0;
    HdWait *todo = malloc(q->wait_n * sizeof *todo);
    if (!todo) return;
    pthread_mutex_lock(&q->mu);
    for (int i = 0; i < q->wait_n; i++) {
        HdWait w = q->wait[i];
        int st = w.r->state;
        bool ready = st == HDQ_FAILED || st == HDQ_NO_ROOM || (st == HDQ_READ && (bytes < q->frame_max || !w.tex));
        if (!ready) { q->wait[k++] = w; continue; }
        if (st == HDQ_READ && w.tex) bytes += w.r->o.total;
        todo[n++] = w;
    }
    q->wait_n = k;
    pthread_mutex_unlock(&q->mu);
    for (int i = 0; i < n; i++) {
        HdWait w = todo[i];
        if (!w.tex || !o->want(o->u, w.tex, w.r->h)) continue;  // (destroyed, rewritten or HD off meanwhile)
        if (w.r->state == HDQ_READ) {
            if (o->install(o->u, w.tex, w.r)) q->given++, q->given_bytes += w.r->o.total;
        } else if (w.r->state == HDQ_FAILED) o->fallback(o->u, w.tex, w.r->h);
    }
    // the requests nobody waits for any more go (their buffers after the GPU's copies: the backend's free)
    int nf = 0;
    pthread_mutex_lock(&q->mu);
    for (int i = 0; i < n; i++)
        if (--todo[i].r->refs == 0) hdq_unlink(q, todo[i].r), todo[nf++] = todo[i];
    pthread_mutex_unlock(&q->mu);
    for (int i = 0; i < nf; i++) hdq_free(q, todo[i].r);
    free(todo);
}

void hdq_forget(HdQueue *q, void *tex) {
    for (int i = 0; i < q->wait_n; i++)
        if (q->wait[i].tex == tex) q->wait[i].tex = NULL;  // (hdq_frame drops it once its file is done)
}

void hdq_stop(HdQueue *q) {
    pthread_mutex_lock(&q->mu);
    q->stop = true;
    pthread_cond_broadcast(&q->cv);
    pthread_mutex_unlock(&q->mu);
    for (int i = 0; i < q->started; i++) pthread_join(q->th[i], NULL);
    q->started = 0;
    for (HdReq *r = q->head, *next; r; r = next) next = r->next, hdq_free(q, r);
    q->head = q->tail = NULL, q->ahead = 0;
    free(q->wait);
    q->wait = NULL, q->wait_n = q->wait_cap = 0;
}
