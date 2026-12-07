#ifndef D3D12_XS_FORMAT_H
#define D3D12_XS_FORMAT_H

#include "internal/types.h"

/* Internal entry points owned by format.c. */
D3D12_INTERNAL VkFormat vulkan_format_from_dxgi(unsigned f);
D3D12_INTERNAL unsigned dxgi_format_family(unsigned format);
D3D12_INTERNAL bool dxgi_views_compatible(unsigned resource_format, unsigned view_format);
D3D12_INTERNAL bool vulkan_format_is_uint(VkFormat format);
D3D12_INTERNAL bool vulkan_format_is_sint(VkFormat format);
D3D12_INTERNAL bool vulkan_format_is_integer(VkFormat format);
D3D12_INTERNAL bool vulkan_format_is_srgb(VkFormat f);
D3D12_INTERNAL unsigned dxgi_format_block_bytes(unsigned f, bool *bc);
D3D12_INTERNAL unsigned image_mip_extent(unsigned extent, unsigned mip);
D3D12_INTERNAL unsigned image_mip_count(const struct vulkan_image_desc *description);
D3D12_INTERNAL bool image_mip_rows(const struct vulkan_image_desc *description, unsigned mip,
                                   size_t *row_bytes, size_t *rows);
D3D12_INTERNAL bool format_block_info(uint32_t format, struct d3d12_format_block *block);
D3D12_INTERNAL bool multiply_u64(uint64_t *value, uint64_t factor);
D3D12_INTERNAL bool add_u64(uint64_t *value, uint64_t amount);
D3D12_INTERNAL bool align_up_u64(uint64_t value, uint64_t alignment, uint64_t *result);

#endif
