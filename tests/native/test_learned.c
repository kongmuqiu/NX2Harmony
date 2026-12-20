/* Synthetic compact test file. Exercise the same reader and the bounded asynchronous path. */
#define _GNU_SOURCE
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <assert.h>
#include <unistd.h>
#define LOGV(...) do{ if(0)printf(__VA_ARGS__); }while(0)
static uint64_t host_now_ns(void){return 1;}
#define NXBC_TITLE "check"
#define NXBC_USE_LOCAL 1
#define NXBC_LOCAL_MAX 4096
#include "vk_pc_bc.h"
static void drain_all(void) {
    for (int i=0;i<4000;i++) {
        pthread_mutex_lock(&nxbc_local.mu);
        int busy=nxbc_local.worker;
        pthread_mutex_unlock(&nxbc_local.mu);
        if (!busy) return;
        usleep(1000);
    }
    assert(!"writer timeout");
}
static void *queue(void *arg) {
    uint8_t src[32]={0};
    src[3]=(uintptr_t)arg;
    uint8_t *d=nxbc_local_scratch(0x49,64);
    if(d){memset(d,33+(uintptr_t)arg,64);nxbc_remember(0x49,src,16,8,8,d,64);}
    return NULL;
}
int main(int argc,char **argv){
    assert(argc==2);
    uint8_t src[32]={0},dst[128]={0};
    pthread_once(&nxbc_once,nxbc_init);
    /* Empty, authorized fixture stands in for the separate main index. */
    nxbc.fd=0;
#ifdef NXBC_SMALL_STORE
    if (!strncmp(argv[1],"small-",6)) {
        pthread_once(&nxbc_local_once,nxbc_local_init);
        assert(nxbc_local.count>=4);
        /* Entries in the primary file must survive the transition to another write fd. */
        for (unsigned i=0;i<4;i++) {
            src[3]=i;
            assert(nxbc_lookup(0x49,-1,0,src,16,8,8,dst,64));
            for (int j=0;j<64;j++) assert(dst[j]==33+i);
        }
        if (!strcmp(argv[1],"small-unknown")) {
            assert(!nxbc_local.primary_count);
            return 0;
        }
        assert(nxbc_local.primary_count==4 && nxbc_local.fd!=nxbc_local.primary_fd);
        assert(!nxbc_local_scratch(0x49,NXBC_SMALL_ITEM+1));
        src[3]=9;
        if (!strcmp(argv[1],"small-add")) {
            queue((void *)(uintptr_t)9);
            drain_all();
            assert(nxbc_written==1 && nxbc_local.count==5);
        }
        assert(nxbc_lookup(0x49,-1,0,src,16,8,8,dst,64));
        for (int j=0;j<64;j++) assert(dst[j]==42);
        if (!strcmp(argv[1],"small-tail")) assert(!nxbc_local_scratch(0x49,64));
        return 0;
    }
#endif
    if(!strcmp(argv[1],"write")){
        assert(!nxbc_lookup(0x49,-1,0,src,16,8,8,dst,64));
        assert(!nxbc_local_scratch(0x42,64));
        assert(!nxbc_local_scratch(0x4b,(size_t)33<<20));
        pthread_t jobs[16];
        for(int i=0;i<16;i++) assert(!pthread_create(&jobs[i],NULL,queue,(void *)(uintptr_t)(i%4)));
        for(int i=0;i<16;i++) pthread_join(jobs[i],NULL);
        drain_all();
        assert(nxbc_written==4 && !nxbc_io_errors && nxbc_local.count==4);
    }
    if(!strcmp(argv[1],"read") || !strcmp(argv[1],"write") || !strcmp(argv[1],"tail")){
        for(int i=0;i<4;i++){
            src[3]=i;
            assert(nxbc_lookup(0x49,-1,0,src,16,8,8,dst,64)==1);
            for(int j=0;j<64;j++) assert(dst[j]==33+i);
        }
        assert(nxbc_reused==4 && nxbc_hits==4);
        assert(!nxbc_lookup(0x4a,-1,0,src,16,8,8,dst,64));
        assert(!nxbc_lookup(0x49,-1,0,src,16,8,8,dst,32));
        if (!strcmp(argv[1],"tail")) assert(!nxbc_local_scratch(0x49,64));
    } else if(!strcmp(argv[1],"corrupt")){
        int found=0;
        for(int i=0;i<4;i++){src[3]=i;found+=nxbc_lookup(0x49,-1,0,src,16,8,8,dst,64);}
        assert(found==3 && nxbc_io_errors==1);
    } else if(!strcmp(argv[1],"limit")){
        pthread_once(&nxbc_local_once,nxbc_local_init);
        assert(nxbc_local.count==4);assert(!nxbc_local_scratch(0x49,4096));
    } else if(!strcmp(argv[1],"disabled")){
        assert(!nxbc_lookup(0x49,-1,0,src,16,8,8,dst,64));
        assert(!nxbc_local_scratch(0x49,64));
    } else return 2;
    nxbc_report(300);
    return 0;
}
