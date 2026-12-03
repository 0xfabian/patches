#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <sys/syscall.h>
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
    unsigned pending_io; /* protected by storage_fd_lock */
    bool closed;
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
static pthread_cond_t storage_fd_idle = PTHREAD_COND_INITIALIZER;

static __attribute__((sysv_abi, noipa)) void host_file_close(struct storage_file *file)
{
    pthread_mutex_lock(&storage_fd_lock);
    file->closed = true;
    while (file->pending_io) pthread_cond_wait(&storage_fd_idle, &storage_fd_lock);
    {
        int fd = atomic_exchange_explicit(&file->fd, -1, memory_order_acq_rel);
        if (fd >= 0) close(fd);
    }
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

/* IDStorageQueueX: asynchronous submission; ordered retirement. */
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
    int fd; /* retained until retirement, -1 for no file */
};

struct storage_queue {
    struct com_object base;
    struct storage_queue_desc desc;
    char *name;
    pthread_mutex_t lock;
    struct queue_entry *entries;
    size_t count, head, submitted;
    pthread_cond_t space;
    bool scheduled;
    struct storage_queue *ready_next;
    int32_t batch_error;
};

/* Retain the actual descriptor at Submit. Close rejects new I/O and waits
 * for already-submitted requests to retire; queued but unsubmitted requests
 * fail if the file was closed before submission. */
static int retain_file(struct storage_file *file)
{
    pthread_mutex_lock(&storage_fd_lock);
    int fd = file->closed ? -1 : atomic_load_explicit(&file->fd, memory_order_relaxed);
    if (fd >= 0) ++file->pending_io;
    pthread_mutex_unlock(&storage_fd_lock);
    return fd;
}

static void release_file(struct storage_file *file)
{
    pthread_mutex_lock(&storage_fd_lock);
    if (--file->pending_io == 0) pthread_cond_broadcast(&storage_fd_idle);
    pthread_mutex_unlock(&storage_fd_lock);
}

/* Return the valid prefix; short reads must not publish incomplete requests. */
static size_t read_prefix(int fd, void *buffer, size_t size, uint64_t offset)
{
    size_t n = 0;
    while (n < size) {
        ssize_t got = pread(fd, (char *)buffer + n, size - n, (off_t)(offset + n));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        n += (size_t)got;
    }
    return n;
}

static int32_t write_destination(const struct storage_request *r, const void *data)
{
    if (r->options & DS_DESTINATION_PHYSICAL) {
        if (xmem_write_physical_pages(r->destination_pages, r->destination_page_offset,
                                     data, r->destination_size) != 0)
            return DS_E_FAIL;
    } else {
        memmove(r->destination, data, r->destination_size);
    }

    return S_OK;
}

static int32_t validate_request(const struct storage_queue *queue,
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

    if (!memory && r->file_offset > (uint64_t)INT64_MAX - r->source_size)
        return E_INVALIDARG;
    return S_OK;
}

/* Per-worker scratch and per-window output buffers are reused. The coordinator
 * alone publishes output, so overlapping writes retain guest queue order. */
struct ds_buffer { unsigned char *data; size_t capacity; };
static bool reserve_buffer(struct ds_buffer *b, size_t size)
{
    if (b->capacity >= size) return true;
    void *p = realloc(b->data, size);
    if (!p) return false;
    b->data = p; b->capacity = size;
    return true;
}
static void trim_buffer(struct ds_buffer *b)
{
    if (b->capacity > 2u * 1024u * 1024u) {
        free(b->data); *b = (struct ds_buffer){0};
    }
}

static int32_t decode_request(const struct storage_request *r, const void *input,
                              struct ds_buffer *output, struct ds_buffer *scratch)
{
    bool zlib = (r->options & DS_ZLIB) != 0;
    uint8_t bcpack = (uint8_t)((r->options & DS_BCPACK_MASK) >> 1);
    unsigned swizzle = (unsigned)((r->options & DS_SWIZZLE_MASK) >> 5);
    const void *data = input;
    size_t size = r->source_size;
    if (!reserve_buffer(output, r->destination_size)) return E_OUTOFMEMORY;
    if (zlib) {
        size_t expected = bcpack ? r->intermediate_size : r->destination_size;
        struct ds_buffer *target = (bcpack || swizzle) ? scratch : output;
        if (!reserve_buffer(target, expected)) return E_OUTOFMEMORY;
        uLongf actual = expected;
        int z = uncompress(target->data, &actual, data, size);
        if (z != Z_OK || actual != expected) {
            log_err("DirectStorage inflate: zlib=%d output=%lu expected=%zu", z, (unsigned long)actual, expected);
            return DS_E_FAIL;
        }
        data = target->data; size = expected;
    }
    if (bcpack) {
        /* Output always differs from the compressed input. Swizzle can use
         * scratch afterward, since BCPack no longer needs its input. */
        int rc = bcpack_decode(bcpack, data, size, output->data, r->destination_size);
        if (rc) {
            log_err("DirectStorage BCPack: mode=%u src=%zu dst=%u rc=%d", (unsigned)bcpack, size, r->destination_size, rc);
            return rc == -3 ? E_OUTOFMEMORY : rc == -4 ? DS_E_NOTIMPL : DS_E_FAIL;
        }
        data = output->data; size = r->destination_size;
    }
    if (size != r->destination_size) return DS_E_FAIL;
    if (swizzle) {
        if (data == output->data) {
            if (!reserve_buffer(scratch, size)) return E_OUTOFMEMORY;
            if (bcpack_swizzle(swizzle, data, scratch->data, size)) return E_INVALIDARG;
            struct ds_buffer tmp = *output; *output = *scratch; *scratch = tmp;
        } else if (bcpack_swizzle(swizzle, data, output->data, size)) {
            return E_INVALIDARG;
        }
    } else if (data != output->data) {
        memcpy(output->data, data, size);
    }
    return S_OK;
}

static void release_entry(struct queue_entry *entry)
{
    if (entry->is_status) {
        com_release(&entry->status->base);
    } else if (!(entry->request.options & DS_SOURCE_MEMORY) &&
               entry->request.source.file) {
        if (entry->fd >= 0) release_file(entry->request.source.file);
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

/* One process-wide I/O coordinator, four decode workers. No liburing is
 * required: the small ring wrapper below uses Linux's public UAPI directly.
 * Only the coordinator touches SQ/CQ; publication is always queue ordered. */
#define DS_WINDOW 32u
#define DS_RING_DEPTH 256u
#define DS_WORKERS 8u
#define DS_WINDOW_BYTES (32u * 1024u * 1024u)
#define DS_MERGE_BYTES (2u * 1024u * 1024u)
#define DS_MERGE_GAP 4096u

struct ds_ring {
    int fd;
    struct io_uring_params p;
    void *sq, *cq;
    size_t sq_size, cq_size, sqe_size;
    struct io_uring_sqe *sqes;
    unsigned *sq_head, *sq_tail, *sq_mask, *sq_array;
    unsigned *cq_head, *cq_tail, *cq_mask;
    struct io_uring_cqe *cqes;
};
static struct ds_ring ring = { .fd = -1 };
static unsigned load_acquire(const unsigned *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void store_release(unsigned *p, unsigned v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static void ring_close(void)
{
    if (ring.sqes && ring.sqes != MAP_FAILED) munmap(ring.sqes, ring.sqe_size);
    if (ring.cq && ring.cq != MAP_FAILED && ring.cq != ring.sq) munmap(ring.cq, ring.cq_size);
    if (ring.sq && ring.sq != MAP_FAILED) munmap(ring.sq, ring.sq_size);
    if (ring.fd >= 0) close(ring.fd);
    ring = (struct ds_ring){ .fd = -1 };
}
static bool ring_open(void)
{
    ring.fd = (int)syscall(SYS_io_uring_setup, DS_RING_DEPTH, &ring.p);
    if (ring.fd < 0) return false;
    ring.sq_size = ring.p.sq_off.array + ring.p.sq_entries * sizeof(unsigned);
    ring.cq_size = ring.p.cq_off.cqes + ring.p.cq_entries * sizeof(struct io_uring_cqe);
    ring.sqe_size = ring.p.sq_entries * sizeof(struct io_uring_sqe);
    if (ring.p.sq_entries < DS_WINDOW || ring.p.cq_entries < DS_WINDOW) goto fail;
    if (ring.p.features & IORING_FEAT_SINGLE_MMAP) {
        if (ring.cq_size > ring.sq_size) ring.sq_size = ring.cq_size;
        ring.cq_size = ring.sq_size;
    }
    ring.sq = mmap(NULL, ring.sq_size, PROT_READ | PROT_WRITE, MAP_SHARED, ring.fd, IORING_OFF_SQ_RING);
    if (ring.sq == MAP_FAILED) goto fail;
    ring.cq = (ring.p.features & IORING_FEAT_SINGLE_MMAP) ? ring.sq :
        mmap(NULL, ring.cq_size, PROT_READ | PROT_WRITE, MAP_SHARED, ring.fd, IORING_OFF_CQ_RING);
    if (ring.cq == MAP_FAILED) goto fail;
    ring.sqes = mmap(NULL, ring.sqe_size, PROT_READ | PROT_WRITE, MAP_SHARED, ring.fd, IORING_OFF_SQES);
    if (ring.sqes == MAP_FAILED) goto fail;
#define DS_SQ(field) ((void *)((char *)ring.sq + ring.p.sq_off.field))
#define DS_CQ(field) ((void *)((char *)ring.cq + ring.p.cq_off.field))
    ring.sq_head = DS_SQ(head); ring.sq_tail = DS_SQ(tail);
    ring.sq_mask = DS_SQ(ring_mask); ring.sq_array = DS_SQ(array);
    ring.cq_head = DS_CQ(head); ring.cq_tail = DS_CQ(tail);
    ring.cq_mask = DS_CQ(ring_mask); ring.cqes = DS_CQ(cqes);
#undef DS_SQ
#undef DS_CQ
    return true;
fail:
    ring_close();
    return false;
}

struct ds_job {
    struct queue_entry *entry;
    struct ds_buffer output;
    const void *input;
    int32_t hr;
    bool passthrough;
    struct ds_job *next;
};
struct ds_group {
    int fd;
    uint64_t offset;
    size_t size;
    struct ds_buffer buffer;
    struct ds_job *jobs[DS_WINDOW];
    unsigned count;
};
static pthread_mutex_t work_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work_ready = PTHREAD_COND_INITIALIZER;
static pthread_cond_t work_done = PTHREAD_COND_INITIALIZER;
static struct ds_job *work_first, *work_last;
static unsigned work_pending, worker_count;
static bool workers_stop;
static pthread_t worker_threads[DS_WORKERS];
static struct ds_buffer inline_scratch;

static void *decode_worker(void *arg)
{
    (void)arg;
    struct ds_buffer scratch = {0};
    for (;;) {
        pthread_mutex_lock(&work_lock);
        while (!work_first && !workers_stop) pthread_cond_wait(&work_ready, &work_lock);
        if (!work_first && workers_stop) { pthread_mutex_unlock(&work_lock); break; }
        struct ds_job *job = work_first;
        work_first = job->next;
        if (!work_first) work_last = NULL;
        pthread_mutex_unlock(&work_lock);
        job->hr = decode_request(&job->entry->request, job->input, &job->output, &scratch);
        trim_buffer(&scratch);
        pthread_mutex_lock(&work_lock);
        if (--work_pending == 0) pthread_cond_signal(&work_done);
        pthread_mutex_unlock(&work_lock);
    }
    free(scratch.data);
    return NULL;
}
static void dispatch_job(struct ds_job *job, const void *input)
{
    job->input = input; job->next = NULL;
    job->passthrough = !(job->entry->request.options & (DS_ZLIB | DS_BCPACK_MASK | DS_SWIZZLE_MASK));
    if (job->passthrough) { job->hr = S_OK; return; }
    if (!worker_count) {
        job->hr = decode_request(&job->entry->request, input, &job->output, &inline_scratch);
        trim_buffer(&inline_scratch);
        return;
    }
    pthread_mutex_lock(&work_lock);
    if (work_last) work_last->next = job; else work_first = job;
    work_last = job;
    ++work_pending;
    pthread_cond_signal(&work_ready);
    pthread_mutex_unlock(&work_lock);
}
static void wait_workers(void)
{
    pthread_mutex_lock(&work_lock);
    while (work_pending) pthread_cond_wait(&work_done, &work_lock);
    pthread_mutex_unlock(&work_lock);
}
static void group_complete(struct ds_group *group, size_t valid)
{
    for (unsigned i = 0; i < group->count; ++i) {
        struct ds_job *job = group->jobs[i];
        size_t delta = (size_t)(job->entry->request.file_offset - group->offset);
        if (delta > valid || job->entry->request.source_size > valid - delta)
            job->hr = DS_E_FAIL;
        else
            dispatch_job(job, group->buffer.data + delta);
    }
}
static void group_pread(struct ds_group *group, size_t already)
{
    size_t valid = already + read_prefix(group->fd, group->buffer.data + already,
                                         group->size - already, group->offset + already);
    group_complete(group, valid);
}
static void submit_groups(struct ds_group *groups, unsigned count)
{
    if (!count) return;
    if (ring.fd < 0) {
        for (unsigned i = 0; i < count; ++i) group_pread(&groups[i], 0);
        return;
    }
    unsigned start = load_acquire(ring.sq_tail);
    unsigned mask = *ring.sq_mask;
    for (unsigned i = 0; i < count; ++i) {
        unsigned slot = (start + i) & mask;
        struct io_uring_sqe *sqe = &ring.sqes[slot];
        memset(sqe, 0, sizeof(*sqe));
        sqe->opcode = IORING_OP_READ;
        sqe->fd = groups[i].fd;
        sqe->off = groups[i].offset;
        sqe->addr = (uintptr_t)groups[i].buffer.data;
        sqe->len = (uint32_t)groups[i].size;
        sqe->user_data = i + 1u;
        ring.sq_array[slot] = slot;
    }
    store_release(ring.sq_tail, start + count);
    unsigned submitted = 0;
    bool disable_ring = false;
    while (submitted < count) {
        long n = syscall(SYS_io_uring_enter, ring.fd, count - submitted, 0u, 0u, NULL, 0u);
        /* Without SQPOLL only this thread advances the producer. Read the
         * kernel head even on errors to account for partially accepted SQEs. */
        submitted = load_acquire(ring.sq_head) - start;
        if (n > 0) continue;
        if (n < 0 && errno == EINTR) continue;
        if (submitted == count) break;
        /* No kernel consumer of the unaccepted tail exists. Drain accepted
         * requests before disabling the ring and using pread for the rest. */
        store_release(ring.sq_tail, start + submitted);
        disable_ring = true;
        break;
    }
    unsigned reaped = 0;
    while (reaped < submitted) {
        unsigned head = load_acquire(ring.cq_head);
        unsigned tail = load_acquire(ring.cq_tail);
        if (head == tail) {
            long n = syscall(SYS_io_uring_enter, ring.fd, 0u, 1u, IORING_ENTER_GETEVENTS, NULL, 0u);
            if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EBUSY) {
                /* Cannot safely release buffers if kernel ownership is unknown. */
                log_err("DirectStorage io_uring: unrecoverable CQ wait errno=%d", errno);
                abort();
            }
            continue;
        }
        while (head != tail && reaped < submitted) {
            struct io_uring_cqe cqe = ring.cqes[head & *ring.cq_mask];
            ++head; ++reaped;
            store_release(ring.cq_head, head);
            if (!cqe.user_data || cqe.user_data > submitted) abort();
            struct ds_group *group = &groups[cqe.user_data - 1];
            if (cqe.res == (int)group->size) group_complete(group, group->size);
            else {
                /* Retry short reads and transient/unsupported operations with
                 * pread. A true EOF still fails only requests beyond EOF. */
                size_t valid = cqe.res > 0 && (size_t)cqe.res <= group->size ? (size_t)cqe.res : 0;
                group_pread(group, valid);
                if (cqe.res == -EINVAL || cqe.res == -EOPNOTSUPP || cqe.res == -ENOSYS) disable_ring = true;
            }
        }
    }
    if (disable_ring) {
        log_warn("DirectStorage: io_uring unavailable for reads, switching to pread");
        ring_close();
    }
    for (unsigned i = submitted; i < count; ++i) group_pread(&groups[i], 0);
}

static int compare_jobs(const void *a, const void *b)
{
    const struct ds_job *x = *(struct ds_job *const *)a;
    const struct ds_job *y = *(struct ds_job *const *)b;
    if (x->entry->fd != y->entry->fd) return x->entry->fd < y->entry->fd ? -1 : 1;
    uint64_t xo = x->entry->request.file_offset, yo = y->entry->request.file_offset;
    return (xo > yo) - (xo < yo);
}
static void publish_job(struct storage_queue *queue, struct ds_job *job)
{
    struct queue_entry *entry = job->entry;
    int32_t hr = job->hr;
    if (hr == S_OK) hr = write_destination(&entry->request, job->passthrough ? job->input : job->output.data);
    if (hr < 0) {
        PATCH_LOG(err, "DirectStorage read failed: queue=%p options=0x%llx offset=0x%llx src=%u dst=%u HRESULT=0x%08x",
                  (void *)queue, (unsigned long long)entry->request.options,
                  (unsigned long long)entry->request.file_offset, entry->request.source_size,
                  entry->request.destination_size, (unsigned)hr);
        if (queue->batch_error == S_OK) queue->batch_error = hr;
    }
    release_entry(entry);
}

static void process_window(struct storage_queue *queue, struct ds_job *jobs,
                           unsigned count, struct ds_group *groups)
{
    struct ds_job *sorted[DS_WINDOW];
    unsigned nsorted = 0, ngroups = 0;
    for (unsigned i = 0; i < count; ++i) {
        struct ds_job *job = &jobs[i];
        job->passthrough = false;
        job->hr = job->entry->request_error;
        if (job->hr == S_OK) job->hr = validate_request(queue, &job->entry->request);
        if (job->hr != S_OK) continue;
        if (job->entry->request.options & DS_SOURCE_MEMORY) {
            dispatch_job(job, job->entry->request.source.memory);
        } else if (job->entry->fd < 0) job->hr = DS_E_FAIL;
        else sorted[nsorted++] = job;
    }
    qsort(sorted, nsorted, sizeof(sorted[0]), compare_jobs);
    for (unsigned i = 0; i < nsorted; ++i) {
        struct ds_job *job = sorted[i];
        const struct storage_request *r = &job->entry->request;
        struct ds_group *g = ngroups ? &groups[ngroups - 1] : NULL;
        uint64_t end = r->file_offset + r->source_size;
        if (g && g->fd == job->entry->fd && r->file_offset <= g->offset + g->size + DS_MERGE_GAP &&
            end - g->offset <= DS_MERGE_BYTES && g->size <= DS_MERGE_BYTES) {
            if (end > g->offset + g->size) g->size = (size_t)(end - g->offset);
        } else {
            g = &groups[ngroups++];
            g->fd = job->entry->fd; g->offset = r->file_offset;
            g->size = r->source_size; g->count = 0;
        }
        g->jobs[g->count++] = job;
    }
    /* Compact failed allocations out of the ring batch; keep pooled buffers
     * distinct by swapping whole groups rather than copying pointers. */
    unsigned ready = 0;
    for (unsigned i = 0; i < ngroups; ++i) {
        if (!reserve_buffer(&groups[i].buffer, groups[i].size)) {
            for (unsigned j = 0; j < groups[i].count; ++j) groups[i].jobs[j]->hr = E_OUTOFMEMORY;
            continue;
        }
        if (ready != i) { struct ds_group tmp = groups[ready]; groups[ready] = groups[i]; groups[i] = tmp; }
        ++ready;
    }
    submit_groups(groups, ready);
    wait_workers();
    for (unsigned i = 0; i < count; ++i) {
        publish_job(queue, &jobs[i]);
        trim_buffer(&jobs[i].output);
    }
    for (unsigned i = 0; i < ngroups; ++i) trim_buffer(&groups[i].buffer);
}

static pthread_mutex_t scheduler_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t scheduler_ready = PTHREAD_COND_INITIALIZER;
static struct storage_queue *ready_first, *ready_last;
static pthread_once_t scheduler_once = PTHREAD_ONCE_INIT;
static pthread_t scheduler_thread;
static bool scheduler_ok, scheduler_stop;

static void push_ready(struct storage_queue *queue)
{
    pthread_mutex_lock(&scheduler_lock);
    queue->ready_next = NULL;
    if (ready_last) ready_last->ready_next = queue; else ready_first = queue;
    ready_last = queue;
    pthread_cond_signal(&scheduler_ready);
    pthread_mutex_unlock(&scheduler_lock);
}
static struct storage_queue *pop_ready(void)
{
    pthread_mutex_lock(&scheduler_lock);
    while (!ready_first && !scheduler_stop) pthread_cond_wait(&scheduler_ready, &scheduler_lock);
    if (!ready_first) { pthread_mutex_unlock(&scheduler_lock); return NULL; }
    /* Priority first, FIFO within a priority. Periodic FIFO service prevents
     * an endless high-priority stream from starving background queues. */
    static unsigned turns;
    struct storage_queue *best = ready_first, *best_prev = NULL, *prev = ready_first;
    if (++turns % 8u) {
        for (struct storage_queue *q = ready_first->ready_next; q; prev = q, q = q->ready_next) {
            if (q->desc.priority > best->desc.priority) { best = q; best_prev = prev; }
        }
    }
    if (best_prev) best_prev->ready_next = best->ready_next; else ready_first = best->ready_next;
    if (ready_last == best) ready_last = best_prev;
    best->ready_next = NULL;
    pthread_mutex_unlock(&scheduler_lock);
    return best;
}
static struct queue_entry *queue_at(struct storage_queue *q, size_t i)
{
    return &q->entries[(q->head + i) % q->desc.capacity];
}
static void *scheduler_main(void *arg)
{
    (void)arg;
    struct ds_job jobs[DS_WINDOW] = {0};
    struct ds_group groups[DS_WINDOW] = {0};
    if (!ring_open())
        log_warn("DirectStorage: io_uring setup unavailable, switching to pread");
    log_info("DirectStorage scheduler: io=%s workers=%u depth=%u",
             ring.fd >= 0 ? "io_uring" : "pread", worker_count, DS_WINDOW);
    for (;;) {
        struct storage_queue *queue = pop_ready();
        if (!queue) break;
        pthread_mutex_lock(&queue->lock);
        struct queue_entry *first = queue_at(queue, 0);
        unsigned count = 0;
        bool status = first->is_status;
        if (status) count = 1;
        else {
            size_t bytes = 0;
            while (count < DS_WINDOW && count < queue->submitted) {
                struct queue_entry *entry = queue_at(queue, count);
                if (entry->is_status) break;
                bool memory = (entry->request.options & DS_SOURCE_MEMORY) != 0;
                size_t cost = (size_t)entry->request.source_size + entry->request.destination_size;
                if (count && (memory || bytes + cost > DS_WINDOW_BYTES)) break;
                jobs[count++].entry = entry;
                bytes += cost;
                if (memory) break; /* prior writes may feed memory-source reads */
            }
        }
        pthread_mutex_unlock(&queue->lock);
        if (status) {
            atomic_store_explicit(&first->status->entries[first->index], queue->batch_error, memory_order_release);
            if (queue->batch_error < 0)
                PATCH_LOG(err, "DirectStorage status: queue=%p index=%u HRESULT=0x%08x", (void *)queue, first->index, (unsigned)queue->batch_error);
            queue->batch_error = S_OK;
            release_entry(first);
        } else process_window(queue, jobs, count, groups);
        pthread_mutex_lock(&queue->lock);
        queue->head = (queue->head + count) % queue->desc.capacity;
        queue->count -= count; queue->submitted -= count;
        bool more = queue->submitted != 0;
        if (more) push_ready(queue); else queue->scheduled = false;
        pthread_cond_broadcast(&queue->space);
        pthread_mutex_unlock(&queue->lock);
        if (!more) com_release(&queue->base);
    }
    ring_close();
    for (unsigned i = 0; i < DS_WINDOW; ++i) { free(jobs[i].output.data); free(groups[i].buffer.data); }
    free(inline_scratch.data);
    return NULL;
}
static void scheduler_init(void)
{
    for (; worker_count < DS_WORKERS; ++worker_count)
        if (pthread_create(&worker_threads[worker_count], NULL, decode_worker, NULL)) break;
    if (!pthread_create(&scheduler_thread, NULL, scheduler_main, NULL)) scheduler_ok = true;
    else {
        pthread_mutex_lock(&work_lock); workers_stop = true;
        pthread_cond_broadcast(&work_ready); pthread_mutex_unlock(&work_lock);
        for (unsigned i = 0; i < worker_count; ++i) pthread_join(worker_threads[i], NULL);
        worker_count = 0;
    }
}
/* The loader must stop guest calls before unloading this module. */
__attribute__((destructor)) static void scheduler_shutdown(void)
{
    if (!scheduler_ok) return;
    pthread_mutex_lock(&scheduler_lock); scheduler_stop = true;
    pthread_cond_signal(&scheduler_ready); pthread_mutex_unlock(&scheduler_lock);
    pthread_join(scheduler_thread, NULL);
    pthread_mutex_lock(&work_lock); workers_stop = true;
    pthread_cond_broadcast(&work_ready); pthread_mutex_unlock(&work_lock);
    for (unsigned i = 0; i < worker_count; ++i) pthread_join(worker_threads[i], NULL);
}

/* Caller holds queue lock. Snapshot PFNs on the guest submitting thread,
 * never from a delayed worker. The scheduler reference keeps the queue alive. */
static void submit_locked(struct storage_queue *queue)
{
    if (queue->count == queue->submitted) return;
    for (size_t i = queue->submitted; i < queue->count; ++i) {
        struct queue_entry *entry = queue_at(queue, i);
        snapshot_destination_pages(entry);
        if (!entry->is_status && !(entry->request.options & DS_SOURCE_MEMORY) &&
            entry->request.source.file && entry->request_error == S_OK) {
            entry->fd = retain_file(entry->request.source.file);
            if (entry->fd < 0) entry->request_error = DS_E_FAIL;
        }
    }
    queue->submitted = queue->count;
    if (!queue->scheduled) {
        queue->scheduled = true;
        com_add_ref(&queue->base);
        push_ready(queue);
    }
}
static struct queue_entry *append_entry(struct storage_queue *queue)
{
    while (queue->count >= (size_t)queue->desc.capacity - 1u) {
        if (!(queue->desc.options & 1)) submit_locked(queue);
        if (queue->count >= (size_t)queue->desc.capacity - 1u)
            pthread_cond_wait(&queue->space, &queue->lock);
    }
    struct queue_entry *entry = queue_at(queue, queue->count++);
    *entry = (struct queue_entry){ .fd = -1 };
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
    if (!(request->options & DS_SOURCE_MEMORY) && request->source.file) {
        com_add_ref(&request->source.file->base);
    }
    if (!(queue->desc.options & 1) && queue->count - queue->submitted >= queue->desc.capacity / 2u)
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
    if (!(queue->desc.options & 1) && queue->count - queue->submitted >= queue->desc.capacity / 2u)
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
        struct queue_entry *entry = &queue->entries[(queue->head + i) % queue->desc.capacity];
        if (entry->is_status)
            atomic_store_explicit(&entry->status->entries[entry->index],
                                  DS_E_ABORT, memory_order_release);
        release_entry(entry);
    }
    pthread_cond_destroy(&queue->space);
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
    if (pthread_cond_init(&queue->space, NULL) != 0) {
        pthread_mutex_destroy(&queue->lock);
        com_release(&queue->base);
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);
    }
    pthread_once(&scheduler_once, scheduler_init);
    if (!scheduler_ok) {
        pthread_cond_destroy(&queue->space);
        pthread_mutex_destroy(&queue->lock);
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
