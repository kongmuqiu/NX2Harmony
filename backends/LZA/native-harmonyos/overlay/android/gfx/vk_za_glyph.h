/* Fixed-size R8 interface atlas. Work in full-width bands so each copy starts at
 * a naturally aligned byte offset. No Vulkan types or game data are needed here. */
#pragma once
#include <stdint.h>
#include <string.h>

enum {
    ZA_GLYPH_W = 2048, ZA_GLYPH_H = 2048, ZA_GLYPH_ROWS = 16,
    ZA_GLYPH_BYTES = ZA_GLYPH_W * ZA_GLYPH_H,
    ZA_GLYPH_BAND = ZA_GLYPH_W * ZA_GLYPH_ROWS,
    ZA_GLYPH_BANDS = ZA_GLYPH_H / ZA_GLYPH_ROWS,
    ZA_GLYPH_RUNS = 16
};
typedef struct { unsigned y, rows; } za_glyph_span;
typedef struct {
    unsigned count, bytes;
    za_glyph_span spans[ZA_GLYPH_RUNS];
} za_glyph_plan;

static inline void za_glyph_full(za_glyph_plan *p) {
    p->count = 1;
    p->bytes = ZA_GLYPH_BYTES;
    p->spans[0] = (za_glyph_span){0, ZA_GLYPH_H};
}
static inline int za_glyph_compare(za_glyph_plan *p, const uint8_t *prev, const uint8_t *next) {
    p->count = p->bytes = 0;
    for (unsigned i = 0; i < ZA_GLYPH_BANDS; i++) {
        unsigned off = i * ZA_GLYPH_BAND, y = i * ZA_GLYPH_ROWS;
        if (!memcmp(prev + off, next + off, ZA_GLYPH_BAND)) continue;
        za_glyph_span *last = p->count ? &p->spans[p->count - 1] : NULL;
        if (last && last->y + last->rows == y) last->rows += ZA_GLYPH_ROWS;
        else if (p->count < ZA_GLYPH_RUNS) p->spans[p->count++] = (za_glyph_span){y, ZA_GLYPH_ROWS};
        else { za_glyph_full(p); return 1; }
        p->bytes += ZA_GLYPH_BAND;
    }
    return p->count != 0;
}
/* Use the same captured bytes for the next comparison and the immutable upload.
 * Read the guest once per span. Never read back a write-combined staging buffer. */
static inline void za_glyph_stage(const za_glyph_plan *p, uint8_t *prev, const uint8_t *next, uint8_t *staging) {
    for (unsigned i = 0; i < p->count; i++) {
        unsigned off = p->spans[i].y * ZA_GLYPH_W, n = p->spans[i].rows * ZA_GLYPH_W;
        memcpy(prev + off, next + off, n);
        memcpy(staging, prev + off, n);
        staging += n;
    }
}
