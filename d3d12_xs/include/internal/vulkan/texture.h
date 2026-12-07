#ifndef D3D12_XS_VULKAN_TEXTURE_H
#define D3D12_XS_VULKAN_TEXTURE_H

#include "internal/types.h"

/* Internal entry points owned by vulkan/texture.c. */
D3D12_INTERNAL void cache_finish(struct vulkan_command_segment *segment, bool ok);
D3D12_INTERNAL bool command_segment_upload_image_region(struct vulkan_command_segment *segment,
                                                        struct vulkan_image_backing *image,
                                                        unsigned mip, unsigned x, unsigned y,
                                                        unsigned width, unsigned height,
                                                        const void *raw, size_t source_pitch,
                                                        void *context, guest_memory_read_fn read,
                                                        uint64_t address);
D3D12_INTERNAL struct vulkan_image_backing *
command_segment_texture(struct vulkan_command_segment *segment,
                        const struct vulkan_image_desc *description,
                        const void *raw,
                        size_t n,
                        size_t pitch);
D3D12_INTERNAL struct vulkan_image_backing *
command_segment_dynamic_texture(struct vulkan_command_segment *segment,
                                const struct vulkan_image_desc *description,
                                void *ctx,
                                guest_memory_read_fn read,
                                uint64_t va,
                                size_t pitch);

#endif
