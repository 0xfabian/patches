#ifndef D3D12_XS_VULKAN_IMAGE_H
#define D3D12_XS_VULKAN_IMAGE_H

#include "internal/types.h"

/* Internal entry points owned by vulkan/image.c. */
D3D12_INTERNAL VkImageSubresourceRange image_backing_subresource_range(const struct vulkan_image_backing *i);
D3D12_INTERNAL void vulkan_image_barrier(VkCommandBuffer c,
                                         struct vulkan_image_backing *i,
                                         VkImageLayout old,
                                         VkImageLayout new);
D3D12_INTERNAL VkImageView image_backing_create_view(struct vulkan_image_backing *i, VkComponentMapping m);
D3D12_INTERNAL struct vulkan_image_backing *
image_backing_create(const struct vulkan_image_desc *description);
D3D12_INTERNAL void image_backing_retain(struct vulkan_image_backing *i);
D3D12_INTERNAL void image_backing_release(struct vulkan_image_backing *i);
D3D12_INTERNAL VkFormat sampled_image_format(const struct vulkan_sampled_image *binding);
D3D12_INTERNAL VkImageView sample_view(const struct vulkan_sampled_image *binding);

#endif
