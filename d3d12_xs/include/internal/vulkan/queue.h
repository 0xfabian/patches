#ifndef D3D12_XS_VULKAN_QUEUE_H
#define D3D12_XS_VULKAN_QUEUE_H

#include "internal/types.h"

/* Internal entry points owned by vulkan/queue.c. */
extern D3D12_INTERNAL pthread_mutex_t queue_lock;
D3D12_INTERNAL bool vulkan_begin_command_buffer(VkCommandPool *pool, VkCommandBuffer *cmd);
D3D12_INTERNAL bool vulkan_submit_command_buffer(VkQueue target_queue, VkCommandBuffer cmd,
                                                 VkFence fence, VkSemaphore signal);
D3D12_INTERNAL bool queue_wait_vulkan(struct xbox_command_queue *command_queue);
D3D12_INTERNAL void queue_destroy_vulkan_state(struct xbox_command_queue *command_queue);
D3D12_INTERNAL bool queue_submit_segment_with_signal(struct xbox_command_queue *command_queue,
                                                     struct vulkan_command_segment *segment,
                                                     VkSemaphore signal);
D3D12_INTERNAL bool queue_submit_segment(struct xbox_command_queue *command_queue,
                                         struct vulkan_command_segment *segment);

#endif
