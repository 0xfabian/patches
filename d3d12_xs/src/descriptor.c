#define _GNU_SOURCE

#include <sys/mman.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <iat_patch.h>
#include <com.h>
#include <log.h>

#include "descriptor.h"
#include "resource.h"
#include "device.h"

uint32_t vkxs_descriptor_get_increment_size(enum d3d12_descriptor_heap_type type)
{
    /*
     * Xbox descriptor handles are advanced by the guest's slot stride.
     * Keep this independent of Vulkan descriptor storage so that heap
     * allocation, descriptor writes and handle arithmetic agree.
     */
    switch (type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_XBOX_EXTRA_CBV_SRV_UAV:
        return 32;

    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER:
        /* GFX10 sampler descriptors occupy four 32-bit words. */
        return 16;

    default:
        log_err("Unknown descriptor heap type: %u", (unsigned int)type);
        return 0;
    }
}

struct vkxs_descriptor_heap {
    struct com_object base;
    struct vkxs_device *device;
    struct d3d12_descriptor_heap_desc desc;

    void *storage;
    size_t storage_size;
    bool owns_storage;
};

struct vkxs_descriptor_heap_vtable {
    HRESULT (PE_MS_ABI *query_interface)(struct vkxs_descriptor_heap *, const IID *, void **);
    ULONG (PE_MS_ABI *add_ref)(struct vkxs_descriptor_heap *);
    ULONG (PE_MS_ABI *release)(struct vkxs_descriptor_heap *);

    void (PE_MS_ABI *reserved_3_8[6])(void);

    UINT64 (PE_MS_ABI *get_cpu_descriptor_handle_for_heap_start)(struct vkxs_descriptor_heap *);
    UINT64 (PE_MS_ABI *get_gpu_descriptor_handle_for_heap_start)(struct vkxs_descriptor_heap *);
};

_Static_assert(offsetof(struct vkxs_descriptor_heap, base) == 0, "COM object ABI");
_Static_assert(offsetof(struct vkxs_descriptor_heap_vtable, get_cpu_descriptor_handle_for_heap_start) == 0x48, "Invalid CPU descriptor handle vtable offset");
_Static_assert(offsetof(struct vkxs_descriptor_heap_vtable, get_gpu_descriptor_handle_for_heap_start) == 0x50, "Invalid GPU descriptor handle vtable offset");
_Static_assert(sizeof(struct vkxs_descriptor_heap_vtable) == 11 * sizeof(void *), "Invalid descriptor heap vtable size");

static const IID iunknown_iid = GUID_INIT(0x00000000, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
static const IID descriptor_heap_iid = GUID_INIT(0x8efb471d, 0x616c, 0x4f49, 0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51);

static bool vkxs_descriptor_heap_supports_interface(const IID *iid)
{
    return guid_equal(iid, &iunknown_iid) || guid_equal(iid, &descriptor_heap_iid);
}

static void vkxs_descriptor_heap_destroy(struct vkxs_descriptor_heap *heap)
{
    /* A placed heap does not own the title's memory, even when shader-visible. */
    if (heap->owns_storage && munmap(heap->storage, heap->storage_size) != 0)
        log_err("Descriptor heap storage release failed: address=%p size=%#zx", heap->storage, heap->storage_size);

    vkxs_device_unref(heap->device);
    free(heap);
}

static HRESULT PE_MS_ABI vkxs_descriptor_heap_query_interface(struct vkxs_descriptor_heap *heap, const IID *iid, void **out)
{
    log_dbg("ID3D12DescriptorHeap::QueryInterface: this=%p iid=%p out=%p", (void *)heap, (const void *)iid, (void *)out);

    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!vkxs_descriptor_heap_supports_interface(iid))
        return E_NOINTERFACE;

    com_object_add_ref(&heap->base);
    *out = heap;

    return S_OK;
}

static ULONG PE_MS_ABI vkxs_descriptor_heap_add_ref(struct vkxs_descriptor_heap *heap)
{
    unsigned int refs = com_object_add_ref(&heap->base);

    log_dbg("ID3D12DescriptorHeap::AddRef: this=%p refs=%u", (void *)heap, refs);

    return refs;
}

static ULONG PE_MS_ABI vkxs_descriptor_heap_release(struct vkxs_descriptor_heap *heap)
{
    log_dbg("ID3D12DescriptorHeap::Release: this=%p", (void *)heap);

    unsigned int refs = com_object_release(&heap->base);

    if (refs == 0)
        vkxs_descriptor_heap_destroy(heap);

    return refs;
}

/*
 * Xbox returns the eight-byte handles directly in RAX. These are guest
 * addresses, not Vulkan descriptor indices or VkBuffer device addresses.
 */
static UINT64 PE_MS_ABI vkxs_descriptor_heap_get_cpu_descriptor_handle_for_heap_start(struct vkxs_descriptor_heap *heap)
{
    log_dbg("ID3D12DescriptorHeap::GetCPUDescriptorHandleForHeapStart: this=%p address=%p", (void *)heap, heap->storage);

    return (uintptr_t)heap->storage;
}

static UINT64 PE_MS_ABI vkxs_descriptor_heap_get_gpu_descriptor_handle_for_heap_start(struct vkxs_descriptor_heap *heap)
{
    UINT64 address = 0;

    if (heap->desc.flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
        address = (uintptr_t)heap->storage;

    log_dbg("ID3D12DescriptorHeap::GetGPUDescriptorHandleForHeapStart: this=%p address=%#llx", (void *)heap, (unsigned long long)address);

    return address;
}

static const struct vkxs_descriptor_heap_vtable descriptor_heap_vtable = {
    .query_interface = vkxs_descriptor_heap_query_interface,
    .add_ref = vkxs_descriptor_heap_add_ref,
    .release = vkxs_descriptor_heap_release,
    .get_cpu_descriptor_handle_for_heap_start = vkxs_descriptor_heap_get_cpu_descriptor_handle_for_heap_start,
    .get_gpu_descriptor_handle_for_heap_start = vkxs_descriptor_heap_get_gpu_descriptor_handle_for_heap_start,
};

HRESULT vkxs_descriptor_heap_create(struct vkxs_device *device, const struct d3d12_descriptor_heap_desc *desc,
                                    const IID *iid, void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (desc == NULL || iid == NULL)
        return E_POINTER;

    if (!vkxs_descriptor_heap_supports_interface(iid))
        return E_NOINTERFACE;

    uint32_t stride = vkxs_descriptor_get_increment_size(desc->type);

    log_dbg("Descriptor heap description: type=%u count=%u flags=%#x node_mask=%#x backing=%p backing_size=%#llx",
            (unsigned int)desc->type, desc->num_descriptors, (unsigned int)desc->flags,
            desc->node_mask, desc->backing_address, (unsigned long long)desc->backing_size);

    if (stride == 0 || desc->num_descriptors == 0 || desc->num_descriptors > SIZE_MAX / stride ||
        (desc->flags & ~D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0 || desc->node_mask > 1)
        return E_INVALIDARG;

    if ((desc->flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) &&
        (desc->type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || desc->type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV))
        return E_INVALIDARG;

    size_t size = (size_t)desc->num_descriptors * stride;
    uintptr_t address = (uintptr_t)desc->backing_address;

    if (address != 0 && (address % stride != 0 || desc->backing_size < size || desc->backing_size > UINTPTR_MAX - address)) {
        log_err("Invalid descriptor heap backing: address=%p supplied=%#llx required=%#zx",
                desc->backing_address, (unsigned long long)desc->backing_size, size);
        return E_INVALIDARG;
    }

    struct vkxs_descriptor_heap *heap = calloc(1, sizeof(*heap));

    if (heap == NULL)
        return E_OUTOFMEMORY;

    heap->device = device;
    heap->desc = *desc;
    heap->storage_size = size;

    if (address != 0) {
        /*
         * The title may place a heap across multiple XMem regions or alias
         * an existing resource. Do not initialize, import or free those bytes
         * here: preserve the supplied address and defer native translation.
         * TODO: Coordinate borrowed storage lifetime with XMem before use by
         * submitted commands.
         */
        heap->storage = desc->backing_address;
    } else {
        /* Anonymous backing remains demand-paged until descriptors are written. */
        heap->storage = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (heap->storage == MAP_FAILED) {
            log_err("Descriptor heap storage allocation failed: size=%#zx", size);
            free(heap);
            return E_OUTOFMEMORY;
        }

        heap->owns_storage = true;
    }

    com_object_init(&heap->base, &descriptor_heap_vtable);
    vkxs_device_ref(device);
    *out = heap;

    log_dbg("Created descriptor heap: object=%p address=%p size=%#zx stride=%u owned=%d",
            (void *)heap, heap->storage, heap->storage_size, stride, heap->owns_storage);

    return S_OK;
}

static int vkxs_descriptor_write_null(UINT64 destination)
{
    size_t stride = vkxs_descriptor_get_increment_size(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    if (destination == 0 || destination > UINTPTR_MAX - stride) {
        log_err("Invalid null descriptor destination: %#llx", (unsigned long long)destination);
        return -1;
    }

    /*
     * Preserve the old compatibility backend's all-zero null sentinel.
     * The guest may copy descriptor bytes directly, so do not store host
     * pointers or Vk handles in this slot. Native shader binding will need
     * to recognize the sentinel and select a null descriptor of the type
     * required by the shader (including discarding UAV writes). Full view
     * metadata and non-null resources are deferred until native binding.
     */
    memset((void *)(uintptr_t)destination, 0, stride);

    return 0;
}

int vkxs_descriptor_create_cbv(const struct d3d12_constant_buffer_view_desc *desc, UINT64 destination)
{
    if (desc != NULL) {
        log_dbg("CBV description: buffer_location=%#llx size_in_bytes=%u",
                (unsigned long long)desc->buffer_location, (unsigned int)desc->size_in_bytes);

        /* A guest GPU address is not interchangeable with a VkDeviceAddress. */
        if (desc->buffer_location != 0 || desc->size_in_bytes != 0) {
            log_err("Non-null CBV creation requires guest GPU address resolution");
            return -1;
        }
    }

    return vkxs_descriptor_write_null(destination);
}

/* Private byte-copyable image descriptor. Unlike raw V# buffers, a
 * committed native image has no meaningful Xbox texture base address.
 * This tag in word 7 distinguishes the token from null and raw slots.
 * Do not interpret it as a GFX10 T# descriptor or submit it to Vulkan. */
#define VKXS_IMAGE_SRV_TAG UINT32_C(0x56535256)

/* Normalize a D3D12 texture view to a Vulkan subresource range. The
 * resource's backing capabilities are checked separately at view creation. */
static int vkxs_descriptor_create_image_srv(struct vkxs_resource *resource,
                                             const struct d3d12_shader_resource_view_desc *desc,
                                             UINT64 destination)
{
    const struct d3d12_resource_desc *image = vkxs_resource_get_desc(resource);
    if (destination == 0 || destination > UINTPTR_MAX - 32u || destination % 32u != 0)
        return -1;

    VkImageViewType type;
    enum d3d12_resource_dimension dimension;
    uint32_t first = 0, count = 1, layer = 0, layers = 1, plane = 0;
    float lod_clamp = 0.0f;
    bool multisampled = false;

    switch (desc->dimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        type = VK_IMAGE_VIEW_TYPE_1D;
        first = desc->view.texture1d.most_detailed_mip;
        count = desc->view.texture1d.mip_levels;
        lod_clamp = desc->view.texture1d.resource_min_lod_clamp;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        type = VK_IMAGE_VIEW_TYPE_1D_ARRAY;
        first = desc->view.texture1darray.most_detailed_mip;
        count = desc->view.texture1darray.mip_levels;
        layer = desc->view.texture1darray.first_array_slice;
        layers = desc->view.texture1darray.array_size;
        lod_clamp = desc->view.texture1darray.resource_min_lod_clamp;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_2D;
        first = desc->view.texture2d.most_detailed_mip;
        count = desc->view.texture2d.mip_levels;
        plane = desc->view.texture2d.plane_slice;
        lod_clamp = desc->view.texture2d.resource_min_lod_clamp;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        first = desc->view.texture2darray.most_detailed_mip;
        count = desc->view.texture2darray.mip_levels;
        layer = desc->view.texture2darray.first_array_slice;
        layers = desc->view.texture2darray.array_size;
        plane = desc->view.texture2darray.plane_slice;
        lod_clamp = desc->view.texture2darray.resource_min_lod_clamp;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_2D;
        multisampled = true;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        layer = desc->view.texture2dmsarray.first_array_slice;
        layers = desc->view.texture2dmsarray.array_size;
        multisampled = true;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        type = VK_IMAGE_VIEW_TYPE_3D;
        first = desc->view.texture3d.most_detailed_mip;
        count = desc->view.texture3d.mip_levels;
        lod_clamp = desc->view.texture3d.resource_min_lod_clamp;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_CUBE;
        first = desc->view.texturecube.most_detailed_mip;
        count = desc->view.texturecube.mip_levels;
        layers = 6;
        lod_clamp = desc->view.texturecube.resource_min_lod_clamp;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
        first = desc->view.texturecubearray.most_detailed_mip;
        count = desc->view.texturecubearray.mip_levels;
        layer = desc->view.texturecubearray.first_2d_array_face;
        if (desc->view.texturecubearray.num_cubes > UINT32_MAX / 6u)
            return -1;
        layers = desc->view.texturecubearray.num_cubes * 6u;
        lod_clamp = desc->view.texturecubearray.resource_min_lod_clamp;
        break;
    default:
        log_err("Unsupported image SRV dimension: %u", (unsigned int)desc->dimension);
        return -1;
    }

    if (image->dimension != dimension || image->sample_count == 0 ||
        multisampled != (image->sample_count > 1) || first >= image->mip_levels) {
        log_err("SRV dimension, samples or mip range does not match resource");
        return -1;
    }
    /* Nonzero clamps need native min-LOD view support or shader lowering. */
    if (lod_clamp != 0.0f) {
        log_err("Nonzero SRV ResourceMinLODClamp is not implemented");
        return -1;
    }
    if (count == UINT32_MAX)
        count = image->mip_levels - first;
    uint32_t available_layers = dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : image->depth_or_array_size;
    if (layer >= available_layers || layers == 0 || layers > available_layers - layer ||
        count == 0 || count > image->mip_levels - first) {
        log_err("Invalid image SRV subresource range");
        return -1;
    }

    uint32_t mapping = desc->component_mapping;
    const VkComponentSwizzle swizzles[] = {
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
        VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A,
        VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE,
    };
    VkComponentSwizzle components[4];
    if (!(mapping & D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES) ||
        (mapping >> 13) != 0)
        return -1;
    for (unsigned int i = 0; i < 4; ++i) {
        unsigned int selector = (mapping >> (i * D3D12_SHADER_COMPONENT_MAPPING_SHIFT)) & D3D12_SHADER_COMPONENT_MAPPING_MASK;
        if (selector >= sizeof(swizzles) / sizeof(swizzles[0]))
            return -1;
        components[i] = selector == i ? VK_COMPONENT_SWIZZLE_IDENTITY : swizzles[selector];
    }
    VkComponentMapping native_mapping = {components[0], components[1], components[2], components[3]};
    uint64_t id;
    if (vkxs_resource_get_sampled_view(resource, desc->format, type, first, count,
                                       layer, layers, plane, native_mapping, &id) != 0)
        return -1;

    const uint32_t words[8] = {
        (uint32_t)id, (uint32_t)(id >> 32), (uint32_t)desc->format, (uint32_t)desc->dimension,
        first, count, mapping, VKXS_IMAGE_SRV_TAG,
    };
    memcpy((void *)(uintptr_t)destination, words, sizeof(words));
    log_dbg("Created image SRV: destination=%#llx resource=%p view_id=%#llx first_mip=%u mip_count=%u mapping=%#x",
            (unsigned long long)destination, (void *)resource, (unsigned long long)id, first, count, mapping);
    return 0;
}

int vkxs_descriptor_resolve_image_srv(struct vkxs_device *device, const void *slot,
                                       struct vkxs_resource **resource, VkImageView *view)
{
    if (resource == NULL || view == NULL)
        return -1;
    *resource = NULL;
    *view = VK_NULL_HANDLE;
    if (slot == NULL)
        return -1;
    uint32_t words[8];
    memcpy(words, slot, sizeof(words));
    if (words[7] != VKXS_IMAGE_SRV_TAG)
        return -1;
    uint64_t id = (uint64_t)words[0] | ((uint64_t)words[1] << 32);
    return vkxs_resource_resolve_image_view(device, id, resource, view);
}

/* Default SRVs inherit typed image format and dimension and span all mips
 * and array slices. Buffer views must specify their interpretation. */
static int vkxs_descriptor_default_image_srv(const struct d3d12_resource_desc *image,
                                              struct d3d12_shader_resource_view_desc *desc)
{
    *desc = (struct d3d12_shader_resource_view_desc){
        .format = image->format,
        .component_mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
    };
    switch (image->dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (image->depth_or_array_size > 1) {
            desc->dimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
            desc->view.texture1darray.mip_levels = image->mip_levels;
            desc->view.texture1darray.array_size = image->depth_or_array_size;
        } else {
            desc->dimension = D3D12_SRV_DIMENSION_TEXTURE1D;
            desc->view.texture1d.mip_levels = image->mip_levels;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (image->sample_count > 1) {
            if (image->depth_or_array_size > 1) {
                desc->dimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
                desc->view.texture2dmsarray.array_size = image->depth_or_array_size;
            } else {
                desc->dimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            }
        } else if (image->depth_or_array_size > 1) {
            desc->dimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            desc->view.texture2darray.mip_levels = image->mip_levels;
            desc->view.texture2darray.array_size = image->depth_or_array_size;
        } else {
            desc->dimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            desc->view.texture2d.mip_levels = image->mip_levels;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        desc->dimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        desc->view.texture3d.mip_levels = image->mip_levels;
        break;
    default:
        return -1;
    }
    return 0;
}

static int vkxs_descriptor_write_raw_buffer(uint64_t base, uint64_t width, uint64_t first,
                                            uint64_t count, uint32_t mapping, uint64_t destination);

int vkxs_descriptor_create_srv(struct vkxs_resource *resource, const struct d3d12_shader_resource_view_desc *desc,
                               UINT64 destination)
{
    if (desc != NULL)
        log_dbg("SRV description: format=%u dimension=%u mapping=%#x", (unsigned int)desc->format,
                (unsigned int)desc->dimension, desc->component_mapping);

    struct d3d12_shader_resource_view_desc implicit;
    if (resource != NULL) {
        const struct d3d12_resource_desc *image = vkxs_resource_get_desc(resource);
        if (image->dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (desc == NULL || desc->dimension != D3D12_SRV_DIMENSION_BUFFER ||
                desc->format != DXGI_FORMAT_R32_TYPELESS ||
                desc->view.buffer.flags != D3D12_BUFFER_SRV_FLAG_RAW ||
                desc->view.buffer.structure_byte_stride != 0) {
                log_err("Typed or structured buffer SRV is not implemented");
                return -1;
            }
            return vkxs_descriptor_write_raw_buffer(vkxs_resource_get_guest_address(resource), image->width,
                desc->view.buffer.first_element, desc->view.buffer.num_elements, desc->component_mapping, destination);
        }
        if (desc == NULL) {
            if (vkxs_descriptor_default_image_srv(image, &implicit) != 0)
                return -1;
            desc = &implicit;
        }
        return vkxs_descriptor_create_image_srv(resource, desc, destination);
    }

    if (desc == NULL) {
        log_err("Implicit SRV creation is not implemented");
        return -1;
    }

    /* Raytracing SRVs may have a NULL resource and a nonzero GPU address. */
    if ((unsigned int)desc->dimension < D3D12_SRV_DIMENSION_BUFFER || desc->dimension > D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
        log_err("Unsupported null SRV dimension: %u", (unsigned int)desc->dimension);
        return -1;
    }

    return vkxs_descriptor_write_null(destination);
}

/*
 * GFX10 V# buffer resource descriptor, using the public AMD layout.
 * References: Mesa ac_descriptors.c and LLVM AMDGPU SIInstrInfo.cpp.
 * Raw buffer bounds are measured in bytes when the hardware stride is zero.
 * Retain the guest VA so bytewise descriptor copies and address arithmetic
 * remain meaningful; these words must never be submitted as native descriptors.
 */
enum gfx10_raw_buffer_encoding {
    GFX10_BUFFER_FORMAT_32_FLOAT = 22,
    GFX10_BUFFER_FORMAT_SHIFT = 12,
    GFX10_BUFFER_RESOURCE_LEVEL = 1u << 24,
    GFX10_BUFFER_OOB_SELECT_RAW = 3,
    GFX10_BUFFER_OOB_SELECT_SHIFT = 28,
    GFX10_BUFFER_ADDRESS_HIGH_MASK = 0xffff,
    GFX10_BUFFER_SELECTOR_MEMORY_0 = 4,
};

#define D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT 16u
#define GFX10_BUFFER_ADDRESS_LIMIT (UINT64_C(1) << 48)

/*
 * SRV and UAV raw buffers share the V# encoding. Access permissions are
 * validated at creation; the consuming shader binding determines whether
 * the range is read-only or writable. No resource reference is stored in
 * the descriptor, matching D3D12's non-owning, byte-copyable views.
 */
static int vkxs_descriptor_write_raw_buffer(uint64_t base, uint64_t width, uint64_t first,
                                            uint64_t count, uint32_t mapping, uint64_t destination)
{
    if (destination == 0 || destination > UINTPTR_MAX - 32u || destination % 32u != 0) {
        log_err("Invalid raw buffer descriptor destination");
        return -1;
    }

    /* D3D12 raw view elements are DWORDs, while V# raw records are bytes. */
    const uint64_t element_size = sizeof(uint32_t);

    if (base == 0 || base >= GFX10_BUFFER_ADDRESS_LIMIT || width == 0 ||
        width > GFX10_BUFFER_ADDRESS_LIMIT - base ||
        first > width / element_size || count == 0 || count > UINT32_MAX / element_size) {
        log_err("Invalid raw buffer view range");
        return -1;
    }

    uint64_t offset = first * element_size;
    uint64_t size = count * element_size;
    uint64_t address = base + offset;

    if (size > width - offset || address % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT != 0) {
        log_err("Raw buffer view range exceeds the resource or is not aligned");
        return -1;
    }

    uint32_t selectors = 0;

    if (!(mapping & D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES) ||
        (mapping >> 13) != 0) {
        log_err("Invalid raw buffer component mapping: %#x", mapping);
        return -1;
    }

    for (unsigned int i = 0; i < 4; ++i) {
        uint32_t component = (mapping >> (i * D3D12_SHADER_COMPONENT_MAPPING_SHIFT)) & D3D12_SHADER_COMPONENT_MAPPING_MASK;

        if (component > D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1) {
            log_err("Invalid raw buffer component selector: %u", component);
            return -1;
        }

        uint32_t selector = component < D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0 ?
                            GFX10_BUFFER_SELECTOR_MEMORY_0 + component : component - D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
        selectors |= selector << (i * D3D12_SHADER_COMPONENT_MAPPING_SHIFT);
    }

    /* A V# occupies 16 bytes inside the guest's 32-byte resource slot. */
    const uint32_t words[8] = {
        (uint32_t)address,
        (uint32_t)(address >> 32) & GFX10_BUFFER_ADDRESS_HIGH_MASK,
        (uint32_t)size,
        selectors | (GFX10_BUFFER_FORMAT_32_FLOAT << GFX10_BUFFER_FORMAT_SHIFT) |
        GFX10_BUFFER_RESOURCE_LEVEL | (GFX10_BUFFER_OOB_SELECT_RAW << GFX10_BUFFER_OOB_SELECT_SHIFT),
    };

    memcpy((void *)(uintptr_t)destination, words, sizeof(words));

    return 0;
}

int vkxs_descriptor_create_srv_from_raw_x(const struct d3d12_resource_desc *resource_desc,
                                          const struct d3d12_shader_resource_view_desc_x *view_desc, UINT64 destination)
{
    if (resource_desc == NULL || view_desc == NULL) {
        log_err("Invalid raw SRV arguments");
        return -1;
    }

    const struct d3d12_shader_resource_view_desc *desc = &view_desc->desc;

    log_dbg("Raw SRV description: address=%#llx width=%#llx format=%u dimension=%u mapping=%#x first=%llu count=%u stride=%u flags=%#x",
            (unsigned long long)view_desc->address, (unsigned long long)resource_desc->width,
            (unsigned int)desc->format, (unsigned int)desc->dimension, desc->component_mapping,
            (unsigned long long)desc->view.buffer.first_element, desc->view.buffer.num_elements,
            desc->view.buffer.structure_byte_stride, (unsigned int)desc->view.buffer.flags);

    if (resource_desc->dimension != D3D12_RESOURCE_DIMENSION_BUFFER || resource_desc->layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR ||
        resource_desc->format != DXGI_FORMAT_UNKNOWN || resource_desc->height != 1 || resource_desc->depth_or_array_size != 1 ||
        resource_desc->mip_levels != 1 || resource_desc->sample_count != 1 || resource_desc->sample_quality != 0 ||
        desc->dimension != D3D12_SRV_DIMENSION_BUFFER || desc->format != DXGI_FORMAT_R32_TYPELESS ||
        desc->view.buffer.flags != D3D12_BUFFER_SRV_FLAG_RAW || desc->view.buffer.structure_byte_stride != 0) {
        log_err("Unsupported raw Xbox SRV configuration");
        return -1;
    }

    int result = vkxs_descriptor_write_raw_buffer(view_desc->address, resource_desc->width,
                                                 desc->view.buffer.first_element, desc->view.buffer.num_elements,
                                                 desc->component_mapping, destination);

    if (result == 0)
        log_dbg("Created raw buffer SRV: destination=%#llx address=%#llx size=%#llx",
                (unsigned long long)destination,
                (unsigned long long)(view_desc->address + desc->view.buffer.first_element * sizeof(uint32_t)),
                (unsigned long long)desc->view.buffer.num_elements * sizeof(uint32_t));

    return result;
}

#define VKXS_IMAGE_UAV_TAG UINT32_C(0x56554156)

/* A default typed texture UAV selects mip zero and all array/depth slices. */
static int vkxs_descriptor_default_image_uav(const struct d3d12_resource_desc *image,
                                              struct d3d12_unordered_access_view_desc *desc)
{
    *desc = (struct d3d12_unordered_access_view_desc){.format = image->format};
    switch (image->dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (image->depth_or_array_size > 1) {
            desc->dimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
            desc->view.texture1darray.array_size = image->depth_or_array_size;
        } else {
            desc->dimension = D3D12_UAV_DIMENSION_TEXTURE1D;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (image->depth_or_array_size > 1) {
            desc->dimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            desc->view.texture2darray.array_size = image->depth_or_array_size;
        } else {
            desc->dimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        desc->dimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        desc->view.texture3d.w_size = UINT32_MAX;
        break;
    default:
        return -1;
    }
    return 0;
}

static int vkxs_descriptor_create_image_uav(struct vkxs_resource *resource,
                                             const struct d3d12_unordered_access_view_desc *desc,
                                             UINT64 destination)
{
    const struct d3d12_resource_desc *image = vkxs_resource_get_desc(resource);
    const uint32_t stride = vkxs_descriptor_get_increment_size(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (destination == 0 || destination > UINTPTR_MAX - stride || destination % stride != 0)
        return -1;

    enum d3d12_resource_dimension dimension;
    VkImageViewType type;
    uint32_t mip = 0, layer = 0, layers = 1, plane = 0;
    switch (desc->dimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        type = VK_IMAGE_VIEW_TYPE_1D;
        mip = desc->view.texture1d.mip_slice;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        type = VK_IMAGE_VIEW_TYPE_1D_ARRAY;
        mip = desc->view.texture1darray.mip_slice;
        layer = desc->view.texture1darray.first_array_slice;
        layers = desc->view.texture1darray.array_size;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_2D;
        mip = desc->view.texture2d.mip_slice;
        plane = desc->view.texture2d.plane_slice;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        mip = desc->view.texture2darray.mip_slice;
        layer = desc->view.texture2darray.first_array_slice;
        layers = desc->view.texture2darray.array_size;
        plane = desc->view.texture2darray.plane_slice;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE3D:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        type = VK_IMAGE_VIEW_TYPE_3D;
        mip = desc->view.texture3d.mip_slice;
        layer = desc->view.texture3d.first_w_slice;
        layers = desc->view.texture3d.w_size;
        break;
    default:
        log_err("Unsupported image UAV dimension: %u", (unsigned int)desc->dimension);
        return -1;
    }

    if (image->dimension != dimension || image->sample_count != 1 || mip >= image->mip_levels ||
        !(image->flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        log_err("UAV dimension, samples, mip or flags do not match resource");
        return -1;
    }
    uint32_t available = image->depth_or_array_size;
    if (dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        available = mip < 32 ? available >> mip : 0;
        if (available == 0)
            available = 1;
        if (layers == UINT32_MAX && layer < available)
            layers = available - layer;
    }
    if (layer >= available || layers == 0 || layers > available - layer) {
        log_err("Invalid UAV subresource range");
        return -1;
    }

    uint32_t native_layer = layer, native_layers = layers;
    if (dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        /* A 3D storage view must stay 3D for shader dimensionality. A
         * partial depth range needs VK_EXT_image_sliced_view_of_3d (or
         * equivalent shader lowering); a 2D array view is not equivalent. */
        if (layer != 0 || layers != available) {
            log_err("Partial 3D UAV depth range is not implemented");
            return -1;
        }
        native_layer = 0;
        native_layers = 1;
    }
    enum dxgi_format format = desc->format == DXGI_FORMAT_UNKNOWN ? image->format : desc->format;
    uint64_t id;
    if (vkxs_resource_get_storage_view(resource, format, type, mip, native_layer, native_layers, plane, &id) != 0)
        return -1;

    /* Non-owning byte-copyable token. The view and its lifetime belong to
     * the resource. Do not pass these guest words as a native descriptor. */
    const uint32_t words[8] = {
        (uint32_t)id, (uint32_t)(id >> 32), (uint32_t)format, (uint32_t)desc->dimension,
        mip, layer, layers, VKXS_IMAGE_UAV_TAG,
    };
    _Static_assert(sizeof(words) == 32, "Invalid guest UAV storage size");
    memcpy((void *)(uintptr_t)destination, words, sizeof(words));
    log_dbg("Created image UAV: destination=%#llx resource=%p view_id=%#llx format=%u dimension=%u mip=%u first_slice=%u slice_count=%u plane=%u",
            (unsigned long long)destination, (void *)resource, (unsigned long long)id,
            (unsigned int)format, (unsigned int)desc->dimension, mip, layer, layers, plane);
    return 0;
}

int vkxs_descriptor_resolve_image_uav(struct vkxs_device *device, const void *slot,
                                       struct vkxs_resource **resource, VkImageView *view)
{
    if (resource == NULL || view == NULL)
        return -1;
    *resource = NULL;
    *view = VK_NULL_HANDLE;
    if (slot == NULL)
        return -1;
    uint32_t words[8];
    memcpy(words, slot, sizeof(words));
    if (words[7] != VKXS_IMAGE_UAV_TAG)
        return -1;
    uint64_t id = (uint64_t)words[0] | ((uint64_t)words[1] << 32);
    return vkxs_resource_resolve_image_view(device, id, resource, view);
}

int vkxs_descriptor_create_uav(struct vkxs_resource *resource, struct vkxs_resource *counter_resource,
                               const struct d3d12_unordered_access_view_desc *desc, UINT64 destination)
{
    if (desc != NULL)
        log_dbg("UAV description: format=%u dimension=%u", (unsigned int)desc->format, (unsigned int)desc->dimension);

    if (counter_resource != NULL) {
        log_err("Counter-backed buffer UAV creation is not implemented");
        return -1;
    }

    struct d3d12_unordered_access_view_desc inferred;
    if (resource != NULL) {
        const struct d3d12_resource_desc *resource_desc = vkxs_resource_get_desc(resource);
        if (resource_desc->dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (desc == NULL) {
                if (vkxs_descriptor_default_image_uav(resource_desc, &inferred) != 0)
                    return -1;
                desc = &inferred;
            }
            return vkxs_descriptor_create_image_uav(resource, desc, destination);
        }

        if (desc == NULL || resource_desc->layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR ||
            resource_desc->format != DXGI_FORMAT_UNKNOWN ||
            !(resource_desc->flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            desc->dimension != D3D12_UAV_DIMENSION_BUFFER || desc->format != DXGI_FORMAT_R32_TYPELESS ||
            desc->view.buffer.flags != D3D12_BUFFER_UAV_FLAG_RAW || desc->view.buffer.structure_byte_stride != 0 ||
            desc->view.buffer.counter_offset_in_bytes != 0) {
            log_err("Unsupported non-null UAV configuration");
            return -1;
        }

        uint64_t address = vkxs_resource_get_guest_address(resource);
        int result = vkxs_descriptor_write_raw_buffer(address, resource_desc->width,
                                                     desc->view.buffer.first_element, desc->view.buffer.num_elements,
                                                     D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, destination);

        if (result == 0)
            log_dbg("Created raw buffer UAV: destination=%#llx address=%#llx size=%#llx",
                    (unsigned long long)destination,
                    (unsigned long long)(address + desc->view.buffer.first_element * sizeof(uint32_t)),
                    (unsigned long long)desc->view.buffer.num_elements * sizeof(uint32_t));

        return result;
    }

    if (desc == NULL) {
        log_err("Null UAV requires an explicit description");
        return -1;
    }
    switch (desc->dimension) {
    case D3D12_UAV_DIMENSION_BUFFER:
        if (desc->view.buffer.counter_offset_in_bytes != 0) {
            log_err("Null UAV cannot specify a buffer counter offset");
            return -1;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1D:
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
    case D3D12_UAV_DIMENSION_TEXTURE2D:
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
    case D3D12_UAV_DIMENSION_TEXTURE3D:
        break;
    default:
        log_err("Unsupported null UAV dimension: %u", (unsigned int)desc->dimension);
        return -1;
    }

    return vkxs_descriptor_write_null(destination);
}

#define VKXS_IMAGE_RTV_TAG UINT32_C(0x56545256)

/* A default RTV selects mip zero and every slice of a typed resource. */
static int vkxs_descriptor_default_rtv(const struct d3d12_resource_desc *image,
                                       struct d3d12_render_target_view_desc *desc)
{
    *desc = (struct d3d12_render_target_view_desc){.format = image->format};
    switch (image->dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (image->depth_or_array_size > 1) {
            desc->dimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
            desc->view.texture1darray.array_size = image->depth_or_array_size;
        } else {
            desc->dimension = D3D12_RTV_DIMENSION_TEXTURE1D;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (image->sample_count > 1) {
            if (image->depth_or_array_size > 1) {
                desc->dimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
                desc->view.texture2dmsarray.array_size = image->depth_or_array_size;
            } else {
                desc->dimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
            }
        } else if (image->depth_or_array_size > 1) {
            desc->dimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            desc->view.texture2darray.array_size = image->depth_or_array_size;
        } else {
            desc->dimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        desc->dimension = D3D12_RTV_DIMENSION_TEXTURE3D;
        desc->view.texture3d.w_size = image->depth_or_array_size;
        break;
    default:
        log_err("Default RTV requires a texture resource");
        return -1;
    }
    return 0;
}

int vkxs_descriptor_create_rtv(struct vkxs_resource *resource, const struct d3d12_render_target_view_desc *desc,
                               UINT64 destination)
{
    const uint32_t stride = vkxs_descriptor_get_increment_size(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (destination == 0 || destination > UINTPTR_MAX - stride || destination % stride != 0)
        return -1;

    const struct d3d12_resource_desc *image = resource != NULL ? vkxs_resource_get_desc(resource) : NULL;
    struct d3d12_render_target_view_desc inferred;
    if (desc == NULL) {
        if (image == NULL || vkxs_descriptor_default_rtv(image, &inferred) != 0)
            return -1;
        desc = &inferred;
    }

    VkImageViewType type;
    enum d3d12_resource_dimension dimension;
    uint32_t mip = 0, layer = 0, layers = 1, plane = 0;
    bool multisampled = false;

    switch (desc->dimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        type = VK_IMAGE_VIEW_TYPE_1D;
        mip = desc->view.texture1d.mip_slice;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        type = VK_IMAGE_VIEW_TYPE_1D_ARRAY;
        mip = desc->view.texture1darray.mip_slice;
        layer = desc->view.texture1darray.first_array_slice;
        layers = desc->view.texture1darray.array_size;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2D:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_2D;
        mip = desc->view.texture2d.mip_slice;
        plane = desc->view.texture2d.plane_slice;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        mip = desc->view.texture2darray.mip_slice;
        layer = desc->view.texture2darray.first_array_slice;
        layers = desc->view.texture2darray.array_size;
        plane = desc->view.texture2darray.plane_slice;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMS:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_2D;
        multisampled = true;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        multisampled = true;
        layer = desc->view.texture2dmsarray.first_array_slice;
        layers = desc->view.texture2dmsarray.array_size;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE3D:
        dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        /* Color attachments address 3D depth slices as 2D array layers. */
        type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        mip = desc->view.texture3d.mip_slice;
        layer = desc->view.texture3d.first_w_slice;
        layers = desc->view.texture3d.w_size;
        break;
    default:
        /* The desktop D3D12 API does not support buffer RTVs. */
        log_err("Unsupported RTV dimension: %u", (unsigned int)desc->dimension);
        return -1;
    }

    enum dxgi_format format = desc->format;
    uint64_t id = 0;
    if (image != NULL) {
        if (image->dimension != dimension || image->sample_count == 0 ||
            multisampled != (image->sample_count > 1) || mip >= image->mip_levels) {
            log_err("RTV dimension, samples or mip does not match resource");
            return -1;
        }
        if (format == DXGI_FORMAT_UNKNOWN)
            format = image->format;

        uint32_t available = image->depth_or_array_size;
        if (dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            available = mip < 32 ? available >> mip : 0;
            if (available == 0)
                available = 1;
            if (layers == UINT32_MAX && layer < available)
                layers = available - layer;
        }
        if (layer >= available || layers == 0 || layers > available - layer) {
            log_err("Invalid RTV subresource range");
            return -1;
        }
        if (vkxs_resource_get_render_target_view(resource, format, type, mip, layer, layers, plane, &id) != 0)
            return -1;
    } else if (format == DXGI_FORMAT_UNKNOWN || layers == 0) {
        log_err("Null RTV requires an explicit typed view description");
        return -1;
    }

    /* The ID is non-owning and copyable. The resource owns its native view.
     * For non-null descriptors, the registry retains the full subresource
     * range, including the aspect. The zero ID denotes a null attachment. */
    const uint32_t words[8] = {
        (uint32_t)id, (uint32_t)(id >> 32), (uint32_t)format, (uint32_t)desc->dimension,
        mip, layer, layers, VKXS_IMAGE_RTV_TAG,
    };
    _Static_assert(sizeof(words) == 32, "Invalid guest RTV storage size");
    memcpy((void *)(uintptr_t)destination, words, sizeof(words));
    log_dbg("Created RTV: destination=%#llx resource=%p view_id=%#llx format=%u dimension=%u mip=%u first_layer=%u layer_count=%u plane=%u",
            (unsigned long long)destination, (void *)resource, (unsigned long long)id,
            (unsigned int)format, (unsigned int)desc->dimension, mip, layer, layers, plane);
    return 0;
}

int vkxs_descriptor_resolve_rtv(struct vkxs_device *device, const void *slot,
                                struct vkxs_resource **resource, VkImageView *view)
{
    if (resource == NULL || view == NULL)
        return -1;
    *resource = NULL;
    *view = VK_NULL_HANDLE;
    if (slot == NULL)
        return -1;

    uint32_t words[8];
    memcpy(words, slot, sizeof(words));
    if (words[7] != VKXS_IMAGE_RTV_TAG)
        return -1;
    uint64_t id = (uint64_t)words[0] | ((uint64_t)words[1] << 32);
    if (id == 0)
        return 0;
    return vkxs_resource_resolve_image_view(device, id, resource, view);
}
