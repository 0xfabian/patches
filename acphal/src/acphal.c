#define _GNU_SOURCE

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"

#define ACP_INVALID_ARGUMENT ((int32_t)UINT32_C(0x80070057))
#define ACP_OUT_OF_MEMORY ((int32_t)UINT32_C(0x8007000e))
#define ACP_NOT_IMPLEMENTED ((int32_t)UINT32_C(0x80004001))
#define ACP_UNEXPECTED ((int32_t)UINT32_C(0x8000ffff))

/* IAcpHal interface. Slot zero is Connect, not IUnknown::QueryInterface. */
enum { ACP_HAL_DISCOVERY_SLOTS = 512 };

struct acp_hal {
    uintptr_t *vtable;
    uintptr_t methods[ACP_HAL_DISCOVERY_SLOTS];
    void *sentinels;
    pthread_mutex_t lock;
    uint32_t command_capacity;
    uint32_t message_capacity;
    uint32_t registered_messages;
};

static int32_t PE_MS_ABI acp_hal_connect(struct acp_hal *hal, uint32_t commands, uint32_t messages)
{
    if (commands == 0 || messages == 0)
        PATCH_RETURN_ERROR(ACP_INVALID_ARGUMENT);

    pthread_mutex_lock(&hal->lock);
    if (hal->command_capacity != 0) {
        pthread_mutex_unlock(&hal->lock);
        PATCH_RETURN_ERROR(ACP_UNEXPECTED);
    }

    hal->command_capacity = commands;
    hal->message_capacity = messages;
    pthread_mutex_unlock(&hal->lock);
    log_info("IAcpHal::Connect: %u commands, %u messages", commands, messages);
    return 0;
}

static int32_t PE_MS_ABI acp_hal_disconnect(struct acp_hal *hal)
{
    pthread_mutex_lock(&hal->lock);
    hal->command_capacity = 0;
    hal->message_capacity = 0;
    hal->registered_messages = 0;
    pthread_mutex_unlock(&hal->lock);
    return 0;
}

static int32_t PE_MS_ABI acp_hal_submit(struct acp_hal *hal, uint32_t command, uint64_t id, uint32_t frame, const uint32_t *data, uint32_t notification)
{
    /* Startup registers mask 0xc0 for immediate processing. Timed commands,
     * completion messages and notification writes need a working DSP queue. */
    if (command != 2 || frame != UINT32_MAX || notification != 0 || data == NULL || *data != 0xc0) {
        log_err("IAcpHal::SubmitCommand: unsupported command %#x, id %#llx, frame %#x, notification %#x", command, (unsigned long long)id, frame, notification);
        return ACP_NOT_IMPLEMENTED;
    }

    pthread_mutex_lock(&hal->lock);
    if (hal->command_capacity == 0) {
        pthread_mutex_unlock(&hal->lock);
        PATCH_RETURN_ERROR(ACP_UNEXPECTED);
    }

    hal->registered_messages |= *data;
    pthread_mutex_unlock(&hal->lock);
    log_info("IAcpHal::SubmitCommand: registered message mask %#x", *data);
    return 0;
}

static int32_t PE_MS_ABI acp_hal_release(struct acp_hal *hal)
{
    munmap(hal->sentinels, sizeof(hal->methods));
    pthread_mutex_destroy(&hal->lock);
    free(hal);
    return 0;
}

/* AcpHalCreate publishes an interface through RCX. The startup caller reloads
 * that pointer and invokes slots 0 and 2. Shutdown invokes slots 1 and 5. */
static int32_t PE_MS_ABI AcpHalCreate(struct acp_hal **out)
{
    struct acp_hal *hal;
    char name[96];
    int fd;

    if (out == NULL)
        PATCH_RETURN_ERROR((int32_t)UINT32_C(0x80004003));

    *out = NULL;
    hal = calloc(1, sizeof(*hal));
    if (hal == NULL)
        PATCH_RETURN_ERROR(ACP_OUT_OF_MEMORY);

    hal->vtable = hal->methods;
    snprintf(name, sizeof(name), "com:IAcpHal:%lx:%lx", (unsigned long)(uintptr_t)hal, (unsigned long)(uintptr_t)hal->methods);
    fd = memfd_create(name, MFD_CLOEXEC);
    if (fd < 0)
        goto fail;

    hal->sentinels = MAP_FAILED;
    if (ftruncate(fd, sizeof(hal->methods)) == 0)
        hal->sentinels = mmap(NULL, sizeof(hal->methods), PROT_NONE, MAP_PRIVATE, fd, 0);

    close(fd);
    if (hal->sentinels == MAP_FAILED)
        goto fail;

    if (pthread_mutex_init(&hal->lock, NULL) != 0) {
        munmap(hal->sentinels, sizeof(hal->methods));
        goto fail;
    }

    /* The supervisor reports the interface and slot from this mapping name. */
    for (size_t i = 0; i < ACP_HAL_DISCOVERY_SLOTS; ++i)
        hal->methods[i] = (uintptr_t)hal->sentinels + i * sizeof(uintptr_t);

    hal->methods[0] = (uintptr_t)acp_hal_connect;
    hal->methods[1] = (uintptr_t)acp_hal_disconnect;
    hal->methods[2] = (uintptr_t)acp_hal_submit;
    hal->methods[5] = (uintptr_t)acp_hal_release;
    *out = hal;
    log_info("AcpHalCreate: created IAcpHal at %p", (void *)hal);
    return 0;

fail:
    free(hal);
    PATCH_RETURN_ERROR((int32_t)UINT32_C(0x80004005));
}

/*
 * The title requests a process-wide heap. Both arguments are byte sizes.
 * We pool the two budgets for CPU allocations until the APU memory classes
 * and address translation are understood. mmap commits pages on first touch.
 */
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *heap_base;
static size_t heap_size;

struct apu_allocation {
    size_t offset;
    size_t size;
    struct apu_allocation *next;
};

static struct apu_allocation *allocations;

/* Synthetic byte-addressed APU VA space. Reserve zero as an invalid address.
 * This base preserves the low bits of ordinary page-aligned CPU allocations
 * for the observed 64/128/2048-byte alignments. It is not a hardware address. */
#define APU_ADDRESS_BASE UINT32_C(0x10000)

/* All helpers below require heap_lock. Never dereference a guest address. */
static bool apu_live_offset(size_t offset)
{
    if (!heap_base || offset >= heap_size)
        return false;
    for (const struct apu_allocation *a = allocations; a; a = a->next) {
        if (offset < a->offset)
            break;
        if (offset - a->offset < a->size)
            return true;
    }
    return false;
}

static uint32_t apu_map_virtual_locked(const void *address)
{
    uintptr_t p = (uintptr_t)address, base = (uintptr_t)heap_base;
    if (!address || !heap_base || p < base)
        return 0;
    size_t offset = p - base;
    if (offset > UINT32_MAX - APU_ADDRESS_BASE || !apu_live_offset(offset))
        return 0;
    return APU_ADDRESS_BASE + (uint32_t)offset;
}

/* The observed constants are powers of two; alignment is inferred rather
 * than a confirmed official ABI. Returning a full 0/1 also supports AL tests. */
static uint32_t PE_MS_ABI ApuIsVirtualAddressValid(const void *address, uint32_t alignment)
{
    if (alignment == 0)
        alignment = 1;
    if ((alignment & (alignment - 1u)) != 0 ||
        ((uintptr_t)address & (alignment - 1u)) != 0)
        return 0;
    pthread_mutex_lock(&heap_lock);
    uint32_t apu = apu_map_virtual_locked(address);
    uint32_t valid = apu != 0 && (apu & (alignment - 1u)) == 0;
    pthread_mutex_unlock(&heap_lock);
    return valid;
}

static uint32_t PE_MS_ABI ApuMapVirtualAddress(const void *address)
{
    pthread_mutex_lock(&heap_lock);
    uint32_t apu = apu_map_virtual_locked(address);
    pthread_mutex_unlock(&heap_lock);
    return apu;
}

static void *PE_MS_ABI ApuMapApuAddress(uint32_t address)
{
    if (address < APU_ADDRESS_BASE)
        return NULL;
    size_t offset = address - APU_ADDRESS_BASE;
    pthread_mutex_lock(&heap_lock);
    void *result = apu_live_offset(offset) ? heap_base + offset : NULL;
    pthread_mutex_unlock(&heap_lock);
    return result;
}

static int32_t PE_MS_ABI ApuCreateHeap(uint32_t first_size, uint32_t second_size)
{
    size_t size = (size_t)first_size + second_size;
    void *base;
    int32_t status = 0;

    if (size == 0 || size > (uint64_t)UINT32_MAX - APU_ADDRESS_BASE + 1)
        PATCH_RETURN_ERROR(ACP_INVALID_ARGUMENT);

    pthread_mutex_lock(&heap_lock);
    if (heap_base != NULL) {
        status = ACP_UNEXPECTED;
    } else {
        base = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) {
            status = ACP_OUT_OF_MEMORY;
        } else {
            heap_base = base;
            heap_size = size;
        }
    }
    pthread_mutex_unlock(&heap_lock);

    if (status == 0)
        log_info("ApuCreateHeap: reserved %#zx bytes (requests %#x and %#x)", size, first_size, second_size);
    else
        PATCH_LOG(err, "ApuCreateHeap: caller=%p requests=%#x/%#x status=%#x",
                  __builtin_return_address(0), first_size, second_size, (unsigned)status);

    return status;
}

/* With the lock held, find an aligned gap in the address-ordered live list. */
static int32_t allocate_from_heap(void **out, uint32_t size, uint32_t alignment)
{
    struct apu_allocation **link = &allocations;
    size_t offset = 0;

    if (heap_base == NULL)
        PATCH_RETURN_ERROR(ACP_UNEXPECTED);

    for (;;) {
        size_t limit = *link != NULL ? (*link)->offset : heap_size;
        size_t padding = -(uintptr_t)(heap_base + offset) & (alignment - 1u);
        size_t available = limit - offset;

        if (padding <= available && size <= available - padding) {
            struct apu_allocation *entry = malloc(sizeof(*entry));

            if (entry == NULL)
                PATCH_RETURN_ERROR(ACP_OUT_OF_MEMORY);

            entry->offset = offset + padding;
            entry->size = size;
            entry->next = *link;
            *link = entry;
            *out = heap_base + entry->offset;
            return 0;
        }

        if (*link == NULL)
            PATCH_RETURN_ERROR(ACP_OUT_OF_MEMORY);

        offset = (*link)->offset + (*link)->size;
        link = &(*link)->next;
    }
}

/*
 * The startup wrapper passes an output slot in RCX and an allocation mode
 * in the fifth argument. Its consumer reloads the pointer from that slot.
 */
static int32_t PE_MS_ABI ApuAlloc(
    void **out,
    uint32_t *optional_output,
    uint32_t size,
    uint32_t alignment,
    uint32_t mode)
{
    int32_t status;

    log_dbg(
        "ApuAlloc: caller=%p out=%p optional_output=%p "
        "size=%#x alignment=%#x mode=%u",
        __builtin_return_address(0),
        (void *)out,
        (void *)optional_output,
        size,
        alignment,
        mode
    );

    if (out == NULL || size == 0 || alignment == 0 ||
        (alignment & (alignment - 1)) != 0) {
        log_err("ApuAlloc: invalid arguments");
        return ACP_INVALID_ARGUMENT;
    }

    if (mode != 1 && mode != 2) {
        log_err(
            "ApuAlloc: unsupported mode=%u optional_output=%p",
            mode,
            (void *)optional_output
        );
        return ACP_NOT_IMPLEMENTED;
    }

    pthread_mutex_lock(&heap_lock);

    *out = NULL;
    if (optional_output)
        *optional_output = 0;
    status = allocate_from_heap(out, size, alignment);
    if (status == 0 && optional_output)
        *optional_output = apu_map_virtual_locked(*out);

    if (status != 0) {
        log_err(
            "ApuAlloc: allocation failed: status=%#x "
            "size=%#x alignment=%#x mode=%u "
            "heap_base=%p heap_size=%#zx",
            (unsigned)status,
            size,
            alignment,
            mode,
            (void *)heap_base,
            heap_size
        );
    }

    pthread_mutex_unlock(&heap_lock);

    if (status == 0) {
        log_dbg(
            "ApuAlloc: allocated %#x bytes aligned to %#x "
            "at %p mode=%u",
            size,
            alignment,
            *out,
            mode
        );
    }

    return status;
}

static void PE_MS_ABI ApuFree(void *address)
{
    struct apu_allocation **link;

    pthread_mutex_lock(&heap_lock);
    for (link = &allocations; *link != NULL; link = &(*link)->next) {
        struct apu_allocation *entry = *link;

        if (heap_base + entry->offset == address) {
            *link = entry->next;
            free(entry);
            pthread_mutex_unlock(&heap_lock);
            return;
        }
    }
    pthread_mutex_unlock(&heap_lock);
    if (address != NULL)
        PATCH_LOG(err, "ApuFree: caller=%p unknown allocation=%p", __builtin_return_address(0), address);
}

/* Only the startup pool of 64-byte records has been identified. */
struct shape_contexts {
    uint32_t other_counts[4];
    uint32_t count;
    uint32_t remaining_count;
    uint8_t unknown[0x20];
    void *records;
};

_Static_assert(offsetof(struct shape_contexts, count) == 0x10, "count offset");
_Static_assert(offsetof(struct shape_contexts, records) == 0x38, "records offset");

/* Only the process-wide startup pool is supported. Track ownership rather
 * than freeing an arbitrary pointer supplied by a teardown caller. */
static struct shape_contexts *shape_owner;
static void *shape_records;

static int32_t PE_MS_ABI AcpHalAllocateShapeContexts(struct shape_contexts *pool)
{
    void *records;

    if (pool == NULL || pool->count == 0 || pool->records != NULL)
        PATCH_RETURN_ERROR(ACP_INVALID_ARGUMENT);

    if (pool->other_counts[0] || pool->other_counts[1] || pool->other_counts[2] || pool->other_counts[3] || pool->remaining_count)
        PATCH_RETURN_ERROR(ACP_NOT_IMPLEMENTED);

    pthread_mutex_lock(&heap_lock);
    if (shape_records) {
        pthread_mutex_unlock(&heap_lock);
        PATCH_RETURN_ERROR(ACP_UNEXPECTED);
    }
    records = calloc(pool->count, 64);
    if (records == NULL) {
        pthread_mutex_unlock(&heap_lock);
        PATCH_RETURN_ERROR(ACP_OUT_OF_MEMORY);
    }
    shape_owner = pool;
    shape_records = records;
    pool->records = records;
    pthread_mutex_unlock(&heap_lock);
    log_info("AcpHalAllocateShapeContexts: %u records of 64 bytes", pool->count);
    return 0;
}

/* Teardown may pass an opaque HAL handle instead of the pool. Do not
 * interpret that handle as a shape_contexts pointer. The tracked pool is
 * the startup global and is expected to remain live through teardown. */
static int32_t PE_MS_ABI AcpHalReleaseShapeContexts(void *context)
{
    pthread_mutex_lock(&heap_lock);
    if (shape_records) {
        if (shape_owner && shape_owner->records == shape_records)
            shape_owner->records = NULL;
        free(shape_records);
        shape_records = NULL;
        shape_owner = NULL;
    }
    pthread_mutex_unlock(&heap_lock);
    log_info("AcpHalReleaseShapeContexts: context=%p", context);
    (void)context;
    return 0;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("AcpHal.dll", "AcpHalCreate", AcpHalCreate, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("AcpHal.dll", "ApuCreateHeap", ApuCreateHeap, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("AcpHal.dll", "ApuAlloc", ApuAlloc, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("AcpHal.dll", "ApuFree", ApuFree, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("AcpHal.dll", "AcpHalAllocateShapeContexts", AcpHalAllocateShapeContexts, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("AcpHal.dll", "AcpHalReleaseShapeContexts", AcpHalReleaseShapeContexts, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("AcpHal.dll", "ApuIsVirtualAddressValid", ApuIsVirtualAddressValid, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("AcpHal.dll", "ApuMapVirtualAddress", ApuMapVirtualAddress, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("AcpHal.dll", "ApuMapApuAddress", ApuMapApuAddress, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
