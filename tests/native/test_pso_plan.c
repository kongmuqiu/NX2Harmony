/* Synthetic collection only. Index j in the work queue is not a cache slot. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { uint32_t frequency; } pso_record;
#include "vk_pso_plan.h"

enum { MAX = 16384 };
static pso_record source[MAX];
static uint8_t seen[MAX], done[MAX / 8];
static uint32_t slots[MAX];

static void exercise(uint32_t count, uint32_t cap) {
    uint32_t n = nx_pso_plan(source, count, cap, slots);
    assert(n == (count < cap ? count : cap));
    memset(seen, 0, sizeof seen);
    unsigned expected = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t k = slots[i];
        assert(k < count && !seen[k]);
        seen[k] = 1;
        expected += (k % 5 == 0);
        if (i < n / 2) assert(k == i);
    }
    if (n) assert(seen[count - 1]);
    assert(nx_pso_resumed(slots, n, done) == expected);
    if (count == n) for (uint32_t i = 0; i < n; ++i) assert(seen[i]);
}

int main(void) {
    for (uint32_t k = 0; k < MAX; ++k) {
        source[k].frequency = k % 7 == 0 ? 12 : 1;
        if (k % 5 == 0) done[k / 8] |= 1u << (k % 8);
    }
    assert(nx_pso_plan(NULL, 1, 1, slots) == 0);
    assert(nx_pso_plan(source, 1, 1, NULL) == 0);
    for (uint32_t n = 0; n < 129; ++n)
        for (uint32_t cap = 0; cap < 130; ++cap) exercise(n, cap);
    const uint32_t counts[] = {511, 512, 513, 768, 769, 1068, 2560, 2971, 3114, 4096, 4097, MAX};
    const uint32_t caps[] = {1, 513, 768, 1024, 4096, MAX};
    for (unsigned i = 0; i < sizeof counts / sizeof counts[0]; ++i)
        for (unsigned j = 0; j < sizeof caps / sizeof caps[0]; ++j)
            exercise(counts[i], caps[j]);
    /* An old prefix marker can only acknowledge matching original slots. */
    memset(done, 0, sizeof done);
    memset(done, 0xff, 2560 / 8);
    assert(nx_pso_plan(source, 3114, 4096, slots) == 3114);
    assert(nx_pso_resumed(slots, 3114, done) == 2560);
    assert(nx_pso_plan(source, MAX, 1024, slots) == 1024);
    assert(slots[512] == MAX - 256 && slots[767] == MAX - 1);
    for (unsigned j = 768; j < 1024; ++j) assert(source[slots[j]].frequency > 1);
    assert(nx_pso_resumed(slots, 1024, done) < 1024);
    puts("bounded pipeline schedule and original cache slots passed");
    return 0;
}
