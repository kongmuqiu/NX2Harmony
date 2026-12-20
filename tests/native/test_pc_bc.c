/* Host smoke test, no game data. Compile with -std=c11 -D_GNU_SOURCE -pthread. */
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <time.h>
#include <assert.h>
#include <unistd.h>
#include <limits.h>
#include <errno.h>
static uint64_t host_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec*1000000000ull+t.tv_nsec;
}
#define NXBC_TITLE "synthetic"
#define LOGV(...) do { if(0) printf(__VA_ARGS__); } while (0)
#include "vk_pc_bc.h"
int main(int argc,char **argv) {
    assert(argc==2);
    uint8_t raw[256]={0},out[512]={0};
    for(int i=0;i<32;i++)raw[i]=(uint8_t)i;
    if(!strcmp(argv[1],"zlib")) {
        assert(nxbc_lookup(0x4d,1,0,raw,32,8,4,out,32));
        for(int i=0;i<32;i++)assert(out[i]==0x57);
        return 0;
    }
    if(!strcmp(argv[1],"bad-zlib")) {
        assert(!nxbc_lookup(0x4d,1,0,raw,32,8,4,out,32));
        assert(nxbc_errors==1);
        for(int i=0;i<32;i++)assert(out[i]==0);
        return 0;
    }
    if(!strcmp(argv[1],"missing")) {
        assert(!nxbc_lookup(0x4d,1,0,raw,32,8,4,out,32));
        assert(nxbc.fd<0);return 0;
    }
    if(!strcmp(argv[1],"bad")) {
        assert(nxbc_open(&nxbc,"synthetic.bcpack")==-1);
        assert(nxbc.fd<0);return 0;
    }
    if(!strcmp(argv[1],"mutated")) {
        assert(!nxbc_lookup(0x4d,1,0,raw,32,8,4,out,32));
        assert(nxbc.fd>=0 && nxbc_errors==1);return 0;
    }
    if(!strcmp(argv[1],"terrain")) {
        assert(nxbc_lookup(0x4d,1,0,raw,32,8,4,out,32));
        assert(nxbc_terrain.fd>=0 && nxbc_hits==1);
        for(int i=0;i<32;i++)assert(out[i]==127-i);
        return 0;
    }
    if(!strcmp(argv[1],"supplement")) {
        assert(nxbc_lookup(0x4d,1,0,raw,32,8,4,out,32));
        assert(nxbc_extra.fd>=0 && nxbc_hits==1);
        for(int i=0;i<32;i++)assert(out[i]==127-i);
        return 0;
    }
    if(!strcmp(argv[1],"short")) {
        pthread_once(&nxbc_once,nxbc_init);
        assert(nxbc.fd>=0);
        assert(truncate("synthetic.bcpack",65)==0);
        assert(!nxbc_lookup(0x4d,1,0,raw,32,8,4,out,32));
        assert(nxbc_errors==1);return 0;
    }
    assert(nxbc_lookup(0x4e,1,0,raw,32,8,4,out,32));
    for(int i=0;i<32;i++)assert(out[i]==127-i);
    assert(!nxbc_lookup(0x4d,-1,0,raw,32,8,4,out,128));
    assert(!nxbc_lookup(0x4d,1,0,raw,31,8,4,out,32));
    assert(!nxbc_lookup(0x4d,1,0,raw,32,8,4,out,24));
    memset(raw,0xff,sizeof(raw));for(int i=0;i<32;i++)raw[i+(i>=16?16:0)]=(uint8_t)i;
    assert(nxbc_lookup(0x4d,1,0,raw,32,4,8,out,32));
    raw[20]=0; assert(nxbc_lookup(0x4d,1,0,raw,32,4,8,out,32));
    raw[32]^=1; assert(!nxbc_lookup(0x4d,1,0,raw,32,4,8,out,32));
    assert(nxbc_hits==3 && nxbc_errors==0 && nxbc_misses==2);
    nxbc_report(300);assert(!nxbc_hits && !nxbc_misses && !nxbc_bytes);
    close(nxbc.fd);free(nxbc.entries);return 0;
}
