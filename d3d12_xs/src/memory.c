#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/debug/frame_capture.h"
#include "internal/memory.h"

/* Queue #31: software GPU page mappings, independent of the registered
 * page-pool handle. The ABI supplies the pool base and page count directly. */
#define XBOX_GPU_PAGE_SIZE UINT64_C(0x10000)

#define XBOX_MAPPING_LIMIT (1u << 20)

/* Only D3D12-owned mmap ranges participate. Guest supplied memory and XMem
 * allocations still use fault-checked I/O: a GPU mapping is not a lifetime pin. */
struct owned_host_range {
    uintptr_t base;
    size_t size;
};

/* A wait can depend on another queue or a guest CPU thread. Never hold
 * page_mapping_lock while waiting for the producer to make progress. */
#define GPU_WAIT_TIMEOUT_NS UINT64_C(120000000000)

#define GPU_WAIT_POLL_NS 1000000L

pthread_rwlock_t page_mapping_lock = PTHREAD_RWLOCK_INITIALIZER;

static pthread_rwlock_t owned_host_lock = PTHREAD_RWLOCK_INITIALIZER;

static struct owned_host_range *owned_host_ranges;

static size_t owned_host_count;

static size_t owned_host_capacity;

static size_t owned_host_lower(uintptr_t base)
{
    size_t lo = 0, hi = owned_host_count;
    while (lo < hi) {
        size_t m = lo + (hi - lo) / 2;
        if (owned_host_ranges[m].base < base)
            lo = m + 1;
        else
            hi = m;
    }
    return lo;
}

void owned_host_register(void *ptr, size_t size)
{
    uintptr_t base = (uintptr_t)ptr;
    if (!base || !size || size > UINTPTR_MAX - base)
        return;
    pthread_rwlock_wrlock(&owned_host_lock);
    size_t i = owned_host_lower(base);
    if (owned_host_count == owned_host_capacity) {
        size_t cap = owned_host_capacity ? owned_host_capacity * 2 : 64;
        if (cap < owned_host_capacity || cap > SIZE_MAX / sizeof(*owned_host_ranges))
            goto done;
        void *p = realloc(owned_host_ranges, cap * sizeof(*owned_host_ranges));
        if (!p)
            goto done;
        owned_host_ranges = p;
        owned_host_capacity = cap;
    }
    if ((i && owned_host_ranges[i - 1].size > base - owned_host_ranges[i - 1].base) ||
        (i < owned_host_count && size > owned_host_ranges[i].base - base))
        goto done;
    memmove(owned_host_ranges + i + 1, owned_host_ranges + i, (owned_host_count - i) * sizeof(*owned_host_ranges));
    owned_host_ranges[i] = (struct owned_host_range){base, size};
    ++owned_host_count;
done:
    pthread_rwlock_unlock(&owned_host_lock);
}

void owned_host_unmap(void *ptr, size_t size)
{
    pthread_rwlock_wrlock(&owned_host_lock);
    size_t i = owned_host_lower((uintptr_t)ptr);
    if (i < owned_host_count && owned_host_ranges[i].base == (uintptr_t)ptr) {
        --owned_host_count;
        memmove(owned_host_ranges + i, owned_host_ranges + i + 1, (owned_host_count - i) * sizeof(*owned_host_ranges));
    }
    munmap(ptr, size);
    pthread_rwlock_unlock(&owned_host_lock);
}

static bool owned_host_read(uint64_t address, void *buffer, size_t size)
{
    if (!address || size > UINTPTR_MAX - address)
        return false;
    pthread_rwlock_rdlock(&owned_host_lock);
    size_t i = owned_host_lower((uintptr_t)address);
    if (i == owned_host_count || owned_host_ranges[i].base != address) {
        if (!i)
            goto miss;
        --i;
    }
    const struct owned_host_range *r = &owned_host_ranges[i];
    size_t off = (size_t)(address - r->base);
    if (off > r->size || size > r->size - off)
        goto miss;
    memcpy(buffer, (const void *)(uintptr_t)address, size);
    pthread_rwlock_unlock(&owned_host_lock);
    return true;
miss:
    pthread_rwlock_unlock(&owned_host_lock);
    return false;
}

static size_t
page_mapping_slot(struct xbox_page_mapping *table, size_t capacity, uint64_t destination)
{
    uint64_t hash = destination >> 16;
    hash ^= hash >> 30;
    hash *= UINT64_C(0xbf58476d1ce4e5b9);
    hash ^= hash >> 27;
    hash *= UINT64_C(0x94d049bb133111eb);
    hash ^= hash >> 31;

    size_t slot = (size_t)hash & (capacity - 1);
    while (table[slot].destination && table[slot].destination != destination)
        slot = (slot + 1) & (capacity - 1);
    return slot;
}

static bool page_mapping_reserve(struct xbox_device *device, size_t extra)
{
    if (extra > SIZE_MAX - device->mapping_count)
        return false;

    size_t needed = device->mapping_count + extra;
    size_t capacity = device->mapping_capacity ? device->mapping_capacity : 256;

    while (needed > capacity / 2) {
        if (capacity > SIZE_MAX / 2 / sizeof(struct xbox_page_mapping))
            return false;
        capacity *= 2;
    }

    if (capacity == device->mapping_capacity)
        return true;

    struct xbox_page_mapping *table = calloc(capacity, sizeof(*table));
    if (!table)
        return false;

    for (size_t i = 0; i < device->mapping_capacity; ++i) {
        struct xbox_page_mapping entry = device->mappings[i];
        if (entry.destination)
            table[page_mapping_slot(table, capacity, entry.destination)] = entry;
    }

    free(device->mappings);
    device->mappings = table;
    device->mapping_capacity = capacity;
    return true;
}

bool page_mapping_read(void *out, uint64_t address, size_t size)
{
    if (!address || size > UINT64_MAX - address)
        return false;

    if (owned_host_read(address, out, size))
        return true;
    struct iovec local = {out, size};
    struct iovec remote = {(void *)(uintptr_t)address, size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
}

void PE_MS_ABI
queue_copy_page_mappings_batch_x(struct xbox_command_queue *queue,
                                 uint32_t batch_count,
                                 const struct xbox_page_mapping_batch *batches,
                                 uint64_t pool,
                                 uint32_t pool_pages,
                                 uint32_t flags)
{
    struct xbox_device *device = (struct xbox_device *)queue->base.parent;
    struct xbox_page_mapping *updates = NULL;
    size_t used = 0, capacity = 0, pages = 0, ranges = 0;
    const char *failure = "invalid batch";

    log_info("D3D12CommandQueue::CopyPageMappingsBatchX: "
             "caller=%p queue=%p batches=%u descriptors=%p "
             "pool=0x%llx pool_pages=%u flags=0x%x",
             __builtin_return_address(0),
             (void *)queue,
             batch_count,
             (const void *)batches,
             (unsigned long long)pool,
             pool_pages,
             flags);

    if (!batch_count)
        return;

    if (!device || !batches || batch_count > XBOX_MAPPING_LIMIT ||
        (pool & (XBOX_GPU_PAGE_SIZE - 1)) ||
        (uint64_t)pool_pages * XBOX_GPU_PAGE_SIZE > UINT64_MAX - pool)
        goto fail;

    /* Snapshot and validate every range before changing the device map.
     * The guest can release the descriptor arrays as soon as we return. */
    for (uint32_t i = 0; i < batch_count; ++i) {
        struct xbox_page_mapping_batch batch;
        uint64_t address = (uintptr_t)batches;
        uint64_t offset = (uint64_t)i * sizeof(batch);

        if (offset > UINT64_MAX - address ||
            !page_mapping_read(&batch, address + offset, sizeof(batch)))
            goto fail;

        uint64_t dst = batch.destination;
        if (!dst || (dst & (XBOX_GPU_PAGE_SIZE - 1)) ||
            batch.range_count > XBOX_MAPPING_LIMIT - ranges)
            goto fail;

        ranges += batch.range_count;

        for (uint32_t j = 0; j < batch.range_count; ++j) {
            struct xbox_page_mapping_range range;
            address = (uintptr_t)batch.ranges;
            offset = (uint64_t)j * sizeof(range);

            if (!address || offset > UINT64_MAX - address ||
                !page_mapping_read(&range, address + offset, sizeof(range)))
                goto fail;

            uint64_t bytes = (uint64_t)range.count * XBOX_GPU_PAGE_SIZE;
            if (range.kind > 3 || range.count > XBOX_MAPPING_LIMIT - pages ||
                bytes > UINT64_MAX - dst)
                goto fail;

            pages += range.count;

            log_dbg("CopyPageMappingsBatchX: batch=%u range=%u "
                    "dst=0x%llx kind=%u start=%u count=%u",
                    i,
                    j,
                    (unsigned long long)dst,
                    range.kind,
                    range.start,
                    range.count);

            if (!range.count || range.kind == 3) {
                dst += bytes;
                continue;
            }

            if (range.kind <= 1 && (!pool || range.start >= pool_pages ||
                                    (range.kind == 0 && range.count > pool_pages - range.start))) {
                failure = "pool range out of bounds";
                goto fail;
            }

            size_t needed = used + range.count;
            if (needed > capacity) {
                size_t next = capacity ? capacity : 256;
                while (next < needed)
                    next *= 2;

                void *memory = realloc(updates, next * sizeof(*updates));
                if (!memory) {
                    failure = "out of memory";
                    goto fail;
                }
                updates = memory;
                capacity = next;
            }

            for (uint32_t k = 0; k < range.count; ++k) {
                uint64_t source = 0;
                if (range.kind <= 1)
                    source = pool + ((uint64_t)range.start + (range.kind == 0 ? k : 0)) *
                                        XBOX_GPU_PAGE_SIZE;

                updates[used++] = (struct xbox_page_mapping){dst, source};
                dst += XBOX_GPU_PAGE_SIZE;
            }
        }
    }

    pthread_rwlock_wrlock(&page_mapping_lock);

    if (used && !page_mapping_reserve(device, used)) {
        pthread_rwlock_unlock(&page_mapping_lock);
        failure = "out of memory growing device map";
        goto fail;
    }

    size_t mapped = 0, unmapped = 0;
    for (size_t i = 0; i < used; ++i) {
        struct xbox_page_mapping entry = updates[i];
        size_t slot =
            page_mapping_slot(device->mappings, device->mapping_capacity, entry.destination);
        if (!device->mappings[slot].destination)
            ++device->mapping_count;

        device->mappings[slot] = entry;
        if (entry.source)
            ++mapped;
        else
            ++unmapped;
    }

    size_t total = device->mapping_count;
    pthread_rwlock_unlock(&page_mapping_lock);
    fc_mapping(queue, updates, used);
    free(updates);

    log_info("CopyPageMappingsBatchX: mapped=%zu unmapped=%zu "
             "preserved=%zu tracked=%zu (software map only)",
             mapped,
             unmapped,
             pages - used,
             total);
    return;

fail:
    free(updates);
    log_err("CopyPageMappingsBatchX: %s; no mappings applied", failure);
    PATCH_ABORT();
}

static uint64_t gpu_timestamp_now(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        PATCH_ABORT();

    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

/* Resolve the device's GPU VA map before touching host memory.
 * Caller holds page_mapping_lock for the entire deferred operation. A missing
 * entry means a direct host address; an explicit unmap must not fall back. */
static bool gpu_memory_transfer_locked(
    struct xbox_device *device, uint64_t address, void *buffer, size_t size, bool write)
{
    if (!device || !address || size > UINT64_MAX - address)
        return false;

    unsigned char *bytes = buffer;
    while (size) {
        uint64_t page = address & ~(XBOX_GPU_PAGE_SIZE - 1);
        uint64_t offset = address - page;
        size_t chunk = (size_t)(XBOX_GPU_PAGE_SIZE - offset);
        if (chunk > size)
            chunk = size;

        uint64_t host = address;
        if (device->mapping_capacity) {
            size_t slot = page_mapping_slot(device->mappings, device->mapping_capacity, page);
            const struct xbox_page_mapping *entry = &device->mappings[slot];
            if (entry->destination && entry->destination == page) {
                if (!entry->source || entry->source > UINT64_MAX - offset) {
                    log_err("GPU VA unmapped: address=0x%llx", (unsigned long long)address);
                    return false;
                }
                host = entry->source + offset;
            }
        }
        /* Combine adjacent pages if their resolved host addresses are
         * contiguous. This avoids one process_vm_* syscall per GPU page. */
        while (chunk < size && chunk < 16u * 1024u * 1024u && chunk <= UINT64_MAX - host) {
            uint64_t next = address + chunk, nhost = next;
            if (next & (XBOX_GPU_PAGE_SIZE - 1))
                break;
            if (device->mapping_capacity) {
                size_t slot = page_mapping_slot(device->mappings, device->mapping_capacity, next);
                const struct xbox_page_mapping *entry = &device->mappings[slot];
                if (entry->destination && entry->destination == next) {
                    if (!entry->source)
                        break;
                    nhost = entry->source;
                }
            }
            if (nhost != host + chunk)
                break;
            size_t extra = size - chunk;
            if (extra > XBOX_GPU_PAGE_SIZE)
                extra = XBOX_GPU_PAGE_SIZE;
            chunk += extra;
        }
        if (chunk > UINT64_MAX - host)
            return false;

        struct iovec local = {bytes, chunk};
        struct iovec remote = {(void *)(uintptr_t)host, chunk};
        ssize_t result = (!write && owned_host_read(host, bytes, chunk)) ? (ssize_t)chunk : (write ? process_vm_writev(getpid(), &local, 1, &remote, 1, 0) : process_vm_readv(getpid(), &local, 1, &remote, 1, 0));
        if (result != (ssize_t)chunk) {
            log_err("GPU VA %s failed: guest=0x%llx host=0x%llx size=%zu result=%zd",
                    write ? "write" : "read",
                    (unsigned long long)address,
                    (unsigned long long)host,
                    chunk,
                    result);
            return false;
        }
        address += chunk;
        bytes += chunk;
        size -= chunk;
    }
    return true;
}

static bool execute_gpu_wait(struct xbox_device *device, const struct deferred_gpu_write *op)
{
    if (op->width != 4 && op->width != 8) {
        log_warn("GPU wait: invalid width=%u", op->width);
        return false;
    }
    if (op->comparison < 1 || op->comparison > 8) {
        log_warn("GPU wait: unknown comparison=%u", op->comparison);
        return false;
    }

    const uint64_t reference = op->value & op->mask;
    uint64_t polls = 0;
    const struct timespec delay = {.tv_sec = 0, .tv_nsec = GPU_WAIT_POLL_NS};

    for (;;) {
        uint64_t value = 0;
        pthread_rwlock_rdlock(&page_mapping_lock);
        bool readable = gpu_memory_transfer_locked(device, op->address, &value, op->width, false);
        pthread_rwlock_unlock(&page_mapping_lock);

        if (!readable) {
            log_warn("GPU wait: inaccessible address=0x%llx", (unsigned long long)op->address);
            return false;
        }

        value &= op->mask;
        bool satisfied;
        switch (op->comparison) {
        case 1:
            satisfied = false;
            break;
        case 2:
            satisfied = value < reference;
            break;
        case 3:
            satisfied = value == reference;
            break;
        case 4:
            satisfied = value <= reference;
            break;
        case 5:
            satisfied = value > reference;
            break;
        case 6:
            satisfied = value != reference;
            break;
        case 7:
            satisfied = value >= reference;
            break;
        case 8:
            satisfied = true;
            break;
        default:
            return false;
        }

        if (satisfied) {
            log_info("GPU wait: address=0x%llx current=0x%llx "
                     "reference=0x%llx comparison=%u satisfied=1",
                     (unsigned long long)op->address,
                     (unsigned long long)value,
                     (unsigned long long)reference,
                     op->comparison);
            return true;
        }

        if (op->comparison == 1 || ++polls >= GPU_WAIT_TIMEOUT_NS / GPU_WAIT_POLL_NS) {
            log_err("GPU wait %s: address=0x%llx current=0x%llx "
                    "reference=0x%llx comparison=%u mask=0x%llx",
                    op->comparison == 1 ? "never satisfied" : "timed out",
                    (unsigned long long)op->address,
                    (unsigned long long)value,
                    (unsigned long long)reference,
                    op->comparison,
                    (unsigned long long)op->mask);
            return false;
        }

        if (nanosleep(&delay, NULL) != 0 && errno != EINTR) {
            log_err("GPU wait: nanosleep failed: %s", strerror(errno));
            return false;
        }
    }
}

static bool execute_gpu_bulk(struct xbox_device *device, const struct deferred_gpu_write *op)
{
    unsigned char buf[4096];
    if ((op->bulk_kind != 1 && op->bulk_kind != 2) || !op->size ||
        op->size > UINT64_MAX - op->address ||
        (op->bulk_kind == 1 && op->size > UINT64_MAX - op->source))
        return false;
    bool backward =
        op->bulk_kind == 1 && op->address > op->source && op->address - op->source < op->size;
    if (op->bulk_kind == 2)
        for (size_t i = 0; i < sizeof(buf); ++i)
            buf[i] = op->pattern[i % 16];
    for (uint64_t done = 0; done < op->size;) {
        size_t n = op->size - done > sizeof(buf) ? sizeof(buf) : (size_t)(op->size - done);
        uint64_t off = backward ? op->size - done - n : done;
        if (op->bulk_kind == 1 &&
            !gpu_memory_transfer_locked(device, op->source + off, buf, n, false))
            return false;
        if (!gpu_memory_transfer_locked(device, op->address + off, buf, n, true))
            return false;
        done += n;
    }
    return true;
}

static bool execute_gpu_write_locked(struct xbox_device *device,
                                     const struct deferred_gpu_write *write)
{
    if (write->bulk_kind)
        return execute_gpu_bulk(device, write);

    uint64_t value = write->value;

    if (write->width != 4 && write->width != 8)
        return false;

    if ((write->flags & 3) && write->width == 8)
        value = gpu_timestamp_now();
    else if (write->flags != 0)
        return false;

    if (!gpu_memory_transfer_locked(device, write->address, &value, write->width, true)) {
        log_err("GPU write failed: address=0x%llx width=%u",
                (unsigned long long)write->address,
                write->width);

        return false;
    }

    log_info("GPU write executed: address=0x%llx "
             "value=0x%llx width=%u",
             (unsigned long long)write->address,
             (unsigned long long)value,
             write->width);

    return true;
}

bool execute_gpu_write(struct xbox_device *device, const struct deferred_gpu_write *write)
{
    if (!write->bulk_kind && write->is_wait)
        return execute_gpu_wait(device, write);

    pthread_rwlock_wrlock(&page_mapping_lock);
    bool result = execute_gpu_write_locked(device, write);
    pthread_rwlock_unlock(&page_mapping_lock);
    return result;
}

int32_t PE_MS_ABI device_register_page_pool_x(struct xbox_device *device,
                                              uint64_t address,
                                              uint32_t page_count,
                                              void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (!address || !page_count || (address & 0xffff))
        PATCH_RETURN_ERROR(E_INVALIDARG);

    struct xbox_page_pool *pool = &device->page_pool;

    if (pool->page_count != 0 && (pool->address != address || pool->page_count != page_count)) {
        log_err("RegisterPagePoolX: multiple pools not supported");
        return E_NOTIMPL;
    }

    pool->address = address;
    pool->page_count = page_count;

    *out = pool;

    log_info("D3D12Device::RegisterPagePoolX: "
             "caller=%p device=%p address=0x%llx "
             "pages=%u size=0x%llx handle=%p",
             __builtin_return_address(0),
             (void *)device,
             (unsigned long long)address,
             page_count,
             (unsigned long long)page_count * 0x10000ull,
             *out);

    return S_OK;
}

int32_t PE_MS_ABI device_unregister_page_pool_x(struct xbox_device *device, uint64_t handle)
{
    /* Existing loader #74 returns a pointer; XCL documents a zero-based index.
     * Keep the observed registration path and accept either representation. */
    if (!device->page_pool.page_count || (handle != 0 && handle != (uintptr_t)&device->page_pool))
        PATCH_RETURN_ERROR(E_INVALIDARG);
    device->page_pool = (struct xbox_page_pool){0};
    log_info("UnregisterPagePoolX: handle=%#llx", (unsigned long long)handle);
    return S_OK;
}

bool native_guest_read(void *ctx, uint64_t va, void *dst, size_t n)
{
    pthread_rwlock_rdlock(&page_mapping_lock);
    bool ok = gpu_memory_transfer_locked(ctx, va, dst, n, false);
    pthread_rwlock_unlock(&page_mapping_lock);
    return ok;
}

/* Read only requested ranges. One shared map lock and a bounded gather syscall
 * per group, including noncontiguous palettes. No reads into Vulkan mappings. */
bool native_guest_gather(struct xbox_device *dev, const struct native_read_range *ranges, size_t count)
{
    enum { BATCH = 256 };
    struct iovec local[BATCH], remote[BATCH];
    unsigned n = 0;
    size_t total = 0;
    bool ok = false;
    if (!dev)
        return false;
    pthread_rwlock_rdlock(&page_mapping_lock);
    for (size_t i = 0; i < count; i++) {
        uint64_t va = ranges[i].va;
        unsigned char *dst = ranges[i].dst;
        size_t left = ranges[i].bytes;
        if (!va || left > UINT64_MAX - va)
            goto done;
        while (left) {
            uint64_t page = va & ~(XBOX_GPU_PAGE_SIZE - 1), off = va - page, host = va;
            size_t chunk = (size_t)(XBOX_GPU_PAGE_SIZE - off);
            if (chunk > left)
                chunk = left;
            if (dev->mapping_capacity) {
                size_t slot = page_mapping_slot(dev->mappings, dev->mapping_capacity, page);
                const struct xbox_page_mapping *e = &dev->mappings[slot];
                if (e->destination && e->destination == page) {
                    if (!e->source || e->source > UINT64_MAX - off)
                        goto done;
                    host = e->source + off;
                }
            }
            if (chunk > UINT64_MAX - host)
                goto done;
            if (!owned_host_read(host, dst, chunk)) {
                if (n && (uintptr_t)local[n - 1].iov_base + local[n - 1].iov_len == (uintptr_t)dst &&
                    (uintptr_t)remote[n - 1].iov_base + remote[n - 1].iov_len == host) {
                    local[n - 1].iov_len += chunk;
                    remote[n - 1].iov_len += chunk;
                } else {
                    local[n] = (struct iovec){dst, chunk};
                    remote[n] = (struct iovec){(void *)(uintptr_t)host, chunk};
                    ++n;
                }
                total += chunk;
                if (n == BATCH) {
                    if (process_vm_readv(getpid(), local, n, remote, n, 0) != (ssize_t)total)
                        goto done;
                    n = 0;
                    total = 0;
                }
            }
            va += chunk;
            dst += chunk;
            left -= chunk;
        }
    }
    ok = !n || process_vm_readv(getpid(), local, n, remote, n, 0) == (ssize_t)total;
done:
    pthread_rwlock_unlock(&page_mapping_lock);
    return ok;
}
