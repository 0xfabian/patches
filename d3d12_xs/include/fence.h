#ifndef __VKXS_FENCE_H__
#define __VKXS_FENCE_H__

#include <win_types.h>
#include <hresult.h>
#include <guid.h>

enum d3d12_fence_flags {
    D3D12_FENCE_FLAG_NONE = 0,
    D3D12_FENCE_FLAG_SHARED = 1,
    D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER = 2,
    D3D12_FENCE_FLAG_NON_MONITORED = 4,
};

_Static_assert(sizeof(enum d3d12_fence_flags) == 4, "Invalid fence flags ABI");

struct vkxs_fence;
struct vkxs_device;

/**
 * @brief Create a guest fence backed by a Vulkan timeline semaphore.
 *
 * @param device Parent device.
 * @param initial_value Initial fence value.
 * @param flags Guest fence flags.
 * @param iid Requested interface identifier.
 * @param out Receives the owned fence interface on success.
 *
 * @return HRESULT indicating success or failure.
 *
 * @note The fence retains the device. Shared fences currently support
 *       in-process use only; external handle export is not implemented.
 */
HRESULT vkxs_fence_create(struct vkxs_device *device,
                          UINT64 initial_value,
                          enum d3d12_fence_flags flags,
                          const IID *iid,
                          void **out);

#endif /* __VKXS_FENCE_H__ */
