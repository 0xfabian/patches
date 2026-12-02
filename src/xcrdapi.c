#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <zlib.h>

#include <iat_patch.h>
#include <log.h>

#include "game_path.h"
#include "patch_diagnostics.h"
#include "bcpack.h"

#define S_OK           ((int32_t)0x00000000u)
#define E_PENDING      ((int32_t)0x8000000au)
#define E_NOINTERFACE  ((int32_t)0x80004002u)
#define E_POINTER      ((int32_t)0x80004003u)
#define E_OUTOFMEMORY  ((int32_t)0x8007000eu)
#define E_INVALIDARG   ((int32_t)0x80070057u)

#define COM_SLOT_COUNT 512
#define SENTINEL_STRIDE 8
#define SENTINEL_SIZE (COM_SLOT_COUNT * SENTINEL_STRIDE)

_Static_assert(sizeof(uintptr_t) == SENTINEL_STRIDE, "x86-64 guest required");

static const uint8_t unknown_iid[16] = {[8] = 0xc0, [15] = 0x46};

static const uint8_t factory_iid[16] = {
    0x11, 0x9d, 0x95, 0x62, 0x5f, 0xd4, 0x84, 0x48,
    0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae,
};

static const uint8_t file_iid[16] = {
    0x9f, 0x4f, 0x70, 0x43, 0xc6, 0x27, 0x9f, 0x4a,
    0x88, 0x15, 0xd1, 0x65, 0x27, 0x89, 0x4d, 0xf4,
};

static const uint8_t status_array_iid[16] = {
    0x52, 0xd7, 0x66, 0xcd, 0x86, 0x27, 0xf7, 0x44,
    0x90, 0x70, 0xe2, 0xa6, 0xfd, 0xad, 0x3f, 0x1b,
};

/* DirectStorage COM base. No D3D12-specific guest fields or interfaces. */
struct com_object {
    uintptr_t *methods;
    atomic_uint refs;
    uint8_t iid[16];
    void *sentinels;
    size_t mapping_size;
    const char *name;
    void (*destroy)(struct com_object *);
};

struct storage_file {
    struct com_object base;
    atomic_int fd;
};

struct storage_status_array {
    struct com_object base;
    uint32_t capacity;
    _Atomic int32_t entries[];
};

_Static_assert(offsetof(struct com_object, methods) == 0, "vtable must be first");
_Static_assert(offsetof(struct storage_file, base) == 0, "COM base must be first");
_Static_assert(offsetof(struct storage_status_array, base) == 0, "COM base must be first");

static bool iid_equal(const void *iid, const uint8_t expected[16])
{
    return iid != NULL && memcmp(iid, expected, 16) == 0;
}

static uint32_t PE_MS_ABI com_add_ref(struct com_object *object)
{
    return atomic_fetch_add_explicit(&object->refs, 1, memory_order_relaxed) + 1;
}

static uint32_t PE_MS_ABI com_release(struct com_object *object)
{
    unsigned refs = atomic_fetch_sub_explicit(&object->refs, 1,
                                              memory_order_acq_rel) - 1;
    if (refs == 0) {
        log_dbg("DirectStorage %s destroyed: object=%p", object->name,
                (void *)object);
        if (object->destroy != NULL)
            object->destroy(object);
        munmap(object->sentinels, object->mapping_size);
        free(object->methods);
        free(object);
    }
    return refs;
}

static int32_t PE_MS_ABI com_query(struct com_object *object,
                                  const void *iid, void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!iid_equal(iid, object->iid) && !iid_equal(iid, unknown_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);
    com_add_ref(object);
    *out = object;
    return S_OK;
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

/* Match the loader's existing COM fault reporting protocol exactly.
 * No anonymous fallback: without a name, the reporter loses the interface
 * and vtable metadata. Report object creation failure instead. */
static void *com_map_sentinels(struct com_object *object)
{
    char name[80];
    int n = snprintf(name, sizeof(name), "com:%s:%lx:%lx", object->name,
                     (unsigned long)(uintptr_t)object,
                     (unsigned long)(uintptr_t)object->methods);
    if (n <= 0 || (size_t)n >= sizeof(name))
        return MAP_FAILED;

    int fd = memfd_create(name, MFD_CLOEXEC);
    if (fd < 0)
        return MAP_FAILED;

    void *mapping = MAP_FAILED;
    if (ftruncate(fd, (off_t)object->mapping_size) == 0)
        mapping = mmap(NULL, object->mapping_size, PROT_NONE, MAP_PRIVATE, fd, 0);
    close(fd);
    return mapping;
}

static struct com_object *com_create(size_t size, const char *name,
                                     const uint8_t iid[16])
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
    if (object->sentinels == MAP_FAILED) {
        log_err("DirectStorage %s: named sentinel mapping unavailable", name);
        goto fail_methods;
    }

    atomic_init(&object->refs, 1);
    memcpy(object->iid, iid, sizeof(object->iid));
    for (size_t i = 0; i < COM_SLOT_COUNT; ++i)
        object->methods[i] = (uintptr_t)object->sentinels + i * SENTINEL_STRIDE;

    COM_METHOD(object, 0, com_query);
    COM_METHOD(object, 1, com_add_ref);
    COM_METHOD(object, 2, com_release);
    return object;

fail_methods:
    free(object->methods);
fail_object:
    free(object);
    return NULL;
}

static void com_log_created(const struct com_object *object)
{
    log_info("DirectStorage %s created: object=%p vtable=%p sentinels=%p stride=%d slots=%d",
             object->name, (const void *)object, (void *)object->methods,
             object->sentinels, SENTINEL_STRIDE, COM_SLOT_COUNT);
}

/* IDStorageFileX */
static pthread_mutex_t storage_fd_lock = PTHREAD_MUTEX_INITIALIZER;

static __attribute__((sysv_abi, noipa)) void host_file_close(struct storage_file *file)
{
    pthread_mutex_lock(&storage_fd_lock);
    int fd = atomic_exchange_explicit(&file->fd, -1, memory_order_acq_rel);
    if (fd >= 0)
        close(fd);
    pthread_mutex_unlock(&storage_fd_lock);
}

static void PE_MS_ABI file_close(struct storage_file *file)
{
    host_file_close(file);
}

static void file_destroy(struct com_object *object)
{
    file_close((struct storage_file *)object);
}

/* IDStorageStatusArrayX */
static bool PE_MS_ABI status_array_is_complete(struct storage_status_array *status,
                                               uint32_t index)
{
    if (index >= status->capacity)
        return false;
    return atomic_load_explicit(&status->entries[index], memory_order_acquire)
           != E_PENDING;
}

static int32_t PE_MS_ABI status_array_get_hresult(struct storage_status_array *status,
                                                 uint32_t index)
{
    if (index >= status->capacity)
        PATCH_RETURN_ERROR(E_INVALIDARG);
    return atomic_load_explicit(&status->entries[index], memory_order_acquire);
}

/* IDStorageFactoryX */
static int32_t PE_MS_ABI storage_open(struct com_object *self,
                                     const uint16_t *path, const void *iid,
                                     struct storage_file **out)
{
    (void)self;
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!iid_equal(iid, file_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);
    if (path == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    int fd = open_game_path(path, O_RDONLY, 0);
    if (fd < 0)
        return (int32_t)(errno == ENOENT ? 0x80070002u : 0x80070005u);

    struct storage_file *file = (struct storage_file *)
        com_create(sizeof(*file), "DStorageFileX", file_iid);
    if (file == NULL) {
        close(fd);
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);
    }

    atomic_init(&file->fd, fd);
    file->base.destroy = file_destroy;
    COM_METHOD(&file->base, 3, file_close);
    com_log_created(&file->base);
    *out = file;
    return S_OK;
}

static int32_t PE_MS_ABI factory_create_status_array(struct com_object *self,
                                                     uint32_t capacity,
                                                     const char *name,
                                                     const void *iid, void **out)
{
    (void)self;
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!iid_equal(iid, status_array_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);
    if (capacity == 0)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    /* capacity is uint32_t and the host is x86-64: size cannot overflow. */
    size_t size = sizeof(struct storage_status_array) +
                  (size_t)capacity * sizeof(_Atomic int32_t);
    struct storage_status_array *status = (struct storage_status_array *)
        com_create(size, "DStorageStatusArrayX", status_array_iid);
    if (status == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    status->capacity = capacity;
    /* Undefined before enqueue; follow Microsoft's sample wrapper: idle
     * entries start complete. A future EnqueueStatus must set E_PENDING. */
    for (uint32_t i = 0; i < capacity; ++i)
        atomic_init(&status->entries[i], S_OK);

    /* Provisional Xbox slot order; confirm against the guest call sites. */
    COM_METHOD(&status->base, 3, status_array_is_complete);
    COM_METHOD(&status->base, 4, status_array_get_hresult);
    log_info("DirectStorage::CreateStatusArray: caller=%p object=%p capacity=%u name=\"%s\"",
             __builtin_return_address(0), (void *)status, capacity, name ? name : "");
    com_log_created(&status->base);
    *out = status;
    return S_OK;
}

static int32_t PE_MS_ABI configure_size(struct com_object *self, uint32_t bytes)
{
    (void)self;
    log_dbg("DirectStorage factory configuration requested %u bytes", bytes);
    return S_OK;
}

/* IDStorageQueueX: synchronous, ordered execution on Submit. */
#define DS_E_FAIL ((int32_t)0x80004005u)
#define DS_E_NOTIMPL ((int32_t)0x80004001u)
#define DS_E_ABORT ((int32_t)0x80004004u)
#define DS_DESTINATION_PHYSICAL (UINT64_C(1) << 21)
#define DS_SOURCE_MEMORY (UINT64_C(1) << 22)
#define DS_ZLIB UINT64_C(1)
#define DS_BCPACK_MASK (UINT64_C(0xf) << 1)
#define DS_SWIZZLE_MASK (UINT64_C(0xffff) << 5)
#define DS_MAX_BUFFER (32u * 1024u * 1024u)
#define DS_PHYSICAL_PAGE_SIZE ((size_t)0x10000)
#define DS_SUPPORTED_OPTIONS (DS_ZLIB | DS_BCPACK_MASK | DS_SWIZZLE_MASK | DS_DESTINATION_PHYSICAL | DS_SOURCE_MEMORY)

extern int xmem_write_physical_pages(const uintptr_t *pages, uint16_t page_offset,
                                     const void *data, size_t size);

static const uint8_t queue_iid[16] = {
    0x0c, 0xcb, 0x02, 0x3c, 0x50, 0xc0, 0x95, 0x41,
    0x99, 0xa1, 0xa1, 0xce, 0x94, 0xba, 0x33, 0xc5,
};

struct storage_queue_desc {
    uint64_t source_type;
    uint16_t capacity;
    int8_t priority;
    uint8_t reserved[5];
    const char *name;
    uint64_t options;
};

struct storage_request {
    uint64_t options;
    union {
        void *destination;
        const uintptr_t *destination_pages;
    };
    uint16_t destination_page_offset;
    uint8_t reserved[6];
    uint32_t destination_size;
    uint32_t padding;
    union {
        struct storage_file *file;
        const void *memory;
    } source;
    uint64_t file_offset;
    uint32_t source_size;
    uint32_t intermediate_size;
    uint64_t cancellation_tag;
    const char *name;
};

_Static_assert(sizeof(struct storage_queue_desc) == 32, "queue desc size");
_Static_assert(offsetof(struct storage_queue_desc, options) == 0x18, "queue options");
_Static_assert(sizeof(struct storage_request) == 72, "request size");
_Static_assert(offsetof(struct storage_request, destination_pages) == 0x8, "destination pages");
_Static_assert(offsetof(struct storage_request, destination_page_offset) == 0x10, "destination page offset");
_Static_assert(offsetof(struct storage_request, destination_size) == 0x18, "destination size");
_Static_assert(offsetof(struct storage_request, source) == 0x20, "source");
_Static_assert(offsetof(struct storage_request, source_size) == 0x30, "source size");

struct queue_entry {
    bool is_status;
    struct storage_request request;
    uintptr_t *destination_pages;
    int32_t request_error;
    struct storage_status_array *status;
    uint32_t index;
};

struct storage_queue {
    struct com_object base;
    struct storage_queue_desc desc;
    char *name;
    pthread_mutex_t lock;
    struct queue_entry *entries;
    size_t count;
    int32_t batch_error;
};

/* Serialize explicit Close with file reads so an fd cannot be reused mid-read. */
static int32_t read_exact(struct storage_file *file, void *buffer,
                          uint32_t size, uint64_t offset)
{
    if (!file || offset > (uint64_t)INT64_MAX - size)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    int32_t hr = S_OK;
    pthread_mutex_lock(&storage_fd_lock);
    int fd = atomic_load_explicit(&file->fd, memory_order_acquire);
    if (fd < 0) {
        hr = DS_E_FAIL;
        goto done;
    }
    for (size_t n = 0; n < size;) {
        ssize_t got = pread(fd, (char *)buffer + n, size - n,
                            (off_t)(offset + n));
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0) {
            hr = DS_E_FAIL;
            break;
        }
        n += (size_t)got;
    }
done:
    pthread_mutex_unlock(&storage_fd_lock);
    return hr;
}

static int32_t write_destination(const struct storage_request *r, const void *data)
{
    if (r->options & DS_DESTINATION_PHYSICAL) {
        if (xmem_write_physical_pages(r->destination_pages, r->destination_page_offset,
                                     data, r->destination_size) != 0)
            return DS_E_FAIL;
    } else {
        memcpy(r->destination, data, r->destination_size);
    }

    return S_OK;
}

static int32_t execute_request(const struct storage_queue *queue,
                               const struct storage_request *r)
{
    if (r->options & ~DS_SUPPORTED_OPTIONS)
        PATCH_RETURN_ERROR(DS_E_NOTIMPL);
    bool memory = (r->options & DS_SOURCE_MEMORY) != 0;
    bool zlib = (r->options & DS_ZLIB) != 0;
    uint8_t bcpack = (uint8_t)((r->options & DS_BCPACK_MASK) >> 1);
    unsigned swizzle = (unsigned)((r->options & DS_SWIZZLE_MASK) >> 5);
    bool compressed = zlib || bcpack != 0;
    if (bcpack > 7 || swizzle > 4)
        PATCH_RETURN_ERROR(DS_E_NOTIMPL);
    if ((uint64_t)memory != queue->desc.source_type || !r->destination ||
        !r->source_size || !r->destination_size ||
        r->source_size > DS_MAX_BUFFER || r->destination_size > DS_MAX_BUFFER)
        PATCH_RETURN_ERROR(E_INVALIDARG);
    if (swizzle && r->destination_size % (swizzle == 1 ? 16384u : 32768u))
        PATCH_RETURN_ERROR(E_INVALIDARG);
    if (zlib && bcpack) {
        if (!r->intermediate_size || r->intermediate_size > DS_MAX_BUFFER)
            PATCH_RETURN_ERROR(E_INVALIDARG);
    } else if (r->intermediate_size) {
        PATCH_RETURN_ERROR(E_INVALIDARG);
    }
    if (!compressed && r->source_size != r->destination_size)
        PATCH_RETURN_ERROR(E_INVALIDARG);
    if (bcpack && r->destination_size % ((bcpack == 1 || bcpack == 4) ? 8u : 16u))
        PATCH_RETURN_ERROR(E_INVALIDARG);
    if (memory && !r->source.memory)
        PATCH_RETURN_ERROR(E_POINTER);
    if (!memory && !r->source.file)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!compressed && !swizzle && memory && !(r->options & DS_DESTINATION_PHYSICAL)) {
        memmove(r->destination, r->source.memory, r->source_size);
        return S_OK;
    }

    /* Read and decompress into host buffers before publishing to the guest. */
    void *input = malloc(r->source_size);
    void *inflated = NULL;
    void *decoded = NULL;
    void *swizzled = NULL;
    if (!input)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);
    int32_t hr = S_OK;
    if (memory)
        memcpy(input, r->source.memory, r->source_size);
    else
        hr = read_exact(r->source.file, input, r->source_size, r->file_offset);
    if (hr != S_OK)
        goto done;

    const void *data = input;
    size_t data_size = r->source_size;

    if (zlib) {
        uint32_t expected = bcpack ? r->intermediate_size : r->destination_size;
        inflated = malloc(expected);
        if (!inflated) {
            hr = E_OUTOFMEMORY;
            goto done;
        }
        uLongf output_size = expected;
        int z = uncompress(inflated, &output_size, data, data_size);
        if (z != Z_OK || output_size != expected) {
            log_err("DirectStorage inflate: zlib=%d output=%lu expected=%u",
                    z, (unsigned long)output_size, expected);
            hr = DS_E_FAIL;
            goto done;
        }
        data = inflated;
        data_size = expected;
    }

    if (bcpack) {
        decoded = malloc(r->destination_size);
        if (!decoded) {
            hr = E_OUTOFMEMORY;
            goto done;
        }
        int rc = bcpack_decode(bcpack, data, data_size, decoded, r->destination_size);
        if (rc != 0) {
            log_err("DirectStorage BCPack: mode=%u src=%zu dst=%u rc=%d",
                    (unsigned)bcpack, data_size, r->destination_size, rc);
            if (rc == -4)
                log_err("DirectStorage BCPack: embedded codec tables missing or invalid");
            hr = rc == -3 ? E_OUTOFMEMORY : rc == -4 ? DS_E_NOTIMPL : DS_E_FAIL;
            goto done;
        }
        data = decoded;
        data_size = r->destination_size;
    }

    if (data_size != r->destination_size) {
        hr = DS_E_FAIL;
        goto done;
    }
    if (swizzle) {
        swizzled = malloc(data_size);
        if (!swizzled) { hr = E_OUTOFMEMORY; goto done; }
        if (bcpack_swizzle(swizzle, data, swizzled, data_size) != 0) {
            log_err("DirectStorage swizzle: mode=%u size=%zu", swizzle, data_size);
            hr = E_INVALIDARG;
            goto done;
        }
        data = swizzled;
    }
    hr = write_destination(r, data);

done:
    free(swizzled);
    free(decoded);
    free(inflated);
    free(input);
    return hr;
}

static void release_entry(struct queue_entry *entry)
{
    if (entry->is_status) {
        com_release(&entry->status->base);
    } else if (!(entry->request.options & DS_SOURCE_MEMORY) &&
               entry->request.source.file) {
        com_release(&entry->request.source.file->base);
    }
    free(entry->destination_pages);
}

/* Snapshot at submission, not enqueue: the guest populates the PFN table
 * after queueing requests and before issuing its page mappings and Submit. */
static void snapshot_destination_pages(struct queue_entry *entry)
{
    const struct storage_request *request = &entry->request;
    if (entry->is_status || entry->request_error != S_OK ||
        !(request->options & DS_DESTINATION_PHYSICAL) ||
        (request->options & ~DS_SUPPORTED_OPTIONS) ||
        !request->destination_pages || !request->destination_size ||
        request->destination_size > DS_MAX_BUFFER)
        return;

    size_t count = ((size_t)request->destination_size +
                    request->destination_page_offset - 1) / DS_PHYSICAL_PAGE_SIZE + 1;
    entry->destination_pages = malloc(count * sizeof(*entry->destination_pages));
    if (!entry->destination_pages) {
        entry->request_error = E_OUTOFMEMORY;
        return;
    }
    memcpy(entry->destination_pages, request->destination_pages,
           count * sizeof(*entry->destination_pages));
    entry->request.destination_pages = entry->destination_pages;
}

/* Caller holds queue lock. */
static void submit_locked(struct storage_queue *queue)
{
    log_info("DirectStorage::Submit: queue=%p entries=%zu",
             (void *)queue, queue->count);
    for (size_t i = 0; i < queue->count; ++i)
        snapshot_destination_pages(&queue->entries[i]);

    for (size_t i = 0; i < queue->count; ++i) {
        struct queue_entry *entry = &queue->entries[i];
        if (entry->is_status) {
            atomic_store_explicit(&entry->status->entries[entry->index],
                                  queue->batch_error, memory_order_release);
            if (queue->batch_error < 0)
                PATCH_LOG(err, "DirectStorage status: queue=%p index=%u HRESULT=0x%08x",
                          (void *)queue, entry->index, (unsigned)queue->batch_error);
            else
                log_info("DirectStorage status: index=%u HRESULT=0x%08x",
                         entry->index, (unsigned)queue->batch_error);
            queue->batch_error = S_OK;
        } else {
            int32_t hr = entry->request_error;
            if (hr == S_OK)
                hr = execute_request(queue, &entry->request);
            if (hr < 0)
                PATCH_LOG(err, "DirectStorage read failed: queue=%p options=0x%llx offset=0x%llx src=%u dst=%u HRESULT=0x%08x",
                          (void *)queue, (unsigned long long)entry->request.options,
                          (unsigned long long)entry->request.file_offset,
                          entry->request.source_size, entry->request.destination_size, (unsigned)hr);
            else
                log_info("DirectStorage read: options=0x%llx offset=0x%llx "
                     "src=%u dst=%u HRESULT=0x%08x",
                     (unsigned long long)entry->request.options,
                     (unsigned long long)entry->request.file_offset,
                     entry->request.source_size, entry->request.destination_size,
                     (unsigned)hr);
            if (hr < 0 && queue->batch_error == S_OK)
                queue->batch_error = hr;
        }
        release_entry(entry);
    }
    queue->count = 0;
}

static struct queue_entry *append_entry(struct storage_queue *queue)
{
    if (queue->count >= (size_t)queue->desc.capacity - 1) {
        log_err("DirectStorage queue full: blocking enqueue not implemented");
        abort();
    }
    struct queue_entry *entry = &queue->entries[queue->count++];
    *entry = (struct queue_entry){0};
    return entry;
}

static __attribute__((sysv_abi, noipa)) void host_enqueue_request(
    struct storage_queue *queue, const struct storage_request *request)
{
    if (!request) {
        log_warn("DirectStorage: null request");
        abort();
    }
    pthread_mutex_lock(&queue->lock);
    struct queue_entry *entry = append_entry(queue);
    entry->request = *request;
    /* The guest may assign physical pages after enqueue, before Submit.
     * Keep the guest PFN list pointer until the queue is actually submitted. */
    if (!(request->options & DS_SOURCE_MEMORY) && request->source.file)
        com_add_ref(&request->source.file->base);
    log_info("DirectStorage::EnqueueRequest: queue=%p options=0x%llx "
             "offset=0x%llx src=%u dst=%u dest=%p",
             (void *)queue, (unsigned long long)request->options,
             (unsigned long long)request->file_offset, request->source_size,
             request->destination_size, request->destination);
    if (!(queue->desc.options & 1) && queue->count >= queue->desc.capacity / 2u)
        submit_locked(queue);
    pthread_mutex_unlock(&queue->lock);
}

static void PE_MS_ABI queue_enqueue_request(struct storage_queue *queue,
                                            const struct storage_request *request)
{
    host_enqueue_request(queue, request);
}

static __attribute__((sysv_abi, noipa)) void host_enqueue_status(
    struct storage_queue *queue, struct storage_status_array *status, uint32_t index)
{
    if (!status || index >= status->capacity) {
        log_err("DirectStorage: invalid status marker index=%u", index);
        abort();
    }
    pthread_mutex_lock(&queue->lock);
    struct queue_entry *entry = append_entry(queue);
    entry->is_status = true;
    entry->status = status;
    entry->index = index;
    com_add_ref(&status->base);
    atomic_store_explicit(&status->entries[index], E_PENDING, memory_order_release);
    log_info("DirectStorage::EnqueueStatus: queue=%p index=%u", (void *)queue, index);
    if (!(queue->desc.options & 1) && queue->count >= queue->desc.capacity / 2u)
        submit_locked(queue);
    pthread_mutex_unlock(&queue->lock);
}

static void PE_MS_ABI queue_enqueue_status(struct storage_queue *queue,
                                          struct storage_status_array *status,
                                          uint32_t index)
{
    host_enqueue_status(queue, status, index);
}

static __attribute__((sysv_abi, noipa)) void host_submit(struct storage_queue *queue)
{
    pthread_mutex_lock(&queue->lock);
    submit_locked(queue);
    pthread_mutex_unlock(&queue->lock);
}

static void PE_MS_ABI queue_submit(struct storage_queue *queue)
{
    host_submit(queue);
}

static void queue_destroy(struct com_object *object)
{
    struct storage_queue *queue = (struct storage_queue *)object;
    /* Explicitly cancel unsubmitted work on destruction in this partial backend. */
    for (size_t i = 0; i < queue->count; ++i) {
        struct queue_entry *entry = &queue->entries[i];
        if (entry->is_status)
            atomic_store_explicit(&entry->status->entries[entry->index],
                                  DS_E_ABORT, memory_order_release);
        release_entry(entry);
    }
    pthread_mutex_destroy(&queue->lock);
    free(queue->entries);
    free(queue->name);
}

static int32_t PE_MS_ABI factory_create_queue1(struct com_object *self,
    const struct storage_queue_desc *desc, const void *iid, void **out)
{
    (void)self;
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!desc)
        PATCH_RETURN_ERROR(E_POINTER);
    if (!iid_equal(iid, queue_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);
    if (desc->capacity < 2 || desc->source_type > 1 ||
        desc->priority < -1 || desc->priority > 2 || (desc->options & ~UINT64_C(1)))
        PATCH_RETURN_ERROR(E_INVALIDARG);

    struct storage_queue *queue = (struct storage_queue *)
        com_create(sizeof(*queue), "DStorageQueueX", queue_iid);
    if (!queue)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);
    if (pthread_mutex_init(&queue->lock, NULL) != 0) {
        com_release(&queue->base);
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);
    }
    queue->base.destroy = queue_destroy;
    queue->desc = *desc;
    queue->batch_error = S_OK;
    queue->entries = calloc(desc->capacity, sizeof(*queue->entries));
    if (!queue->entries || (desc->name && !(queue->name = strdup(desc->name)))) {
        com_release(&queue->base);
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);
    }
    queue->desc.name = queue->name;
    COM_METHOD(&queue->base, 3, queue_enqueue_request);
    /* Slots 4 and 6 follow the proposed Xbox ABI; verify against guest. */
    COM_METHOD(&queue->base, 4, queue_enqueue_status);
    COM_METHOD(&queue->base, 6, queue_submit);
    log_info("DirectStorage::CreateQueue1: caller=%p object=%p source=%llu "
             "capacity=%u priority=%d options=0x%llx name=\"%s\"",
             __builtin_return_address(0), (void *)queue,
             (unsigned long long)desc->source_type, (unsigned)desc->capacity,
             (int)desc->priority, (unsigned long long)desc->options,
             queue->name ? queue->name : "");
    com_log_created(&queue->base);
    *out = queue;
    return S_OK;
}

/* Singleton owns one permanent reference; each successful GetFactory or
 * QueryInterface returns an additional caller-owned reference. */
static struct com_object *factory;
static pthread_once_t factory_once = PTHREAD_ONCE_INIT;

static void factory_init(void)
{
    factory = com_create(sizeof(*factory), "DStorageFactoryX", factory_iid);
    if (factory == NULL)
        return;

    COM_METHOD(factory, 4, storage_open);
    COM_METHOD(factory, 5, factory_create_status_array);
    COM_METHOD(factory, 8, configure_size);
    COM_METHOD(factory, 10, factory_create_queue1);
    com_log_created(factory);
}

static int32_t PE_MS_ABI DStorageGetFactory(const void *iid, const void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!iid_equal(iid, factory_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if (pthread_once(&factory_once, factory_init) != 0 || factory == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    com_add_ref(factory);
    *out = factory;
    return S_OK;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("XCRDAPI.dll", "DStorageGetFactory", DStorageGetFactory, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
