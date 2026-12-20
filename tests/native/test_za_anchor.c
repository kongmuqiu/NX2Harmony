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
    assert(s.compact_scale>.69f && s.compact_scale<.82f && isfinite(s.compact_y));
    assert(fabsf((s.compact_y+(.18f*720-s.compact_y)*s.compact_scale)/720-.342f)<.001f);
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
