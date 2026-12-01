#ifndef UI_DEBUG_FRAME_H
#define UI_DEBUG_FRAME_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>

/* Translated UI draw packets. Coordinates are normalized unless a guest
 * position transform is attached. No host software rasterizer is used. */
enum ui_debug_mode { UI_DEBUG_SOLID, UI_DEBUG_SDF_R8, UI_DEBUG_VECTOR_COVERAGE, UI_DEBUG_SHADER_VECTOR, UI_DEBUG_SHADER_RGBA, UI_DEBUG_SHADER_ALPHA, UI_DEBUG_SHADER_DITHER, UI_DEBUG_SHADER_MODULATE, UI_DEBUG_SHADER_SRGB, UI_DEBUG_CLEAR, UI_DEBUG_CALIBRATION };
/* Immutable RGBA8 image snapshot; owned by the first vertex of a draw. */
struct ui_debug_image { atomic_uint refs; unsigned width,height; uint64_t address; uint8_t pixels[]; };
struct ui_debug_vertex {
    float x,y,r,g,b,a; float u,v,coverage,opacity; enum ui_debug_mode mode;
    float add[4],mul[4];
    struct ui_debug_image *image;
    bool image_owner;
    struct ui_debug_image *image2;
    uint64_t target, source, source2;
    unsigned target_width, target_height;
    float clip[4]; /* target-normalized rectangle */
    uint8_t blend; /* 0 source-over, 1 premultiplied, 2 replace, 3 src-alpha for alpha */
    bool draw_start, has_clip;
    /* Original indexed UI vertex identity and position transform, retained
     * for the native GPU backend. Other reconstructed draws leave these zero. */
    bool gpu_indexed, gpu_transform;
    uint16_t gpu_index;
    float guest_xy[2], position_rows[8], gpu_viewport[4];
};
static inline void ui_debug_image_release(struct ui_debug_image *im)
{ if(im && atomic_fetch_sub_explicit(&im->refs,1,memory_order_acq_rel)==1) free(im); }
static inline void ui_debug_vertices_retain(const struct ui_debug_vertex *v,size_t n)
{ for(size_t i=0;i<n;++i) if(v[i].image_owner) { if(v[i].image) atomic_fetch_add_explicit(&v[i].image->refs,1,memory_order_relaxed); if(v[i].image2) atomic_fetch_add_explicit(&v[i].image2->refs,1,memory_order_relaxed); } }
static inline void ui_debug_vertices_release(const struct ui_debug_vertex *v,size_t n)
{ for(size_t i=0;i<n;++i) if(v[i].image_owner) { ui_debug_image_release(v[i].image); ui_debug_image_release(v[i].image2); } }

struct ui_debug_atlas { uint8_t *pixels; int width,height,pitch; };

#define UI_DEBUG_MAX_VIDEO_DRAWS 8u
#define UI_DEBUG_MAX_PLANE_BYTES (32u*1024u*1024u)
#define UI_DEBUG_MAX_FRAME_VIDEO_BYTES (128u*1024u*1024u)
struct ui_debug_yuv_vertex { float x,y,inv_w,u,v,color[4]; };
struct ui_debug_yuv_draw {
    struct ui_debug_yuv_vertex vertices[4];
    struct ui_debug_atlas planes[3]; /* Y, Cb, Cr; owned by the frame */
    float coeff[4][4]; /* Cr, Cb, offset, Y */
    float uv_scale[4], min_y;
    bool lut_omitted;
    size_t ui_before; /* number of UI vertices preceding this draw */
};
struct ui_debug_frame {
    struct ui_debug_vertex *vertices;
    size_t count, video_count;
    uint64_t present_address;
    struct ui_debug_yuv_draw video[UI_DEBUG_MAX_VIDEO_DRAWS];
};
static inline void ui_debug_yuv_free(struct ui_debug_yuv_draw *draw)
{
    for (unsigned i=0;i<3;++i) { free(draw->planes[i].pixels); draw->planes[i].pixels=NULL; }
}
static inline void ui_debug_frame_free(struct ui_debug_frame *frame)
{
    ui_debug_vertices_release(frame->vertices,frame->count);
    free(frame->vertices);
    for (size_t i=0;i<frame->video_count;++i) ui_debug_yuv_free(&frame->video[i]);
    *frame=(struct ui_debug_frame){0};
}
/* SDL owner thread; transfers ownership to caller, including empty frames. */
bool guest_window_take_debug_frame(struct ui_debug_frame *frame);
/* Legacy geometry-only consumer; caller frees *vertices. */
bool guest_window_take_ui_frame(struct ui_debug_vertex **vertices, size_t *count);
#endif
