#ifndef UI_SW_RASTER_H
#define UI_SW_RASTER_H
/* Small standalone CPU preview rasterizer. No SDL dependency. */
#include "ui_debug_frame.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

struct ui_sw_surface { uint32_t *pixels; int width, height; };
struct ui_sw_rect { int x0, y0, x1, y1; };

static inline float ui_sw_clamp(float x, float lo, float hi)
{ return x < lo ? lo : x > hi ? hi : x; }
static inline float ui_sw_smooth(float lo, float hi, float x)
{
    float t = ui_sw_clamp((x-lo)/(hi-lo), 0.0f, 1.0f);
    return t*t*(3.0f-2.0f*t);
}
static inline unsigned ui_sw_byte(float f)
{ return (unsigned)(ui_sw_clamp(f, 0.0f, 1.0f)*255.0f+0.5f); }

/* Opaque ARGB8888 destination; inputs are premultiplied RGB. */
static inline void ui_sw_blend(uint32_t *dst, float r, float g, float b, float a)
{
    a = ui_sw_clamp(a, 0, 1);
    if (a <= 0) return;
    if (a >= 1) {
        *dst = 0xff000000u | (ui_sw_byte(r)<<16) | (ui_sw_byte(g)<<8) | ui_sw_byte(b);
        return;
    }
    float inv = (1-a)/255.0f;
    uint32_t d=*dst;
    *dst=0xff000000u | (ui_sw_byte(r+((d>>16)&255)*inv)<<16)
                     | (ui_sw_byte(g+((d>>8)&255)*inv)<<8)
                     | ui_sw_byte(b+(d&255)*inv);
}

/* D3D normalized texel-center addressing, clamp-to-edge, R8_UNORM. */
static inline float ui_sw_sample_r8(const struct ui_debug_atlas *a, float u, float v)
{
    if (!a || !a->pixels || a->width<=0 || a->height<=0 || a->pitch<a->width ||
        !isfinite(u) || !isfinite(v)) return 0;
    float x=ui_sw_clamp(u*a->width-0.5f,0,(float)(a->width-1));
    float y=ui_sw_clamp(v*a->height-0.5f,0,(float)(a->height-1));
    int x0=(int)x,y0=(int)y,x1=x0+1<a->width?x0+1:x0,y1=y0+1<a->height?y0+1:y0;
    float tx=x-x0,ty=y-y0;
    const uint8_t *p=a->pixels+(size_t)y0*a->pitch;
    const uint8_t *q=a->pixels+(size_t)y1*a->pitch;
    return ((p[x0]+(p[x1]-p[x0])*tx)*(1-ty)+(q[x0]+(q[x1]-q[x0])*tx)*ty)/255.0f;
}

/* SDF shader: one premultiplied composite, not two overlapping blends.
 * Thresholds are tunable approximations until the real shader is decoded. */
static inline void ui_sw_sdf(float d,float aa,float opacity,float *white,float *alpha)
{
    aa=ui_sw_clamp(aa,0.005f,0.25f);
    opacity=ui_sw_clamp(opacity,0,1);
    *white=ui_sw_smooth(0.50f-aa,0.50f+aa,d)*opacity;
    *alpha=ui_sw_smooth(0.36f-aa,0.36f+aa,d)*opacity;
}

/* Reconstructed native shader math. All inputs are interpolated before PS. */
static inline void ui_sw_sample_rgba(const struct ui_debug_image *im,float u,float v,float out[4])
{
    if(!im||!im->width||!im->height||!isfinite(u)||!isfinite(v)) { memset(out,0,4*sizeof(float));return; }
    float x=ui_sw_clamp(u*im->width-0.5f,0,(float)im->width-1),y=ui_sw_clamp(v*im->height-0.5f,0,(float)im->height-1);
    unsigned x0=(unsigned)x,y0=(unsigned)y,x1=x0+1<im->width?x0+1:x0,y1=y0+1<im->height?y0+1:y0;
    float tx=x-x0,ty=y-y0;
    const uint8_t *a=im->pixels+((size_t)y0*im->width+x0)*4,*b=im->pixels+((size_t)y0*im->width+x1)*4,*c=im->pixels+((size_t)y1*im->width+x0)*4,*d=im->pixels+((size_t)y1*im->width+x1)*4;
    for(unsigned i=0;i<4;++i) out[i]=((a[i]+(b[i]-a[i])*tx)*(1-ty)+(c[i]+(d[i]-c[i])*tx)*ty)/255.f;
}
static inline void ui_sw_shader_pixel(enum ui_debug_mode mode,const float color[4],const float add[4],const float mul[4],float coverage,const float sample[4],float out[4])
{
    for(unsigned i=0;i<4;++i) {
        float x=mode==UI_DEBUG_SHADER_VECTOR?color[i]:sample[i];
        if(mode==UI_DEBUG_SHADER_ALPHA) out[i]=color[i]*(i==3?sample[3]:1);
        else if(mode==UI_DEBUG_SHADER_MODULATE) out[i]=x*color[i];
        else if(mode==UI_DEBUG_SHADER_SRGB) { x*=color[i];out[i]=i==3?x:(x<=0.0031308f?12.92f*x:1.055f*powf(x,1.f/2.4f)-0.055f); }
        else out[i]=ui_sw_clamp(fmaf(x,mul[i],add[i]),0,1);
    }
    if(mode!=UI_DEBUG_SHADER_ALPHA&&mode!=UI_DEBUG_SHADER_MODULATE&&mode!=UI_DEBUG_SHADER_SRGB) out[3]*=coverage;
    for(unsigned i=0;i<4;++i) if(!isfinite(out[i])) out[i]=0;
    /* Dither noise intentionally omitted; base sampled color is preserved. */
}
/* Native PS_BlitCalibration: two A-channel samples and CB+0x30.
 * The ISA uses log2/exp2 to implement powers, with alpha2 masking the output. */
static inline float ui_sw_calibration_slope(const float c[4])
{
    if(!isfinite(c[0])||!isfinite(c[1])||!isfinite(c[2])||!isfinite(c[3])||c[2]<=0||c[3]<=0)return 0;
    return powf(fmaxf(0,c[1]),c[2]/c[3])-c[0];
}
static inline float ui_sw_calibration(float a,float b,const float c[4])
{
    if(!isfinite(a)||!isfinite(b)||c[2]<=0||c[3]<=0)return 0;
    float z=fmaf(ui_sw_clamp(a,0,1),ui_sw_calibration_slope(c),c[0])*(1-ui_sw_clamp(b,0,1));return isfinite(z)?ui_sw_clamp(z,0,1):0;
}
/* Transparent ARGB premultiplied layer, source-over. */
static inline void ui_sw_layer_blend(uint32_t *dst,const float c[4])
{
    float a=ui_sw_clamp(c[3],0,1), k=(1-a)/255.f; uint32_t d=*dst;
    *dst=(ui_sw_byte(a+(d>>24)*k)<<24)|
        (ui_sw_byte(ui_sw_clamp(c[0],0,1)*a+((d>>16)&255)*k)<<16)|
        (ui_sw_byte(ui_sw_clamp(c[1],0,1)*a+((d>>8)&255)*k)<<8)|
         ui_sw_byte(ui_sw_clamp(c[2],0,1)*a+(d&255)*k);
}

struct ui_sw_point { int64_t x,y; const struct ui_debug_vertex *v; };
static inline int64_t ui_sw_edge(struct ui_sw_point a,struct ui_sw_point b,int64_t x,int64_t y)
{ return (b.x-a.x)*(y-a.y)-(b.y-a.y)*(x-a.x); }
static inline bool ui_sw_top_left(struct ui_sw_point a,struct ui_sw_point b)
{ return b.y<a.y || (b.y==a.y && b.x>a.x); }
static inline struct ui_sw_point ui_sw_point_of(const struct ui_debug_vertex *v,int w,int h)
{
    /* 8-bit subpixel grid; bounded capture coordinates, no overflow. */
    double x=(double)v->x*w*256.0,y=(double)v->y*h*256.0;
    return (struct ui_sw_point){(int64_t)(x+(x>=0?0.5:-0.5)),(int64_t)(y+(y>=0?0.5:-0.5)),v};
}
static inline bool ui_sw_valid_vertex(const struct ui_debug_vertex *v)
{
    return isfinite(v->x)&&isfinite(v->y)&&v->x>=-16&&v->x<=16&&v->y>=-16&&v->y<=16&&
           isfinite(v->r)&&isfinite(v->g)&&isfinite(v->b)&&isfinite(v->a)&&
           isfinite(v->coverage)&&isfinite(v->opacity)&&isfinite(v->u)&&isfinite(v->v);
}
static inline struct ui_sw_rect ui_sw_bounds(const struct ui_debug_vertex *v,size_t n,int w,int h)
{
    float lo_x=(float)w,lo_y=(float)h,hi_x=0,hi_y=0;
    for(size_t i=0;i<n;i++) {
        if(!ui_sw_valid_vertex(v+i)) continue;
        float x=ui_sw_clamp(v[i].x*w,0,(float)w),y=ui_sw_clamp(v[i].y*h,0,(float)h);
        if(x<lo_x)lo_x=x;
        if(y<lo_y)lo_y=y;
        if(x>hi_x)hi_x=x;
        if(y>hi_y)hi_y=y;
    }
    return (struct ui_sw_rect){(int)lo_x,(int)lo_y,(int)ceilf(hi_x),(int)ceilf(hi_y)};
}

/* If mask is non-null, accumulate white glyph coverage using max instead of
 * alpha-over. This avoids brightening overlap between tessellated pieces. */
static inline void ui_sw_triangle(struct ui_sw_surface *s,const struct ui_debug_vertex *v,
                                  const struct ui_debug_atlas *atlas,uint8_t *mask)
{
    if(!ui_sw_valid_vertex(v)||!ui_sw_valid_vertex(v+1)||!ui_sw_valid_vertex(v+2))return;
    struct ui_sw_point a=ui_sw_point_of(v,s->width,s->height),b=ui_sw_point_of(v+1,s->width,s->height),c=ui_sw_point_of(v+2,s->width,s->height);
    int64_t area=ui_sw_edge(a,b,c.x,c.y);
    if(!area)return;
    if(area<0){struct ui_sw_point t=b;b=c;c=t;area=-area;}
    struct ui_sw_rect r=ui_sw_bounds(v,3,s->width,s->height);
    if(r.x0>=r.x1||r.y0>=r.y1)return;
    bool tl0=ui_sw_top_left(b,c),tl1=ui_sw_top_left(c,a),tl2=ui_sw_top_left(a,b);
    float inv=1.0f/(float)area;
    bool sdf=!mask&&atlas&&atlas->pixels&&atlas->width>0&&atlas->height>0&&atlas->pitch>=atlas->width&&
             a.v->mode==UI_DEBUG_SDF_R8&&b.v->mode==UI_DEBUG_SDF_R8&&c.v->mode==UI_DEBUG_SDF_R8;
    bool opaque=!sdf&&!mask&&a.v->a==1&&b.v->a==1&&c.v->a==1&&
       a.v->r==b.v->r&&b.v->r==c.v->r&&a.v->g==b.v->g&&b.v->g==c.v->g&&a.v->b==b.v->b&&b.v->b==c.v->b;
    uint32_t color=0xff000000u|(ui_sw_byte(a.v->r)<<16)|(ui_sw_byte(a.v->g)<<8)|ui_sw_byte(a.v->b);
    int64_t sx0=-(c.y-b.y)*256,sx1=-(a.y-c.y)*256,sx2=-(b.y-a.y)*256;
    for(int y=r.y0;y<r.y1;y++){
        int64_t px=(int64_t)r.x0*256+128,py=(int64_t)y*256+128;
        int64_t e0=ui_sw_edge(b,c,px,py),e1=ui_sw_edge(c,a,px,py),e2=ui_sw_edge(a,b,px,py);
        for(int x=r.x0;x<r.x1;x++,e0+=sx0,e1+=sx1,e2+=sx2){
            if(e0<0||e1<0||e2<0||(!e0&&!tl0)||(!e1&&!tl1)||(!e2&&!tl2))continue;
            size_t i=(size_t)y*s->width+x;
            if(opaque){s->pixels[i]=color;continue;}
            float p=(float)e0*inv,q=(float)e1*inv,t=(float)e2*inv;
#define UI_INTERP(field) (p*a.v->field+q*b.v->field+t*c.v->field)
            if(mask){
                /* The currently proven varying is coverage, not atlas UV. */
                float cov=ui_sw_smooth(0.30f,0.70f,UI_INTERP(coverage))*UI_INTERP(opacity);
                unsigned z=ui_sw_byte(cov);
                if(z>mask[i])mask[i]=(uint8_t)z;
            }else if(sdf){
                float u=UI_INTERP(u),vv=UI_INTERP(v),d=ui_sw_sample_r8(atlas,u,vv);
                /* Estimate fwidth(distance) using neighboring pixel UVs. */
                float dp=(float)sx0*inv,dq=(float)sx1*inv,dt=(float)sx2*inv;
                float dux=dp*a.v->u+dq*b.v->u+dt*c.v->u,dvx=dp*a.v->v+dq*b.v->v+dt*c.v->v;
                dp=(float)((c.x-b.x)*256)*inv;dq=(float)((a.x-c.x)*256)*inv;dt=(float)((b.x-a.x)*256)*inv;
                float duy=dp*a.v->u+dq*b.v->u+dt*c.v->u,dvy=dp*a.v->v+dq*b.v->v+dt*c.v->v;
                float aa=0.5f*(fabsf(ui_sw_sample_r8(atlas,u+dux,vv+dvx)-d)+fabsf(ui_sw_sample_r8(atlas,u+duy,vv+dvy)-d));
                float white,alpha;ui_sw_sdf(d,aa,UI_INTERP(a),&white,&alpha);
                ui_sw_blend(s->pixels+i,white,white,white,alpha);
            }else{
                float alpha=ui_sw_clamp(UI_INTERP(a),0,1);
                ui_sw_blend(s->pixels+i,UI_INTERP(r)*alpha,UI_INTERP(g)*alpha,UI_INTERP(b)*alpha,alpha);
            }
#undef UI_INTERP
        }
    }
}

static inline void ui_sw_shader_triangle_region(struct ui_sw_surface *s,const struct ui_debug_vertex *v,int full_w,int full_h,int origin_x,int origin_y)
{
    if(!ui_sw_valid_vertex(v)||!ui_sw_valid_vertex(v+1)||!ui_sw_valid_vertex(v+2)) return;
    struct ui_sw_point a=ui_sw_point_of(v,full_w,full_h),b=ui_sw_point_of(v+1,full_w,full_h),c=ui_sw_point_of(v+2,full_w,full_h);
    int64_t area=ui_sw_edge(a,b,c.x,c.y);if(!area)return;
    if(area<0){struct ui_sw_point t=b;b=c;c=t;area=-area;}
    struct ui_sw_rect box=ui_sw_bounds(v,3,full_w,full_h);
    if(box.x0<origin_x)box.x0=origin_x;
    if(box.y0<origin_y)box.y0=origin_y;
    if(box.x1>origin_x+s->width)box.x1=origin_x+s->width;
    if(box.y1>origin_y+s->height)box.y1=origin_y+s->height;
    bool tl0=ui_sw_top_left(b,c),tl1=ui_sw_top_left(c,a),tl2=ui_sw_top_left(a,b);
    float inv=1.f/(float)area;
    int64_t sx0=-(c.y-b.y)*256,sx1=-(a.y-c.y)*256,sx2=-(b.y-a.y)*256;
    bool calibration=v->mode==UI_DEBUG_CALIBRATION;
    bool flat_calibration=calibration&&!memcmp(v[0].add,v[1].add,16)&&!memcmp(v[0].add,v[2].add,16);
    float slope=flat_calibration?ui_sw_calibration_slope(v[0].add):0;
    for(int y=box.y0;y<box.y1;++y) {
        int64_t px=(int64_t)box.x0*256+128,py=(int64_t)y*256+128;
        int64_t e0=ui_sw_edge(b,c,px,py),e1=ui_sw_edge(c,a,px,py),e2=ui_sw_edge(a,b,px,py);
        for(int x=box.x0;x<box.x1;++x,e0+=sx0,e1+=sx1,e2+=sx2) {
            if(e0<0||e1<0||e2<0||(!e0&&!tl0)||(!e1&&!tl1)||(!e2&&!tl2))continue;
            float p=e0*inv,q=e1*inv,t=e2*inv;
#define IP(f) (p*a.v->f+q*b.v->f+t*c.v->f)
            float color[4]={IP(r),IP(g),IP(b),IP(a)},add[4],mul[4],sample[4]={0},out[4];
            for(unsigned i=0;i<4;++i) {add[i]=IP(add[i]);mul[i]=IP(mul[i]);}
            if(v->image) ui_sw_sample_rgba(v->image,IP(u),IP(v),sample);
            if(v->mode==UI_DEBUG_CALIBRATION) {
                float second[4];ui_sw_sample_rgba(v->image2,IP(u),IP(v),second);
                float z=flat_calibration?ui_sw_clamp(fmaf(sample[3],slope,v[0].add[0])*(1-second[3]),0,1):ui_sw_calibration(sample[3],second[3],add);
                if(!isfinite(z))z=0;
                out[0]=out[1]=out[2]=z;out[3]=1;
            } else ui_sw_shader_pixel(v->mode,color,add,mul,IP(coverage),sample,out);
            ui_sw_layer_blend(s->pixels+(size_t)(y-origin_y)*s->width+(x-origin_x),out);
#undef IP
        }
    }
}

static inline void ui_sw_shader_triangle(struct ui_sw_surface *s,const struct ui_debug_vertex *v)
{ ui_sw_shader_triangle_region(s,v,s->width,s->height,0,0); }

static inline bool ui_sw_white_vector(const struct ui_debug_vertex *v)
{
    for(unsigned i=0;i<3;i++)if(v[i].mode!=UI_DEBUG_VECTOR_COVERAGE||!ui_sw_valid_vertex(v+i))return false;
    return true;
}

/* Legacy coverage vertices have no proven outline shader. Draw their
 * coverage directly rather than inventing a one-pixel black dilation. */
static inline void ui_sw_vector_batch(struct ui_sw_surface *s,const struct ui_debug_vertex *v,size_t n,uint8_t *mask)
{
    (void)mask;
    for(size_t i=0;i<n;i+=3) {
        struct ui_debug_vertex tri[3]={v[i],v[i+1],v[i+2]};
        for(unsigned j=0;j<3;++j)tri[j].a=ui_sw_clamp(tri[j].coverage*tri[j].opacity,0,1);
        ui_sw_triangle(s,tri,NULL,NULL);
    }
}

static inline bool ui_sw_render(struct ui_sw_surface *s,const struct ui_debug_vertex *v,size_t count,
                                const struct ui_debug_atlas *atlas,uint8_t *mask)
{
    if(!s||!s->pixels||s->width<=0||s->height<=0||s->width>8192||s->height>8192||count%3||(count&&!v))return false;
    size_t n=(size_t)s->width*s->height;
    for(size_t i=0;i<n;i++)s->pixels[i]=0xff000000u;
    for(size_t i=0;i<count;){
        if(v[i].mode>=UI_DEBUG_SHADER_VECTOR) { ui_sw_shader_triangle(s,v+i);i+=3; }
        else if(mask&&ui_sw_white_vector(v+i)){
            size_t j=i+3;
            while(j<count&&ui_sw_white_vector(v+j))j+=3;
            ui_sw_vector_batch(s,v+i,j-i,mask);i=j;
        }else{ui_sw_triangle(s,v+i,atlas,NULL);i+=3;}
    }
    return true;
}
/* Debug-only YUV shader. The destination is straight-alpha ARGB8888, so
 * SDL can composite the video in the original draw order. No GPU readback. */
static inline void ui_sw_yuv_pixel(const struct ui_debug_yuv_draw *d,
    float u,float v,const float color[4],uint32_t *pixel)
{
    float y=fmaxf(d->min_y,ui_sw_sample_r8(&d->planes[0],u*d->uv_scale[0],v*d->uv_scale[1]));
    float cb=ui_sw_sample_r8(&d->planes[1],u*d->uv_scale[2],v*d->uv_scale[3]);
    float cr=ui_sw_sample_r8(&d->planes[2],u*d->uv_scale[2],v*d->uv_scale[3]);
    unsigned c[3];
    for (unsigned i=0;i<3;++i) {
        float rgb=fmaf(d->coeff[3][i],y,d->coeff[2][i]);
        rgb=fmaf(d->coeff[0][i],cr,rgb);
        rgb=fmaf(d->coeff[1][i],cb,rgb)*color[i];
        c[i]=ui_sw_byte(isfinite(rgb)?rgb:0);
    }
    /* The captured shader may apply a 3D LUT here. Not implemented. */
    *pixel=(ui_sw_byte(color[3])<<24)|(c[0]<<16)|(c[1]<<8)|c[2];
}

static inline float ui_sw_yuv_edge(const struct ui_debug_yuv_vertex *a,
    const struct ui_debug_yuv_vertex *b,float x,float y)
{ return (b->x-a->x)*(y-a->y)-(b->y-a->y)*(x-a->x); }

static inline void ui_sw_yuv_triangle(struct ui_sw_surface *s,
    const struct ui_debug_yuv_draw *d,unsigned i,unsigned j,unsigned k)
{
    const struct ui_debug_yuv_vertex *a=d->vertices+i,*b=d->vertices+j,*c=d->vertices+k;
    float area=ui_sw_yuv_edge(a,b,c->x,c->y);
    if (!isfinite(area)||fabsf(area)<1e-12f) return;
    int x0=(int)floorf(ui_sw_clamp(fminf(a->x,fminf(b->x,c->x)),0,1)*s->width);
    int x1=(int)ceilf(ui_sw_clamp(fmaxf(a->x,fmaxf(b->x,c->x)),0,1)*s->width);
    int y0=(int)floorf(ui_sw_clamp(fminf(a->y,fminf(b->y,c->y)),0,1)*s->height);
    int y1=(int)ceilf(ui_sw_clamp(fmaxf(a->y,fmaxf(b->y,c->y)),0,1)*s->height);
    float dx=1.0f/s->width,dy=1.0f/s->height,inv=1.0f/area;
    for (int y=y0;y<y1;++y) {
        float py=(y+0.5f)*dy;
        for (int x=x0;x<x1;++x) {
            float px=(x+0.5f)*dx;
            float p=ui_sw_yuv_edge(b,c,px,py)*inv;
            float q=ui_sw_yuv_edge(c,a,px,py)*inv;
            float t=ui_sw_yuv_edge(a,b,px,py)*inv;
            if (p<-1e-7f||q<-1e-7f||t<-1e-7f) continue;
            p*=a->inv_w; q*=b->inv_w; t*=c->inv_w;
            float denom=p+q+t;
            if (!isfinite(denom)||denom<=0) continue;
            p/=denom;q/=denom;t/=denom;
            float u=p*a->u+q*b->u+t*c->u,v=p*a->v+q*b->v+t*c->v;
            float color[4];
            for (unsigned n=0;n<4;++n) color[n]=p*a->color[n]+q*b->color[n]+t*c->color[n];
            ui_sw_yuv_pixel(d,u,v,color,&s->pixels[(size_t)y*s->width+x]);
        }
    }
}

static inline bool ui_sw_yuv_render(struct ui_sw_surface *s,const struct ui_debug_yuv_draw *d)
{
    if (!s||!s->pixels||!d||s->width<=0||s->height<=0||s->width>8192||s->height>8192) return false;
    for (unsigned i=0;i<3;++i) {
        const struct ui_debug_atlas *p=&d->planes[i];
        if (!p->pixels||p->width<=0||p->height<=0||p->pitch<p->width) return false;
    }
    memset(s->pixels,0,(size_t)s->width*s->height*sizeof(*s->pixels));
    ui_sw_yuv_triangle(s,d,0,1,2);
    ui_sw_yuv_triangle(s,d,2,1,3);
    return true;
}

#endif
