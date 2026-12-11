#ifndef __VKXS_MEMORY_H__
#define __VKXS_MEMORY_H__

#include <vulkan/vulkan.h>
#include <stdint.h>

#include <hresult.h>

struct vkxs_memory_pool;
struct vkxs_memory;

/**
 * @brief Initialize the per-device registry of imported guest allocations.
 *
 * @param physical_device Native physical device.
 * @param device Native logical device with DMA-BUF import enabled.
 * @param out Receives the owned registry.
 *
 * @return Zero on success, nonzero on failure.
 */
int vkxs_memory_pool_create(VkPhysicalDevice physical_device, VkDevice device, struct vkxs_memory_pool **out);

/**
 * @brief Destroy the registry after all resources have released their backing.
 *
 * @param pool Registry to destroy, or NULL.
 */
void vkxs_memory_pool_destroy(struct vkxs_memory_pool *pool);

/**
 * @brief Import a guest range or reuse an existing compatible backing.
 *
 * @param pool Registry owning the import.
 * @param address Guest host virtual address.
 * @param size Size of the known accessible guest range.
 * @param requirements Native buffer memory requirements.
 * @param out Receives an owned backing reference.
 * @param handle Receives the borrowed native allocation.
 * @param offset Receives the binding offset within that allocation.
 *
 * @return HRESULT indicating success or failure.
 *
 * @note XMem retains a mapping lease until the last backing reference is
 *       released. The underlying physical pages are shared without copying.
 *       Physical aliases at distinct guest virtual addresses can require
 *       separate imports. GPU synchronization is not handled here.
 */
HRESULT vkxs_memory_acquire(struct vkxs_memory_pool *pool, uintptr_t address, VkDeviceSize size,
                            const VkMemoryRequirements *requirements, struct vkxs_memory **out,
                            VkDeviceMemory *handle, VkDeviceSize *offset);

/**
 * @brief Release an imported backing reference.
 *
 * @param pool Registry owning the backing.
 * @param memory Backing to release.
 *
 * @note Destroy bound buffers and retire GPU work before releasing.
 */
void vkxs_memory_release(struct vkxs_memory_pool *pool, struct vkxs_memory *memory);

#endif /* __VKXS_MEMORY_H__ */
