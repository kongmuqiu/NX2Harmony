/* Z-A positions a few nn::ui2d elements in projected world space. Width correction must
 * leave the horizontal world anchor unchanged. Match the paired NPC panels, centered
 * pointer and single text draw on the same target, not the entire ui2d shader family. */
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint64_t frame;
    uintptr_t target;
    unsigned stage;
    float lo, hi, anchor, pane_w, pane_h, vx, vw;
    float compact_y, compact_scale, panel_offset, pointer_offset;
} za_world_panel;

/* A group is valid for one ordered sequence on the same viewport only. Every unrelated
 * pane drops it. Width and height below are authored UI units, independent of image scale. */
static int za_world_anchor(za_world_panel *s, uint64_t frame, uintptr_t target, const char *vs, const char *fs,
                           float x0, float x1, float pw, float ph, float vx, float vw,
                           float left, float width, float scale, float *anchor) {
    unsigned prev=s->stage;
    s->stage=0;
    if (!vs || !fs || !target || !(vw>0 && width>0 && scale>0 && scale<1) || !isfinite(vx) ||
        !isfinite(vw) || !isfinite(left) || !isfinite(width)) return 0;
    if (frame!=s->frame || target!=s->target || vx!=s->vx || vw!=s->vw) prev=0;
    int pane=!strncmp(vs,"22cc0011",8);
    /* A projected speaker can be just inside the edge even when most
     * of the text quad lies outside it. Test the center separately below. */
    int quad=x0<x1 && x0>=-1.30f && x1<=1.30f;
    if (quad && pane && !strncmp(fs,"b90106d1",8) && pw>=96 && pw<=520 &&
        (fabsf(ph-108)<0.2f || fabsf(ph-72)<0.2f) && pw>ph &&
        x1-x0<0.62f && fabsf((x1-x0)*960.0f-pw)<2.0f) {
        float center=vx+(x0+x1+2)*0.25f*vw;
        float half=(x1-x0)*0.25f*vw*scale;
        if (half>=width*0.5f || center<left || center>left+width) return 0;
        float dest=fmaxf(left+half,fminf(center,left+width-half));
        float ax=center+(dest-center)/(1.0f-scale);
        if (!isfinite(ax)) return 0;
        *s=(za_world_panel){frame,target,1,x0,x1,ax,pw,ph,vx,vw,0,1,0,0};
    } else if (prev==1 && quad && pane && !strncmp(fs,"47c14f7d",8) &&
               fabsf(x0-s->lo)<0.0005f && fabsf(x1-s->hi)<0.0005f &&
               fabsf(pw-s->pane_w)<0.01f && fabsf(ph-s->pane_h)<0.01f) {
        s->stage=2;
    } else if (prev==2 && quad && !strncmp(vs,"ce7eacf8",8) && !strncmp(fs,"7f4356c2",8) &&
               fabsf(pw-24)<0.2f && fabsf(ph-12)<0.2f && fabsf(x0+x1-s->lo-s->hi)<0.003f) {
        s->stage=3;
    } else if (prev==3 && !strncmp(vs,"c7ee515f",8) && !strncmp(fs,"8a20741c",8)) {
        s->stage=0;
    } else return 0;
    *anchor=s->anchor;
    return 1;
}

/* In the top-left corner the district caption can extend below the
 * radar. Moving text down into the character's head is worse than using
 * the free space beside the radar. Move both panel layers and their text
 * together, keeping the tail as close to the speaker as the panel permits. */
static void za_fit_radar(za_world_panel *s, float ndc_top, float vy, float vh,
                         float left, float top, float width, float height, float scale) {
    if (s->stage!=1 || !(height>0 && width>0 && vh>0 && scale>0 && scale<1) ||
        !isfinite(ndc_top) || !isfinite(height) || !isfinite(width)) return;
    float y=vy+(1-ndc_top)*0.5f*vh;
    float t=(y-top)/height;
    if (!(t>=0.09f && t<0.342f)) return;
    float orig=s->vx+(s->lo+s->hi+2)*0.25f*s->vw;
    float center=(s->anchor+(orig-s->anchor)*scale-left)/width;
    float half=(s->hi-s->lo)*0.25f*s->vw*scale/width;
    float edge=0.5f-0.324f*scale;
    float wrap=edge+half-center;
    if (!(wrap>0) || center+half<0) return;
    float blend=fminf(1,wrap/0.044f)*fminf(1,(0.342f-t)/0.052f);
    if (!(blend>0.001f)) return;
    /* On a wide phone a small panel can fit on the near side too. Compare
     * the distances from the attachment point and keep a legible minimum.
     * The tail can slide along the lower edge without detaching from it. */
    float near_edge=0.5f-0.478f*scale;
    float room=near_edge-0.006f;
    float near_scale=fminf(0.82f,room/(2*half));
    int use_left=near_scale>=0.62f && center<(near_edge+edge)*0.5f;
    float compact=use_left ? near_scale : 0.82f;
    s->compact_scale=1-(1-compact)*blend;
    s->compact_y=y;
    /* The map disc extends into the left margin. A narrow left-hand
     * panel belongs below it and beside the district name. */
    if (use_left && t<0.286f && s->compact_scale<1)
        s->compact_y += (0.286f-t)*height*blend/(1-s->compact_scale);
    float slim=half*s->compact_scale;
    float desired=use_left ? fmaxf(slim+0.006f,near_edge-slim) : fminf(1-slim,edge+slim);
    /* If the original projected quad was clipped, its width correction
     * already moved its center. Recompute the pivot for the compact size. */
    float natural=(s->anchor+(orig-s->anchor)*scale*s->compact_scale-left)/width;
    float placed=center+(desired-center)*blend;
    float delta=placed-natural;
    float slide=fmaxf(0,slim-fminf(0.012f,slim*0.35f));
    float speaker=(orig-left)/width;
    float tail=fmaxf(placed-slide,fminf(placed+slide,speaker))-natural;
    s->panel_offset=delta*width;
    s->pointer_offset=tail*width;
}
static float za_panel_pivot(const za_world_panel *s, float scale, float anchor) {
    float x=s->stage==3 ? s->pointer_offset : s->panel_offset;
    if (x!=0 && scale>0 && scale<1) return anchor+x/(1-scale);
    return anchor;
}
