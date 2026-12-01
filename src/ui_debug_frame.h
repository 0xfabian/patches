#ifndef UI_DEBUG_FRAME_H
#define UI_DEBUG_FRAME_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/* Existing UI triangles use normalized window coordinates and straight RGBA.
 * The additional fields keep the optional standalone UI raster header usable. */
enum ui_debug_mode { UI_DEBUG_SOLID, UI_DEBUG_SDF_R8, UI_DEBUG_VECTOR_COVERAGE };
struct ui_debug_vertex { float x,y,r,g,b,a; float u,v,coverage,opacity; enum ui_debug_mode mode; };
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
    struct ui_debug_yuv_draw video[UI_DEBUG_MAX_VIDEO_DRAWS];
};
static inline void ui_debug_yuv_free(struct ui_debug_yuv_draw *draw)
{
    for (unsigned i=0;i<3;++i) { free(draw->planes[i].pixels); draw->planes[i].pixels=NULL; }
}
static inline void ui_debug_frame_free(struct ui_debug_frame *frame)
{
    free(frame->vertices);
    for (size_t i=0;i<frame->video_count;++i) ui_debug_yuv_free(&frame->video[i]);
    *frame=(struct ui_debug_frame){0};
}
/* SDL owner thread; transfers ownership to caller, including empty frames. */
bool guest_window_take_debug_frame(struct ui_debug_frame *frame);
/* Legacy geometry-only consumer; caller frees *vertices. */
bool guest_window_take_ui_frame(struct ui_debug_vertex **vertices, size_t *count);
#endif
