#ifndef D3D12_XS_VULKAN_COMMAND_H
#define D3D12_XS_VULKAN_COMMAND_H

#include "internal/types.h"

/* Internal entry points owned by vulkan/command.c. */
D3D12_INTERNAL void command_segment_end_rendering(struct vulkan_command_segment *segment);
/* For an already validated open segment: end rendering and optionally emit
 * the existing all-commands memory barrier. Does not mark work on its own. */
D3D12_INTERNAL VkCommandBuffer command_segment_begin_commands(
    struct vulkan_command_segment *segment, bool synchronize);
D3D12_INTERNAL void vulkan_memory_barrier(VkCommandBuffer c);
D3D12_INTERNAL bool command_segment_retain_image(struct vulkan_command_segment *segment,
                                                 struct vulkan_image_backing *i);
D3D12_INTERNAL struct vulkan_command_segment *command_segment_create(unsigned type);
D3D12_INTERNAL void command_segment_retain(struct vulkan_command_segment *segment);
D3D12_INTERNAL void command_segment_release(struct vulkan_command_segment *segment);
D3D12_INTERNAL bool command_segment_close(struct vulkan_command_segment *segment);
D3D12_INTERNAL bool command_segment_buffer_info(struct vulkan_command_segment *segment,
                                                struct vulkan_upload_slice b,
                                                VkDescriptorBufferInfo *info);
D3D12_INTERNAL bool vulkan_record_draw(struct vulkan_command_segment *segment,
                                       const struct vulkan_draw_parameters *draw);
D3D12_INTERNAL bool command_segment_clear_color(struct vulkan_command_segment *segment,
                                                struct vulkan_image_backing *image,
                                                const float c[4],
                                                unsigned n,
                                                const struct vulkan_rect *rects);
D3D12_INTERNAL bool command_segment_clear_depth(struct vulkan_command_segment *segment,
                                                struct vulkan_image_backing *image,
                                                unsigned flags,
                                                float depth,
                                                uint8_t stencil,
                                                unsigned n,
                                                const struct vulkan_rect *rects);
D3D12_INTERNAL bool image_copy_region_valid(const struct vulkan_image_backing *image,
                                            unsigned mip, unsigned x, unsigned y,
                                            unsigned width, unsigned height);
D3D12_INTERNAL bool command_segment_copy_image_region(struct vulkan_command_segment *segment,
                                                      struct vulkan_image_backing *destination,
                                                      unsigned destination_mip, unsigned dx, unsigned dy,
                                                      struct vulkan_image_backing *source,
                                                      unsigned source_mip, unsigned sx, unsigned sy,
                                                      unsigned width, unsigned height);
D3D12_INTERNAL bool command_segment_copy_image(struct vulkan_command_segment *segment,
                                               struct vulkan_image_backing *destination,
                                               struct vulkan_image_backing *source);

#endif
