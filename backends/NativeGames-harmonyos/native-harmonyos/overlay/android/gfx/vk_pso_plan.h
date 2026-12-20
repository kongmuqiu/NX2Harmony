#ifndef NX2H_PSO_PLAN_H
#define NX2H_PSO_PLAN_H

#include <stdint.h>

/* Included after vk_pso_keys.h. Schedule only validated local records. Keep the
 * original slot number for every cache marker even when build order changes.
 * frequency counts successful builds, never speculative replays or draw calls. */
static inline uint32_t nx_pso_plan(const pso_record *records, uint32_t count,
                                   uint32_t budget, uint32_t *slots) {
    if (!records || !slots || !budget || !count) return 0;
    uint32_t take = count < budget ? count : budget;
    if (take == count && count <= 512) {
        for (uint32_t i = 0; i < count; ++i) slots[i] = i;
        return take;
    }
    /* Keep the boot path. Reserve space for recently appended scene states,
     * which a prefix-only queue never reached. Prefer repeatedly compiled
     * states for the remaining slots. Preserve first-seen order in each group. */
    uint32_t prefix = take / 2, recent = (take + 3) / 4;
    uint32_t end = count - recent;
    uint32_t used = 0;
    for (uint32_t i = 0; i < prefix; ++i) slots[used++] = i;
    for (uint32_t i = end; i < count; ++i) slots[used++] = i;
    for (int repeat = 1; repeat >= 0 && used < take; --repeat) {
        for (uint32_t i = prefix; i < end && used < take; ++i)
            if ((records[i].frequency > 1) == repeat) slots[used++] = i;
    }
    return used;
}

static inline uint32_t nx_pso_resumed(const uint32_t *slots, uint32_t n,
                                      const uint8_t *done) {
    uint32_t restored = 0;
    for (uint32_t j = 0; j < n; ++j) {
        uint32_t i = slots[j];
        restored += (done[i / 8] >> (i % 8)) & 1;
    }
    return restored;
}

#endif
