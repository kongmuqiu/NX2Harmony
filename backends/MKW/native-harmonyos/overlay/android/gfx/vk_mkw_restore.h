#ifndef NX2H_MKW_RESTORE_H
#define NX2H_MKW_RESTORE_H
/* A cached key and a usable VkPipeline are distinct. Recreate only a bounded
 * set of recent or repeated states, in addition to all unfinished scheduled
 * states. Input slots retain their original index in the checkpoint bitmap. */
enum { MKW_HANDLE_BUDGET = 1024 };
typedef struct { uint32_t slot, frequency, recent; } mkw_candidate;

static int mkw_repeated_first(const void *a, const void *b) {
    const mkw_candidate *x = a, *y = b;
    if (x->recent != y->recent) return x->recent ? -1 : 1;
    if (x->frequency != y->frequency) return x->frequency > y->frequency ? -1 : 1;
    return x->slot < y->slot ? -1 : x->slot != y->slot;
}

static unsigned mkw_handle_plan(const pso_record *records, uint32_t count, const uint32_t *slots,
                                uint32_t n, const uint8_t *done, uint8_t *refresh,
                                const uint8_t *recent) {
    memset(refresh, 0, PSO_BITMAP_BYTES);
    if (!records || !slots || !done || !n || n > count || n > 4096 || count > PSO_KEY_LIMIT) return 0;
    mkw_candidate *c = malloc(n * sizeof *c);
    if (!c) return 0;
    unsigned found = 0;
    for (uint32_t j = 0; j < n; ++j) {
        uint32_t i = slots[j];
        if (i >= count) { free(c); return 0; }
        unsigned wanted = recent && ((recent[i/8] >> (i%8)) & 1u);
        if ((wanted || records[i].frequency > 1) && (done[i/8] >> (i%8) & 1))
            c[found++] = (mkw_candidate){i, records[i].frequency, wanted};
    }
    qsort(c, found, sizeof *c, mkw_repeated_first);
    unsigned chosen = found > MKW_HANDLE_BUDGET ? MKW_HANDLE_BUDGET : found;
    for (unsigned j = 0; j < chosen; ++j) {
        uint32_t i = c[j].slot;
        refresh[i/8] |= (uint8_t)(1u << (i%8));
    }
    free(c);
    return chosen;
}
#endif
