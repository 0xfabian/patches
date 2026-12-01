/* Exercise the exact native command recorder and shader used by the title.
 * No SDL, loader ABI, guest code or proprietary assets required. */
#include <stdio.h>
#include <string.h>
#include "native_gpu.h"
struct vertex {float x,y,z;uint32_t color;float u,v;};
static bool draw(struct ng_queue *q,struct ng_image *target,bool indexed)
{
    const struct vertex verts[]={{-.8f,.8f,0,indexed?0xffffffffu:0xff0000ffu,.5f,.5f},{.8f,.8f,0,indexed?0xffffffffu:0xff0000ffu,.5f,.5f},{0,-.8f,0,indexed?0xffffffffu:0xff0000ffu,.5f,.5f}};
    struct ng_record *r=ng_record_create(0);if(!r)return false;
    struct ng_image *tex=NULL;
    struct ng_draw d={.target=target,.viewport={0,0,64,64,0,1},.scissor={0,0,64,64},.blend=2,.topology=4,.count=3,.instances=1,.mode=indexed?7:1,.stride=sizeof(struct vertex),.indexed=indexed,.index_format=57};
    bool ok=false;const float clear[]={0,0,0,1};
    if(!ng_clear(r,target,clear,0,NULL))goto out;
    d.vb=ng_upload(r,sizeof(verts));d.constants=ng_upload(r,128);if(!d.vb.va||!d.constants.va)goto out;
    memcpy(d.vb.cpu,verts,sizeof(verts));float *c=d.constants.cpu;
    if(indexed){
        c[0]=c[5]=c[10]=c[15]=c[16]=c[21]=c[26]=c[31]=1;
        const uint16_t ids[]={0,1,2};d.ib=ng_upload(r,sizeof(ids));if(!d.ib.va)goto out;memcpy(d.ib.cpu,ids,sizeof(ids));
        const unsigned char green[]={0,255,0,255,0,255,0,255,0,255,0,255,0,255,0,255};
        struct ng_image_desc desc={.address=123,.width=2,.height=2,.format=28,.levels=1,.layers=1,.samples=1};
        tex=ng_texture(r,&desc,green,sizeof(green),8);if(!tex)goto out;d.textures[0].image=tex;
    }else c[0]=c[1]=c[2]=c[3]=1;
    if(!ng_draw(r,&d)||!ng_record_close(r)||!ng_record_submit(q,r)||!ng_queue_idle(q))goto out;
    unsigned char rgba[4];if(!ng_test_pixel(q,target,32,32,rgba))goto out;
    unsigned ch=indexed?1:0;ok=rgba[ch]>=230&&rgba[1-ch]<=20&&rgba[2]<=20;
    printf("Native %s: center RGBA = %u %u %u %u (%s)\n",indexed?"indexed texture":"raw triangle",rgba[0],rgba[1],rgba[2],rgba[3],ok?"PASS":"FAIL");
out:ng_image_release(tex);ng_record_release(r);return ok;
}
int main(void)
{
    if(!ng_init(true))return 1;
    struct ng_queue *q=ng_queue_create(0);struct ng_image_desc desc={.width=64,.height=64,.format=28,.flags=1,.levels=1,.layers=1,.samples=1};
    struct ng_image *target=ng_image_create(&desc);bool ok=q&&target&&draw(q,target,false)&&draw(q,target,true);
    ng_image_release(target);ng_queue_destroy(q);return ok?0:1;
}
