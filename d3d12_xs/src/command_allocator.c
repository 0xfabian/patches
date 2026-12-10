#include <vulkan/vulkan.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

#include <win_types.h>
#include <iat_patch.h>
#include <com.h>
#include <log.h>

#include "command_allocator.h"
#include "device.h"

struct vkxs_command_allocator {
    struct com_object base;

    struct vkxs_device *device;
    enum d3d12_command_list_type type;
    uint32_t family_index;

    VkCommandPool pool;
    pthread_mutex_t lock;
    VkCommandBuffer recording;
};

struct vkxs_command_allocator_vtable {
    HRESULT (PE_MS_ABI *query_interface)(struct vkxs_command_allocator *, const IID *, void **);
    ULONG (PE_MS_ABI *add_ref)(struct vkxs_command_allocator *);
    ULONG (PE_MS_ABI *release)(struct vkxs_command_allocator *);

    void (PE_MS_ABI *reserved_3_9[7])(void);
};

_Static_assert(offsetof(struct vkxs_command_allocator, base) == 0, "COM object ABI");
_Static_assert(sizeof(struct vkxs_command_allocator_vtable) == 10 * sizeof(void *), "Invalid command allocator vtable size");

static const IID iunknown_iid = GUID_INIT(0x00000000, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
static const IID command_allocator_iid = GUID_INIT(0x6102dee4, 0xaf59, 0x4b09, 0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24);

static bool vkxs_command_allocator_supports_interface(const IID *iid)
{
    return guid_equal(iid, &iunknown_iid) ||
           guid_equal(iid, &command_allocator_iid);
}

static void vkxs_command_allocator_destroy(struct vkxs_command_allocator *allocator)
{
    /*
     * Destroying a Vulkan command pool implicitly frees all its buffers.
     * Each live recording therefore retains this allocator.
     * TODO: Keep those references until pending GPU work retires as well.
     */
    vkDestroyCommandPool(vkxs_device_get_handle(allocator->device), allocator->pool, NULL);
    pthread_mutex_destroy(&allocator->lock);
    vkxs_device_unref(allocator->device);

    free(allocator);
}

static HRESULT PE_MS_ABI vkxs_command_allocator_query_interface(struct vkxs_command_allocator *allocator,
                                                                const IID *iid,
                                                                void **out)
{
    log_dbg("ID3D12CommandAllocator::QueryInterface: this=%p iid=%p out=%p", (void *)allocator, (void *)iid, (void *)out);

    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!vkxs_command_allocator_supports_interface(iid))
        return E_NOINTERFACE;

    com_object_add_ref(&allocator->base);
    *out = allocator;

    return S_OK;
}

static ULONG PE_MS_ABI vkxs_command_allocator_add_ref(struct vkxs_command_allocator *allocator)
{
    unsigned int refs = com_object_add_ref(&allocator->base);

    log_dbg("ID3D12CommandAllocator::AddRef: this=%p refs=%u", (void *)allocator, refs);

    return refs;
}

static ULONG PE_MS_ABI vkxs_command_allocator_release(struct vkxs_command_allocator *allocator)
{
    log_dbg("ID3D12CommandAllocator::Release: this=%p", (void *)allocator);

    unsigned int refs = com_object_release(&allocator->base);

    if (refs == 0)
        vkxs_command_allocator_destroy(allocator);

    return refs;
}

static const struct vkxs_command_allocator_vtable command_allocator_vtable = {
    .query_interface = vkxs_command_allocator_query_interface,
    .add_ref = vkxs_command_allocator_add_ref,
    .release = vkxs_command_allocator_release,
};

HRESULT vkxs_command_allocator_create(struct vkxs_device *device,
                                      enum d3d12_command_list_type type,
                                      const IID *iid,
                                      void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!vkxs_command_allocator_supports_interface(iid))
        return E_NOINTERFACE;

    uint32_t family_index;

    if (vkxs_device_get_queue_family(device, type, &family_index) != 0)
        return E_NOTIMPL;

    struct vkxs_command_allocator *allocator = calloc(1, sizeof(*allocator));

    if (allocator == NULL)
        return E_OUTOFMEMORY;

    if (pthread_mutex_init(&allocator->lock, NULL) != 0) {
        log_err("Failed to initialize command allocator lock");
        free(allocator);
        return E_FAIL;
    }

    /*
     * Command pools belong to a queue family, not to an individual queue.
     * Use the same family selection as guest command queue creation.
     */
    const VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family_index,
    };

    VkResult result = vkCreateCommandPool(vkxs_device_get_handle(device), &pool_info, NULL, &allocator->pool);

    if (result != VK_SUCCESS) {
        log_err("vkCreateCommandPool failed: %d", (int)result);
        pthread_mutex_destroy(&allocator->lock);
        free(allocator);

        if (result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY)
            return E_OUTOFMEMORY;

        return E_FAIL;
    }

    com_object_init(&allocator->base, &command_allocator_vtable);
    vkxs_device_ref(device);

    allocator->device = device;
    allocator->type = type;
    allocator->family_index = family_index;

    *out = allocator;

    log_dbg("Created command allocator: object=%p pool=%p family=%u type=%u",
            (void *)allocator, (void *)(uintptr_t)allocator->pool, family_index, (unsigned int)type);

    return S_OK;
}

HRESULT vkxs_command_allocator_begin_buffer(struct vkxs_command_allocator *allocator,
                                            struct vkxs_device *device,
                                            enum d3d12_command_list_type type,
                                            VkCommandBuffer *out)
{
    *out = VK_NULL_HANDLE;

    if (allocator == NULL || allocator->device != device || allocator->type != type)
        return E_INVALIDARG;

    /*
     * Vulkan requires external synchronization of command pool access.
     * D3D12 also permits only one actively recording list per allocator.
     * Future vkCmd* recording paths must obey the same synchronization rule.
     */
    pthread_mutex_lock(&allocator->lock);

    if (allocator->recording != VK_NULL_HANDLE) {
        pthread_mutex_unlock(&allocator->lock);
        log_err("Command allocator already has a recording command buffer");
        return E_INVALIDARG;
    }

    VkDevice native_device = vkxs_device_get_handle(device);
    const VkCommandBufferAllocateInfo allocate_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = allocator->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer buffer = VK_NULL_HANDLE;

    VkResult result = vkAllocateCommandBuffers(native_device, &allocate_info, &buffer);

    if (result != VK_SUCCESS) {
        log_err("vkAllocateCommandBuffers failed: %d", (int)result);
        goto fail;
    }

    /*
     * A guest graphics command list starts recording immediately.
     * Do not use ONE_TIME_SUBMIT: a closed D3D12 list may be executed again.
     */
    const VkCommandBufferBeginInfo begin_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    };

    result = vkBeginCommandBuffer(buffer, &begin_info);

    if (result != VK_SUCCESS) {
        log_err("vkBeginCommandBuffer failed: %d", (int)result);
        vkFreeCommandBuffers(native_device, allocator->pool, 1, &buffer);
        goto fail;
    }

    /* A native command buffer cannot outlive its allocating command pool. */
    allocator->recording = buffer;
    com_object_add_ref(&allocator->base);
    *out = buffer;

    pthread_mutex_unlock(&allocator->lock);

    return S_OK;

fail:
    pthread_mutex_unlock(&allocator->lock);

    if (result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY)
        return E_OUTOFMEMORY;

    return E_FAIL;
}

int vkxs_command_allocator_lock_recording(struct vkxs_command_allocator *allocator, VkCommandBuffer buffer)
{
    /*
     * Vulkan recording commands also access the originating command pool.
     * Serialize them against allocation and freeing of other buffers.
     */
    pthread_mutex_lock(&allocator->lock);

    if (buffer == VK_NULL_HANDLE || allocator->recording != buffer) {
        pthread_mutex_unlock(&allocator->lock);
        return -1;
    }

    return 0;
}

void vkxs_command_allocator_unlock_recording(struct vkxs_command_allocator *allocator)
{
    pthread_mutex_unlock(&allocator->lock);
}

HRESULT vkxs_command_allocator_end_buffer(struct vkxs_command_allocator *allocator, VkCommandBuffer buffer)
{
    pthread_mutex_lock(&allocator->lock);

    if (buffer == VK_NULL_HANDLE || allocator->recording != buffer) {
        pthread_mutex_unlock(&allocator->lock);
        return E_FAIL;
    }

    VkResult result = vkEndCommandBuffer(buffer);

    /* Closing releases the recording slot, not the command buffer itself. */
    allocator->recording = VK_NULL_HANDLE;
    pthread_mutex_unlock(&allocator->lock);

    if (result != VK_SUCCESS) {
        log_err("vkEndCommandBuffer failed: %d", (int)result);
        return E_FAIL;
    }

    return S_OK;
}

void vkxs_command_allocator_free_buffer(struct vkxs_command_allocator *allocator, VkCommandBuffer buffer)
{
    pthread_mutex_lock(&allocator->lock);

    if (allocator->recording == buffer)
        allocator->recording = VK_NULL_HANDLE;

    /* The caller must ensure this buffer is not pending on a native queue. */
    vkFreeCommandBuffers(vkxs_device_get_handle(allocator->device), allocator->pool, 1, &buffer);
    pthread_mutex_unlock(&allocator->lock);

    if (com_object_release(&allocator->base) == 0)
        vkxs_command_allocator_destroy(allocator);
}
