"""Compile the camera guard and queue from the Vulkan backend against fake pools."""

from pathlib import Path
import subprocess
import tempfile

directory = (
    Path(__file__).resolve().parents[2]
    / "backends/NativeGames-harmonyos/native-harmonyos/overlay/android/gfx"
)
source = (directory / "vk_res.c").read_text(encoding="utf8")


def function(prefix):
    a = source.index(prefix + "(")
    return source[a : source.index("\n}", a) + 2] + "\n"


def span(a, b):
    i = source.index(a)
    return source[i : source.index(b, i)]


fixture = r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>

#define TOTK_OHOS 1
enum {
    NVN_MEMORY_POOL_FLAGS_CPU_CACHED = 4, NVN_MEMORY_POOL_FLAGS_GPU_CACHED = 32,
    NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET = 0x40, NVN_FORMAT_RGBA16 = 0x2a, NVN_FORMAT_RGBA32F = 0x2e,
    NVN_TEXTURE_TARGET_2D = 1, VK_IMAGE_TYPE_2D = 1, VK_IMAGE_ASPECT_COLOR_BIT = 1,
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT = 1, VK_FORMAT_R16G16B16A16_UNORM = 91,
    VK_FORMAT_R32G32B32A32_SFLOAT = 109
};
typedef struct { int host, flags; } pool_t;
typedef struct { unsigned width, height, depth, target, levels, samples, format, flags, stride; } desc;
typedef struct { uint64_t size, layer_size, layers; } layout;
typedef struct { desc d; layout L; const uint8_t *mem; pool_t *pool; } tex_t;
typedef struct { int type, w, h, layers, levels, samples, aspect, usage, fmt; } vk_img;
typedef uint64_t VkBuffer, VkDeviceMemory;

static int live=1, locked, tracked, enabled=1, block, offline, sync_wb, reserve_fail;
static uint64_t sub;
static int ready=1;
static pthread_mutex_t g_tex_mu = PTHREAD_MUTEX_INITIALIZER;
#define nvn_tex_is_linear(d) (!!((d)->flags & 0x50))
#define nvn_tex_linear_stride(d) ((d)->stride)
#define vk_off(k) (!strcmp(k,"camerawb") && block)
#define wb_on() sync_wb
#define invalidate_on() (!offline)
#define settled_on() enabled
#define nvn_dirty_tracked(ptr,bytes) tracked
static uint64_t vk_submit_serial(void) { return sub; }
#define cpu_disarm_on() 1
#define wb_cpu_newer(e) 0
#define wb_cpu_detail(e,reason) ((void)0)
#define mtl_wait(fence,timeout) ready
#define wb_tile_event(id,cause,land,stage) ((void)0)
static int vk_wb_pool_lock(uint64_t id,const void *mem,uint64_t bytes) {
    assert(!locked && mem && bytes==512);
    if(id!=91 || !live)return 0;
    return locked=1;
}
static void vk_wb_pool_unlock(void) { assert(locked); locked=0; }
"""
fixture += span("enum { WB_FEEDBACK_BYTES", "static wb_ent *g_wb")
fixture += function("static void wb_feedback_release")
fixture += function("static int wb_feedback_target")
fixture += function("static void wb_feedback_arm")
fixture += function("static int wb_overlap")
fixture += function("static int wb_consumer_matches")
fixture += function("static int wb_feedback_fresh")
fixture += r"""
static wb_ent g_wb[2];
static int g_nwb;
static uint64_t g_set_copies, g_set_skip_cpu, g_wb_skip_cpu;
static int wb_copy(wb_ent *e){
    if(reserve_fail) return 0;
    assert(!e->fence);
    e->fence=70;
    return 1;
}
static uint8_t mapped[WB_FEEDBACK_BYTES * WB_FEEDBACK_SLOTS];
static int wb_storage_alloc(wb_storage *s,size_t total) {
    if(reserve_fail)return 0;
    assert(!s->buffer && total<=sizeof(mapped));
    *s=(wb_storage){17,1,mapped,total};
    return 1;
}
static void wb_storage_free(wb_storage *s) {
    if (s->buffer) *s=(wb_storage){0};
}
"""
fixture += function("static void wb_staging_free")
fixture += function("static void wb_feedback_trim")
fixture += function("static int wb_copy_target")
fixture += r"""
#define wb_lookup_set(i,e) ((void)0)
#define wb_lookup_remove(i) ((void)0)
#define nvn_dirty_wb_unwatch(w) ((void)0)
#define wb_unref(im) ((void)0)
#define host_now_ns() 0ULL
#define WB_SWEEP_BYTES (1024u*1024u)
#define WB_SWEEP_NS 2000000u
#define wb_land(e,mode,limit,out) (assert(0 && "unexpected idle write"), 0)
#define wb_diag_sweep(start,b,c,y) ((void)(start),(void)(b),(void)(c),(void)(y))
"""
fixture += function("static void wb_ent_drop_locked")
fixture += function("static void wb_cancel_locked")
fixture += function("void vk_wb_record")
fixture += span(
    "static void wb_sweep_locked(void) {", "static void wb_age_locked(void) {"
)
fixture += r"""
int main(void) {
    pool_t pool={.flags=0x24};
    uint8_t data[1024]={0};
    vk_img im={1,4,4,1,1,1,1,1,VK_FORMAT_R16G16B16A16_UNORM};
    tex_t t={{4,4,1,1,1,0,0x2a,0x40,128},{512,512,1},data,&pool};
    wb_ent e={.t=t,.pool=91,.im=&im};
    assert(wb_feedback_target(&t,&im));
    #define REJECT(field,value) do {tex_t x=t;x.field=(value);assert(!wb_feedback_target(&x,&im));} while(0)
    REJECT(d.flags,0); REJECT(d.width,3); REJECT(d.height,8); REJECT(d.depth,2); REJECT(d.levels,2);
    REJECT(d.format,0x25); REJECT(d.target,2); REJECT(d.samples,2); REJECT(d.stride,32);
    REJECT(L.layer_size,128); REJECT(L.size,1024); REJECT(L.layers,2);
    REJECT(pool,NULL);
    pool.host=1; assert(!wb_feedback_target(&t,&im)); pool.host=0;
    pool.flags=0x2a1; assert(!wb_feedback_target(&t,&im)); pool.flags=0x24;
    im.layers=2; assert(!wb_feedback_target(&t,&im)); im.layers=1;
    im.samples=2; assert(!wb_feedback_target(&t,&im)); im.samples=1;
    im.fmt=VK_FORMAT_R32G32B32A32_SFLOAT; assert(!wb_feedback_target(&t,&im));
    e.t.d.format=0x2e; assert(wb_feedback_target(&e.t,&im));
    #define SKIP(field,value) do {field=(value); wb_feedback_arm(&e); assert(!e.feedback && !locked); field=!(value);} while(0)
    SKIP(sync_wb,1); SKIP(enabled,0); SKIP(offline,1); SKIP(block,1); SKIP(e.tracked,1);
    SKIP(tracked,1); SKIP(live,0);
    wb_feedback_arm(&e);
    assert(e.feedback && !locked && wb_consumer_matches(&e,(uintptr_t)data,512));
    assert(!wb_consumer_matches(&e,(uintptr_t)data,256));
    assert(!wb_consumer_matches(&e,(uintptr_t)data+1,512));
    assert(!wb_consumer_matches(&e,(uintptr_t)data,1024));
    data[512]=1;
    assert(wb_feedback_fresh(&e,WB_INVALIDATE));
    assert(!wb_feedback_fresh(&e,WB_IDLE));
    assert(!wb_feedback_fresh(&e,WB_SYNC));
    for(unsigned i=0;i<512;i++){
        data[i]=1;
        assert(!wb_feedback_fresh(&e,WB_INVALIDATE));
        data[i]=0;
    }
    data[80]=1;
    wb_feedback_arm(&e);
    assert(wb_feedback_fresh(&e,WB_INVALIDATE_TRY));
    tracked=1; assert(!wb_feedback_fresh(&e,WB_INVALIDATE)); tracked=0;
    wb_feedback_release(&e);
    assert(!e.feedback && wb_consumer_matches(&e,(uintptr_t)data+1,1));
    wb_ent busy[WB_FEEDBACK_SLOTS];
    for (int j=0;j<WB_FEEDBACK_SLOTS;j++) {
        busy[j]=e; wb_feedback_arm(&busy[j]); assert(busy[j].feedback);
        for (int k=0;k<j;k++)assert(busy[k].feedback!=busy[j].feedback);
    }
    wb_feedback_arm(&e); assert(!e.feedback);
    VkBuffer buffer; size_t offset;
    assert(!wb_copy_target(&busy[0],513,&buffer,&offset));
    reserve_fail=1; assert(!wb_copy_target(&busy[0],128,&buffer,&offset)); reserve_fail=0;
    for(int j=0;j<WB_FEEDBACK_SLOTS;j++){
        assert(wb_copy_target(&busy[j],j%2?128:256,&buffer,&offset));
        assert(buffer==17 && offset==512u*j && !busy[j].staging.buffer);
        assert(busy[j].staging.bytes==mapped+offset);
        memset(busy[j].staging.bytes,j,256);
    }
    assert(g_feedback_allocations==1);
    wb_feedback_trim(WB_FEEDBACK_MAX_AGE+1);
    assert(g_feedback_storage.buffer==17);
    for(int j=0;j<WB_FEEDBACK_SLOTS;j++){
        assert(busy[j].staging.bytes[255]==j);
        wb_staging_free(&busy[j]);
    }
    wb_feedback_trim(WB_FEEDBACK_MAX_AGE); assert(g_feedback_storage.buffer==17);
    wb_feedback_trim(WB_FEEDBACK_MAX_AGE+1); assert(!g_feedback_storage.buffer);
    assert(wb_copy_target(&e,512,&buffer,&offset) && buffer==e.staging.buffer && !offset);
    wb_staging_free(&e); assert(!e.staging.buffer);
    g_nwb=1;g_wb[0]=e;wb_feedback_arm(&g_wb[0]);
    vk_wb_record(); vk_wb_record();
    assert(g_nwb==1 && g_wb[0].fence==70 && g_set_copies==1 && g_feedback_staged==1);
    wb_sweep_locked(); assert(g_nwb==1 && g_wb[0].feedback->busy);
    ready=0;sub=WB_FEEDBACK_MAX_AGE+1;
    vk_wb_record(); assert(g_nwb==1 && g_wb[0].cancelled && g_feedback_expired==1);
    wb_sweep_locked(); assert(g_nwb==1 && g_wb[0].feedback->busy);
    wb_feedback_arm(&e); assert(e.feedback && e.feedback!=g_wb[0].feedback);
    wb_feedback_release(&e);
    ready=1; wb_sweep_locked(); assert(!g_nwb);
    g_nwb=1; g_wb[0]=e; g_wb[0].sub=sub; wb_feedback_arm(&g_wb[0]); reserve_fail=1;
    vk_wb_record();
    assert(!g_nwb && g_feedback_failed==3);
    g_nwb=1; g_wb[0]=e; vk_wb_record();
    assert(!g_nwb && g_wb_no_watch==1 && !g_set_skip_cpu && !g_wb_skip_cpu);
    for(int i=0;i<WB_FEEDBACK_SLOTS;i++)assert(!g_feedback[i].busy);
    assert(!g_feedback_landed && !g_feedback_changed);
    puts("TOTK camera feedback: ranges, byte guards, pool ownership and staging passed");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    c = Path(tmp) / "feedback.c"
    c.write_text(fixture, encoding="utf8")
    binary = c.with_suffix("")
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pthread",
            str(c),
            "-o",
            str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
