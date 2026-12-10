#ifndef __VKXS_COMMAND_ALLOCATOR_H__
#define __VKXS_COMMAND_ALLOCATOR_H__

#include <vulkan/vulkan.h>

#include <hresult.h>
#include <guid.h>

#include "command_list.h"

struct vkxs_device;
struct vkxs_command_allocator;

/**
 * @brief Create a guest command allocator backed by a Vulkan command pool.
 *
 * @param device Parent device.
 * @param type Guest command list type.
 * @param iid Requested interface identifier.
 * @param out Receives the owned allocator interface on success.
 *
 * @return HRESULT indicating success or failure.
 *
 * @note The allocator retains the device. It does not reserve a native queue.
 *       On failure, a supplied output slot is set to NULL.
 */
HRESULT vkxs_command_allocator_create(struct vkxs_device *device,
                                      enum d3d12_command_list_type type,
                                      const IID *iid,
                                      void **out);

/**
 * @brief Allocate and begin recording a primary command buffer.
 *
 * @param allocator Command allocator.
 * @param device Expected parent device.
 * @param type Expected guest command list type.
 * @param out Receives the recording command buffer on success.
 *
 * @return HRESULT indicating success or failure.
 *
 * @note Success retains the allocator until vkxs_command_allocator_free_buffer().
 *       Only one command buffer may be recording per allocator.
 */
HRESULT vkxs_command_allocator_begin_buffer(struct vkxs_command_allocator *allocator,
                                            struct vkxs_device *device,
                                            enum d3d12_command_list_type type,
                                            VkCommandBuffer *out);

/**
 * @brief Acquire exclusive access to an actively recording command buffer.
 *
 * @param allocator Command allocator.
 * @param buffer Expected recording command buffer.
 *
 * @return Zero on success, nonzero if the buffer is not recording.
 *
 * @note On success, the caller must call vkxs_command_allocator_unlock_recording()
 *       after recording native commands. On failure, no lock is held.
 */
int vkxs_command_allocator_lock_recording(struct vkxs_command_allocator *allocator, VkCommandBuffer buffer);

/**
 * @brief Release command pool access acquired by lock_recording().
 *
 * @param allocator Command allocator.
 */
void vkxs_command_allocator_unlock_recording(struct vkxs_command_allocator *allocator);

/**
 * @brief Finish recording a command buffer allocated by this allocator.
 *
 * @param allocator Command allocator.
 * @param buffer Recording command buffer.
 *
 * @return HRESULT indicating success or failure.
 */
HRESULT vkxs_command_allocator_end_buffer(struct vkxs_command_allocator *allocator, VkCommandBuffer buffer);

/**
 * @brief Free a command buffer and release its retained allocator reference.
 *
 * @param allocator Command allocator.
 * @param buffer Command buffer returned by vkxs_command_allocator_begin_buffer().
 *
 * @note The buffer must not be pending on a native queue. Submission and
 *       retirement must enforce this before the buffer can be freed.
 */
void vkxs_command_allocator_free_buffer(struct vkxs_command_allocator *allocator, VkCommandBuffer buffer);

#endif /* __VKXS_COMMAND_ALLOCATOR_H__ */
