#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/descriptor.h"
#include "internal/gfx10/descriptor.h"
#include "internal/memory.h"

struct software_cbv {
    uint64_t address;
    uint32_t size;
    uint32_t reserved[5];
};

_Static_assert(sizeof(struct software_cbv) == 32, "software CBV stride");

static uint32_t descriptor_increment_size(uint32_t type)
{
    switch (type) {
    case 0: /* CBV_SRV_UAV */
    case 4: /* XBOX_EXTRA_CBV_SRV_UAV */
        return 32;

    case 1: /* SAMPLER */
        return 16;

    case 2: /* RTV */
        return 32;

    case 3: /* DSV */
        return 32;

    default:
        log_warn("Unknown descriptor heap type: %u", type);
        return 0;
    }
}

uint32_t PE_MS_ABI device_get_descriptor_handle_increment_size(struct xbox_device *device,
                                                               uint32_t type)
{
    uint32_t size = descriptor_increment_size(type);

    log_info("D3D12Device::GetDescriptorHandleIncrementSize: "
             "caller=%p device=%p type=%u size=%u",
             __builtin_return_address(0),
             (void *)device,
             type,
             size);

    return size;
}

static const uint8_t descriptor_heap_iid[16] = {
    0x1d,
    0x47,
    0xfb,
    0x8e,
    0x6c,
    0x61,
    0x49,
    0x4f,
    0x90,
    0xf7,
    0x12,
    0x7b,
    0xb7,
    0x63,
    0xfa,
    0x51,
};

static void descriptor_heap_destroy(struct com_object *object)
{
    struct xbox_descriptor_heap *heap = (struct xbox_descriptor_heap *)object;

    if (heap->owns_memory && heap->memory != NULL)
        owned_host_unmap(heap->memory, heap->memory_size);
}

static uint64_t PE_MS_ABI descriptor_heap_get_cpu_start(struct xbox_descriptor_heap *heap)
{
    log_dbg("DescriptorHeap::GetCPUDescriptorHandleForHeapStart: "
            "object=%p address=%p",
            (void *)heap,
            heap->memory);

    return (uintptr_t)heap->memory;
}

static uint64_t PE_MS_ABI descriptor_heap_get_gpu_start(struct xbox_descriptor_heap *heap)
{
    uint64_t address = 0;

    if (heap->desc.flags & 1)
        address = (uintptr_t)heap->memory;

    log_dbg("DescriptorHeap::GetGPUDescriptorHandleForHeapStart: "
            "object=%p address=0x%llx",
            (void *)heap,
            (unsigned long long)address);

    return address;
}

int32_t PE_MS_ABI
device_create_descriptor_heap(struct xbox_device *device,
                              const struct d3d12_descriptor_heap_desc *desc,
                              const uint8_t *iid,
                              void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreateDescriptorHeap", iid);

    log_info("D3D12Device::CreateDescriptorHeap: "
             "caller=%p type=%u count=%u "
             "flags=0x%x node_mask=0x%x",
             __builtin_return_address(0),
             desc->type,
             desc->num_descriptors,
             desc->flags,
             desc->node_mask);

    if (!iid_equal(iid, descriptor_heap_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    uint32_t increment = descriptor_increment_size(desc->type);

    if (!increment || !desc->num_descriptors || desc->num_descriptors > SIZE_MAX / increment)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    struct xbox_descriptor_heap *heap = (struct xbox_descriptor_heap *)com_create(
        sizeof(*heap), "DescriptorHeap", descriptor_heap_iid, &device->base, true);

    if (heap == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    heap->desc = *desc;
    heap->increment_size = increment;
    heap->memory_size = (size_t)desc->num_descriptors * increment;

    log_info("DescriptorHeap backing validation: "
             "flags=0x%x address=%p "
             "provided_size=0x%llx required_size=0x%zx",
             desc->flags,
             desc->backing_address,
             (unsigned long long)desc->backing_size,
             heap->memory_size);

    if (desc->backing_address != NULL && desc->backing_size != 0) {
        if (desc->backing_size < heap->memory_size) {
            com_release(&heap->base);
            PATCH_RETURN_ERROR(E_INVALIDARG);
        }

        heap->memory = desc->backing_address;
        heap->owns_memory = false;
    } else {
        heap->desc.backing_address = NULL;
        heap->desc.backing_size = 0;

        heap->memory = mmap(NULL,
                            heap->memory_size,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                            -1,
                            0);

        if (heap->memory == MAP_FAILED) {
            heap->memory = NULL;
            com_release(&heap->base);
            PATCH_RETURN_ERROR(E_OUTOFMEMORY);
        }

        heap->owns_memory = true;
        owned_host_register(heap->memory, heap->memory_size);
    }

    heap->base.destroy = descriptor_heap_destroy;

    COM_METHOD(&heap->base, 9, descriptor_heap_get_cpu_start);
    COM_METHOD(&heap->base, 10, descriptor_heap_get_gpu_start);

    *out = heap;

    log_info("DescriptorHeap backing: address=%p "
             "size=0x%zx requested=%p requested_size=0x%llx "
             "owns_memory=%d",
             heap->memory,
             heap->memory_size,
             desc->backing_address,
             (unsigned long long)desc->backing_size,
             heap->owns_memory);

    com_log_created(&heap->base);

    return S_OK;
}

static bool native_image_srv_reference(const struct xbox_resource *resource,
                                       const struct d3d12_srv_desc *view,
                                       uint32_t words[8])
{
    const struct d3d12_resource_desc *description = &resource->desc;
    uint64_t address = resource->gpu_address;
    unsigned first = gfx10_view_dword(view->data, 0);
    unsigned count = gfx10_view_dword(view->data, 1);
    unsigned plane = gfx10_view_dword(view->data, 2);
    unsigned lod = gfx10_view_dword(view->data, 3);

    if (description->dimension != 3 || description->depth_or_array_size != 1 ||
        !description->width || description->width > 16384 || !description->height ||
        description->height > 16384 || !address || (address & 255u) ||
        address >= (UINT64_C(1) << 48) || view->dimension != 4 ||
        !description->mip_levels || description->mip_levels > 16 ||
        first >= description->mip_levels || plane > UINT16_MAX || view->format > UINT16_MAX ||
        !(view->component_mapping & 0x1000u) || (view->component_mapping & ~0x1fffu))
        return false;
    if (count == UINT32_MAX)
        count = description->mip_levels - first;
    if (!count || count > description->mip_levels - first)
        return false;

    uint32_t selectors = 0;
    for (unsigned index = 0; index < 4; ++index) {
        unsigned selector = (view->component_mapping >> (3 * index)) & 7u;
        if (selector > 5)
            return false;
        selectors |= (selector < 4 ? selector + 4 : selector - 4) << (3 * index);
    }
    uint32_t bytes = 0, code = 0, channels = 0;
    unsigned encoded_format = view->format == 87 ? 28 : view->format == 91 ? 29
                                                                           : view->format;
    (void)gfx10_image_format(encoded_format, &bytes, &code, &channels);
    uint32_t width = (uint32_t)description->width - 1;
    uint32_t height = description->height - 1;
    memset(words, 0, 32);
    words[0] = (uint32_t)(address >> 8);
    words[1] = (uint32_t)(address >> 40) | (code << 20) | ((width & 3u) << 30);
    words[2] = (width >> 2) | (height << 14) | (1u << 31);
    words[3] = selectors | (first << 12) | ((first + count - 1) << 16) |
               (31u << 20) | (9u << 28);
    words[4] = view->format | (plane << 16);
    words[5] = lod;
    words[6] = view->component_mapping;
    words[7] = NATIVE_RT_SRV_TAG;
    return true;
}

void PE_MS_ABI device_create_shader_resource_view(struct xbox_device *device,
                                                  struct xbox_resource *resource,
                                                  const struct d3d12_srv_desc *desc,
                                                  uint64_t destination)
{
    log_info("D3D12Device::CreateShaderResourceView: "
             "caller=%p device=%p resource=%p destination=0x%llx",
             __builtin_return_address(0),
             (void *)device,
             (void *)resource,
             (unsigned long long)destination);

    if (desc != NULL) {
        if (desc->dimension == 1) {
            log_info("SRVDesc: format=%u dimension=1 mapping=%#x first=%#llx count=%u stride=%u "
                     "flags=%#x",
                     desc->format,
                     desc->component_mapping,
                     (unsigned long long)desc->data[0],
                     gfx10_view_dword(desc->data, 2),
                     gfx10_view_dword(desc->data, 3),
                     gfx10_view_dword(desc->data, 4));
        } else if (desc->dimension == 2 || desc->dimension == 4 || desc->dimension == 8) {
            log_info("SRVDesc: format=%u dimension=%u mapping=%#x first_mip=%u mip_count=%u "
                     "plane=%u min_lod_bits=%#x",
                     desc->format,
                     desc->dimension,
                     desc->component_mapping,
                     gfx10_view_dword(desc->data, 0),
                     gfx10_view_dword(desc->data, 1),
                     desc->dimension == 4 ? gfx10_view_dword(desc->data, 2) : 0,
                     gfx10_view_dword(desc->data, desc->dimension == 4 ? 3 : 2));
        } else {
            log_info("SRVDesc: format=%u dimension=%u mapping=%#x",
                     desc->format,
                     desc->dimension,
                     desc->component_mapping);
        }
    }

    if (!destination)
        return;

    if (resource == NULL) {
        /* Provisional null descriptor representation. */
        memset((void *)(uintptr_t)destination, 0, 32);
        return;
    }

    struct d3d12_srv_desc default_view = {0};
    if (!desc && resource && resource->desc.dimension == 3 &&
        resource->desc.depth_or_array_size == 1 && resource->desc.sample_count == 1) {
        default_view.format = resource->desc.format;
        default_view.dimension = 4;
        default_view.component_mapping = 0x1688u;
        default_view.data[0] = (uint64_t)UINT32_MAX << 32;
        desc = &default_view;
    }

    uint32_t words[8];
    if (gfx10_buffer_views_enabled() && resource && desc && desc->dimension == 1 &&
        gfx10_build_buffer_view(resource,
                                desc->format,
                                desc->component_mapping,
                                desc->data[0],
                                (uint32_t)desc->data[1],
                                (uint32_t)(desc->data[1] >> 32),
                                gfx10_view_dword(desc->data, 4),
                                words)) {
        memcpy((void *)(uintptr_t)destination, words, sizeof(words));
        log_dbg("GFX10 buffer SRV: dst=%#llx words=%08x %08x %08x %08x (experimental)",
                (unsigned long long)destination,
                words[0],
                words[1],
                words[2],
                words[3]);
        return;
    }
    if (resource && desc && desc->dimension != 1) {
        const char *reason = gfx10_build_image_view(resource,
                                                    desc->format,
                                                    desc->dimension,
                                                    desc->component_mapping,
                                                    desc->data,
                                                    false,
                                                    words);
        if (!reason)
            gfx10_store_image_view("SRV", destination, words);
        else if (native_image_srv_reference(resource, desc, words)) {
            memcpy((void *)(uintptr_t)destination, words, sizeof(words));
            log_dbg("Deferred image SRV: va=%#llx dst=%#llx format=%u reason=%s",
                    (unsigned long long)resource->gpu_address,
                    (unsigned long long)destination, desc->format, reason);
        } else {
            memset((void *)(uintptr_t)destination, 0, sizeof(words));
            gfx10_log_view("SRV", resource, desc->format, desc->dimension, destination, reason);
        }
        return;
    }
    gfx10_log_view("SRV",
                   resource,
                   desc ? desc->format : 0,
                   desc ? desc->dimension : 0,
                   destination,
                   !desc                           ? "default view unimplemented"
                   : desc->dimension != 1          ? "image view"
                   : !gfx10_buffer_views_enabled() ? "buffer encoder disabled"
                                                   : "unsupported buffer profile");
}

void PE_MS_ABI device_create_render_target_view(struct xbox_device *device,
                                                struct xbox_resource *resource,
                                                const uint32_t *desc,
                                                uintptr_t destination)
{
    (void)device;

    if (!destination || !desc || !resource) {
        log_err("CreateRenderTargetView: invalid arguments "
                "resource=%p desc=%p destination=%p",
                (void *)resource,
                (const void *)desc,
                (void *)destination);
        return;
    }

    struct software_rtv view = {
        .resource_address = resource->gpu_address,
        .format = desc[0],
        .dimension = desc[1],
    };

    switch (view.dimension) {
    case 4: /* Texture2D */
        view.mip = desc[2];
        view.plane = desc[3];
        break;

    case 6: /* Texture2DMS */
        view.mip = 0;
        view.plane = 0;
        break;

    case 8: { /* Texture3D: MipSlice, FirstWSlice, WSize */
        view.mip = desc[2];
        view.first_w_slice = desc[3];
        if (resource->desc.dimension != 4 || view.mip >= resource->desc.mip_levels ||
            view.mip >= 16) {
            log_err("CreateRenderTargetView: invalid 3D resource/mip=%u", view.mip);
            return;
        }
        uint32_t depth = resource->desc.depth_or_array_size >> view.mip;
        if (!depth)
            depth = 1;
        if (view.first_w_slice >= depth) {
            log_err("CreateRenderTargetView: invalid first W slice=%u depth=%u",
                    view.first_w_slice,
                    depth);
            return;
        }
        uint32_t remaining = depth - view.first_w_slice;
        view.w_size = desc[4] == UINT32_MAX ? remaining : desc[4];
        if (!view.w_size || view.w_size > remaining) {
            log_err(
                "CreateRenderTargetView: invalid WSize=%u remaining=%u", view.w_size, remaining);
            return;
        }
        break;
    }

    default:
        log_err("CreateRenderTargetView: unsupported dimension=%u "
                "format=%u destination=%p",
                view.dimension,
                view.format,
                (void *)destination);
        return;
    }

    memcpy((void *)destination, &view, sizeof(view));

    log_dbg("CreateRenderTargetView: format=%u dimension=%u "
            "mip=%u plane=%u first_w_slice=%u w_size=%u destination=%p (software)",
            view.format,
            view.dimension,
            view.mip,
            view.plane,
            view.first_w_slice,
            view.w_size,
            (void *)destination);
}

void PE_MS_ABI device_create_depth_stencil_view(struct xbox_device *device,
                                                struct xbox_resource *resource,
                                                const struct d3d12_dsv_desc *desc,
                                                uintptr_t destination)
{
    (void)device;

    if (!destination || !resource || !desc) {
        log_err("CreateDepthStencilView: unsupported arguments");
        return;
    }

    struct software_dsv view = {
        .resource_address = resource->gpu_address,
        .format = desc->format,
        .dimension = desc->dimension,
        .flags = desc->flags,
    };

    switch (desc->dimension) {
    case 1: /* Texture1D */
    case 3: /* Texture2D */
        view.data[0] = desc->data[0];
        break;

    case 2: /* Texture1DArray */
    case 4: /* Texture2DArray */
        memcpy(view.data, desc->data, sizeof(view.data));
        break;

    case 5: /* Texture2DMS */
        break;

    case 6: /* Texture2DMSArray */
        view.data[0] = desc->data[0];
        view.data[1] = desc->data[1];
        break;

    default:
        log_err("CreateDepthStencilView: unsupported dimension=%u", desc->dimension);
        return;
    }

    memcpy((void *)destination, &view, sizeof(view));

    log_info("D3D12Device::CreateDepthStencilView: "
             "caller=%p resource=%p address=0x%llx "
             "format=%u dimension=%u flags=0x%x "
             "destination=%p (software)",
             __builtin_return_address(0),
             (void *)resource,
             (unsigned long long)view.resource_address,
             view.format,
             view.dimension,
             view.flags,
             (void *)destination);
}

void PE_MS_ABI device_create_unordered_access_view(struct xbox_device *device,
                                                   struct xbox_resource *resource,
                                                   struct xbox_resource *counter_resource,
                                                   const struct d3d12_uav_desc *desc,
                                                   uint64_t destination)
{
    log_info("D3D12Device::CreateUnorderedAccessView: "
             "caller=%p device=%p resource=%p "
             "counter=%p destination=0x%llx",
             __builtin_return_address(0),
             (void *)device,
             (void *)resource,
             (void *)counter_resource,
             (unsigned long long)destination);

    if (desc != NULL) {
        if (desc->dimension == 1) {
            log_info("UAVDesc: format=%u dimension=1 first=%#llx count=%u stride=%u "
                     "counter_offset=%#llx flags=%#x",
                     desc->format,
                     (unsigned long long)desc->data[0],
                     gfx10_view_dword(desc->data, 2),
                     gfx10_view_dword(desc->data, 3),
                     (unsigned long long)desc->data[2],
                     gfx10_view_dword(desc->data, 6));
        } else if (desc->dimension == 2 || desc->dimension == 4) {
            log_info("UAVDesc: format=%u dimension=%u mip=%u plane=%u",
                     desc->format,
                     desc->dimension,
                     gfx10_view_dword(desc->data, 0),
                     desc->dimension == 4 ? gfx10_view_dword(desc->data, 1) : 0);
        } else if (desc->dimension == 8) {
            log_info("UAVDesc: format=%u dimension=8 mip=%u first_w_slice=%u w_size=%u",
                     desc->format,
                     gfx10_view_dword(desc->data, 0),
                     gfx10_view_dword(desc->data, 1),
                     gfx10_view_dword(desc->data, 2));
        } else {
            log_info("UAVDesc: format=%u dimension=%u", desc->format, desc->dimension);
        }
    }

    if (!destination)
        return;

    if (resource == NULL && counter_resource == NULL && desc != NULL) {
        /* Provisional null UAV representation. */
        memset((void *)(uintptr_t)destination, 0, 32);
        return;
    }

    uint32_t words[8];
    if (gfx10_buffer_views_enabled() && resource && desc && desc->dimension == 1 &&
        !counter_resource && desc->data[2] == 0 &&
        gfx10_build_buffer_view(resource,
                                desc->format,
                                0x1688,
                                desc->data[0],
                                (uint32_t)desc->data[1],
                                (uint32_t)(desc->data[1] >> 32),
                                gfx10_view_dword(desc->data, 6),
                                words)) {
        memcpy((void *)(uintptr_t)destination, words, sizeof(words));
        log_dbg("GFX10 buffer UAV: dst=%#llx words=%08x %08x %08x %08x (experimental)",
                (unsigned long long)destination,
                words[0],
                words[1],
                words[2],
                words[3]);
        return;
    }
    if (resource && desc && desc->dimension != 1 && !counter_resource) {
        const char *reason = gfx10_build_image_view(
            resource, desc->format, desc->dimension, 0x1688u, desc->data, true, words);
        if (!reason)
            gfx10_store_image_view("UAV", destination, words);
        else
            gfx10_log_view("UAV", resource, desc->format, desc->dimension, destination, reason);
        return;
    }
    gfx10_log_view("UAV",
                   resource,
                   desc ? desc->format : 0,
                   desc ? desc->dimension : 0,
                   destination,
                   counter_resource                ? "counter resource"
                   : !desc                         ? "default view unimplemented"
                   : desc->dimension != 1          ? "image view"
                   : !gfx10_buffer_views_enabled() ? "buffer encoder disabled"
                                                   : "unsupported buffer profile");
}

void PE_MS_ABI device_create_raw_srv_x(struct xbox_device *device,
                                       const void *resource_desc,
                                       const void *view_desc,
                                       uint64_t destination)
{
    if (!destination)
        return;

    struct d3d12_resource_desc description = {0};
    struct d3d12_raw_srv_desc_x raw_view = {0};
    uint32_t words[8] = {0};
    const char *reason = "missing raw resource or view description";

    struct iovec local[2] = {{&description, sizeof(description)}, {&raw_view, sizeof(raw_view)}};
    struct iovec remote[2] = {{(void *)resource_desc, sizeof(description)}, {(void *)view_desc, sizeof(raw_view)}};
    if (!resource_desc || !view_desc ||
        (uintptr_t)resource_desc > UINTPTR_MAX - sizeof(description) ||
        (uintptr_t)view_desc > UINTPTR_MAX - sizeof(raw_view) ||
        process_vm_readv(getpid(), local, 2, remote, 2, 0) != (ssize_t)(sizeof(description) + sizeof(raw_view)))
        goto rejected;

    if (!((description.dimension == 1 && raw_view.view.dimension == 1) ||
          (description.dimension == 3 && raw_view.view.dimension == 4))) {
        reason = "unverified raw SRV dimension";
        goto rejected;
    }

    reason = gfx10_build_raw_srv_x(&description, &raw_view, words);
    if (!reason) {
        if (description.dimension == 1) {
            memcpy((void *)(uintptr_t)destination, words, sizeof(words));
            log_dbg("GFX10 buffer RawSRVX: dst=%#llx words=%08x %08x %08x %08x "
                    "(experimental)",
                    (unsigned long long)destination,
                    words[0], words[1], words[2], words[3]);
            return;
        }
        gfx10_store_image_view("RawSRVX", destination, words);
        log_dbg("RawSRVX image: device=%p va=%#llx dst=%#llx size=%llux%u "
                "format=%u layout=%#x mips=%u",
                (void *)device,
                (unsigned long long)raw_view.gpu_address,
                (unsigned long long)destination,
                (unsigned long long)description.width,
                description.height,
                raw_view.view.format,
                description.layout,
                description.mip_levels);
        return;
    }

rejected:
    /* Keep the previous null-descriptor behavior for unverified profiles.
     * Never treat an unknown layout as linear or an unknown pointer as a VA. */
    memset((void *)(uintptr_t)destination, 0, sizeof(words));
    log_dbg("RawSRVX rejected: %s resource_dim=%u view_dim=%u format=%u "
            "layout=%#x size=%llux%u va=%#llx dst=%#llx",
            reason,
            description.dimension,
            raw_view.view.dimension,
            raw_view.view.format,
            description.layout,
            (unsigned long long)description.width,
            description.height,
            (unsigned long long)raw_view.gpu_address,
            (unsigned long long)destination);
}

void PE_MS_ABI device_create_sampler_x(struct xbox_device *device,
                                       const void *desc,
                                       uintptr_t destination)
{
    log_info("D3D12Device::CreateSamplerX: "
             "caller=%p device=%p desc=%p destination=%p",
             __builtin_return_address(0),
             (void *)device,
             desc,
             (void *)destination);

    if (desc == NULL || destination == 0)
        return;

    uint32_t words[21];
    memcpy(words, desc, sizeof(words));

    log_dbg("SamplerX filters: mag=%u min=%u z=%u mip=%u", words[1], words[2], words[3], words[4]);

    log_dbg("SamplerX fields: [%u, %u, %u]", words[6], words[7], words[8]);

    log_dbg(
        "SamplerX border: [%08x, %08x, %08x, %08x]", words[17], words[18], words[19], words[20]);

    /*
     * Discovery-only placeholder.
     * Not a valid Scarlett hardware sampler descriptor.
     */
    memset((void *)destination, 0, 16);
}

void PE_MS_ABI device_copy_descriptors_simple(struct xbox_device *device,
                                              uint32_t count,
                                              uintptr_t destination,
                                              uintptr_t source,
                                              uint32_t type)
{
    uint32_t increment = descriptor_increment_size(type);

    log_dbg("D3D12Device::CopyDescriptorsSimple: "
            "caller=%p device=%p count=%u "
            "destination=%p source=%p type=%u stride=%u",
            __builtin_return_address(0),
            (void *)device,
            count,
            (void *)destination,
            (void *)source,
            type,
            increment);

    if (!count || !increment || !destination || !source)
        return;

    if (count > SIZE_MAX / increment)
        return;

    memmove((void *)destination, (const void *)source, (size_t)count * increment);
}

void PE_MS_ABI device_create_cbv(struct xbox_device *device,
                                 const void *desc,
                                 uintptr_t destination)
{
    (void)device;
    struct software_cbv cbv = {0};
    if (desc) {
        memcpy(&cbv.address, desc, 8);
        memcpy(&cbv.size, (const uint8_t *)desc + 8, 4);
    }
    if (destination)
        memcpy((void *)destination, &cbv, sizeof(cbv));
    log_dbg("CreateConstantBufferView: va=%#llx size=%u dst=%p (software descriptor)",
            (unsigned long long)cbv.address,
            cbv.size,
            (void *)destination);
}

void PE_MS_ABI device_create_sampler_pc(struct xbox_device *device,
                                        const void *desc,
                                        uintptr_t destination)
{
    (void)device;
    /* Standard sampler has a different layout from #61; do not read it as X. */
    if (destination && desc)
        memset((void *)destination, 0, 16);
    log_dbg("CreateSampler: desc=%p dst=%p (placeholder)", desc, (void *)destination);
}

void PE_MS_ABI device_create_raw_uav_x(struct xbox_device *device,
                                       const void *resource_desc,
                                       const void *view_desc,
                                       uint64_t destination)
{
    (void)device;
    uint64_t address = 0, counter = 0;
    if (view_desc) {
        memcpy(&address, (const uint8_t *)view_desc + 0x28, 8);
        memcpy(&counter, (const uint8_t *)view_desc + 0x30, 8);
    }
    if (destination)
        memset((void *)(uintptr_t)destination, 0, 32);
    log_dbg("CreateRawUAVX: resource=%p view=%p va=%#llx counter=%#llx dst=%#llx (placeholder)",
            resource_desc,
            view_desc,
            (unsigned long long)address,
            (unsigned long long)counter,
            (unsigned long long)destination);
}

void PE_MS_ABI device_copy_descriptors(struct xbox_device *device,
                                       uint32_t nd,
                                       const uintptr_t *dsts,
                                       const uint32_t *dsizes,
                                       uint32_t ns,
                                       const uintptr_t *srcs,
                                       const uint32_t *ssizes,
                                       uint32_t type)
{
    uint32_t stride = descriptor_increment_size(type);
    if (!stride || (nd && !dsts) || (ns && !srcs))
        return;
    uint64_t dn = 0, sn = 0;
    for (uint32_t i = 0; i < nd; ++i)
        dn += dsizes ? dsizes[i] : 1;
    for (uint32_t i = 0; i < ns; ++i)
        sn += ssizes ? ssizes[i] : 1;
    if (dn != sn || dn > SIZE_MAX / stride) {
        log_warn("CopyDescriptors: unequal or oversized ranges");
        return;
    }
    uint32_t d = 0, t = 0, di = 0, si = 0;
    while (d < nd && t < ns) {
        uint32_t dc = dsizes ? dsizes[d] : 1, sc = ssizes ? ssizes[t] : 1;
        if (di == dc) {
            ++d;
            di = 0;
            continue;
        }
        if (si == sc) {
            ++t;
            si = 0;
            continue;
        }
        uint32_t n = dc - di < sc - si ? dc - di : sc - si;
        uint64_t doff = (uint64_t)di * stride, soff = (uint64_t)si * stride;
        uint64_t bytes = (uint64_t)n * stride;
        if (!dsts[d] || !srcs[t] || doff > UINTPTR_MAX - dsts[d] || soff > UINTPTR_MAX - srcs[t] ||
            bytes > UINTPTR_MAX - dsts[d] - doff || bytes > UINTPTR_MAX - srcs[t] - soff) {
            log_err("CopyDescriptors: invalid address range");
            return;
        }
        device_copy_descriptors_simple(device, n, dsts[d] + doff, srcs[t] + soff, type);
        di += n;
        si += n;
    }
}
