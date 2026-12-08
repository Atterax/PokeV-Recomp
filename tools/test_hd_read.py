"""HD texture pack reads (runtime/nvn/hd_read.c) against a fake backend (tools/test_hd_read.c): the .dds parser
(valid, truncated, malformed and fuzzed headers), the pack index, and the read-ahead queue (a file read once for two
textures, failed reads, HD off, textures destroyed or rewritten while their file is read, the frame and read-ahead
limits, oldest-first reads, the no-room pause, shutdown, and a 4-reader stress run checking every buffer and image ends
once). Built twice: plain, and with -fsanitize=undefined trapping (shifts past the width, overflow).
Then the Vulkan side's lifetimes with the production code (runtime/nvn/vulkan/textures.c's hdv_free, defer and
vk_collect_dead, cut out of the file) against recording stubs: a request's upload buffer, copied from by the GPU, is
destroyed through VMA once its submissions are done, not before, and once; one never copied goes at once, and so does
an image no texture took; the other dead kinds (raw buffers, images, views) keep their own destroy calls."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
cc = shlex.split(os.environ.get('CC', 'clang'))
failed = 0
with tempfile.TemporaryDirectory() as directory:
    for name, flags in (('plain', ['-O1']), ('ubsan', ['-O1', '-fsanitize=undefined', '-fsanitize-trap=undefined'])):
        exe = Path(directory) / (f'hd-read-{name}.exe' if os.name == 'nt' else f'hd-read-{name}')
        subprocess.run(cc + ['-std=gnu11', '-Wall', '-Werror', '-pthread'] + flags +
                       ['tools/test_hd_read.c', 'runtime/nvn/hd_read.c', '-o', str(exe)], cwd=ROOT, check=True)
        work = Path(directory) / name
        work.mkdir()
        r = subprocess.run([str(exe), str(work)], capture_output=True, text=True, timeout=300)
        print(f'{name}:')
        print(r.stdout + r.stderr, end='')
        if r.returncode:
            print(f'{name}: exit code {r.returncode}')
            failed += 1

src = (ROOT / 'runtime/nvn/vulkan/textures.c').read_text(encoding='utf-8')
def cut(start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]
production = chr(10).join([
    cut('typedef struct { VkImage img; VmaAllocation mem;', '// The sRGB / UNORM counterpart'),
    cut('static void defer(Dead d) {', 'void vk_dl_note_upload('),
    cut('static void hdv_free(void *u, HdReq *r) {', 'static uint64_t hdv_now('),
])
harness = r'''
#include "hd_read.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct VkImage_T *VkImage;
typedef struct VkImageView_T *VkImageView;
typedef struct VkBuffer_T *VkBuffer;
typedef struct VkDeviceMemory_T *VkDeviceMemory;
typedef struct VkDevice_T *VkDevice;
typedef struct VmaAllocation_T *VmaAllocation;
typedef struct VmaAllocator_T *VmaAllocator;
typedef struct TexBackend TexBackend;
#define VK_DEAD_MARGIN 2
static struct { VkDevice dev; VmaAllocator vma; } g_vk;
static uint64_t pending = 10, completed = 0;
static uint64_t vk_pending_seq(void) { return pending; }
static uint64_t vk_completed_seq(void) { return completed; }
// every destroy: what, which handle, its memory
static struct { char what; uintptr_t h, m; } calls[64];
static int ncalls;
static void note(char w, const void *h, const void *m) { calls[ncalls].what = w, calls[ncalls].h = (uintptr_t)h, calls[ncalls++].m = (uintptr_t)m; }
static void vkDestroyImageView(VkDevice d, VkImageView v, const void *a) { (void)d, (void)a; note('v', v, 0); }
static void vkDestroyBuffer(VkDevice d, VkBuffer b, const void *a) { (void)d, (void)a; note('b', b, 0); }
static void vkFreeMemory(VkDevice d, VkDeviceMemory m, const void *a) { (void)d, (void)a; note('f', m, 0); }
static void vmaDestroyBuffer(VmaAllocator v, VkBuffer b, VmaAllocation m) { (void)v; note('B', b, m); }
static void vmaDestroyImage(VmaAllocator v, VkImage i, VmaAllocation m) { (void)v; note('I', i, m); }
@PRODUCTION@
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static bool has(char w, uintptr_t h, uintptr_t m) {
    int n = 0;
    for (int i = 0; i < ncalls; i++) n += calls[i].what == w && calls[i].h == h && (!m || calls[i].m == m);
    return n == 1;
}
int main(void) {
    // installed: the image taken, the buffer copied from - destroyed through VMA after the copy's submissions
    HdReq r = {.buf = 0x100, .buf_mem = 0x101, .img = 0, .copied = true};
    hdv_free(NULL, &r);
    CHECK(ncalls == 0, "copied buffer destroyed at once (%d calls)", ncalls);
    completed = pending + VK_DEAD_MARGIN - 1;
    vk_collect_dead();
    CHECK(ncalls == 0, "copied buffer destroyed before its submissions were done");
    completed = pending + VK_DEAD_MARGIN;
    vk_collect_dead();
    CHECK(ncalls == 1 && has('B', 0x100, 0x101), "copied buffer: VMA destroy once (%d calls, %c)", ncalls, ncalls ? calls[0].what : '-');
    vk_collect_dead();
    CHECK(ncalls == 1 && ndead == 0, "destroyed twice");
    // read, never given (HD off, rewritten, destroyed): buffer and image at once, nothing deferred
    ncalls = 0;
    HdReq u = {.buf = 0x200, .buf_mem = 0x201, .img = 0x300, .img_mem = 0x301};
    hdv_free(NULL, &u);
    CHECK(ncalls == 2 && has('B', 0x200, 0x201) && has('I', 0x300, 0x301) && ndead == 0, "unused request (%d calls)", ncalls);
    // failed: nothing to destroy
    ncalls = 0;
    HdReq f = {0};
    hdv_free(NULL, &f);
    CHECK(ncalls == 0 && ndead == 0, "failed request");
    // the other dead kinds keep their own calls, mixed with an HD buffer
    ncalls = 0;
    pending = 50;
    vk_defer_buffer((VkBuffer)0x400, (VkDeviceMemory)0x401);
    vk_defer_image((VkImage)0x500, (VmaAllocation)0x501);
    vk_defer_view((VkImageView)0x600);
    HdReq c = {.buf = 0x700, .buf_mem = 0x701, .copied = true};
    hdv_free(NULL, &c);
    vk_collect_dead();
    CHECK(ncalls == 0, "destroyed before done");
    completed = 52;
    vk_collect_dead();
    CHECK(ncalls == 5 && has('b', 0x400, 0) && has('f', 0x401, 0) && has('I', 0x500, 0x501) && has('v', 0x600, 0) &&
          has('B', 0x700, 0x701), "mixed kinds (%d calls)", ncalls);
    printf(fails ? "%d FAILED\n" : "vulkan lifetimes: all passed\n", fails);
    return fails != 0;
}
'''.replace('@PRODUCTION@', production)
with tempfile.TemporaryDirectory() as directory:
    c = Path(directory) / 'hd_vk_lifetime.c'
    c.write_text(harness, encoding='utf-8')
    exe = Path(directory) / ('hd-vk.exe' if os.name == 'nt' else 'hd-vk')
    subprocess.run(cc + ['-std=gnu11', '-Wall', '-Werror', '-Wno-unused-function', '-O1', '-I', str(ROOT / 'runtime/nvn'),
                         str(c), '-o', str(exe)], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    print(r.stdout + r.stderr, end='')
    failed += r.returncode != 0
sys.exit(1 if failed else 0)
