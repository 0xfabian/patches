#ifndef D3D12_XS_INTERNAL_ABI_H
#define D3D12_XS_INTERNAL_ABI_H

/* Guest descriptors and binary layouts. Keep these ABI assertions intact. */
#include "internal/base.h"

struct d3d12_heap_properties {
    uint32_t type;
    uint32_t cpu_page_property;
    uint32_t memory_pool_preference;
    uint32_t creation_node_mask;
    uint32_t visible_node_mask;
};

_Static_assert(sizeof(struct d3d12_heap_properties) == 20, "Invalid D3D12_HEAP_PROPERTIES layout");

struct d3d12_command_queue_desc {
    uint32_t type;
    int32_t priority;
    uint32_t flags;
    uint32_t node_mask;
};

struct d3d12_command_queue_desc_x {
    struct d3d12_command_queue_desc base;
    uint32_t extended[4]; /* Raw Xbox fields, not interpreted yet. */
};

_Static_assert(sizeof(struct d3d12_command_queue_desc) == 16, "Queue descriptor layout");

_Static_assert(sizeof(struct d3d12_command_queue_desc_x) == 32, "Xbox queue descriptor layout");

struct xbox_page_mapping_range {
    uint32_t kind;
    uint32_t start;
    uint32_t count;
};

struct xbox_page_mapping_batch {
    uint64_t destination;
    uint32_t range_count;
    uint32_t padding;
    const struct xbox_page_mapping_range *ranges;
};

_Static_assert(sizeof(struct xbox_page_mapping_range) == 12, "Mapping range ABI");

_Static_assert(sizeof(struct xbox_page_mapping_batch) == 24, "Mapping batch ABI");

_Static_assert(offsetof(struct xbox_page_mapping_batch, ranges) == 16, "Mapping batch ABI");

/* Standalone Win64 root-signature serialization for the guest metadata API.
 * No PC graphics runtime is involved. DXBC wrapper + RTS0 v1.0/1.1 payload.
 * The rendering backend uses its own VkPipelineLayout for replacement shaders.
 */
struct rs_guest_desc {
    uint32_t version, pad, count, pad2;
    const void *params;
    uint32_t samplers, pad3;
    const uint32_t *static_samplers;
    uint32_t flags, pad4;
};

_Static_assert(sizeof(struct rs_guest_desc) == 48, "versioned root desc ABI");

struct indirect_argument_desc {
    uint32_t type;
    uint32_t parameters[3];
};

struct command_signature_desc {
    uint32_t byte_stride;
    uint32_t argument_count;
    const struct indirect_argument_desc *arguments;
    uint32_t node_mask;
};

struct query_heap_desc {
    uint32_t type;
    uint32_t count;
    uint32_t node_mask;
};

struct d3d12_command_list_desc_x {
    uint32_t type;
    uint32_t reserved[3];
};

_Static_assert(sizeof(struct d3d12_command_list_desc_x) == 16,
               "Xbox command list descriptor layout");

struct d3d12_rect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

/* Standard D3D12 argument layouts for the mapped console slots below. */
struct discovery_viewport {
    float x, y, width, height, min_depth, max_depth;
};

struct discovery_buffer_view {
    uint64_t address;
    uint32_t size;
    uint32_t stride_or_format;
};

_Static_assert(sizeof(struct discovery_viewport) == 24, "Viewport ABI");

_Static_assert(sizeof(struct d3d12_rect) == 16, "Rect ABI");

_Static_assert(sizeof(struct discovery_buffer_view) == 16, "Buffer view ABI");

struct d3d12_resource_desc {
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

_Static_assert(sizeof(struct d3d12_resource_desc) == 56, "Invalid resource descriptor layout");

_Static_assert(offsetof(struct d3d12_resource_desc, width) == 16,
               "Invalid resource descriptor width offset");

_Static_assert(offsetof(struct d3d12_resource_desc, flags) == 48,
               "Invalid resource descriptor flags offset");

struct d3d12_descriptor_heap_desc {
    uint32_t type;
    uint32_t num_descriptors;
    uint32_t flags;
    uint32_t node_mask;

    void *backing_address;
    uint64_t backing_size;
};

_Static_assert(sizeof(struct d3d12_descriptor_heap_desc) == 32,
               "Invalid Xbox descriptor heap descriptor layout");

_Static_assert(offsetof(struct d3d12_descriptor_heap_desc, backing_address) == 0x10,
               "Invalid descriptor backing address offset");

struct d3d12_srv_desc {
    uint32_t format;
    uint32_t dimension;
    uint32_t component_mapping;
    uint32_t padding;

    uint64_t data[3];
};

_Static_assert(sizeof(struct d3d12_srv_desc) == 40, "Invalid SRV descriptor layout");

/* Private image-reference descriptor for the native compatibility backend.
 * It travels through the same guest descriptor copies as a T# but is never
 * submitted as an AMD hardware descriptor. Opaque RT memory is owned by
 * Vulkan, so no Xbox tiling or pitch is needed to sample its native image. */
#define NATIVE_RT_SRV_TAG UINT32_C(0x4e525456)

/*
 * The observed Texture2D RTV has two 32-bit selectors at offset 8.
 * Keep a software descriptor for the discovery backend. Its contents are
 * private to this backend and cannot be submitted as a Scarlett descriptor.
 */
struct software_rtv {
    uint64_t resource_address;
    uint32_t format;
    uint32_t dimension;
    uint32_t mip;
    uint32_t plane;
    uint32_t first_w_slice;
    uint32_t w_size;
};

_Static_assert(sizeof(struct software_rtv) == 32, "RTV must fit the type-2 descriptor increment");

struct d3d12_dsv_desc {
    uint32_t format;
    uint32_t dimension;
    uint32_t flags;
    uint32_t data[3];
};

_Static_assert(sizeof(struct d3d12_dsv_desc) == 24, "Invalid DSV descriptor layout");

struct software_dsv {
    uint64_t resource_address;
    uint32_t format;
    uint32_t dimension;
    uint32_t flags;
    uint32_t data[3];
};

_Static_assert(sizeof(struct software_dsv) == 32, "Invalid software DSV size");

struct d3d12_uav_desc {
    uint32_t format;
    uint32_t dimension;

    uint64_t data[4];
};

_Static_assert(sizeof(struct d3d12_uav_desc) == 40, "Invalid UAV descriptor layout");

/* Observed CreateRawSRVX Buffer and Texture2D ABI: the ordinary 40-byte SRV
 * description is followed by the GPU virtual address of the allocation.
 * Unlike CreateShaderResourceView, this call has no COM resource argument.
 */
struct d3d12_raw_srv_desc_x {
    struct d3d12_srv_desc view;
    uint64_t gpu_address;
};

_Static_assert(offsetof(struct d3d12_raw_srv_desc_x, gpu_address) == 0x28,
               "Invalid raw SRV GPU address offset");

_Static_assert(sizeof(struct d3d12_raw_srv_desc_x) == 0x30,
               "Invalid raw SRV descriptor layout");

struct d3d12_resource_allocation_info {
    uint64_t size;
    uint64_t alignment;
};

_Static_assert(sizeof(struct d3d12_resource_allocation_info) == 16, "Invalid allocation info ABI");

struct d3d12_format_block {
    uint32_t width;
    uint32_t height;
    uint32_t bytes;
};

struct d3d12_resource_allocation_info1 {
    uint64_t offset;
    uint64_t alignment;
    uint64_t size;
};

_Static_assert(sizeof(struct d3d12_resource_allocation_info1) == 24,
               "Invalid allocation details layout");

struct pipeline_state_stream_desc {
    size_t size;
    const void *stream;
};

struct derived_pipeline_record {
    uint32_t type;
    uint8_t data[0x148];
};

_Static_assert(sizeof(struct derived_pipeline_record) == 0x14c,
               "Invalid derived pipeline record layout");

struct compute_pipeline_part {
    const void *data;
    size_t size;
};

struct compute_pipeline_desc_x {
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[4];
};

_Static_assert(sizeof(struct compute_pipeline_desc_x) == 72,
               "Invalid compute pipeline descriptor size");

_Static_assert(offsetof(struct compute_pipeline_desc_x, parts[2]) == 0x28,
               "Invalid compute program offset");

struct graphics_pipeline_desc_x {
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[6];
};

_Static_assert(sizeof(struct graphics_pipeline_desc_x) == 104,
               "Invalid graphics pipeline descriptor size");

_Static_assert(offsetof(struct graphics_pipeline_desc_x, parts[5]) == 0x58,
               "Invalid graphics pipeline descriptor layout");

/* D3D12's linear copy footprint is not the Scarlett tiled allocation.
 * Support buffers and ordinary single-plane uncompressed/BC textures. */
struct software_footprint {
    uint64_t offset;
    uint32_t format, width, height, depth, row_pitch;
};

_Static_assert(sizeof(struct software_footprint) == 32, "placed footprint ABI");

struct xbox_texture_copy_location {
    struct xbox_resource *resource;
    uint32_t type;
    uint32_t padding;
    union {
        struct {
            uint64_t offset;
            uint32_t format, width, height, depth, row_pitch;
        } placed;
        uint32_t subresource;
    } data;
};

struct xbox_texture_copy_box {
    uint32_t left, top, front, right, bottom, back;
};

_Static_assert(sizeof(struct xbox_texture_copy_location) == 48, "texture copy location ABI");

_Static_assert(offsetof(struct xbox_texture_copy_location, data) == 16, "texture copy union ABI");

_Static_assert(sizeof(struct xbox_texture_copy_box) == 24, "texture copy box ABI");

#endif
