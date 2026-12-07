#ifndef D3D12_XS_VULKAN_PRESENT_H
#define D3D12_XS_VULKAN_PRESENT_H

#include "internal/types.h"

/* Internal entry points owned by vulkan/present.c. */
D3D12_INTERNAL void queue_destroy_presentation(struct xbox_command_queue *command_queue);
D3D12_INTERNAL bool queue_present_vulkan(struct xbox_command_queue *command_queue,
                                         struct vulkan_image_backing *image);

#endif
