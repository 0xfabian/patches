#include <vulkan/vulkan.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#include <xmem_dma_buf.h>
#include <log.h>

#include "memory.h"

struct vkxs_memory {
    struct vkxs_memory *next;
    uintptr_t address;
    VkDeviceSize size;
    VkDeviceMemory handle;
    struct xmem_dma_buf *backing;
    uint32_t type_index;
    size_t refs;
};

struct vkxs_memory_pool {
    VkDevice device;
    VkDeviceSize import_alignment;
    VkPhysicalDeviceMemoryProperties properties;
    PFN_vkGetMemoryFdPropertiesKHR get_fd_properties;
    pthread_mutex_t lock;
    struct vkxs_memory *head;
};

int vkxs_memory_pool_create(VkPhysicalDevice physical_device, VkDevice device, struct vkxs_memory_pool **out)
{
    *out = NULL;

    struct vkxs_memory_pool *pool = calloc(1, sizeof(*pool));

    if (pool == NULL)
        return -1;

    long page_size = sysconf(_SC_PAGESIZE);

    vkGetPhysicalDeviceMemoryProperties(physical_device, &pool->properties);
    pool->device = device;
    pool->get_fd_properties = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(device, "vkGetMemoryFdPropertiesKHR");

    if (page_size <= 0 || pool->get_fd_properties == NULL || pthread_mutex_init(&pool->lock, NULL) != 0) {
        free(pool);
        return -1;
    }

    pool->import_alignment = (VkDeviceSize)page_size;

    *out = pool;

    log_info("DMA-BUF import alignment: %#llx", (unsigned long long)pool->import_alignment);

    return 0;
}

void vkxs_memory_pool_destroy(struct vkxs_memory_pool *pool)
{
    if (pool == NULL)
        return;

    /* Resources retain the device, so the registry must be empty here. */
    pthread_mutex_destroy(&pool->lock);
    free(pool);
}

static HRESULT vkxs_memory_import(struct vkxs_memory_pool *pool, uintptr_t address, VkDeviceSize size,
                                  uint32_t allowed_types, struct vkxs_memory **out)
{
    struct vkxs_memory *memory = calloc(1, sizeof(*memory));

    if (memory == NULL)
        return E_OUTOFMEMORY;

    int fd = -1;
    HRESULT hr = E_FAIL;

    /* XMem owns the CPU mapping and resolves its backing PFNs. Export only
     * the requested range rather than registering all guest system RAM. */
    if (xmem_dma_buf_export(address, (size_t)size, &fd, &memory->backing) != 0)
        goto fail;

    VkMemoryFdPropertiesKHR properties = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
    };
    VkResult result = pool->get_fd_properties(pool->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &properties);

    if (result != VK_SUCCESS) {
        log_err("vkGetMemoryFdPropertiesKHR failed: %d address=%p", (int)result, (void *)address);
        goto fail;
    }

    uint32_t candidates = allowed_types & properties.memoryTypeBits;
    uint32_t type_index = UINT32_MAX;
    const VkMemoryPropertyFlags required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    /* The backing already resides in system RAM. Prefer a compatible
     * host-visible, non-device-local type. Coherent Vulkan memory does not
     * remove the need to synchronize accesses via the original guest mmap. */
    for (uint32_t i = 0; i < pool->properties.memoryTypeCount; ++i) {
        if ((candidates & (UINT32_C(1) << i)) == 0)
            continue;

        VkMemoryPropertyFlags flags = pool->properties.memoryTypes[i].propertyFlags;

        if ((flags & required) != required)
            continue;

        if (type_index == UINT32_MAX)
            type_index = i;

        if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0) {
            type_index = i;
            break;
        }
    }

    if (type_index == UINT32_MAX) {
        log_err("No coherent DMA-BUF import memory type: buffer=%#x fd=%#x", allowed_types, properties.memoryTypeBits);
        hr = E_NOTIMPL;
        goto fail;
    }

    const VkImportMemoryFdInfoKHR import_info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        .fd = fd,
    };
    const VkMemoryAllocateFlagsInfo flags_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .pNext = &import_info,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    const VkMemoryAllocateInfo allocate_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &flags_info,
        .allocationSize = size,
        .memoryTypeIndex = type_index,
    };

    result = vkAllocateMemory(pool->device, &allocate_info, NULL, &memory->handle);

    if (result != VK_SUCCESS) {
        log_err("DMA-BUF import failed: result=%d address=%p size=%#llx type=%u",
                (int)result, (void *)address, (unsigned long long)size, type_index);
        hr = result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY ? E_OUTOFMEMORY : E_FAIL;
        goto fail;
    }

    /* A successful Vulkan import consumes the descriptor, but not the XMem
     * mapping lease. Keep it until after vkFreeMemory. */
    memory->address = address;
    memory->size = size;
    memory->type_index = type_index;
    memory->refs = 1;
    memory->next = pool->head;
    pool->head = memory;

    *out = memory;

    log_dbg("Imported DMA-BUF: address=%p size=%#llx type=%u", (void *)address, (unsigned long long)size, type_index);

    return S_OK;

fail:
    if (fd != -1)
        close(fd);

    xmem_dma_buf_release(memory->backing);
    free(memory);
    return hr;
}

HRESULT vkxs_memory_acquire(struct vkxs_memory_pool *pool, uintptr_t address, VkDeviceSize size,
                            const VkMemoryRequirements *requirements, struct vkxs_memory **out,
                            VkDeviceMemory *handle, VkDeviceSize *offset)
{
    *out = NULL;
    *handle = VK_NULL_HANDLE;
    *offset = 0;

    if (address == 0 || size == 0 || size > UINTPTR_MAX - address)
        return E_INVALIDARG;

    if (requirements->size > size) {
        log_err("Buffer requires more backing than the guest range: required=%#llx available=%#llx",
                (unsigned long long)requirements->size, (unsigned long long)size);
        return E_NOTIMPL;
    }

    uintptr_t end = address + (uintptr_t)size;
    HRESULT hr = E_NOTIMPL;

    pthread_mutex_lock(&pool->lock);

    /*
     * Reuse existing backing for contained ranges to avoid redundant pinning.
     * Partial overlap is rejected until the resource aliasing model supports
     * sharing imports across multiple independently registered ranges.
     */
    for (struct vkxs_memory *memory = pool->head; memory != NULL; memory = memory->next) {
        uintptr_t memory_end = memory->address + (uintptr_t)memory->size;

        if (end <= memory->address || address >= memory_end)
            continue;

        if (address < memory->address || end > memory_end) {
            log_err("Partially overlapping guest memory import: address=%p size=%#llx", (void *)address, (unsigned long long)size);
            goto done;
        }

        VkDeviceSize binding_offset = address - memory->address;

        if (binding_offset % requirements->alignment != 0 || (requirements->memoryTypeBits & (UINT32_C(1) << memory->type_index)) == 0) {
            log_err("Existing guest memory import is incompatible with buffer requirements");
            goto done;
        }

        memory->refs++;
        *out = memory;
        *handle = memory->handle;
        *offset = binding_offset;
        hr = S_OK;
        goto done;
    }

    /* Never round the imported range up beyond the guest's known mapping. */
    if (address % pool->import_alignment != 0 || size % pool->import_alignment != 0) {
        log_err("Unaligned guest memory import: address=%p size=%#llx alignment=%#llx", (void *)address,
                (unsigned long long)size, (unsigned long long)pool->import_alignment);
        goto done;
    }

    hr = vkxs_memory_import(pool, address, size, requirements->memoryTypeBits, out);

    if (SUCCEEDED(hr))
        *handle = (*out)->handle;

done:
    pthread_mutex_unlock(&pool->lock);

    return hr;
}

void vkxs_memory_release(struct vkxs_memory_pool *pool, struct vkxs_memory *memory)
{
    pthread_mutex_lock(&pool->lock);

    if (--memory->refs == 0) {
        struct vkxs_memory **link = &pool->head;

        while (*link != memory)
            link = &(*link)->next;

        *link = memory->next;
        vkFreeMemory(pool->device, memory->handle, NULL);
        xmem_dma_buf_release(memory->backing);
        free(memory);
    }

    pthread_mutex_unlock(&pool->lock);
}
