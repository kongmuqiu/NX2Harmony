"""Compile the production checks with a small model of the host copy table. No device."""

from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
source = (root / "backends/SW5/native-harmonyos/overlay/third_party/d2r_gfx/gfx/nvn/hle_nvn.c").read_text(
    "utf8"
)


def function(name):
    start = source.index("static void " + name + "(")
    if source.index(";", start) < source.index("{", start):
        start = source.index("static void " + name + "(", start + 1)
    return source[start : source.index("\n}", start) + 2] + "\n"


code = r"""
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <assert.h>
#include <stdlib.h>
typedef struct cmd cmd_t, NVNcommandBuffer;
typedef uintptr_t NVNcommandHandle;
struct cmd {
    size_t hw_used, game_size, ctl_used, ctl_size;
    void *ctl, *cb_data;
    uintptr_t cmd_base;
    int recording;
    void (*cb)(cmd_t*,int,size_t,void*);
};
enum {NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY, NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_CONTROL_MEMORY};
typedef struct { const cmd_t *sw5_owner; uintptr_t sw5_start; _Atomic uint32_t refs,used; } copy_prefix;
typedef struct {uintptr_t ctl_lo;uint8_t *copy; unsigned token;} cmd_copy;
typedef struct {cmd_copy v[32];size_t n;} copy_bucket;
static copy_bucket g_cbk[1];
static const size_t g_cbk_cap=1;
static pthread_mutex_t g_copy_mu=PTHREAD_MUTEX_INITIALIZER;
static int async;
static int async_replay(void){return async;}
static copy_prefix *copy_of(NVNcommandHandle h){return ((copy_prefix *)h)-1;}
static unsigned drops;
static void copy_drop(copy_bucket *bucket,uint32_t i,int token){
    assert(!token); drops++;
    bucket->v[i]=bucket->v[--bucket->n];
}
"""
i = source.index("enum { SW5_NEW,")
code += source[i : source.index("\n", i)] + "\n"
code += "".join(function(n) for n in ["sw5_touch", "sw5_regrant", "sw5_next_region", "sw5_replayed"])
code += r"""
static int calls[2];
static void grant(cmd_t *o,int event,size_t want,void *data){
    assert(data==o);
    assert(pthread_mutex_trylock(&g_copy_mu)==0);
    pthread_mutex_unlock(&g_copy_mu);
    calls[event]++;
    sw5_next_region(o,o); /* callbacks can reenter the recorder */
    if(event==0){assert(want==256);o->hw_used=0;}
    else{assert(want==64);o->ctl_used=0;}
}
int main(void) {
    cmd_t a={.game_size=4096,.ctl_size=512,.cmd_base=8192,.cb=grant}, b={0};
    a.cb_data=a.ctl=&a;
    copy_prefix table[12]={0};
    for (int i=0;i<12;i++) {
        copy_prefix *p=table+i;
        p->sw5_owner=&a;p->sw5_start=8192+64*i;p->refs=1;
        NVNcommandHandle h=(uintptr_t)(p+1);
        g_cbk[0].v[g_cbk[0].n++]=(cmd_copy){1,(uint8_t*)h,1};
        if(i==0) continue; /* never consumed */
        sw5_touch(p);
        if(i==1)continue; /* not finished */
        if(i==2)p->sw5_owner=&b;
        if(i==3)p->refs=2;
        if(i==4)g_cbk[0].v[i].ctl_lo=0;
        if(i==5)g_cbk[0].v[i].token=0;
        if(i==6)p->sw5_start=12288;
        if(i==7){sw5_touch(p);assert(p->used==SW5_SHARED);}
        if(i==8)p->sw5_start=8191;
        sw5_replayed(i==9?2:1,&h);
        if(i==7)assert(p->used==SW5_SHARED);
        if(i==9)assert(p->used==SW5_TOUCHED);
    }
    sw5_next_region(&a,&a);
    assert(!calls[0] && !calls[1] && !drops);
    a.recording=1;a.hw_used=4096;a.ctl_used=449;
    sw5_next_region(&a,&a);
    assert(!calls[0] && !calls[1] && !drops);
    a.recording=0;async=1;
    sw5_next_region(&a,&a);
    assert(calls[0]==1 && calls[1]==1 && !drops);
    async=0;a.hw_used=4200;
    sw5_next_region(&a,&a);
    assert(calls[0]==2 && calls[1]==1 && drops==2 && g_cbk[0].n==10);
    for(int j=0;j<10;j++)assert(copy_of((uintptr_t)g_cbk[0].v[j].copy)<table+10);
}
"""
with tempfile.TemporaryDirectory() as d:
    tmp = Path(d)
    f = tmp / "replay.c"
    f.write_text(code, encoding="utf-8")
    subprocess.run(
        ["gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread", str(f), "-o", str(tmp / "test")],
        check=True,
        cwd=tmp,
    )
    subprocess.run([str(tmp / "test")], check=True, cwd=tmp, timeout=8)
print("SW5 grant rotation and replay lifetime checks passed.")
