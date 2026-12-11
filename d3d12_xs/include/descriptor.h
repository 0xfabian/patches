#ifndef __VKXS_DESCRIPTOR_H__
#define __VKXS_DESCRIPTOR_H__

#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#include <dxgi_format.h>
#include <win_types.h>
#include <hresult.h>
#include <guid.h>

enum d3d12_descriptor_heap_type {
    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV = 0,
    D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER = 1,
    D3D12_DESCRIPTOR_HEAP_TYPE_RTV = 2,
    D3D12_DESCRIPTOR_HEAP_TYPE_DSV = 3,
    D3D12_DESCRIPTOR_HEAP_TYPE_XBOX_EXTRA_CBV_SRV_UAV = 4,
};

_Static_assert(sizeof(enum d3d12_descriptor_heap_type) == 4, "Invalid descriptor heap type ABI");

enum d3d12_descriptor_heap_flags {
    D3D12_DESCRIPTOR_HEAP_FLAG_NONE = 0,
    D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE = 1,
};

/* The Xbox ABI extends the desktop descriptor with caller-supplied storage. */
struct d3d12_descriptor_heap_desc {
    enum d3d12_descriptor_heap_type type;
    UINT num_descriptors;
    enum d3d12_descriptor_heap_flags flags;
    UINT node_mask;
    void *backing_address;
    UINT64 backing_size;
};

_Static_assert(sizeof(enum d3d12_descriptor_heap_flags) == 4, "Invalid descriptor heap flags ABI");
_Static_assert(sizeof(struct d3d12_descriptor_heap_desc) == 32, "Invalid descriptor heap descriptor ABI");
_Static_assert(offsetof(struct d3d12_descriptor_heap_desc, backing_address) == 0x10, "Invalid descriptor backing address offset");
_Static_assert(offsetof(struct d3d12_descriptor_heap_desc, backing_size) == 0x18, "Invalid descriptor backing size offset");

enum d3d12_srv_dimension {
    D3D12_SRV_DIMENSION_UNKNOWN = 0,
    D3D12_SRV_DIMENSION_BUFFER = 1,
    D3D12_SRV_DIMENSION_TEXTURE1D = 2,
    D3D12_SRV_DIMENSION_TEXTURE1DARRAY = 3,
    D3D12_SRV_DIMENSION_TEXTURE2D = 4,
    D3D12_SRV_DIMENSION_TEXTURE2DARRAY = 5,
    D3D12_SRV_DIMENSION_TEXTURE2DMS = 6,
    D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY = 7,
    D3D12_SRV_DIMENSION_TEXTURE3D = 8,
    D3D12_SRV_DIMENSION_TEXTURECUBE = 9,
    D3D12_SRV_DIMENSION_TEXTURECUBEARRAY = 10,
    D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE = 11,
};

enum d3d12_buffer_srv_flags {
    D3D12_BUFFER_SRV_FLAG_NONE = 0,
    D3D12_BUFFER_SRV_FLAG_RAW = 1,
};

enum d3d12_shader_component_mapping {
    D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0 = 0,
    D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1 = 1,
    D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2 = 2,
    D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3 = 3,
    D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0 = 4,
    D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1 = 5,
};

#define D3D12_SHADER_COMPONENT_MAPPING_MASK 0x7u
#define D3D12_SHADER_COMPONENT_MAPPING_SHIFT 3u
#define D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES (1u << 12)
#define D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING 0x1688u

/* The 64-bit buffer element index gives the union eight-byte ABI alignment. */
struct d3d12_shader_resource_view_desc {
    enum dxgi_format format;
    enum d3d12_srv_dimension dimension;
    UINT component_mapping;
    union {
        struct {
            UINT64 first_element;
            UINT num_elements;
            UINT structure_byte_stride;
            enum d3d12_buffer_srv_flags flags;
        } buffer;
        struct {
            UINT most_detailed_mip;
            UINT mip_levels;
            float resource_min_lod_clamp;
        } texture1d, texture3d, texturecube;
        struct {
            UINT most_detailed_mip;
            UINT mip_levels;
            UINT first_array_slice;
            UINT array_size;
            float resource_min_lod_clamp;
        } texture1darray;
        struct {
            UINT most_detailed_mip;
            UINT mip_levels;
            UINT plane_slice;
            float resource_min_lod_clamp;
        } texture2d;
        struct {
            UINT most_detailed_mip;
            UINT mip_levels;
            UINT first_array_slice;
            UINT array_size;
            UINT plane_slice;
            float resource_min_lod_clamp;
        } texture2darray;
        struct {
            UINT unused_field_nothing_to_define;
        } texture2dms;
        struct {
            UINT first_array_slice;
            UINT array_size;
        } texture2dmsarray;
        struct {
            UINT most_detailed_mip;
            UINT mip_levels;
            UINT first_2d_array_face;
            UINT num_cubes;
            float resource_min_lod_clamp;
        } texturecubearray;
        struct {
            UINT64 location;
        } raytracing_acceleration_structure;
    } view;
};

_Static_assert(sizeof(enum d3d12_srv_dimension) == 4, "Invalid SRV dimension ABI");
_Static_assert(sizeof(enum d3d12_buffer_srv_flags) == 4, "Invalid buffer SRV flags ABI");
_Static_assert(sizeof(struct d3d12_shader_resource_view_desc) == 40, "Invalid SRV descriptor ABI");
_Static_assert(offsetof(struct d3d12_shader_resource_view_desc, view) == 0x10, "Invalid SRV union offset");

/*
 * Slot 70 takes the ordinary SRV layout followed by the guest backing VA.
 * The trailing word at offset 0x24 is not interpreted for raw buffer views.
 */
struct d3d12_shader_resource_view_desc_x {
    struct d3d12_shader_resource_view_desc desc;
    UINT64 address;
};

_Static_assert(sizeof(struct d3d12_shader_resource_view_desc_x) == 48, "Invalid raw SRV descriptor ABI");
_Static_assert(offsetof(struct d3d12_shader_resource_view_desc_x, address) == 0x28, "Invalid raw SRV address offset");

enum d3d12_rtv_dimension {
    D3D12_RTV_DIMENSION_UNKNOWN = 0,
    D3D12_RTV_DIMENSION_BUFFER = 1,
    D3D12_RTV_DIMENSION_TEXTURE1D = 2,
    D3D12_RTV_DIMENSION_TEXTURE1DARRAY = 3,
    D3D12_RTV_DIMENSION_TEXTURE2D = 4,
    D3D12_RTV_DIMENSION_TEXTURE2DARRAY = 5,
    D3D12_RTV_DIMENSION_TEXTURE2DMS = 6,
    D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY = 7,
    D3D12_RTV_DIMENSION_TEXTURE3D = 8,
};

/* The largest union member has 64-bit alignment. Xbox call sites use
 * the ordinary D3D12 RTV layout, unlike some of the extended X descriptors. */
struct d3d12_render_target_view_desc {
    enum dxgi_format format;
    enum d3d12_rtv_dimension dimension;
    union {
        struct { UINT64 first_element; UINT num_elements; } buffer;
        struct { UINT mip_slice; } texture1d;
        struct { UINT mip_slice; UINT first_array_slice; UINT array_size; } texture1darray;
        struct { UINT mip_slice; UINT plane_slice; } texture2d;
        struct { UINT mip_slice; UINT first_array_slice; UINT array_size; UINT plane_slice; } texture2darray;
        struct { UINT unused_field_nothing_to_define; } texture2dms;
        struct { UINT first_array_slice; UINT array_size; } texture2dmsarray;
        struct { UINT mip_slice; UINT first_w_slice; UINT w_size; } texture3d;
    } view;
};

_Static_assert(sizeof(enum d3d12_rtv_dimension) == 4, "Invalid RTV dimension ABI");
_Static_assert(sizeof(struct d3d12_render_target_view_desc) == 24, "Invalid RTV descriptor ABI");
_Static_assert(offsetof(struct d3d12_render_target_view_desc, view) == 8, "Invalid RTV union offset");

/* Standard UAV dimensions; later desktop multisample extensions are not enabled. */
enum d3d12_uav_dimension {
    D3D12_UAV_DIMENSION_UNKNOWN = 0,
    D3D12_UAV_DIMENSION_BUFFER = 1,
    D3D12_UAV_DIMENSION_TEXTURE1D = 2,
    D3D12_UAV_DIMENSION_TEXTURE1DARRAY = 3,
    D3D12_UAV_DIMENSION_TEXTURE2D = 4,
    D3D12_UAV_DIMENSION_TEXTURE2DARRAY = 5,
    D3D12_UAV_DIMENSION_TEXTURE3D = 8,
};

enum d3d12_buffer_uav_flags {
    D3D12_BUFFER_UAV_FLAG_NONE = 0,
    D3D12_BUFFER_UAV_FLAG_RAW = 1,
};

/* Unlike an SRV, a UAV selects one mip and may reference a buffer counter. */
struct d3d12_unordered_access_view_desc {
    enum dxgi_format format;
    enum d3d12_uav_dimension dimension;
    union {
        struct {
            UINT64 first_element;
            UINT num_elements;
            UINT structure_byte_stride;
            UINT64 counter_offset_in_bytes;
            enum d3d12_buffer_uav_flags flags;
        } buffer;
        struct {
            UINT mip_slice;
        } texture1d;
        struct {
            UINT mip_slice;
            UINT first_array_slice;
            UINT array_size;
        } texture1darray;
        struct {
            UINT mip_slice;
            UINT plane_slice;
        } texture2d;
        struct {
            UINT mip_slice;
            UINT first_array_slice;
            UINT array_size;
            UINT plane_slice;
        } texture2darray;
        struct {
            UINT mip_slice;
            UINT first_w_slice;
            UINT w_size;
        } texture3d;
    } view;
};

_Static_assert(sizeof(enum d3d12_uav_dimension) == 4, "Invalid UAV dimension ABI");
_Static_assert(sizeof(enum d3d12_buffer_uav_flags) == 4, "Invalid buffer UAV flags ABI");
_Static_assert(sizeof(struct d3d12_unordered_access_view_desc) == 40, "Invalid UAV descriptor ABI");
_Static_assert(offsetof(struct d3d12_unordered_access_view_desc, view) == 0x8, "Invalid UAV union offset");
_Static_assert(offsetof(struct d3d12_unordered_access_view_desc, view.buffer.counter_offset_in_bytes) == 0x18, "Invalid UAV counter offset ABI");

/* CBVs identify a buffer range by its guest GPU virtual address, not a COM object. */
struct d3d12_constant_buffer_view_desc {
    UINT64 buffer_location;
    UINT size_in_bytes;
};

_Static_assert(sizeof(struct d3d12_constant_buffer_view_desc) == 16, "Invalid CBV descriptor ABI");
_Static_assert(offsetof(struct d3d12_constant_buffer_view_desc, size_in_bytes) == 0x8, "Invalid CBV size offset");

struct vkxs_device;
struct vkxs_resource;
struct d3d12_resource_desc;
struct vkxs_descriptor_heap;


/**
 * @brief Get the byte stride of a guest descriptor heap slot.
 *
 * @param type Guest descriptor heap type.
 *
 * @return Guest descriptor stride in bytes, or zero for an unknown type.
 *
 * @note This describes the Xbox heap layout, not native Vulkan descriptors.
 */
uint32_t vkxs_descriptor_get_increment_size(enum d3d12_descriptor_heap_type type);

/**
 * @brief Create a descriptor heap preserving guest-address-based handles.
 *
 * @param device Parent device.
 * @param desc Xbox descriptor heap description.
 * @param iid Requested interface identifier.
 * @param out Receives the owned heap interface on success.
 *
 * @return HRESULT indicating success or failure.
 *
 * @note Caller-supplied backing remains owned by the guest and must stay
 *       accessible for the lifetime of the heap. No Vulkan descriptors are
 *       allocated until native descriptor translation is implemented.
 */
HRESULT vkxs_descriptor_heap_create(struct vkxs_device *device, const struct d3d12_descriptor_heap_desc *desc,
                                    const IID *iid, void **out);

/**
 * @brief Write a constant buffer view into one guest descriptor slot.
 *
 * @param desc Guest CBV description, or NULL for a null view.
 * @param destination CPU descriptor handle (guest address).
 *
 * @return Zero on success, nonzero for invalid or unsupported views.
 *
 * @note Only null views are supported. Non-null views require resolution
 *       of guest GPU addresses to native buffer ranges.
 */
int vkxs_descriptor_create_cbv(const struct d3d12_constant_buffer_view_desc *desc, UINT64 destination);

/**
 * @brief Write a shader resource view into one guest descriptor slot.
 *
 * @param resource Referenced resource, or NULL for a null view.
 * @param desc Guest SRV description.
 * @param destination CPU descriptor handle (guest address).
 *
 * @return Zero on success, nonzero for invalid or unsupported views.
 *
 * @note Supports explicit null views, raw buffer views and typed image SRVs
 *       with compatible native backing, including inferred default views.
 *       Native views use a private copyable ID, not an Xbox hardware T#.
 *       Shader binding must resolve the ID and retain its resource.
 */
int vkxs_descriptor_create_srv(struct vkxs_resource *resource, const struct d3d12_shader_resource_view_desc *desc,
                               UINT64 destination);

/* Decode a copied 32-byte image SRV slot. Returns a retained resource and
 * borrowed native view on success. Release with vkxs_resource_unref. */
int vkxs_descriptor_resolve_image_srv(struct vkxs_device *device, const void *slot,
                                       struct vkxs_resource **resource, VkImageView *view);

/**
 * @brief Write a raw Xbox shader resource view over a guest memory range.
 *
 * @param resource_desc Description of the memory interpreted as a resource.
 * @param view_desc Extended SRV description containing the guest address.
 * @param destination CPU descriptor handle (guest address).
 *
 * @return Zero on success, nonzero for invalid or unsupported views.
 *
 * @note Currently supports raw row-major buffers. The descriptor contains
 *       guest addresses, not native Vulkan addresses or handles. Resolve the
 *       backing range at binding time; this method neither creates a buffer
 *       nor takes ownership of the resource's memory.
 */
int vkxs_descriptor_create_srv_from_raw_x(const struct d3d12_resource_desc *resource_desc,
                                          const struct d3d12_shader_resource_view_desc_x *view_desc, UINT64 destination);

/**
 * @brief Write an unordered access view into one guest descriptor slot.
 *
 * @param resource Referenced resource, or NULL for a null view.
 * @param counter_resource Optional structured-buffer counter resource.
 * @param desc Guest UAV description.
 * @param destination CPU descriptor handle (guest address).
 *
 * @return Zero on success, nonzero for invalid or unsupported views.
 *
 * @note Supports explicit null views, counterless raw buffer UAVs, and
 *       compatible typed texture storage views (including default views).
 *       Typed/structured buffers, counters and partial 3D ranges are deferred.
 */
int vkxs_descriptor_create_uav(struct vkxs_resource *resource, struct vkxs_resource *counter_resource,
                               const struct d3d12_unordered_access_view_desc *desc, UINT64 destination);

/* Resolve a copied image UAV token to a retained resource and native view.
 * Release the resource with vkxs_resource_unref when no longer needed. */
int vkxs_descriptor_resolve_image_uav(struct vkxs_device *device, const void *slot,
                                       struct vkxs_resource **resource, VkImageView *view);

/* Write an RTV into a guest CPU descriptor slot. A NULL resource with an
 * explicit valid description creates a null attachment, not a native image. */
int vkxs_descriptor_create_rtv(struct vkxs_resource *resource, const struct d3d12_render_target_view_desc *desc,
                               UINT64 destination);

/* Resolve a copied RTV. Success with NULL resource/view means a null RTV.
 * Non-null results retain the resource until vkxs_resource_unref. */
int vkxs_descriptor_resolve_rtv(struct vkxs_device *device, const void *slot,
                                struct vkxs_resource **resource, VkImageView *view);

#endif /* __VKXS_DESCRIPTOR_H__ */
