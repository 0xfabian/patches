#ifndef D3D12_XS_INTERNAL_OBJECTS_H
#define D3D12_XS_INTERNAL_OBJECTS_H

/* Guest COM object metadata and command-list/queue state. */
#include "internal/abi.h"

#define COM_SLOT_COUNT 512

/* Common guest-facing COM prefix. All objects are allocated in the child. */
struct com_object {
    uintptr_t *methods;

    uint8_t guest_reserved[0x600 - sizeof(uintptr_t *)];

    atomic_uint refs;
    uint8_t iid[16];
    void *sentinels;
    size_t mapping_size;
    const char *name;
    struct com_object *parent;
    bool pageable;
    void (*destroy)(struct com_object *object);
    atomic_uint fallback_hits[COM_SLOT_COUNT];
    size_t debug_object_mapping_size; /* nonzero only for isolated diagnostic objects */
    uintptr_t *debug_expected_methods;
};

_Static_assert(offsetof(struct com_object, refs) == 0x600, "Host metadata overlaps guest object");

struct xbox_page_pool {
    uint64_t address;
    uint32_t page_count;
};

struct xbox_device {
    struct com_object base;
    struct xbox_page_pool page_pool;
    _Atomic uint32_t debug_flags;
    struct xbox_page_mapping *mappings;
    size_t mapping_count;
    size_t mapping_capacity;
    struct vulkan_device_context *vulkan;
    pthread_mutex_t resource_lock;
    struct xbox_resource *resources;
    pthread_mutex_t frame_lock;
    uint64_t frame_interval_ns;
    uint64_t next_frame_origin_ns;
    uint64_t frame_wait_count;
};

_Static_assert(offsetof(struct com_object, methods) == 0, "COM vtable offset");

_Static_assert(offsetof(struct xbox_device, base) == 0, "COM base offset");

#define COM_METHOD(object, slot, function) \
    com_set_method((object), (slot), (iat_patch_target)(function))

enum queue_job_kind { QUEUE_JOB_EXECUTE,
                      QUEUE_JOB_SIGNAL,
                      QUEUE_JOB_PRESENT };

struct queue_job {
    enum queue_job_kind kind;
    struct queue_job *next;
    struct queue_submission_list *lists;
    uint32_t count;
    size_t bytes;
    uint64_t token, present_address, fence_value;
    struct xbox_fence *fence;
    bool has_plane;
    uint64_t capture_seq; /* host-only, zero outside capture */
    struct vulkan_image_backing *present_image;
};

struct xbox_command_queue {
    struct com_object base;
    struct d3d12_command_queue_desc_x desc;
    bool is_extended;
    VkQueue vulkan_queue;
    unsigned in_flight_count;
    struct in_flight *in_flight_head;
    struct in_flight *in_flight_tail;
    pthread_mutex_t work_lock;
    pthread_cond_t work_ready;
    pthread_t worker;
    struct queue_job *work_head, *work_tail;
    size_t work_count, work_bytes;
    bool work_stop;
};

struct xbox_fence {
    struct com_object base;
    _Atomic uint64_t value;
    uint32_t flags;
};

struct xbox_upload_block {
    struct xbox_upload_block *next;
    void *memory;
};

struct xbox_command_allocator {
    struct com_object base;
    uint32_t type;
    struct xbox_upload_block *uploads;
};

_Static_assert(offsetof(struct xbox_command_queue, base) == 0, "COM base offset");

_Static_assert(offsetof(struct xbox_fence, base) == 0, "COM base offset");

_Static_assert(offsetof(struct xbox_command_allocator, base) == 0, "COM base offset");

/* destination == 0 is an empty hash slot; source == 0 is an explicit unmap. */
struct xbox_page_mapping {
    uint64_t destination;
    uint64_t source;
};

struct rs_blob_vtable {
    int32_t(PE_MS_ABI *query)(struct rs_blob *, const void *, void **);
    uint32_t(PE_MS_ABI *add)(struct rs_blob *);
    uint32_t(PE_MS_ABI *release)(struct rs_blob *);
    void *(PE_MS_ABI *pointer)(struct rs_blob *);
    size_t(PE_MS_ABI *size)(struct rs_blob *);
};

struct rs_blob {
    const struct rs_blob_vtable *vtable;
    atomic_uint refs;
    size_t length;
    uint32_t data[];
};

/* The caller releases the serializer blob after creation. Retain our own copy
 * of the root-signature chunk for pipeline creation and future translation. */
struct xbox_root_signature {
    struct com_object base;
    size_t size;
    uint8_t bytes[];
};

struct xbox_command_signature {
    struct com_object base;
    uint32_t byte_stride;
    struct indirect_argument_desc argument;
};

struct deferred_gpu_write {
    uint64_t address;
    uint64_t value;
    uint32_t flush;
    uint32_t flags;
    uint32_t width;
    bool is_wait;
    uint32_t comparison;
    uint64_t mask;
    uint64_t size, source;
    uint8_t pattern[16];
    unsigned bulk_kind; /* 1 copy, 2 fill */
};

#define DISCOVERY_ROOT_SLOTS 64u

#define DISCOVERY_VIEWPORTS 16u

#define DISCOVERY_VERTEX_SLOTS 32u

#define DISCOVERY_RENDER_TARGETS 8u

enum discovery_root_kind {
    DISCOVERY_ROOT_NONE,
    DISCOVERY_ROOT_TABLE,
    DISCOVERY_ROOT_CONSTANTS,
    DISCOVERY_ROOT_CBV,
    DISCOVERY_ROOT_SRV,
    DISCOVERY_ROOT_UAV
};

struct discovery_root_binding {
    enum discovery_root_kind kind;
    uint64_t address;
    uint64_t constant_mask;
    uint32_t constants[64];
};

/* Current recording state, not a replayable command stream. No GPU effects. */
struct discovery_graphics_state {
    struct discovery_root_binding graphics[DISCOVERY_ROOT_SLOTS];
    struct discovery_root_binding compute[DISCOVERY_ROOT_SLOTS];
    struct xbox_root_signature *compute_root_signature;
    struct discovery_viewport viewports[DISCOVERY_VIEWPORTS];
    struct d3d12_rect scissors[DISCOVERY_VIEWPORTS];
    uint32_t viewport_count, scissor_count;
    float blend_factor[4];
    uint32_t stencil_ref;
    float min_depth_bounds, max_depth_bounds;
    float depth_bias, depth_bias_clamp, slope_scaled_depth_bias;
    struct discovery_buffer_view index_buffer;
    struct discovery_buffer_view vertex_buffers[DISCOVERY_VERTEX_SLOTS];
    bool has_index_buffer;
    uintptr_t render_targets[DISCOVERY_RENDER_TARGETS];
    uintptr_t depth_target;
    uint32_t render_target_count;
    uint64_t draw_count, dispatch_count, indirect_count;
    uint64_t mesh_dispatch_count;
    struct xbox_resource *shading_rate_image;
    struct xbox_resource *predicate_buffer;
    uint64_t predicate_offset;
    uint32_t predicate_operation;
};

/* Command buffers are split at emulated Xbox memory operations. A submitted
 * segment retains its Vulkan pool, buffers, descriptors and images until its fence signals. */
struct native_segment {
    size_t before;
    struct vulkan_command_segment *record;
};

struct xbox_command_list {
    struct com_object base;

    struct d3d12_command_list_desc_x desc;
    struct xbox_command_allocator *allocator;

    void *pipeline_state;
    bool closed;

    uint32_t descriptor_heap_count;
    void *descriptor_heaps[2];

    struct deferred_gpu_write *writes;
    size_t write_count;
    size_t write_capacity;

    uint32_t primitive_topology;

    uint32_t shading_rate;
    uint32_t shading_rate_combiners[2];

    struct xbox_root_signature *graphics_root_signature;
    struct discovery_graphics_state graphics;

    bool slot_75_enabled;

    uint64_t compute_unit_mask;
    struct native_segment *segments;
    size_t segment_count, segment_capacity;
    bool native_error;
    uint64_t capture_id, capture_events;
};

/* Queue submissions own independent snapshots. The title may immediately
 * recycle a command list after ExecuteCommandListsX returns. Never retain
 * pointers to its mutable recording arrays. */
struct queue_submission_list {
    void *origin;
    uint32_t type;
    bool closed;
    uint64_t capture_id, capture_events;
    uint64_t draw_count, dispatch_count, indirect_count;
    struct xbox_command_allocator *allocator;
    struct deferred_gpu_write *writes;
    size_t write_count;
    struct native_segment *segments;
    size_t segment_count;
};

/* Prototype: signature of the confirmed vector UI pipeline, not a general
 * shader interpreter. The batched shader uses an 8-bit transform selector. */
enum ui_cpu_shader_id {
    UI_CPU_UNKNOWN,
    UI_CPU_TINT,
    UI_CPU_VECTOR_BATCHED,
    UI_CPU_VECTOR_SINGLE,
    UI_CPU_TEXTURE_RGBA,
    UI_CPU_TEXTURE_ALPHA,
    UI_CPU_TEXTURE_DITHER,
    UI_CPU_TEXTURE_MODULATE,
    UI_CPU_TEXTURE_SRGB,
    UI_CPU_BINK,
    UI_CPU_STREAM_CLEAR,
    UI_CPU_STREAM_CALIBRATION,
    /* Mode 12 is reserved for the native PresentX blit. */
    UI_CPU_TEXTURE_MASKED = 13,
    UI_CPU_VECTOR_MASKED_BATCHED = 14,
    UI_CPU_RGBA_MASKED = 15,
    UI_CPU_RGBA_MASKED_BATCHED = 16,
    UI_CPU_VECTOR_MASKED_SINGLE = 17,
    UI_CPU_ALPHA_MASKED_BATCHED = 18,
    UI_CPU_ALPHA_BATCHED = 19,
    UI_CPU_SHADER_COUNT
};

struct xbox_resource {
    struct com_object base;

    uint64_t gpu_address;
    void *owned_mapping;
    size_t owned_length;
    uint64_t owned_size; /* usable bytes from gpu_address */
    void(PE_MS_ABI *release_display_memory)(void *, uint64_t);
    struct d3d12_resource_desc desc;
    uint32_t initial_state;
    /* Shared backing survives guest resource destruction until the GPU retires. */
    struct vulkan_image_backing *vulkan_image;
    struct xbox_resource *resource_next;
};

struct xbox_descriptor_heap {
    struct com_object base;

    struct d3d12_descriptor_heap_desc desc;

    uint32_t increment_size;

    void *memory;
    size_t memory_size;
    bool owns_memory;
};

struct xbox_pipeline_state {
    struct com_object base;
    size_t stream_size;
};

struct xbox_derived_pipeline_state {
    struct xbox_pipeline_state pipeline;
    struct xbox_pipeline_state *original;
    uint32_t record_count;
    struct derived_pipeline_record records[];
};

struct xbox_compute_pipeline_state {
    struct xbox_pipeline_state pipeline;
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[4];
    uint8_t bytes[];
};

struct xbox_graphics_pipeline_state {
    struct xbox_pipeline_state pipeline;
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[6];
    enum ui_cpu_shader_id shader_id;
    uint8_t bytes[];
};

struct guest_texture_level {
    uint64_t offset;
    size_t footprint, row_pitch;
    unsigned width, height;
    unsigned tile_width, tile_height, tile_bytes, tile_columns;
};

struct native_read_range {
    uint64_t va;
    void *dst;
    size_t bytes;
};

#endif
