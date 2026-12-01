/* Native translation of known guest bindings. This file is included only by
 * d3d12_xs.c after the guest object layouts and shader classifier. */
static pthread_mutex_t native_resources_lock = PTHREAD_MUTEX_INITIALIZER;
static struct xbox_resource *native_resources;

static void native_resource_register(struct xbox_resource *r)
{
    pthread_mutex_lock(&native_resources_lock);
    r->native_next = native_resources;
    native_resources = r;
    pthread_mutex_unlock(&native_resources_lock);
}
static void native_resource_unregister(struct xbox_resource *r)
{
    pthread_mutex_lock(&native_resources_lock);
    struct xbox_resource **p = &native_resources;
    while (*p && *p != r) p = &(*p)->native_next;
    if (*p) *p = r->native_next;
    struct ng_image *im = r->native;
    r->native = NULL;
    pthread_mutex_unlock(&native_resources_lock);
    ng_image_release(im);
}
static struct ng_image *native_image_get(struct xbox_device *dev, uint64_t va)
{
    struct ng_image *im = NULL;
    if (!va) return NULL;
    pthread_mutex_lock(&native_resources_lock);
    for (struct xbox_resource *r = native_resources; r; r = r->native_next) {
        if (r->base.parent != &dev->base || r->gpu_address != va ||
            r->desc.dimension != 3 || !(r->desc.flags & 3) ||
            r->desc.depth_or_array_size != 1 || r->desc.width > 16384) continue;
        if (!r->native) {
            struct ng_image_desc d = {.address=va,.width=(uint32_t)r->desc.width,
                .height=r->desc.height,.format=r->desc.format,.flags=r->desc.flags&7,
                .levels=r->desc.mip_levels,.layers=1,.samples=r->desc.sample_count};
            /* Typeless allocations are not directly usable as typed RTVs/DSVs.
             * These common pairs cover the observed display/depth surfaces. */
            if (d.format==27) d.format=28;
            if (d.format==90) d.format=87;
            if (d.flags&2) { if(d.format==39)d.format=40; if(d.format==44)d.format=45; if(d.format==53)d.format=55; }
            r->native=ng_image_create(&d);
        }
        im=r->native;ng_image_retain(im);break;
    }
    pthread_mutex_unlock(&native_resources_lock);
    return im;
}
static bool native_guest_read(void *ctx,uint64_t va,void *dst,size_t n)
{
    pthread_mutex_lock(&page_mapping_lock);
    bool ok=gpu_memory_transfer_locked(ctx,va,dst,n,false);
    pthread_mutex_unlock(&page_mapping_lock);
    return ok;
}
static void native_skip(unsigned shader,const char *why)
{
    static atomic_uint counts[12];
    if(shader>=12)shader=0;
    unsigned n=atomic_fetch_add_explicit(&counts[shader],1,memory_order_relaxed)+1;
    if(n<=4||!(n&(n-1)))fprintf(stderr,"[native] unsupported draw shader=%u: %s (%u)\n",shader,why,n);
}
static bool native_cb_desc(struct xbox_device *dev,uint64_t table,unsigned offset,uint64_t *va,size_t *size)
{
    uint32_t d[4];if(!table||table>UINT64_MAX-offset||
        (!page_mapping_read(d,table+offset,sizeof(d)) &&
         !native_guest_read(dev,table+offset,d,sizeof(d))))return false;
    *va=(uint64_t)d[0]|((uint64_t)(d[1]&0xffffu)<<32);
    unsigned stride=(d[1]>>16)&0x3fff;
    *size=(size_t)d[2]*(stride?stride:1);
    return *va!=0;
}
static bool native_cb_part(struct ng_record *r,struct xbox_device *dev,uint64_t table,unsigned offset,size_t src_offset,void *dst,size_t n,bool identity)
{
    uint64_t va;size_t bytes;
    if(!native_cb_desc(dev,table,offset,&va,&bytes)) {
        if(!identity||n!=64)return false;
        float m[16]={0};for(unsigned i=0;i<4;i++)m[i*5]=1;memcpy(dst,m,64);return true;
    }
    /* The native buffer descriptor is sometimes a formatted view, so use
     * the known shader accesses rather than guessing an unverified range. */
    if(va>UINT64_MAX-src_offset)return false;
    return ng_upload_read_later(r,dev,native_guest_read,va+src_offset,dst,n);
}
static bool native_format(unsigned code,unsigned *dx,unsigned *b,unsigned *channels,bool *bc)
{
    *bc=false;
    switch(code){
    case 1:*dx=61;*b=1;*channels=1;return true;
    case 8:*dx=56;*b=2;*channels=1;return true;
    case 14:*dx=49;*b=2;*channels=2;return true;
    case 22:*dx=41;*b=4;*channels=1;return true;
    case 29:*dx=34;*b=4;*channels=2;return true;
    case 56:*dx=28;*b=4;*channels=4;return true;
    case 64:*dx=16;*b=8;*channels=2;return true;
    case 71:*dx=10;*b=8;*channels=4;return true;
    case 77:*dx=2;*b=16;*channels=4;return true;
    case 130:*dx=29;*b=4;*channels=4;return true;
    case 169:case 170:case 171:case 172:case 173:case 174:
        *dx=71+3*((code-169)/2)+((code-169)%2);*b=code<=170?8:16;*channels=4;*bc=true;return true;
    case 175:*dx=80;*b=8;*channels=1;*bc=true;return true;
    case 177:*dx=83;*b=16;*channels=2;*bc=true;return true;
    default:return false;
    }
}
static struct ng_sample native_texture(struct ng_record *r,struct xbox_device *dev,uint64_t table,unsigned offset,bool dynamic)
{
    struct ng_sample out={0};uint32_t d[8];
    if(!table || table>UINT64_MAX-offset ||
       (!page_mapping_read(d,table+offset,sizeof(d)) &&
        !native_guest_read(dev,table+offset,d,sizeof(d))))return out;
    uint64_t va=((uint64_t)(d[1]&255)<<40)|((uint64_t)d[0]<<8);
    if(!va||(d[3]>>28)!=9)return out;
    unsigned first=(d[3]>>12)&15, mode_tag=(d[3]>>20)&31;
    unsigned map=0x1000;
    bool valid_map=true;
    for(unsigned i=0;i<4;i++){
        unsigned sel=(d[3]>>(3*i))&7;
        if(sel==2||sel==3){valid_map=false;break;}
        map|=(sel<2?sel+4:sel-4)<<(3*i);
    }
    /* Resolve GPU-produced images before checking CPU texture layout bits.
     * A private RT descriptor must never fall back to reading stale RAM. */
    if(!first && (out.image=native_image_get(dev,va))) {
        out.mapping=valid_map?map:0x1688u;
        if(mode_tag==31 && d[7]==NATIVE_RT_SRV_TAG)out.mapping=d[6];
        return out;
    }
    if(mode_tag==31 || d[7]==NATIVE_RT_SRV_TAG ||
       !(d[2]&0x80000000u) || !valid_map)return out;
    out.mapping=map;
    unsigned dx,b,ch;bool bc;
    if(!native_format((d[1]>>20)&511,&dx,&b,&ch,&bc))return out;
    unsigned w=(((d[2]&0x3fff)<<2)|(d[1]>>30))+1,h=((d[2]>>14)&0x3fff)+1;
    unsigned pitch=(d[4]&0x1fff)+1,mode=(d[3]>>20)&31,levels=((d[5]>>4)&15)+1;
    if(w>8192||h>8192||first>=levels||(mode!=0&&mode!=2&&mode!=5)||(!mode&&(bc||first||levels!=1))||(mode==5&&levels!=1))return out;
    static const unsigned tw[2][5]={{16,16,8,8,4},{64,64,32,32,16}},th[2][5]={{16,8,8,4,4},{64,32,32,16,16}};
    unsigned t=mode==5,bits=(unsigned)__builtin_ctz(b),tile_w=tw[t][bits],tile_h=th[t][bits],tile_bytes=t?4096:256;
    uint64_t skip=0;unsigned sw=w,sh=h,mw=w,mh=h;
    if(mode)for(unsigned m=0;m<levels;m++){
        unsigned ew=bc?(mw+3)/4:mw,eh=bc?(mh+3)/4:mh;
        if(m==first){sw=mw;sh=mh;}if(m>first)skip+=(uint64_t)((ew+tile_w-1)/tile_w)*((eh+tile_h-1)/tile_h)*tile_bytes;
        mw=(mw+1)/2;mh=(mh+1)/2;
    }
    w>>=first;h>>=first;if(!w)w=1;if(!h)h=1;
    struct ng_image_desc desc={.address=va+skip,.width=w,.height=h,.format=dx,.levels=1,.layers=1,.samples=1};
    unsigned ew=bc?(w+3)/4:w,eh=bc?(h+3)/4:h;
    size_t row=(size_t)ew*b,n=row*eh;
    if(!n||n>128u*1024u*1024u||skip>UINT64_MAX-va)return out;
    if(!mode){
        if(pitch<w||(d[4]&~0x1fffu))return out;
        size_t source_pitch=(size_t)pitch*b;
        if(source_pitch*h>128u*1024u*1024u)return out;
        if(dynamic){out.image=ng_dynamic_texture(r,&desc,dev,native_guest_read,va,source_pitch);return out;}
        unsigned char *raw=malloc(source_pitch*h);if(!raw)return out;
        if(native_guest_read(dev,va,raw,source_pitch*h))out.image=ng_texture(r,&desc,raw,source_pitch*h,source_pitch);
        free(raw);return out;
    }
    /* Xbox tiling conversion only: retain native compressed blocks, no CPU
     * color decoding, vertex transforms, rasterization, or image composition. */
    unsigned storage_w=bc?(sw+3)/4:sw,storage_h=bc?(sh+3)/4:sh;
    size_t columns=(storage_w+tile_w-1)/tile_w;
    size_t raw_n=columns*((storage_h+tile_h-1)/tile_h)*tile_bytes;
    if(!raw_n||raw_n>128u*1024u*1024u)return out;
    unsigned char *raw=malloc(raw_n),*linear=malloc(n);
    if(raw&&linear&&native_guest_read(dev,va+skip,raw,raw_n)){
        bool ok=true;
        for(unsigned y=0;y<eh&&ok;y++)for(unsigned x=0;x<ew;x++){
            size_t pos=((size_t)(y/tile_h)*columns+x/tile_w)*tile_bytes+ui_tile_offset(mode,b,true,x,y);
            if(pos>raw_n-b){ok=false;break;}
            memcpy(linear+(size_t)y*row+(size_t)x*b,raw+pos,b);
        }
        if(ok)out.image=ng_texture(r,&desc,linear,n,row);
    }
    free(raw);free(linear);return out;
}
static struct ng_image *native_view_image(struct xbox_device *dev,uintptr_t handle,bool depth)
{
    if(!handle)return NULL;
    if(depth){struct software_dsv d;if(!native_guest_read(dev,handle,&d,sizeof(d))||d.dimension!=3||d.data[0])return NULL;return native_image_get(dev,d.resource_address);}
    struct software_rtv v;if(!native_guest_read(dev,handle,&v,sizeof(v))||v.dimension!=4||v.mip||v.plane)return NULL;
    return native_image_get(dev,v.resource_address);
}
static void native_clear_guest(struct xbox_command_list *l,uintptr_t handle,const float *c,uint32_t n,const struct d3d12_rect *rects)
{
    if(n&&!rects)return;
    struct xbox_device *dev=(void *)l->base.parent;struct ng_image *im=native_view_image(dev,handle,false);
    if(im){struct ng_record *r=native_record(l);if(r&&!ng_clear(r,im,c,n,(const struct ng_rect *)rects))l->native_error=true;ng_image_release(im);}
}
static void native_clear_depth_guest(struct xbox_command_list *l,uintptr_t handle,uint32_t flags,float depth,uint8_t stencil,uint32_t n,const struct d3d12_rect *rects)
{
    struct xbox_device *dev=(void *)l->base.parent;struct ng_image *im=native_view_image(dev,handle,true);
    if(im){struct ng_record *r=native_record(l);if(r&&!ng_clear_depth(r,im,flags,depth,stencil,n,(const struct ng_rect *)rects))l->native_error=true;ng_image_release(im);}
}
static void native_draw_guest(struct xbox_command_list *l,bool indexed,uint32_t count,uint32_t instances,uint32_t first,int32_t base,uint32_t first_instance)
{
    enum ui_cpu_shader_id shader=ui_cpu_identify(l->pipeline_state);
    const struct discovery_graphics_state *g=&l->graphics;
    const struct discovery_buffer_view *vb=&g->vertex_buffers[0],*ib=&g->index_buffer;
    const struct discovery_root_binding *binding=&g->graphics[0];
    struct xbox_device *dev=(void *)l->base.parent;
    const char *why="untranslated shader";
    struct ng_draw d={.mode=(unsigned)shader,.blend=ui_pipeline_blend(l->pipeline_state),.topology=l->primitive_topology,.stride=vb->stride_or_format,.indexed=indexed,.count=count,.instances=instances,.first=first,.first_instance=first_instance,.base=base,.index_format=ib->stride_or_format};
    if(!count||!instances||l->closed||l->desc.type!=0)return;
    if(!shader)goto out;
    if(g->render_target_count>1){why="multiple render targets not yet translated";goto out;}
    why="render target or viewport";
    if(!g->render_target_count||!g->viewport_count)goto out;
    d.target=native_view_image(dev,g->render_targets[0],false);if(!d.target)goto out;
    const struct discovery_viewport *vp=&g->viewports[0];
    if(!isfinite(vp->x)||!isfinite(vp->y)||!isfinite(vp->min_depth)||!isfinite(vp->max_depth)||!isfinite(vp->width)||!isfinite(vp->height)||vp->width<1||vp->height<1||vp->width>16384||vp->height>16384)goto out;
    d.viewport=(struct ng_viewport){vp->x,vp->y,vp->width,vp->height,vp->min_depth,vp->max_depth};
    d.scissor=(struct ng_rect){0,0,(int32_t)ceilf(vp->x+vp->width),(int32_t)ceilf(vp->y+vp->height)};
    if(g->scissor_count)memcpy(&d.scissor,g->scissors,sizeof(d.scissor));
    why="unsupported topology or input layout";
    if(d.topology==17&&!indexed&&count==3){d.rect=true;d.topology=5;}
    if(d.topology<1||d.topology>5)goto out;
    if(indexed){unsigned b=ib->stride_or_format==57?2:ib->stride_or_format==42?4:0;if(!g->has_index_buffer||!b||(uint64_t)first+count>ib->size/b)goto out;}
    unsigned stride=shader==UI_CPU_VECTOR_BATCHED||shader==UI_CPU_VECTOR_SINGLE?16:shader==UI_CPU_TEXTURE_ALPHA?20:shader==UI_CPU_TEXTURE_RGBA||shader==UI_CPU_TEXTURE_DITHER?12:24;
    if(shader!=UI_CPU_STREAM_CLEAR&&(vb->stride_or_format!=stride||!vb->size||vb->size>64u*1024u*1024u||(!indexed&&(uint64_t)first+count>vb->size/stride)))goto out;
    why="native command recording";
    struct ng_record *r=native_record(l);if(!r)goto out;
    uint64_t table=binding->address;uint64_t cb_va;size_t cb_size;
    why="guest vertex/index upload";
    if(shader==UI_CPU_STREAM_CLEAR){
        uint32_t h[4];if(indexed||count!=3||first||binding->kind!=DISCOVERY_ROOT_SRV||!native_guest_read(dev,table,h,sizeof(h))||(h[0]&15)!=3||(h[3]&15)!=4)goto out;
        d.position_stride=(h[0]>>3)&60;d.position_offset=(h[0]>>7)&0x1fffffc;d.color_offset=(h[3]>>7)&0x1fffffc;
        if(d.position_stride<12||d.position_offset>65536||d.color_offset>65536)goto out;
        size_t bytes=d.position_offset+2*d.position_stride+12;if(bytes<d.color_offset+16)bytes=d.color_offset+16;
        d.vb=ng_guest_upload(r,dev,native_guest_read,table,bytes);d.constants=ng_upload(r,16);d.blend=2;
    }else{
        if(binding->kind!=DISCOVERY_ROOT_TABLE||!table)goto out;
        d.vb=ng_guest_upload(r,dev,native_guest_read,vb->address,vb->size);
        if(indexed)d.ib=ng_guest_upload(r,dev,native_guest_read,ib->address,ib->size);
        why="replacement shader bindings";
        switch(shader){
        case UI_CPU_VECTOR_BATCHED:case UI_CPU_VECTOR_SINGLE:
            if(!native_cb_desc(dev,table,0,&cb_va,&cb_size))goto out;
            if(shader==UI_CPU_VECTOR_SINGLE)cb_size=64;else {if(cb_size<64)goto out;if(cb_size>16384)cb_size=16384;}
            d.constants=ng_guest_upload(r,dev,native_guest_read,cb_va,cb_size);d.cb_bytes=(unsigned)cb_size;break;
        case UI_CPU_TEXTURE_RGBA:case UI_CPU_TEXTURE_ALPHA:case UI_CPU_TEXTURE_DITHER:{
            unsigned cb_off=shader==UI_CPU_TEXTURE_DITHER?64:32,tex_off=shader==UI_CPU_TEXTURE_DITHER?32:0;
            if(!native_cb_desc(dev,table,cb_off,&cb_va,&cb_size))goto out;
            cb_size=shader==UI_CPU_TEXTURE_ALPHA?64:96;
            d.constants=ng_guest_upload(r,dev,native_guest_read,cb_va,cb_size);d.cb_bytes=(unsigned)cb_size;
            d.textures[0]=native_texture(r,dev,table,tex_off,false);if(!d.textures[0].image)goto out;break;}
        case UI_CPU_TINT:
            d.constants=ng_upload(r,16);if(!d.constants.va||!native_cb_part(r,dev,table,0,32,d.constants.cpu,16,false))goto out;break;
        case UI_CPU_TEXTURE_MODULATE:case UI_CPU_TEXTURE_SRGB:case UI_CPU_BINK:{
            bool video=shader==UI_CPU_BINK;unsigned viewoff=video?160:64;
            if(video){/* Locate the table used by the three known Bink planes. */
                bool found=false;for(unsigned i=0;i<DISCOVERY_ROOT_SLOTS;i++)if(g->graphics[i].kind==DISCOVERY_ROOT_TABLE){uint32_t td[32];uint64_t a=g->graphics[i].address;if(native_guest_read(dev,a,td,sizeof(td))&&((td[9]>>20)&511)==1&&((td[17]>>20)&511)==1&&((td[25]>>20)&511)==1&&(td[11]>>28)==9&&(td[19]>>28)==9&&(td[27]>>28)==9){table=a;found=true;break;}}if(!found)goto out;
            }
            why="replacement transform upload";
            d.constants=ng_upload(r,256);if(!d.constants.va)goto out;
            why="replacement object transform CB";
            if(!native_cb_part(r,dev,table,0,0,d.constants.cpu,64,true))goto out;
            why="replacement view transform CB";
            if(!native_cb_part(r,dev,table,viewoff,0x160,(char *)d.constants.cpu+64,64,false))goto out;
            why="replacement video bindings";
            if(video){if(!native_cb_part(r,dev,table,192,0,(char *)d.constants.cpu+128,64,false)||!native_cb_part(r,dev,table,192,0x60,(char *)d.constants.cpu+224,16,false)||!native_cb_part(r,dev,table,192,0x80,(char *)d.constants.cpu+240,4,false))goto out;
                d.textures[0]=native_texture(r,dev,table,64,true);d.textures[1]=native_texture(r,dev,table,96,true);d.textures[2]=native_texture(r,dev,table,32,true);if(!d.textures[0].image||!d.textures[1].image||!d.textures[2].image)goto out;
            }else{why="replacement compositing source SRV (table+0x20)";d.textures[0]=native_texture(r,dev,table,32,false);if(!d.textures[0].image)goto out;}
            break;}
        case UI_CPU_STREAM_CALIBRATION:
            d.constants=ng_upload(r,16);if(!d.constants.va||!native_cb_part(r,dev,table,64,0x30,d.constants.cpu,16,false))goto out;
            d.textures[0]=native_texture(r,dev,table,0,false);d.textures[1]=native_texture(r,dev,table,32,false);if(!d.textures[0].image||!d.textures[1].image)goto out;d.blend=2;break;
        default:goto out;
        }
    }
    why="native GPU draw";
    if(!d.vb.va||!d.constants.va||(indexed&&!d.ib.va)||!ng_draw(r,&d))goto out;
    why=NULL;
    static atomic_uint draws;unsigned n=atomic_fetch_add(&draws,1)+1;
    if(n<=8||!(n&(n-1)))fprintf(stderr,"[native] recorded guest draw shader=%u indexed=%d count=%u (%u total)\n",shader,indexed,count,n);
out:
    if(why)native_skip(shader,why);
    ng_image_release(d.target);ng_image_release(d.depth);for(unsigned i=0;i<3;i++)ng_image_release(d.textures[i].image);
}
