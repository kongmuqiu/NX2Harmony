/* Prepared texture reader, paired with texture_cache/encoder.py. Included by vk_res.c for a single title.
 * Never request network files. Loading is optional and all lookup failures run the stock decoder.
 * Index and payload checks protect against stale, damaged or partially transferred local cache files.
 * No persistent mapping and no writes to the user's source textures. */
#pragma once
#include <stdlib.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <string.h>
#include <stdio.h>
#ifdef NXBC_USE_ZLIB
#include <zlib.h>
#endif

/* ---------- the key hash ---------- */
#define BCPK_P1 0x9E3779B185EBCA87ull
#define BCPK_P2 0xC2B2AE3D27D4EB4Full
#define BCPK_P3 0x165667B19E3779F9ull
#define BCPK_P4 0x85EBCA77C2B2AE63ull
#define BCPK_P5 0x27D4EB2F165667C5ull
#define BCPK_LEAF ((size_t)64 << 10)
typedef struct { uint64_t v[4], total; uint8_t mem[32]; uint32_t n; } bcpk_xxh;   /* streaming XXH64, seed 0 */
static inline uint64_t bcpk_rotl(uint64_t x, int r) { return x << r | x >> (64 - r); }
static inline uint64_t bcpk_rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }   /* little-endian host */
static inline uint32_t bcpk_rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t bcpk_round(uint64_t acc, uint64_t in) { acc += in * BCPK_P2; acc = bcpk_rotl(acc, 31); return acc * BCPK_P1; }
static inline uint64_t bcpk_merge(uint64_t acc, uint64_t v) { acc ^= bcpk_round(0, v); return acc * BCPK_P1 + BCPK_P4; }
static inline void bcpk_xxh_init(bcpk_xxh *s) {
    s->v[0] = BCPK_P1 + BCPK_P2; s->v[1] = BCPK_P2; s->v[2] = 0; s->v[3] = 0 - BCPK_P1; s->total = 0; s->n = 0;
}
static inline void bcpk_stripe(uint64_t v[4], const uint8_t *p) {
    v[0] = bcpk_round(v[0], bcpk_rd64(p)); v[1] = bcpk_round(v[1], bcpk_rd64(p + 8));
    v[2] = bcpk_round(v[2], bcpk_rd64(p + 16)); v[3] = bcpk_round(v[3], bcpk_rd64(p + 24));
}
static void bcpk_xxh_update(bcpk_xxh *s, const uint8_t *p, size_t len) {
    s->total += len;
    if (s->n + len < 32) { memcpy(s->mem + s->n, p, len); s->n += (uint32_t)len; return; }
    if (s->n) { size_t k = 32 - s->n; memcpy(s->mem + s->n, p, k); p += k; len -= k; bcpk_stripe(s->v, s->mem); s->n = 0; }
    for (; len >= 32; p += 32, len -= 32) bcpk_stripe(s->v, p);
    if (len) { memcpy(s->mem, p, len); s->n = (uint32_t)len; }
}
static uint64_t bcpk_xxh_digest(const bcpk_xxh *s) {
    uint64_t h;
    if (s->total >= 32) {
        h = bcpk_rotl(s->v[0], 1) + bcpk_rotl(s->v[1], 7) + bcpk_rotl(s->v[2], 12) + bcpk_rotl(s->v[3], 18);
        for (int i = 0; i < 4; i++) h = bcpk_merge(h, s->v[i]);
    } else h = BCPK_P5;
    h += s->total;
    const uint8_t *p = s->mem; uint32_t n = s->n;
    for (; n >= 8; p += 8, n -= 8) { h ^= bcpk_round(0, bcpk_rd64(p)); h = bcpk_rotl(h, 27) * BCPK_P1 + BCPK_P4; }
    if (n >= 4) { h ^= (uint64_t)bcpk_rd32(p) * BCPK_P1; h = bcpk_rotl(h, 23) * BCPK_P2 + BCPK_P3; p += 4; n -= 4; }
    for (; n; p++, n--) { h ^= *p * BCPK_P5; h = bcpk_rotl(h, 11) * BCPK_P1; }
    h ^= h >> 33; h *= BCPK_P2; h ^= h >> 29; h *= BCPK_P3; h ^= h >> 32;
    return h;
}
static uint64_t bcpk_xxh64(const void *p, size_t n) { bcpk_xxh s; bcpk_xxh_init(&s); bcpk_xxh_update(&s, p, n); return bcpk_xxh_digest(&s); }
/* rows x row_bytes at src, pitch apart: the key hash (xxh64-tree-64k). For cached memory (upload_inner's deswizzled copy);
   a copy's staging rows go through bcpk_read instead, which reads the uncached pool once. */
static uint64_t bcpk_slice_hash(const uint8_t *src, size_t pitch, size_t row_bytes, size_t rows) {
    bcpk_xxh root, leaf; bcpk_xxh_init(&root); bcpk_xxh_init(&leaf); size_t in_leaf = 0;
    for (size_t r = 0; r < rows; r++) {
        const uint8_t *p = src + r * pitch; size_t left = row_bytes;
        while (left) {
            size_t k = left < BCPK_LEAF - in_leaf ? left : BCPK_LEAF - in_leaf;
            bcpk_xxh_update(&leaf, p, k); p += k; left -= k; in_leaf += k;
            if (in_leaf == BCPK_LEAF) { uint64_t d = bcpk_xxh_digest(&leaf); bcpk_xxh_update(&root, (const uint8_t *)&d, 8); bcpk_xxh_init(&leaf); in_leaf = 0; }
        }
    }
    if (in_leaf) { uint64_t d = bcpk_xxh_digest(&leaf); bcpk_xxh_update(&root, (const uint8_t *)&d, 8); }
    return bcpk_xxh_digest(&root);
}

/* ---------- formats and output kinds ---------- */
enum { BCPK_ETC_RGB8 = 0, BCPK_ETC_RGBA8 = 1, BCPK_R8 = 2, BCPK_RG8 = 3, BCPK_RGBA8 = 4, BCPK_RGBA16F = 5, BCPK_E5 = 6 };
static inline int bcpk_canon(int f) { return (f >= 0x45 && f <= 0x48) ? f - 4 : f == 0x4e ? 0x4d : f; }   /* sRGB -> UNORM twin */
static inline int bcpk_bpb(int f) { f = bcpk_canon(f); return f == 0x41 || f == 0x42 || f == 0x49 || f == 0x4a ? 8 : 16; }
/* the kind the live path makes: etc = vk_fmt_bc_etc(fmt) (0 RGB8, 1 RGBA8, -1 none), e5 = the image is E5B9G9R9 */
static inline int bcpk_kind(int f, int etc, int e5) {
    if (etc >= 0) return etc ? BCPK_ETC_RGBA8 : BCPK_ETC_RGB8;
    if (e5) return BCPK_E5;
    f = bcpk_canon(f);
    return f == 0x49 || f == 0x4a ? BCPK_R8 : f == 0x4b || f == 0x4c ? BCPK_RG8 : f == 0x4f || f == 0x50 ? BCPK_RGBA16F : BCPK_RGBA8;
}
static inline size_t bcpk_out_bytes(int kind, uint32_t w, uint32_t h) {
    size_t blocks = (size_t)((w + 3) / 4) * ((h + 3) / 4), px = (size_t)w * h;
    switch (kind) {
        case BCPK_ETC_RGB8: return blocks * 8; case BCPK_ETC_RGBA8: return blocks * 16;
        case BCPK_R8: return px; case BCPK_RG8: return px * 2; case BCPK_RGBA8: case BCPK_E5: return px * 4; case BCPK_RGBA16F: return px * 8;
    }
    return 0;
}
/* a slice the pack can key: its size fits the entry's 16-bit fields and the caller's output is the kind's size */
static inline int bcpk_keyable(int kind, uint32_t w, uint32_t h, size_t out_bytes) {
    return w && h && w <= 0xffff && h <= 0xffff && out_bytes == bcpk_out_bytes(kind, w, h);
}

typedef struct {
    char magic[8];
    uint32_t version, config;
    uint64_t count, index_off, data_off, file_size, index_hash;
    uint32_t tool, reserved;
} nxbc_header;
typedef struct {
    uint64_t hash;
    uint16_t w, h;
    uint8_t fmt, kind;
    uint16_t flags;
    uint64_t off;
    uint32_t bytes, check;
} nxbc_entry;
_Static_assert(sizeof(nxbc_header)==64 && sizeof(nxbc_entry)==32 && sizeof(off_t)>=8, "BC pack layout");
typedef struct {
    nxbc_entry *entries;
    size_t count;
    int fd;
} nxbc_file;
static nxbc_file nxbc = {.fd=-1}, nxbc_extra = {.fd=-1}, nxbc_terrain = {.fd=-1};
static pthread_once_t nxbc_once = PTHREAD_ONCE_INIT;
static _Atomic uint64_t nxbc_hits, nxbc_misses, nxbc_errors, nxbc_bytes, nxbc_ns, nxbc_fallback_ns;
static _Atomic uint64_t nxbc_missed_bytes;
static _Atomic uint64_t nxbc_kinds[7], nxbc_missing[16];

static int nxbc_read(int fd, void *dst, size_t size, uint64_t off) {
    uint8_t *p = dst;
    while (size) {
        ssize_t n = pread(fd, p, size, (off_t)off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        off += (uint64_t)n; p += n; size -= (size_t)n;
    }
    return 1;
}
static int nxbc_cmp(const nxbc_entry *a, const nxbc_entry *b) {
#define NXBC_CMP(f) if (a->f != b->f) return a->f < b->f ? -1 : 1
    NXBC_CMP(hash); NXBC_CMP(w); NXBC_CMP(h); NXBC_CMP(fmt);
#undef NXBC_CMP
    return 0;
}
static int nxbc_valid(const nxbc_header *h, const nxbc_entry *e) {
    if (!e->w || !e->h || e->w > 16384 || e->h > 16384 || e->fmt < 0x41 || e->fmt > 0x50 ||
        bcpk_canon(e->fmt) != e->fmt || e->flags > 1 || !e->bytes || e->bytes > (256u<<20) ||
        (e->off & 15) || e->off < h->data_off || e->off >= h->index_off || e->bytes > h->index_off-e->off)
        return 0;
    int etc = (h->config & 1) && (e->fmt <= 0x44 || e->fmt == 0x4d) ? (e->fmt != 0x41) : -1;
    int e5 = (h->config & 2) && e->fmt == 0x50;
    if (e->kind != bcpk_kind(e->fmt, etc, e5)) return 0;
    size_t want=bcpk_out_bytes(e->kind,e->w,e->h);
#ifdef NXBC_USE_ZLIB
    if (e->flags == 1) return want <= (4u<<20) && e->bytes < want;
#endif
    return !e->flags && e->bytes == want;
}
static int nxbc_open(nxbc_file *file, const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    struct stat s;
    nxbc_header h;
    nxbc_entry *entries = NULL;
    if (fstat(fd,&s) || !S_ISREG(s.st_mode) || s.st_size < (off_t)sizeof h ||
        !nxbc_read(fd,&h,sizeof h,0) || memcmp(h.magic,"NXBCPK02",8) || h.version != 2 ||
        h.reserved || (h.config & 0xffff00fcu) != 0x10000u ||
        h.count == 0 || h.count > 4000000 || h.file_size != (uint64_t)s.st_size ||
        h.data_off != sizeof h || h.index_off < h.data_off || (h.index_off & 15) ||
        h.index_off > h.file_size || h.file_size-h.index_off != h.count*sizeof(nxbc_entry)) goto reject;
    size_t bytes = (size_t)h.count*sizeof(nxbc_entry);
    entries = malloc(bytes);
    if (!entries || !nxbc_read(fd,entries,bytes,h.index_off) || bcpk_xxh64(entries,bytes) != h.index_hash) goto reject;
    for (size_t i=0; i<h.count; i++) {
        if (!nxbc_valid(&h, &entries[i]) || (i && nxbc_cmp(&entries[i-1], &entries[i]) >= 0)) goto reject;
    }
    file->entries=entries; file->count=(size_t)h.count; file->fd=fd;
    return 1;
reject:
    free(entries); close(fd);
    return -1;
}
/* The HDC debug service can send a file but some phones forbid shell
 * renames here. Only the desktop writes .next, and only after a full-device
 * digest match does it send the small .ready record. The app owns the final
 * rename. The marker binds both the expected old header (zeros for a fresh
 * install) and the new one. Never replace an unrecognized local cache. */
static int nxbc_read_regular(const char *name, void *out, size_t bytes, int exact) {
    int fd = open(name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    struct stat st;
    int ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && (!exact || st.st_size == (off_t)bytes)
        && nxbc_read(fd, out, bytes, 0);
    close(fd);
    return ok ? 1 : -1;
}

static int nxbc_current(nxbc_file *file, const char *path) {
    char staged[96], ready[96];
    int a = snprintf(staged, sizeof staged, "%s.next", path);
    int b = snprintf(ready, sizeof ready, "%s.ready", path);
    struct { char magic[8]; nxbc_header before, after; } note;
    if (a < 0 || b < 0 || (size_t)a >= sizeof staged || (size_t)b >= sizeof ready ||
        nxbc_read_regular(ready, &note, sizeof note, 1) != 1 || memcmp(note.magic, "NX2BCOK1", 8))
        return nxbc_open(file, path);
    nxbc_header old = {0}, actual;
    int present = nxbc_read_regular(path, &old, sizeof old, 0);
    if (present == 1 && !memcmp(&old, &note.after, sizeof old)) {
        /* A previous successful rename may have been followed by process exit. */
        struct stat st;
        if (lstat(staged, &st) && errno == ENOENT) unlink(ready);
        return nxbc_open(file, path);
    }
    if (present < 0 || memcmp(&old, &note.before, sizeof old) ||
        nxbc_read_regular(staged, &actual, sizeof actual, 0) != 1 ||
        memcmp(&actual, &note.after, sizeof actual) || nxbc_open(file, staged) != 1) {
        LOGV("[pc-bc] unconfirmed staged pack ignored");
        return nxbc_open(file, path);
    }
    if (rename(staged, path) == 0) {
        unlink(ready);
        LOGV("[pc-bc] activated verified pack (%llu entries)", (unsigned long long)file->count);
    } else {
        /* The opened, validated descriptor is good for this session. Retry the
         * same promotion next launch, leaving the prior file untouched. */
        LOGV("[pc-bc] using verified staging file; activation deferred");
    }
    return 1;
}
static void nxbc_init(void) {
    const char *enable = getenv("TOTK_OHOS_BCPACK");
    if (enable && !strcmp(enable, "0")) return;
    int rc = nxbc_current(&nxbc, NXBC_TITLE ".bcpack");
    int more = nxbc_current(&nxbc_extra, NXBC_TITLE ".extra.bcpack");
    int tiles = nxbc_current(&nxbc_terrain, NXBC_TITLE ".terrain.bcpack");
    if (tiles < 0) LOGV("[pc-bc] rejected terrain cache");
    if (tiles > 0) LOGV("[pc-bc] %s: %llu validated terrain entries",NXBC_TITLE,(unsigned long long)nxbc_terrain.count);
    if (more < 0) LOGV("[pc-bc] rejected extra cache");
    if (more > 0) LOGV("[pc-bc] %s: %llu additional validated entries",NXBC_TITLE,(unsigned long long)nxbc_extra.count);
    if (rc == 1) LOGV("[pc-bc] %s: %llu validated entries",NXBC_TITLE,(unsigned long long)nxbc.count);
    else if (more != 1 && tiles != 1) LOGV("[pc-bc] %s: %s, using live decode",NXBC_TITLE,rc < 0 ? "rejected local pack" : "no local pack");
}
static const nxbc_entry *nxbc_find(const nxbc_file *file, const nxbc_entry *key) {
    size_t a=0,b=file->count;
    while (a < b) {
        size_t mid=a+(b-a)/2;
        const nxbc_entry *e=&file->entries[mid];
        int r=nxbc_cmp(e,key);
        if (!r) return e;
        if (r < 0) a=mid+1; else b=mid;
    }
    return NULL;
}
/* On a miss the fallback overwrites the full destination. Keep checksum reads off write-combined GPU memory. */
static int nxbc_payload(int fd, const nxbc_entry *e, uint8_t *out, size_t bytes) {
#ifdef NXBC_USE_ZLIB
    /* Optional lossless storage for expanded HDR/normal tiles. No compressed bytes
     * reach the GPU. Require the exact source and destination lengths as well as the
     * digest of the original expanded slice. Bound both allocations independently. */
    if (e->flags == 1) {
        if (!bytes || bytes > (4u<<20) || !e->bytes || e->bytes >= bytes) return 0;
        uint8_t *mem=malloc(bytes+e->bytes);
        if (!mem) return 0;
        uint8_t *packed=mem+bytes;
        uLong used=e->bytes;
        uLongf produced=(uLongf)bytes;
        int ok=nxbc_read(fd,packed,e->bytes,e->off) &&
               uncompress2(mem,&produced,packed,&used)==Z_OK &&
               used==e->bytes && produced==bytes &&
               (uint32_t)bcpk_xxh64(mem,bytes)==e->check;
        if (ok) memcpy(out,mem,bytes);
        free(mem);
        return ok;
    }
#endif
    if (e->flags || e->bytes != bytes) return 0;
    uint8_t small[4096];
    size_t chunk=e->bytes > (256u<<10) ? (256u<<10) : e->bytes;
    uint8_t *scratch=chunk<=sizeof small ? small : malloc(chunk);
    if (!scratch) return 0;
    bcpk_xxh s; bcpk_xxh_init(&s);
    size_t done=0;
    while (done < e->bytes) {
        size_t n=e->bytes-done < chunk ? e->bytes-done : chunk;
        if (!nxbc_read(fd,scratch,n,e->off+done)) break;
        bcpk_xxh_update(&s,scratch,n);
        memcpy(out+done,scratch,n); done+=n;
    }
    if (scratch != small) free(scratch);
    return done==e->bytes && (uint32_t)bcpk_xxh_digest(&s)==e->check;
}
#ifdef NXBC_USE_LOCAL
#include "vk_learned_bc.h"
#endif
#define NXBC_ADD(counter,value) atomic_fetch_add_explicit(&(counter),(value),memory_order_relaxed)
static int nxbc_lookup(int fmt, int etc, int e5, const uint8_t *src, size_t pitch,
                       uint32_t w, uint32_t h, uint8_t *dst, size_t bytes) {
    pthread_once(&nxbc_once,nxbc_init);
    if ((nxbc.fd < 0 && nxbc_extra.fd < 0 && nxbc_terrain.fd < 0) || fmt < 0x41 || fmt > 0x50 || w>16384 || h>16384 || !src || !dst) return 0;
    int kind=bcpk_kind(fmt,etc,e5);
    size_t rb=(size_t)((w+3)/4)*bcpk_bpb(fmt);
    if (!bcpk_keyable(kind,w,h,bytes) || pitch<rb) return 0;
    uint64_t begin=host_now_ns();
    nxbc_entry key={.hash=bcpk_slice_hash(src,pitch,rb,(h+3)/4),.w=(uint16_t)w,.h=(uint16_t)h,.fmt=(uint8_t)bcpk_canon(fmt)};
    int hit=0;
    /* Check the independent supplement on misses, including incompatible output
     * kinds. A damaged primary slice can still have a valid supplemental copy. */
    const nxbc_file *files[]={&nxbc,&nxbc_extra,&nxbc_terrain};
    for (unsigned i=0; i<sizeof files/sizeof files[0] && !hit; ++i) {
        if (files[i]->fd < 0) continue;
        const nxbc_entry *e=nxbc_find(files[i],&key);
        if (!e || e->kind!=kind || bcpk_out_bytes(e->kind,e->w,e->h)!=bytes) continue;
        hit=nxbc_payload(files[i]->fd,e,dst,bytes);
        if (!hit) NXBC_ADD(nxbc_errors,1);
    }
#ifdef NXBC_USE_LOCAL
    if (!hit && nxbc_local_allowed(fmt)) hit=nxbc_local_find(&key,dst,bytes);
#endif
    NXBC_ADD(nxbc_ns,host_now_ns()-begin);
    if (hit) { NXBC_ADD(nxbc_hits,1); NXBC_ADD(nxbc_bytes,bytes); NXBC_ADD(nxbc_kinds[kind],1); }
    else { NXBC_ADD(nxbc_misses,1); NXBC_ADD(nxbc_missed_bytes,bytes); NXBC_ADD(nxbc_missing[fmt-0x41],1); }
    return hit;
}
static void nxbc_report(uint64_t frame) {
#ifdef NXBC_USE_LOCAL
    nxbc_local_report(frame);
#endif
#define NXBC_TAKE(v) ((unsigned long long)atomic_exchange_explicit(&(v),0,memory_order_relaxed))
    unsigned long long h=NXBC_TAKE(nxbc_hits), m=NXBC_TAKE(nxbc_misses), live=NXBC_TAKE(nxbc_fallback_ns);
    if (h || m || live) {
        unsigned long long kinds[7], missing[16];
        for (int i=0;i<7;i++) kinds[i]=NXBC_TAKE(nxbc_kinds[i]);
        for (int i=0;i<16;i++) missing[i]=NXBC_TAKE(nxbc_missing[i]);
        unsigned long long bad=NXBC_TAKE(nxbc_errors), loaded=NXBC_TAKE(nxbc_bytes);
        unsigned long long missed=NXBC_TAKE(nxbc_missed_bytes), read_ns=NXBC_TAKE(nxbc_ns);
        LOGV("[pc-bc] frame %llu hit=%llu miss=%llu bad=%llu bytes=%llu livebytes=%llu read=%.2fms live=%.2fms rgb=%llu rgba=%llu r=%llu rg=%llu fp=%llu e5=%llu",
             (unsigned long long)frame,h,m,bad,loaded,missed,read_ns/1e6,live/1e6,
             kinds[0],kinds[1]+kinds[4],kinds[2],kinds[3],kinds[5],kinds[6]);
        if (m) for (int i=0;i<16;i++) if (missing[i]) LOGV("[pc-bc] fallback format=%02x slices=%llu",0x41+i,missing[i]);
    }
#undef NXBC_TAKE
}
#undef NXBC_ADD
