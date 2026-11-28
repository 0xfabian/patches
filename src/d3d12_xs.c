#define _GNU_SOURCE

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>
#include <sys/uio.h>

#include <vkd3d.h>
#include <vkd3d_utils.h>

#include <iat_patch.h>
#include <host.h>
#include <log.h>

#define COM_SLOT_COUNT 512
#define SENTINEL_STRIDE 8
#define SENTINEL_SIZE (COM_SLOT_COUNT * SENTINEL_STRIDE)

_Static_assert(sizeof(uintptr_t) == SENTINEL_STRIDE, "x86-64 guest required");

/* GUIDs use the Windows in-memory byte order. */
static const uint8_t unknown_iid[16] = {[8] = 0xc0, [15] = 0x46};
static const uint8_t object_iid[16] = {
    0x8f, 0xc2, 0xfe, 0xc4, 0x66, 0x79, 0x95, 0x4e,
    0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8,
};
static const uint8_t child_iid[16] = {
    0x4b, 0xb9, 0x5d, 0x90, 0x0c, 0xa0, 0x40, 0x41,
    0x9d, 0xf5, 0x2b, 0x64, 0xca, 0x9e, 0xa3, 0x57,
};
static const uint8_t pageable_iid[16] = {
    0xfb, 0x58, 0xee, 0x63, 0x68, 0x12, 0x35, 0x48,
    0x86, 0xda, 0xf0, 0x08, 0xce, 0x62, 0xf0, 0xd6,
};
static const uint8_t device_base_iid[16] = {
    0xf1, 0x19, 0x98, 0x18, 0xb6, 0x1d, 0x57, 0x4b,
    0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7,
};
static const uint8_t device_iid[16] = {
    0x44, 0xc3, 0x05, 0x54, 0x57, 0xd4, 0x4e, 0x44,
    0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39,
};
static const uint8_t queue_iid[16] = {
    0xa6, 0x70, 0xc8, 0x0e, 0x7e, 0x5d, 0x22, 0x4c,
    0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed,
};
static const uint8_t fence_iid[16] = {
    0xcf, 0x3d, 0x75, 0x0a, 0xd8, 0xc4, 0x91, 0x4b,
    0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76,
};
static const uint8_t allocator_iid[16] = {
    0xe4, 0xde, 0x02, 0x61, 0x59, 0xaf, 0x09, 0x4b,
    0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24,
};

static bool iid_equal(const void *a, const void *b)
{
    return a != NULL && b != NULL && memcmp(a, b, 16) == 0;
}

static void log_iid(const char *name, const uint8_t *iid)
{
    log_info(
        "%s: IID="
        "%02x%02x%02x%02x-"
        "%02x%02x-%02x%02x-"
        "%02x%02x-"
        "%02x%02x%02x%02x%02x%02x",
        name,
        iid[3], iid[2], iid[1], iid[0],
        iid[5], iid[4],
        iid[7], iid[6],
        iid[8], iid[9],
        iid[10], iid[11], iid[12],
        iid[13], iid[14], iid[15]
    );
}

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
};

_Static_assert(offsetof(struct com_object, refs) == 0x600,
               "Host metadata overlaps guest object");

struct xbox_page_pool {
    uint64_t address;
    uint32_t page_count;
};

struct xbox_device {
    struct com_object base;
    struct xbox_page_pool page_pool;
};

_Static_assert(offsetof(struct com_object, methods) == 0, "COM vtable offset");
_Static_assert(offsetof(struct xbox_device, base) == 0, "COM base offset");

static uint32_t PE_MS_ABI com_add_ref(struct com_object *object)
{
    return atomic_fetch_add_explicit(&object->refs, 1, memory_order_relaxed) + 1;
}

static uint32_t PE_MS_ABI com_release(struct com_object *object)
{
    unsigned refs = atomic_fetch_sub_explicit(&object->refs, 1,
                                              memory_order_acq_rel) - 1;
    if (refs == 0) {
        struct com_object *parent = object->parent;
        log_dbg("D3D12 %s destroyed: object=%p", object->name, (void *)object);
        if (object->destroy != NULL)
            object->destroy(object);
        munmap(object->sentinels, object->mapping_size);
        free(object->methods);
        free(object);
        if (parent != NULL)
            com_release(parent);
    }
    return refs;
}

static int32_t PE_MS_ABI com_query(struct com_object *object,
                                   const void *iid, void **out)
{
    if (out == NULL)
        return E_POINTER;
    *out = NULL;
    if (!iid_equal(iid, object->iid) &&
        !iid_equal(iid, unknown_iid) &&
        !iid_equal(iid, object_iid) &&
        !(object->parent != NULL && iid_equal(iid, child_iid)) &&
        !(object->pageable && iid_equal(iid, pageable_iid)) &&
        !(object->parent == NULL && iid_equal(iid, device_base_iid))) {
        if (iid != NULL)
            log_iid("QueryInterface unsupported", iid);
        return E_NOINTERFACE;
    }
    com_add_ref(object);
    *out = object;
    return S_OK;
}

static int32_t PE_MS_ABI com_get_device(struct com_object *object,
                                        const void *iid, void **out)
{
    return com_query(object->parent, iid, out);
}

static void com_set_method(struct com_object *object, size_t slot,
                           iat_patch_target method)
{
    if (slot >= COM_SLOT_COUNT || method == NULL)
        abort();
    object->methods[slot] = (uintptr_t)method;
}

#define COM_METHOD(object, slot, function) \
    com_set_method((object), (slot), (iat_patch_target)(function))

/*
 * Use a named, anonymous memfd for the PROT_NONE mapping. Its name is
 * visible in /proc/<pid>/maps even after closing the file descriptor.
 * Fall back to an ordinary anonymous sentinel if memfd is unavailable.
 */
static void *com_map_sentinels(struct com_object *object)
{
    char name[80];
    int n = snprintf(name, sizeof(name), "com:%s:%lx:%lx", object->name,
                     (unsigned long)(uintptr_t)object,
                     (unsigned long)(uintptr_t)object->methods);
    if (n > 0 && (size_t)n < sizeof(name)) {
        int fd = memfd_create(name, MFD_CLOEXEC);
        if (fd >= 0) {
            void *mapping = MAP_FAILED;
            if (ftruncate(fd, (off_t)object->mapping_size) == 0)
                mapping = mmap(NULL, object->mapping_size, PROT_NONE,
                               MAP_PRIVATE, fd, 0);
            close(fd);
            if (mapping != MAP_FAILED)
                return mapping;
        }
    }
    log_dbg("D3D12 %s: named sentinel mapping unavailable", object->name);
    return mmap(NULL, object->mapping_size, PROT_NONE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

static struct com_object *com_create(size_t size, const char *name,
                                     const uint8_t iid[16],
                                     struct com_object *parent, bool pageable)
{
    struct com_object *object = calloc(1, size);
    if (object == NULL)
        return NULL;

    object->methods = calloc(COM_SLOT_COUNT, sizeof(*object->methods));
    if (object->methods == NULL)
        goto fail_object;

    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0)
        goto fail_methods;
    size_t page = (size_t)page_size;
    object->mapping_size = ((SENTINEL_SIZE + page - 1) / page) * page;
    object->name = name;
    object->sentinels = com_map_sentinels(object);
    if (object->sentinels == MAP_FAILED)
        goto fail_methods;

    atomic_init(&object->refs, 1);
    memcpy(object->iid, iid, sizeof(object->iid));
    object->parent = parent;
    object->pageable = pageable;

    for (size_t i = 0; i < COM_SLOT_COUNT; ++i)
        object->methods[i] = (uintptr_t)object->sentinels + i * SENTINEL_STRIDE;

    COM_METHOD(object, 0, com_query);
    COM_METHOD(object, 1, com_add_ref);
    COM_METHOD(object, 2, com_release);
    if (parent != NULL) {
        com_add_ref(parent);
        COM_METHOD(object, 7, com_get_device);
    }
    return object;

fail_methods:
    free(object->methods);
fail_object:
    free(object);
    return NULL;
}

static void com_log_created(const struct com_object *object)
{
    log_info("D3D12 %s created: object=%p vtable=%p sentinels=%p stride=%d slots=%d",
             object->name, (const void *)object, (void *)object->methods,
             object->sentinels, SENTINEL_STRIDE, COM_SLOT_COUNT);
}

struct d3d12_heap_properties {
    uint32_t type;
    uint32_t cpu_page_property;
    uint32_t memory_pool_preference;
    uint32_t creation_node_mask;
    uint32_t visible_node_mask;
};

_Static_assert(sizeof(struct d3d12_heap_properties) == 20,
               "Invalid D3D12_HEAP_PROPERTIES layout");

static struct d3d12_heap_properties *PE_MS_ABI
device_get_custom_heap_properties(
    struct d3d12_heap_properties *out,
    struct xbox_device *device,
    uint32_t node_mask,
    uint32_t heap_type)
{
    log_info(
        "D3D12Device::GetCustomHeapProperties: "
        "caller=%p device=%p node_mask=0x%x heap_type=%u",
        __builtin_return_address(0),
        (void *)device,
        node_mask,
        heap_type
    );

    *out = (struct d3d12_heap_properties){
        .type = 4,                    /* CUSTOM */
        .memory_pool_preference = 1,  /* L0 */
        .creation_node_mask = node_mask ? node_mask : 1,
        .visible_node_mask = node_mask ? node_mask : 1,
    };

    switch (heap_type) {
    case 1: /* DEFAULT */
        out->cpu_page_property = 1; /* NOT_AVAILABLE */
        break;

    case 2: /* UPLOAD */
        out->cpu_page_property = 2; /* WRITE_COMBINE */
        break;

    case 3: /* READBACK */
        out->cpu_page_property = 3; /* WRITE_BACK */
        break;

    default:
        log_warn("Unsupported D3D12 heap type: %u", heap_type);
        *out = (struct d3d12_heap_properties){0};
        break;
    }

    return out;
}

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

struct xbox_command_queue {
    struct com_object base;
    struct d3d12_command_queue_desc_x desc;
    bool is_extended;
};

struct xbox_fence {
    struct com_object base;
    _Atomic uint64_t value;
    uint32_t flags;
};

struct xbox_command_allocator {
    struct com_object base;
    uint32_t type;
};

_Static_assert(offsetof(struct xbox_command_queue, base) == 0, "COM base offset");
_Static_assert(offsetof(struct xbox_fence, base) == 0, "COM base offset");
_Static_assert(offsetof(struct xbox_command_allocator, base) == 0, "COM base offset");

#define GPU_TIMESTAMP_FREQUENCY UINT64_C(1000000000)

static int32_t PE_MS_ABI queue_get_timestamp_frequency(
    struct xbox_command_queue *queue,
    uint64_t *frequency)
{
    if (!frequency)
        return E_POINTER;

    *frequency = GPU_TIMESTAMP_FREQUENCY;

    log_info(
        "D3D12CommandQueue::GetTimestampFrequency: "
        "caller=%p queue=%p frequency=%llu",
        __builtin_return_address(0),
        (void *)queue,
        (unsigned long long)*frequency
    );

    return S_OK;
}

struct xbox_command_list;

static void PE_MS_ABI queue_execute_command_lists_x(
    struct xbox_command_queue *queue,
    uint32_t count,
    struct xbox_command_list *const *lists,
    uint64_t frame_token,
    uint32_t flags);

static int32_t PE_MS_ABI fence_signal(
    struct xbox_fence *fence,
    uint64_t value);

static int32_t PE_MS_ABI queue_signal(
    struct xbox_command_queue *queue,
    struct xbox_fence *fence,
    uint64_t value)
{
    if (!fence)
        return E_POINTER;

    log_info(
        "D3D12CommandQueue::Signal: "
        "caller=%p queue=%p fence=%p value=%llu",
        __builtin_return_address(0),
        (void *)queue,
        (void *)fence,
        (unsigned long long)value
    );

    return fence_signal(fence, value);
}

struct xbox_resource;

struct xbox_present_plane {
    uint64_t token;
    uint32_t resource_count;
    uint32_t padding;

    struct xbox_resource *const *resources;
    const struct d3d12_rect *source_rects;
    const float *destination_placement;

    int32_t color_space;
    int32_t scale_filter;

    uint32_t extended_desc_count;
    uint32_t padding2;
    const void *extended_descs;

    uint32_t flags;
    uint32_t padding3;
};

_Static_assert(sizeof(struct xbox_present_plane) == 0x48,
               "Invalid presentation plane layout");

static int32_t PE_MS_ABI queue_present_x(
    struct xbox_command_queue *queue,
    uint32_t plane_count,
    const struct xbox_present_plane *planes,
    const void *parameters);

static int32_t create_queue(struct xbox_device *device,
                            const struct d3d12_command_queue_desc_x *desc,
                            bool is_extended, const uint8_t *iid, void **out)
{
    log_iid("CreateCommandQueue", iid);
    if (!iid_equal(iid, queue_iid))
        return E_NOINTERFACE;

    struct xbox_command_queue *queue = (struct xbox_command_queue *)
        com_create(sizeof(*queue), "CommandQueue", queue_iid, &device->base, true);
    if (queue == NULL)
        return E_OUTOFMEMORY;

    queue->desc = *desc;
    queue->is_extended = is_extended;

    COM_METHOD(&queue->base, 16, queue_signal);
    COM_METHOD(&queue->base, 18, queue_get_timestamp_frequency);
    COM_METHOD(&queue->base, 32, queue_present_x);
    COM_METHOD(&queue->base, 35, queue_execute_command_lists_x);

    *out = queue;
    com_log_created(&queue->base);
    return S_OK;
}

static int32_t PE_MS_ABI device_create_command_queue(
    struct xbox_device *device, const struct d3d12_command_queue_desc *desc,
    const uint8_t *iid, void **out)
{
    if (out == NULL)
        return E_POINTER;
    *out = NULL;
    if (desc == NULL || iid == NULL)
        return E_POINTER;

    log_info("D3D12Device::CreateCommandQueue: caller=%p type=%u priority=%d flags=0x%x node_mask=0x%x",
             __builtin_return_address(0), desc->type, desc->priority,
             desc->flags, desc->node_mask);

    struct d3d12_command_queue_desc_x full = {.base = *desc};
    return create_queue(device, &full, false, iid, out);
}

static int32_t PE_MS_ABI device_create_command_queue_x(
    struct xbox_device *device, const struct d3d12_command_queue_desc_x *desc,
    const uint8_t *iid, void **out)
{
    if (out == NULL)
        return E_POINTER;
    *out = NULL;
    if (desc == NULL || iid == NULL)
        return E_POINTER;

    log_info("D3D12Device::CreateCommandQueueX: caller=%p type=%u priority=%d flags=0x%x node_mask=0x%x "
             "extended=[0x%x, 0x%x, 0x%x, 0x%x]",
             __builtin_return_address(0), desc->base.type, desc->base.priority,
             desc->base.flags, desc->base.node_mask, desc->extended[0],
             desc->extended[1], desc->extended[2], desc->extended[3]);
    return create_queue(device, desc, true, iid, out);
}

static uint64_t PE_MS_ABI fence_get_completed_value(struct xbox_fence *fence)
{
    return atomic_load(&fence->value);
}

static int32_t PE_MS_ABI fence_signal(struct xbox_fence *fence, uint64_t value)
{
    atomic_store(&fence->value, value);
    log_dbg("D3D12Fence::Signal: fence=%p value=%llu", (void *)fence,
            (unsigned long long)value);
    return S_OK;
}

static void *PE_MS_ABI fence_get_completed_value_address_x(
    struct xbox_fence *fence,
    uint64_t target,
    const void *descriptor,
    uint32_t flags)
{
    log_info(
        "D3D12Fence::GetCompletedValueAddressX: "
        "caller=%p fence=%p target=%llu "
        "completed=%llu address=%p "
        "descriptor=%p flags=0x%x",
        __builtin_return_address(0),
        (void *)fence,
        (unsigned long long)target,
        (unsigned long long)atomic_load(&fence->value),
        (void *)&fence->value,
        descriptor,
        flags
    );

    return &fence->value;
}

static int32_t PE_MS_ABI device_create_fence(
    struct xbox_device *device, uint64_t initial_value, uint32_t flags,
    const uint8_t *iid, void **out)
{
    if (out == NULL)
        return E_POINTER;
    *out = NULL;
    if (iid == NULL)
        return E_POINTER;

    log_iid("CreateFence", iid);
    log_info("D3D12Device::CreateFence: caller=%p initial_value=%llu flags=0x%x",
             __builtin_return_address(0), (unsigned long long)initial_value, flags);
    if (!iid_equal(iid, fence_iid))
        return E_NOINTERFACE;

    struct xbox_fence *fence = (struct xbox_fence *)
        com_create(sizeof(*fence), "Fence", fence_iid, &device->base, true);
    if (fence == NULL)
        return E_OUTOFMEMORY;

    atomic_init(&fence->value, initial_value);
    fence->flags = flags;
    COM_METHOD(&fence->base, 8, fence_get_completed_value);
    COM_METHOD(&fence->base, 10, fence_signal);
    COM_METHOD(&fence->base, 12, fence_get_completed_value_address_x);
    /* Slot 9 (SetEventOnCompletion) remains an intentional sentinel. */
    *out = fence;
    com_log_created(&fence->base);
    return S_OK;
}

/*
 * Delegate standard root-signature serialization to vkd3d-utils.
 * Its Windows ABI also applies to the returned ID3DBlob interfaces.
 * The patch module keeps the linked library loaded while guest code runs.
 */
static int32_t PE_MS_ABI serialize_versioned_root_signature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc,
    ID3DBlob **blob,
    ID3DBlob **diagnostic)
{
    if (diagnostic != NULL)
        *diagnostic = NULL;

    if (blob == NULL)
        return E_POINTER;

    *blob = NULL;
    if (desc == NULL)
        return E_INVALIDARG;

    HRESULT result = D3D12SerializeVersionedRootSignature(desc, blob, diagnostic);

    log_dbg("D3D12SerializeVersionedRootSignature: HRESULT %#x, blob %p",
            (unsigned)result, (void *)*blob);

    return result;
}

/* The caller releases the serializer blob after creation. Retain our own copy
 * of the root-signature chunk for pipeline creation and future translation. */
struct xbox_root_signature {
    struct com_object base;
    size_t size;
    uint8_t bytes[];
};

static uint32_t blob_word(const uint8_t *bytes)
{
    uint32_t value;
    memcpy(&value, bytes, sizeof(value));
    return value;
}

static int32_t PE_MS_ABI device_create_root_signature(struct xbox_device *device, uint32_t mask, const uint8_t *bytes, size_t size, const uint8_t *iid, void **out)
{
    static const uint8_t signature_iid[] = {
        0x66, 0x6b, 0x4a, 0xc5, 0xdf, 0x72, 0xe8, 0x4e,
        0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14,
    };

    if (out == NULL)
        return E_POINTER;

    *out = NULL;
    if (iid == NULL || bytes == NULL)
        return E_POINTER;

    if (!iid_equal(iid, signature_iid))
        return E_NOINTERFACE;

    if (mask > 1 || size < 36 || size > SIZE_MAX - sizeof(struct xbox_root_signature) ||
        memcmp(bytes, "DXBC", 4) != 0 || blob_word(bytes + 24) != size || blob_word(bytes + 28) != 1)
        return E_INVALIDARG;

    size_t chunk = blob_word(bytes + 32);

    if (chunk < 36 || chunk > size - 8 || memcmp(bytes + chunk, "RTS0", 4) != 0 ||
        blob_word(bytes + chunk + 4) != size - chunk - 8 || size - chunk - 8 < 24)
        return E_INVALIDARG;

    struct xbox_root_signature *signature = (struct xbox_root_signature *)com_create(sizeof(*signature) + size, "RootSignature", iid, &device->base, false);

    if (signature == NULL)
        return E_OUTOFMEMORY;

    memcpy(signature->bytes, bytes, size);
    signature->size = size;
    *out = signature;
    log_dbg("CreateRootSignature: retained %zu serialized bytes", size);
    return S_OK;
}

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

struct xbox_command_signature {
    struct com_object base;
    uint32_t byte_stride;
    struct indirect_argument_desc argument;
};

/* These single-operation signatures need no root parameters. Their descriptors
 * live on the guest stack, so retain the semantic fields in the COM object. */
static int32_t PE_MS_ABI device_create_command_signature(struct xbox_device *device, const struct command_signature_desc *desc, void *root_signature, const uint8_t *iid, void **out)
{
    static const uint8_t signature_iid[] = {
        0x7c, 0x79, 0x6a, 0xc3, 0x80, 0xec, 0x0a, 0x4f,
        0x89, 0x85, 0xa7, 0xb2, 0x47, 0x50, 0x82, 0xd1,
    };

    if (out == NULL)
        return E_POINTER;

    *out = NULL;
    if (iid == NULL || desc == NULL || desc->arguments == NULL)
        return E_POINTER;

    if (!iid_equal(iid, signature_iid))
        return E_NOINTERFACE;

    if (desc->argument_count != 1 || root_signature != NULL || desc->node_mask > 1)
        return E_NOTIMPL;

    uint32_t type = desc->arguments[0].type;

    uint32_t minimum;
    switch (type) {
    case 0: minimum = 16; break; /* Draw */
    case 1: minimum = 20; break; /* DrawIndexed */
    case 2: case 10: minimum = 12; break; /* Dispatch or DispatchMesh */
    case 105:
        /* Observed console descriptor. Preserve the opaque union for a
         * future ExecuteIndirect backend; only its 12-byte form is known. */
        minimum = desc->byte_stride == 12 ? 12 : 0;
        break;
    default: minimum = 0; break;
    }

    if (minimum == 0 || desc->byte_stride < minimum || (desc->byte_stride & 3) != 0) {
        log_warn("Unsupported indirect command: type %u, stride %u", type, desc->byte_stride);
        return E_NOTIMPL;
    }

    struct xbox_command_signature *signature = (struct xbox_command_signature *)com_create(sizeof(*signature), "CommandSignature", iid, &device->base, true);

    if (signature == NULL)
        return E_OUTOFMEMORY;

    signature->byte_stride = desc->byte_stride;
    signature->argument = desc->arguments[0];
    *out = signature;
    log_info("CreateCommandSignature: argument type %u, stride %u", type, desc->byte_stride);
    return S_OK;
}

struct query_heap_desc {
    uint32_t type;
    uint32_t count;
    uint32_t node_mask;
};

struct xbox_query_heap {
    struct com_object base;
    struct query_heap_desc desc;
};

static int32_t PE_MS_ABI device_create_query_heap(struct xbox_device *device, const struct query_heap_desc *desc, const uint8_t *iid, void **out)
{
    static const uint8_t query_heap_iid[16] = {
        0xae, 0x58, 0x96, 0x0d, 0x45, 0xed, 0x9e, 0x46,
        0xa6, 0x1d, 0x97, 0x0e, 0xc5, 0x83, 0xca, 0xb4,
    };

    if (out == NULL)
        return E_POINTER;

    *out = NULL;
    if (desc == NULL || iid == NULL)
        return E_POINTER;

    if (!iid_equal(iid, query_heap_iid))
        return E_NOINTERFACE;

    if ((desc->type != 0 && desc->type != 2) || desc->count == 0 || desc->node_mask > 1) {
        log_warn("Unsupported query heap: type %u, count %u, node mask %#x", desc->type, desc->count, desc->node_mask);
        return E_INVALIDARG;
    }

    struct xbox_query_heap *heap = (struct xbox_query_heap *)com_create(sizeof(*heap), "QueryHeap", query_heap_iid, &device->base, true);

    if (heap == NULL)
        return E_OUTOFMEMORY;

    /* Query recording and GPU result resolution belong to the command list. */
    heap->desc = *desc;
    *out = heap;
    log_info("CreateQueryHeap: %u occlusion queries, node mask %#x", desc->count, desc->node_mask);
    return S_OK;
}

static int32_t PE_MS_ABI allocator_reset(struct xbox_command_allocator *allocator)
{
    log_dbg("D3D12CommandAllocator::Reset: object=%p", (void *)allocator);
    return S_OK;
}

static int32_t PE_MS_ABI allocator_set_allocation_callback_x(
    struct xbox_command_allocator *allocator,
    uintptr_t callback,
    void *context)
{
    log_dbg(
        "D3D12CommandAllocator::SetAllocationCallbackX: "
        "caller=%p object=%p callback=0x%llx context=%p",
        __builtin_return_address(0),
        (void *)allocator,
        (unsigned long long)callback,
        context
    );

    return S_OK;
}

static int32_t PE_MS_ABI device_create_command_allocator(
    struct xbox_device *device, uint32_t type, const uint8_t *iid, void **out)
{
    if (out == NULL)
        return E_POINTER;
    *out = NULL;
    if (iid == NULL)
        return E_POINTER;

    log_iid("CreateCommandAllocator", iid);
    log_info("D3D12Device::CreateCommandAllocator: caller=%p type=%u",
             __builtin_return_address(0), type);
    if (!iid_equal(iid, allocator_iid))
        return E_NOINTERFACE;

    struct xbox_command_allocator *allocator = (struct xbox_command_allocator *)
        com_create(sizeof(*allocator), "CommandAllocator", allocator_iid,
                   &device->base, true);
    if (allocator == NULL)
        return E_OUTOFMEMORY;

    allocator->type = type;
    COM_METHOD(&allocator->base, 8, allocator_reset);
    COM_METHOD(&allocator->base, 9, allocator_set_allocation_callback_x);
    *out = allocator;
    com_log_created(&allocator->base);
    return S_OK;
}

static const uint8_t command_list_x_iid[16] = {
    0x90, 0x78, 0x82, 0xc3, 0x24, 0x40, 0x4c, 0x47,
    0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74,
};

static const uint8_t graphics_command_list_iid[16] = {
    0x0f, 0x0d, 0x16, 0x5b, 0x1b, 0xac, 0x85, 0x41,
    0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55,
};

struct d3d12_command_list_desc_x {
    uint32_t type;
    uint32_t reserved[3];
};

_Static_assert(sizeof(struct d3d12_command_list_desc_x) == 16,
               "Xbox command list descriptor layout");

struct deferred_gpu_write {
    uint64_t address;
    uint64_t value;
    uint32_t flush;
    uint32_t flags;
    uint32_t width;
    bool is_wait;
    uint32_t comparison;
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
};

static void command_list_destroy(struct com_object *object)
{
    struct xbox_command_list *list =
        (struct xbox_command_list *)object;

    if (list->writes)
        free(list->writes);

    if (list->allocator != NULL)
        com_release(&list->allocator->base);
}

static int32_t PE_MS_ABI command_list_close(
    struct xbox_command_list *list)
{
    log_dbg(
        "D3D12CommandList::Close: object=%p type=%u",
        (void *)list,
        list->desc.type
    );

    list->closed = true;

    return S_OK;
}

static int32_t PE_MS_ABI command_list_reset_x(
    struct xbox_command_list *list,
    struct xbox_command_allocator *allocator,
    void *pipeline_state,
    uint32_t flags)
{
    if (!allocator)
        return E_POINTER;

    com_add_ref(&allocator->base);

    if (list->allocator)
        com_release(&list->allocator->base);

    list->allocator = allocator;
    list->pipeline_state = pipeline_state;
    list->closed = false;
    list->descriptor_heap_count = 0;
    memset(list->descriptor_heaps, 0, sizeof(list->descriptor_heaps));
    list->write_count = 0;
    list->primitive_topology = 0;
    list->shading_rate = 0;
    list->shading_rate_combiners[0] = 0;
    list->shading_rate_combiners[1] = 0;
    list->graphics_root_signature = NULL;

    log_info(
        "D3D12CommandList::ResetX: "
        "list=%p allocator=%p pipeline=%p flags=0x%x",
        (void *)list,
        (void *)allocator,
        pipeline_state,
        flags
    );

    return S_OK;
}

static void PE_MS_ABI command_list_set_descriptor_heaps(
    struct xbox_command_list *list,
    uint32_t count,
    void *const *heaps)
{
    if (count > 2 || (count && !heaps)) {
        log_warn("SetDescriptorHeaps: invalid count=%u", count);
        return;
    }

    list->descriptor_heap_count = count;

    memset(list->descriptor_heaps, 0,
           sizeof(list->descriptor_heaps));

    for (uint32_t i = 0; i < count; ++i)
        list->descriptor_heaps[i] = heaps[i];

    log_info(
        "D3D12CommandList::SetDescriptorHeaps: "
        "list=%p count=%u heaps=[%p, %p]",
        (void *)list,
        count,
        list->descriptor_heaps[0],
        list->descriptor_heaps[1]
    );
}

static void command_list_record_memory_op(
    struct xbox_command_list *list,
    struct deferred_gpu_write op)
{
    if (list->write_count == list->write_capacity) {
        size_t capacity = list->write_capacity
            ? list->write_capacity * 2
            : 64;

        if (capacity < list->write_capacity ||
            capacity > SIZE_MAX / sizeof(*list->writes))
            abort();

        void *memory = realloc(
            list->writes,
            capacity * sizeof(*list->writes)
        );

        if (!memory)
            abort();

        list->writes = memory;
        list->write_capacity = capacity;
    }

    list->writes[list->write_count++] = op;

    log_info(
        "D3D12CommandList::%s%uBitValueX: "
        "list=%p address=0x%llx value=0x%llx "
        "comparison=%u flush=0x%x flags=0x%x pending=%zu",
        op.is_wait ? "Wait" : "Write",
        op.width * 8,
        (void *)list,
        (unsigned long long)op.address,
        (unsigned long long)op.value,
        op.comparison,
        op.flush,
        op.flags,
        list->write_count
    );
}

static void PE_MS_ABI command_list_write32_bottom_of_pipe_x(
    struct xbox_command_list *list,
    uint64_t address,
    uint32_t value,
    uint32_t flush,
    uint32_t flags)
{
    command_list_record_memory_op(list,
        (struct deferred_gpu_write) {
            .address = address,
            .value = value,
            .flush = flush,
            .flags = flags,
            .width = 4,
        });
}

static void PE_MS_ABI command_list_write64_bottom_of_pipe_x(
    struct xbox_command_list *list,
    uint64_t address,
    uint64_t value,
    uint32_t flush,
    uint32_t flags)
{
    command_list_record_memory_op(list,
        (struct deferred_gpu_write) {
            .address = address,
            .value = value,
            .flush = flush,
            .flags = flags,
            .width = 8,
        });
}

static void PE_MS_ABI command_list_wait64_x(
    struct xbox_command_list *list,
    uint64_t address,
    uint32_t comparison,
    uint64_t reference,
    uint32_t flags)
{
    command_list_record_memory_op(list,
        (struct deferred_gpu_write) {
            .address = address,
            .value = reference,
            .flags = flags,
            .width = 8,
            .is_wait = true,
            .comparison = comparison,
        });
}

struct d3d12_barrier_group {
    uint32_t type;
    uint32_t count;
    const void *barriers;
};

_Static_assert(sizeof(struct d3d12_barrier_group) == 16,
               "Invalid barrier group layout");

static void PE_MS_ABI command_list_barrier(
    struct xbox_command_list *list,
    uint32_t count,
    const struct d3d12_barrier_group *groups)
{
    log_info(
        "D3D12CommandList::Barrier: "
        "caller=%p list=%p groups=%u",
        __builtin_return_address(0),
        (void *)list,
        count
    );

    if (count && !groups)
        abort();

    for (uint32_t i = 0; i < count; ++i) {
        log_info(
            "Barrier group[%u]: "
            "type=%u count=%u barriers=%p",
            i,
            groups[i].type,
            groups[i].count,
            groups[i].barriers
        );
    }
}

struct d3d12_rect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

static void PE_MS_ABI command_list_clear_render_target_view(
    struct xbox_command_list *list,
    uintptr_t destination,
    const float *color,
    uint32_t rect_count,
    const struct d3d12_rect *rects)
{
    if (!destination || !color)
        abort();

    log_info(
        "D3D12CommandList::ClearRenderTargetView: "
        "caller=%p list=%p rtv=%p "
        "rgba=[%.4f, %.4f, %.4f, %.4f] "
        "rect_count=%u rects=%p (discovery only)",
        __builtin_return_address(0),
        (void *)list,
        (void *)destination,
        color[0],
        color[1],
        color[2],
        color[3],
        rect_count,
        (const void *)rects
    );
}

static uint64_t gpu_timestamp_now(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        abort();

    return (uint64_t)ts.tv_sec * UINT64_C(1000000000)
         + (uint64_t)ts.tv_nsec;
}

static bool execute_gpu_wait(
    const struct deferred_gpu_write *op)
{
    uint64_t value = 0;

    struct iovec local = {
        .iov_base = &value,
        .iov_len = op->width,
    };

    struct iovec remote = {
        .iov_base = (void *)(uintptr_t)op->address,
        .iov_len = op->width,
    };

    if (process_vm_readv(getpid(),
            &local, 1, &remote, 1, 0) !=
            (ssize_t)op->width) {
        log_warn("GPU wait: inaccessible address=0x%llx",
                 (unsigned long long)op->address);
        return false;
    }

    bool satisfied;

    switch (op->comparison) {
    case 1: satisfied = false; break;
    case 2: satisfied = value < op->value; break;
    case 3: satisfied = value == op->value; break;
    case 4: satisfied = value <= op->value; break;
    case 5: satisfied = value > op->value; break;
    case 6: satisfied = value != op->value; break;
    case 7: satisfied = value >= op->value; break;
    case 8: satisfied = true; break;
    default:
        log_warn("GPU wait: unknown comparison=%u",
                 op->comparison);
        return false;
    }

    log_info(
        "GPU wait: address=0x%llx current=0x%llx "
        "reference=0x%llx comparison=%u satisfied=%d",
        (unsigned long long)op->address,
        (unsigned long long)value,
        (unsigned long long)op->value,
        op->comparison,
        satisfied
    );

    return satisfied;
}

static bool execute_gpu_write(
    const struct deferred_gpu_write *write)
{
    if (write->is_wait)
        return execute_gpu_wait(write);

    uint64_t value = write->value;

    if (write->width != 4 && write->width != 8)
        return false;

    if (write->flags == 1 && write->width == 8)
        value = gpu_timestamp_now();
    else if (write->flags != 0)
        return false;

    struct iovec local = {
        .iov_base = &value,
        .iov_len = write->width,
    };

    struct iovec remote = {
        .iov_base = (void *)(uintptr_t)write->address,
        .iov_len = write->width,
    };

    ssize_t result = process_vm_writev(
        getpid(),
        &local, 1,
        &remote, 1,
        0
    );

    if (result != (ssize_t)write->width) {
        log_warn(
            "GPU write failed: address=0x%llx width=%u",
            (unsigned long long)write->address,
            write->width
        );

        return false;
    }

    log_info(
        "GPU write executed: address=0x%llx "
        "value=0x%llx width=%u",
        (unsigned long long)write->address,
        (unsigned long long)value,
        write->width
    );

    return true;
}

static void PE_MS_ABI queue_execute_command_lists_x(
    struct xbox_command_queue *queue,
    uint32_t count,
    struct xbox_command_list *const *lists,
    uint64_t frame_token,
    uint32_t flags)
{
    log_info(
        "D3D12CommandQueue::ExecuteCommandListsX: "
        "caller=%p queue=%p count=%u "
        "token=%llu flags=0x%x",
        __builtin_return_address(0),
        (void *)queue,
        count,
        (unsigned long long)frame_token,
        flags
    );

    if (count && !lists)
        abort();

    for (uint32_t i = 0; i < count; ++i) {
        struct xbox_command_list *list = lists[i];

        if (!list)
            abort();

        log_info(
            "Executing command list: "
            "object=%p type=%u closed=%d writes=%zu",
            (void *)list,
            list->desc.type,
            list->closed,
            list->write_count
        );

        if (!list->closed)
            log_warn("Submitting an open command list");

        for (size_t j = 0; j < list->write_count; ++j) {
            if (!execute_gpu_write(&list->writes[j]))
                abort();
        }
    }

    log_info(
        "D3D12CommandQueue::ExecuteCommandListsX: "
        "submission complete (software)"
    );
}

static int32_t PE_MS_ABI command_list_slot_132(
    struct xbox_command_list *list,
    uint64_t arg1,
    uint64_t arg2,
    uint64_t arg3)
{
    log_info(
        "D3D12CommandListX::Slot132: "
        "caller=%p object=%p "
        "args=[0x%llx, 0x%llx, 0x%llx]",
        __builtin_return_address(0),
        (void *)list,
        (unsigned long long)arg1,
        (unsigned long long)arg2,
        (unsigned long long)arg3
    );

    return S_OK;
}

static int32_t PE_MS_ABI command_list_slot_131(
    struct xbox_command_list *list,
    uint64_t arg1,
    uint64_t arg2,
    uint64_t arg3)
{
    log_info(
        "D3D12CommandListX::Slot131: "
        "caller=%p object=%p "
        "args=[0x%llx, 0x%llx, 0x%llx]",
        __builtin_return_address(0),
        (void *)list,
        (unsigned long long)arg1,
        (unsigned long long)arg2,
        (unsigned long long)arg3
    );

    return S_OK;
}

static uint32_t PE_MS_ABI command_list_get_type(
    struct xbox_command_list *list)
{
    return list->desc.type;
}

static void PE_MS_ABI command_list_ia_set_primitive_topology(
    struct xbox_command_list *list,
    uint32_t topology)
{
    list->primitive_topology = topology;

    log_info(
        "D3D12CommandList::IASetPrimitiveTopology: "
        "caller=%p list=%p topology=%u",
        __builtin_return_address(0),
        (void *)list,
        topology
    );
}

static void PE_MS_ABI command_list_rs_set_shading_rate(
    struct xbox_command_list *list,
    uint32_t rate,
    const uint32_t *combiners)
{
    list->shading_rate = rate;

    list->shading_rate_combiners[0] =
        combiners ? combiners[0] : 0;

    list->shading_rate_combiners[1] =
        combiners ? combiners[1] : 0;

    log_info(
        "D3D12CommandList::RSSetShadingRate: "
        "caller=%p list=%p rate=0x%x "
        "combiners=[%u, %u]",
        __builtin_return_address(0),
        (void *)list,
        rate,
        list->shading_rate_combiners[0],
        list->shading_rate_combiners[1]
    );
}

static void PE_MS_ABI command_list_set_pipeline_state(
    struct xbox_command_list *list,
    void *pipeline_state)
{
    list->pipeline_state = pipeline_state;

    log_info(
        "D3D12CommandList::SetPipelineState: "
        "caller=%p list=%p pipeline=%p",
        __builtin_return_address(0),
        (void *)list,
        pipeline_state
    );
}

static void PE_MS_ABI command_list_set_graphics_root_signature(
    struct xbox_command_list *list,
    struct xbox_root_signature *signature)
{
    list->graphics_root_signature = signature;

    log_info(
        "D3D12CommandList::SetGraphicsRootSignature: "
        "caller=%p list=%p signature=%p",
        __builtin_return_address(0),
        (void *)list,
        (void *)signature
    );
}

static int32_t PE_MS_ABI device_create_command_list_x(
    struct xbox_device *device,
    const struct d3d12_command_list_desc_x *desc,
    struct xbox_command_allocator *allocator,
    void *pipeline_state,
    const uint8_t *iid,
    void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (desc == NULL || allocator == NULL || iid == NULL)
        return E_POINTER;

    log_iid("CreateCommandListX", iid);

    log_info(
        "D3D12Device::CreateCommandListX: "
        "caller=%p type=%u "
        "reserved=[0x%x, 0x%x, 0x%x] "
        "allocator=%p pipeline=%p",
        __builtin_return_address(0),
        desc->type,
        desc->reserved[0],
        desc->reserved[1],
        desc->reserved[2],
        (void *)allocator,
        pipeline_state
    );

    bool is_extended = iid_equal(iid, command_list_x_iid);

    if (!is_extended &&
        !iid_equal(iid, graphics_command_list_iid))
        return E_NOINTERFACE;

    struct xbox_command_list *list =
        (struct xbox_command_list *)
        com_create(
            sizeof(*list),
            is_extended ? "CommandListX" : "GraphicsCommandList",
            iid,
            &device->base,
            false
        );

    if (list == NULL)
        return E_OUTOFMEMORY;

    list->desc = *desc;
    list->allocator = allocator;
    list->pipeline_state = pipeline_state;
    list->closed = false;

    list->base.destroy = command_list_destroy;

    com_add_ref(&allocator->base);

    COM_METHOD(&list->base, 8, command_list_get_type);
    COM_METHOD(&list->base, 9, command_list_close);
    COM_METHOD(&list->base, 20, command_list_ia_set_primitive_topology);
    COM_METHOD(&list->base, 25, command_list_set_pipeline_state);
    COM_METHOD(&list->base, 34, command_list_set_graphics_root_signature);
    COM_METHOD(&list->base, 32, command_list_set_descriptor_heaps);
    COM_METHOD(&list->base, 52, command_list_clear_render_target_view);
    COM_METHOD(&list->base, 71, command_list_write32_bottom_of_pipe_x);
    COM_METHOD(&list->base, 72, command_list_write64_bottom_of_pipe_x);
    COM_METHOD(&list->base, 74, command_list_wait64_x);
    COM_METHOD(&list->base, 126, command_list_rs_set_shading_rate);
    COM_METHOD(&list->base, 139, command_list_reset_x);
    COM_METHOD(&list->base, 146, command_list_barrier);

    // if (is_extended) {
        COM_METHOD(&list->base, 131, command_list_slot_131);
        COM_METHOD(&list->base, 132, command_list_slot_132);
    // }

    *out = list;

    com_log_created(&list->base);

    return S_OK;
}

static int32_t PE_MS_ABI device_set_frame_interval_x(
    struct xbox_device *device,
    void *output,
    uint32_t interval_us,
    uint32_t period,
    uint32_t flags)
{
    log_info(
        "D3D12Device::SetFrameIntervalX: "
        "caller=%p device=%p output=%p "
        "interval_us=%u period=%u flags=0x%x",
        __builtin_return_address(0),
        (void *)device,
        output,
        interval_us,
        period,
        flags
    );

    return S_OK;
}

static int32_t PE_MS_ABI device_schedule_frame_event_x(
    struct xbox_device *device,
    uint32_t type,
    uint32_t offset_us,
    const void *ancillary,
    uint32_t flags)
{
    log_info(
        "D3D12Device::ScheduleFrameEventX: "
        "caller=%p device=%p type=%u "
        "offset_us=%u ancillary=%p flags=0x%x",
        __builtin_return_address(0),
        (void *)device,
        type,
        offset_us,
        ancillary,
        flags
    );

    return S_OK;
}

static _Atomic uint64_t next_frame_token = 1;

static int32_t PE_MS_ABI device_wait_frame_event_x(
    struct xbox_device *device,
    uint32_t event_type,
    uint32_t timeout_ms,
    void *ancillary,
    uint32_t flags,
    uint64_t *token)
{
    (void)device;

    if (!token)
        return E_POINTER;

    *token = atomic_fetch_add_explicit(
        &next_frame_token, 1, memory_order_relaxed
    );

    log_info(
        "D3D12Device::WaitFrameEventX: "
        "type=%u timeout=%u ancillary=%p "
        "flags=0x%x token=%llu (synthetic)",
        event_type,
        timeout_ms,
        ancillary,
        flags,
        (unsigned long long)*token
    );

    return S_OK;
}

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

static uint32_t PE_MS_ABI
device_get_descriptor_handle_increment_size(
    struct xbox_device *device,
    uint32_t type)
{
    uint32_t size = descriptor_increment_size(type);

    log_info(
        "D3D12Device::GetDescriptorHandleIncrementSize: "
        "caller=%p device=%p type=%u size=%u",
        __builtin_return_address(0),
        (void *)device,
        type,
        size
    );

    return size;
}

static const uint8_t resource_iid[16] = {
    0xbe, 0x42, 0x64, 0x69, 0x2e, 0xa7, 0x59, 0x40,
    0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad,
};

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

_Static_assert(sizeof(struct d3d12_resource_desc) == 56,
               "Invalid resource descriptor layout");

_Static_assert(offsetof(struct d3d12_resource_desc, width) == 16,
               "Invalid resource descriptor width offset");

_Static_assert(offsetof(struct d3d12_resource_desc, flags) == 48,
               "Invalid resource descriptor flags offset");

/* Only the first two entries of the exported hook table are used here. */
struct xmem_allocation_hooks {
    void *(PE_MS_ABI *allocate)(size_t size, uint64_t attributes);
    void (PE_MS_ABI *release)(void *address, uint64_t attributes);
};

/*
 * The title dispatches display allocations through allocator 128. Its pool
 * hook handles page class 2 and rounds individual requests to 64 KiB.
 * Other attribute fields have not been established for this resource path.
 */
#define DISPLAY_XMEM_ATTRIBUTES ((UINT64_C(128) << 16) | (UINT64_C(2) << 14))

struct xbox_resource {
    struct com_object base;

    uint64_t gpu_address;
    void *owned_mapping;
    size_t owned_length;
    void (PE_MS_ABI *release_display_memory)(void *, uint64_t);
    struct d3d12_resource_desc desc;
    uint32_t initial_state;
};

static int32_t PE_MS_ABI queue_present_x(
    struct xbox_command_queue *queue,
    uint32_t plane_count,
    const struct xbox_present_plane *planes,
    const void *parameters)
{
    log_info(
        "D3D12CommandQueue::PresentX: "
        "caller=%p queue=%p planes=%u parameters=%p",
        __builtin_return_address(0),
        (void *)queue,
        plane_count,
        (const void *)parameters
    );

    if (plane_count && !planes)
        return E_POINTER;

    for (uint32_t i = 0; i < plane_count; ++i) {
        const struct xbox_present_plane *plane = &planes[i];

        log_info(
            "Present plane[%u]: token=%llu resources=%u "
            "color_space=%d scale_filter=%d flags=0x%x",
            i,
            (unsigned long long)plane->token,
            plane->resource_count,
            plane->color_space,
            plane->scale_filter,
            plane->flags
        );

        if (plane->resource_count && !plane->resources)
            return E_POINTER;

        for (uint32_t j = 0; j < plane->resource_count; ++j) {
            struct xbox_resource *resource = plane->resources[j];

            if (!resource)
                return E_POINTER;

            log_info(
                "Present resource[%u]: object=%p "
                "address=0x%llx size=%llux%u format=%u",
                j,
                (void *)resource,
                (unsigned long long)resource->gpu_address,
                (unsigned long long)resource->desc.width,
                resource->desc.height,
                resource->desc.format
            );
        }

        if (plane->source_rects) {
            const struct d3d12_rect *rect = plane->source_rects;

            log_info(
                "Present source rectangle: [%d,%d,%d,%d]",
                rect->left,
                rect->top,
                rect->right,
                rect->bottom
            );
        }
    }

    return S_OK;
}

static uint64_t PE_MS_ABI resource_get_gpu_virtual_address(
    struct xbox_resource *resource)
{
    log_dbg(
        "D3D12Resource::GetGPUVirtualAddress: "
        "object=%p address=0x%llx",
        (void *)resource,
        (unsigned long long)resource->gpu_address
    );

    return resource->gpu_address;
}

struct d3d12_range {
    size_t begin;
    size_t end;
};

static int32_t PE_MS_ABI resource_map(
    struct xbox_resource *resource,
    uint32_t subresource,
    const struct d3d12_range *range,
    void **out)
{
    if (!out)
        return E_POINTER;

    *out = NULL;

    log_info(
        "D3D12Resource::Map: caller=%p object=%p "
        "subresource=%u address=0x%llx "
        "range=[0x%zx, 0x%zx] has_range=%d",
        __builtin_return_address(0),
        (void *)resource,
        subresource,
        (unsigned long long)resource->gpu_address,
        range ? range->begin : 0,
        range ? range->end : 0,
        range != NULL
    );

    if (subresource != 0)
        return E_NOTIMPL;

    if (!resource->gpu_address)
        return E_INVALIDARG;

    if (range && range->end < range->begin)
        return E_INVALIDARG;

    if (range && resource->owned_length &&
        range->end > resource->owned_length)
        return E_INVALIDARG;

    *out = (void *)(uintptr_t)resource->gpu_address;

    return S_OK;
}

static void PE_MS_ABI resource_unmap(
    struct xbox_resource *resource,
    uint32_t subresource,
    const struct d3d12_range *range)
{
    log_info(
        "D3D12Resource::Unmap: caller=%p object=%p "
        "subresource=%u range=[0x%zx, 0x%zx] "
        "has_range=%d",
        __builtin_return_address(0),
        (void *)resource,
        subresource,
        range ? range->begin : 0,
        range ? range->end : 0,
        range != NULL
    );
}

static struct d3d12_resource_desc *PE_MS_ABI resource_get_desc(
    struct d3d12_resource_desc *out,
    struct xbox_resource *resource)
{
    *out = resource->desc;

    return out;
}

static int32_t create_resource(struct xbox_device *device, uint64_t address, const struct d3d12_resource_desc *desc, uint32_t initial_state, const uint8_t *iid, void **out)
{
    if (!iid_equal(iid, resource_iid))
        return E_NOINTERFACE;

    struct xbox_resource *resource =
        (struct xbox_resource *)
        com_create(
            sizeof(*resource),
            "Resource",
            resource_iid,
            &device->base,
            true
        );

    if (resource == NULL)
        return E_OUTOFMEMORY;

    resource->gpu_address = address;
    resource->desc = *desc;
    resource->initial_state = initial_state;

    COM_METHOD(&resource->base, 8, resource_map);
    COM_METHOD(&resource->base, 9, resource_unmap);
    COM_METHOD(&resource->base, 10, resource_get_desc);
    COM_METHOD(&resource->base, 11, resource_get_gpu_virtual_address);

    *out = resource;

    com_log_created(&resource->base);

    return S_OK;
}

static int32_t PE_MS_ABI device_create_placed_resource_x(
    struct xbox_device *device,
    uint64_t address,
    const struct d3d12_resource_desc *desc,
    uint32_t initial_state,
    const void *clear_value,
    const uint8_t *iid,
    void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (desc == NULL || iid == NULL)
        return E_POINTER;

    log_iid("CreatePlacedResourceX", iid);

    log_info(
        "D3D12Device::CreatePlacedResourceX: "
        "caller=%p address=0x%llx state=0x%x clear=%p",
        __builtin_return_address(0),
        (unsigned long long)address,
        initial_state,
        clear_value
    );

    log_info(
        "ResourceDesc: dimension=%u alignment=0x%llx "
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
        desc->reserved
    );

    return create_resource(device, address, desc, initial_state, iid, out);
}

static const uint8_t descriptor_heap_iid[16] = {
    0x1d, 0x47, 0xfb, 0x8e, 0x6c, 0x61, 0x49, 0x4f,
    0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51,
};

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

_Static_assert(offsetof(struct d3d12_descriptor_heap_desc,
                       backing_address) == 0x10,
               "Invalid descriptor backing address offset");

struct xbox_descriptor_heap {
    struct com_object base;

    struct d3d12_descriptor_heap_desc desc;

    uint32_t increment_size;

    void *memory;
    size_t memory_size;
    bool owns_memory;
};

static void descriptor_heap_destroy(struct com_object *object)
{
    struct xbox_descriptor_heap *heap =
        (struct xbox_descriptor_heap *)object;

    if (heap->owns_memory && heap->memory != NULL)
        munmap(heap->memory, heap->memory_size);
}

static uint64_t PE_MS_ABI
descriptor_heap_get_cpu_start(
    struct xbox_descriptor_heap *heap)
{
    log_dbg(
        "DescriptorHeap::GetCPUDescriptorHandleForHeapStart: "
        "object=%p address=%p",
        (void *)heap,
        heap->memory
    );

    return (uintptr_t)heap->memory;
}

static uint64_t PE_MS_ABI
descriptor_heap_get_gpu_start(
    struct xbox_descriptor_heap *heap)
{
    uint64_t address = 0;

    if (heap->desc.flags & 1)
        address = (uintptr_t)heap->memory;

    log_dbg(
        "DescriptorHeap::GetGPUDescriptorHandleForHeapStart: "
        "object=%p address=0x%llx",
        (void *)heap,
        (unsigned long long)address
    );

    return address;
}

static int32_t PE_MS_ABI device_create_descriptor_heap(
    struct xbox_device *device,
    const struct d3d12_descriptor_heap_desc *desc,
    const uint8_t *iid,
    void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (desc == NULL || iid == NULL)
        return E_POINTER;

    log_iid("CreateDescriptorHeap", iid);

    log_info(
        "D3D12Device::CreateDescriptorHeap: "
        "caller=%p type=%u count=%u "
        "flags=0x%x node_mask=0x%x",
        __builtin_return_address(0),
        desc->type,
        desc->num_descriptors,
        desc->flags,
        desc->node_mask
    );

    if (!iid_equal(iid, descriptor_heap_iid))
        return E_NOINTERFACE;

    uint32_t increment =
        descriptor_increment_size(desc->type);

    if (!increment || !desc->num_descriptors ||
        desc->num_descriptors > SIZE_MAX / increment)
        return E_INVALIDARG;

    struct xbox_descriptor_heap *heap =
        (struct xbox_descriptor_heap *)
        com_create(
            sizeof(*heap),
            "DescriptorHeap",
            descriptor_heap_iid,
            &device->base,
            true
        );

    if (heap == NULL)
        return E_OUTOFMEMORY;

    heap->desc = *desc;
    heap->increment_size = increment;
    heap->memory_size =
        (size_t)desc->num_descriptors * increment;

    log_info(
        "DescriptorHeap backing validation: "
        "flags=0x%x address=%p "
        "provided_size=0x%llx required_size=0x%zx",
        desc->flags,
        desc->backing_address,
        (unsigned long long)desc->backing_size,
        heap->memory_size
    );

   if (desc->backing_address != NULL && desc->backing_size != 0) {
        if (desc->backing_size < heap->memory_size) {
            com_release(&heap->base);
            return E_INVALIDARG;
        }

        heap->memory = desc->backing_address;
        heap->owns_memory = false;
    } else {
        heap->desc.backing_address = NULL;
        heap->desc.backing_size = 0;

        heap->memory = mmap(
            NULL,
            heap->memory_size,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
            -1,
            0
        );

        if (heap->memory == MAP_FAILED) {
            heap->memory = NULL;
            com_release(&heap->base);
            return E_OUTOFMEMORY;
        }

        heap->owns_memory = true;
    }

    heap->base.destroy = descriptor_heap_destroy;

    COM_METHOD(&heap->base, 9, descriptor_heap_get_cpu_start);
    COM_METHOD(&heap->base, 10, descriptor_heap_get_gpu_start);

    *out = heap;

    log_info(
        "DescriptorHeap backing: address=%p "
        "size=0x%zx requested=%p requested_size=0x%llx "
        "owns_memory=%d",
        heap->memory,
        heap->memory_size,
        desc->backing_address,
        (unsigned long long)desc->backing_size,
        heap->owns_memory
    );

    com_log_created(&heap->base);

    return S_OK;
}

struct d3d12_srv_desc {
    uint32_t format;
    uint32_t dimension;
    uint32_t component_mapping;
    uint32_t padding;

    uint64_t data[3];
};

_Static_assert(sizeof(struct d3d12_srv_desc) == 40,
               "Invalid SRV descriptor layout");

static void PE_MS_ABI device_create_shader_resource_view(
    struct xbox_device *device,
    struct xbox_resource *resource,
    const struct d3d12_srv_desc *desc,
    uint64_t destination)
{
    log_info(
        "D3D12Device::CreateShaderResourceView: "
        "caller=%p device=%p resource=%p destination=0x%llx",
        __builtin_return_address(0),
        (void *)device,
        (void *)resource,
        (unsigned long long)destination
    );

    if (desc != NULL) {
        log_info(
            "SRVDesc: format=%u dimension=%u "
            "mapping=0x%x data=[0x%llx, 0x%llx, 0x%llx]",
            desc->format,
            desc->dimension,
            desc->component_mapping,
            (unsigned long long)desc->data[0],
            (unsigned long long)desc->data[1],
            (unsigned long long)desc->data[2]
        );
    }

    if (!destination)
        return;

    if (resource == NULL && desc != NULL) {
        /* Provisional null descriptor representation. */
        memset((void *)(uintptr_t)destination, 0, 32);
        return;
    }

    log_warn("Non-null SRV encoding not implemented");
}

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
    uint64_t reserved;
};

_Static_assert(sizeof(struct software_rtv) == 32, "RTV must fit the type-2 descriptor increment");

static void PE_MS_ABI device_create_render_target_view(struct xbox_device *device, struct xbox_resource *resource, const uint32_t *desc, uintptr_t destination)
{
    (void)device;
    if (destination == 0 || desc == NULL || resource == NULL || desc[1] != 4) {
        log_warn("CreateRenderTargetView: unsupported view, destination=%p", (void *)destination);
        return;
    }

    struct software_rtv view = {
        .resource_address = resource->gpu_address,
        .format = desc[0],
        .dimension = desc[1],
        .mip = desc[2],
        .plane = desc[3],
    };

    memcpy((void *)destination, &view, sizeof(view));
    log_dbg("CreateRenderTargetView: format=%u mip=%u plane=%u destination=%p (software)", view.format, view.mip, view.plane, (void *)destination);
}

struct d3d12_dsv_desc {
    uint32_t format;
    uint32_t dimension;
    uint32_t flags;
    uint32_t data[3];
};

_Static_assert(sizeof(struct d3d12_dsv_desc) == 24,
               "Invalid DSV descriptor layout");

struct software_dsv {
    uint64_t resource_address;
    uint32_t format;
    uint32_t dimension;
    uint32_t flags;
    uint32_t data[3];
};

_Static_assert(sizeof(struct software_dsv) == 32,
               "Invalid software DSV size");

static void PE_MS_ABI device_create_depth_stencil_view(
    struct xbox_device *device,
    struct xbox_resource *resource,
    const struct d3d12_dsv_desc *desc,
    uintptr_t destination)
{
    (void)device;

    if (!destination || !resource || !desc) {
        log_warn(
            "CreateDepthStencilView: unsupported arguments"
        );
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
        log_warn(
            "CreateDepthStencilView: unsupported dimension=%u",
            desc->dimension
        );
        return;
    }

    memcpy((void *)destination, &view, sizeof(view));

    log_info(
        "D3D12Device::CreateDepthStencilView: "
        "caller=%p resource=%p address=0x%llx "
        "format=%u dimension=%u flags=0x%x "
        "destination=%p (software)",
        __builtin_return_address(0),
        (void *)resource,
        (unsigned long long)view.resource_address,
        view.format,
        view.dimension,
        view.flags,
        (void *)destination
    );
}

struct d3d12_uav_desc {
    uint32_t format;
    uint32_t dimension;

    uint64_t data[4];
};

_Static_assert(sizeof(struct d3d12_uav_desc) == 40,
               "Invalid UAV descriptor layout");

static void PE_MS_ABI device_create_unordered_access_view(
    struct xbox_device *device,
    struct xbox_resource *resource,
    struct xbox_resource *counter_resource,
    const struct d3d12_uav_desc *desc,
    uint64_t destination)
{
    log_info(
        "D3D12Device::CreateUnorderedAccessView: "
        "caller=%p device=%p resource=%p "
        "counter=%p destination=0x%llx",
        __builtin_return_address(0),
        (void *)device,
        (void *)resource,
        (void *)counter_resource,
        (unsigned long long)destination
    );

    if (desc != NULL) {
        log_info(
            "UAVDesc: format=%u dimension=%u",
            desc->format,
            desc->dimension
        );
    }

    if (!destination)
        return;

    if (resource == NULL &&
        counter_resource == NULL &&
        desc != NULL) {
        /* Provisional null UAV representation. */
        memset((void *)(uintptr_t)destination, 0, 32);
        return;
    }

    log_warn("Non-null UAV encoding not implemented");
}

static void PE_MS_ABI device_create_raw_srv_x(
    struct xbox_device *device,
    const void *resource_desc,
    const void *view_desc,
    uint64_t destination)
{
    log_info(
        "D3D12Device::CreateRawSRVX: "
        "caller=%p device=%p resource_desc=%p "
        "view_desc=%p destination=0x%llx",
        __builtin_return_address(0),
        (void *)device,
        resource_desc,
        view_desc,
        (unsigned long long)destination
    );

    if (resource_desc != NULL) {
        uint32_t words[4];
        memcpy(words, resource_desc, sizeof(words));

        log_info(
            "RawSRVX resource: "
            "%08x %08x %08x %08x",
            words[0], words[1],
            words[2], words[3]
        );
    }

    if (view_desc != NULL) {
        uint32_t words[4];
        memcpy(words, view_desc, sizeof(words));

        log_info(
            "RawSRVX view: "
            "%08x %08x %08x %08x",
            words[0], words[1],
            words[2], words[3]
        );
    }

    if (destination != 0)
        memset((void *)(uintptr_t)destination, 0, 32);
}

struct d3d12_resource_allocation_info {
    uint64_t size;
    uint64_t alignment;
};

struct d3d12_format_block {
    uint32_t width;
    uint32_t height;
    uint32_t bytes;
};

static bool format_block_info(uint32_t format,
                              struct d3d12_format_block *block)
{
    if (format >= 1 && format <= 4)
        *block = (struct d3d12_format_block){1, 1, 16};
    else if (format >= 5 && format <= 8)
        *block = (struct d3d12_format_block){1, 1, 12};
    else if (format >= 9 && format <= 22)
        *block = (struct d3d12_format_block){1, 1, 8};
    else if ((format >= 23 && format <= 47) || format == 67 ||
             (format >= 87 && format <= 93) || format == 100 || format == 101)
        *block = (struct d3d12_format_block){1, 1, 4};
    else if ((format >= 48 && format <= 52) ||
             (format >= 53 && format <= 59) ||
             format == 85 || format == 86 ||
             (format >= 114 && format <= 115))
        *block = (struct d3d12_format_block){1, 1, 2};
    else if ((format >= 60 && format <= 65) ||
             (format >= 111 && format <= 113))
        *block = (struct d3d12_format_block){1, 1, 1};
    else if (format == 66)
        *block = (struct d3d12_format_block){8, 1, 1};
    else if (format == 68 || format == 69 || format == 107)
        *block = (struct d3d12_format_block){2, 1, 4};
    else if (format == 102)
        *block = (struct d3d12_format_block){1, 1, 8};
    else if (format == 108 || format == 109)
        *block = (struct d3d12_format_block){2, 1, 8};
    else if ((format >= 70 && format <= 72) ||
             (format >= 79 && format <= 81))
        *block = (struct d3d12_format_block){4, 4, 8};
    else if ((format >= 73 && format <= 78) ||
             (format >= 82 && format <= 84) || (format >= 94 && format <= 99))
        *block = (struct d3d12_format_block){4, 4, 16};
    else
        return false;

    return true;
}

static bool multiply_u64(uint64_t *value, uint64_t factor)
{
    if (factor != 0 && *value > UINT64_MAX / factor)
        return false;

    *value *= factor;
    return true;
}

static bool add_u64(uint64_t *value, uint64_t amount)
{
    if (*value > UINT64_MAX - amount)
        return false;

    *value += amount;
    return true;
}

static bool align_up_u64(uint64_t value, uint64_t alignment,
                         uint64_t *result)
{
    uint64_t remainder = value % alignment;

    if (remainder != 0 && value > UINT64_MAX - (alignment - remainder))
        return false;

    *result = remainder == 0 ? value : value + alignment - remainder;
    return true;
}

static bool resource_allocation_alignment(
    const struct d3d12_resource_desc *desc,
    uint64_t *alignment)
{
    if (desc->alignment == 0) {
        *alignment = desc->sample_count > 1 ? 0x400000 : 0x10000;
        return true;
    }

    if (desc->alignment != 0x1000 && desc->alignment != 0x10000 &&
        desc->alignment != 0x400000)
        return false;

    *alignment = desc->alignment;
    return true;
}

static bool resource_estimated_size(const struct d3d12_resource_desc *desc,
                                    uint64_t *size)
{
    if (desc->dimension == 1) {
        *size = desc->width;
        return desc->width != 0;
    }

    if (desc->dimension < 2 || desc->dimension > 4 || desc->width == 0 ||
        desc->height == 0 || desc->depth_or_array_size == 0 ||
        desc->sample_count == 0)
        return false;

    struct d3d12_format_block block;

    if (!format_block_info(desc->format, &block))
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

        if (!multiply_u64(&level_size, blocks_y) ||
            !multiply_u64(&level_size, depth) ||
            !multiply_u64(&level_size, array_size) ||
            !multiply_u64(&level_size, block.bytes) ||
            !multiply_u64(&level_size, desc->sample_count) ||
            !add_u64(&total, level_size))
            return false;

        if (width > 1)
            width >>= 1;

        if (height > 1)
            height >>= 1;

        if (depth > 1)
            depth >>= 1;
    }

    *size = total;
    return total != 0;
}

/*
 * This supplies deterministic allocation estimates for the discovery
 * runtime. Real GetResourceAllocationInfo results depend on the Xbox GPU's
 * tiling and compression rules, so this does not claim hardware accuracy.
 */
static struct d3d12_resource_allocation_info *PE_MS_ABI
device_get_resource_allocation_info(
    struct d3d12_resource_allocation_info *out,
    struct xbox_device *device,
    uint32_t visible_mask,
    uint32_t count,
    const struct d3d12_resource_desc *descs)
{
    (void)device;
    (void)visible_mask;

    if (out == NULL)
        return NULL;

    out->size = UINT64_MAX;
    out->alignment = 0;

    if (count == 0 || descs == NULL)
        return out;

    uint64_t total_size = 0;
    uint64_t max_alignment = 0;

    for (uint32_t index = 0; index < count; ++index) {
        uint64_t allocation_size;
        uint64_t alignment;
        uint64_t aligned_total;

        if (!resource_allocation_alignment(&descs[index], &alignment) ||
            !resource_estimated_size(&descs[index], &allocation_size) ||
            !align_up_u64(total_size, alignment, &aligned_total) ||
            !align_up_u64(allocation_size, alignment, &allocation_size) ||
            !add_u64(&aligned_total, allocation_size))
            return out;

        total_size = aligned_total;

        if (alignment > max_alignment)
            max_alignment = alignment;
    }

    if (!align_up_u64(total_size, max_alignment, &out->size))
        return out;

    out->alignment = max_alignment;

    log_dbg(
        "D3D12Device::GetResourceAllocationInfo: "
        "count=%u size=0x%llx alignment=0x%llx estimated",
        count,
        (unsigned long long)out->size,
        (unsigned long long)out->alignment
    );

    return out;
}

struct d3d12_resource_allocation_info1 {
    uint64_t offset;
    uint64_t alignment;
    uint64_t size;
};

_Static_assert(
    sizeof(struct d3d12_resource_allocation_info1) == 24,
    "Invalid allocation details layout"
);

static struct d3d12_resource_allocation_info *PE_MS_ABI
device_get_resource_allocation_info_2(
    struct d3d12_resource_allocation_info *out,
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

        log_warn(
            "GetResourceAllocationInfo2: "
            "unsupported count=%u",
            count
        );

        return out;
    }

    device_get_resource_allocation_info(
        out, device, visible_mask, count, descs
    );

    if (details && out->size != UINT64_MAX) {
        details[0].offset = 0;
        details[0].alignment = out->alignment;
        details[0].size = out->size;
    }

    log_dbg(
        "D3D12Device::GetResourceAllocationInfo2: "
        "caller=%p count=%u size=0x%llx "
        "alignment=0x%llx estimated",
        __builtin_return_address(0),
        count,
        (unsigned long long)out->size,
        (unsigned long long)out->alignment
    );

    return out;
}

static void committed_resource_destroy(struct com_object *object)
{
    struct xbox_resource *resource = (struct xbox_resource *)object;

    if (resource->release_display_memory != NULL)
        resource->release_display_memory(resource->owned_mapping, DISPLAY_XMEM_ATTRIBUTES);
    else
        munmap(resource->owned_mapping, resource->owned_length);
}

static int32_t create_committed_storage(struct xbox_device *device, const struct d3d12_resource_desc *desc, uint32_t state, const uint8_t *iid, void **out, bool display)
{
    struct d3d12_resource_allocation_info info;

    device_get_resource_allocation_info(&info, device, 1, 1, desc);
    if (info.size == UINT64_MAX || info.size > SIZE_MAX - info.alignment)
        return E_INVALIDARG;

    const struct xmem_allocation_hooks *hooks = display ? host_guest_export("__XMemAllocationHooks__", sizeof(*hooks)) : NULL;
    void *mapping;
    uintptr_t address;
    size_t length = 0;

    if (hooks != NULL) {
        if (hooks->allocate == NULL || hooks->release == NULL || info.alignment > 65536)
            return E_NOTIMPL;

        mapping = hooks->allocate(info.size, DISPLAY_XMEM_ATTRIBUTES);
        if (mapping == NULL)
            return E_OUTOFMEMORY;

        address = (uintptr_t)mapping;
    } else {
        length = info.size + info.alignment - 1;
        mapping = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED)
            return E_OUTOFMEMORY;

        address = ((uintptr_t)mapping + info.alignment - 1) & ~(info.alignment - 1);
    }

    int32_t result = (address % info.alignment == 0) ? create_resource(device, address, desc, state, iid, out) : E_OUTOFMEMORY;

    if (result != S_OK) {
        if (hooks != NULL)
            hooks->release(mapping, DISPLAY_XMEM_ATTRIBUTES);
        else
            munmap(mapping, length);

        return result;
    }

    struct xbox_resource *resource = *out;

    resource->owned_mapping = mapping;
    resource->owned_length = length;
    resource->release_display_memory = hooks != NULL ? hooks->release : NULL;
    resource->base.destroy = committed_resource_destroy;
    log_info("D3D12 committed resource %p, format %u, %llu estimated bytes, backing %p (%s)", *out, desc->format, (unsigned long long)info.size, (void *)address, hooks != NULL ? "title hook" : "host mapping");
    return S_OK;
}

/* Standard device slot 27 is used for the CPU-readable query result buffer. */
static int32_t PE_MS_ABI device_create_committed_resource(struct xbox_device *device, const struct d3d12_heap_properties *heap, uint32_t flags, const struct d3d12_resource_desc *desc, uint32_t state, const void *clear_value, const uint8_t *iid, void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;
    if (heap == NULL || desc == NULL || iid == NULL)
        return E_POINTER;

    if (!iid_equal(iid, resource_iid))
        return E_NOINTERFACE;

    if (heap->type != 3 || flags != 0 || desc->dimension != 1 || desc->height != 1 || desc->depth_or_array_size != 1 || desc->mip_levels != 1 ||
        desc->layout != 1 || desc->format != 0 || desc->sample_count != 1 || desc->sample_quality != 0 || desc->flags != 0 || state != 0x400 || clear_value != NULL) {
        log_warn("Unsupported committed resource: heap %u flags %#x dimension %u state %#x", heap->type, flags, desc->dimension, state);
        return E_NOTIMPL;
    }

    return create_committed_storage(device, desc, state, iid, out, false);
}

/*
 * Slot 127 supplies three extension arguments between the optimized clear
 * value and the IID. Only their zero forms have been observed. The clear
 * value is an optimization hint. Creating a resource does not clear it.
 */
static int32_t PE_MS_ABI device_create_committed_resource_x(struct xbox_device *device, const struct d3d12_heap_properties *heap, uint32_t heap_flags, const struct d3d12_resource_desc *desc, uint32_t state, const void *clear_value, uintptr_t ext1, uint32_t ext2, uintptr_t ext3, const uint8_t *iid, void **out)
{
    (void)clear_value;
    if (out == NULL)
        return E_POINTER;

    *out = NULL;
    if (heap == NULL || desc == NULL || iid == NULL)
        return E_POINTER;

    if (!iid_equal(iid, resource_iid))
        return E_NOINTERFACE;

    if (heap->type != 1 || heap_flags != 8 || ext1 != 0 || ext2 != 0 || ext3 != 0) {
        log_warn("Device slot 127: unsupported heap type %u flags %#x or extension arguments", heap->type, heap_flags);
        return E_NOTIMPL;
    }

    return create_committed_storage(device, desc, state, iid, out, true);
}

static void PE_MS_ABI device_create_sampler_x(
    struct xbox_device *device,
    const void *desc,
    uintptr_t destination)
{
    log_info(
        "D3D12Device::CreateSamplerX: "
        "caller=%p device=%p desc=%p destination=%p",
        __builtin_return_address(0),
        (void *)device,
        desc,
        (void *)destination
    );

    if (desc == NULL || destination == 0)
        return;

    uint32_t words[21];
    memcpy(words, desc, sizeof(words));

    log_dbg(
        "SamplerX filters: mag=%u min=%u z=%u mip=%u",
        words[1], words[2], words[3], words[4]
    );

    log_dbg(
        "SamplerX fields: [%u, %u, %u]",
        words[6], words[7], words[8]
    );

    log_dbg(
        "SamplerX border: [%08x, %08x, %08x, %08x]",
        words[17], words[18], words[19], words[20]
    );

    /*
     * Discovery-only placeholder.
     * Not a valid Scarlett hardware sampler descriptor.
     */
    memset((void *)destination, 0, 16);
}

static void PE_MS_ABI device_copy_descriptors_simple(
    struct xbox_device *device,
    uint32_t count,
    uintptr_t destination,
    uintptr_t source,
    uint32_t type)
{
    uint32_t increment = descriptor_increment_size(type);

    log_dbg(
        "D3D12Device::CopyDescriptorsSimple: "
        "caller=%p device=%p count=%u "
        "destination=%p source=%p type=%u stride=%u",
        __builtin_return_address(0),
        (void *)device,
        count,
        (void *)destination,
        (void *)source,
        type,
        increment
    );

    if (!count || !increment || !destination || !source)
        return;

    if (count > SIZE_MAX / increment)
        return;

    memmove(
        (void *)destination,
        (const void *)source,
        (size_t)count * increment
    );
}

static int32_t PE_MS_ABI device_register_page_pool_x(
    struct xbox_device *device,
    uint64_t address,
    uint32_t page_count,
    void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!address || !page_count || (address & 0xffff))
        return E_INVALIDARG;

    struct xbox_page_pool *pool = &device->page_pool;

    if (pool->page_count != 0 &&
        (pool->address != address ||
         pool->page_count != page_count)) {
        log_warn("RegisterPagePoolX: multiple pools not supported");
        return E_NOTIMPL;
    }

    pool->address = address;
    pool->page_count = page_count;

    *out = pool;

    log_info(
        "D3D12Device::RegisterPagePoolX: "
        "caller=%p device=%p address=0x%llx "
        "pages=%u size=0x%llx handle=%p",
        __builtin_return_address(0),
        (void *)device,
        (unsigned long long)address,
        page_count,
        (unsigned long long)page_count * 0x10000ull,
        *out
    );

    return S_OK;
}

struct pipeline_state_stream_desc {
    size_t size;
    const void *stream;
};

struct xbox_pipeline_state {
    struct com_object base;
    size_t stream_size;
};

struct derived_pipeline_record {
    uint32_t type;
    uint8_t data[0x148];
};

_Static_assert(sizeof(struct derived_pipeline_record) == 0x14c,
               "Invalid derived pipeline record layout");

struct xbox_derived_pipeline_state {
    struct xbox_pipeline_state pipeline;
    struct xbox_pipeline_state *original;
    uint32_t record_count;
    struct derived_pipeline_record records[];
};

static int32_t PE_MS_ABI device_create_pipeline_state_x(
    struct xbox_device *device,
    const struct pipeline_state_stream_desc *desc,
    const uint8_t *iid,
    void **out)
{
    static const uint8_t pipeline_iid[16] = {
        0xf3, 0x30, 0x5a, 0x76, 0x24, 0xf6, 0x6f, 0x4c,
        0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45,
    };

    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (desc == NULL || iid == NULL)
        return E_POINTER;

    if (!iid_equal(iid, pipeline_iid))
        return E_NOINTERFACE;

    if (desc->size == 0 || desc->stream == NULL)
        return E_INVALIDARG;

    struct xbox_pipeline_state *pipeline =
        (struct xbox_pipeline_state *)
        com_create(
            sizeof(*pipeline),
            "PipelineState",
            pipeline_iid,
            &device->base,
            true
        );

    if (pipeline == NULL)
        return E_OUTOFMEMORY;

    pipeline->stream_size = desc->size;

    *out = pipeline;

    log_info(
        "CreatePipelineStateX: caller=%p "
        "stream=%p size=0x%zx (discovery only)",
        __builtin_return_address(0),
        desc->stream,
        desc->size
    );

    com_log_created(&pipeline->base);

    return S_OK;
}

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

struct xbox_compute_pipeline_state {
    struct xbox_pipeline_state pipeline;
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[4];
    uint8_t bytes[];
};

static void compute_pipeline_destroy(struct com_object *object)
{
    struct xbox_compute_pipeline_state *pipeline =
        (struct xbox_compute_pipeline_state *)object;

    if (pipeline->root_signature)
        com_release(&pipeline->root_signature->base);
}

static int32_t PE_MS_ABI device_deserialize_compute_pipeline_state_x(
    struct xbox_device *device,
    const struct compute_pipeline_desc_x *desc,
    const uint8_t *iid,
    void **out)
{
    static const uint8_t expected_iid[16] = {
        0xf3, 0x30, 0x5a, 0x76,
        0x24, 0xf6, 0x6f, 0x4c,
        0xa8, 0x28, 0xac, 0xe9,
        0x48, 0x62, 0x24, 0x45,
    };

    if (!out)
        return E_POINTER;

    *out = NULL;

    if (!desc || !iid)
        return E_POINTER;

    if (!iid_equal(iid, expected_iid))
        return E_NOINTERFACE;

    if (!desc->parts[2].data || !desc->parts[2].size)
        return (int32_t)0x80070057u;

    size_t size = sizeof(struct xbox_compute_pipeline_state);

    for (size_t i = 0; i < 4; ++i) {
        if (desc->parts[i].size && !desc->parts[i].data)
            return E_POINTER;

        if (desc->parts[i].size > SIZE_MAX - size)
            return E_OUTOFMEMORY;

        size += desc->parts[i].size;
    }

    struct xbox_compute_pipeline_state *pipeline =
        (struct xbox_compute_pipeline_state *)
        com_create(
            size,
            "ComputePipelineStateX",
            expected_iid,
            &device->base,
            true
        );

    if (!pipeline)
        return E_OUTOFMEMORY;

    pipeline->pipeline.base.destroy = compute_pipeline_destroy;
    pipeline->root_signature = desc->root_signature;

    if (pipeline->root_signature)
        com_add_ref(&pipeline->root_signature->base);

    uint8_t *cursor = pipeline->bytes;

    for (size_t i = 0; i < 4; ++i) {
        size_t length = desc->parts[i].size;

        pipeline->parts[i].data = length ? cursor : NULL;
        pipeline->parts[i].size = length;

        if (length) {
            memcpy(cursor, desc->parts[i].data, length);
            cursor += length;
        }
    }

    log_info(
        "D3D12Device::DeserializeComputePipelineStateX: "
        "caller=%p object=%p root=%p "
        "kind0=%zu kind1=%zu kind6=%zu kind7=%zu "
        "(discovery only)",
        __builtin_return_address(0),
        (void *)pipeline,
        (void *)pipeline->root_signature,
        pipeline->parts[0].size,
        pipeline->parts[1].size,
        pipeline->parts[2].size,
        pipeline->parts[3].size
    );

    com_log_created(&pipeline->pipeline.base);

    *out = pipeline;

    return S_OK;
}

static void derived_pipeline_destroy(struct com_object *object)
{
    struct xbox_derived_pipeline_state *pipeline =
        (struct xbox_derived_pipeline_state *)object;

    if (pipeline->original)
        com_release(&pipeline->original->base);
}

static int32_t PE_MS_ABI device_create_derived_pipeline_state_x(
    struct xbox_device *device,
    struct xbox_pipeline_state *original,
    uint32_t count,
    const struct derived_pipeline_record *records,
    const uint8_t *iid,
    void **out)
{
    static const uint8_t expected_iid[16] = {
        0xf3, 0x30, 0x5a, 0x76,
        0x24, 0xf6, 0x6f, 0x4c,
        0xa8, 0x28, 0xac, 0xe9,
        0x48, 0x62, 0x24, 0x45,
    };

    if (!out)
        return E_POINTER;

    *out = NULL;

    if (!original || (count && !records))
        return E_INVALIDARG;

    if (!iid || !iid_equal(iid, expected_iid))
        return E_NOINTERFACE;

    size_t records_size;

    if (__builtin_mul_overflow(
            (size_t)count,
            sizeof(*records),
            &records_size))
        return E_OUTOFMEMORY;

    size_t size;

    if (__builtin_add_overflow(
            sizeof(struct xbox_derived_pipeline_state),
            records_size,
            &size))
        return E_OUTOFMEMORY;

    struct xbox_derived_pipeline_state *pipeline =
        (struct xbox_derived_pipeline_state *)com_create(
            size,
            "DerivedPipelineStateX",
            expected_iid,
            &device->base,
            true
        );

    if (!pipeline)
        return E_OUTOFMEMORY;

    pipeline->pipeline.base.destroy = derived_pipeline_destroy;

    pipeline->original = original;
    pipeline->record_count = count;

    com_add_ref(&original->base);

    if (records_size)
        memcpy(pipeline->records, records, records_size);

    log_info(
        "D3D12Device::CreateDerivedPipelineStateX: "
        "caller=%p object=%p original=%p "
        "records=%u bytes=%zu (discovery only)",
        __builtin_return_address(0),
        (void *)pipeline,
        (void *)original,
        count,
        records_size
    );

    for (uint32_t i = 0; i < count; ++i) {
        log_info(
            "Derived pipeline record[%u]: type=%u",
            i,
            pipeline->records[i].type
        );
    }

    com_log_created(&pipeline->pipeline.base);

    *out = pipeline;

    return S_OK;
}

struct graphics_pipeline_desc_x {
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[6];
};

_Static_assert(sizeof(struct graphics_pipeline_desc_x) == 104,
               "Invalid graphics pipeline descriptor size");

_Static_assert(offsetof(struct graphics_pipeline_desc_x, parts[5]) == 0x58,
               "Invalid graphics pipeline descriptor layout");

struct xbox_graphics_pipeline_state {
    struct xbox_pipeline_state pipeline;
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[6];
    uint8_t bytes[];
};

static void graphics_pipeline_destroy(struct com_object *object)
{
    struct xbox_graphics_pipeline_state *pipeline =
        (struct xbox_graphics_pipeline_state *)object;

    if (pipeline->root_signature)
        com_release(&pipeline->root_signature->base);
}

static int32_t PE_MS_ABI device_deserialize_graphics_pipeline_state_x(
    struct xbox_device *device,
    const struct graphics_pipeline_desc_x *desc,
    const uint8_t *iid,
    void **out)
{
    static const uint8_t expected_iid[16] = {
        0xf3, 0x30, 0x5a, 0x76,
        0x24, 0xf6, 0x6f, 0x4c,
        0xa8, 0x28, 0xac, 0xe9,
        0x48, 0x62, 0x24, 0x45,
    };

    if (!out)
        return E_POINTER;

    *out = NULL;

    if (!desc || !iid)
        return E_POINTER;

    if (!iid_equal(iid, expected_iid))
        return E_NOINTERFACE;

    size_t size = sizeof(struct xbox_graphics_pipeline_state);

    for (size_t i = 0; i < 6; ++i) {
        if (desc->parts[i].size && !desc->parts[i].data)
            return E_POINTER;

        if (desc->parts[i].size > SIZE_MAX - size)
            return E_OUTOFMEMORY;

        size += desc->parts[i].size;
    }

    struct xbox_graphics_pipeline_state *pipeline =
        (struct xbox_graphics_pipeline_state *)
        com_create(
            size,
            "GraphicsPipelineStateX",
            expected_iid,
            &device->base,
            true
        );

    if (!pipeline)
        return E_OUTOFMEMORY;

    pipeline->pipeline.base.destroy = graphics_pipeline_destroy;
    pipeline->root_signature = desc->root_signature;

    if (pipeline->root_signature)
        com_add_ref(&pipeline->root_signature->base);

    uint8_t *cursor = pipeline->bytes;

    for (size_t i = 0; i < 6; ++i) {
        size_t length = desc->parts[i].size;

        pipeline->parts[i].data = length ? cursor : NULL;
        pipeline->parts[i].size = length;

        if (length) {
            memcpy(cursor, desc->parts[i].data, length);
            cursor += length;
        }
    }

    log_info(
        "D3D12Device::DeserializeGraphicsPipelineStateX: "
        "caller=%p object=%p root=%p "
        "sizes=[%zu, %zu, %zu, %zu, %zu, %zu] "
        "(discovery only)",
        __builtin_return_address(0),
        (void *)pipeline,
        (void *)pipeline->root_signature,
        pipeline->parts[0].size,
        pipeline->parts[1].size,
        pipeline->parts[2].size,
        pipeline->parts[3].size,
        pipeline->parts[4].size,
        pipeline->parts[5].size
    );

    com_log_created(&pipeline->pipeline.base);

    *out = pipeline;

    return S_OK;
}

static struct xbox_device *host_create_device(void)
{
    struct xbox_device *device = (struct xbox_device *)
        com_create(sizeof(*device), "Device", device_iid, NULL, false);
    if (device == NULL)
        return NULL;

    COM_METHOD(&device->base, 8, device_create_command_queue);
    COM_METHOD(&device->base, 9, device_create_command_allocator);
    COM_METHOD(&device->base, 14, device_create_descriptor_heap);
    COM_METHOD(&device->base, 15, device_get_descriptor_handle_increment_size);
    COM_METHOD(&device->base, 16, device_create_root_signature);
    COM_METHOD(&device->base, 18, device_create_shader_resource_view);
    COM_METHOD(&device->base, 19, device_create_unordered_access_view);
    COM_METHOD(&device->base, 20, device_create_render_target_view);
    COM_METHOD(&device->base, 21, device_create_depth_stencil_view);
    COM_METHOD(&device->base, 24, device_copy_descriptors_simple);
    COM_METHOD(&device->base, 25, device_get_resource_allocation_info);
    COM_METHOD(&device->base, 26, device_get_custom_heap_properties);
    COM_METHOD(&device->base, 27, device_create_committed_resource);
    COM_METHOD(&device->base, 36, device_create_fence);
    COM_METHOD(&device->base, 39, device_create_query_heap);
    COM_METHOD(&device->base, 41, device_create_command_signature);
    COM_METHOD(&device->base, 48, device_create_command_queue_x);
    COM_METHOD(&device->base, 55, device_create_derived_pipeline_state_x);
    COM_METHOD(&device->base, 57, device_deserialize_graphics_pipeline_state_x);
    COM_METHOD(&device->base, 61, device_create_sampler_x);
    COM_METHOD(&device->base, 67, device_deserialize_compute_pipeline_state_x);
    COM_METHOD(&device->base, 70, device_create_raw_srv_x);
    COM_METHOD(&device->base, 73, device_create_command_list_x);
    COM_METHOD(&device->base, 74, device_register_page_pool_x);
    COM_METHOD(&device->base, 78, device_set_frame_interval_x);
    COM_METHOD(&device->base, 79, device_schedule_frame_event_x);
    COM_METHOD(&device->base, 80, device_wait_frame_event_x);
    COM_METHOD(&device->base, 86, device_create_pipeline_state_x);
    COM_METHOD(&device->base, 108, device_get_resource_allocation_info_2);
    COM_METHOD(&device->base, 127, device_create_committed_resource_x);
    COM_METHOD(&device->base, 133, device_create_placed_resource_x);

    com_log_created(&device->base);
    return device;
}

/*
 * This Xbox virtual-memory configuration has no host-side
 * D3D equivalent yet.
 */
static int32_t PE_MS_ABI D3D12ConfigureVirtualMemoryX(void *configuration)
{
    log_dbg(
        "D3D12ConfigureVirtualMemoryX: caller=%p configuration=%p",
        __builtin_return_address(0),
        configuration
    );

    return S_OK;
}

/*
 * Instrumented discovery device.
 *
 * Currently provides COM object identity, reference counting,
 * and identifiable sentinels for unimplemented virtual methods.
 *
 * No actual GPU device or rendering backend is created yet.
 */
static int32_t PE_MS_ABI D3D12XboxCreateDevice(
    void *adapter,
    const void *parameters,
    const uint8_t *iid,
    void **out)
{
    log_info(
        "D3D12XboxCreateDevice: caller=%p "
        "adapter=%p parameters=%p iid=%p out=%p",
        __builtin_return_address(0),
        adapter,
        (const void *)parameters,
        (const void *)iid,
        (void *)out
    );

    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (iid == NULL)
        return E_NOINTERFACE;

    log_iid("D3D12XboxCreateDevice", iid);

    if (!iid_equal(iid, device_iid) && !iid_equal(iid, device_base_iid))
        return E_NOINTERFACE;

    struct xbox_device *device = host_create_device();

    if (device == NULL)
        return E_OUTOFMEMORY;

    *out = device;

    return S_OK;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("d3d12_xs.dll", "D3D12ConfigureVirtualMemoryX", D3D12ConfigureVirtualMemoryX, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("d3d12_xs.dll", "D3D12XboxCreateDevice", D3D12XboxCreateDevice, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("d3d12_xs.dll", "D3D12SerializeVersionedRootSignature", serialize_versioned_root_signature, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
