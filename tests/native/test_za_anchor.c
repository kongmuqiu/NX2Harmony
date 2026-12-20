#include "vk_za_anchor.h"
#include <assert.h>
#include <stdio.h>
static float anchor;
static za_world_panel s;
static float k;
static int pane(int step,unsigned frame,int cookie,float center,float w,float h) {
    float radius=w/1920.f;
    const char *v[]={"22cc0011","22cc0011","ce7eacf8","c7ee515f","c7ee515f"};
    const char *f[]={"b90106d1","47c14f7d","7f4356c2","8a20741c","deadbeef"};
    return za_world_anchor(&s,frame,cookie,v[step],f[step],center-radius,center+radius,w,h,0,1280,0,1280,k,&anchor);
}
int main(void){
    k=(16.f/9.f)/(2848.f/1320.f);
    assert(pane(0,1,1,-.72f,204,108));
    za_fit_radar(&s,.64f,0,720,0,0,1280,720,k);
    assert(s.compact_scale>=.81f && s.compact_scale<.85f && isfinite(s.compact_y));
    const float cx=anchor, sx=k*s.compact_scale;
    const float moved=za_panel_pivot(&s,sx,anchor);
    const float drawn=moved+(cx-moved)*sx;
    const float half=.5f*204*1280/1920*sx;
    assert(drawn-half>0 && (drawn+half)/1280 <= .5f-.4779f*k);
    assert(fabsf(s.compact_y+(.18f*720-s.compact_y)*s.compact_scale-.286f*720)<.001f);
    assert(pane(1,1,1,-.72f,204,108) && za_panel_pivot(&s,sx,anchor)==moved);
    assert(pane(2,1,1,-.72f,24,12));
    float tip=za_panel_pivot(&s,sx,anchor);
    float tail=tip+(cx-tip)*sx;
    assert(tail<drawn+half && tail>drawn && fabsf(tail-cx)<.06f*1280);
    assert(pane(3,1,1,0,0,0) && za_panel_pivot(&s,sx,anchor)==moved);
    /* The actor is 1.5 percent from the edge. The bubble is partially
       outside the 16:9 source, yet the complete label must remain visible. */
    assert(pane(0,8,1,-.97f,356,108));
    za_fit_radar(&s,.58f,0,720,0,0,1280,720,k);
    float clipped_scale=k*s.compact_scale;
    float cp=za_panel_pivot(&s,clipped_scale,anchor);
    float adjusted=cp+(.015f*1280-cp)*clipped_scale;
    float radius_clip=178.f*1280/1920*clipped_scale;
    assert(adjusted-radius_clip>0 && adjusted+radius_clip<.11f*1280);
    assert(fabsf(s.compact_y+(.21f*720-s.compact_y)*s.compact_scale-.286f*720)<.001f);
    assert(pane(1,8,1,-.97f,356,108));
    assert(pane(2,8,1,-.97f,24,12));
    float arrow=za_panel_pivot(&s,clipped_scale,anchor);
    float point=arrow+(.015f*1280-arrow)*clipped_scale;
    assert(point>adjusted-radius_clip && point<adjusted+radius_clip);
    assert(fabsf(point-.015f*1280)<.022f*1280);
    assert(pane(3,8,1,0,0,0));
    assert(!pane(0,8,1,-1.05f,356,108));
    assert(pane(0,4,1,-.54f,356,108));
    za_fit_radar(&s,.64f,0,720,0,0,1280,720,k);
    float s2=k*s.compact_scale, side=za_panel_pivot(&s,s2,anchor);
    assert((side+(anchor-side)*s2-178*1280/1920.f*s2)/1280>=.5f-.3241f*k);
    assert(pane(0,2,1,.62f,204,108));
    za_fit_radar(&s,.64f,0,720,0,0,1280,720,k);
    assert(s.compact_scale==1.f);
    assert(pane(0,3,1,-.72f,204,108));
    za_fit_radar(&s,NAN,0,720,0,0,1280,720,k);
    assert(s.compact_scale==1.f);
    za_fit_radar(&s,-.64f,0,720,0,0,1280,720,k);
    assert(s.compact_scale==1.f);
    for(int j=-7;j<=7;j++){
        float x=.11f*j;
        assert(pane(0,j,1,x,204,108));
        float a=(x+1)*640;
        assert(fabsf(anchor-a)<.001f);
        assert(pane(1,j,1,x,204,108));assert(fabsf(anchor-a)<.001f);
        assert(pane(2,j,1,x,24,12));assert(fabsf(anchor-a)<.001f);
        assert(pane(3,j,1,0,0,0));assert(fabsf(anchor-a)<.001f);
        assert(!pane(3,j,1,0,0,0));
    }
    assert(!pane(0,1,1,0,576,114)); assert(!pane(0,1,1,0,114,114));
    assert(!pane(0,1,1,0,98,98)); assert(!pane(0,1,1,0,636,72));
    assert(pane(0,1,1,.6f,356,108)); assert(!pane(1,2,1,.6f,356,108));
    assert(pane(0,1,1,.6f,356,108)); assert(!pane(1,1,2,.6f,356,108));
    assert(pane(0,1,1,.6f,356,108)); assert(!pane(1,1,1,.63f,356,108));
    assert(pane(0,1,1,.6f,356,108)); assert(!pane(4,1,1,.6f,356,108)); assert(!pane(3,1,1,0,0,0));
    assert(!pane(0,1,1,NAN,204,108));assert(!pane(0,1,1,.5f,204,NAN));
    float x=.94f, radius=204/1920.f;
    assert(pane(0,13,1,x,204,108));
    assert(fabsf(anchor+((x+radius+1)*640-anchor)*k-1280)<0.005f);
    k=1.f;assert(!pane(0,13,1,x,204,108));
    puts("world panel sequence and interruption tests passed");
}
