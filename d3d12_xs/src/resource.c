#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/format.h"
#include "internal/gfx10/descriptor.h"
#include "internal/memory.h"
#include "internal/resource.h"
#include "internal/vulkan/image.h"

/* Only the first two entries of the exported hook table are used here. */
struct xmem_allocation_hooks {
    void *(PE_MS_ABI *allocate)(size_t size, uint64_t attributes);
    void(PE_MS_ABI *release)(void *address, uint64_t attributes);
};

/*
 * The title dispatches display allocations through allocator 128. Its pool
 * hook handles page class 2 and rounds individual requests to 64 KiB.
 * Other attribute fields have not been established for this resource path.
 */
#define DISPLAY_XMEM_ATTRIBUTES ((UINT64_C(128) << 16) | (UINT64_C(2) << 14))

struct d3d12_range {
    size_t begin;
    size_t end;
};

static void resource_unregister_vulkan_backing(struct xbox_resource *resource);

static void resource_register_vulkan_backing(struct xbox_resource *resource);

static const uint8_t resource_iid[16] = {
    0xbe,
    0x42,
    0x64,
    0x69,
    0x2e,
    0xa7,
    0x59,
    0x40,
    0xbc,
    0x79,
    0x5b,
    0x5c,
    0x98,
    0x04,
    0x0f,
    0xad,
};

static void placed_resource_destroy(struct com_object *object)
{
    resource_unregister_vulkan_backing((struct xbox_resource *)object);
}

static uint64_t PE_MS_ABI resource_get_gpu_virtual_address(struct xbox_resource *resource)
{
    log_dbg("D3D12Resource::GetGPUVirtualAddress: "
            "object=%p address=0x%llx",
            (void *)resource,
            (unsigned long long)resource->gpu_address);

    if (resource->base.debug_object_mapping_size) {
        long page_size = sysconf(_SC_PAGESIZE);
        log_info("Resource vtable watch: object=%p actual=%p expected=%p caller=%p",
                 (void *)resource,
                 (void *)resource->base.methods,
                 (void *)resource->base.debug_expected_methods,
                 __builtin_return_address(0));
        if (resource->base.methods != resource->base.debug_expected_methods) {
            log_err(
                "Resource vtable watch: already corrupted before GetGPUVirtualAddress returned");
            PATCH_ABORT();
        }
        if (page_size <= 0 || mprotect(resource, (size_t)page_size, PROT_READ) != 0) {
            log_err("Resource vtable watch: mprotect failed");
            PATCH_ABORT();
        }
        log_info(
            "Resource vtable watch: armed read-only page object=%p bytes=%ld (first write traps)",
            (void *)resource,
            page_size);
    }
    return resource->gpu_address;
}

static int32_t PE_MS_ABI resource_map(struct xbox_resource *resource,
                                      uint32_t subresource,
                                      const struct d3d12_range *range,
                                      void **out)
{
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    log_info("D3D12Resource::Map: caller=%p object=%p "
             "subresource=%u address=0x%llx "
             "range=[0x%zx, 0x%zx] has_range=%d",
             __builtin_return_address(0),
             (void *)resource,
             subresource,
             (unsigned long long)resource->gpu_address,
             range ? range->begin : 0,
             range ? range->end : 0,
             range != NULL);

    if (subresource != 0)
        PATCH_RETURN_ERROR(E_NOTIMPL);

    if (!resource->gpu_address)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    if (range && range->end < range->begin)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    if (range && resource->owned_size && range->end > resource->owned_size)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    *out = (void *)(uintptr_t)resource->gpu_address;

    return S_OK;
}

static void PE_MS_ABI resource_unmap(struct xbox_resource *resource,
                                     uint32_t subresource,
                                     const struct d3d12_range *range)
{
    log_info("D3D12Resource::Unmap: caller=%p object=%p "
             "subresource=%u range=[0x%zx, 0x%zx] "
             "has_range=%d",
             __builtin_return_address(0),
             (void *)resource,
             subresource,
             range ? range->begin : 0,
             range ? range->end : 0,
             range != NULL);
}

/* Microsoft C++ instance-method ABI: RCX=this, RDX=hidden result
 * storage. Return the caller's result pointer in RAX. This is not the
 * free-function aggregate-return ABI. The reverse argument order wrote
 * a 56-byte descriptor over the COM object, including its vtable. */
static struct d3d12_resource_desc *PE_MS_ABI resource_get_desc(struct xbox_resource *resource,
                                                               struct d3d12_resource_desc *out)
{
    log_dbg("D3D12Resource::GetDesc: caller=%p object=%p out=%p",
            __builtin_return_address(0),
            (void *)resource,
            (void *)out);

    *out = resource->desc;

    return out;
}

/* Narrow diagnostic for the exact resource profile implicated in the log.
 * Protect only a dedicated mmap allocation, never a malloc arena page.
 * This is a first-write trap, not a fix: legitimate writes to other fields
 * on the same page can also stop execution. */
static bool resource_watch_profile(const struct d3d12_resource_desc *desc)
{
    const char *enabled = getenv("LOADER_D3D12_WATCH_RESOURCE");
    return enabled && strcmp(enabled, "1") == 0 && desc->dimension == 3 && desc->width == 2048 &&
           desc->height == 456 && desc->depth_or_array_size == 1 && desc->mip_levels == 4 &&
           desc->format == 42 && desc->layout == 0x102;
}

static int32_t create_resource(struct xbox_device *device,
                               uint64_t address,
                               const struct d3d12_resource_desc *desc,
                               uint32_t initial_state,
                               const uint8_t *iid,
                               void **out)
{
    if (!iid_equal(iid, resource_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_resource *resource =
        (struct xbox_resource *)com_create_internal(sizeof(*resource),
                                                    "Resource",
                                                    resource_iid,
                                                    &device->base,
                                                    true,
                                                    resource_watch_profile(desc));

    if (resource == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    resource->gpu_address = address;
    resource->desc = *desc;
    resource->initial_state = initial_state;
    resource->base.destroy = placed_resource_destroy;
    resource_register_vulkan_backing(resource);

    COM_METHOD(&resource->base, 8, resource_map);
    COM_METHOD(&resource->base, 9, resource_unmap);
    COM_METHOD(&resource->base, 10, resource_get_desc);
    COM_METHOD(&resource->base, 11, resource_get_gpu_virtual_address);

    *out = resource;

    com_log_created(&resource->base);

    return S_OK;
}

int32_t PE_MS_ABI device_create_placed_resource_x(struct xbox_device *device,
                                                  uint64_t address,
                                                  const struct d3d12_resource_desc *desc,
                                                  uint32_t initial_state,
                                                  const void *clear_value,
                                                  const uint8_t *iid,
                                                  void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreatePlacedResourceX", iid);

    log_info("D3D12Device::CreatePlacedResourceX: "
             "caller=%p address=0x%llx state=0x%x clear=%p",
             __builtin_return_address(0),
             (unsigned long long)address,
             initial_state,
             clear_value);

    log_info("ResourceDesc: dimension=%u alignment=0x%llx "
             "width=0x%llx height=%u depth=%u mips=%u "
             "format=%u samples=%u quality=%u "
             "layout=0x%x flags=0x%x reserved=0x%x",
             desc->dimension,
             (unsigned long long)desc->alignment,
             (unsigned long long)desc->width,
             desc->height,
             (unsigned int)desc->depth_or_array_size,
             (unsigned int)desc->mip_levels,
             desc->format,
             desc->sample_count,
             desc->sample_quality,
             desc->layout,
             desc->flags,
             desc->reserved);

    return create_resource(device, address, desc, initial_state, iid, out);
}

/* Xbox-specific DXGI formats. These are guest formats, not host Vulkan
 * formats; do not substitute the desktop resource format here. */
static bool resource_xbox_depth_format(uint32_t format)
{
    return format >= 118 && format <= 120;
}

/* Discovery allocation model for the D16S8 family. The two texel planes
 * have different element sizes. Use a conservative 64 KiB tile per mip
 * region and per array slice, with no mip-tail packing. HTILE is estimated
 * separately. This is NOT a verified Scarlett swizzle/metadata layout.
 * Keep it separate from the linear copy-footprint format table. */
static bool resource_xbox_depth_size(const struct d3d12_resource_desc *desc, uint64_t *size)
{
    if (desc->dimension != 3 || !desc->width || !desc->height || !desc->depth_or_array_size ||
        !desc->sample_count || desc->width > 16384 || desc->height > 16384)
        return false;

    uint64_t w = desc->width, h = desc->height;
    uint32_t full_mips = 1;
    for (uint64_t n = w > h ? w : h; n > 1; n >>= 1)
        ++full_mips;
    uint32_t mips = desc->mip_levels ? desc->mip_levels : full_mips;
    if (mips > full_mips)
        return false;

    const bool depth_target = (desc->flags & 2u) != 0 && mips == 1;
    const bool depth_plane = desc->format != 120 || depth_target;
    const bool stencil_plane = desc->format != 119 || (depth_target && !(desc->flags & 1u));
    uint64_t total = 0;

    if (depth_target) {
        uint64_t metadata_w, metadata_h;
        if (!align_up_u64(w, 1024, &metadata_w) || !align_up_u64(h, 1024, &metadata_h) ||
            !multiply_u64(&metadata_w, metadata_h))
            return false;
        uint64_t metadata = metadata_w / 16;
        if (!multiply_u64(&metadata, desc->depth_or_array_size) ||
            !multiply_u64(&metadata, desc->sample_count) ||
            !align_up_u64(metadata, 0x10000, &total))
            return false;
    }

    for (uint32_t mip = 0; mip < mips; ++mip) {
        /* 64 KiB 2D tiles: 256x128 (16-bit) or 256x256 (8-bit).
         * Scaling by the sample count is an estimate for MSAA. */
        for (unsigned plane = 0; plane < 2; ++plane) {
            if ((plane == 0 && !depth_plane) || (plane == 1 && !stencil_plane))
                continue;
            uint64_t tile_height = plane == 0 ? 128 : 256;
            uint64_t bytes = 1 + (w - 1) / 256;
            if (!multiply_u64(&bytes, 1 + (h - 1) / tile_height) ||
                !multiply_u64(&bytes, 0x10000) ||
                !multiply_u64(&bytes, desc->depth_or_array_size) ||
                !multiply_u64(&bytes, desc->sample_count) || !add_u64(&total, bytes))
                return false;
        }
        if (w > 1)
            w >>= 1;
        if (h > 1)
            h >>= 1;
    }

    *size = total;
    return total != 0;
}

static bool resource_allocation_alignment(const struct d3d12_resource_desc *desc,
                                          uint64_t *alignment)
{
    if (desc->alignment == 0) {
        *alignment = desc->sample_count > 1 ? 0x400000 : 0x10000;
        return true;
    }

    if (desc->alignment != 0x1000 && desc->alignment != 0x10000 && desc->alignment != 0x400000)
        return false;

    *alignment = desc->alignment;
    /* The special depth-plane estimator uses 64 KiB tiles. A 4 KiB
     * request must not advertise an alignment smaller than this model. */
    if (desc->dimension == 3 &&
        (resource_xbox_depth_format(desc->format) || desc->layout == 0x109) && *alignment < 0x10000)
        *alignment = 0x10000;
    return true;
}

/* Keep the software allocation footprint at least as large as the XG
 * copy layout for explicit linear / supported non-XOR surfaces. This is
 * the same block geometry and padding as xg_xs.c, not a copyable footprint. */
static bool resource_xg_copy_size(const struct d3d12_resource_desc *desc,
                                  const struct d3d12_format_block *block,
                                  uint64_t *size)
{
    uint64_t w = 1 + (desc->width - 1) / block->width;
    uint64_t h = 1 + ((uint64_t)desc->height - 1) / block->height;
    uint64_t total = 0;
    if (desc->layout == 0x100 || desc->layout == 1) {
        for (uint32_t mip = 0; mip < desc->mip_levels; ++mip) {
            uint64_t pitch = w;
            if (!multiply_u64(&pitch, block->bytes) || !align_up_u64(pitch, 256, &pitch) ||
                !multiply_u64(&pitch, h) || !add_u64(&total, pitch))
                return false;
            w = w / 2 + w % 2;
            h = h / 2 + h % 2;
        }
    } else if (desc->layout == 0x102 && desc->mip_levels > 1) {
        if (block->width != 1 || block->height != 1 ||
            !gfx10_micro_mip_size(
                desc->width, desc->height, block->bytes, desc->mip_levels, &total))
            return false;
    } else {
        /* GFX10.3 SW_4KB_S / SW_256B_D / SW_64KB_S, in storage elements. */
        static const uint16_t tile_w[3][5] = {
            {64, 64, 32, 32, 16}, {16, 16, 8, 8, 4}, {256, 256, 128, 128, 64}};
        static const uint16_t tile_h[3][5] = {
            {64, 32, 32, 16, 16}, {16, 8, 8, 4, 4}, {256, 128, 128, 64, 64}};
        static const uint32_t tile_bytes[3] = {4096, 256, 65536};
        if (!block->bytes || block->bytes > 16 || (block->bytes & (block->bytes - 1)))
            return false;
        unsigned mode = desc->layout == 0x109 ? 2 : desc->layout == 0x102;
        unsigned b = (unsigned)__builtin_ctz(block->bytes);
        total = 1 + (w - 1) / tile_w[mode][b];
        if (!multiply_u64(&total, 1 + (h - 1) / tile_h[mode][b]) ||
            !multiply_u64(&total, tile_bytes[mode]))
            return false;
    }
    if (!multiply_u64(&total, desc->depth_or_array_size))
        return false;
    *size = total;
    return total != 0;
}

/* Match the streamed 0x10a BC layout in xg_compute_texture_layout:
 * standard mips occupy whole 64 KiB tiles; the packed tail uses a
 * half-width/full-height boundary, 256-byte mip alignment and a
 * 64 KiB-aligned footprint per array slice. This is not hardware swizzling. */
static bool resource_xg_bc_streaming_size(const struct d3d12_resource_desc *desc,
                                          const struct d3d12_format_block *block,
                                          uint32_t mip_levels,
                                          uint64_t *size)
{
    const uint64_t tile_width = block->bytes == 8 ? 512 : 256;
    const uint64_t tile_height = 256;
    uint64_t width = desc->width, height = desc->height;
    uint64_t standard_size = 0, tail_size = 0;
    bool packed = false;

    for (uint32_t mip = 0; mip < mip_levels; ++mip) {
        if (mip_levels > 1 && (packed || (width <= tile_width / 2 && height <= tile_height &&
                                          mip_levels - mip <= 12))) {
            packed = true;
            uint64_t bytes = 1 + (width - 1) / 4;
            if (!multiply_u64(&bytes, 1 + (height - 1) / 4) ||
                !multiply_u64(&bytes, block->bytes) || !align_up_u64(tail_size, 256, &tail_size) ||
                !add_u64(&tail_size, bytes))
                return false;
        } else {
            uint64_t bytes = 1 + (width - 1) / tile_width;
            if (!multiply_u64(&bytes, 1 + (height - 1) / tile_height) ||
                !multiply_u64(&bytes, 0x10000) || !add_u64(&standard_size, bytes))
                return false;
        }
        if (width > 1)
            width >>= 1;
        if (height > 1)
            height >>= 1;
    }

    if (!align_up_u64(tail_size, 0x10000, &tail_size) || !add_u64(&standard_size, tail_size) ||
        !multiply_u64(&standard_size, desc->depth_or_array_size))
        return false;
    *size = standard_size;
    return true;
}

/* Match XG's thin non-XOR 4 KiB BC macro-tile model for both explicit
 * 0x105 and the observed implicit small-alignment allocation queries.
 * Eight packed levels fit in one shared 4 KiB tile. Scarlett hardware
 * correspondence is inferred, not independently validated. */
static bool resource_xg_bc_small_tile_size(const struct d3d12_resource_desc *desc,
                                           const struct d3d12_format_block *block,
                                           uint32_t mip_levels,
                                           uint64_t *size)
{
    const uint64_t tile_w = block->bytes == 8 ? 32 : 16;
    const uint64_t tile_h = 16;
    uint64_t w = desc->width, h = desc->height;
    uint64_t total = 0;
    for (uint32_t mip = 0; mip < mip_levels; ++mip) {
        uint64_t bx = 1 + (w - 1) / 4;
        uint64_t by = 1 + (h - 1) / 4;
        if (mip_levels > 1 && bx <= tile_w / 2 && by <= tile_h && mip_levels - mip <= 8) {
            if (!add_u64(&total, 4096))
                return false;
            break;
        }
        uint64_t bytes = 1 + (bx - 1) / tile_w;
        if (!multiply_u64(&bytes, 1 + (by - 1) / tile_h) || !multiply_u64(&bytes, 4096) ||
            !add_u64(&total, bytes))
            return false;
        if (w > 1)
            w >>= 1;
        if (h > 1)
            h >>= 1;
    }
    if (!multiply_u64(&total, desc->depth_or_array_size))
        return false;
    *size = total;
    return true;
}

static bool resource_estimated_size(const struct d3d12_resource_desc *desc, uint64_t *size)
{
    if (desc->dimension == 1) {
        *size = desc->width;
        return desc->width != 0;
    }

    if (desc->dimension < 2 || desc->dimension > 4 || desc->width == 0 || desc->height == 0 ||
        desc->depth_or_array_size == 0 || desc->sample_count == 0)
        return false;

    if (resource_xbox_depth_format(desc->format))
        return resource_xbox_depth_size(desc, size);

    struct d3d12_format_block block;

    /* Xbox R10G10B10_7E3_A2_FLOAT and R10G10B10_6E4_A2_FLOAT
     * occupy four bytes per guest texel, regardless of host remapping. */
    if (desc->format == 116 || desc->format == 117)
        block = (struct d3d12_format_block){1, 1, 4};
    else if (!format_block_info(desc->format, &block))
        return false;

    uint64_t width = desc->width;
    uint64_t height = desc->dimension == 2 ? 1 : desc->height;
    uint64_t depth = desc->dimension == 4 ? desc->depth_or_array_size : 1;
    uint64_t array_size = desc->dimension == 4 ? 1 : desc->depth_or_array_size;
    uint32_t mip_levels = desc->mip_levels;

    if (mip_levels == 0) {
        uint64_t max_dimension = width;

        if (height > max_dimension)
            max_dimension = height;

        if (depth > max_dimension)
            max_dimension = depth;

        mip_levels = 1;

        while (max_dimension > 1) {
            max_dimension >>= 1;
            ++mip_levels;
        }
    }

    uint64_t total = 0;

    for (uint32_t mip = 0; mip < mip_levels; ++mip) {
        uint64_t blocks_x = 1 + (width - 1) / block.width;
        uint64_t blocks_y = 1 + (height - 1) / block.height;
        uint64_t level_size = blocks_x;

        if (!multiply_u64(&level_size, blocks_y) || !multiply_u64(&level_size, depth) ||
            !multiply_u64(&level_size, array_size) || !multiply_u64(&level_size, block.bytes) ||
            !multiply_u64(&level_size, desc->sample_count) || !add_u64(&total, level_size))
            return false;

        if (width > 1)
            width >>= 1;

        if (height > 1)
            height >>= 1;

        if (depth > 1)
            depth >>= 1;
    }

    /* Streaming descriptors must reserve the same whole-tile footprint
     * as XG, including the standalone mip immediately preceding the tail. */
    if (desc->layout == 0x10a && desc->dimension == 3 && desc->sample_count == 1 &&
        !(desc->flags & 2u) && block.width == 4 && block.height == 4 &&
        (block.bytes == 8 || block.bytes == 16)) {
        uint64_t footprint;
        if (!resource_xg_bc_streaming_size(desc, &block, mip_levels, &footprint))
            return false;
        if (footprint > total)
            total = footprint;
    }

    /* The engine also queries non-streamed BC mip chains with an
     * implicit layout and 4 KiB alignment. Rounding only the sum of
     * tight BC bytes loses per-mip tile padding (observed 0x3000 vs
     * 0x4000). Do not change the explicit 0x10a streaming path. */
    if ((desc->layout == 0x105 || (desc->layout == 0 && desc->alignment == 0x1000)) &&
        desc->dimension == 3 && desc->sample_count == 1 && desc->sample_quality == 0 &&
        !(desc->flags & 3u) && mip_levels <= 15 && block.width == 4 && block.height == 4 &&
        (block.bytes == 8 || block.bytes == 16)) {
        uint64_t footprint;
        if (!resource_xg_bc_small_tile_size(desc, &block, mip_levels, &footprint))
            return false;
        if (footprint > total)
            total = footprint;
    }

    /* XG accepts a subset of these profiles. Never shrink the existing
     * estimate and do not alter depth/stencil or MSAA sizing here. */
    /* The guest allocation query deliberately drops the explicit swizzle
     * for some resources (layout == 0). For ordinary single-mip 2D color
     * surfaces requesting 4 KiB alignment, use the same 4 KiB tile geometry
     * as the existing XG 0x105 model rather than just rounding tight bytes.
     * Observed 128x4 RGBA16_UNORM: four 32x16 tiles, 16 KiB total.
     * This is an inferred default, not a verified general Scarlett policy.
     * Leave explicit layouts, MSAA, BC/packed formats and depth aliases
     * to their separate sizing paths. */
    struct d3d12_resource_desc implicit_desc;
    if (desc->layout == 0 && desc->alignment == 0x1000 && desc->dimension == 3 &&
        desc->mip_levels == 1 && desc->sample_count == 1 && !(desc->flags & 3u) &&
        block.width == 1 && block.height == 1 && block.bytes <= 16 &&
        !(block.bytes & (block.bytes - 1)) && !(desc->format >= 19 && desc->format <= 22) &&
        !(desc->format >= 39 && desc->format <= 40) &&
        !(desc->format >= 44 && desc->format <= 47) && desc->format != 53 && desc->format != 55) {
        implicit_desc = *desc;
        implicit_desc.layout = 0x105;
        desc = &implicit_desc;
    }
    bool linear = desc->layout == 0x100 || desc->layout == 1;
    bool small_tile = desc->layout == 0x109 || desc->layout == 0x105 || desc->layout == 0x102;
    if (desc->sample_count == 1 && !(desc->flags & 3u) && desc->mip_levels &&
        desc->mip_levels <= 15 &&
        ((linear && (desc->dimension == 3 || (desc->dimension == 2 && desc->height == 1) ||
                     (desc->dimension == 4 && desc->mip_levels == 1))) ||
         (small_tile && desc->dimension == 3 &&
          (desc->mip_levels == 1 ||
           (desc->layout == 0x102 && block.width == 1 && block.height == 1)) &&
          block.bytes <= 16 && !(block.bytes & (block.bytes - 1))))) {
        uint64_t footprint;
        if (!resource_xg_copy_size(desc, &block, &footprint))
            return false;
        if (footprint > total)
            total = footprint;
    }
    /* Thick 3D tiles must pad depth as well as width and height.
     * Keep the previous estimate for unsupported profiles. This is the
     * same footprint used by the explicit 3D image descriptor encoder. */
    if (desc->dimension == 4 && desc->layout == 0x105 && desc->sample_count == 1 &&
        desc->mip_levels == 1 && !(desc->flags & 2u) && block.width == 1 && block.height == 1 &&
        block.bytes <= 16 && !(block.bytes & (block.bytes - 1))) {
        uint64_t footprint;
        if (!gfx10_volume_4k_size(
                desc->width, desc->height, desc->depth_or_array_size, block.bytes, &footprint))
            return false;
        if (footprint > total)
            total = footprint;
    }
    *size = total;
    return total != 0;
}

/* Keep UINT64_MAX for truly unsupported/invalid descriptors, but log
 * enough information to diagnose the reason without another debugger run. */
static void allocation_log_failure(void *caller,
                                   uint32_t index,
                                   const struct d3d12_resource_desc *desc,
                                   const char *reason)
{
    PATCH_LOG(err,
              "GetResourceAllocationInfo: caller=%p index=%u reason=%s "
              "dimension=%u width=%llu height=%u array/depth=%u mips=%u "
              "format=%u samples=%u quality=%u alignment=%#llx "
              "layout=%#x flags=%#x reserved=%#x",
              caller,
              index,
              reason,
              desc->dimension,
              (unsigned long long)desc->width,
              desc->height,
              (unsigned)desc->depth_or_array_size,
              (unsigned)desc->mip_levels,
              desc->format,
              desc->sample_count,
              desc->sample_quality,
              (unsigned long long)desc->alignment,
              desc->layout,
              desc->flags,
              desc->reserved);
}

/* Discovery-only estimates; this does not implement real GPU addressing. */
struct d3d12_resource_allocation_info *PE_MS_ABI
device_get_resource_allocation_info(struct d3d12_resource_allocation_info *out,
                                    struct xbox_device *device,
                                    uint32_t visible_mask,
                                    uint32_t count,
                                    const struct d3d12_resource_desc *descs)
{
    (void)device;
    void *caller = __builtin_return_address(0);

    if (out == NULL) {
        PATCH_LOG(err, "GetResourceAllocationInfo: caller=%p NULL output", caller);
        return NULL;
    }

    out->size = UINT64_MAX;
    out->alignment = 0;

    if (count == 0 || descs == NULL) {
        PATCH_LOG(err,
                  "GetResourceAllocationInfo: caller=%p count=%u descs=%p mask=%#x",
                  caller,
                  count,
                  (const void *)descs,
                  visible_mask);
        return out;
    }

    uint64_t total_size = 0;
    uint64_t max_alignment = 0;

    for (uint32_t index = 0; index < count; ++index) {
        const struct d3d12_resource_desc *desc = &descs[index];
        uint64_t allocation_size, alignment, aligned_total;
        const char *failure = NULL;

        if (!resource_allocation_alignment(desc, &alignment))
            failure = "unsupported alignment";
        else if (!resource_estimated_size(desc, &allocation_size))
            failure = "unsupported format/geometry or size overflow";
        else if (!align_up_u64(total_size, alignment, &aligned_total) ||
                 !align_up_u64(allocation_size, alignment, &allocation_size) ||
                 !add_u64(&aligned_total, allocation_size))
            failure = "allocation alignment/size overflow";

        if (failure) {
            allocation_log_failure(caller, index, desc, failure);
            return out;
        }

        if (desc->dimension != 1 &&
            (desc->layout == 0x100 || desc->layout == 0x105 || desc->layout == 0x102 ||
             desc->layout == 0x109 || desc->layout == 1))
            log_dbg(
                "XG allocation: caller=%p dimension=%u format=%u layout=%#x "
                "width=%llu height=%u array/depth=%u mips=%u flags=%#x size=%#llx alignment=%#llx",
                caller,
                desc->dimension,
                desc->format,
                desc->layout,
                (unsigned long long)desc->width,
                desc->height,
                (unsigned)desc->depth_or_array_size,
                (unsigned)desc->mip_levels,
                desc->flags,
                (unsigned long long)allocation_size,
                (unsigned long long)alignment);

        if (desc->dimension != 1 && desc->format >= 116 && desc->format <= 120)
            log_dbg("GetResourceAllocationInfo: caller=%p Xbox format=%u "
                    "width=%llu height=%u array=%u mips=%u samples=%u "
                    "layout=%#x flags=%#x size=%#llx alignment=%#llx estimated",
                    caller,
                    desc->format,
                    (unsigned long long)desc->width,
                    desc->height,
                    (unsigned)desc->depth_or_array_size,
                    (unsigned)desc->mip_levels,
                    desc->sample_count,
                    desc->layout,
                    desc->flags,
                    (unsigned long long)allocation_size,
                    (unsigned long long)alignment);

        total_size = aligned_total;
        if (alignment > max_alignment)
            max_alignment = alignment;
    }

    uint64_t final_size;
    if (!align_up_u64(total_size, max_alignment, &final_size)) {
        PATCH_LOG(err,
                  "GetResourceAllocationInfo: caller=%p final size overflow count=%u",
                  caller,
                  count);
        return out;
    }
    out->size = final_size;
    out->alignment = max_alignment;

    log_dbg("D3D12Device::GetResourceAllocationInfo: caller=%p "
            "count=%u size=0x%llx alignment=0x%llx estimated",
            caller,
            count,
            (unsigned long long)out->size,
            (unsigned long long)out->alignment);

    return out;
}

struct d3d12_resource_allocation_info *PE_MS_ABI
device_get_resource_allocation_info_2(struct d3d12_resource_allocation_info *out,
                                      struct xbox_device *device,
                                      uint32_t visible_mask,
                                      uint32_t count,
                                      const struct d3d12_resource_desc *descs,
                                      struct d3d12_resource_allocation_info1 *details)
{
    if (!out)
        return NULL;

    /*
     * Only the single-resource descriptor layout
     * has been verified so far.
     */
    if (count != 1 || !descs) {
        out->size = UINT64_MAX;
        out->alignment = 0;

        PATCH_LOG(warn,
                  "GetResourceAllocationInfo2: caller=%p unsupported count=%u descs=%p",
                  __builtin_return_address(0),
                  count,
                  (const void *)descs);

        return out;
    }

    device_get_resource_allocation_info(out, device, visible_mask, count, descs);

    if (details && out->size != UINT64_MAX) {
        details[0].offset = 0;
        details[0].alignment = out->alignment;
        details[0].size = out->size;
    }

    log_dbg("D3D12Device::GetResourceAllocationInfo2: "
            "caller=%p count=%u size=0x%llx "
            "alignment=0x%llx estimated",
            __builtin_return_address(0),
            count,
            (unsigned long long)out->size,
            (unsigned long long)out->alignment);

    return out;
}

static void committed_resource_destroy(struct com_object *object)
{
    struct xbox_resource *resource = (struct xbox_resource *)object;
    resource_unregister_vulkan_backing(resource);

    if (resource->release_display_memory != NULL)
        resource->release_display_memory(resource->owned_mapping, DISPLAY_XMEM_ATTRIBUTES);
    else
        owned_host_unmap(resource->owned_mapping, resource->owned_length);
}

static int32_t create_committed_storage(struct xbox_device *device,
                                        const struct d3d12_resource_desc *desc,
                                        uint32_t state,
                                        const uint8_t *iid,
                                        void **out,
                                        bool display)
{
    struct d3d12_resource_allocation_info info;

    device_get_resource_allocation_info(&info, device, 1, 1, desc);
    if (info.size == UINT64_MAX || info.size > SIZE_MAX - info.alignment)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    const struct xmem_allocation_hooks *hooks =
        display ? host_guest_export("__XMemAllocationHooks__", sizeof(*hooks)) : NULL;
    void *mapping;
    uintptr_t address;
    size_t length = 0;

    if (hooks != NULL) {
        if (hooks->allocate == NULL || hooks->release == NULL || info.alignment > 65536)
            PATCH_RETURN_ERROR(E_NOTIMPL);

        mapping = hooks->allocate(info.size, DISPLAY_XMEM_ATTRIBUTES);
        if (mapping == NULL)
            PATCH_RETURN_ERROR(E_OUTOFMEMORY);

        address = (uintptr_t)mapping;
    } else {
        length = info.size + info.alignment - 1;
        mapping = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED)
            PATCH_RETURN_ERROR(E_OUTOFMEMORY);

        address = ((uintptr_t)mapping + info.alignment - 1) & ~(info.alignment - 1);
    }

    int32_t result = (address % info.alignment == 0)
                         ? create_resource(device, address, desc, state, iid, out)
                         : E_OUTOFMEMORY;

    if (result != S_OK) {
        if (hooks != NULL)
            hooks->release(mapping, DISPLAY_XMEM_ATTRIBUTES);
        else
            munmap(mapping, length);

        PATCH_LOG(err,
                  "create_committed_resource: caller=%p HRESULT=%#x",
                  __builtin_return_address(0),
                  (unsigned)result);
        return result;
    }

    struct xbox_resource *resource = *out;

    resource->owned_mapping = mapping;
    resource->owned_length = length;
    resource->owned_size = info.size;
    resource->release_display_memory = hooks != NULL ? hooks->release : NULL;
    resource->base.destroy = committed_resource_destroy;
    if (!hooks)
        owned_host_register(mapping, length);
    log_info("D3D12 committed resource %p, format %u, %llu estimated bytes, backing %p (%s)",
             *out,
             desc->format,
             (unsigned long long)info.size,
             (void *)address,
             hooks != NULL ? "title hook" : "host mapping");
    return S_OK;
}

/* Standard device slot 27 is used for the CPU-readable query result buffer. */
int32_t PE_MS_ABI device_create_committed_resource(struct xbox_device *device,
                                                   const struct d3d12_heap_properties *heap,
                                                   uint32_t flags,
                                                   const struct d3d12_resource_desc *desc,
                                                   uint32_t state,
                                                   const void *clear_value,
                                                   const uint8_t *iid,
                                                   void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (heap == NULL || desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, resource_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if (heap->type != 3 || flags != 0 || desc->dimension != 1 || desc->height != 1 ||
        desc->depth_or_array_size != 1 || desc->mip_levels != 1 || desc->layout != 1 ||
        desc->format != 0 || desc->sample_count != 1 || desc->sample_quality != 0 ||
        desc->flags != 0 || state != 0x400 || clear_value != NULL) {
        log_err("Unsupported committed resource: heap %u flags %#x dimension %u state %#x",
                heap->type,
                flags,
                desc->dimension,
                state);
        return E_NOTIMPL;
    }

    return create_committed_storage(device, desc, state, iid, out, false);
}

/*
 * Slot 127 supplies three extension arguments between the optimized clear
 * value and the IID. Only their zero forms have been observed. The clear
 * value is an optimization hint. Creating a resource does not clear it.
 */
int32_t PE_MS_ABI
device_create_committed_resource_x(struct xbox_device *device,
                                   const struct d3d12_heap_properties *heap,
                                   uint32_t heap_flags,
                                   const struct d3d12_resource_desc *desc,
                                   uint32_t state,
                                   const void *clear_value,
                                   uintptr_t ext1,
                                   uint32_t ext2,
                                   uintptr_t ext3,
                                   const uint8_t *iid,
                                   void **out)
{
    (void)clear_value;
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (heap == NULL || desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, resource_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    /* Existing display path: preserve the title allocation hooks. */
    bool display = heap->type == 1 && heap_flags == 8;
    /* CPU-visible host storage for observed staging buffers and textures.
     * The Xbox state 0xffffffff is preserved, not interpreted as a PC state. */
    bool staging_buffer = desc->dimension == 1 && desc->layout == 1 && desc->format == 0 &&
                          desc->height == 1 && desc->flags == 0;
    bool staging_texture = desc->dimension == 3 && desc->layout == 0x100 && !(desc->flags & 7u);
    bool staging = (heap->type == 2 || heap->type == 3) && heap_flags == 0 &&
                   (staging_buffer || staging_texture) && desc->width != 0 && desc->height != 0 &&
                   desc->depth_or_array_size == 1 && desc->mip_levels == 1 &&
                   desc->sample_count == 1 && desc->sample_quality == 0 && !(desc->flags & 7u) &&
                   clear_value == NULL;

    if ((!display && !staging) || ext1 != 0 || ext2 != 0 || ext3 != 0) {
        PATCH_LOG(err,
                  "Device slot 127: caller=%p heap=%u heap_flags=%#x "
                  "dimension=%u width=%llu height=%u format=%u layout=%#x "
                  "resource_flags=%#x state=%#x clear=%p ext=[%#llx,%#x,%#llx] "
                  "unsupported profile",
                  __builtin_return_address(0),
                  heap->type,
                  heap_flags,
                  desc->dimension,
                  (unsigned long long)desc->width,
                  desc->height,
                  desc->format,
                  desc->layout,
                  desc->flags,
                  state,
                  clear_value,
                  (unsigned long long)ext1,
                  ext2,
                  (unsigned long long)ext3);
        return E_NOTIMPL;
    }

    if (staging)
        log_info("D3D12 slot 127: CPU-visible %s %s format=%u width=%llu "
                 "height=%u state=%#x (software backing only)",
                 heap->type == 2 ? "UPLOAD" : "READBACK",
                 staging_buffer ? "buffer" : "texture",
                 desc->format,
                 (unsigned long long)desc->width,
                 desc->height,
                 state);

    return create_committed_storage(device, desc, state, iid, out, display);
}

int32_t PE_MS_ABI device_create_placed_resource_pc(struct xbox_device *d,
                                                   void *heap,
                                                   uint64_t offset,
                                                   const struct d3d12_resource_desc *desc,
                                                   uint32_t state,
                                                   const void *clear,
                                                   const uint8_t *iid,
                                                   void **out)
{
    (void)d;
    (void)desc;
    (void)state;
    (void)clear;
    (void)iid;
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    log_err("CreatePlacedResource: heap=%p offset=%#llx (heap backing not implemented)",
            heap,
            (unsigned long long)offset);
    return E_NOTIMPL;
}

int32_t PE_MS_ABI
device_create_committed_resource_76(struct xbox_device *d,
                                    const struct d3d12_heap_properties *heap,
                                    uint32_t flags,
                                    const struct d3d12_resource_desc *desc,
                                    uint32_t state,
                                    const void *clear,
                                    const uint8_t *iid,
                                    void **out)
{
    (void)clear;
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!heap || !desc || !iid)
        PATCH_RETURN_ERROR(E_POINTER);
    if (!iid_equal(iid, resource_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);
    if (heap->type < 1 || heap->type > 3)
        PATCH_RETURN_ERROR(E_NOTIMPL);
    log_dbg("CreateCommittedResourceX #76: heap=%u flags=%#x (CPU storage)", heap->type, flags);
    return create_committed_storage(d, desc, state, iid, out, false);
}

void PE_MS_ABI device_get_copyable_footprints(struct xbox_device *d,
                                              const struct d3d12_resource_desc *desc,
                                              uint32_t first,
                                              uint32_t num,
                                              uint64_t base,
                                              struct software_footprint *layouts,
                                              uint32_t *rows,
                                              uint64_t *row_sizes,
                                              uint64_t *total)
{
    (void)d;
    if (total)
        *total = UINT64_MAX;
    if (!desc || !desc->width || desc->sample_count != 1)
        return;
    if (!num) {
        if (total)
            *total = 0;
        return;
    }
    struct d3d12_format_block block = {1, 1, 1};
    if (desc->dimension != 1) {
        if (desc->dimension < 2 || desc->dimension > 4 || !desc->height ||
            !desc->depth_or_array_size || !desc->mip_levels ||
            !format_block_info(desc->format, &block))
            return;
        /* Do not guess multi-plane/packed/depth format layouts. */
        if ((desc->format >= 19 && desc->format <= 22) ||
            (desc->format >= 39 && desc->format <= 47) || desc->format == 55 ||
            desc->format == 66 || desc->format == 68 || desc->format == 69 || desc->format >= 100)
            return;
    }
    uint32_t mips = desc->dimension == 1 ? 1 : desc->mip_levels;
    uint32_t arrays = desc->dimension == 1 || desc->dimension == 4 ? 1 : desc->depth_or_array_size;
    if ((uint64_t)first + num > (uint64_t)mips * arrays)
        return;
    uint64_t cursor = base, initial = 0;
    for (uint32_t i = 0; i < num; ++i) {
        uint32_t mip = (first + i) % mips;
        uint64_t w = desc->width, h = desc->dimension <= 2 ? 1 : desc->height;
        uint64_t z = desc->dimension == 4 ? desc->depth_or_array_size : 1;
        for (uint32_t j = 0; j < mip; ++j) {
            if (w > 1)
                w >>= 1;
            if (h > 1)
                h >>= 1;
            if (z > 1)
                z >>= 1;
        }
        if (w > UINT32_MAX || h > UINT32_MAX || z > UINT32_MAX)
            return;
        uint64_t row = 1 + (w - 1) / block.width, nrows = 1 + (h - 1) / block.height;
        uint64_t pitch, offset, bytes, slice;
        if (!multiply_u64(&row, block.bytes) || !align_up_u64(row, 256, &pitch) ||
            pitch > UINT32_MAX || !align_up_u64(cursor, 512, &offset))
            return;
        if (!i)
            initial = offset;
        slice = pitch;
        if (!multiply_u64(&slice, nrows))
            return;
        bytes = slice;
        if (!multiply_u64(&bytes, z))
            return;
        bytes -= pitch - row;
        cursor = offset;
        if (!add_u64(&cursor, bytes))
            return;
        if (layouts)
            layouts[i] = (struct software_footprint){
                offset, desc->format, (uint32_t)w, (uint32_t)h, (uint32_t)z, (uint32_t)pitch};
        if (rows)
            rows[i] = (uint32_t)nrows;
        if (row_sizes)
            row_sizes[i] = row;
    }
    if (total)
        *total = cursor - initial;
}

/* Translate guest descriptors and known Xbox shader bindings to Vulkan. */
static void resource_register_vulkan_backing(struct xbox_resource *resource)
{
    struct xbox_device *device = (struct xbox_device *)resource->base.parent;

    pthread_mutex_lock(&device->resource_lock);
    resource->resource_next = device->resources;
    device->resources = resource;
    pthread_mutex_unlock(&device->resource_lock);
}

static void resource_unregister_vulkan_backing(struct xbox_resource *resource)
{
    struct xbox_device *device = (struct xbox_device *)resource->base.parent;

    pthread_mutex_lock(&device->resource_lock);
    struct xbox_resource **entry = &device->resources;
    while (*entry && *entry != resource)
        entry = &(*entry)->resource_next;
    if (*entry)
        *entry = resource->resource_next;

    struct vulkan_image_backing *image = resource->vulkan_image;
    resource->vulkan_image = NULL;
    pthread_mutex_unlock(&device->resource_lock);

    image_backing_release(image);
}

/* resource_lock protects publication and lookup of persistent native images.
 * Do not create a blank VkImage merely because a CPU texture is sampled. */
static struct vulkan_image_backing *resource_image_locked(struct xbox_resource *resource,
                                                          bool create)
{
    const struct d3d12_resource_desc *description = &resource->desc;
    if (description->dimension != 3 || description->depth_or_array_size != 1 ||
        !description->width || description->width > 16384 || !description->height)
        return NULL;
    if (!resource->vulkan_image && create) {
        struct vulkan_image_desc image_description = {
            .address = resource->gpu_address,
            .width = (uint32_t)description->width,
            .height = description->height,
            .format = description->format,
            .flags = description->flags & 7u,
            .levels = description->mip_levels ? description->mip_levels : 1,
            .layers = 1,
            .samples = description->sample_count,
            .mutable_views = true,
        };
        if (image_description.flags & 2u) {
            if (description->format == 39)
                image_description.format = 40;
            if (description->format == 44)
                image_description.format = 45;
            if (description->format == 53)
                image_description.format = 55;
        } else {
            switch (description->format) {
            case 1:
                image_description.format = 2;
                break;
            case 9:
                image_description.format = 10;
                break;
            case 15:
                image_description.format = 16;
                break;
            case 23:
                image_description.format = 24;
                break;
            case 27:
                image_description.format = 28;
                break;
            case 33:
                image_description.format = 35;
                break;
            case 39:
                image_description.format = 41;
                break;
            case 48:
                image_description.format = 49;
                break;
            case 53:
                image_description.format = 56;
                break;
            case 60:
                image_description.format = 61;
                break;
            case 70:
                image_description.format = 71;
                break;
            case 73:
                image_description.format = 74;
                break;
            case 76:
                image_description.format = 77;
                break;
            case 79:
                image_description.format = 80;
                break;
            case 82:
                image_description.format = 83;
                break;
            case 90:
                image_description.format = 87;
                break;
            case 94:
                image_description.format = 95;
                break;
            case 97:
                image_description.format = 98;
                break;
            }
        }
        resource->vulkan_image = image_backing_create(&image_description);
    }
    image_backing_retain(resource->vulkan_image);
    return resource->vulkan_image;
}

struct vulkan_image_backing *resource_get_vulkan_image(struct xbox_resource *resource,
                                                       bool create)
{
    if (!resource)
        return NULL;
    struct xbox_device *device = (void *)resource->base.parent;
    pthread_mutex_lock(&device->resource_lock);
    struct vulkan_image_backing *image = resource_image_locked(resource, create);
    pthread_mutex_unlock(&device->resource_lock);
    return image;
}

struct vulkan_image_backing *device_get_vulkan_image(struct xbox_device *device,
                                                     uint64_t address)
{
    if (!address)
        return NULL;
    struct vulkan_image_backing *image = NULL;
    pthread_mutex_lock(&device->resource_lock);
    for (struct xbox_resource *resource = device->resources; resource;
         resource = resource->resource_next) {
        if (resource->gpu_address != address || resource->desc.dimension != 3 ||
            !(resource->desc.flags & 3u))
            continue;
        image = resource_image_locked(resource, true);
        if (image)
            break;
    }
    pthread_mutex_unlock(&device->resource_lock);
    return image;
}

/* Select by address, extent and format family to avoid resolving unrelated
 * aliased resources. Copy only the metadata needed to reconstruct a CPU view. */
bool find_texture_resource(struct xbox_device *device, uint64_t address,
                           unsigned width, unsigned height, unsigned format,
                           struct xbox_resource *snapshot,
                           struct vulkan_image_backing **image)
{
    bool found = false;
    pthread_mutex_lock(&device->resource_lock);
    struct xbox_resource *selected = NULL;
    for (struct xbox_resource *resource = device->resources; resource;
         resource = resource->resource_next) {
        if (resource->gpu_address != address || resource->desc.dimension != 3 ||
            resource->desc.depth_or_array_size != 1 || resource->desc.width != width ||
            resource->desc.height != height ||
            !dxgi_views_compatible(resource->desc.format, format))
            continue;
        if (!selected || (resource->desc.format == format && selected->desc.format != format))
            selected = resource;
        if (resource->desc.format == format && resource->vulkan_image) {
            selected = resource;
            break;
        }
    }
    if (selected) {
        snapshot->gpu_address = selected->gpu_address;
        snapshot->owned_size = selected->owned_size;
        snapshot->desc = selected->desc;
        /* RTs/depth had persistent native backing before this change. A plain
         * opaque texture needs an actual translated producer or upload. */
        *image = resource_image_locked(selected, (selected->desc.flags & 1u) != 0 &&
                                                     selected->desc.layout == 0);
        if (*image && !(selected->desc.flags & 1u) &&
            !atomic_load_explicit(&(*image)->copy_recorded, memory_order_acquire)) {
            image_backing_release(*image);
            *image = NULL;
        }
        found = true;
    }
    pthread_mutex_unlock(&device->resource_lock);
    return found;
}

struct vulkan_image_backing *resource_get_copy_source(struct xbox_resource *resource)
{
    struct vulkan_image_backing *image = resource_get_vulkan_image(resource, false);
    if (image && !(resource->desc.flags & 1u) &&
        !atomic_load_explicit(&image->copy_recorded, memory_order_acquire)) {
        image_backing_release(image);
        image = NULL;
    }
    return image;
}

struct xbox_resource *device_acquire_copy_resource(struct xbox_device *device,
                                                   struct xbox_resource *pointer)
{
    struct xbox_resource *result = NULL;
    pthread_mutex_lock(&device->resource_lock);
    for (struct xbox_resource *resource = device->resources; resource;
         resource = resource->resource_next) {
        if (resource != pointer)
            continue;
        unsigned refs = atomic_load_explicit(&resource->base.refs, memory_order_relaxed);
        while (refs && refs != UINT_MAX) {
            if (atomic_compare_exchange_weak_explicit(&resource->base.refs, &refs, refs + 1,
                                                      memory_order_acquire, memory_order_relaxed)) {
                result = resource;
                break;
            }
        }
        break;
    }
    pthread_mutex_unlock(&device->resource_lock);
    return result;
}
