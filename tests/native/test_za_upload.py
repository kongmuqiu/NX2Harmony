"""Exercise the actual atlas upload path against a fake command buffer and pool."""

from pathlib import Path
import subprocess
import tempfile

root = (
    Path(__file__).resolve().parents[2]
    / "backends/LZA/native-harmonyos/overlay/android/gfx"
)
res = (root / "vk_res.c").read_text("utf8")
gpu = (root / "nvn_vk.c").read_text("utf8")


def function(body, signature):
    i = body.index(signature + "(")
    return body[i : body.index("\n}", i) + 2] + "\n"


fixture = r"""
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "vk_za_glyph.h"
enum {
    NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED=2, NVN_MEMORY_POOL_FLAGS_GPU_CACHED=32,
    NVN_TEXTURE_FLAGS_IMAGE=4, NVN_TEXTURE_FLAGS_LINEAR=16, NVN_TEXTURE_TARGET_2D=1,
    VK_FORMAT_R8_UNORM=9, VK_IMAGE_ASPECT_COLOR_BIT=1,VK_IMAGE_TYPE_2D=1,
    VK_IMAGE_LAYOUT_GENERAL=1
};
typedef uint64_t VkBuffer,VkCommandBuffer,VkDeviceSize,VkImage;
typedef struct {
    VkDeviceSize bufferOffset;
    struct { unsigned aspect,level,layer,layers; } imageSubresource;
    struct { int x,y,z; } imageOffset;
    struct { unsigned width,height,depth; } imageExtent;
} VkBufferImageCopy;
typedef struct { int flags,host; } pool_t;
typedef struct {
    pool_t *pool; const uint8_t *mem;
    struct { int flags,target,format,levels,depth,width,height,samples,stride; } d;
    struct { int layers; uint64_t size,layer_size; } L;
    int has_layout;
} tex_t;
typedef struct {
    unsigned fmt,w,h,aspect,type,layers,levels,samples,mipdrop,gpu_written,shared,wbrefs;
    uint64_t img,share_hash;
} vk_img;
"""
start = res.index("typedef struct {\n    uint64_t pool;\n    VkImage image;")
fixture += res[start : res.index("} za_glyph_state;", start) + len("} za_glyph_state;")]
fixture += r"""
typedef struct { tex_t t; vk_img *im; za_glyph_state *glyph; int mirrored; uint64_t fgen,chash; } vk_tex;
static uint8_t mem[ZA_GLYPH_BYTES], captured[ZA_GLYPH_BYTES+32], image[ZA_GLYPH_BYTES];
static int lag,fg,gpu_pending,tracking=1,aliased,uniform,disabled,protected,oom,blocked;
static int lock_held,cb_count,barriers;
static unsigned copied;
static uint64_t pool_id=1;
static pthread_mutex_t g_gw_mu=PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_done;
static unsigned za_live_pages;
static _Atomic uint64_t za_scans, za_scan_ns, za_parts, za_full, za_pending, za_sent;
static uint64_t g_stat_upload_bytes;
static _Atomic uint64_t g_win_upload_bytes;
#define vk_lag_capture_on() lag
#define vk_fg_enabled() fg
#define snap_on() tracking
#define vk_ub_pending(a,n) uniform
#define ub_address(a,n) ((a)+aliased)
#define gw_pending(lo,hi,f) (gpu_pending&&((lo)<(hi))&&!(f))
#define vk_off(k) disabled
#define nvn_tex_linear_stride(d) ((d)->stride)
#define nvn_dirty_tracked(a,n) protected
#define vk_wb_pool_identity(p,v,n) pool_id
#define vk_pre_cb() 37
#define vk_wb_pool_lock(id,addr,n) (!blocked&&(id)==pool_id&&(lock_held=1))
#define vk_wb_pool_unlock() do{assert(lock_held);lock_held=0;}while(0)
#define vk_gpuprof_on 0
#define vk_gpuprof_scope_begin(cb,s) ((void)0)
#define vk_gpuprof_scope_end(cb) ((void)0)
#define vk_pso_life_external_write(...) ((void)0)
#define totk_ft_count(...) ((void)0)
#define vk_barrier_all(cb) do{assert((cb)==37);barriers++;}while(0)
#define flush_gen_now() 17
#define host_now_ns() 2
#define tex_content_hash(ptr,n) ((uint64_t)(ptr)[(n)-1]+1)
#define malloc(n) (oom ? NULL : calloc(1,(n)))
static uint8_t *vk_transient(size_t size,size_t align,VkBuffer *b,VkDeviceSize *offset){
    assert(size<=ZA_GLYPH_BYTES && align==16 && !lock_held);
    *b=103; *offset=32;
    return captured+32;
}
static void vkCmdCopyBufferToImage(VkCommandBuffer cb,VkBuffer b,VkImage im,int layout,unsigned count,const VkBufferImageCopy *regions){
    assert(cb==37&&b==103&&im&&layout==1&&count&&count<=ZA_GLYPH_RUNS&&!lock_held);
    assert(barriers==2*cb_count+1);cb_count++;
    copied=0;
    for(unsigned i=0;i<count;i++){
        const VkBufferImageCopy *v=regions+i;
        assert(v->bufferOffset==32+copied && v->imageSubresource.aspect==1 && v->imageSubresource.layers==1);
        assert(!v->imageOffset.x && !v->imageOffset.z && v->imageExtent.width==2048 && v->imageExtent.depth==1);
        assert(v->imageOffset.y>=0 && v->imageOffset.y+v->imageExtent.height<=2048);
        size_t bytes=v->imageExtent.height*2048u;
        memcpy(image+v->imageOffset.y*2048u,captured+v->bufferOffset,bytes);
        copied+=bytes;
    }
}
"""
fixture += function(gpu, "int vk_za_glyph_idle")
for signature in (
    "static void za_glyph_release",
    "static int za_glyph_allowed",
    "static int za_glyph_upload",
):
    fixture += function(res, signature)
fixture += r"""
int main(void) {
    pool_t pool={.flags=0x22};
    vk_img im={.fmt=9,.w=2048,.h=2048,.aspect=1,.type=1,.layers=1,.levels=1,.samples=1,.img=101};
    vk_tex x={.im=&im,.mirrored=1,.t={.pool=&pool,.mem=mem,.d={0x14,1,1,1,1,2048,2048,0,2048},
                                     .L={1,ZA_GLYPH_BYTES,ZA_GLYPH_BYTES}}};
    assert(!vk_za_glyph_idle(0,sizeof mem));
    assert(!vk_za_glyph_idle(UINT64_MAX-32,sizeof mem));
    assert(!vk_za_glyph_idle(16,32));
    #define REJECT(field,value) do {uint64_t save=(field);(field)=(value);assert(!za_glyph_upload(&x));(field)=save;}while(0)
    REJECT(im.w,1024);REJECT(im.samples,2);REJECT(im.gpu_written,1);REJECT(im.shared,1);
    REJECT(im.wbrefs,1);REJECT(im.aspect,2);REJECT(im.layers,2);REJECT(im.fmt,10);
    REJECT(x.t.d.target,2);REJECT(x.t.d.flags,16);REJECT(x.t.d.stride,4096);
    REJECT(x.t.L.size,1);REJECT(x.t.has_layout,1);REJECT(pool.host,1);REJECT(pool.flags,0x24);
    REJECT(fg,1);REJECT(lag,1);REJECT(gpu_pending,1);REJECT(tracking,0);
    REJECT(aliased,1);REJECT(uniform,1);REJECT(protected,1);REJECT(disabled,1);
    REJECT(pool_id,0);REJECT(oom,1);
    assert(!cb_count&&!za_live_pages);
    vk_tex second=x,extra=x;
    memset(mem,17,sizeof mem);
    assert(za_glyph_upload(&x)&&!memcmp(image,mem,sizeof mem));
    assert(za_live_pages==1&&copied==ZA_GLYPH_BYTES);
    mem[0]^=15;mem[ZA_GLYPH_BYTES-1]^=9;
    assert(za_glyph_upload(&x)&&copied==2*ZA_GLYPH_BAND&&!memcmp(image,mem,sizeof mem));
    assert(za_glyph_upload(&x)&&cb_count==2);
    mem[ZA_GLYPH_BAND*23+20]^=18;
    assert(za_glyph_upload(&x)&&copied==ZA_GLYPH_BAND&&!memcmp(image,mem,sizeof mem));
    pool_id++;
    assert(za_glyph_upload(&x)&&copied==ZA_GLYPH_BYTES);
    im.img++;
    assert(za_glyph_upload(&x)&&copied==ZA_GLYPH_BYTES);
    assert(za_glyph_upload(&second)&&za_live_pages==2);
    assert(!za_glyph_upload(&extra)&&!extra.glyph);
    REJECT(blocked,1);
    assert(!lock_held&&barriers==cb_count*2);
    assert(za_full==4&&za_parts==2&&za_sent==g_win_upload_bytes&&za_sent==g_stat_upload_bytes);
    za_glyph_release(&x);za_glyph_release(&x);za_glyph_release(&second);assert(!za_live_pages);
    puts("Z-A glyph transfers: pending GPU writes, identity, lifetime, offsets and fallback passed");
}
"""
with tempfile.TemporaryDirectory() as temp:
    c = Path(temp) / "atlas.c"
    c.write_text(fixture, encoding="utf8")
    exe = c.with_suffix("")
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(root),
            str(c),
            "-pthread",
            "-o",
            str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True, timeout=20)
