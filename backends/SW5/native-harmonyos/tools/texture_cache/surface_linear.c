/* Offline helper for prepared BC sources. Use the same geometry implementation as the phone. */
#include <stdint.h>
#include <stddef.h>
#include "nvn/nvn_tex.h"
#include "tex/nvn_deswizzle.h"
#if defined(_WIN32)
#define API __declspec(dllexport)
#else
#define API
#endif
/* Validate all dimensions, lengths and mip positions before reading even a single block.
 * dst is concatenated layer-major, mip-major, compact per row. */
API int64_t linear_slices(const uint8_t *src, uint64_t size, uint32_t fmt, uint32_t w, uint32_t h, uint32_t layers,
                         uint32_t levels, uint32_t pkg, uint32_t depth, int sparse, const uint64_t *mips, uint8_t *dst, uint64_t cap) {
    if (!src || !dst || !mips || fmt < 0x41 || fmt > 0x50 || !w || w>16384 || !h || h>16384 ||
        !levels || levels>16 || !layers || layers>2048 || !depth || depth>2048 || (depth>1 && layers>1) || (pkg&15)>5 || (pkg>>4)>5 || size>0x40000000ULL) return -1;
    nvn_texdesc d={0};
    d.target=depth>1?2:(layers==1?1:4); d.flags=sparse?0x20:0; d.format=(int)fmt; d.width=w; d.height=h; d.depth=depth>1?depth:layers;
    d.levels=levels; d.samples=1; d.pkg_block_h=(int)pkg+1;
    nvn_texlayout layout={0};
    nvn_tex_layout(&d,&layout);
    uint64_t required=layout.size;
#ifdef TOTK_GAME_MKW
    if (sparse) required=nvn_tex_content_size(&d);
#else
    if (sparse) return -8;
#endif
    if (!required || required>size || layout.layers!=layers) return -2;
    if (layers>1 && layout.layer_size*layers!=size) return -3;
    uint64_t out=0;
    for (unsigned l=0;l<levels;l++) if (mips[l]!=nvn_tex_level_offset(&d,l)) return -4;
    for (unsigned a=0;a<layers;a++) for (unsigned l=0;l<levels;l++){
        uint32_t rb=0, rows=0, slices=0, bpb=0; uint64_t base=0; unsigned th=0,td=0;
        if(nvn_deswizzle_geom(&d,l,a,&rb,&rows,&slices,&base,&th,&td,&bpb) || !rb || !rows || slices!=((depth>>l)?(depth>>l):1u) ||
           base!=mips[l]+a*layout.layer_size || (bpb!=8 && bpb!=16)) return -5;
        uint64_t length=(uint64_t)rb*rows*slices;
        if(length>cap-out || base>size || length>size-base) return -6;
        if(nvn_deswizzle(&d,l,a,src,dst+out,rb)) return -7;
        out+=length;
    }
    return (int64_t)out;
}
