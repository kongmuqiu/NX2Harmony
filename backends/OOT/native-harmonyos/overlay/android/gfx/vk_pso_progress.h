#ifndef NX2H_PSO_PROGRESS_H
#define NX2H_PSO_PROGRESS_H
/* The live collection changes during play, including frequency-only updates.
 * Keep one complete list beside the driver checkpoint. Both lists use the
 * upstream atomic writer and whole-file validator. The upstream resume marker
 * still checks its full list, bitmap and driver-cache contents.
 * No GPU handle is persisted. Only the cache saver publishes checkpoints. */
static char nx_pso_checkpoint_path[sizeof g_pso_path + 16];
static uint32_t nx_pso_start_count, nx_pso_saved_count;
static uint64_t nx_pso_list_generation;
static int nx_pso_manifest_current;

/* Local collection only appends. Never transfer an index to a different
 * pipeline or allow an older collection to replace a newer one. */
static int nx_pso_extends(const pso_record *old, uint32_t n, const pso_record *live, uint32_t count) {
    if (!old || !live || !n || n > count || count > PSO_KEY_LIMIT) return 0;
    for (uint32_t i = 0; i < n; ++i)
        if (memcmp(old[i].key, live[i].key, PSO_KEY_BYTES) ||
            old[i].frequency > live[i].frequency || old[i].capture > live[i].capture) return 0;
    return 1;
}

static void nx_pso_clear_tail(uint8_t *bits, uint32_t n) {
    uint32_t i = n / 8;
    if (n % 8) bits[i++] &= (uint8_t)((1u << (n % 8)) - 1u);
    if (i < PSO_BITMAP_BYTES) memset(bits + i, 0, PSO_BITMAP_BYTES - i);
}

/* Called before budgeting, after the validated collection and cache path are
 * known. The full live list remains the input to this run's scheduler.
 * Restore only against the exact list that accompanied the driver snapshot.
 * Without a separate manifest the original exact live-list rule applies. */
static void nx_pso_restore_history(int automatic, const pso_record *records) {
    nx_pso_start_count = nx_pso_saved_count = 0;
    nx_pso_manifest_current = 0;
    uint32_t live = g_pw_total;
    if (!automatic || !live || live > PSO_KEY_LIMIT || !records || !g_pso_records ||
        live != g_pso_count || memcmp(records, g_pso_records, (size_t)live * sizeof *records)) {
        pso_restore();
        return;
    }
    int len = snprintf(nx_pso_checkpoint_path, sizeof nx_pso_checkpoint_path, "%s.checkpoint", g_pso_path);
    if (len < 0 || (size_t)len >= sizeof nx_pso_checkpoint_path) {
        pso_restore();
        return;
    }
    nx_pso_start_count = live;
    nx_pso_list_generation = g_pso_saved;
    uint8_t digest[sizeof g_pw_digest];
    uint32_t n = 0;
    pso_record *checkpoint = pso_read(nx_pso_checkpoint_path, &n, digest);
    if (nx_pso_extends(checkpoint, n, records, live)) {
        nx_pso_manifest_current = n == live && !memcmp(digest, g_pw_digest, sizeof digest);
        nx_pso_saved_count = g_pw_total = n;
        memcpy(g_pw_digest, digest, sizeof digest);
    }
    free(checkpoint);
    /* Validate the complete marker and the actual driver file before
     * scheduling any restored slot. The new suffix starts unacknowledged. */
    pso_restore();
    nx_pso_clear_tail(g_pw_done, g_pw_total);
    nx_pso_clear_tail(g_pw_saved_done, g_pw_total);
    /* A legacy marker can restore every bit without a companion list.
     * Even if the driver reports no growth, ask the normal saver to pair
     * that progress on its next quiet or background flush. Do not clear
     * the live completion bits or schedule already completed work. */
    if (!nx_pso_saved_count && g_pw_completed)
        memset(g_pw_saved_done, 0, sizeof g_pw_saved_done);
    if (nx_pso_saved_count)
        LOGV("[pso-local] verified list prefix %u/%u, restored %u slots", g_pw_total, live, g_pw_completed);
    g_pw_total = live;
}

/* Recount the scheduled subset, including the prefix-only fallback when
 * scratch space for the plan was not available. */
static uint32_t nx_pso_prefix_done(uint32_t count) {
    uint32_t total = 0;
    for (uint32_t i = 0; i < count; ++i) total += (g_pw_done[i / 8] >> (i % 8)) & 1;
    return total;
}

/* Executed after a successful driver extraction. Read back the exact
 * collection committed by this saver. Never hold the pipeline queue lock
 * during file IO. A new append during extraction cannot earn a completion
 * bit from the earlier snapshot. */
static int nx_pso_save_manifest(void) {
    vk_pipeline_keys_collect_save();
    if (nx_pso_manifest_current && g_pso_saved == nx_pso_list_generation) return 1;
    uint8_t digest[sizeof g_pw_digest];
    uint32_t n = 0;
    pso_record *disk = pso_read(g_pso_path, &n, digest);
    if (!disk) return 0;
    pthread_mutex_lock(&g_pq_mu);
    int ok = n >= nx_pso_start_count && n >= nx_pso_saved_count &&
             nx_pso_extends(disk, n, g_pso_records, g_pso_count);
    pthread_mutex_unlock(&g_pq_mu);
    if (ok) ok = pso_write(nx_pso_checkpoint_path, disk, n);
    free(disk);
    if (!ok) return 0;
    memcpy(g_pw_digest, digest, sizeof digest);
    nx_pso_saved_count = n;
    nx_pso_list_generation = g_pso_saved;
    nx_pso_manifest_current = 1;
    LOGV("[pso-local] checkpoint list updated: %u startup, %u saved", nx_pso_start_count, n);
    return 1;
}

void vk_pipeline_keys_saved(const char *cache, void *snapshot) {
    if (!snapshot) return;
    if (nx_pso_start_count) {
        if (!nx_pso_save_manifest()) {
            /* The driver file has changed. Retry through the ordinary
             * dirty-bit policy. Never publish progress for another file. */
            memset(g_pw_saved_done, 0, sizeof g_pw_saved_done);
            free(snapshot);
            return;
        }
        nx_pso_clear_tail(snapshot, nx_pso_start_count);
    }
    nx_pso_original_saved(cache, snapshot);
}
#endif
