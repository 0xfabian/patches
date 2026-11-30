#ifndef UI_DEBUG_FRAME_H
#define UI_DEBUG_FRAME_H
#include <stdbool.h>
#include <stddef.h>

/* x/y normalized to [0,1] for the captured full-screen viewport; may extend
 * outside the viewport for clipping. One consecutive triple per triangle. */
struct ui_debug_vertex { float x, y, r, g, b, a; };
/* Same process as the D3D12 emulation. Call on the SDL owner thread.
 * True means a new frame (count may be zero). Caller frees *vertices. */
bool guest_window_take_ui_frame(struct ui_debug_vertex **vertices, size_t *count);
#endif
