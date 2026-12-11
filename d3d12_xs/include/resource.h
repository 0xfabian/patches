#ifndef __VKXS_RESOURCE_H__
#define __VKXS_RESOURCE_H__

#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#include <dxgi_format.h>
#include <win_types.h>
#include <hresult.h>
#include <guid.h>

enum d3d12_resource_dimension {
    D3D12_RESOURCE_DIMENSION_UNKNOWN = 0,
    D3D12_RESOURCE_DIMENSION_BUFFER = 1,
    D3D12_RESOURCE_DIMENSION_TEXTURE1D = 2,
    D3D12_RESOURCE_DIMENSION_TEXTURE2D = 3,
    D3D12_RESOURCE_DIMENSION_TEXTURE3D = 4,
};

enum d3d12_texture_layout {
    D3D12_TEXTURE_LAYOUT_UNKNOWN = 0,
    D3D12_TEXTURE_LAYOUT_ROW_MAJOR = 1,
};

enum d3d12_resource_flags {
    D3D12_RESOURCE_FLAG_NONE = 0,
    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET = 1,
    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS = 4,
    /* Observed on Xbox buffers; exact meaning not yet established. */
    D3D12_RESOURCE_FLAG_X_UNKNOWN_20000 = 0x20000,
    /* Observed together on single-sampled Xbox RGBA8 output targets. */
    D3D12_RESOURCE_FLAG_X_UNKNOWN_300000 = 0x300000,
};

enum d3d12_barrier_layout {
    D3D12_BARRIER_LAYOUT_UNDEFINED = -1,
    D3D12_BARRIER_LAYOUT_COMMON = 0,
    D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS = 3,
};

/* The console descriptor shares the desktop layout; padding is not a field. */
struct d3d12_resource_desc {
    enum d3d12_resource_dimension dimension;
    UINT64 alignment;
    UINT64 width;
    UINT height;
    WORD depth_or_array_size;
    WORD mip_levels;
    enum dxgi_format format;
    UINT sample_count;
    UINT sample_quality;
    enum d3d12_texture_layout layout;
    enum d3d12_resource_flags flags;
};

/* DESC1 reuses DESC's tail padding for the sampler feedback region. */
struct d3d12_resource_desc1 {
    enum d3d12_resource_dimension dimension;
    UINT64 alignment;
    UINT64 width;
    UINT height;
    WORD depth_or_array_size;
    WORD mip_levels;
    enum dxgi_format format;
    UINT sample_count;
    UINT sample_quality;
    enum d3d12_texture_layout layout;
    enum d3d12_resource_flags flags;
    UINT sampler_feedback_width;
    UINT sampler_feedback_height;
    UINT sampler_feedback_depth;
};

struct d3d12_clear_value {
    enum dxgi_format format;
    union {
        float color[4];
        struct {
            float depth;
            uint8_t stencil;
        } depth_stencil;
    };
};

_Static_assert(sizeof(struct d3d12_resource_desc1) == 64, "Invalid resource descriptor 1 ABI");
_Static_assert(offsetof(struct d3d12_resource_desc1, flags) == 0x30, "Invalid DESC1 flags offset");
_Static_assert(offsetof(struct d3d12_resource_desc1, sampler_feedback_width) == 0x34, "Invalid sampler feedback offset");
_Static_assert(sizeof(struct d3d12_clear_value) == 20, "Invalid clear value ABI");
_Static_assert(offsetof(struct d3d12_clear_value, color) == 4, "Invalid clear color offset");

struct d3d12_resource_allocation_info {
    UINT64 size_in_bytes;
    UINT64 alignment;
};

_Static_assert(sizeof(struct d3d12_resource_allocation_info) == 16, "Invalid allocation info ABI");
_Static_assert(offsetof(struct d3d12_resource_allocation_info, alignment) == 8, "Invalid allocation alignment offset");

_Static_assert(sizeof(enum d3d12_resource_dimension) == 4, "Invalid resource dimension ABI");
_Static_assert(sizeof(enum d3d12_texture_layout) == 4, "Invalid texture layout ABI");
_Static_assert(sizeof(enum d3d12_resource_flags) == 4, "Invalid resource flags ABI");
_Static_assert(sizeof(enum d3d12_barrier_layout) == 4, "Invalid barrier layout ABI");
_Static_assert(sizeof(struct d3d12_resource_desc) == 56, "Invalid resource descriptor ABI");
_Static_assert(offsetof(struct d3d12_resource_desc, width) == 0x10, "Invalid resource width offset");
_Static_assert(offsetof(struct d3d12_resource_desc, format) == 0x20, "Invalid resource format offset");
_Static_assert(offsetof(struct d3d12_resource_desc, flags) == 0x30, "Invalid resource flags offset");

struct vkxs_resource;
struct vkxs_device;
struct vkxs_memory_pool;

/* Cache a native sampled image view and return its non-owning descriptor ID.
 * Caller must hold a live resource reference for the duration of the call. */
int vkxs_resource_get_sampled_view(struct vkxs_resource *resource, enum dxgi_format format,
                                    VkImageViewType type, uint32_t first_mip, uint32_t mip_count,
                                    uint32_t first_layer, uint32_t layer_count, uint32_t plane,
                                    VkComponentMapping components, uint64_t *id);

/* Create an attachment-compatible view for one mip. For 3D images, layer
 * indices describe depth slices and require 2D-array-compatible backing. */
int vkxs_resource_get_render_target_view(struct vkxs_resource *resource, enum dxgi_format format,
                                         VkImageViewType type, uint32_t mip, uint32_t first_layer,
                                         uint32_t layer_count, uint32_t plane, uint64_t *id);

/* Create a storage-compatible image view for a single mip. */
int vkxs_resource_get_storage_view(struct vkxs_resource *resource, enum dxgi_format format,
                                    VkImageViewType type, uint32_t mip, uint32_t first_layer,
                                    uint32_t layer_count, uint32_t plane, uint64_t *id);

/* Resolve an ID to a view and a retained resource. Release the reference
 * with vkxs_resource_unref after all recorded/submitted work is complete. */
int vkxs_resource_resolve_image_view(struct vkxs_device *device, uint64_t id,
                                      struct vkxs_resource **resource, VkImageView *view);
unsigned int vkxs_resource_unref(struct vkxs_resource *resource);
struct d3d12_heap_properties;

/**
 * @brief Calculate guest placement requirements for supported resources.
 *
 * This is independent of native Vulkan allocation requirements.
 *
 * @param visible_mask Guest node visibility mask.
 * @param count Number of guest resource descriptions.
 * @param descs Array of resource descriptions.
 * @param out Receives the combined guest size and alignment on success.
 *
 * @return Zero on success, nonzero for invalid or unsupported layouts.
 *
 * @note Currently models only single-mip, single-slice, single-sample
 *       RGBA8 render targets using the console 64 KiB tile layout.
 */
int vkxs_resource_get_allocation_info(UINT visible_mask, UINT count, const struct d3d12_resource_desc *descs,
                                      struct d3d12_resource_allocation_info *out);

/**
 * @brief Get the immutable guest resource description.
 *
 * @param resource Live resource object.
 *
 * @return Borrowed description, valid for the lifetime of the resource.
 */
const struct d3d12_resource_desc *vkxs_resource_get_desc(const struct vkxs_resource *resource);

/**
 * @brief Get the original guest GPU virtual address.
 *
 * @param resource Live resource object.
 *
 * @return Guest address, not the native Vulkan buffer device address.
 */
uint64_t vkxs_resource_get_guest_address(const struct vkxs_resource *resource);

/**
 * @brief Create a placed guest buffer over imported host memory.
 *
 * @param device Parent device retained by the resource.
 * @param pool Device's memory backing registry.
 * @param address Original guest GPU/CPU address.
 * @param desc Guest resource descriptor.
 * @param initial_layout Initial guest barrier layout.
 * @param clear_value Optional optimized clear value (unsupported for buffers).
 * @param iid Requested interface identifier.
 * @param out Receives the owned resource interface.
 *
 * @return HRESULT indicating success or failure.
 *
 * @note Only row-major buffers are supported. The guest mapping must remain
 *       valid until resource destruction; submission is not implemented yet.
 */
HRESULT vkxs_resource_create_placed_x(struct vkxs_device *device, struct vkxs_memory_pool *pool,
                                     UINT64 address, const struct d3d12_resource_desc *desc,
                                     enum d3d12_barrier_layout initial_layout,
                                     const struct d3d12_clear_value *clear_value, const IID *iid, void **out);

/**
 * @brief Create a committed image with resource-owned native memory.
 *
 * Supports the observed default-heap RGBA8 output textures. Guest layout
 * and optimized clear metadata are retained independently of native layout.
 * No guest CPU allocation is manufactured for these images.
 * Unsupported configurations fail explicitly.
 */
HRESULT vkxs_resource_create_committed3(struct vkxs_device *device, const struct d3d12_heap_properties *heap,
                                        UINT heap_flags, const struct d3d12_resource_desc1 *desc,
                                        enum d3d12_barrier_layout initial_layout,
                                        const struct d3d12_clear_value *clear_value, void *protected_session,
                                        UINT castable_format_count, const enum dxgi_format *castable_formats,
                                        const IID *iid, void **out);

#endif /* __VKXS_RESOURCE_H__ */
