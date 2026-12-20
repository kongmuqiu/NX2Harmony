"""Queue a live copy and a staged copy of the same synthetic text surface."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / "backends/OOT/native-harmonyos/overlay/android/gfx"
gpu = (root / "nvn_vk.c").read_text("utf8")
res = (root / "vk_res.c").read_text("utf8")


def function(source, prefix):
    start = source.index(prefix)
    return source[start : source.index("\n}", start) + 2] + "\n"


assert "else (void)stage_pitch_label(x, stride, rows, &pb, &po);" in res
assert "tex_audit_period() == 0 || small_pitch_label(x)" in res
source = (
    r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>

typedef uint64_t VkBuffer, VkDeviceSize;
enum {
    VK_IMAGE_TYPE_2D = 1,
    NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS = 1, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED = 2,
    NVN_MEMORY_POOL_FLAGS_CPU_CACHED = 4, NVN_MEMORY_POOL_FLAGS_PHYSICAL = 256,
    NVN_MEMORY_POOL_FLAGS_VIRTUAL = 512
};
typedef struct { uint32_t flags; uint8_t *mem; uint64_t size; uint8_t *host; } pool_t;
typedef struct { int format, linear; } td_t;
typedef struct { td_t d; struct { uint64_t size; } L; uint8_t *mem; pool_t *pool; } tex_t;
typedef struct { int type, levels, layers, gpu_written, shared; uint64_t share_hash; } image_t;
typedef struct { tex_t t; int mirrored, cpu_pool; image_t *im; uint64_t chash; } vk_tex;
static uint8_t input[65536], staged[65536];
static int tracked, fail_alloc, g_pt_on, snap = 1, lag, replay, alias;
static int snap_on(void) { return snap; }
static int vk_lag_capture_on(void) { return lag; }
static int vk_fg_enabled(void) { return replay; }
static uint64_t ub_address(uint64_t a, uint64_t size) { (void)size; return a + alias; }
static int nvn_tex_is_linear(const td_t *d) { return d->linear; }
static int nvn_dirty_tracked(const void *bytes, size_t n) { (void)bytes; (void)n; return tracked; }
static _Atomic uint64_t g_done;
static pthread_mutex_t g_gw_mu = PTHREAD_MUTEX_INITIALIZER;
typedef struct { uint64_t lo, hi, fence; } writer;
static writer g_gw[2], g_ub[2];
static int g_ngw, g_nub;
static uint64_t g_gw_maxhi[2], g_ub_maxhi[2], g_ub_lo, g_ub_hi;
static uint64_t tex_content_hash(const void *bytes, size_t n) {
    const uint8_t *p = bytes; uint64_t total = 0;
    for (size_t i = 0; i < n; ++i) total += p[i];
    return total;
}
static void *vk_transient(size_t n, size_t align, VkBuffer *b, VkDeviceSize *off) {
    assert(n && n <= sizeof staged && align == 16);
    if (fail_alloc) return NULL;
    *b = 2; *off = 32; return staged;
}
"""
    + function(gpu, "static int gw_lower(uint64_t lo) {")
    + function(gpu, "static int gw_pending(uint64_t lo, uint64_t hi, uint64_t done) {")
    + function(gpu, "static int pt_ub_live(uint64_t a, uint64_t hi) {")
    + function(gpu, "int vk_label_source_idle(uint64_t address, size_t size) {")
    + function(res, "static int small_pitch_label(const vk_tex *x) {")
    + function(res, "static int stage_pitch_label(vk_tex *x,")
    + r"""
static void fallback(vk_tex *x, size_t stride, size_t rows) {
    VkBuffer b = 11; uint64_t off = 112, old = x->chash;
    assert(!stage_pitch_label(x, stride, rows, &b, &off));
    assert(b == 11 && off == 112 && old == x->chash);
}
int main(void) {
    pool_t pool = {.flags=0xa2, .mem=input, .size=sizeof input};
    image_t im = {.type=VK_IMAGE_TYPE_2D, .levels=1, .layers=1};
    vk_tex x = {.mirrored=1, .cpu_pool=1, .im=&im};
    x.t.pool=&pool; x.t.mem=input; x.t.d=(td_t){1,1};
    const unsigned sizes[][2]={{640,60}, {384,59}, {256,39}, {1024,64}};
    for (unsigned i=0;i<sizeof sizes/sizeof *sizes;i++) {
        size_t w=sizes[i][0], h=sizes[i][1], n=w*h;
        x.t.L.size=n;
        memset(input,23,n);
        VkBuffer b=1; uint64_t off=128;
        assert(stage_pitch_label(&x,w,h,&b,&off));
        assert(b==2 && off==32);
        memset(input,61,n); /* reuse the mapping before the queued transfer reads it */
        assert(x.chash==23*n && im.share_hash==x.chash);
        assert(tex_content_hash(staged,n)==x.chash && tex_content_hash(input,n)!=x.chash);
        assert(stage_pitch_label(&x,w,h,&b,&off));
        assert(x.chash==61*n && im.share_hash==x.chash);
    }
    x.t.L.size=640*60;
    fallback(&x,0,60); fallback(&x,640,0); fallback(&x,SIZE_MAX,60); fallback(&x,640,61);
#define BLOCK(var,val) do { uint64_t was=(var); (var)=(val); fallback(&x,640,60); (var)=was; } while(0)
    BLOCK(im.gpu_written,1); BLOCK(im.shared,1); BLOCK(im.layers,2); BLOCK(im.levels,2); BLOCK(im.type,2);
    BLOCK(x.mirrored,0); BLOCK(x.cpu_pool,0); BLOCK(x.t.d.format,2); BLOCK(x.t.d.linear,0);
    BLOCK(x.t.L.size,65537); BLOCK(pool.size,640*60-1);
    BLOCK(pool.flags,0xa4); BLOCK(pool.flags,0x102); BLOCK(pool.flags,0x202); BLOCK(pool.flags,3);
    pool.host=input; fallback(&x,640,60); pool.host=NULL;
    x.t.mem=input+sizeof input-1; fallback(&x,640,60); x.t.mem=input;
    BLOCK(tracked,1); BLOCK(fail_alloc,1); BLOCK(alias,16);
    BLOCK(snap,0); BLOCK(lag,1); BLOCK(replay,1); BLOCK(g_pt_on,1);
    uint64_t at=(uintptr_t)input, end=at+x.t.L.size;
    assert(!vk_label_source_idle(0,1) && !vk_label_source_idle(at,0));
    assert(!vk_label_source_idle(UINT64_MAX,2) && !vk_label_source_idle(at,65537));
    g_ngw=1; g_gw[0]=(writer){end-1,end+32,0}; g_gw_maxhi[0]=end+32;
    fallback(&x,640,60); g_gw[0].fence=2; fallback(&x,640,60);
    g_done=2; assert(vk_label_source_idle(at,x.t.L.size));
    g_gw[0].lo=end; g_gw[0].fence=0; assert(vk_label_source_idle(at,x.t.L.size));
    g_nub=1; g_ub_lo=at-16; g_ub_maxhi[0]=g_ub_hi=at+1;
    g_ub[0]=(writer){g_ub_lo,g_ub_hi,0}; fallback(&x,640,60);
    g_ub[0].fence=3; fallback(&x,640,60);
    g_done=3; assert(vk_label_source_idle(at,x.t.L.size));
    return 0;
}
"""
)
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "labels"
    subprocess.run(
        ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-pthread", "-x", "c", "-", "-o", str(exe)],
        input=source,
        text=True,
        check=True,
    )
    subprocess.run([str(exe)], check=True)
print("Pitch label source lifetime, bounds, pending writers and allocation fallback passed.")
