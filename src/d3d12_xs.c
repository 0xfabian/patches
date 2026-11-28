#define _GNU_SOURCE

#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <iat_patch.h>
#include <host.h>
#include <log.h>

#define S_OK           ((int32_t)0x00000000u)
#define E_NOINTERFACE  ((int32_t)0x80004002u)
#define E_POINTER      ((int32_t)0x80004003u)
#define E_OUTOFMEMORY  ((int32_t)0x8007000eu)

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

struct xbox_device {
    struct com_object base;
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
    /* Slot 9 (SetEventOnCompletion) remains an intentional sentinel. */
    *out = fence;
    com_log_created(&fence->base);
    return S_OK;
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
        return (int32_t)0x80070057u;

    size_t chunk = blob_word(bytes + 32);

    if (chunk < 36 || chunk > size - 8 || memcmp(bytes + chunk, "RTS0", 4) != 0 ||
        blob_word(bytes + chunk + 4) != size - chunk - 8 || size - chunk - 8 < 24)
        return (int32_t)0x80070057u;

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
        return (int32_t)0x80004001u;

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
        return (int32_t)0x80004001u;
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

    if (desc->type != 0 || desc->count == 0 || desc->node_mask > 1) {
        log_warn("Unsupported query heap: type %u, count %u, node mask %#x", desc->type, desc->count, desc->node_mask);
        return (int32_t)0x80070057u;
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

struct xbox_command_list {
    struct com_object base;

    struct d3d12_command_list_desc_x desc;
    struct xbox_command_allocator *allocator;

    void *pipeline_state;
    bool closed;
};

static void command_list_destroy(struct com_object *object)
{
    struct xbox_command_list *list =
        (struct xbox_command_list *)object;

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

    if (is_extended) {
        COM_METHOD(&list->base, 131, command_list_slot_131);
        COM_METHOD(&list->base, 132, command_list_slot_132);
    }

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

    COM_METHOD(&resource->base, 10, resource_get_desc);
    COM_METHOD(&resource->base, 11,
               resource_get_gpu_virtual_address);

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
        return (int32_t)0x80070057u; /* E_INVALIDARG */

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

    if (desc->backing_address != NULL) {
        if (desc->backing_size < heap->memory_size) {
            com_release(&heap->base);
            return (int32_t)0x80070057u;
        }

        heap->memory = desc->backing_address;
        heap->owns_memory = false;
    } else {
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
        return (int32_t)0x80070057u;

    const struct xmem_allocation_hooks *hooks = display ? host_guest_export("__XMemAllocationHooks__", sizeof(*hooks)) : NULL;
    void *mapping;
    uintptr_t address;
    size_t length = 0;

    if (hooks != NULL) {
        if (hooks->allocate == NULL || hooks->release == NULL || info.alignment > 65536)
            return (int32_t)0x80004001u;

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
        return (int32_t)0x80004001u;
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
        return (int32_t)0x80004001u;
    }

    return create_committed_storage(device, desc, state, iid, out, true);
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
    COM_METHOD(&device->base, 25, device_get_resource_allocation_info);
    COM_METHOD(&device->base, 26, device_get_custom_heap_properties);
    COM_METHOD(&device->base, 27, device_create_committed_resource);
    COM_METHOD(&device->base, 36, device_create_fence);
    COM_METHOD(&device->base, 39, device_create_query_heap);
    COM_METHOD(&device->base, 41, device_create_command_signature);
    COM_METHOD(&device->base, 48, device_create_command_queue_x);
    COM_METHOD(&device->base, 70, device_create_raw_srv_x);
    COM_METHOD(&device->base, 73, device_create_command_list_x);
    COM_METHOD(&device->base, 78, device_set_frame_interval_x);
    COM_METHOD(&device->base, 79, device_schedule_frame_event_x);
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
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
