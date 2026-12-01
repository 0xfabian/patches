/* Standalone test: no loader, guest executable, SDL or game data required. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu_backend.h"

static bool check_frame(struct ui_debug_frame *f, unsigned channel)
{
    struct gpu_frame_pixels p={0};
    if(!guest_gpu_render_frame(f,64,64,&p)) {
        fputs("GPU smoke: native frame submission failed\n",stderr);return false;
    }
    const unsigned char *center=p.pixels+((size_t)(p.height/2)*p.width+p.width/2)*4;
    unsigned char rgba[4];memcpy(rgba,center,4);
    bool ok=rgba[channel]>=230&&rgba[(channel+1)%3]<=20&&rgba[(channel+2)%3]<=20;
    printf("GPU smoke: center RGBA = %u %u %u %u (%s)\n",rgba[0],rgba[1],rgba[2],rgba[3],ok?"PASS":"FAIL");
    free(p.pixels);return ok;
}
int main(void)
{
    struct ui_debug_vertex v[3]={0};
    const float xy[3][2]={{0.1f,0.1f},{0.9f,0.1f},{0.5f,0.9f}};
    for(unsigned i=0;i<3;i++)v[i]=(struct ui_debug_vertex){.x=xy[i][0],.y=xy[i][1],.r=1,.a=1,.coverage=1,.opacity=1,.target=1,.target_width=64,.target_height=64,.blend=2,.mode=UI_DEBUG_SOLID};
    v[0].draw_start=true;
    struct ui_debug_frame f={.vertices=v,.count=3,.present_address=1};
    if(!check_frame(&f,0))return 1;
    struct ui_debug_image *im=calloc(1,sizeof(*im)+16);if(!im)return 1;
    atomic_init(&im->refs,1);im->width=im->height=2;
    for(unsigned i=0;i<4;i++){im->pixels[i*4+1]=255;im->pixels[i*4+3]=255;}
    for(unsigned i=0;i<3;i++){
        v[i].r=v[i].g=v[i].b=v[i].a=1;v[i].mode=UI_DEBUG_SHADER_MODULATE;v[i].u=v[i].v=0.5f;v[i].image=im;
        v[i].gpu_indexed=true;v[i].gpu_index=(uint16_t)i;v[i].gpu_transform=true;
        v[i].guest_xy[0]=2*xy[i][0]-1;v[i].guest_xy[1]=1-2*xy[i][1];
        v[i].position_rows[0]=1;v[i].position_rows[5]=1;v[i].gpu_viewport[2]=v[i].gpu_viewport[3]=1;
    }
    bool ok=check_frame(&f,1);ui_debug_image_release(im);
    return ok?0:1;
}
