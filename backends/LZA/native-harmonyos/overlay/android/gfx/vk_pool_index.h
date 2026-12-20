/* Auxiliary lookup for texture invalidation when the backing pool is retired.
 * Storage remains owned by the serial registry. Use only under its mutex.
 * The intrusive links need no allocation, and an entry lives in exactly one
 * list even if it spans many pages. Buckets may alias, so check exact ranges. */
#pragma once
#include <stdint.h>
#include <stddef.h>

enum { NX_SPAN_BUCKETS = 2048, NX_SPAN_LEVELS = 5 };
typedef struct nx_span {
    struct nx_span *next, **link;
    uintptr_t first, last;
    void *value;
} nx_span;
typedef struct {
    nx_span *head[NX_SPAN_LEVELS][NX_SPAN_BUCKETS];
    nx_span *large;
} nx_span_index;

static inline unsigned nx_span_shift(unsigned level) { return 12u + level * 4u; }

static void nx_span_remove(nx_span *s) {
    if (!s->link) return;
    *s->link = s->next;
    if (s->next) s->next->link = s->link;
    s->link = NULL;
    s->next = NULL;
}

static void nx_span_insert(nx_span_index *index, nx_span *s, uintptr_t start, uint64_t bytes, void *value) {
    nx_span_remove(s);
    if (!bytes) return;
    s->first = start;
    s->last = bytes - 1 > UINTPTR_MAX - start ? UINTPTR_MAX : start + (uintptr_t)(bytes - 1);
    s->value = value;
    nx_span **head = &index->large;
    for (unsigned level = 0; level < NX_SPAN_LEVELS; ++level) {
        unsigned shift = nx_span_shift(level);
        if (bytes <= (UINT64_C(1) << shift)) {
            head = &index->head[level][(start >> shift) & (NX_SPAN_BUCKETS - 1)];
            break;
        }
    }
    s->link = head;
    s->next = *head;
    if (*head) (*head)->link = &s->next;
    *head = s;
}

typedef void (*nx_span_visitor)(void *);
static size_t nx_span_list(nx_span *s, uintptr_t lo, uintptr_t hi, nx_span_visitor visit) {
    size_t examined = 0;
    for (; s; s = s->next) {
        ++examined;
        if (s->first < hi && s->last >= lo) visit(s->value);
    }
    return examined;
}

static size_t nx_span_visit(const nx_span_index *index, uintptr_t lo, uintptr_t hi, nx_span_visitor visit) {
    if (lo >= hi) return 0;
    size_t count = nx_span_list(index->large, lo, hi, visit);
    for (unsigned level = 0; level < NX_SPAN_LEVELS; ++level) {
        unsigned shift = nx_span_shift(level);
        /* A record at this level spans at most one cell's worth of bytes, so
         * a preceding cell can overlap too. Visit each hash bucket at most once. */
        uintptr_t first = lo >> shift;
        if (first) --first;
        uintptr_t n = ((hi - 1) >> shift) - first + 1;
        if (n > NX_SPAN_BUCKETS) n = NX_SPAN_BUCKETS;
        for (uintptr_t j = 0; j < n; ++j)
            count += nx_span_list(index->head[level][(first + j) & (NX_SPAN_BUCKETS - 1)], lo, hi, visit);
    }
    return count;
}
