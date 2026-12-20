/* Image-space coverage with centered crops and arbitrary preexisting offsets. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include "vk_screen_fit.h"

static void trial(uint32_t target_w, uint32_t target_h, uint32_t input_w, uint32_t input_h,
                  int32_t fit_w, int32_t fit_h, int policy) {
    int32_t sx = 11, sy = 17, x = ((int)target_w-fit_w)/2, y = ((int)target_h-fit_h)/2;
    int32_t dw = fit_w, dh = fit_h;
    uint32_t w = input_w, h = input_h;
    nx_screen_rect(policy,target_w,target_h,&sx,&sy,&w,&h,&x,&y,&dw,&dh);
    assert(sx >= 11 && sy >= 17 && w && h && sx+w <= input_w+11 && sy+h <= input_h+17);
    assert((int)input_w-(int)w-2*(sx-11) <= 1 && (int)input_h-(int)h-2*(sy-17) <= 1);
    if (policy == NX_COVER || policy == NX_FILL) {
        assert(x == 0 && y == 0 && dw == (int32_t)target_w && dh == (int32_t)target_h);
        if (policy == NX_COVER) {
            double a = (double)fit_w * target_h, b = (double)fit_h * target_w;
            if (a < b) assert(w==input_w && fabs((double)input_h*a/b-h)<=.51);
            else assert(h==input_h && fabs((double)input_w*b/a-w)<=.51);
        } else assert(w==input_w && h==input_h);
    } else {
        assert(sx==11 && sy==17 && w==input_w && h==input_h);
        assert(x==((int)target_w-fit_w)/2 && y==((int)target_h-fit_h)/2 && dw==fit_w && dh==fit_h);
    }
}
int main(void) {
    for (int mode=-1;mode<4;mode++) {
        trial(2848,1320,1280,720,2347,1320,mode);
        trial(2848,1320,1280,720,2848,1320,mode);
        trial(1920,1080,1920,1080,1920,1080,mode);
        trial(1824,1920,854,480,1824,1026,mode);
        trial(1281,723,960,540,1281,720,mode);
        trial(2347,1320,2347,1320,2347,1320,mode);
        for (int i=0;i<1000;i++) trial(1600+i,900,1280,720,1600,900,mode);
    }
    puts("Fit, cover and fill preserve boundaries, aspect policy and source offsets.");
}
