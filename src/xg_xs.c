#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"

#define S_OK          ((int32_t)0x00000000u)
#define E_POINTER     ((int32_t)0x80004003u)
#define E_INVALIDARG  ((int32_t)0x80070057u)

struct xg_resource_desc {
    uint32_t dimension;
    uint32_t padding;
    uint64_t alignment;
    uint64_t width;
    uint32_t height;
    uint16_t depth_or_array_size;
    uint16_t mip_levels;
    uint32_t format;
    uint32_t sample_count;
    uint32_t sample_quality;
    uint32_t layout;
    uint32_t flags;
    uint32_t reserved;
};

_Static_assert(sizeof(struct xg_resource_desc) == 56,
               "Invalid XG resource descriptor layout");

_Static_assert(offsetof(struct xg_resource_desc, layout) == 0x2c,
               "Invalid XG layout offset");

static int32_t PE_MS_ABI XGSuggestSwizzleMode(
    const struct xg_resource_desc *desc,
    uint32_t flags,
    uint32_t *layout)
{
    if (desc == NULL || layout == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!desc->width || !desc->height)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    /*
     * Provisional layout selection for discovery.
     * Actual Scarlett texture addressing is not implemented.
     */
    uint32_t mode = 0x105;

    log_info(
        "XGSuggestSwizzleMode: caller=%p "
        "dimension=%u width=%llu height=%u "
        "depth=%u mips=%u format=%u "
        "resource_flags=0x%x flags=0x%x layout=0x%x",
        __builtin_return_address(0),
        desc->dimension,
        (unsigned long long)desc->width,
        desc->height,
        (unsigned)desc->depth_or_array_size,
        (unsigned)desc->mip_levels,
        desc->format,
        desc->flags,
        flags,
        mode
    );

    *layout = mode;

    return S_OK;
}

#define E_OUTOFMEMORY ((int32_t)0x8007000eu)
#define E_NOTIMPL     ((int32_t)0x80004001u)

struct xg_texture_computer {
    const uintptr_t *vtable;
    struct xg_resource_desc desc;
};

static uint32_t PE_MS_ABI texture_computer_release(
    struct xg_texture_computer *self)
{
    log_info("XGTextureComputer::Release: object=%p",
             (void *)self);

    free(self);
    return 0;
}

static int32_t PE_MS_ABI texture_computer_copy_into(
    struct xg_texture_computer *self,
    void *destination,
    uint32_t plane,
    uint32_t subresource,
    const void *source,
    uint32_t row_pitch,
    uint32_t slice_pitch)
{
    log_info(
        "XGTextureComputer::CopyIntoSubresource: "
        "caller=%p object=%p dst=%p src=%p "
        "plane=%u subresource=%u "
        "row_pitch=%u slice_pitch=%u (discovery only)",
        __builtin_return_address(0),
        (void *)self,
        destination,
        source,
        plane,
        subresource,
        row_pitch,
        slice_pitch
    );

    PATCH_RETURN_ERROR(E_NOTIMPL);
}

static void xg_write_u32(void *out, size_t offset, uint32_t value)
{
    memcpy((uint8_t *)out + offset, &value, sizeof(value));
}

static void xg_write_u64(void *out, size_t offset, uint64_t value)
{
    memcpy((uint8_t *)out + offset, &value, sizeof(value));
}

static int32_t PE_MS_ABI texture_computer_get_resource_layout(
    struct xg_texture_computer *computer,
    void *out)
{
    if (!out)
        PATCH_RETURN_ERROR((int32_t)0x80004003u);

    const struct xg_resource_desc *desc = &computer->desc;

    log_info(
        "XGTextureComputer::GetResourceLayout: "
        "caller=%p object=%p width=%llu height=%u "
        "format=%u mips=%u layout=0x%x",
        __builtin_return_address(0),
        (void *)computer,
        (unsigned long long)desc->width,
        desc->height,
        desc->format,
        (unsigned int)desc->mip_levels,
        desc->layout
    );

    /* Currently supports single-plane, single-mip A8 textures. */
    if (desc->dimension != 3 ||
        desc->format != 65 ||
        desc->mip_levels != 1 ||
        desc->depth_or_array_size != 1 ||
        desc->sample_count != 1 ||
        (desc->flags & 3) ||
        (desc->layout != 0x100 && desc->layout != 1) ||
        !desc->width || desc->width > 16384 ||
        !desc->height || desc->height > 16384) {
        log_err("XG GetResourceLayout: unsupported texture: caller=%p "
                "dimension=%u width=%llu height=%u format=%u mips=%u "
                "array=%u samples=%u layout=%#x flags=%#x",
                __builtin_return_address(0), desc->dimension,
                (unsigned long long)desc->width, desc->height, desc->format,
                (unsigned)desc->mip_levels, (unsigned)desc->depth_or_array_size,
                desc->sample_count, desc->layout, desc->flags);
        abort();
    }

    uint32_t width = (uint32_t)desc->width;
    uint32_t height = desc->height;

    uint32_t pitch = (width + 255u) & ~255u;
    uint64_t size = (uint64_t)pitch * height;

    memset(out, 0, 0x1b40);

    /* Resource header. */
    xg_write_u64(out, 0x00, size);
    xg_write_u64(out, 0x08, 256);
    xg_write_u32(out, 0x10, 1);
    xg_write_u32(out, 0x14, 1);
    xg_write_u32(out, 0x1b38, desc->dimension);

    /* Plane 0. */
    uint8_t *plane = (uint8_t *)out + 0x18;

    xg_write_u32(plane, 0x00, 1);
    xg_write_u64(plane, 0x08, size);
    xg_write_u64(plane, 0x10, size);
    xg_write_u64(plane, 0x18, 0);
    xg_write_u64(plane, 0x20, 256);
    xg_write_u32(plane, 0x28, 1);
    xg_write_u32(plane, 0x2c, 1);
    xg_write_u32(plane, 0x30, 0);

    /* Mip 0. */
    uint8_t *mip = plane + 0x38;

    xg_write_u64(mip, 0x00, size);
    xg_write_u64(mip, 0x08, 0);
    xg_write_u64(mip, 0x10, size);
    xg_write_u32(mip, 0x18, pitch);
    xg_write_u32(mip, 0x1c, pitch);
    xg_write_u32(mip, 0x20, 256);
    xg_write_u32(mip, 0x24, pitch);
    xg_write_u32(mip, 0x28, height);
    xg_write_u32(mip, 0x2c, 1);
    xg_write_u32(mip, 0x30, width);
    xg_write_u32(mip, 0x34, height);
    xg_write_u32(mip, 0x38, width);
    xg_write_u32(mip, 0x3c, height);
    xg_write_u32(mip, 0x40, 1);
    xg_write_u32(mip, 0x44, 1);
    xg_write_u32(mip, 0x48, 0);
    xg_write_u32(mip, 0x60, 1);

    log_info(
        "XG GetResourceLayout: size=0x%llx pitch=%u "
        "alignment=256 planes=1 mips=1",
        (unsigned long long)size,
        pitch
    );

    return 0;
}

struct xg_packed_mip_info {
    uint8_t num_standard_mips;
    uint8_t num_packed_mips;
    uint16_t padding;
    uint32_t num_tiles_for_packed_mips;
    uint32_t start_tile_index;
};

struct xg_tile_shape {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
};

struct xg_subresource_tiling {
    uint32_t width_in_tiles;
    uint16_t height_in_tiles;
    uint16_t depth_in_tiles;
    uint32_t start_tile_index;
};

_Static_assert(sizeof(struct xg_packed_mip_info) == 12,
               "Invalid packed mip info layout");

_Static_assert(sizeof(struct xg_tile_shape) == 12,
               "Invalid tile shape layout");

_Static_assert(sizeof(struct xg_subresource_tiling) == 12,
               "Invalid subresource tiling layout");

static int32_t PE_MS_ABI texture_computer_get_resource_tiling(
    struct xg_texture_computer *self,
    uint32_t *num_tiles,
    struct xg_packed_mip_info *packed_mips,
    struct xg_tile_shape *tile_shape,
    uint32_t *num_subresource_tilings,
    uint32_t first_subresource,
    struct xg_subresource_tiling *tilings)
{
    if (!self)
        PATCH_RETURN_ERROR(E_POINTER);

    const struct xg_resource_desc *desc = &self->desc;

    uint32_t capacity = num_subresource_tilings
        ? *num_subresource_tilings : 0;

    log_info(
        "XGTextureComputer::GetResourceTiling: "
        "caller=%p object=%p width=%llu height=%u "
        "format=%u mips=%u array=%u layout=%#x "
        "flags=%#x first=%u capacity=%u",
        __builtin_return_address(0),
        (void *)self,
        (unsigned long long)desc->width,
        desc->height,
        desc->format,
        (unsigned)desc->mip_levels,
        (unsigned)desc->depth_or_array_size,
        desc->layout,
        desc->flags,
        first_subresource,
        capacity
    );

    /*
     * Initially support standard, single-mip BC1 textures
     * with the observed 64KB_D swizzle mode.
     *
     * Packed mip tails require a complete GFX10 layout model.
     */
    if (desc->dimension != 3 ||
        desc->sample_count != 1 ||
        desc->mip_levels != 1 ||
        desc->depth_or_array_size != 1 ||
        desc->layout != 0x10a ||
        desc->format != 71 ||
        !desc->width ||
        !desc->height ||
        desc->width > 16384 ||
        desc->height > 16384 ||
        desc->width % 512 != 0 ||
        desc->height % 256 != 0) {
        log_err(
            "XG GetResourceTiling: unsupported texture profile: "
            "caller=%p dimension=%u width=%llu height=%u format=%u "
            "mips=%u array=%u samples=%u layout=%#x flags=%#x",
            __builtin_return_address(0), desc->dimension,
            (unsigned long long)desc->width, desc->height, desc->format,
            (unsigned)desc->mip_levels, (unsigned)desc->depth_or_array_size,
            desc->sample_count, desc->layout, desc->flags
        );
        abort();
    }

    if (tilings && !num_subresource_tilings)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    const uint32_t tile_width = 512;
    const uint32_t tile_height = 256;

    uint32_t tiles_x =
        (uint32_t)desc->width / tile_width;

    uint32_t tiles_y =
        desc->height / tile_height;

    uint32_t total_tiles = tiles_x * tiles_y;
    uint32_t written = 0;

    if (num_tiles)
        *num_tiles = total_tiles;

    if (packed_mips) {
        *packed_mips = (struct xg_packed_mip_info) {
            .num_standard_mips = 1,
            .num_packed_mips = 0,
            .num_tiles_for_packed_mips = 0,
            .start_tile_index = 0,
        };
    }

    if (tile_shape) {
        *tile_shape = (struct xg_tile_shape) {
            .width = tile_width,
            .height = tile_height,
            .depth = 1,
        };
    }

    if (tilings && capacity && first_subresource == 0) {
        tilings[0] = (struct xg_subresource_tiling) {
            .width_in_tiles = tiles_x,
            .height_in_tiles = (uint16_t)tiles_y,
            .depth_in_tiles = 1,
            .start_tile_index = 0,
        };

        written = 1;
    }

    if (num_subresource_tilings)
        *num_subresource_tilings = written;

    log_info(
        "XG GetResourceTiling: tiles=%u "
        "shape=%ux%ux1 grid=%ux%ux1 "
        "standard_mips=1 packed_mips=0 written=%u",
        total_tiles,
        tile_width,
        tile_height,
        tiles_x,
        tiles_y,
        written
    );

    return S_OK;
}

static const uintptr_t texture_computer_vtable[32] = {
    [1] = (uintptr_t)texture_computer_release,
    [2] = (uintptr_t)texture_computer_get_resource_layout,
    [8] = (uintptr_t)texture_computer_copy_into,
    [10] = (uintptr_t)texture_computer_get_resource_tiling,
};

static int32_t PE_MS_ABI XGCreateTextureComputer(
    const struct xg_resource_desc *desc,
    void **out)
{
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (!desc)
        PATCH_RETURN_ERROR(E_POINTER);

    struct xg_texture_computer *computer =
        calloc(1, sizeof(*computer));

    if (!computer)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    computer->vtable = texture_computer_vtable;
    computer->desc = *desc;

    *out = computer;

    log_info(
        "XGCreateTextureComputer: caller=%p "
        "object=%p width=%llu height=%u "
        "format=%u mips=%u layout=0x%x",
        __builtin_return_address(0),
        (void *)computer,
        (unsigned long long)desc->width,
        desc->height,
        desc->format,
        (unsigned)desc->mip_levels,
        desc->layout
    );

    return S_OK;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("xg_xs.dll", "XGSuggestSwizzleMode", XGSuggestSwizzleMode, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xg_xs.dll", "XGCreateTextureComputer", XGCreateTextureComputer, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
