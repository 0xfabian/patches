#ifndef LOADER_GPU_BACKEND_H
#define LOADER_GPU_BACKEND_H
#include "ui_debug_frame.h"
/* Host thread only. Output is tightly packed RGBA8, caller owns pixels. */
struct gpu_frame_pixels { unsigned width, height; unsigned char *pixels; };
bool guest_gpu_render_frame(const struct ui_debug_frame *, unsigned, unsigned,
                            struct gpu_frame_pixels *);
#endif
