/* Check reconstruction as a consumer sees it, including bytes outside updated spans. */
#include "vk_za_glyph.h"
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

static uint8_t source[ZA_GLYPH_BYTES], previous[ZA_GLYPH_BYTES], image[ZA_GLYPH_BYTES];
static uint8_t captured[ZA_GLYPH_BYTES], upload[ZA_GLYPH_BYTES+32];
static za_glyph_plan p;
static void replay(void) {
    assert(p.count && p.count <= ZA_GLYPH_RUNS && p.bytes<=ZA_GLYPH_BYTES);
    memcpy(captured,source,sizeof source);
    memset(upload+p.bytes,0x8b,32);
    za_glyph_stage(&p,previous,source,upload);
    /* Another submission immediately changes the first and last bytes. */
    source[0]^=5;source[sizeof source-1]^=19;
    assert(!memcmp(captured,previous,sizeof source));
    unsigned seen=0,end=0;
    for(unsigned i=0;i<p.count;i++){
        unsigned y=p.spans[i].y,n=p.spans[i].rows;
        assert(y%ZA_GLYPH_ROWS==0 && n && n%ZA_GLYPH_ROWS==0);
        assert((!i||y>end) && y+n<=ZA_GLYPH_H && !(seen%16));
        memcpy(image+y*ZA_GLYPH_W,upload+seen,n*ZA_GLYPH_W);
        seen+=n*ZA_GLYPH_W;
        end=y+n;
    }
    assert(seen==p.bytes && !memcmp(image,captured,sizeof image));
    for(unsigned i=0;i<32;i++)assert(upload[p.bytes+i]==0x8b);
    memcpy(source,captured,sizeof source);
    assert(!za_glyph_compare(&p,previous,source) && !p.bytes);
}
int main(void){
    za_glyph_full(&p);replay();
    for(unsigned i=0;i<ZA_GLYPH_BANDS;i++){
        source[i*ZA_GLYPH_BAND]^=1;
        source[(i+1)*ZA_GLYPH_BAND-1]^=0xff;
        assert(za_glyph_compare(&p,previous,source)&&p.count==1&&p.bytes==ZA_GLYPH_BAND);
        assert(p.spans[0].y==i*ZA_GLYPH_ROWS);
        replay();
    }
    source[1]^=1;source[ZA_GLYPH_BAND+1]^=2;source[ZA_GLYPH_BYTES-1]^=3;
    assert(za_glyph_compare(&p,previous,source)&&p.count==2&&p.bytes==3*ZA_GLYPH_BAND);
    replay();
    for(unsigned i=0;i<=ZA_GLYPH_RUNS;i++)source[2*i*ZA_GLYPH_BAND]^=9;
    assert(za_glyph_compare(&p,previous,source)&&p.count==1&&p.bytes==ZA_GLYPH_BYTES);
    replay();
    uint32_t seed=53;
    for(unsigned i=0;i<114;i++){
        for(unsigned j=0;j<=i%23;j++){
            seed=1664525u*seed+1013904223u;
            source[seed%ZA_GLYPH_BYTES]^=121;
        }
        assert(za_glyph_compare(&p,previous,source));replay();
    }
    puts("Z-A glyph rows: exact pixel replay, band boundaries, immutable copies and full fallback passed");
    return 0;
}
