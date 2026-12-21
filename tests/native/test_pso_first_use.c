/* Synthetic positions. File operations are in a fresh test directory. */
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PSO_KEY_BYTES 8
#define PSO_KEY_LIMIT 16384
#define PSO_BITMAP_BYTES (PSO_KEY_LIMIT / 8)
#define LOGV(...) ((void)0)

typedef struct { uint8_t key[PSO_KEY_BYTES]; uint32_t frequency, capture; } pso_record;
typedef struct { int requested; uint32_t collected; } pipe_ent;
typedef struct { uint8_t *data; size_t capacity; } pcache_store;
static pso_record g_pso_records[PSO_KEY_LIMIT];
static uint32_t g_pso_count;
static uint64_t g_pso_generation, g_pso_saved;
static pthread_mutex_t g_pq_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_pso_ready;
static char g_pso_path[1200] = "local";
static unsigned writes, refuse;

static uint32_t pso_u32(const uint8_t *p) {
    uint32_t x; memcpy(&x, p, 4); return x;
}
static void pso_put(uint8_t *p, uint32_t x) { memcpy(p, &x, 4); }
static void nx_pso_original_collect_save(void) {}

/* Compare complete inputs in the test double. The device uses the existing
 * host stream API, already used by the pipeline list reader and writer. */
typedef struct { size_t n; uint8_t bytes[16384]; } host_sha256_ctx;
static host_sha256_ctx reference;
static int writing;
static void host_sha256_init(host_sha256_ctx *c) { c->n = 0; }
static void host_sha256_update(host_sha256_ctx *c, const void *p, size_t n) {
    assert(c->n + n <= sizeof c->bytes);
    assert(!pthread_mutex_trylock(&g_pq_mu));
    pthread_mutex_unlock(&g_pq_mu);
    memcpy(c->bytes + c->n, p, n); c->n += n;
}
static void host_sha256_final(host_sha256_ctx *c, uint8_t *out) {
    if (writing) reference = *c;
    int equal = c->n == reference.n && !memcmp(c->bytes, reference.bytes, c->n);
    memset(out, equal ? 1 : 0, 32);
}
static int pcache_replace(pcache_store *s, const char *path, size_t size) {
    assert(!pthread_mutex_trylock(&g_pq_mu));
    pthread_mutex_unlock(&g_pq_mu);
    assert(size <= s->capacity);
    if (refuse) return 0;
    FILE *f = fopen(path, "wb"); assert(f);
    assert(fwrite(s->data, 1, size, f) == size);
    assert(!fclose(f)); ++writes;
    return 1;
}
#ifdef TOTK_GAME_MKW
#include "vk_mkw_restore.h"
#endif
#include "vk_pso_first_use.h"
static uint32_t plan[1024];

static unsigned start(int enabled) {
    writing = 0;
    for (uint32_t i = 0; i < 1024; ++i) plan[i] = i;
    return nx_use_init(enabled, g_pso_records, g_pso_count, plan, 1024);
}
static void save(void) {
    writing = 1;
    vk_pipeline_keys_collect_save();
    writing = 0;
}
static void request(uint32_t slot) {
    pipe_ent e = {.collected = slot + 1};
    nx_use_collected(&e); /* no admission from speculation */
    nx_use_request(&e);
    nx_use_request(&e);
}
static void expect_normal(void) {
    assert(!start(1));
    for (uint32_t i = 0; i < 1024; ++i) assert(plan[i] == i);
}
int main(void) {
    for (uint32_t i = 0; i < PSO_KEY_LIMIT; ++i) {
        pso_put(g_pso_records[i].key, i + 1);
        g_pso_records[i].frequency = 1;
    }
    g_pso_count = 2300;
    expect_normal();
#ifdef TOTK_GAME_MKW
    g_pso_ready = 1;
    for (unsigned i = 0; i < MKW_HANDLE_BUDGET; ++i) request(i);
    save();
    assert(!writes && nx_used.count == NX_USE_LIMIT);
    request(MKW_HANDLE_BUDGET);
    save(); save();
    assert(writes == 1 && nx_order_saved == MKW_HANDLE_BUDGET + 1);
    request(1); request(MKW_HANDLE_BUDGET); save();
    assert(writes == 1);
    /* A full ring must still cause a new save after a distinct use. */
    for (unsigned i = MKW_HANDLE_BUDGET + 1; i < 1800; ++i) request(i);
    refuse=1; save(); assert(writes == 1);
    refuse=0; save(); assert(writes == 2);
    assert(start(1) == NX_USE_LIMIT && NX_USE_LIMIT == 256);
    for (unsigned i = 0; i < 1024; ++i) assert(plan[i] == i);
    for (unsigned i = 0; i < 1800; ++i) {
        unsigned present = nx_previous.seen[i/8] >> (i%8) & 1;
        assert(present == (i >= 1800 - NX_USE_LIMIT));
    }
    /* Exercise the real planner with two overlapping priority groups. */
    uint32_t chosen[2048];
    uint8_t done[PSO_BITMAP_BYTES], refresh[PSO_BITMAP_BYTES];
    memset(done,255,sizeof done);
    for (unsigned i=0;i<2048;++i) {
        chosen[i]=i;
        if (i < 1400) g_pso_records[i].frequency=12;
    }
    assert(mkw_handle_plan(g_pso_records,g_pso_count,chosen,2048,done,refresh,nx_previous.seen)==1024);
    for (unsigned i=0;i<2048;++i)
        assert(((refresh[i/8] >> (i%8)) & 1) == (i<768 || (i>=1544 && i<1800)));
    for (unsigned i = 0; i < 600; ++i) request(i);
    save(); assert(writes == 2);
    assert(start(1) == NX_USE_LIMIT);
    ++g_pso_records[1550].key[4]; expect_normal();
    assert(!start(0));
    puts("MKW recent requests: rolling slots, repeats, short visits and selection bounds passed.");
#else
    pipe_ent late = {0};
    nx_use_request(&late);
    assert(late.requested && !nx_used.count);
    late.collected = 1501;
    nx_use_collected(&late);
    request(7); request(7); request(700); request(2400);
    assert(nx_used.count == 3);
    save(); assert(!writes);  /* not ready */
    g_pso_ready = 1;
    ++g_pso_generation; save(); assert(!writes); /* collection not committed */
    ++g_pso_saved;
    refuse = 1; save(); assert(!writes && nx_order_saved == 0);
    refuse = 0; save(); save(); assert(writes == 1 && nx_order_saved == 3);
    ++g_pso_count; ++g_pso_records[7].frequency; g_pso_records[700].capture = 1;
    assert(start(1) == 3 && plan[0] == 1500 && plan[1] == 7 && plan[2] == 700);
    assert(plan[3] == 0 && plan[10] == 8);
    assert(start(0) == 0); request(9); save(); assert(writes == 1);
    assert(start(1) == 3); request(7); save(); /* short visit, retain the old suffix */
    assert(start(1) == 3 && plan[0] == 7 && plan[1] == 1500 && plan[2] == 700);
    ++g_pso_records[1500].key[4]; expect_normal(); --g_pso_records[1500].key[4];
    g_pso_count = 1100; expect_normal(); g_pso_count = 2301;
    assert(start(1) == 3);
    FILE *f = fopen(nx_order_path, "ab"); assert(f); fputc(1,f); fclose(f);
    expect_normal();
    f = fopen(nx_order_path, "wb"); assert(f); fputc(2,f); fclose(f);
    expect_normal();
    for (unsigned i = 0; i < 1120; ++i) request(i + 1100);
    assert(nx_used.count == NX_USE_LIMIT); save();
    assert(start(1) == NX_USE_LIMIT);
    unsigned char seen[PSO_KEY_LIMIT] = {0};
    for (uint32_t i = 0; i < 1024; ++i) {
        assert(plan[i] < g_pso_count && !seen[plan[i]]++);
        assert(plan[i] == (i < NX_USE_LIMIT ? i + 1100 : i - NX_USE_LIMIT));
    }
#endif
    memset(g_pso_path, 'x', sizeof g_pso_path - 1);
    expect_normal(); assert(!nx_collect_order);
    puts("First-use scheduling: validation, order, snapshots, fallback and budget passed.");
    return 0;
}
