"""Exercise the exact BC ownership and decode helpers with synthetic, offline inputs."""

import os
import subprocess
import tempfile
from pathlib import Path

root = (
    Path(__file__).resolve().parents[2]
    / "backends/NativeGames-harmonyos/native-harmonyos/overlay/android/gfx"
)
res = (root / "vk_res.c").read_text(encoding="utf8")


def section(start, end):
    a = res.index(start)
    return res[a : res.index(end, a)]


code = r"""
#include <assert.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#define MINV(a,b) ((a)<(b)?(a):(b))
#define LOGV(...) ((void)0)
#define NVN_FORMAT_RGBA_ASTC_8x6 0x7f
#define NVN_FORMAT_RGBA_ASTC_8x6_SRGB 0x8d
#define NVN_FORMAT_RGTC1_UNORM 0x49
#define NVN_FORMAT_RGTC2_SNORM 0x4c
#define UPLOAD_POOL_MIN_BYTES (512u<<10)
#define UPLOAD_POOL_RUN_BYTES (64u<<10)
#define MIB (1u<<20)
typedef struct {
    int target, format, flags, samples;
    uint32_t width, height, depth, levels, stride;
    int pkg_block_h;
} nvn_texdesc;
typedef struct { int host; uint64_t id; } pool_t;
typedef struct { pool_t *pool; const uint8_t *mem; struct { uint64_t size; } L; nvn_texdesc d; } tex_t;
typedef struct { uint64_t mem, size; uint32_t w,h,d,levels,target,samples,bpb,depth,fcls; } stor_key;
typedef struct vk_img {
    uint64_t bc_pool,share_hash,park_bytes,park_frame,idle_sub;
    uint32_t bc_stride;
    int bc_block_h,bc_flags,parked,shared,gpu_written,bc_aux,wbrefs,refs,orphan,retired;
    struct vk_img *park_newer,*park_older;
    struct { uint64_t size; } mem;
    stor_key k;
} vk_img;
typedef struct { vk_img *im; uint64_t chash,fgen,stamp,cframe; } vk_tex;
static vk_img *table[8];
#define g_by_storage table[0]
static vk_img *nvn_hm_get(vk_img **m,const stor_key *key) {
    for(int i=0;i<8;i++) if(m[i]&&!memcmp(&m[i]->k,key,sizeof *key))return m[i];
    return NULL;
}
static void nvn_hm_put(vk_img **m,const stor_key *key,vk_img *im) {
    assert(!nvn_hm_get(m,key) && !im->retired);
    for(int i=0;i<8;i++) if(!m[i]){m[i]=im;return;}
    assert(0);
}
static void nvn_hm_del(vk_img **m,const stor_key *key) {
    for(int i=0;i<8;i++) if(m[i]&&!memcmp(&m[i]->k,key,sizeof *key)){m[i]=NULL;return;}
    assert(0);
}
static void retire_img(vk_img *im) { assert(!im->retired&&!im->parked&&!im->wbrefs);im->retired=1; }
static uint64_t g_stat_shared_hits;
extern uint64_t g_frame_pub __attribute__((weak));
#define vk_fmt_bc_unpacked(f) ((f)>=0x41 && (f)<=0x50)
static uint64_t current_sub=20;
static void advance(unsigned n) {
    current_sub+=n;
    if (&g_frame_pub) g_frame_pub+=n;
}
#define vk_submit_serial() current_sub
#define flush_gen_now() 42
#define nvn_dirty_now() 7
#define vk_wb_pool_identity(p,a,s) ((p)->id)
static int nvn_fmt_bpb(int f,int *w,int *h){*w=*h=4;return f==0x49?8:16;}
static uint64_t tex_content_hash(const uint8_t *p,size_t n) {
    uint64_t v=1;while(n--)v=33*v+*p++;return v;
}
static int helpers,fail_row,parallel_calls;
static unsigned seen[8291];
static const uint8_t *base;
static uint8_t *output;
static int upload_pool_helpers(void){return helpers;}
static void upload_pool_run(unsigned n,void (*fn)(unsigned,void*),void *arg) {
    parallel_calls++;
    while(n)fn(--n,arg);
}
static int nvn_bc_decode(uint32_t fmt,const uint8_t *src,size_t pitch,uint32_t w,uint32_t h,
                         uint8_t *dst,size_t stride) {
    (void)fmt;(void)w;
    size_t first=(size_t)(dst-output)/stride;
    assert(first%4==0 && dst==output+first*stride && src==base+(first/4)*pitch);
    for(unsigned i=0;i<h;i++){assert(first+i<8291);seen[first+i]++;}
    return fail_row==(int)first?-1:0;
}
"""
code += section("static int bc_transient_atlas(", '#define NXBC_TITLE "totk"')
code += section(
    "static uint64_t g_bcshare_hits,", "static void churn_report(uint64_t frame) {"
)
code += r"""
static void test_bands(void){
    uint8_t *pixels=malloc(5120u*5120),*blocks=calloc(5120u*1280,2);
    assert(pixels&&blocks);
    output=pixels;base=blocks;
    helpers=3;fail_row=-1;
    assert(!bc_decode_upload(0x49,base,10240,5120,5119,output,5120));
    for(unsigned i=0;i<5119;i++)assert(seen[i]==1);
    assert(!seen[5119]&&parallel_calls==1);
    fail_row=16;
    assert(bc_decode_upload(0x49,base,10240,5120,5119,output,5120)==-1);
    fail_row=-1;helpers=0;
    assert(!bc_decode_upload(0x49,base,10240,5120,5119,output,5120));
    helpers=3;
    assert(!bc_decode_upload(0x49,base,16,8,8,output,8));
    assert(parallel_calls==2);free(blocks);free(pixels);
}
int main(int argc,char **argv){
    (void)argv;
    if(argc>1 && !strcmp(argv[1],"fixed")){
        assert(bckeep_mb()==11);
        for(int j=0;j<50;j++){bcpark_note(1);bcpark_note(0);}
        assert(bckeep_mb()==11);return 0;
    }
    if(argc>1){assert(!bckeep_mb());return 0;}
    test_bands();
    uint8_t bytes[48]={7};pool_t p={.id=15};
    tex_t t={.pool=&p,.mem=bytes,.L={16},.d={.width=4,.height=4,.levels=1,.target=1,.format=0x4b}};
    vk_img a={.mem={17*MIB},.share_hash=tex_content_hash(bytes,16)},b=a,c=a;
    vk_tex owner={.im=&a},other={0};
    stor_key key;
    assert(bckeep_mb()==32);
    nvn_texdesc d={.format=0x49,.width=5120,.height=5120};
    assert(bc_transient_atlas(&d));d.height=2560;assert(!bc_transient_atlas(&d));
    p.host=1;assert(!bc_share_key(&t,&key));p.host=0;
    t.d.samples=2;assert(!bc_share_key(&t,&key));t.d.samples=1;
    bc_share_prepare(&owner,&t);
    assert(a.bc_pool==15 && !a.shared && !bc_share_lookup(&other,&t));
    #define NOT_IDLE(field) do { a.field=1;assert(!bcpark_put(&a));a.field=0; } while(0)
    NOT_IDLE(gpu_written); NOT_IDLE(bc_aux); NOT_IDLE(wbrefs); NOT_IDLE(refs); NOT_IDLE(orphan);
    assert(bcpark_put(&a) && !bcpark_put(&a));
    #define MISS(field) do { field++;assert(!bc_share_lookup(&other,&t));field--; } while(0)
    MISS(p.id);MISS(t.d.flags);MISS(t.d.pkg_block_h);MISS(t.d.stride);MISS(t.d.format);
    MISS(t.d.width);MISS(t.L.size);MISS(a.wbrefs);MISS(bytes[15]);
    assert(bc_share_lookup(&other,&t)&&other.im==&a && !a.parked && !a.shared);
    assert(!bc_share_lookup(&other,&t) && !g_park_bytes && !g_park_n);
    assert(bcpark_put(&a));
    owner.im=&b;
    bc_share_prepare(&owner,&t);assert(bcpark_put(&b));
    assert(a.retired && g_park_ev_stale==1 && g_park_n==1);
    t.mem+=16;owner.im=&c;c.share_hash=tex_content_hash(t.mem,16);
    bc_share_prepare(&owner,&t);assert(bcpark_put(&c));
    assert(b.retired && g_park_ev_size==1 && g_park_n==1);
    bcpark_pressure((uint64_t)2801*MIB,0);
    assert(g_park_pressed && c.retired && !g_park_n && !g_park_bytes);
    assert(!g_park_newest && !g_park_oldest);
    bcpark_pressure((uint64_t)2200*MIB,0);assert(!g_park_pressed);
    vk_img astc={.mem={2*MIB},.share_hash=tex_content_hash(t.mem,16)};
    t.d.format=NVN_FORMAT_RGBA_ASTC_8x6;
    owner.im=&astc;bc_share_prepare(&owner,&t);assert(bcpark_put(&astc));
    t.d.format=NVN_FORMAT_RGBA_ASTC_8x6_SRGB;
    assert(!bc_share_lookup(&other,&t));
    t.d.format=NVN_FORMAT_RGBA_ASTC_8x6;
    assert(bc_share_lookup(&other,&t)&&other.im==&astc);
    t.d.format=0x80;assert(!bc_share_key(&t,&key));
    assert(bcpark_put(&astc));
    if (&g_frame_pub){
        current_sub+=12000;bcpark_pressure(0,0);assert(!astc.retired);
    }
    advance(BC_IDLE_FRAMES-1);bcpark_pressure(0,0);assert(!astc.retired);
    advance(1);bcpark_pressure(0,0);assert(astc.retired && g_park_ev_idle==1 && !g_park_n);
    for(int j=0;j<64;j++)bcpark_note(0);
    assert(bckeep_mb()==32);
    advance(BC_IDLE_FRAMES);
    for(int j=0;j<64;j++)bcpark_note(1);
    assert(bckeep_mb()==32);
    for(int j=0;j<BC_HOT_EVENTS;j++)bcpark_note(0);
    assert(bckeep_mb()==64);
    advance(BC_IDLE_FRAMES);
    bcpark_pressure(0,0);assert(bckeep_mb()==32);
    for(int j=0;j<BC_HOT_EVENTS;j++){bcpark_note(1);bcpark_note(0);}
    assert(bckeep_mb()==64);bcpark_pressure((uint64_t)2801*MIB,0);
    assert(bckeep_mb()==32);
    puts("TOTK BC band boundaries, reuse, layout, registration, retirement and pressure passed");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    c = Path(tmp) / "reuse.c"
    c.write_text(code, encoding="utf8")
    binary = c.with_suffix("")
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            str(c),
            "-o",
            str(binary),
        ],
        check=True,
    )
    env = {
        k: v for k, v in os.environ.items() if not k.startswith("TOTK_OHOS_BC_SHARE")
    }
    subprocess.run([str(binary)], check=True, env=env)
    # A frame counter is optional on hosts. A burst of GPU submissions cannot age an image when it is present.
    frames = c.with_name("frames.c")
    frames.write_text(
        "#include <stdint.h>\nuint64_t g_frame_pub = 7;\n", encoding="utf-8"
    )
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            str(c),
            str(frames),
            "-o",
            str(binary),
        ],
        check=True,
    )
    subprocess.run([str(binary)], check=True, env=env)
    for off in ["TOTK_OHOS_BC_SHARE", "TOTK_OHOS_BC_SHARE_KEEP_MB"]:
        subprocess.run([str(binary), "disabled"], check=True, env={**env, off: "0"})
    subprocess.run(
        [str(binary), "fixed"],
        check=True,
        env={**env, "TOTK_OHOS_BC_SHARE_KEEP_MB": "11"},
    )
