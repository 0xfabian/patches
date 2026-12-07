#ifndef D3D12_XS_GFX10_DESCRIPTOR_H
#define D3D12_XS_GFX10_DESCRIPTOR_H

#include "internal/types.h"

/* Internal entry points owned by gfx10/descriptor.c. */
D3D12_INTERNAL bool gfx10_buffer_views_enabled(void);
D3D12_INTERNAL bool gfx10_build_buffer_view(const struct xbox_resource *resource,
                                            uint32_t format,
                                            uint32_t mapping,
                                            uint64_t first,
                                            uint32_t count,
                                            uint32_t structure_stride,
                                            uint32_t flags,
                                            uint32_t words[8]);
D3D12_INTERNAL bool gfx10_image_format(uint32_t dxgi, uint32_t *bytes, uint32_t *code, uint32_t *channels);
D3D12_INTERNAL bool gfx10_micro_mip_size(
    uint64_t width, uint32_t height, uint32_t bytes, uint32_t levels, uint64_t *out);
D3D12_INTERNAL bool
gfx10_volume_4k_size(uint64_t width, uint32_t height, uint32_t depth, uint32_t bytes, uint64_t *out);
D3D12_INTERNAL uint32_t gfx10_view_dword(const void *data, unsigned index);
D3D12_INTERNAL const char *gfx10_build_image_view(const struct xbox_resource *r,
                                                  uint32_t format,
                                                  uint32_t dim,
                                                  uint32_t mapping,
                                                  const void *data,
                                                  bool uav,
                                                  uint32_t words[8]);
D3D12_INTERNAL void gfx10_store_image_view(const char *kind, uint64_t destination, const uint32_t words[8]);
D3D12_INTERNAL void gfx10_log_view(const char *kind,
                                   const struct xbox_resource *r,
                                   uint32_t format,
                                   uint32_t dimension,
                                   uint64_t destination,
                                   const char *reason);
D3D12_INTERNAL const char *gfx10_build_raw_srv_x(const struct d3d12_resource_desc *description,
                                                 const struct d3d12_raw_srv_desc_x *raw_view,
                                                 uint32_t words[8]);
D3D12_INTERNAL bool native_format(unsigned code, unsigned *dx, unsigned *b, unsigned *channels, bool *bc);

#endif
