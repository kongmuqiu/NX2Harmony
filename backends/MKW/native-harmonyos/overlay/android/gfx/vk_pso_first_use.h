#ifndef NX2H_PSO_FIRST_USE_H
#define NX2H_PSO_FIRST_USE_H

/* Local, validated indices can affect priority only. They cannot complete a
 * slot. Tears of the Kingdom keeps the first scene, Mario Kart keeps the
 * most recent distinct first requests so a title demo cannot fill the list. */
#ifdef TOTK_GAME_MKW
enum { NX_USE_LIMIT = 256 };
static uint32_t nx_use_replaced;
#else
enum { NX_USE_LIMIT = 768 };
#endif
enum { NX_USE_HEADER = 12, NX_USE_BYTES = NX_USE_HEADER + NX_USE_LIMIT * 4 + 32 };
typedef struct {
    uint32_t count, slots[NX_USE_LIMIT];
    uint8_t seen[PSO_BITMAP_BYTES];
} nx_use_order;

static nx_use_order nx_used, nx_previous;
static char nx_order_path[1200];
static uint32_t nx_order_saved;
static int nx_collect_order;

static int nx_use_push(nx_use_order *order, uint32_t slot) {
    if (slot >= PSO_KEY_LIMIT || order->count >= NX_USE_LIMIT) return 0;
    unsigned bit = 1u << (slot % 8);
    if (order->seen[slot / 8] & bit) return 0;
    order->seen[slot / 8] |= bit;
    order->slots[order->count++] = slot;
    return 1;
}

/* Called under g_pq_mu both on the first draw and on publication. A worker
 * that builds speculatively never records the pipeline as used by itself. */
static void nx_use_collected(const pipe_ent *e) {
    if (!nx_collect_order || !e->requested || !e->collected || e->collected > g_pso_count) return;
    uint32_t slot = e->collected - 1;
#ifdef TOTK_GAME_MKW
    if (nx_used.count == NX_USE_LIMIT && slot < PSO_KEY_LIMIT) {
        /* The bitmap tracks the whole session, including evicted slots.
         * A second publication of the same object must not advance the ring. */
        unsigned bit = 1u << (slot % 8);
        if (!(nx_used.seen[slot / 8] & bit)) {
            nx_used.seen[slot / 8] |= bit;
            nx_used.slots[nx_use_replaced++ % NX_USE_LIMIT] = slot;
        }
        return;
    }
#endif
    nx_use_push(&nx_used, slot);
}

static inline void nx_use_request(pipe_ent *e) {
    /* Only the recording thread ever writes requested. Workers read it
     * under the queue lock. A warm hit needs no lock after its first use. */
    if (!nx_collect_order || e->requested) return;
    pthread_mutex_lock(&g_pq_mu);
    e->requested = 1;
    nx_use_collected(e);
    pthread_mutex_unlock(&g_pq_mu);
}

/* Cover slot numbers and the exact ordered keys. Frequency increases,
 * capture promotion and appended keys do not invalidate existing indices.
 * No pipeline data is copied into the order file. */
static void nx_use_digest(const uint8_t *bytes, const uint8_t *keys, uint32_t n, uint8_t out[32]) {
    host_sha256_ctx ctx;
    host_sha256_init(&ctx);
    host_sha256_update(&ctx, bytes, NX_USE_HEADER + (size_t)n * 4);
    host_sha256_update(&ctx, keys, (size_t)n * PSO_KEY_BYTES);
    host_sha256_final(&ctx, out);
}

static int nx_use_load(const pso_record *records, uint32_t count, nx_use_order *out) {
    FILE *file = fopen(nx_order_path, "rb");
    if (!file) return 0;
    uint8_t bytes[NX_USE_BYTES + 1], digest[32];
    size_t size = fread(bytes, 1, sizeof bytes, file);
    int read_ok = feof(file) && !ferror(file);
    fclose(file);
    if (!read_ok || size < NX_USE_HEADER + 32 || memcmp(bytes, "NX2USE01", 8)) return 0;
    uint32_t n = pso_u32(bytes + 8);
    if (!n || n > NX_USE_LIMIT || n > count || size != NX_USE_HEADER + (size_t)n * 4 + 32) return 0;
    uint8_t *keys = malloc((size_t)n * PSO_KEY_BYTES);
    if (!keys) return 0;
    nx_use_order pending = {0};
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t slot = pso_u32(bytes + NX_USE_HEADER + i * 4);
        if (slot >= count || !nx_use_push(&pending, slot)) { free(keys); return 0; }
        memcpy(keys + (size_t)i * PSO_KEY_BYTES, records[slot].key, PSO_KEY_BYTES);
    }
    nx_use_digest(bytes, keys, n, digest);
    free(keys);
    if (memcmp(bytes + size - 32, digest, sizeof digest)) return 0;
    *out = pending;
    return 1;
}

static uint32_t nx_use_init(int local, const pso_record *records, uint32_t count,
                            uint32_t *slots, uint32_t take) {
    nx_collect_order = 0;
    nx_order_saved = 0;
#ifdef TOTK_GAME_MKW
    nx_use_replaced = 0;
#endif
    memset(&nx_used, 0, sizeof nx_used);
    memset(&nx_previous, 0, sizeof nx_previous);
    if (!local || !*g_pso_path) return 0;
    int len = snprintf(nx_order_path, sizeof nx_order_path, "%s.first-use", g_pso_path);
    if (len < 0 || (size_t)len + 4 >= sizeof nx_order_path) return 0;
    nx_collect_order = 1;
    if (!slots || !records || !take || take > count || count > PSO_KEY_LIMIT ||
        !nx_use_load(records, count, &nx_previous)) return 0;
#ifdef TOTK_GAME_MKW
    /* Do not change the 4,096 admitted slots. The handle planner uses only
     * membership in the validated ring for the smaller restore budget. */
    return nx_previous.count;
#else
    uint32_t n = nx_previous.count;
    if (n > take - take / 4) n = take - take / 4;
    /* Compact the normal plan in place before inserting the previous run.
     * Reserve space even when the preferred slots were outside this plan. */
    uint8_t included[PSO_BITMAP_BYTES] = {0};
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t slot = nx_previous.slots[i];
        included[slot / 8] |= 1u << (slot % 8);
    }
    uint32_t rest = 0;
    for (uint32_t i = 0; i < take && rest < take - n; ++i) {
        uint32_t slot = slots[i];
        if (!(included[slot / 8] & (1u << (slot % 8)))) slots[rest++] = slot;
    }
    memmove(slots + n, slots, rest * sizeof *slots);
    memcpy(slots, nx_previous.slots, n * sizeof *slots);
    LOGV("[pso-local] first-use priority %u/%u", n, take);
    return n;
#endif
}

/* The existing saver thread owns all file operations. A short visit to
 * the title menu should not displace the rest of the last played scene. */
static void nx_use_save(void) {
    if (!nx_collect_order) return;
    pthread_mutex_lock(&g_pq_mu);
    uint32_t used = nx_used.count;
#ifdef TOTK_GAME_MKW
    used += nx_use_replaced;
    /* A short title-only visit must not replace the previous race. */
    if (used <= MKW_HANDLE_BUDGET) {
        pthread_mutex_unlock(&g_pq_mu);
        return;
    }
#endif
    if (used == nx_order_saved || g_pso_generation != g_pso_saved) {
        pthread_mutex_unlock(&g_pq_mu);
        return;
    }
    nx_use_order merged = nx_used;
    pthread_mutex_unlock(&g_pq_mu);
    for (uint32_t i = 0; i < nx_previous.count && merged.count < NX_USE_LIMIT; ++i)
        nx_use_push(&merged, nx_previous.slots[i]);
    uint32_t n = merged.count;
    uint8_t bytes[NX_USE_BYTES] = {0};
    uint8_t *keys = malloc((size_t)n * PSO_KEY_BYTES);
    if (!keys) return;
    memcpy(bytes, "NX2USE01", 8);
    pso_put(bytes + 8, n);
    pthread_mutex_lock(&g_pq_mu);
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t slot = merged.slots[i];
        if (slot >= g_pso_count) { pthread_mutex_unlock(&g_pq_mu); free(keys); return; }
        pso_put(bytes + NX_USE_HEADER + i * 4, slot);
        memcpy(keys + (size_t)i * PSO_KEY_BYTES, g_pso_records[slot].key, PSO_KEY_BYTES);
    }
    pthread_mutex_unlock(&g_pq_mu);
    size_t len = NX_USE_HEADER + (size_t)n * 4;
    nx_use_digest(bytes, keys, n, bytes + len);
    free(keys);
    pcache_store store = {.data = bytes, .capacity = sizeof bytes};
    if (pcache_replace(&store, nx_order_path, len + 32)) nx_order_saved = used;
}

void vk_pipeline_keys_collect_save(void) {
    nx_pso_original_collect_save();
    if (atomic_load_explicit(&g_pso_ready, memory_order_acquire)) nx_use_save();
}

#endif
