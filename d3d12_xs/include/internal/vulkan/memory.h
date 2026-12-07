#ifndef D3D12_XS_VULKAN_MEMORY_H
#define D3D12_XS_VULKAN_MEMORY_H

#include "internal/types.h"

/* Internal entry points owned by vulkan/memory.c. */
D3D12_INTERNAL bool
vulkan_allocate_memory(VkMemoryRequirements req, VkMemoryPropertyFlags flags, VkDeviceMemory *out);
D3D12_INTERNAL struct upload_page *upload_new_kind(size_t n, bool geometry);
D3D12_INTERNAL void upload_retain(struct upload_page *p);
D3D12_INTERNAL void upload_put(struct upload_page *p);
D3D12_INTERNAL void descriptor_put(struct descriptor_page *p);
/* The descriptor set is owned by the segment and retires with it. */
D3D12_INTERNAL VkDescriptorSet command_segment_allocate_descriptor_set(
    struct vulkan_command_segment *segment, VkDescriptorSetLayout layout);
D3D12_INTERNAL struct vulkan_upload_slice command_segment_upload_from(struct vulkan_command_segment *segment,
                                                                      struct upload_page **pages, size_t n);
D3D12_INTERNAL struct vulkan_upload_slice command_segment_upload(struct vulkan_command_segment *segment,
                                                                 size_t n);
D3D12_INTERNAL bool command_segment_defer_read(struct vulkan_command_segment *segment,
                                               void *ctx,
                                               guest_memory_read_fn read,
                                               uint64_t va,
                                               void *dest,
                                               size_t bytes);
D3D12_INTERNAL struct vulkan_upload_slice
command_segment_upload_guest(struct vulkan_command_segment *segment,
                             void *ctx,
                             guest_memory_read_fn read,
                             uint64_t va,
                             size_t n);
D3D12_INTERNAL bool upload_rows_later(struct vulkan_command_segment *segment,
                                      void *ctx,
                                      guest_memory_read_fn read,
                                      uint64_t va,
                                      void *dst,
                                      size_t bytes,
                                      size_t rows,
                                      size_t sp,
                                      size_t dp);
D3D12_INTERNAL bool run_pending_read(struct pending_read *p);
D3D12_INTERNAL struct upload_page *
upload_owner(struct vulkan_command_segment *segment, const void *ptr, size_t *off);

#endif
