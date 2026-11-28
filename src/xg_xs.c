#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

#include <iat_patch.h>
#include <log.h>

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
        return E_POINTER;

    if (!desc->width || !desc->height)
        return E_INVALIDARG;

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

    return E_NOTIMPL;
}

static const uintptr_t texture_computer_vtable[32] = {
    [1] = (uintptr_t)texture_computer_release,
    [8] = (uintptr_t)texture_computer_copy_into,
};

static int32_t PE_MS_ABI XGCreateTextureComputer(
    const struct xg_resource_desc *desc,
    void **out)
{
    if (!out)
        return E_POINTER;

    *out = NULL;

    if (!desc)
        return E_POINTER;

    struct xg_texture_computer *computer =
        calloc(1, sizeof(*computer));

    if (!computer)
        return E_OUTOFMEMORY;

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
