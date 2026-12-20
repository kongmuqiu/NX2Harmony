/* Final screen composition only. The game still sees its original render
 * targets, camera, UI space, controller range and logical window. */
#pragma once
#include <stdint.h>
#include <limits.h>

enum { NX_SHOW_ALL = 0, NX_COVER = 1, NX_FILL = 2 };

static void nx_screen_rect(int mode, uint32_t ow, uint32_t oh, int32_t *cx, int32_t *cy,
                           uint32_t *w, uint32_t *h, int32_t *dx, int32_t *dy, int32_t *dw, int32_t *dh) {
    if ((mode != NX_COVER && mode != NX_FILL) || !ow || !oh || !*w || !*h ||
        *dw <= 0 || *dh <= 0 || *cx < 0 || *cy < 0 ||
        ow > 65535 || oh > 65535 || *w > 65535 || *h > 65535 ||
        *dw > 65535 || *dh > 65535 ||
        (uint32_t)*cx > INT32_MAX - *w || (uint32_t)*cy > INT32_MAX - *h) return;
    /* dw:dh is the image's intended display ratio after any native camera
     * adjustment. w:h may instead describe an anamorphic or post-AA image. */
    uint64_t x = (uint64_t)(uint32_t)*dw * oh;
    uint64_t y = (uint64_t)(uint32_t)*dh * ow;
    if (mode == NX_COVER) {
        if (x < y) {
            uint32_t span = (uint32_t)((*h * x + y / 2) / y);
            if (!span) span = 1;
            *cy += (int32_t)((*h - span) / 2);
            *h = span;
        } else if (x > y) {
            uint32_t span = (uint32_t)((*w * y + x / 2) / x);
            if (!span) span = 1;
            *cx += (int32_t)((*w - span) / 2);
            *w = span;
        }
    }
    *dx = 0;
    *dy = 0;
    *dw = (int32_t)ow;
    *dh = (int32_t)oh;
}
