#include <vulkan/vulkan.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <pthread.h>

#include <iat_patch.h>
#include <host.h>
#include <com.h>
#include <log.h>

#include "command_list.h"
#include "resource.h"
#include "device.h"
#include "heap.h"
#include "memory.h"

/* Native views are owned by their image, not by descriptor heap slots.
 * IDs are never reused, so an old bytewise-copied descriptor cannot resolve
 * to a different image after the original resource is destroyed. */
struct vkxs_image_view {
    struct vkxs_image_view *next;
    struct vkxs_resource *resource;
    uint64_t id;
    VkImageViewType type;
    VkImageUsageFlags usage;
    VkFormat format;
    VkImageSubresourceRange range;
    VkComponentMapping components;
    VkImageView view;
};

static pthread_mutex_t image_view_lock = PTHREAD_MUTEX_INITIALIZER;
static struct vkxs_image_view *image_views;
static uint64_t next_image_view_id = 1;

/* The Xbox title exports the allocation/free callbacks used for display
 * allocations. Invoke the Microsoft-ABI functions, not a title address. */
struct vkxs_xmem_allocation_hooks {
    void *(PE_MS_ABI *allocate)(size_t size, uint64_t attributes);
    void (PE_MS_ABI *release)(void *address, uint64_t attributes);
};

/* Allocator ID 128, page class 2. Other attribute bits are not established. */
#define VKXS_DISPLAY_XMEM_ATTRIBUTES ((UINT64_C(128) << 16) | (UINT64_C(2) << 14))

struct vkxs_resource {
    struct com_object base;
    struct vkxs_device *device;
    struct vkxs_memory_pool *pool;
    struct vkxs_memory *memory;
    struct d3d12_resource_desc desc;

    uintptr_t guest_address;
    VkDeviceAddress device_address;
    VkBuffer buffer;

    /* Display resources additionally own a guest allocator reservation.
     * Native image storage is separate until guest/native aliasing is supported. */
    void (PE_MS_ABI *release_display_memory)(void *, uint64_t);
    uint64_t display_allocation_size;

    /* Committed image backing, independent of the placed buffer registry. */
    struct vkxs_image_view *views;
    VkImage image;
    VkFormat image_format;
    VkImageCreateFlags image_flags;
    VkImageUsageFlags image_usage;
    VkImageAspectFlags image_aspects;
    VkDeviceMemory image_memory;
    VkImageLayout native_layout;
    enum d3d12_barrier_layout guest_layout;
    struct d3d12_heap_properties heap;
    UINT heap_flags;
    bool has_clear_value;
    struct d3d12_clear_value clear_value;
};

struct vkxs_resource_vtable {
    HRESULT (PE_MS_ABI *query_interface)(struct vkxs_resource *, const IID *, void **);
    ULONG (PE_MS_ABI *add_ref)(struct vkxs_resource *);
    ULONG (PE_MS_ABI *release)(struct vkxs_resource *);
    void (PE_MS_ABI *reserved_3_10[8])(void);
    UINT64 (PE_MS_ABI *get_gpu_virtual_address)(struct vkxs_resource *);
    void (PE_MS_ABI *reserved_12_14[3])(void);
};

_Static_assert(offsetof(struct vkxs_resource, base) == 0, "COM object ABI");
_Static_assert(offsetof(struct vkxs_resource_vtable, get_gpu_virtual_address) == 0x58, "Invalid resource vtable offset");

static const IID iunknown_iid = GUID_INIT(0x00000000, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
static const IID resource_iid = GUID_INIT(0x696442be, 0xa72e, 0x4059, 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad);

static bool vkxs_resource_supports_interface(const IID *iid)
{
    return guid_equal(iid, &iunknown_iid) || guid_equal(iid, &resource_iid);
}

static void vkxs_resource_destroy(struct vkxs_resource *resource)
{
    /*
     * TODO: Retain resources referenced by recorded and pending commands.
     * Destroy the buffer before releasing its potentially shared backing.
     */
    VkDevice device = vkxs_device_get_handle(resource->device);

    if (resource->buffer != VK_NULL_HANDLE)
        vkDestroyBuffer(device, resource->buffer, NULL);

    if (resource->memory != NULL)
        vkxs_memory_release(resource->pool, resource->memory);

    while (resource->views != NULL) {
        struct vkxs_image_view *view = resource->views;
        resource->views = view->next;
        vkDestroyImageView(device, view->view, NULL);
        free(view);
    }

    if (resource->image != VK_NULL_HANDLE)
        vkDestroyImage(device, resource->image, NULL);

    if (resource->image_memory != VK_NULL_HANDLE)
        vkFreeMemory(device, resource->image_memory, NULL);
    if (resource->release_display_memory != NULL)
        resource->release_display_memory((void *)resource->guest_address, VKXS_DISPLAY_XMEM_ATTRIBUTES);

    vkxs_device_unref(resource->device);
    free(resource);
}

static HRESULT PE_MS_ABI vkxs_resource_query_interface(struct vkxs_resource *resource, const IID *iid, void **out)
{
    log_dbg("ID3D12Resource::QueryInterface: this=%p iid=%p out=%p", (void *)resource, (void *)iid, (void *)out);

    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!vkxs_resource_supports_interface(iid))
        return E_NOINTERFACE;

    com_object_add_ref(&resource->base);
    *out = resource;

    return S_OK;
}

static ULONG PE_MS_ABI vkxs_resource_add_ref(struct vkxs_resource *resource)
{
    unsigned int refs = com_object_add_ref(&resource->base);

    log_dbg("ID3D12Resource::AddRef: this=%p refs=%u", (void *)resource, refs);

    return refs;
}

unsigned int vkxs_resource_unref(struct vkxs_resource *resource)
{
    /* Serialize the final release with ID resolution: no resolver may
     * resurrect a resource after its COM reference count reaches zero. */
    pthread_mutex_lock(&image_view_lock);
    unsigned int refs = com_object_release(&resource->base);

    if (refs == 0) {
        struct vkxs_image_view **link = &image_views;
        while (*link != NULL) {
            struct vkxs_image_view *view = *link;
            if (view->resource == resource) {
                *link = view->next;
                view->next = resource->views;
                resource->views = view;
            } else {
                link = &view->next;
            }
        }
    }
    pthread_mutex_unlock(&image_view_lock);

    if (refs == 0)
        vkxs_resource_destroy(resource);

    return refs;
}

static ULONG PE_MS_ABI vkxs_resource_release(struct vkxs_resource *resource)
{
    log_dbg("ID3D12Resource::Release: this=%p", (void *)resource);
    return vkxs_resource_unref(resource);
}

static int vkxs_resource_get_image_view(struct vkxs_resource *resource, enum dxgi_format format,
                                        VkImageViewType type, VkImageUsageFlags view_usage,
                                        uint32_t first_mip, uint32_t mip_count, uint32_t first_layer,
                                        uint32_t layer_count, uint32_t plane,
                                        VkComponentMapping components, uint64_t *id)
{
    const struct d3d12_resource_desc *desc = &resource->desc;
    /* The backing currently exposes a single typed color format. Format
     * reinterpretation and plane views require compatible image creation
     * metadata; do not silently substitute the resource's format. */
    if (resource->image == VK_NULL_HANDLE || id == NULL ||
        (resource->image_usage & view_usage) != view_usage ||
        format != desc->format || plane != 0 ||
        resource->image_aspects != VK_IMAGE_ASPECT_COLOR_BIT ||
        first_mip >= desc->mip_levels || mip_count == 0 ||
        mip_count > desc->mip_levels - first_mip) {
        log_err("Unsupported image view format, plane, usage or mip range");
        return -1;
    }

    uint32_t layers = desc->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc->depth_or_array_size;
    if (desc->dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && type == VK_IMAGE_VIEW_TYPE_2D_ARRAY) {
        if (view_usage != VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT || mip_count != 1 ||
            !(resource->image_flags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT)) {
            log_err("3D attachment requires 2D-array-compatible image backing");
            return -1;
        }
        layers = first_mip < 32 ? (uint32_t)desc->depth_or_array_size >> first_mip : 0;
        if (layers == 0)
            layers = 1;
    }
    if (first_layer >= layers || layer_count == 0 || layer_count > layers - first_layer)
        return -1;

    if ((type == VK_IMAGE_VIEW_TYPE_CUBE || type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
        (!(resource->image_flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) ||
         layer_count % 6 != 0)) {
        log_err("Image backing was not created for cube views");
        return -1;
    }

    /* Cube array views also require the enabled imageCubeArray feature.
     * No existing backing enables cube views yet. */
    if (type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
        log_err("Cube array views require imageCubeArray device feature");
        return -1;
    }

    VkImageSubresourceRange range = {
        resource->image_aspects, first_mip, mip_count, first_layer, layer_count,
    };
    VkFormat native_format = resource->image_format;

    pthread_mutex_lock(&image_view_lock);
    for (struct vkxs_image_view *entry = image_views; entry != NULL; entry = entry->next) {
        if (entry->resource == resource && entry->type == type && entry->usage == view_usage &&
            entry->format == native_format &&
            entry->range.aspectMask == range.aspectMask && entry->range.baseMipLevel == first_mip &&
            entry->range.levelCount == mip_count && entry->range.baseArrayLayer == first_layer &&
            entry->range.layerCount == layer_count &&
            entry->components.r == components.r && entry->components.g == components.g &&
            entry->components.b == components.b && entry->components.a == components.a) {
            *id = entry->id;
            pthread_mutex_unlock(&image_view_lock);
            return 0;
        }
    }

    struct vkxs_image_view *entry = calloc(1, sizeof(*entry));
    if (entry == NULL || next_image_view_id == 0) {
        free(entry);
        pthread_mutex_unlock(&image_view_lock);
        return -1;
    }

    /* Restrict the native view to the operation it represents. Sampled
     * views may swizzle components; attachment views must use identity. */
    const VkImageViewUsageCreateInfo usage = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .usage = view_usage,
    };
    const VkImageViewCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = &usage,
        .image = resource->image,
        .viewType = type,
        .format = native_format,
        .components = components,
        .subresourceRange = range,
    };
    VkResult result = vkCreateImageView(vkxs_device_get_handle(resource->device), &info, NULL, &entry->view);
    if (result != VK_SUCCESS) {
        log_err("vkCreateImageView failed: %d", (int)result);
        free(entry);
        pthread_mutex_unlock(&image_view_lock);
        return -1;
    }

    entry->resource = resource;
    entry->id = next_image_view_id++;
    entry->type = type;
    entry->usage = view_usage;
    entry->format = native_format;
    entry->range = range;
    entry->components = components;
    entry->next = image_views;
    image_views = entry;
    *id = entry->id;
    log_dbg("Created image view: resource=%p image=%p view=%p id=%#llx usage=%#x first_mip=%u mip_count=%u first_layer=%u layer_count=%u",
            (void *)resource, (void *)resource->image, (void *)entry->view,
            (unsigned long long)entry->id, view_usage, first_mip, mip_count, first_layer, layer_count);
    pthread_mutex_unlock(&image_view_lock);
    return 0;
}

int vkxs_resource_get_sampled_view(struct vkxs_resource *resource, enum dxgi_format format,
                                    VkImageViewType type, uint32_t first_mip, uint32_t mip_count,
                                    uint32_t first_layer, uint32_t layer_count, uint32_t plane,
                                    VkComponentMapping components, uint64_t *id)
{
    return vkxs_resource_get_image_view(resource, format, type, VK_IMAGE_USAGE_SAMPLED_BIT,
                                        first_mip, mip_count, first_layer, layer_count, plane, components, id);
}

int vkxs_resource_get_render_target_view(struct vkxs_resource *resource, enum dxgi_format format,
                                         VkImageViewType type, uint32_t mip, uint32_t first_layer,
                                         uint32_t layer_count, uint32_t plane, uint64_t *id)
{
    const VkComponentMapping components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                           VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    if (!(resource->desc.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
        log_err("Resource was not created with ALLOW_RENDER_TARGET");
        return -1;
    }
    return vkxs_resource_get_image_view(resource, format, type, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                        mip, 1, first_layer, layer_count, plane, components, id);
}

/* Storage image views use identity mapping and select a single mip. */
int vkxs_resource_get_storage_view(struct vkxs_resource *resource, enum dxgi_format format,
                                    VkImageViewType type, uint32_t mip, uint32_t first_layer,
                                    uint32_t layer_count, uint32_t plane, uint64_t *id)
{
    const VkComponentMapping components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                           VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    if (!(resource->desc.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        resource->desc.sample_count != 1) {
        log_err("Resource does not support unordered image access");
        return -1;
    }
    return vkxs_resource_get_image_view(resource, format, type, VK_IMAGE_USAGE_STORAGE_BIT,
                                        mip, 1, first_layer, layer_count, plane, components, id);
}

int vkxs_resource_resolve_image_view(struct vkxs_device *device, uint64_t id,
                                      struct vkxs_resource **resource, VkImageView *view)
{
    if (resource == NULL || view == NULL)
        return -1;
    *resource = NULL;
    *view = VK_NULL_HANDLE;

    pthread_mutex_lock(&image_view_lock);
    for (struct vkxs_image_view *entry = image_views; entry != NULL; entry = entry->next) {
        if (entry->id == id && entry->resource->device == device) {
            com_object_add_ref(&entry->resource->base);
            *resource = entry->resource;
            *view = entry->view;
            pthread_mutex_unlock(&image_view_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&image_view_lock);
    return -1;
}

const struct d3d12_resource_desc *vkxs_resource_get_desc(const struct vkxs_resource *resource)
{
    return &resource->desc;
}

uint64_t vkxs_resource_get_guest_address(const struct vkxs_resource *resource)
{
    return resource->guest_address;
}

static UINT64 PE_MS_ABI vkxs_resource_get_gpu_virtual_address(struct vkxs_resource *resource)
{
    log_dbg("ID3D12Resource::GetGPUVirtualAddress: this=%p address=%p", (void *)resource, (void *)resource->guest_address);

    /*
     * Xbox code uses GPU addresses as CPU pointers. The native Vulkan address
     * is distinct and will be resolved when translating guest GPU bindings.
     */
    return resource->guest_address;
}

static const struct vkxs_resource_vtable resource_vtable = {
    .query_interface = vkxs_resource_query_interface,
    .add_ref = vkxs_resource_add_ref,
    .release = vkxs_resource_release,
    .get_gpu_virtual_address = vkxs_resource_get_gpu_virtual_address,
};

HRESULT vkxs_resource_create_placed_x(struct vkxs_device *device, struct vkxs_memory_pool *pool,
                                     UINT64 address, const struct d3d12_resource_desc *desc,
                                     enum d3d12_barrier_layout initial_layout,
                                     const struct d3d12_clear_value *clear_value, const IID *iid, void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (desc == NULL)
        return E_POINTER;

    if (!vkxs_resource_supports_interface(iid))
        return E_NOINTERFACE;

    log_dbg("Resource descriptor: dimension=%u alignment=%#llx width=%#llx height=%u depth=%u mips=%u format=%u samples=%u quality=%u layout=%#x flags=%#x",
            (unsigned int)desc->dimension, (unsigned long long)desc->alignment, (unsigned long long)desc->width,
            desc->height, (unsigned int)desc->depth_or_array_size, (unsigned int)desc->mip_levels, (unsigned int)desc->format,
            desc->sample_count, desc->sample_quality, (unsigned int)desc->layout, (unsigned int)desc->flags);

    if (desc->dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc->layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR ||
        initial_layout != D3D12_BARRIER_LAYOUT_UNDEFINED || clear_value != NULL ||
        ((unsigned int)desc->flags & ~(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_X_UNKNOWN_20000)) != 0) {
        log_warn("Unsupported placed resource configuration");
        return E_NOTIMPL;
    }

    if (address == 0 || desc->width == 0 || desc->width > UINTPTR_MAX - address || desc->height != 1 ||
        desc->depth_or_array_size != 1 || desc->mip_levels != 1 || desc->format != DXGI_FORMAT_UNKNOWN ||
        desc->sample_count != 1 || desc->sample_quality != 0)
        return E_INVALIDARG;

    struct vkxs_resource *resource = calloc(1, sizeof(*resource));

    if (resource == NULL)
        return E_OUTOFMEMORY;

    VkDevice native_device = vkxs_device_get_handle(device);
    uint32_t families[2];

    if (vkxs_device_get_queue_family(device, D3D12_COMMAND_LIST_TYPE_DIRECT, &families[0]) != 0 ||
        vkxs_device_get_queue_family(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, &families[1]) != 0) {
        free(resource);
        return E_FAIL;
    }

    bool concurrent = families[0] != families[1];

    /*
     * A D3D12 buffer can be used through many different view types. Declare
     * the corresponding Vulkan usages up front, and allow both queue families
     * to access it without ownership transfers. Cross-queue ordering is still
     * the responsibility of guest barriers and fences.
     */
    const VkExternalMemoryBufferCreateInfo external_info = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    const VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external_info,
        .size = desc->width,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        .sharingMode = concurrent ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrent ? 2 : 0,
        .pQueueFamilyIndices = concurrent ? families : NULL,
    };

    const VkPhysicalDeviceExternalBufferInfo external_query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
        .usage = buffer_info.usage,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkExternalBufferProperties external_properties = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES,
    };

    vkGetPhysicalDeviceExternalBufferProperties(vkxs_device_get_physical_handle(device), &external_query, &external_properties);

    if (!(external_properties.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
        log_err("DMA-BUF import is unsupported for the requested Vulkan buffer usages");
        free(resource);
        return E_NOTIMPL;
    }

    VkResult result = vkCreateBuffer(native_device, &buffer_info, NULL, &resource->buffer);
    HRESULT hr = E_FAIL;

    if (result != VK_SUCCESS) {
        log_err("vkCreateBuffer failed: %d", (int)result);
        hr = result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY ? E_OUTOFMEMORY : E_FAIL;
        goto fail;
    }

    const VkBufferMemoryRequirementsInfo2 requirements_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,
        .buffer = resource->buffer,
    };
    VkMemoryDedicatedRequirements dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
    };
    VkMemoryRequirements2 requirements = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
        .pNext = &dedicated,
    };
    VkDeviceMemory memory_handle;
    VkDeviceSize memory_offset;

    vkGetBufferMemoryRequirements2(native_device, &requirements_info, &requirements);

    if (dedicated.requiresDedicatedAllocation ||
        (external_properties.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0) {
        log_err("Placed buffer requires a dedicated allocation");
        hr = E_NOTIMPL;
        goto fail;
    }

    hr = vkxs_memory_acquire(pool, (uintptr_t)address, desc->width, &requirements.memoryRequirements, &resource->memory, &memory_handle, &memory_offset);

    if (FAILED(hr))
        goto fail;

    result = vkBindBufferMemory(native_device, resource->buffer, memory_handle, memory_offset);

    if (result != VK_SUCCESS) {
        log_err("vkBindBufferMemory failed: %d", (int)result);
        hr = E_FAIL;
        goto fail;
    }

    const VkBufferDeviceAddressInfo address_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = resource->buffer,
    };

    resource->device_address = vkGetBufferDeviceAddress(native_device, &address_info);

    if (resource->device_address == 0) {
        log_err("vkGetBufferDeviceAddress returned zero");
        hr = E_FAIL;
        goto fail;
    }

    /*
     * TODO: Decode the console-only resource flag, and implement external
     * memory visibility and ownership synchronization at command submission.
     */
    com_object_init(&resource->base, &resource_vtable);
    vkxs_device_ref(device);
    resource->device = device;
    resource->pool = pool;
    resource->desc = *desc;
    resource->guest_address = (uintptr_t)address;
    resource->guest_layout = initial_layout;

    *out = resource;

    log_dbg("Created placed buffer: object=%p guest=%p native_address=%#llx size=%#llx", (void *)resource,
            (void *)resource->guest_address, (unsigned long long)resource->device_address, (unsigned long long)desc->width);

    return S_OK;

fail:
    if (resource->buffer != VK_NULL_HANDLE)
        vkDestroyBuffer(native_device, resource->buffer, NULL);

    if (resource->memory != NULL)
        vkxs_memory_release(pool, resource->memory);

    free(resource);

    return hr;
}

static HRESULT vkxs_resource_image_error(const char *operation, VkResult result)
{
    log_err("%s failed: %d", operation, (int)result);
    if (result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY)
        return E_OUTOFMEMORY;
    if (result == VK_ERROR_FORMAT_NOT_SUPPORTED)
        return E_NOTIMPL;
    return E_FAIL;
}

HRESULT vkxs_resource_create_committed3(struct vkxs_device *device, const struct d3d12_heap_properties *heap,
                                        UINT heap_flags, const struct d3d12_resource_desc1 *desc,
                                        enum d3d12_barrier_layout initial_layout,
                                        const struct d3d12_clear_value *clear_value, void *protected_session,
                                        UINT castable_format_count, const enum dxgi_format *castable_formats,
                                        const IID *iid, void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (heap == NULL || desc == NULL || iid == NULL)
        return E_POINTER;

    if (!vkxs_resource_supports_interface(iid))
        return E_NOINTERFACE;

    const unsigned int supported_flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                                         D3D12_RESOURCE_FLAG_X_UNKNOWN_300000;

    if (heap->type != D3D12_HEAP_TYPE_DEFAULT ||
        heap->cpu_page_property != D3D12_CPU_PAGE_PROPERTY_UNKNOWN ||
        heap->memory_pool_preference != D3D12_MEMORY_POOL_UNKNOWN ||
        heap->creation_node_mask != 1 || heap->visible_node_mask != 1 ||
        (heap_flags & ~((UINT)D3D12_HEAP_FLAG_ALLOW_DISPLAY)) != 0 ||
        protected_session != NULL || castable_format_count != 0 || castable_formats != NULL ||
        desc->dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc->format != DXGI_FORMAT_R8G8B8A8_UNORM || desc->layout != D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        desc->depth_or_array_size != 1 || desc->mip_levels != 1 ||
        desc->sample_count != 1 || desc->sample_quality != 0 ||
        (desc->alignment != 0 && desc->alignment != UINT64_C(65536)) ||
        (desc->flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0 ||
        ((unsigned int)desc->flags & ~supported_flags) != 0 ||
        desc->sampler_feedback_width != 0 || desc->sampler_feedback_height != 0 ||
        desc->sampler_feedback_depth != 0 ||
        (initial_layout != D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS &&
         initial_layout != D3D12_BARRIER_LAYOUT_COMMON && initial_layout != D3D12_BARRIER_LAYOUT_UNDEFINED)) {
        log_err("Unsupported committed resource configuration: heap=%u heap_flags=%#x dimension=%u format=%u flags=%#x layout=%#x",
                (unsigned int)heap->type, heap_flags, (unsigned int)desc->dimension,
                (unsigned int)desc->format, (unsigned int)desc->flags, (unsigned int)initial_layout);
        return E_NOTIMPL;
    }

    if (desc->width == 0 || desc->width > UINT32_MAX || desc->height == 0 ||
        (clear_value != NULL && clear_value->format != desc->format) ||
        (initial_layout == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS &&
         !(desc->flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
        return E_INVALIDARG;

    uint32_t families[2];
    if (vkxs_device_get_queue_family(device, D3D12_COMMAND_LIST_TYPE_DIRECT, &families[0]) != 0 ||
        vkxs_device_get_queue_family(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, &families[1]) != 0)
        return E_FAIL;

    bool concurrent = families[0] != families[1];
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    if (desc->flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;

    const VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {(uint32_t)desc->width, desc->height, 1},
        .mipLevels = desc->mip_levels,
        .arrayLayers = desc->depth_or_array_size,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = concurrent ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrent ? 2 : 0,
        .pQueueFamilyIndices = concurrent ? families : NULL,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    VkDevice native_device = vkxs_device_get_handle(device);
    VkPhysicalDevice physical_device = vkxs_device_get_physical_handle(device);
    VkImageFormatProperties image_properties;
    VkResult result = vkGetPhysicalDeviceImageFormatProperties(physical_device, image_info.format,
        image_info.imageType, image_info.tiling, image_info.usage, image_info.flags, &image_properties);

    if (result != VK_SUCCESS)
        return vkxs_resource_image_error("vkGetPhysicalDeviceImageFormatProperties", result);

    if (image_info.extent.width > image_properties.maxExtent.width ||
        image_info.extent.height > image_properties.maxExtent.height ||
        !(image_properties.sampleCounts & image_info.samples))
        return E_INVALIDARG;

    struct vkxs_resource *resource = calloc(1, sizeof(*resource));
    if (resource == NULL)
        return E_OUTOFMEMORY;

    HRESULT hr;
    result = vkCreateImage(native_device, &image_info, NULL, &resource->image);
    if (result != VK_SUCCESS) {
        hr = vkxs_resource_image_error("vkCreateImage", result);
        free(resource);
        return hr;
    }

    VkMemoryRequirements requirements;
    VkPhysicalDeviceMemoryProperties memory_properties;
    vkGetImageMemoryRequirements(native_device, resource->image, &requirements);
    vkGetPhysicalDeviceMemoryProperties(physical_device, &memory_properties);

    uint32_t memory_type = UINT32_MAX;
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; ++i) {
        if ((requirements.memoryTypeBits & (UINT32_C(1) << i)) &&
            (memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            memory_type = i;
            break;
        }
    }

    if (memory_type == UINT32_MAX) {
        log_err("No compatible device-local memory type for committed image");
        hr = E_NOTIMPL;
        goto fail;
    }

    /* Each committed resource owns one allocation, with no imported copy. */
    const VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = resource->image,
    };
    const VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &dedicated,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type,
    };

    result = vkAllocateMemory(native_device, &allocation, NULL, &resource->image_memory);
    if (result != VK_SUCCESS) {
        hr = vkxs_resource_image_error("vkAllocateMemory", result);
        goto fail;
    }

    result = vkBindImageMemory(native_device, resource->image, resource->image_memory, 0);
    if (result != VK_SUCCESS) {
        hr = vkxs_resource_image_error("vkBindImageMemory", result);
        goto fail;
    }

    resource->desc = (struct d3d12_resource_desc){
        .dimension = desc->dimension,
        .alignment = desc->alignment,
        .width = desc->width,
        .height = desc->height,
        .depth_or_array_size = desc->depth_or_array_size,
        .mip_levels = desc->mip_levels,
        .format = desc->format,
        .sample_count = desc->sample_count,
        .sample_quality = desc->sample_quality,
        .layout = desc->layout,
        .flags = desc->flags,
    };
    /* ALLOW_DISPLAY routes the guest allocation through the title's XMem
     * hooks. The native VkImage can require a different size and layout.
     * Do not substitute VkMemoryRequirements for guest arena consumption. */
    if (heap_flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY) {
        struct d3d12_resource_allocation_info guest_requirements;
        if (vkxs_resource_get_allocation_info(heap->visible_node_mask, 1, &resource->desc,
                                               &guest_requirements) != 0 ||
            guest_requirements.size_in_bytes == 0 || guest_requirements.size_in_bytes > SIZE_MAX ||
            guest_requirements.alignment != UINT64_C(65536)) {
            hr = E_NOTIMPL;
            goto fail;
        }

        const struct vkxs_xmem_allocation_hooks *hooks =
            host_guest_export("__XMemAllocationHooks__", sizeof(*hooks));
        if (hooks == NULL || hooks->allocate == NULL || hooks->release == NULL) {
            log_err("Display allocation requires the title XMem allocation/free hooks");
            hr = E_NOTIMPL;
            goto fail;
        }

        /* Snapshot the callback pair before entering guest code. */
        const struct vkxs_xmem_allocation_hooks callbacks = *hooks;
        void *address = callbacks.allocate((size_t)guest_requirements.size_in_bytes,
                                           VKXS_DISPLAY_XMEM_ATTRIBUTES);
        if (address == NULL) {
            hr = E_OUTOFMEMORY;
            goto fail;
        }
        if ((uintptr_t)address % guest_requirements.alignment != 0) {
            callbacks.release(address, VKXS_DISPLAY_XMEM_ATTRIBUTES);
            log_err("Title display allocator returned misaligned memory");
            hr = E_FAIL;
            goto fail;
        }

        resource->guest_address = (uintptr_t)address;
        resource->display_allocation_size = guest_requirements.size_in_bytes;
        resource->release_display_memory = callbacks.release;
        log_dbg("Display guest allocation: address=%p size=%#llx attributes=%#llx",
                address, (unsigned long long)resource->display_allocation_size,
                (unsigned long long)VKXS_DISPLAY_XMEM_ATTRIBUTES);
    }

    resource->image_format = image_info.format;
    resource->image_flags = image_info.flags;
    resource->image_usage = image_info.usage;
    resource->image_aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    resource->heap = *heap;
    resource->heap_flags = heap_flags;
    resource->guest_layout = initial_layout;
    /* The first native barrier/use must establish the actual image layout.
     * An optimized clear value is metadata, not an instruction to clear. */
    resource->native_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    resource->has_clear_value = clear_value != NULL;
    if (clear_value != NULL)
        resource->clear_value = *clear_value;

    com_object_init(&resource->base, &resource_vtable);
    vkxs_device_ref(device);
    resource->device = device;
    *out = resource;

    log_dbg("Created committed image: object=%p image=%p memory=%p width=%u height=%u size=%#llx alignment=%#llx memory_type=%u guest_layout=%#x",
            (void *)resource, (void *)resource->image, (void *)resource->image_memory,
            image_info.extent.width, image_info.extent.height, (unsigned long long)requirements.size,
            (unsigned long long)requirements.alignment, memory_type, (unsigned int)initial_layout);
    return S_OK;

fail:
    vkDestroyImage(native_device, resource->image, NULL);
    if (resource->image_memory != VK_NULL_HANDLE)
        vkFreeMemory(native_device, resource->image_memory, NULL);
    free(resource);
    return hr;
}
