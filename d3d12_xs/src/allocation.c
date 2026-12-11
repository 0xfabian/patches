#include <stdint.h>

#include <log.h>

#include "resource.h"

#define VKXS_RENDER_TARGET_TILE_SIZE UINT64_C(65536)
#define VKXS_RGBA8_TILE_WIDTH UINT64_C(128)
#define VKXS_RGBA8_TILE_HEIGHT UINT64_C(128)

static int vkxs_resource_get_render_target_size(const struct d3d12_resource_desc *desc, UINT64 *size)
{
    const unsigned int supported_flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                                         D3D12_RESOURCE_FLAG_X_UNKNOWN_300000;

    if (desc->dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc->format != DXGI_FORMAT_R8G8B8A8_UNORM || desc->layout != D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        desc->width == 0 || desc->width > UINT32_MAX || desc->height == 0 ||
        desc->depth_or_array_size != 1 || desc->mip_levels != 1 ||
        desc->sample_count != 1 || desc->sample_quality != 0 ||
        (desc->alignment != 0 && desc->alignment != VKXS_RENDER_TARGET_TILE_SIZE) ||
        !(desc->flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
        ((unsigned int)desc->flags & ~supported_flags) != 0) {
        log_err("Unsupported guest render target allocation layout");
        return -1;
    }

    /*
     * Xbox RGBA8 scanout surfaces use 128x128 texel, 64 KiB tiles, as
     * documented by Leonida's console allocation/scanout investigation.
     * Pad the two axes independently, rather than rounding linear bytes.
     * This model does not include auxiliary compression metadata planes;
     * the exact console requirements for the observed Xbox flags still
     * need verification. Native VkImage requirements are a separate query.
     */
    UINT64 tiles_x = (desc->width + VKXS_RGBA8_TILE_WIDTH - 1) / VKXS_RGBA8_TILE_WIDTH;
    UINT64 tiles_y = ((UINT64)desc->height + VKXS_RGBA8_TILE_HEIGHT - 1) / VKXS_RGBA8_TILE_HEIGHT;

    if (tiles_x > UINT64_MAX / VKXS_RENDER_TARGET_TILE_SIZE / tiles_y) {
        log_err("Guest render target allocation size overflow");
        return -1;
    }

    *size = tiles_x * tiles_y * VKXS_RENDER_TARGET_TILE_SIZE;
    return 0;
}

int vkxs_resource_get_allocation_info(UINT visible_mask, UINT count, const struct d3d12_resource_desc *descs,
                                      struct d3d12_resource_allocation_info *out)
{
    if (visible_mask > 1 || count == 0 || descs == NULL || out == NULL) {
        log_err("Invalid guest resource allocation query");
        return -1;
    }

    UINT64 total = 0;

    for (UINT i = 0; i < count; ++i) {
        const struct d3d12_resource_desc *desc = &descs[i];
        UINT64 size;

        log_dbg("Resource allocation description: dimension=%u alignment=%#llx width=%llu height=%u array=%u mips=%u format=%u samples=%u quality=%u layout=%#x flags=%#x",
                (unsigned int)desc->dimension, (unsigned long long)desc->alignment,
                (unsigned long long)desc->width, desc->height, (unsigned int)desc->depth_or_array_size,
                (unsigned int)desc->mip_levels, (unsigned int)desc->format, desc->sample_count,
                desc->sample_quality, (unsigned int)desc->layout, (unsigned int)desc->flags);

        if (vkxs_resource_get_render_target_size(desc, &size) != 0)
            return -1;

        /* All currently supported resources have the same tile alignment. */
        if (total > UINT64_MAX - size) {
            log_err("Combined guest allocation size overflow");
            return -1;
        }

        total += size;
    }

    out->size_in_bytes = total;
    out->alignment = VKXS_RENDER_TARGET_TILE_SIZE;

    log_dbg("Guest resource allocation info: size=%#llx alignment=%#llx",
            (unsigned long long)out->size_in_bytes, (unsigned long long)out->alignment);

    return 0;
}
