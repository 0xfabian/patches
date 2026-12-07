#ifndef D3D12_XS_INTERNAL_VULKAN_TYPES_H
#define D3D12_XS_INTERNAL_VULKAN_TYPES_H

/* Native Vulkan resources, upload slices and command segments. */
#include "internal/base.h"

struct skin_page_ref {
    struct skin_page_ref *next;
    struct upload_page *page;
};

/* va is an opaque nonzero token for a mapped upload slice, not a GPU VA. */
struct vulkan_upload_slice {
    uint64_t va;
    uint32_t size;
    void *cpu;
};

struct vulkan_rect {
    int32_t left, top, right, bottom;
};

struct vulkan_viewport {
    float x, y, w, h, minz, maxz;
};

struct vulkan_image_desc {
    uint64_t address;
    uint32_t width, height, format, flags;
    uint16_t levels, layers;
    uint32_t samples;
    bool mutable_views;
};

typedef bool (*guest_memory_read_fn)(void *, uint64_t, void *, size_t);

/* Texture selector mapping in D3D12 encoding (0x1688 = identity). */
struct vulkan_sampled_image {
    struct vulkan_image_backing *image;
    unsigned mapping;
    unsigned view_format; /* DXGI; zero means use the backing format. */
    unsigned first_mip;
    unsigned mip_count; /* Zero retains the existing single-level UI view. */
};

/* Temporary draw bindings, consumed immediately by vkCmdDraw*. Never queued as frame data. */
struct vulkan_draw_parameters {
    struct vulkan_image_backing *target;
    struct vulkan_image_backing *depth;
    struct vulkan_sampled_image textures[3];
    struct vulkan_upload_slice vb, ib, constants, indirect;
    struct vulkan_viewport viewport;
    struct vulkan_rect scissor;
    unsigned mode, blend, topology, stride, cb_bytes;
    unsigned count, instances, first, first_instance, index_format;
    int32_t base;
    bool indexed, rect;
    bool video_linearize; /* encoded video -> linear scene; replacement mode 9 */
    float video_gamma;
    unsigned position_offset, position_stride, color_offset;
};

/* Vulkan resource allocation, command recording and presentation. */
#define UPLOAD_CHUNK (2u * 1024u * 1024u)

#define MAX_IMAGE_BYTES (128u * 1024u * 1024u)

#define SETS 256u

#define VK(x) vulkan_check_result((x), #x)

/* One physical Vulkan device per loader process. Guest device wrappers share
 * this context; queue and command-list lifetime is tracked separately. */
struct vulkan_device_context {
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;
    VkQueue graphics_queue;
    uint32_t graphics_family;
    VkPhysicalDeviceMemoryProperties memory_properties;
    VkPhysicalDeviceProperties physical_properties;
    VkDescriptorSetLayout replacement_set_layout;
    VkPipelineLayout replacement_pipeline_layout;
    VkShaderModule replacement_vertex_module;
    VkShaderModule replacement_fragment_module;
    VkPipelineCache pipeline_cache;
    VkSampler linear_sampler;
    VkSampler nearest_sampler;
};

struct view_entry {
    unsigned mapping, first_mip, mip_count;
    VkFormat format;
    VkImageView view;
    struct view_entry *next;
};

struct vulkan_image_backing {
    atomic_uint refs;
    atomic_bool copy_recorded;
    atomic_bool present_seen;
    /* Under geometry_submit_lock; a resolved image has fresh scene contents
     * for the current host presentation interval. */
    uint64_t scene_epoch;
    struct vulkan_image_desc desc;
    VkImage image;
    VkDeviceMemory memory;
    VkImageView attachment;
    VkFormat format;
    VkImageAspectFlags aspect;
    bool swap, linear_filter, mutable_format;
    VkCommandPool init_pool;
    VkFence init_fence;
    struct view_entry *views;
};

struct upload_page {
    atomic_uint refs;
    unsigned skin_cache_refs;     /* protected by skin_jobs_lock */
    unsigned geometry_cache_refs; /* protected by geo_gpu_lock */
    bool geometry_dedicated;
    VkBuffer buffer;
    VkDeviceMemory memory;
    unsigned char *cpu;
    size_t used, size;
    struct upload_page *next;
};

struct pending_read {
    void *ctx;
    guest_memory_read_fn read;
    uint64_t va;
    void *dest;
    size_t bytes, rows, source_pitch, dest_pitch;
    unsigned tile_mode, tile_width, tile_height, tile_bytes, tile_columns;
    unsigned element_bytes, source_x, source_y;
    size_t tiled_footprint;
    struct pending_read *next;
};

struct uploaded_range {
    void *ctx;
    guest_memory_read_fn read;
    uint64_t va;
    size_t bytes;
    struct vulkan_upload_slice buffer;
    struct uploaded_range *next;
};

struct descriptor_page {
    VkDescriptorPool pool;
    unsigned used;
    struct descriptor_page *next;
};

struct image_ref {
    struct vulkan_image_backing *image;
    struct image_ref *next;
};

struct vulkan_command_segment {
    atomic_uint refs;
    struct skin_action *skin_head, *skin_tail;
    struct skin_page_ref *skin_page_refs;
    struct vulkan_command_segment *skin_preamble;
    struct upload_page *skin_uploads; /* independently retained native position outputs */
    bool skin_producer_only;
    unsigned type;
    bool closed, work, submitted, complete;
    unsigned debug_mesh_draws;
    uint64_t debug_mesh_triangles;
    /* A real guest draw to this target begins this segment. Retained in images.
     * Resolve is decided at submission, not while workers record lists. */
    struct vulkan_image_backing *scene_target;
    VkCommandPool pool;
    VkCommandBuffer command_buffer;
    struct vulkan_image_backing *active_target, *active_depth;
    struct upload_page *uploads;
    struct pending_read *reads;
    struct uploaded_range *ranges;
    struct descriptor_page *descriptors;
    struct image_ref *images;
};

struct in_flight {
    struct vulkan_command_segment *record;
    VkFence fence;
    struct in_flight *next;
};

#endif
