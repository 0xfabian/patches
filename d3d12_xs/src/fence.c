#include <vulkan/vulkan.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

#include <iat_patch.h>
#include <com.h>
#include <log.h>

#include "device.h"
#include "fence.h"

struct vkxs_fence {
    struct com_object base;

    struct vkxs_device *device;
    enum d3d12_fence_flags flags;

    VkSemaphore semaphore;
};

struct vkxs_fence_vtable {
    HRESULT (PE_MS_ABI *query_interface)(struct vkxs_fence *, const IID *, void **);
    ULONG (PE_MS_ABI *add_ref)(struct vkxs_fence *);
    ULONG (PE_MS_ABI *release)(struct vkxs_fence *);

    void (PE_MS_ABI *reserved_3_7[5])(void);

    UINT64 (PE_MS_ABI *get_completed_value)(struct vkxs_fence *);

    void (PE_MS_ABI *reserved_9_12[4])(void);
};

_Static_assert(offsetof(struct vkxs_fence, base) == 0, "COM object ABI");
_Static_assert(offsetof(struct vkxs_fence_vtable, get_completed_value) == 8 * sizeof(void *), "Invalid fence vtable offset");
_Static_assert(sizeof(struct vkxs_fence_vtable) == 13 * sizeof(void *), "Invalid fence vtable size");

static const IID iunknown_iid = GUID_INIT(0x00000000, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
static const IID fence_iid = GUID_INIT(0x0a753dcf, 0xc4d8, 0x4b91, 0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76);

static bool vkxs_fence_supports_interface(const IID *iid)
{
    return guid_equal(iid, &iunknown_iid) ||
           guid_equal(iid, &fence_iid);
}

static void vkxs_fence_destroy(struct vkxs_fence *fence)
{
    /* TODO: Retain fences referenced by outstanding submissions. */
    vkDestroySemaphore(vkxs_device_get_handle(fence->device), fence->semaphore, NULL);
    vkxs_device_unref(fence->device);

    free(fence);
}

static HRESULT PE_MS_ABI vkxs_fence_query_interface(struct vkxs_fence *fence, const IID *iid, void **out)
{
    log_dbg("ID3D12Fence::QueryInterface: this=%p iid=%p out=%p", (void *)fence, (void *)iid, (void *)out);

    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!vkxs_fence_supports_interface(iid))
        return E_NOINTERFACE;

    com_object_add_ref(&fence->base);
    *out = fence;

    return S_OK;
}

static ULONG PE_MS_ABI vkxs_fence_add_ref(struct vkxs_fence *fence)
{
    unsigned int refs = com_object_add_ref(&fence->base);

    log_dbg("ID3D12Fence::AddRef: this=%p refs=%u", (void *)fence, refs);

    return refs;
}

static ULONG PE_MS_ABI vkxs_fence_release(struct vkxs_fence *fence)
{
    log_dbg("ID3D12Fence::Release: this=%p", (void *)fence);

    unsigned int refs = com_object_release(&fence->base);

    if (refs == 0)
        vkxs_fence_destroy(fence);

    return refs;
}

static UINT64 PE_MS_ABI vkxs_fence_get_completed_value(struct vkxs_fence *fence)
{
    log_dbg("ID3D12Fence::GetCompletedValue: this=%p", (void *)fence);

    uint64_t value = 0;
    VkResult result = vkGetSemaphoreCounterValue(vkxs_device_get_handle(fence->device), fence->semaphore, &value);

    if (result != VK_SUCCESS) {
        log_err("vkGetSemaphoreCounterValue failed: %d", (int)result);
        return UINT64_MAX;
    }

    return value;
}

static const struct vkxs_fence_vtable fence_vtable = {
    .query_interface = vkxs_fence_query_interface,
    .add_ref = vkxs_fence_add_ref,
    .release = vkxs_fence_release,
    .get_completed_value = vkxs_fence_get_completed_value,
};

HRESULT vkxs_fence_create(struct vkxs_device *device,
                          UINT64 initial_value,
                          enum d3d12_fence_flags flags,
                          const IID *iid,
                          void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!vkxs_fence_supports_interface(iid))
        return E_NOINTERFACE;

    if (flags != D3D12_FENCE_FLAG_NONE && flags != D3D12_FENCE_FLAG_SHARED) {
        log_warn("Unsupported fence flags: %#x", (unsigned int)flags);
        return E_NOTIMPL;
    }

    struct vkxs_fence *fence = calloc(1, sizeof(*fence));

    if (fence == NULL)
        return E_OUTOFMEMORY;

    /*
     * Unlike a binary VkFence, a timeline semaphore supports counter-valued
     * waits and signals across queues. D3D12 also permits counter rewinds;
     * TODO: Translate those semantics before implementing guest signaling.
     */
    const VkSemaphoreTypeCreateInfo type_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = initial_value,
    };
    const VkSemaphoreCreateInfo semaphore_info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &type_info,
    };

    VkResult result = vkCreateSemaphore(vkxs_device_get_handle(device), &semaphore_info, NULL, &fence->semaphore);

    if (result != VK_SUCCESS) {
        log_err("vkCreateSemaphore failed: %d", (int)result);
        free(fence);
        return result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY ? E_OUTOFMEMORY : E_FAIL;
    }

    com_object_init(&fence->base, &fence_vtable);
    vkxs_device_ref(device);

    fence->device = device;
    fence->flags = flags;

    *out = fence;

    log_dbg("Created fence: object=%p initial_value=%llu flags=%#x", (void *)fence,
            (unsigned long long)initial_value, (unsigned int)flags);

    return S_OK;
}
