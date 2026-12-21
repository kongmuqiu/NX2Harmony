/* Local checkpoint policy with synthetic lists. The fake IO below models the
 * upstream whole-file reader, atomic writer and driver-bound marker. */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PSO_KEY_BYTES 8
#define PSO_KEY_LIMIT 32
#define PSO_BITMAP_BYTES (PSO_KEY_LIMIT / 8)
#define LOGV(...) ((void)0)

typedef struct {
    uint8_t key[PSO_KEY_BYTES];
    uint32_t frequency, capture;
} pso_record;
typedef struct {
    pso_record entries[PSO_KEY_LIMIT];
    uint32_t count;
    uint8_t version;
} collection;
static collection live, checkpoint;
static pso_record memory[PSO_KEY_LIMIT], *g_pso_records = memory;
static uint32_t g_pso_count, g_pw_total, g_pw_completed;
static unsigned rejected, read_failure, manifest_failure, collection_failure, concurrent_append;
static unsigned manifest_writes, acknowledgements, collection_saves;
static uint64_t g_pso_saved, generation;
static pthread_mutex_t g_pq_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_pw_done[PSO_BITMAP_BYTES], g_pw_saved_done[PSO_BITMAP_BYTES], g_pw_digest[32];
static uint8_t state[PSO_BITMAP_BYTES], driver, state_driver, state_version;
static char g_pso_path[32] = "local.pso-keys";

static void append(void) {
    assert(g_pso_count < PSO_KEY_LIMIT);
    memory[g_pso_count] = (pso_record){{(uint8_t)(g_pso_count+1)},1,0};
    ++g_pso_count;
    ++generation;
}
static void vk_pipeline_keys_collect_save(void) {
    if (generation == g_pso_saved || collection_failure) return;
    ++collection_saves;
    live.count = g_pso_count;
    memcpy(live.entries, memory, sizeof memory);
    ++live.version;
    g_pso_saved = generation;
    if (concurrent_append) { concurrent_append = 0; append(); }
}
static pso_record *pso_read(const char *path, uint32_t *n, uint8_t *digest) {
    assert(!pthread_mutex_trylock(&g_pq_mu));
    pthread_mutex_unlock(&g_pq_mu);
    const collection *c = !strcmp(path, g_pso_path) ? &live : &checkpoint;
    if (!c->count || (read_failure && c==&live) || (rejected && c==&checkpoint)) return NULL;
    pso_record *data = malloc(sizeof c->entries);
    assert(data);
    *n = c->count;
    memcpy(data, c->entries, sizeof c->entries);
    memset(digest, c->version, 32);
    return data;
}
static int pso_write(const char *path, const pso_record *r, uint32_t n) {
    assert(!strcmp(path,"local.pso-keys.checkpoint") && n == live.count);
    assert(!memcmp(r, live.entries, n*sizeof *r));
    assert(!pthread_mutex_trylock(&g_pq_mu));
    pthread_mutex_unlock(&g_pq_mu);
    if (manifest_failure) return 0;
    checkpoint = live;
    ++manifest_writes;
    return 1;
}
static void pso_restore(void) {
    if (state_driver!=driver || state_version!=g_pw_digest[0]) return;
    memcpy(g_pw_done,state,sizeof state);
    memcpy(g_pw_saved_done,state,sizeof state);
    for (uint32_t i=0; i<g_pw_total; i++) g_pw_completed+=(state[i/8]>>(i%8))&1;
}
static void nx_pso_original_saved(const char *cache, void *snapshot) {
    assert(!strcmp(cache,"driver"));
    ++acknowledgements;
    memcpy(state,snapshot,sizeof state);
    memcpy(g_pw_saved_done,snapshot,sizeof state);
    state_version=g_pw_digest[0];
    state_driver=driver;
    free(snapshot);
}

#include "vk_pso_progress.h"

static void boot(int automatic) {
    g_pw_total=g_pso_count=live.count;
    memcpy(memory,live.entries,sizeof memory);
    memset(g_pw_done,0,sizeof g_pw_done);
    memset(g_pw_saved_done,0,sizeof g_pw_saved_done);
    memset(g_pw_digest,live.version,32);
    g_pw_completed=0;
    generation=g_pso_saved=0;
    nx_pso_restore_history(automatic,live.entries);
    assert(g_pw_total==live.count);
}
static void *sample(void) {
    void *snap=malloc(sizeof g_pw_done);
    assert(snap);
    memcpy(snap,g_pw_done,sizeof g_pw_done);
    return snap;
}
static void save(void) {
    ++driver;
    vk_pipeline_keys_saved("driver",sample());
}
int main(void) {
    for (unsigned n=0; n<=PSO_KEY_LIMIT; ++n) {
        uint8_t bits[PSO_BITMAP_BYTES];
        memset(bits,255,sizeof bits);
        nx_pso_clear_tail(bits,n);
        for (unsigned i=0; i<PSO_KEY_LIMIT; ++i) assert(((bits[i/8]>>(i%8))&1u)==(i<n));
    }
    boot(1);
    assert(!nx_pso_start_count && !g_pw_completed);
    for (int i=0;i<11;i++) append();
    vk_pipeline_keys_collect_save();
    state[0]=5;
    state[1]=255; /* ignored bits past the live list */
    state_version=live.version;
    boot(1);
    assert(g_pw_completed==5 && g_pw_done[1]==7 && !g_pw_done[2]);
    assert(nx_pso_prefix_done(4)==2 && nx_pso_prefix_done(11)==5);
    /* No change to the driver cache or scheduled bits: a migrated local
     * list must still be saved at least once. */
    assert(memcmp(g_pw_done,g_pw_saved_done,PSO_BITMAP_BYTES)!=0);

    /* New entries and completions observed after extraction are not acknowledged. */
    void *snap=sample();
    g_pw_done[0]|=2;
    memory[1].capture=1;
    ++memory[1].frequency;
    append();
    concurrent_append=1;
    ++driver;
    vk_pipeline_keys_saved("driver",snap);
    assert(acknowledgements==1 && manifest_writes==1 && checkpoint.count==12 && g_pso_count==13);
    assert(state[0]==5 && state[1]==7 && g_pw_saved_done[0]!=g_pw_done[0]);
    vk_pipeline_keys_collect_save();
    assert(live.count==13 && state_version!=live.version);

    /* Restart after further gameplay: original slots only, including non-prefix selections. */
    boot(1);
    assert(g_pw_completed==5 && nx_pso_start_count==13 && nx_pso_saved_count==12);
    assert(memcmp(g_pw_done,g_pw_saved_done,PSO_BITMAP_BYTES)==0);
    assert(g_pw_done[1]==7);
    g_pw_done[1]|=16;
    save();
    assert(manifest_writes==2 && state[1]==23 && checkpoint.count==13);
    save();
    assert(manifest_writes==2); /* reuse exact manifest */
    ++memory[1].frequency; ++generation;
    vk_pipeline_keys_collect_save();
    boot(1);
    assert(g_pw_completed==6);
    /* The live list changing in order, identity, count or monotonic fields fails closed. */
    collection newer=live;
    live.entries[0]=live.entries[1]; boot(1); assert(!g_pw_completed);
    live=newer; --live.count; boot(1); assert(!g_pw_completed);
    live=newer; live.entries[1].frequency=1; boot(1); assert(!g_pw_completed);
    live=newer; live.entries[1].capture=0; boot(1); assert(!g_pw_completed);
    live=newer;
    ++driver; boot(1); assert(!g_pw_completed); --driver;
    rejected=1; boot(1); assert(!g_pw_completed); rejected=0;
    boot(0); assert(!nx_pso_start_count && !g_pw_completed);
    boot(1); assert(g_pw_completed==6);
    read_failure=1;
    unsigned ack=acknowledgements;
    save();
    assert(acknowledgements==ack && !g_pw_saved_done[0] && g_pw_done[0]);
    read_failure=0;
    manifest_failure=1;
    save();
    assert(acknowledgements==ack);
    manifest_failure=0;
    save();
    assert(acknowledgements==ack+1);
    append();
    collection_failure=1;
    save();
    assert(checkpoint.count==13 && g_pso_count==14);
    collection_failure=0;
    save();
    assert(checkpoint.count==14);
    memset(g_pw_done,255,sizeof g_pw_done);
    save();
    assert(state[1]==31 && !state[2]); /* current run began with 13 keys */
    boot(1);
    assert(g_pw_completed==13 && nx_pso_start_count==14);
    unsigned saves=collection_saves, manifests=manifest_writes;
    boot(0);
    save();
    assert(collection_saves==saves && manifests==manifest_writes);
    return 0;
}
