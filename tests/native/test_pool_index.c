/* Synthetic intervals and serial lifetimes. No Vulkan or test device required. */
#include "vk_pool_index.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>

enum { N = 4096 };
typedef struct { uintptr_t start; uint64_t length; nx_span node; unsigned visits; } entry;
static nx_span_index index_;
static entry items[N];
static uint64_t seed = UINT64_C(15378953);

static uint64_t sample(void) {
    seed = seed * UINT64_C(6364136223846793005) + 1;
    return seed ^ (seed >> 21);
}

static void insert(unsigned i, uintptr_t p, uint64_t n) {
    items[i].start = p;
    items[i].length = n;
    nx_span_insert(&index_, &items[i].node, p, n, &items[i]);
}

static void visit(void *v) { entry *e = v; assert(++e->visits == 1); }

static void check(uintptr_t lo, uintptr_t hi) {
    nx_span_visit(&index_, lo, hi, visit);
    for (unsigned i = 0; i < N; ++i) {
        entry *e = &items[i];
        /* Difference-based overlap check independent of the index. */
        int match = lo < hi && e->length && e->start < hi &&
                    (e->start >= lo || lo - e->start < e->length);
        assert(e->visits == (unsigned)match);
        e->visits = 0;
    }
}

int main(void) {
    insert(0, 4095, 2);
    insert(1, 8191, 4096);
    insert(2, 0, 0);
    insert(3, UINTPTR_MAX - 10, 20);
    for (unsigned i = 4; i < N; ++i) {
        uint64_t n = (UINT64_C(1) << (8 + sample() % 22)) + (i % 3) - 1;
        insert(i, (uintptr_t)(sample() & 0x3fffffff), n);
    }
    check(0, 0);
    check(4096, 4097);
    check(0, 4095);
    check(4097, 4098);
    check(4097, 8191);
    check(UINTPTR_MAX - 1, UINTPTR_MAX);
    check(0, UINTPTR_MAX);
    for (unsigned j = 0; j < 8192; ++j) {
        unsigned i = sample() % N;
        if (j % 3 == 0) {
            nx_span_remove(&items[i].node);
            nx_span_remove(&items[i].node);
            items[i].length = 0;
        } else {
            insert(i, (uintptr_t)(sample() & 0x3fffffff), 1 + (sample() & 0xffffff));
        }
        uintptr_t start = (uintptr_t)(sample() & 0x3fffffff);
        check(start, start + 1 + (sample() & (j % 4 == 0 ? 0x7ffffff : 0xffff)));
    }
    for (unsigned i = 0; i < N; ++i) nx_span_remove(&items[i].node);
    assert(nx_span_visit(&index_, 0, UINTPTR_MAX, visit) == 0);
    puts("Pool range index agrees with a linear scan through 8192 mixed transactions.");
}
