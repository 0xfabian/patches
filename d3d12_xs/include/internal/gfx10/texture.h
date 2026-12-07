#ifndef D3D12_XS_GFX10_TEXTURE_H
#define D3D12_XS_GFX10_TEXTURE_H

#include "internal/types.h"

/* Internal entry points owned by gfx10/texture.c. */
D3D12_INTERNAL unsigned ui_tile_offset(unsigned mode, unsigned bytes, bool rbplus, unsigned x, unsigned y);
D3D12_INTERNAL bool guest_texture_level_layout(unsigned width, unsigned height, unsigned levels,
                                               unsigned mip, unsigned mode, unsigned bytes,
                                               bool compressed, unsigned linear_pitch,
                                               struct guest_texture_level *level);
D3D12_INTERNAL bool detile_guest_level(struct xbox_device *device, uint64_t base,
                                       const struct guest_texture_level *level, unsigned mode,
                                       unsigned bytes, bool compressed, void *linear);

#endif
