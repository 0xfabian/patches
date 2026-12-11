#ifndef __VKXS_DEVICE_H__
#define __VKXS_DEVICE_H__

#include <vulkan/vulkan.h>
#include <stdint.h>

#include <iat_patch.h>
#include <hresult.h>
#include <guid.h>

#include "command_list.h"

struct vkxs_device;
struct graphics_unknown;
struct d3d12_xbox_create_device_parameters;

/**
 * @brief Retain a reference to the device.
 *
 * @param device Device to retain.
 *
 * @return Updated reference count.
 */
unsigned int vkxs_device_ref(struct vkxs_device *device);

/**
 * @brief Release a reference to the device.
 *
 * Destroys the device when its reference count reaches zero.
 *
 * @param device Device to release.
 *
 * @return Remaining reference count.
 */
unsigned int vkxs_device_unref(struct vkxs_device *device);

/**
 * @brief Get the native Vulkan device handle.
 *
 * @param device Parent device.
 *
 * @return Borrowed Vulkan device handle.
 *
 * @note The caller must retain the device while using the handle.
 */
VkDevice vkxs_device_get_handle(struct vkxs_device *device);

/**
 * @brief Get the native physical device for capability queries.
 *
 * @param device Parent device.
 *
 * @return Borrowed Vulkan physical device handle.
 */
VkPhysicalDevice vkxs_device_get_physical_handle(struct vkxs_device *device);

/**
 * @brief Get the native queue family associated with a guest command list type.
 *
 * @param device Parent device.
 * @param type Guest command list type.
 * @param family_index Receives the native queue family index on success.
 *
 * @return Zero on success, nonzero if the type is unsupported.
 *
 * @note This does not reserve a native queue.
 */
int vkxs_device_get_queue_family(struct vkxs_device *device,
                                 enum d3d12_command_list_type type,
                                 uint32_t *family_index);

/**
 * @brief Reserve a native queue compatible with the guest command list type.
 *
 * @param device Parent device.
 * @param type Guest command list type.
 * @param queue Receives the native Vulkan queue handle.
 * @param family_index Receives the native queue family index on success.
 * @param queue_index Receives the native queue index on success.
 *
 * @return Zero on success, nonzero if no compatible queue is available.
 *
 * @note The caller must retain the device while holding the reservation.
 *       On failure, the queue handle is set to VK_NULL_HANDLE.
 */
int vkxs_device_acquire_queue(struct vkxs_device *device,
                              enum d3d12_command_list_type type,
                              VkQueue *queue,
                              uint32_t *family_index,
                              uint32_t *queue_index);

/**
 * @brief Release a native queue reservation.
 *
 * @param device Parent device.
 * @param family_index Native queue family index.
 * @param queue_index Native queue index.
 *
 * @note All work associated with the reservation must be retired first.
 */
void vkxs_device_release_queue(struct vkxs_device *device, uint32_t family_index, uint32_t queue_index);

/**
 * @brief Create an Xbox-compatible Direct3D 12 device backed by Vulkan.
 *
 * @param adapter Optional graphics adapter.
 * @param parameters Xbox device creation parameters.
 * @param iid Requested device interface.
 * @param out Receives the owned interface on success.
 *
 * @return S_OK on success, or a failure HRESULT.
 *
 * @note Release the returned interface through its COM Release method.
 *       On failure, a supplied output slot is set to NULL.
 */
HRESULT PE_MS_ABI vkxs_device_create(struct graphics_unknown *adapter,
                                     const struct d3d12_xbox_create_device_parameters *parameters,
                                     const IID *iid,
                                     void **out);

#endif /* __VKXS_DEVICE_H__ */
