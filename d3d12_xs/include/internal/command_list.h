#ifndef D3D12_XS_COMMAND_LIST_H
#define D3D12_XS_COMMAND_LIST_H

#include "internal/types.h"

/* Internal entry points owned by command_list.c. */
/* Get the segment for the current command-list recording position. */
D3D12_INTERNAL struct vulkan_command_segment *command_list_split_vulkan_segment(struct xbox_command_list *list);
D3D12_INTERNAL struct vulkan_command_segment *command_list_get_vulkan_segment(struct xbox_command_list *l);
D3D12_INTERNAL struct vulkan_command_segment *command_list_get_ui_segment(
    struct xbox_command_list *l, struct vulkan_image_backing *target, bool eligible);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_command_list_x(struct xbox_device *device,
                                                              const struct d3d12_command_list_desc_x *desc,
                                                              struct xbox_command_allocator *allocator,
                                                              void *pipeline_state,
                                                              const uint8_t *iid,
                                                              void **out);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_command_list_pc(struct xbox_device *device,
                                                               uint32_t node,
                                                               uint32_t type,
                                                               struct xbox_command_allocator *allocator,
                                                               void *pipeline,
                                                               const uint8_t *iid,
                                                               void **out);

#endif
