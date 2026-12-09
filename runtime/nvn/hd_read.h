// HD texture pack files (hd_read.c): a .dds file's layout, and the queue of pack files read ahead on reader threads.
// Backend-free - the Vulkan backend (vulkan/textures.c) gives the queue its calls (HdOps) - so the parser, the
// readers, the hand-over between frames and the lifetimes run in tools/test_hd_read.py against fakes.
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {  // (the start screen, launcher.mm: hd_pack_check)
#endif

// ---- a .dds file's layout: BC7 / BC1 / BC3 (DX10 header, sRGB or not; or the legacy DXT1 / DXT5 codes), one 2D
// image with its mip levels, as tools/za/hd_pack.py writes them
#define HD_DDS_HEADER 148     // bytes the layout is read from (the DX10 header's end; a legacy file's data starts at 128)
#define HD_DDS_MAX_DIM 16384  // (Vulkan's guaranteed 2D limit is 4096, the GPUs' 16384 or more; the pack's are <= 4096)
#define HD_DDS_MAX_LEVELS 15  // (a full chain at 16384)
enum { HD_DXGI_BC1 = 71, HD_DXGI_BC1_SRGB = 72, HD_DXGI_BC3 = 77, HD_DXGI_BC3_SRGB = 78, HD_DXGI_BC7 = 98, HD_DXGI_BC7_SRGB = 99 };
typedef struct { uint32_t dxgi, w, h, levels, bpb; uint64_t off, total; } HdDds;  // (off: the first level; total: all levels)
enum { HD_DDS_OK, HD_DDS_NOT_DDS, HD_DDS_FORMAT, HD_DDS_SIZE, HD_DDS_LEVELS, HD_DDS_TRUNCATED };
// hdr: the file's first hdr_len bytes (at most HD_DDS_HEADER are read), file_len: its size. HD_DDS_OK or why not
int hd_dds_layout(const uint8_t *hdr, size_t hdr_len, uint64_t file_len, HdDds *o);
uint32_t hd_dds_level_dim(uint32_t d, uint32_t lv);         // a level's width or height
uint64_t hd_dds_level_bytes(const HdDds *o, uint32_t lv);  // a level's bytes in the file
const char *hd_dds_why(int err);

// ---- a pack folder's index: the sorted hashes of its <16 hex digits>.dds / .png files (a texture there as both: once)
typedef struct { uint64_t *h; int n; char dir[48]; } HdSet;
int hd_set_scan(HdSet *s, const char *dir);  // (s zeroed or scanned before: replaced) its count; 0: no folder / none
bool hd_set_has(const HdSet *s, uint64_t h);

// ---- a pack's manifest, <dir>/pack.txt (tools/za/hd_pack.py writes it first): its files are named by a texture hash,
// and a pack made with another hash (or another version of it, tex_hash.h TEX_HASH_PACK_VERSION) would match nothing -
// or the wrong textures. "hash <name> <version>" must be the runtime's. No pack.txt: a pack made before it, all of
// them tex_hash_full version 1. true: usable; false: why (for the log and the start screen)
bool hd_pack_check(const char *dir, const char *hash_name, int version, char *why, size_t why_len);

// ---- the read-ahead queue
enum { HDQ_QUEUED, HDQ_READING, HDQ_READ, HDQ_FAILED, HDQ_NO_ROOM };  // a request's state
typedef struct HdReq {
    uint64_t h;
    char path[96];
    HdDds o;
    uint64_t buf, buf_mem, img, img_mem;  // (the backend's: its read fills them, its install takes img, its free ends them)
    bool copied;                          // (the backend's install recorded a copy from buf: its free waits for the GPU)
    int state, refs;                      // (refs: the textures waiting for it)
    struct HdReq *next;
} HdReq;
typedef struct {
    // a reader thread: r->path into r's buffer and image: HDQ_READ, HDQ_FAILED (none / unreadable / malformed: the
    // texture keeps the game's image, or gets the .png if there is one) or HDQ_NO_ROOM (GPU memory near its budget)
    int (*read)(void *u, HdReq *r);
    // the render thread's (as all below): tex still holds contents h and wants its HD image (not rewritten, not
    // destroyed, HD still on)
    bool (*want)(void *u, void *tex, uint64_t h);
    bool (*install)(void *u, void *tex, HdReq *r);    // tex gets r's image (r->img, taken; or one made for it)
    bool (*fallback)(void *u, void *tex, uint64_t h); // no .dds read: the .png, on the spot (true: installed)
    void (*free)(void *u, HdReq *r);                  // r's buffer and unused image (r->copied: after the GPU's copies)
    uint64_t (*now)(void *u);                         // ns, monotonic
    void *u;
} HdOps;
typedef struct { void *tex; HdReq *r; } HdWait;
typedef struct {
    const HdOps *ops;
    pthread_mutex_t mu;  // (the requests' list, states and ahead; the readers' wake-up)
    pthread_cond_t cv;
    HdReq *head, *tail;  // (every request asked for and not yet done with; read oldest first)
    uint64_t ahead, ahead_max, frame_max;  // (bytes read and not yet given; their limits: read ahead, given a frame)
    HdWait *wait;        // (render thread only: the textures waiting, in the order they asked)
    int wait_n, wait_cap;
    int readers, started;
    pthread_t th[4];
    bool stop;
    uint64_t no_room_until;  // (a read found no room: no new requests until then)
    uint64_t given, given_bytes, failed, no_room, skipped;  // (counts: the log, the tests)
} HdQueue;
#define HDQ_NO_ROOM_PAUSE_NS 2000000000ull

void hdq_init(HdQueue *q, const HdOps *ops, int readers, uint64_t ahead_max, uint64_t frame_max);
// the upload found tex's contents h in the pack (render thread): true if it got its HD image now (the file already read
// for another texture, or the .png), false if it's to upload the game's own image for now (hdq_frame gives it the HD
// one once read). The readers start with the first request.
bool hdq_ask(HdQueue *q, void *tex, uint64_t h, const char *path);
void hdq_frame(HdQueue *q);               // between frames: the textures whose files are read get them, frame_max bytes at most
void hdq_forget(HdQueue *q, void *tex);   // tex destroyed: dropped from the waits (render thread)
void hdq_stop(HdQueue *q);                // the readers joined, every request freed (tests; shutdown)

#ifdef __cplusplus
}
#endif
