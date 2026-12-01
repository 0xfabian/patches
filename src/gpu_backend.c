#define WIDL_C_INLINE_WRAPPERS
#define _POSIX_C_SOURCE 200809L
#define COBJMACROS
#define INITGUID
#include <vkd3d.h>
#include <vkd3d_utils.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <limits.h>
#include "gpu_backend.h"
#include "replacement_shaders.h"

#define MAX_TARGETS 32u
#define MAX_TEXTURES 2048u
#define MAX_DRAWS 16384u
#define MAX_UPLOAD_BYTES (512u*1024u*1024u)
#define RELEASE(type,p) do { if (p) { type##_Release(p); (p)=NULL; } } while (0)
#define CHECK_HR(expr) do { HRESULT h_=(expr); if (h_<0) { fprintf(stderr,"[vkd3d] %s failed: %#x\n",#expr,(unsigned)h_); goto fail; } } while (0)

struct gpu_vertex { float pos[4],color[4],uvcov[4],add[4],mul[4],row0[4],row1[4],viewport[4]; };
struct draw_constants { uint32_t mode,pad[3]; float coeff[4][4],scale[4],misc[4]; };
_Static_assert(sizeof(struct draw_constants)==28*4,"root constants ABI");
_Static_assert(sizeof(struct gpu_vertex)==128,"vertex ABI");
struct target {
    uint64_t address; unsigned w,h,slot; size_t geometry;
    ID3D12Resource *image; D3D12_RESOURCE_STATES state;
};
struct texture {
    const void *key; unsigned w,h,components; ID3D12Resource *image;
};
struct gpu_frame {
    ID3D12Resource *uploads[MAX_TEXTURES+1]; unsigned upload_count;
    size_t upload_bytes,target_bytes;
    struct target targets[MAX_TARGETS]; unsigned ntargets;
    struct texture textures[MAX_TEXTURES]; unsigned ntextures;
    ID3D12Resource *readback;
    ID3D12Resource *vertex_buffer,*index_buffer;
    struct gpu_vertex *vertices; size_t vertex_count,vertex_capacity;
    unsigned draw_count, skipped;
};
static struct {
    ID3D12Device *device; ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator; ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence; ID3D12RootSignature *root;
    ID3D12PipelineState *pso[4]; ID3D12DescriptorHeap *rtvs,*srvs;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_start,srv_start;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_start;
    unsigned rtv_stride,srv_stride;
    uint64_t serial; bool ready,failed;
} g;

static D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(D3D12_CPU_DESCRIPTOR_HANDLE base,unsigned n,unsigned stride)
{ base.ptr+=(SIZE_T)n*stride; return base; }
static D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle(unsigned n)
{ D3D12_GPU_DESCRIPTOR_HANDLE h=g.gpu_start;h.ptr+=(UINT64)n*g.srv_stride;return h; }
static void gpu_destroy(void)
{
    for(unsigned i=0;i<4;i++) RELEASE(ID3D12PipelineState,g.pso[i]);
    RELEASE(ID3D12RootSignature,g.root); RELEASE(ID3D12DescriptorHeap,g.rtvs);
    RELEASE(ID3D12DescriptorHeap,g.srvs); RELEASE(ID3D12Fence,g.fence);
    RELEASE(ID3D12GraphicsCommandList,g.list); RELEASE(ID3D12CommandAllocator,g.allocator);
    RELEASE(ID3D12CommandQueue,g.queue); RELEASE(ID3D12Device,g.device);
    g.ready=false;
}
static bool gpu_init(void)
{
    if(g.failed)return false;
    if(g.ready)return true;
    ID3DBlob *blob=NULL,*errors=NULL;
    CHECK_HR(D3D12CreateDevice(NULL,D3D_FEATURE_LEVEL_11_0,&IID_ID3D12Device,(void **)&g.device));
    D3D12_COMMAND_QUEUE_DESC q={.Type=D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK_HR(ID3D12Device_CreateCommandQueue(g.device,&q,&IID_ID3D12CommandQueue,(void **)&g.queue));
    CHECK_HR(ID3D12Device_CreateCommandAllocator(g.device,D3D12_COMMAND_LIST_TYPE_DIRECT,&IID_ID3D12CommandAllocator,(void **)&g.allocator));
    CHECK_HR(ID3D12Device_CreateCommandList(g.device,0,D3D12_COMMAND_LIST_TYPE_DIRECT,g.allocator,NULL,&IID_ID3D12GraphicsCommandList,(void **)&g.list));
    CHECK_HR(ID3D12GraphicsCommandList_Close(g.list));
    CHECK_HR(ID3D12Device_CreateFence(g.device,0,D3D12_FENCE_FLAG_NONE,&IID_ID3D12Fence,(void **)&g.fence));
    D3D12_DESCRIPTOR_HEAP_DESC hd={.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV,.NumDescriptors=MAX_TARGETS};
    CHECK_HR(ID3D12Device_CreateDescriptorHeap(g.device,&hd,&IID_ID3D12DescriptorHeap,(void **)&g.rtvs));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=MAX_DRAWS*3;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CHECK_HR(ID3D12Device_CreateDescriptorHeap(g.device,&hd,&IID_ID3D12DescriptorHeap,(void **)&g.srvs));
    g.rtv_start=ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(g.rtvs);
    g.srv_start=ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(g.srvs);
    g.gpu_start=ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(g.srvs);
    g.rtv_stride=ID3D12Device_GetDescriptorHandleIncrementSize(g.device,D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g.srv_stride=ID3D12Device_GetDescriptorHandleIncrementSize(g.device,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_RANGE range={.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV,.NumDescriptors=3,.BaseShaderRegister=0,.OffsetInDescriptorsFromTableStart=0};
    D3D12_ROOT_PARAMETER params[2]={0};
    params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;params[0].DescriptorTable.NumDescriptorRanges=1;params[0].DescriptorTable.pDescriptorRanges=&range;params[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;params[1].Constants.Num32BitValues=28;params[1].Constants.ShaderRegister=0;params[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC samp={.Filter=D3D12_FILTER_MIN_MAG_MIP_LINEAR,.AddressU=D3D12_TEXTURE_ADDRESS_MODE_CLAMP,.AddressV=D3D12_TEXTURE_ADDRESS_MODE_CLAMP,.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP,.MaxAnisotropy=1,.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS,.MaxLOD=1000,.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL};
    D3D12_ROOT_SIGNATURE_DESC rd={.NumParameters=2,.pParameters=params,.NumStaticSamplers=1,.pStaticSamplers=&samp,.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    CHECK_HR(D3D12SerializeRootSignature(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&errors));
    CHECK_HR(ID3D12Device_CreateRootSignature(g.device,0,ID3D10Blob_GetBufferPointer(blob),ID3D10Blob_GetBufferSize(blob),&IID_ID3D12RootSignature,(void **)&g.root));
    RELEASE(ID3D10Blob,blob); RELEASE(ID3D10Blob,errors);
    D3D12_INPUT_ELEMENT_DESC elems[]={
        {"POSITION",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,0,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
        {"COLOR",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,16,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
        {"TEXCOORD",0,DXGI_FORMAT_R32G32B32A32_FLOAT,0,32,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
        {"TEXCOORD",1,DXGI_FORMAT_R32G32B32A32_FLOAT,0,48,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
        {"TEXCOORD",2,DXGI_FORMAT_R32G32B32A32_FLOAT,0,64,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
        {"TEXCOORD",3,DXGI_FORMAT_R32G32B32A32_FLOAT,0,80,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
        {"TEXCOORD",4,DXGI_FORMAT_R32G32B32A32_FLOAT,0,96,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
        {"TEXCOORD",5,DXGI_FORMAT_R32G32B32A32_FLOAT,0,112,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p={0};
    p.pRootSignature=g.root;
    p.VS=(D3D12_SHADER_BYTECODE){replacement_vs,sizeof(replacement_vs)};
    p.PS=(D3D12_SHADER_BYTECODE){replacement_ps,sizeof(replacement_ps)};
    p.InputLayout=(D3D12_INPUT_LAYOUT_DESC){elems,8};
    p.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;p.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;p.RasterizerState.DepthClipEnable=TRUE;
    p.DepthStencilState.DepthEnable=FALSE;p.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO;p.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    p.DepthStencilState.StencilEnable=FALSE;p.DepthStencilState.StencilReadMask=0xff;p.DepthStencilState.StencilWriteMask=0xff;
    p.DepthStencilState.FrontFace=(D3D12_DEPTH_STENCILOP_DESC){D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_COMPARISON_FUNC_ALWAYS};p.DepthStencilState.BackFace=p.DepthStencilState.FrontFace;
    p.SampleMask=UINT_MAX;p.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;p.NumRenderTargets=1;p.RTVFormats[0]=DXGI_FORMAT_R8G8B8A8_UNORM;p.SampleDesc.Count=1;
    for(unsigned i=0;i<4;i++) {
        D3D12_RENDER_TARGET_BLEND_DESC b={.BlendEnable=i!=2,.SrcBlend=i==1?D3D12_BLEND_ONE:D3D12_BLEND_SRC_ALPHA,.DestBlend=D3D12_BLEND_INV_SRC_ALPHA,.BlendOp=D3D12_BLEND_OP_ADD,.SrcBlendAlpha=i==3?D3D12_BLEND_SRC_ALPHA:D3D12_BLEND_ONE,.DestBlendAlpha=D3D12_BLEND_INV_SRC_ALPHA,.BlendOpAlpha=D3D12_BLEND_OP_ADD,.LogicOp=D3D12_LOGIC_OP_NOOP,.RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL};
        for(unsigned j=0;j<8;j++)p.BlendState.RenderTarget[j]=b;
        CHECK_HR(ID3D12Device_CreateGraphicsPipelineState(g.device,&p,&IID_ID3D12PipelineState,(void **)&g.pso[i]));
    }
    g.ready=true;fprintf(stderr,"[vkd3d] native device, graphics queue and replacement PSOs ready\n");return true;
fail:
    if(errors)fprintf(stderr,"[vkd3d] root signature: %.*s\n",(int)ID3D10Blob_GetBufferSize(errors),(const char *)ID3D10Blob_GetBufferPointer(errors));
    RELEASE(ID3D10Blob,blob);RELEASE(ID3D10Blob,errors);gpu_destroy();g.failed=true;return false;
}
static ID3D12Resource *make_resource(D3D12_HEAP_TYPE heap,const D3D12_RESOURCE_DESC *d,D3D12_RESOURCE_STATES state)
{
    ID3D12Resource *r=NULL;
    D3D12_HEAP_PROPERTIES h={.Type=heap,.CreationNodeMask=1,.VisibleNodeMask=1};
    HRESULT hr=ID3D12Device_CreateCommittedResource(g.device,&h,D3D12_HEAP_FLAG_NONE,d,state,NULL,&IID_ID3D12Resource,(void **)&r);
    if(hr<0)fprintf(stderr,"[vkd3d] CreateCommittedResource failed: %#x (%llu x %u)\n",(unsigned)hr,(unsigned long long)d->Width,d->Height);
    return r;
}
static ID3D12Resource *make_buffer(size_t size,D3D12_HEAP_TYPE heap,D3D12_RESOURCE_STATES state)
{
    D3D12_RESOURCE_DESC d={.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER,.Width=size,.Height=1,.DepthOrArraySize=1,.MipLevels=1,.SampleDesc={1,0},.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    return size?make_resource(heap,&d,state):NULL;
}
static ID3D12Resource *make_image(unsigned w,unsigned h,DXGI_FORMAT fmt,D3D12_RESOURCE_FLAGS flags,D3D12_RESOURCE_STATES state)
{
    D3D12_RESOURCE_DESC d={.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D,.Width=w,.Height=h,.DepthOrArraySize=1,.MipLevels=1,.Format=fmt,.SampleDesc={1,0},.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN,.Flags=flags};
    return make_resource(D3D12_HEAP_TYPE_DEFAULT,&d,state);
}
static void transition(ID3D12Resource *r,D3D12_RESOURCE_STATES before,D3D12_RESOURCE_STATES after)
{
    if(before==after)return;
    D3D12_RESOURCE_BARRIER b={.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    b.Transition.pResource=r;b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;b.Transition.StateBefore=before;b.Transition.StateAfter=after;
    ID3D12GraphicsCommandList_ResourceBarrier(g.list,1,&b);
}
static void target_state(struct target *t,D3D12_RESOURCE_STATES state)
{ transition(t->image,t->state,state);t->state=state; }
static struct target *find_target(struct gpu_frame *f,uint64_t address)
{ for(unsigned i=0;i<f->ntargets;i++)if(f->targets[i].address==address)return &f->targets[i];return NULL; }
static struct target *make_target(struct gpu_frame *f,uint64_t address,unsigned w,unsigned h)
{
    struct target *t=find_target(f,address);if(t)return t;
    if(!w||!h||w>8192||h>8192||f->ntargets==MAX_TARGETS)return NULL;
    size_t bytes=(size_t)w*h*4;
    if(bytes>256u*1024u*1024u-f->target_bytes)return NULL;
    ID3D12Resource *r=make_image(w,h,DXGI_FORMAT_R8G8B8A8_UNORM,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_RENDER_TARGET);
    if(!r)return NULL;
    f->target_bytes+=bytes;
    unsigned slot=f->ntargets++;t=&f->targets[slot];*t=(struct target){.address=address,.w=w,.h=h,.slot=slot,.image=r,.state=D3D12_RESOURCE_STATE_RENDER_TARGET};
    D3D12_CPU_DESCRIPTOR_HANDLE hnd=cpu_handle(g.rtv_start,slot,g.rtv_stride);
    ID3D12Device_CreateRenderTargetView(g.device,r,NULL,hnd);
    const float clear[4]={0,0,0,0};ID3D12GraphicsCommandList_ClearRenderTargetView(g.list,hnd,clear,0,NULL);
    return t;
}
static ID3D12Resource *upload_texture(struct gpu_frame *f,const void *key,const unsigned char *pixels,unsigned w,unsigned h,unsigned pitch,unsigned components)
{
    if(!key||!pixels||!w||!h||w>8192||h>8192||pitch<w*components)return NULL;
    for(unsigned i=0;i<f->ntextures;i++)if(f->textures[i].key==key&&f->textures[i].w==w&&f->textures[i].h==h&&f->textures[i].components==components)return f->textures[i].image;
    unsigned row=(w*components+255u)&~255u;size_t bytes=(size_t)row*h;
    if(f->ntextures==MAX_TEXTURES||f->upload_count==MAX_TEXTURES+1||bytes>MAX_UPLOAD_BYTES-f->upload_bytes)return NULL;
    DXGI_FORMAT fmt=components==1?DXGI_FORMAT_R8_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM;
    ID3D12Resource *r=make_image(w,h,fmt,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COPY_DEST);
    if(!r)return NULL;
    ID3D12Resource *u=make_buffer(bytes,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
    if(!u){RELEASE(ID3D12Resource,r);return NULL;}
    void *p=NULL;D3D12_RANGE empty={0,0};
    if(ID3D12Resource_Map(u,0,&empty,&p)<0){RELEASE(ID3D12Resource,u);RELEASE(ID3D12Resource,r);return NULL;}
    for(unsigned y=0;y<h;y++)memcpy((unsigned char *)p+(size_t)y*row,pixels+(size_t)y*pitch,w*components);
    ID3D12Resource_Unmap(u,0,NULL);
    D3D12_TEXTURE_COPY_LOCATION dst={.pResource=r,.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,.SubresourceIndex=0};
    D3D12_TEXTURE_COPY_LOCATION src={.pResource=u,.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,.PlacedFootprint={.Offset=0,.Footprint={fmt,w,h,1,row}}};
    ID3D12GraphicsCommandList_CopyTextureRegion(g.list,&dst,0,0,0,&src,NULL);
    transition(r,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    f->uploads[f->upload_count++]=u;f->upload_bytes+=bytes;f->textures[f->ntextures++]=(struct texture){key,w,h,components,r};return r;
}
static ID3D12Resource *resolve_image(struct gpu_frame *f,const struct ui_debug_image *im,uint64_t address,struct target *dst)
{
    struct target *src=find_target(f,address);
    if(address&&src){if(src==dst)return NULL;target_state(src,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);return src->image;}
    if(!im||!im->width||!im->height)return NULL;
    return upload_texture(f,im,im->pixels,im->width,im->height,im->width*4,4);
}
static void srv(unsigned slot,ID3D12Resource *r,DXGI_FORMAT fmt)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC d={.Format=fmt,.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D,.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,.Texture2D={.MipLevels=1}};
    ID3D12Device_CreateShaderResourceView(g.device,r,&d,cpu_handle(g.srv_start,slot,g.srv_stride));
}
static long clamp_coord(float x,unsigned size)
{ return !isfinite(x)||x<=0?0:x>=1?(long)size:(long)(x*size); }
static bool record_draw(struct gpu_frame *f,struct target *dst,size_t first,size_t count,unsigned blend,const struct draw_constants *c,ID3D12Resource *a,ID3D12Resource *b,ID3D12Resource *d,bool video,bool indexed,const float *clip)
{
    if(!dst||!count||first+count>f->vertex_capacity||f->draw_count>=MAX_DRAWS)return false;
    if(clip&&(clip[0]>=clip[2]||clip[1]>=clip[3]))return false;
    unsigned base=f->draw_count++*3;
    DXGI_FORMAT fmt=video?DXGI_FORMAT_R8_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM;
    srv(base,a,fmt);srv(base+1,b,fmt);srv(base+2,d,fmt);
    target_state(dst,D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv=cpu_handle(g.rtv_start,dst->slot,g.rtv_stride);
    ID3D12GraphicsCommandList_OMSetRenderTargets(g.list,1,&rtv,FALSE,NULL);
    D3D12_VIEWPORT vp={0,0,(float)dst->w,(float)dst->h,0,1};
    D3D12_RECT rect={0,0,(LONG)dst->w,(LONG)dst->h};
    if(clip){rect.left=clamp_coord(clip[0],dst->w);rect.top=clamp_coord(clip[1],dst->h);rect.right=clamp_coord(clip[2],dst->w);rect.bottom=clamp_coord(clip[3],dst->h);}
    ID3D12GraphicsCommandList_RSSetViewports(g.list,1,&vp);ID3D12GraphicsCommandList_RSSetScissorRects(g.list,1,&rect);
    ID3D12GraphicsCommandList_SetPipelineState(g.list,g.pso[blend<4?blend:0]);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(g.list,0,gpu_handle(base));
    struct draw_constants constants=*c;constants.pad[0]=blend;
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(g.list,1,28,&constants,0);
    if(indexed)ID3D12GraphicsCommandList_DrawIndexedInstanced(g.list,(UINT)count,1,(UINT)first,0,0);
    else ID3D12GraphicsCommandList_DrawInstanced(g.list,(UINT)count,1,(UINT)first,0);
    if(c->mode!=UI_DEBUG_CLEAR)dst->geometry+=count;
    return true;
}
static size_t batch_end(const struct ui_debug_vertex *v,size_t n,size_t i)
{
    size_t j=i+3;for(;j+2<n;j+=3){const struct ui_debug_vertex *a=v+i,*b=v+j;
        if(b->mode!=a->mode||b->image!=a->image||b->image2!=a->image2||b->blend!=a->blend||b->target!=a->target||b->source!=a->source||b->source2!=a->source2||b->has_clip!=a->has_clip||(a->has_clip&&memcmp(a->clip,b->clip,sizeof(a->clip)))||b->gpu_indexed!=a->gpu_indexed||b->draw_start)break;
    }return j;
}
static void record_ui(struct gpu_frame *f,const struct ui_debug_frame *frame,size_t i,size_t j,unsigned w,unsigned h)
{
    const struct ui_debug_vertex *v=frame->vertices+i;
    uint64_t address=v->target?v->target:frame->present_address;
    unsigned tw=v->target_width?v->target_width:w,th=v->target_height?v->target_height:h;
    float scale=fminf(1.0f,fminf((float)w/tw,(float)h/th));
    struct target *t=make_target(f,address,(unsigned)fmaxf(1,ceilf(tw*scale)),(unsigned)fmaxf(1,ceilf(th*scale)));
    if(!t){f->skipped++;return;}
    ID3D12Resource *a=NULL,*b=NULL;
    if(v->mode==UI_DEBUG_SDF_R8||(v->mode>=UI_DEBUG_SHADER_RGBA&&v->mode!=UI_DEBUG_CLEAR)) {
        a=resolve_image(f,v->image,v->source,t);if(!a){f->skipped++;return;}
        if(v->mode==UI_DEBUG_CALIBRATION){b=resolve_image(f,v->image2,v->source2,t);if(!b){f->skipped++;return;}}
    }
    struct draw_constants c={.mode=v->mode};
    if(!record_draw(f,t,i,j-i,v->blend,&c,a,b,NULL,false,v->gpu_indexed,v->has_clip?v->clip:NULL))f->skipped++;
}
static void record_video(struct gpu_frame *f,const struct ui_debug_frame *frame,unsigned k,unsigned w,unsigned h)
{
    const struct ui_debug_yuv_draw *v=&frame->video[k];
    struct target *t=make_target(f,frame->present_address,w,h);if(!t){f->skipped++;return;}
    ID3D12Resource *tex[3];
    for(unsigned i=0;i<3;i++){const struct ui_debug_atlas *p=&v->planes[i];if(p->width<=0||p->height<=0||p->pitch<p->width){f->skipped++;return;}tex[i]=upload_texture(f,p->pixels,p->pixels,(unsigned)p->width,(unsigned)p->height,(unsigned)p->pitch,1);if(!tex[i]){f->skipped++;return;}}
    struct draw_constants c={.mode=11};memcpy(c.coeff,v->coeff,sizeof(c.coeff));memcpy(c.scale,v->uv_scale,sizeof(c.scale));c.misc[0]=v->min_y;
    if(!record_draw(f,t,frame->count+k*6,6,2,&c,tex[0],tex[1],tex[2],true,false,NULL))f->skipped++;
}
static void destroy_frame(struct gpu_frame *f)
{
    for(unsigned i=0;i<f->ntextures;i++)RELEASE(ID3D12Resource,f->textures[i].image);
    for(unsigned i=0;i<f->ntargets;i++)RELEASE(ID3D12Resource,f->targets[i].image);
    for(unsigned i=0;i<f->upload_count;i++)RELEASE(ID3D12Resource,f->uploads[i]);
    RELEASE(ID3D12Resource,f->vertex_buffer);RELEASE(ID3D12Resource,f->index_buffer);RELEASE(ID3D12Resource,f->readback);free(f);
}
static bool wait_gpu(uint64_t serial)
{
    struct timespec begin,now,delay={.tv_nsec=1000000};clock_gettime(CLOCK_MONOTONIC,&begin);
    for(;;){uint64_t completed=ID3D12Fence_GetCompletedValue(g.fence);if(completed==UINT64_MAX)return false;if(completed>=serial)return true;
        clock_gettime(CLOCK_MONOTONIC,&now);if(now.tv_sec-begin.tv_sec>=15)return false;nanosleep(&delay,NULL);}
}
bool guest_gpu_render_frame(const struct ui_debug_frame *frame,unsigned w,unsigned h,struct gpu_frame_pixels *out)
{
    if(!out)return false;
    *out=(struct gpu_frame_pixels){0};
    if(!frame||(frame->count&&!frame->vertices)||!w||!h||w>8192||h>8192||frame->count>(1u<<20)||frame->count%3||frame->video_count>UI_DEBUG_MAX_VIDEO_DRAWS||!gpu_init())return false;
    struct gpu_frame *f=calloc(1,sizeof(*f));if(!f)return false;
    bool submitted=false,closed=true;void *p=NULL;unsigned row=0;
    CHECK_HR(ID3D12CommandAllocator_Reset(g.allocator));CHECK_HR(ID3D12GraphicsCommandList_Reset(g.list,g.allocator,NULL));closed=false;
    f->vertex_capacity=frame->count+frame->video_count*6;
    if(f->vertex_capacity){
        size_t bytes=f->vertex_capacity*sizeof(struct gpu_vertex);f->vertex_buffer=make_buffer(bytes,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);if(!f->vertex_buffer)goto fail;
        D3D12_RANGE empty={0,0};CHECK_HR(ID3D12Resource_Map(f->vertex_buffer,0,&empty,&p));f->vertices=p;
        for(size_t i=0;i<frame->count;i++){const struct ui_debug_vertex *v=frame->vertices+i;struct gpu_vertex *o=f->vertices+i;
            *o=(struct gpu_vertex){.pos={v->x,v->y,1,0},.color={v->r,v->g,v->b,v->a},.uvcov={v->u,v->v,v->coverage,v->opacity}};
            memcpy(o->add,v->add,sizeof(o->add));memcpy(o->mul,v->mul,sizeof(o->mul));
            if(v->gpu_transform){o->pos[0]=v->guest_xy[0];o->pos[1]=v->guest_xy[1];o->pos[3]=1;
                memcpy(o->row0,v->position_rows,4*sizeof(float));memcpy(o->row1,v->position_rows+4,4*sizeof(float));memcpy(o->viewport,v->gpu_viewport,sizeof(o->viewport));}
        }
        const unsigned indices[6]={0,1,2,2,1,3};
        for(unsigned k=0;k<frame->video_count;k++)for(unsigned j=0;j<6;j++){const struct ui_debug_yuv_vertex *v=&frame->video[k].vertices[indices[j]];struct gpu_vertex *o=f->vertices+frame->count+k*6+j;*o=(struct gpu_vertex){.pos={v->x,v->y,v->inv_w,0},.uvcov={v->u,v->v,1,1}};memcpy(o->color,v->color,sizeof(o->color));}
        /* Preserve the guest index topology. Compact only within a captured
         * draw, never across draws; identical raw indices with different flat
         * shader attributes remain separate vertices. */
        bool has_indices=false;
        for(size_t i=0;i<frame->count;i++)if(frame->vertices[i].gpu_indexed){has_indices=true;break;}
        if(has_indices){
            f->index_buffer=make_buffer(frame->count*4,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
            if(!f->index_buffer){ID3D12Resource_Unmap(f->vertex_buffer,0,NULL);goto fail;}
            void *mapped=NULL;HRESULT hr=ID3D12Resource_Map(f->index_buffer,0,&empty,&mapped);
            if(hr<0){ID3D12Resource_Unmap(f->vertex_buffer,0,NULL);fprintf(stderr,"[vkd3d] index map failed: %#x\n",(unsigned)hr);goto fail;}
            uint32_t *indices_gpu=mapped;uint32_t *remap=malloc(65536u*sizeof(*remap));
            if(!remap){ID3D12Resource_Unmap(f->index_buffer,0,NULL);ID3D12Resource_Unmap(f->vertex_buffer,0,NULL);goto fail;}
            for(size_t i=0;i<frame->count;){size_t end=batch_end(frame->vertices,frame->count,i);
                if(frame->vertices[i].gpu_indexed){memset(remap,0xff,65536u*sizeof(*remap));size_t unique=i;
                    for(size_t j=i;j<end;j++){uint16_t raw=frame->vertices[j].gpu_index;uint32_t old=remap[raw];
                        if(old==UINT32_MAX||memcmp(f->vertices+old,f->vertices+j,sizeof(*f->vertices))){old=(uint32_t)unique++;f->vertices[old]=f->vertices[j];remap[raw]=old;}
                        indices_gpu[j]=old;
                    }
                }else for(size_t j=i;j<end;j++)indices_gpu[j]=(uint32_t)j;
                i=end;
            }
            free(remap);ID3D12Resource_Unmap(f->index_buffer,0,NULL);
            D3D12_INDEX_BUFFER_VIEW ib={ID3D12Resource_GetGPUVirtualAddress(f->index_buffer),(UINT)(frame->count*4),DXGI_FORMAT_R32_UINT};
            ID3D12GraphicsCommandList_IASetIndexBuffer(g.list,&ib);
        }
        ID3D12Resource_Unmap(f->vertex_buffer,0,NULL);p=NULL;f->vertices=NULL;
        D3D12_VERTEX_BUFFER_VIEW vb={ID3D12Resource_GetGPUVirtualAddress(f->vertex_buffer),(UINT)bytes,sizeof(struct gpu_vertex)};
        ID3D12GraphicsCommandList_IASetVertexBuffers(g.list,0,1,&vb);
    }
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(g.list,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(g.list,g.root);
    ID3D12GraphicsCommandList_SetDescriptorHeaps(g.list,1,&g.srvs);
    size_t cursor=0;
    for(unsigned k=0;k<frame->video_count;k++){
        size_t end=frame->video[k].ui_before;if(end>frame->count||end<cursor||end%3){f->skipped++;continue;}
        while(cursor<end){size_t j=batch_end(frame->vertices,end,cursor);record_ui(f,frame,cursor,j,w,h);cursor=j;}
        record_video(f,frame,k,w,h);
    }
    while(cursor<frame->count){size_t j=batch_end(frame->vertices,frame->count,cursor);record_ui(f,frame,cursor,j,w,h);cursor=j;}
    struct target *best=find_target(f,frame->present_address),*largest=NULL;
    for(unsigned i=0;i<f->ntargets;i++)if(!largest||f->targets[i].geometry>largest->geometry)largest=&f->targets[i];
    if(!best||(!best->geometry&&largest&&largest->geometry))best=largest;
    if(!best)best=make_target(f,frame->present_address,w,h);
    if(!best)goto fail;
    target_state(best,D3D12_RESOURCE_STATE_COPY_SOURCE);row=(best->w*4+255u)&~255u;
    size_t size=(size_t)row*best->h;f->readback=make_buffer(size,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);if(!f->readback)goto fail;
    D3D12_TEXTURE_COPY_LOCATION src={.pResource=best->image,.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,.SubresourceIndex=0};
    D3D12_TEXTURE_COPY_LOCATION dst={.pResource=f->readback,.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,.PlacedFootprint={.Offset=0,.Footprint={DXGI_FORMAT_R8G8B8A8_UNORM,best->w,best->h,1,row}}};
    ID3D12GraphicsCommandList_CopyTextureRegion(g.list,&dst,0,0,0,&src,NULL);
    CHECK_HR(ID3D12GraphicsCommandList_Close(g.list));closed=true;
    ID3D12CommandList *list=(ID3D12CommandList *)g.list;
    ID3D12CommandQueue_ExecuteCommandLists(g.queue,1,&list);submitted=true;
    CHECK_HR(ID3D12CommandQueue_Signal(g.queue,g.fence,++g.serial));
    if(!wait_gpu(g.serial)){fprintf(stderr,"[vkd3d] native fence timeout/device removal, reason=%#x\n",(unsigned)ID3D12Device_GetDeviceRemovedReason(g.device));goto fail;}
    submitted=false;
    D3D12_RANGE read={0,size};CHECK_HR(ID3D12Resource_Map(f->readback,0,&read,&p));
    out->pixels=malloc((size_t)best->w*best->h*4);
    if(out->pixels){out->width=best->w;out->height=best->h;for(unsigned y=0;y<best->h;y++)memcpy(out->pixels+(size_t)y*best->w*4,(unsigned char *)p+(size_t)y*row,best->w*4);}
    D3D12_RANGE empty={0,0};ID3D12Resource_Unmap(f->readback,0,&empty);p=NULL;
    if(g.serial<=8||!(g.serial&(g.serial-1)))fprintf(stderr,"[vkd3d] frame=%llu draws=%u skipped=%u targets=%u textures=%u readback=%ux%u\n",(unsigned long long)g.serial,f->draw_count,f->skipped,f->ntargets,f->ntextures,out->width,out->height);
    destroy_frame(f);return out->pixels!=NULL;
fail:
    if(submitted){/* Can't safely free in-flight resources or reset the allocator. Disable this backend. */g.failed=true;g.ready=false;return false;}
    if(!closed)ID3D12GraphicsCommandList_Close(g.list);
    destroy_frame(f);return false;
}
