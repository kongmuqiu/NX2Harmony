/* Private per-install converted R8/RG8 cache, included only by renderers with the PC reader.
 * A bounded background writer publishes payload before its index node; the index is append-only.
 * On a partial tail, older entries remain readable. Keep all failures non-fatal and fall back
 * to the renderer. No shader inputs, texture names, title data or credentials in the index.
 * The file contains game-derived pixels and stays in app-private storage.
 */
#pragma once
#ifndef NXBC_LOCAL_MAX
#define NXBC_LOCAL_MAX ((size_t)96<<20)
#endif
#define NXBC_LOCAL_COUNT 4096
#define NXBC_LOCAL_QUEUE ((size_t)40<<20)
#define NXBC_LOCAL_ITEM ((size_t)32<<20)
typedef struct { uint64_t magic; nxbc_entry e; uint64_t check; } nxbc_record;
_Static_assert(sizeof(nxbc_record)==48,"local cache layout");
typedef struct nxbc_new {
    struct nxbc_new *next;
    nxbc_entry key;
    uint8_t *data;
} nxbc_new;
static struct {
    pthread_mutex_t mu;
    int fd,worker,readonly;
    size_t count, reserved, queued;
    uint64_t next;
    nxbc_new *head,*tail;
    nxbc_entry entries[NXBC_LOCAL_COUNT];
} nxbc_local={.mu=PTHREAD_MUTEX_INITIALIZER,.fd=-1};
static pthread_once_t nxbc_local_once=PTHREAD_ONCE_INIT;
static _Atomic uint64_t nxbc_reused,nxbc_written,nxbc_not_saved,nxbc_io_errors;
static const uint64_t nxbc_local_magic=UINT64_C(0x3152384c4342584e); /* private format version 1 */
static int nxbc_local_allowed(int fmt) {
    return fmt>=0x49 && fmt<=0x4c && (nxbc.fd>=0 || nxbc_extra.fd>=0 || nxbc_terrain.fd>=0);
}
static int nxbc_local_valid(const nxbc_record *r,uint64_t at,uint64_t end) {
    const nxbc_entry *e=&r->e;
    if (r->magic != nxbc_local_magic || r->check!=bcpk_xxh64(r,sizeof(*r)-sizeof(r->check)) ||
        !nxbc_local_allowed(e->fmt) || e->flags || e->kind!=bcpk_kind(e->fmt,-1,0) ||
        e->w>16384 || e->h>16384 || !e->w || !e->h || e->bytes>NXBC_LOCAL_ITEM ||
        e->off!=at+sizeof *r || e->off>end || e->bytes>end-e->off) return 0;
    return e->bytes==bcpk_out_bytes(e->kind,e->w,e->h);
}
static void nxbc_local_init(void) {
    const char *v=getenv("TOTK_OHOS_BC_LEARN");
    if (v && !strcmp(v,"0")) return;
    int fd=open(NXBC_TITLE ".learn-r8-v1.bin",O_RDWR|O_CLOEXEC|O_CREAT|O_NOFOLLOW,0600);
    if (fd<0) return;
    struct stat st;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size<0 || (uint64_t)st.st_size>NXBC_LOCAL_MAX) { close(fd); return; }
    uint64_t end=(uint64_t)st.st_size,off=0;
    while (nxbc_local.count<NXBC_LOCAL_COUNT && off+sizeof(nxbc_record)<=end) {
        nxbc_record r;
        if (!nxbc_read(fd,&r,sizeof r,off) || !nxbc_local_valid(&r,off,end)) break;
        nxbc_local.entries[nxbc_local.count++]=r.e;
        off=r.e.off+r.e.bytes;
    }
    /* A partial trailing record disables appends. Unknown headers are
     * never replaced. Existing validated payloads are rechecked on every hit. */
    if (end!=off && !off) {close(fd); return;}
    nxbc_local.fd=fd;
    nxbc_local.next=off;
    nxbc_local.readonly=(end!=off);
    LOGV("[local-bc] %s: ready entries=%zu read_only=%d",NXBC_TITLE,nxbc_local.count,nxbc_local.readonly);
}
static int nxbc_local_find(const nxbc_entry *key, uint8_t *out, size_t bytes) {
    if (!nxbc_local_allowed(key->fmt) || bytes>NXBC_LOCAL_ITEM) return 0;
    pthread_once(&nxbc_local_once,nxbc_local_init);
    if (nxbc_local.fd<0) return 0;
    nxbc_entry e={0};
    pthread_mutex_lock(&nxbc_local.mu);
    for (size_t i=nxbc_local.count;i;i--) {
        const nxbc_entry *slot=nxbc_local.entries+i-1;
        if (!nxbc_cmp(slot,key)) { e=*slot;break; }
    }
    pthread_mutex_unlock(&nxbc_local.mu);
    if (e.bytes!=bytes || e.kind!=bcpk_kind(key->fmt,-1,0)) return 0;
    if (!nxbc_payload(nxbc_local.fd,&e,out,bytes)) {atomic_fetch_add(&nxbc_io_errors,1);return 0;}
    atomic_fetch_add(&nxbc_reused,1);return 1;
}
static int nxbc_write_at(int fd,const void *src,size_t n,uint64_t off) {
    const uint8_t *p=src;
    while (n) {
        ssize_t wrote=pwrite(fd,p,n,(off_t)off);
        if (wrote<0 && errno==EINTR) continue;
        if (wrote<=0) return 0;
        p+=wrote;off+=(uint64_t)wrote;n-=(size_t)wrote;
    }
    return 1;
}
static void *nxbc_drain(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&nxbc_local.mu);
        nxbc_new *node=nxbc_local.head;
        if (!node) {
            nxbc_local.worker=0;
            pthread_mutex_unlock(&nxbc_local.mu);return NULL;
        }
        int write_ok=!nxbc_local.readonly;
        uint64_t at=nxbc_local.next;
        pthread_mutex_unlock(&nxbc_local.mu);
        nxbc_record r={.magic=nxbc_local_magic,.e=node->key};
        r.e.off=at+sizeof r;
        if (write_ok) {
            r.e.check=(uint32_t)bcpk_xxh64(node->data,r.e.bytes);
            r.check=bcpk_xxh64(&r,sizeof r-sizeof r.check);
            write_ok=nxbc_write_at(nxbc_local.fd,node->data,r.e.bytes,r.e.off) &&
                     nxbc_write_at(nxbc_local.fd,&r,sizeof r,at);
        }
        pthread_mutex_lock(&nxbc_local.mu);
        nxbc_local.head=node->next;
        if (!nxbc_local.head) nxbc_local.tail=NULL;
        --nxbc_local.reserved;
        nxbc_local.queued-=r.e.bytes;
        if (write_ok) {
            nxbc_local.next=r.e.off+r.e.bytes;
            nxbc_local.entries[nxbc_local.count++]=r.e;
            atomic_fetch_add(&nxbc_written,1);
        } else {
            nxbc_local.readonly=1;atomic_fetch_add(&nxbc_io_errors,1);
        }
        pthread_mutex_unlock(&nxbc_local.mu);
        free(node->data);free(node);
    }
}
static uint8_t *nxbc_local_scratch(int fmt,size_t bytes) {
    if (!nxbc_local_allowed(fmt) || !bytes || bytes>NXBC_LOCAL_ITEM) return NULL;
    pthread_once(&nxbc_local_once,nxbc_local_init);
    if(nxbc_local.fd<0) return NULL;
    pthread_mutex_lock(&nxbc_local.mu);
    int may_write=!nxbc_local.readonly && nxbc_local.count+nxbc_local.reserved<NXBC_LOCAL_COUNT &&
                  nxbc_local.queued+bytes<=NXBC_LOCAL_QUEUE &&
                  nxbc_local.next+nxbc_local.queued+bytes+(nxbc_local.reserved+1)*sizeof(nxbc_record)<=NXBC_LOCAL_MAX;
    pthread_mutex_unlock(&nxbc_local.mu);
    return may_write ? malloc(bytes) : NULL;
}
/* Always takes ownership. Only the read-only GPU copy remains after a successful upload. */
static void nxbc_remember(int fmt,const uint8_t *src,size_t pitch,uint32_t w,uint32_t h,uint8_t *data,size_t bytes) {
    if (!data) return;
    size_t rb=(size_t)((w+3)/4)*bcpk_bpb(fmt);
    if (!nxbc_local_allowed(fmt) || !src || !w || !h || w>16384 || h>16384 || pitch<rb ||
        !bytes || bytes>NXBC_LOCAL_ITEM || bytes!=bcpk_out_bytes(bcpk_kind(fmt,-1,0),w,h)) {free(data);return;}
    nxbc_new *node=calloc(1,sizeof *node);
    if (!node) {free(data);return;}
    node->key=(nxbc_entry){.hash=bcpk_slice_hash(src,pitch,rb,(h+3)/4),.w=(uint16_t)w,.h=(uint16_t)h,
                           .fmt=(uint8_t)fmt,.kind=(uint8_t)bcpk_kind(fmt,-1,0),.bytes=(uint32_t)bytes};
    node->data=data;
    pthread_mutex_lock(&nxbc_local.mu);
    int keep=nxbc_local.fd>=0 && !nxbc_local.readonly && nxbc_local.count+nxbc_local.reserved<NXBC_LOCAL_COUNT &&
             nxbc_local.queued+bytes<=NXBC_LOCAL_QUEUE &&
             nxbc_local.next+nxbc_local.queued+bytes+(nxbc_local.reserved+1)*sizeof(nxbc_record)<=NXBC_LOCAL_MAX;
    for(size_t i=0;keep && i<nxbc_local.count;i++) if(!nxbc_cmp(nxbc_local.entries+i,&node->key))keep=0;
    for(nxbc_new *q=nxbc_local.head;keep && q;q=q->next) if(!nxbc_cmp(&q->key,&node->key))keep=0;
    if (keep && !nxbc_local.worker) {
        pthread_t worker;
        if (!pthread_create(&worker,NULL,nxbc_drain,NULL)) {
            pthread_detach(worker);
            nxbc_local.worker=1;
        } else keep=0;
    }
    if (keep) {
        if (nxbc_local.tail) nxbc_local.tail->next=node; else nxbc_local.head=node;
        nxbc_local.tail=node;
        nxbc_local.queued+=bytes;nxbc_local.reserved++;
    }
    pthread_mutex_unlock(&nxbc_local.mu);
    if (!keep) {free(data);free(node);atomic_fetch_add(&nxbc_not_saved,1);}
}
static void nxbc_local_report(uint64_t frame) {
    unsigned long long r=atomic_exchange(&nxbc_reused,0),w=atomic_exchange(&nxbc_written,0),
                       e=atomic_exchange(&nxbc_io_errors,0),s=atomic_exchange(&nxbc_not_saved,0);
    if (r||w||e||s) LOGV("[local-bc] frame=%llu reused=%llu stored=%llu errors=%llu duplicates_or_full=%llu",
                         (unsigned long long)frame,r,w,e,s);
}
