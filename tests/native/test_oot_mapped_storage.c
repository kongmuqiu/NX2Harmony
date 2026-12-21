/* Test private physical storage, lifetime and virtual-only aliasing with
 * actual Linux memfd mappings. No device, titles, or graphics driver. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#define NVN_MEMORY_POOL_FLAGS_PHYSICAL 0x100u
#define NVN_MEMORY_POOL_FLAGS_CPU_CACHED 0x4u
#define NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS 0x8u
#define NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE 0x80u
typedef struct { void *mem; uint64_t size; unsigned flags; } pool_t;
typedef struct { uintptr_t base,end,lo,hi; int flags,fd; uint64_t identity; } pool_ent;
typedef struct { pool_ent *owner; } alias_ent;
static unsigned changes,allocations,releases;
static _Atomic uint64_t g_owner_gen;
static uint64_t g_pool_identity,g_pool_bytes;
static int g_npool,g_nalias,deny;
static pool_ent *g_pools[2];
static alias_ent g_alias[3];
static pthread_mutex_t g_pool_mu=PTHREAD_MUTEX_INITIALIZER;
enum { POOLS_OHOS=1 };
static int g_pool_mode=POOLS_OHOS;
static uintptr_t page_sz(void){return 4096;}
static void span_changed(void){ ++changes; }
#define LOGV(...) ((void)0)
static const void *g_back_src;
static int g_lazy_backing;
static int back_pool(pool_ent *e){
    assert(g_back_src && g_back_src!=(const void*)e->base && g_lazy_backing);
    ++allocations;
    if(deny) return 0;
    size_t n=e->end-e->base;
    e->fd=memfd_create("donor",MFD_CLOEXEC);
    assert(e->fd>=0 && !ftruncate(e->fd,n));
    assert(pwrite(e->fd,g_back_src,n,0)==(ssize_t)n);
    assert(mmap((void*)e->base,n,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_FIXED,e->fd,0)==(void*)e->base);
    return 1;
}
static void unback_pool(pool_ent *e){
    ++releases;close(e->fd);e->fd=-1;
}
#include "vk_oot_mapped_storage.h"

int main(void) {
    const size_t size=3*65536;
    uint8_t *bytes=mmap(NULL,size,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
    assert(bytes!=MAP_FAILED);
    uintptr_t lo=(uintptr_t)bytes;
    pool_t p={bytes,size,0x18c};
    unsetenv("TOTK_OHOS_VPOOL_BACKING");
    assert(!oot_donor_allowed(NULL) && oot_donor_allowed(&p));
    pool_t q=p;
    for(unsigned i=0;i<16;i++){
        q.flags=p.flags^(1u<<i);
        assert(!oot_donor_allowed(&q));
    }
    q=p;q.mem=bytes+1;assert(!oot_donor_allowed(&q));
    q=p;q.size=0;assert(!oot_donor_allowed(&q));
    q.size=size-1;assert(!oot_donor_allowed(&q));
    q.size=OOT_DONOR_LIMIT+65536;assert(!oot_donor_allowed(&q));
    q=p;q.mem=(void*)(UINTPTR_MAX-65535);assert(!oot_donor_allowed(&q));
    setenv("TOTK_OHOS_VPOOL_BACKING","0",1);mtl_oot_remember_physical(&p);
    assert(!oot_donors);unsetenv("TOTK_OHOS_VPOOL_BACKING");
    mtl_oot_remember_physical(&p);
    q=p;
    mtl_oot_remember_physical(&q);
    assert(oot_donors && !oot_donors->next && !allocations);
    assert(!oot_donor_map(lo,0) && !oot_donor_map(lo,UINT64_MAX));
    assert(!oot_donor_map(lo+65536,65536) && !oot_donor_map(lo,size));
    assert(!allocations);
    oot_donor_release(&q);assert(oot_donors);
    oot_donor_release(&p);assert(!oot_donors);
    mtl_oot_remember_physical(&p);
    pool_ent other={.base=lo+4096,.end=lo+8192};
    g_pools[0]=&other;g_npool=1;
    assert(!oot_donor_map(lo,size) && !allocations);
    g_npool=0;oot_donor_release(&p);
    mtl_oot_remember_physical(&p);
    deny=1;
    assert(!oot_donor_map(lo,size));deny=0;assert(!oot_donor_map(lo,size));
    assert(allocations==1 && !g_pool_bytes && !releases && !g_back_src && !g_lazy_backing);
    oot_donor_release(&p);
    mtl_oot_remember_physical(&p);
    memset(bytes,0xa5,size);
    pool_ent *e=oot_donor_map(lo,size);
    assert(e && e->identity && allocations==2 && !g_npool && g_pool_bytes==size && !g_back_src && !g_lazy_backing);
    assert(oot_donor_overlapping(lo,lo+1) && !oot_donor_overlapping(lo+size,lo+size+1));
    assert(oot_donor_map(lo+65536,65536)==e && !oot_donor_map(lo+65536,size));
    assert(allocations==2 && !oot_donor_map(lo+size,4096));
    uint8_t *view=mmap(NULL,65536,PROT_READ|PROT_WRITE,MAP_SHARED,e->fd,65536);
    assert(view!=MAP_FAILED && view[0]==0xa5 && view[65535]==0xa5);
    bytes[65536+32]=12;assert(view[32]==12);
    view[63]=99;assert(bytes[65536+63]==99);
    g_alias[0].owner=e;g_alias[1].owner=&other;g_alias[2].owner=e;g_nalias=3;
    oot_donor_release(&p);
    assert(!g_pool_bytes && !oot_donor_bytes && releases==1 && changes==1);
    assert(g_nalias==1 && g_alias[0].owner==&other && !oot_donors && !oot_donor_map(lo,size));
    assert(!munmap(view,65536) && !munmap(bytes,size));
    puts("Virtual pool: direct exclusion, real shared storage, partial mapping, allocation failure and retirement passed");
    return 0;
}
