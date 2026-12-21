#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define PSO_KEY_LIMIT 16384u
#define PSO_BITMAP_BYTES (PSO_KEY_LIMIT/8u)
typedef struct { uint32_t frequency; } pso_record;
static int fail;
static void *allocate(size_t size){return fail ? NULL : malloc(size);}
#define malloc allocate
#include "vk_mkw_restore.h"
#undef malloc
static int marked(const uint8_t *map, unsigned i){return (map[i/8]>>(i%8)) & 1;}
int main(void) {
    static pso_record records[PSO_KEY_LIMIT];
    static uint32_t slots[4096];
    static uint8_t done[PSO_BITMAP_BYTES], original[PSO_BITMAP_BYTES], live[PSO_BITMAP_BYTES];
    memset(done,255,sizeof done);
    for(unsigned i=0;i<4096;i++){
        slots[i]=2*(4095-i);
        records[2*i].frequency=i<1024 ? 4 : 3;
    }
    records[0].frequency=1;
    records[12].frequency=UINT32_MAX;
    records[6000].frequency=8;
    records[3].frequency=UINT32_MAX; /* outside scheduled slots */
    done[8]&=(uint8_t)~1u; /* slot 64 is unfinished, handled by the normal queue */
    memcpy(original,done,sizeof done);
    assert(mkw_handle_plan(records,PSO_KEY_LIMIT,slots,4096,done,live,NULL)==1024);
    assert(!marked(live,0) && !marked(live,64) && !marked(live,3));
    assert(marked(live,12) && marked(live,6000) && marked(live,2048) && !marked(live,2050));
    unsigned n=0;
    for(unsigned i=0;i<PSO_KEY_LIMIT;i++) n+=marked(live,i);
    assert(n==1024 && !memcmp(done,original,sizeof done));
    /* A recent, even once-used slot outranks a cold frequency tie. Do
     * not admit a slot outside the plan or refresh unfinished entries. */
    static uint8_t recent[PSO_BITMAP_BYTES];
    const unsigned keys[] = {0,3,64,7050,8000};
    for (unsigned j=0;j<sizeof(keys)/sizeof(keys[0]);++j)
        recent[keys[j]/8] |= (uint8_t)(1u<<(keys[j]%8));
    assert(mkw_handle_plan(records,PSO_KEY_LIMIT,slots,4096,done,live,recent)==1024);
    assert(marked(live,0) && marked(live,7050) && marked(live,8000));
    assert(!marked(live,3) && !marked(live,64) && !marked(live,2048));
    n=0;
    for(unsigned i=0;i<PSO_KEY_LIMIT;i++) n+=marked(live,i);
    assert(n==1024 && !memcmp(original,done,sizeof done));
    memset(live,255,sizeof live);
    assert(!mkw_handle_plan(records,PSO_KEY_LIMIT,NULL,4096,done,live,NULL));
    assert(!marked(live,12));
    fail=1;
    assert(!mkw_handle_plan(records,PSO_KEY_LIMIT,slots,4096,done,live,NULL));fail=0;
    assert(!mkw_handle_plan(records,0,slots,4096,done,live,NULL));
    slots[127]=PSO_KEY_LIMIT;
    assert(!mkw_handle_plan(records,PSO_KEY_LIMIT,slots,4096,done,live,NULL));
    assert(!memcmp(done,original,sizeof done));
    slots[0]=4;slots[1]=12;slots[2]=64;
    assert(mkw_handle_plan(records,70,slots,3,done,live,NULL)==2);
    assert(marked(live,4) && marked(live,12) && !marked(live,64));
    puts("MKW local rewarming: sparse indices, frequency ties, limits, cold states and allocation fallback passed");
    return 0;
}
