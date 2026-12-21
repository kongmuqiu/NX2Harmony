#ifndef NX2H_OOT_MAPPED_STORAGE_H
#define NX2H_OOT_MAPPED_STORAGE_H

/* Ocarina stores compute data in a CPU-cached PHYSICAL pool. GPU_NO_ACCESS
 * applies to the original address. A successful MapVirtual exposes the same
 * pages at another address. Keep these owners out of g_pools entirely so
 * neither direct lookup, span snapshots nor the GPU memory table can return
 * them. Only alias_replace publishes virtual ranges.
 *
 * Include in nvn_vk.c after unback_pool. All operations use g_pool_mu.
 * The normal finalize gate drains recording and GPU work before release. */
typedef struct oot_donor {
    struct oot_donor *next;
    const pool_t *object;
    pool_ent storage;
    int attempted;
} oot_donor;
static oot_donor *oot_donors;
static uint64_t oot_donor_bytes;

/* The forest maps one 305 MiB allocation in a single request. Keep a hard
 * total ceiling. Never allocate this much for a subrange, a pool that
 * has not been mapped, or an unverified address. */
#define OOT_DONOR_LIMIT (320ull << 20)

static int oot_donor_allowed(const pool_t *p) {
    const unsigned flags = NVN_MEMORY_POOL_FLAGS_PHYSICAL | NVN_MEMORY_POOL_FLAGS_CPU_CACHED |
                           NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE;
    if (!p || !p->mem || p->flags != flags || !p->size || p->size > OOT_DONOR_LIMIT ||
        (p->size & 65535) || (uintptr_t)p->mem % page_sz() ||
        p->size > UINTPTR_MAX - (uintptr_t)p->mem) return 0;
    const char *off = getenv("TOTK_OHOS_VPOOL_BACKING");
    return !off || strcmp(off, "0");
}

void mtl_oot_remember_physical(const pool_t *p) {
    if (!oot_donor_allowed(p)) return;
    oot_donor *d = calloc(1, sizeof *d);
    if (!d) return;
    d->object = p;
    d->storage.base = d->storage.lo = (uintptr_t)p->mem;
    d->storage.end = d->storage.hi = d->storage.base + p->size;
    d->storage.flags = (int)p->flags;
    d->storage.fd = -1;
    pthread_mutex_lock(&g_pool_mu);
    for (oot_donor *old = oot_donors; old; old = old->next) {
        if (d->storage.base < old->storage.end && old->storage.base < d->storage.end) {
            pthread_mutex_unlock(&g_pool_mu); free(d); return;
        }
    }
    d->next = oot_donors;
    oot_donors = d;
    pthread_mutex_unlock(&g_pool_mu);
}

static int oot_donor_overlapping(uintptr_t lo, uintptr_t hi) {
    for (oot_donor *d = oot_donors; d; d = d->next)
        if (d->storage.fd >= 0 && lo < d->storage.end && d->storage.base < hi) return 1;
    return 0;
}

/* Called only by mtl_pool_alias after the virtual mapping was validated.
 * An earlier partial map may already share the original backing. Do not
 * replace it later. Once backed, subsequent contained aliases can reuse it. */
static pool_ent *oot_donor_map(uintptr_t src, uint64_t size) {
    if (!size || size > UINTPTR_MAX - src || g_pool_mode != POOLS_OHOS) return NULL;
    for (oot_donor *d = oot_donors; d; d = d->next) {
        pool_ent *e = &d->storage;
        if (src >= e->end || src + size <= e->base) continue;
        if (e->fd >= 0) return src >= e->base && src + size <= e->end ? e : NULL;
        if (d->attempted) return NULL;
        d->attempted = 1;
        if (src != e->base || src + size != e->end || size > OOT_DONOR_LIMIT - oot_donor_bytes) return NULL;
        for (int i = 0; i < g_npool; ++i) {
            const pool_ent *other = g_pools[i];
            if (other->base < e->end && e->base < other->end) return NULL;
        }
        /* Unlike a fresh GPU pool, a physical source may already contain
         * CPU data, including pages no longer resident. Copy the complete
         * alias before replacing the mapping. Avoid the first-use bandwidth
         * probe while this storage is live. The registry lock owns both
         * back_pool overrides, shared with the lazy-pool path. */
        if (g_back_src || g_lazy_backing) return NULL;
        void *prior = mremap((void *)src, 0, size, MREMAP_MAYMOVE);
        if (prior == MAP_FAILED) return NULL;
        g_back_src = prior;
        g_lazy_backing = 1;
        int backed = back_pool(e);
        g_back_src = NULL;
        g_lazy_backing = 0;
        if (backed) madvise(prior, size, MADV_REMOVE);
        munmap(prior, size);
        if (!backed) {
            LOGV("[virtual-pool] no native storage for CPU-visible MapVirtual source");
            return NULL;
        }
        e->identity = ++g_pool_identity;
        oot_donor_bytes += size;
        g_pool_bytes += size;
        LOGV("[virtual-pool] backed %.2f MiB for virtual aliases only", size / 1048576.0);
        return e;
    }
    return NULL;
}

static void oot_donor_release(const pool_t *object) {
    pthread_mutex_lock(&g_pool_mu);
    for (oot_donor **link = &oot_donors; *link; link = &(*link)->next) {
        oot_donor *d = *link;
        if (d->object != object) continue;
        *link = d->next;
        pool_ent *e = &d->storage;
        if (e->fd >= 0) {
            for (int i = 0; i < g_nalias; ) {
                if (g_alias[i].owner == e) g_alias[i] = g_alias[--g_nalias];
                else ++i;
            }
            span_changed();
            atomic_fetch_add_explicit(&g_owner_gen, 1, memory_order_release);
            unback_pool(e);
            oot_donor_bytes -= e->end - e->base;
            g_pool_bytes -= e->end - e->base;
        }
        free(d);
        break;
    }
    pthread_mutex_unlock(&g_pool_mu);
}
#endif
