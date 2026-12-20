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
    float compact_y, compact_scale;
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
    int quad=x0<x1 && x0>=-1.08f && x1<=1.08f;
    if (quad && pane && !strncmp(fs,"b90106d1",8) && pw>=96 && pw<=520 &&
        (fabsf(ph-108)<0.2f || fabsf(ph-72)<0.2f) && pw>ph &&
        x1-x0<0.62f && fabsf((x1-x0)*960.0f-pw)<2.0f) {
        float center=vx+(x0+x1+2)*0.25f*vw;
        float half=(x1-x0)*0.25f*vw*scale;
        if (half>=width*0.5f || center<left || center>left+width) return 0;
        float dest=fmaxf(left+half,fminf(center,left+width-half));
        float ax=center+(dest-center)/(1.0f-scale);
        if (!isfinite(ax)) return 0;
        *s=(za_world_panel){frame,target,1,x0,x1,ax,pw,ph,vx,vw,0,1};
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

/* Leave the radar's lower edge clear when a city bubble enters the top left.
 * The same pivot and scale apply to both panel layers, its tail and glyphs.
 * Fade the change over an approach margin, keeping the bubble centered on its NPC. */
static void za_fit_radar(za_world_panel *s, float ndc_top, float vy, float vh,
                         float left, float top, float width, float height, float scale) {
    if (s->stage!=1 || !(height>0 && width>0 && vh>0) || !isfinite(ndc_top)) return;
    float y=vy+(1-ndc_top)*0.5f*vh;
    float t=(y-top)/height;
    float orig=s->vx+(s->lo+s->hi+2)*0.25f*s->vw;
    float center=s->anchor+(orig-s->anchor)*scale;
    float edge=(center-left-(s->hi-s->lo)*0.25f*s->vw*scale)/width;
    float approach=fmaxf(0,fminf(1,(0.5f-0.30f*scale-edge)/0.045f));
    /* The location caption can extend below the radar for a few seconds
     * after a district transition. Reserve that row too. Cap the reduction
     * so the text stays legible, using the remaining correction as a shift. */
    float space=fmaxf(0,fminf(0.164f,0.342f-t))*approach;
    if (!(space>0.0002f) || t<0.09f || !isfinite(space)) return;
    float shrink=fminf(0.290f,2.2f*space);
    s->compact_scale=1.0f-shrink;
    s->compact_y=y+height*space/shrink;
}
