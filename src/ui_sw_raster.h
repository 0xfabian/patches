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

static inline bool ui_sw_white_vector(const struct ui_debug_vertex *v)
{
    for(unsigned i=0;i<3;i++)if(v[i].mode!=UI_DEBUG_VECTOR_COVERAGE||!ui_sw_valid_vertex(v+i))return false;
    return true;
}

/* Render contiguous white glyph batches into a mask, add a one-pixel black
 * outline, then composite white fill. No glyph strings or screen locations
 * are hard-coded. This is a geometry-derived approximation, not atlas SDF. */
static inline void ui_sw_vector_batch(struct ui_sw_surface *s,const struct ui_debug_vertex *v,size_t n,uint8_t *mask)
{
    struct ui_sw_rect r=ui_sw_bounds(v,n,s->width,s->height);
    if(r.x0>=r.x1||r.y0>=r.y1)return;
    struct ui_sw_rect b=r;
    if(b.x0>0)b.x0--;
    if(b.y0>0)b.y0--;
    if(b.x1<s->width)b.x1++;
    if(b.y1<s->height)b.y1++;
    for(int y=b.y0;y<b.y1;y++)memset(mask+(size_t)y*s->width+b.x0,0,(size_t)(b.x1-b.x0));
    for(size_t i=0;i<n;i+=3)ui_sw_triangle(s,v+i,NULL,mask);
    for(int y=b.y0;y<b.y1;y++)for(int x=b.x0;x<b.x1;x++){
        size_t i=(size_t)y*s->width+x;
        unsigned fill=mask[i],outer=fill;
        for(int dy=-1;dy<=1;dy++)for(int dx=-1;dx<=1;dx++){
            int xx=x+dx,yy=y+dy;
            if(xx<b.x0||xx>=b.x1||yy<b.y0||yy>=b.y1)continue;
            unsigned z=mask[(size_t)yy*s->width+xx];
            if(dx&&dy)z=z*181/255; /* soften diagonals */
            if(z>outer)outer=z;
        }
        float white=fill/255.0f,alpha=outer/255.0f;
        ui_sw_blend(s->pixels+i,white,white,white,alpha);
    }
}

static inline bool ui_sw_render(struct ui_sw_surface *s,const struct ui_debug_vertex *v,size_t count,
                                const struct ui_debug_atlas *atlas,uint8_t *mask)
{
    if(!s||!s->pixels||s->width<=0||s->height<=0||s->width>8192||s->height>8192||count%3||(count&&!v))return false;
    size_t n=(size_t)s->width*s->height;
    for(size_t i=0;i<n;i++)s->pixels[i]=0xff000000u;
    for(size_t i=0;i<count;){
        if(mask&&ui_sw_white_vector(v+i)){
            size_t j=i+3;
            while(j<count&&ui_sw_white_vector(v+j))j+=3;
            ui_sw_vector_batch(s,v+i,j-i,mask);i=j;
        }else{ui_sw_triangle(s,v+i,atlas,NULL);i+=3;}
    }
    return true;
}
#endif
