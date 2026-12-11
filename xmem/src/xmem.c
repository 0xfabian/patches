#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/udmabuf.h>
#include <unistd.h>

#include <iat_patch.h>
#include "virtual_memory.h"
#include "xmem_dma_buf.h"
#include <log.h>
#include "patch_diagnostics.h"

#define XMEM_PAGE_SIZE ((size_t)0x10000)
#define XMEM_PFN_STRIDE ((uintptr_t)16)
#define XMEM_MEM_COMMIT 0x1000u
#define XMEM_MEM_RESERVE 0x2000u
#define XMEM_MEM_REPLACE_PLACEHOLDER 0x4000u
#define XMEM_MEM_RELEASE 0x8000u
#define XMEM_MEM_PRESERVE_PLACEHOLDER 0x0002u
#define XMEM_MEM_RESERVE_PLACEHOLDER 0x40000u

/*
 * Host-backed implementation of Xbox physical memory. A synthetic PFN is
 * expressed in 4 KiB units, while each allocation entry represents 64 KiB.
 * PFNs identify offsets in a shared, sparse memfd, not host physical RAM.
 *
 * GPU-visible buffers can import selected physical backing through DMA-BUF.
 * Cache attributes and GPU-specific allocation policies are not implemented.
 * Untouched placeholders can be split, replaced in place and released.
 * Reserve-only replacements remain inaccessible until mapped or committed.
 * Freed PFNs are invalidated and their sparse backing is punched out after
 * the final virtual alias is unmapped. PFN offsets remain monotonic and are
 * never reused. Freeing a mapped PFN is allowed; its bytes remain backed until
 * all aliases are removed.
 */
struct xmem_region {
    uintptr_t base;
    size_t size;
    int protection;
    uint32_t flags;
    bool untouched_placeholder;
    uintptr_t *mapped_pfns;
    struct xmem_region *next;
};

/* An exported DMA-BUF has a fixed physical page list. Until its importer
 * releases it, remapping these virtual addresses would break guest aliasing. */
struct xmem_dma_buf {
    uintptr_t address;
    size_t size;
    struct xmem_dma_buf *next;
};

static pthread_mutex_t xmem_lock = PTHREAD_MUTEX_INITIALIZER;
static struct xmem_dma_buf *dma_bufs;
static size_t dma_buf_bytes;
static struct xmem_region *xmem_regions;
static int physical_fd = -1;
static unsigned char *physical_live;
static uint32_t *physical_alias_count;
static size_t physical_count;
static size_t physical_live_count;
static size_t physical_peak_live_count;
static size_t physical_reclaimed_pages;
static bool physical_reclaim_failed;
static size_t physical_next_log_bytes = 256u * 1024u * 1024u;
static size_t default_live_bytes;
static size_t default_peak_live_bytes;
static size_t default_next_log_bytes = 256u * 1024u * 1024u;

static void xmem_log_physical_checkpoint_locked(void)
{
    size_t backing_bytes = physical_count * XMEM_PAGE_SIZE;

    if (backing_bytes < physical_next_log_bytes)
        return;

    log_info("XMem physical accounting: backing=%zu MiB live=%zu MiB peak_live=%zu MiB reclaimed=%zu MiB",
             backing_bytes / (1024u * 1024u),
             physical_live_count * XMEM_PAGE_SIZE / (1024u * 1024u),
             physical_peak_live_count * XMEM_PAGE_SIZE / (1024u * 1024u),
             physical_reclaimed_pages * XMEM_PAGE_SIZE / (1024u * 1024u));
    physical_next_log_bytes = (backing_bytes / (256u * 1024u * 1024u) + 1u) *
                              (256u * 1024u * 1024u);
}

static void xmem_log_default_checkpoint_locked(void)
{
    if (default_live_bytes < default_next_log_bytes)
        return;

    log_info("XMem default accounting: live=%zu MiB peak_live=%zu MiB",
             default_live_bytes / (1024u * 1024u),
             default_peak_live_bytes / (1024u * 1024u));
    default_next_log_bytes = (default_live_bytes / (256u * 1024u * 1024u) + 1u) *
                             (256u * 1024u * 1024u);
}

static int xmem_protection(uint32_t flags)
{
    switch (flags & 0xffu) {
    case 0x01:
        return PROT_NONE;
    case 0x02:
        return PROT_READ;
    case 0x04:
    case 0x08:
        return PROT_READ | PROT_WRITE;
    case 0x10:
        return PROT_EXEC;
    case 0x20:
        return PROT_READ | PROT_EXEC;
    case 0x40:
    case 0x80:
        return PROT_READ | PROT_WRITE | PROT_EXEC;
    default:
        return PROT_READ | PROT_WRITE;
    }
}

/* Caller holds xmem_lock. Avoid MAP_FIXED outside known XMem regions. */
static struct xmem_region *find_region(uintptr_t address, size_t size)
{
    for (struct xmem_region *r = xmem_regions; r; r = r->next) {
        if (address >= r->base && size <= r->size &&
            address - r->base <= r->size - size)
            return r;
    }
    return NULL;
}

/* Caller holds xmem_lock. Reject rather than silently invalidate GPU backing. */
static bool dma_buf_range_busy_locked(uintptr_t address, size_t size)
{
    for (struct xmem_dma_buf *buffer = dma_bufs; buffer != NULL; buffer = buffer->next) {
        bool overlap = address < buffer->address ? buffer->address - address < size : address - buffer->address < buffer->size;

        if (overlap) {
            log_err("XMem range overlaps active DMA-BUF: address=%p size=%#zx export=%p export_size=%#zx",
                    (void *)address, size, (void *)buffer->address, buffer->size);
            return true;
        }
    }

    return false;
}

static void *reserve_aligned(void *address, size_t size, int protection)
{
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;

    if (address) {
        if ((uintptr_t)address % XMEM_PAGE_SIZE) {
            errno = EINVAL;
            return MAP_FAILED;
        }
        void *p = mmap(address, size, protection,
                       flags | MAP_FIXED_NOREPLACE, -1, 0);
        if (p != MAP_FAILED && p != address) {
            munmap(p, size);
            errno = EADDRNOTAVAIL;
            return MAP_FAILED;
        }
        return p;
    }

    if (size > SIZE_MAX - XMEM_PAGE_SIZE) {
        errno = EOVERFLOW;
        return MAP_FAILED;
    }

    size_t total = size + XMEM_PAGE_SIZE;
    void *raw = mmap(NULL, total, protection, flags, -1, 0);
    if (raw == MAP_FAILED)
        return MAP_FAILED;

    size_t prefix = (XMEM_PAGE_SIZE - (uintptr_t)raw % XMEM_PAGE_SIZE) % XMEM_PAGE_SIZE;
    char *aligned = (char *)raw + prefix;
    size_t suffix = total - prefix - size;

    if (prefix)
        munmap(raw, prefix);
    if (suffix)
        munmap(aligned + size, suffix);

    return aligned;
}

/* Keep the ABI boundary explicit, including host errno and logging calls. */
static __attribute__((sysv_abi, noipa)) void *host_virtual_alloc(
    void *address, size_t size, uint32_t flags, uint32_t attributes,
    uint32_t protection_flags, void *caller)
{
    log_info("XMemVirtualAlloc: caller=%p address=%p size=0x%zx flags=0x%x attributes=0x%x protection=0x%x",
             caller, address, size, flags, attributes, protection_flags);

    if (!size || size > SIZE_MAX - (XMEM_PAGE_SIZE - 1))
        PATCH_RETURN_ERROR(NULL);

    size_t rounded = (size + XMEM_PAGE_SIZE - 1) & ~(XMEM_PAGE_SIZE - 1);
    int protection = xmem_protection(protection_flags);
    int reserve_only = (flags & XMEM_MEM_RESERVE) && !(flags & XMEM_MEM_COMMIT);
    void *result = NULL;

    pthread_mutex_lock(&xmem_lock);

    if (flags & XMEM_MEM_REPLACE_PLACEHOLDER) {
        /* Only replace an entire, untouched placeholder that we own. */
        if (!address || size != rounded ||
            (uintptr_t)address % XMEM_PAGE_SIZE ||
            !(flags & XMEM_MEM_RESERVE) ||
            (flags & XMEM_MEM_RESERVE_PLACEHOLDER)) {
            errno = EINVAL;
            goto done;
        }

        struct xmem_region *placeholder = find_region((uintptr_t)address, rounded);
        if (!placeholder || placeholder->base != (uintptr_t)address ||
            placeholder->size != rounded || !placeholder->untouched_placeholder ||
            !(placeholder->flags & XMEM_MEM_RESERVE_PLACEHOLDER)) {
            errno = EINVAL;
            goto done;
        }

        /* Keep the original reservation; only enable access for committed memory.
         * r->protection is the desired access for subsequent physical mappings. */
        if (mprotect(address, rounded, reserve_only ? PROT_NONE : protection) != 0)
            goto done;

        placeholder->flags = flags;
        placeholder->protection = protection;
        placeholder->untouched_placeholder = false;
        result = address;
        log_info("XMem placeholder replaced: address=%p size=0x%zx reserve_only=%d",
                 address, rounded, reserve_only);
        goto done;
    }

    if (address && (flags & XMEM_MEM_COMMIT) && !(flags & XMEM_MEM_RESERVE)) {
        struct xmem_region *r = find_region((uintptr_t)address, rounded);
        if (r) {
            if (mprotect(address, rounded, protection) == 0) {
                r->untouched_placeholder = false;
                result = address;
            }
            goto done;
        }
    }

    struct xmem_region *r = malloc(sizeof(*r));
    if (!r)
        goto done;

    void *p = reserve_aligned(address, rounded,
                              reserve_only ? PROT_NONE : protection);
    if (p == MAP_FAILED) {
        free(r);
        goto done;
    }

    r->base = (uintptr_t)p;
    r->size = rounded;
    r->protection = protection;
    r->flags = flags;
    r->untouched_placeholder = reserve_only &&
                               (flags & XMEM_MEM_RESERVE_PLACEHOLDER) != 0;
    r->mapped_pfns = NULL;
    r->next = xmem_regions;
    xmem_regions = r;
    result = p;

done:
    {
        int error = errno;
        pthread_mutex_unlock(&xmem_lock);
        if (result)
            log_info("XMemVirtualAlloc: result=%p size=0x%zx", result, rounded);
        else
            log_err("XMemVirtualAlloc: failed errno=%d", error);
        errno = error;
    }
    return result;
}

static void *PE_MS_ABI XMemVirtualAlloc(void *address, size_t size,
                                        uint32_t flags, uint32_t attributes, uint32_t protection_flags)
{
    return host_virtual_alloc(address, size, flags, attributes,
                              protection_flags, __builtin_return_address(0));
}

/* Win32 VirtualAlloc uses the same reservation tracking as VirtualFree.
 * Support reserve and reserve+commit with the existing 64 KiB allocator.
 * Commit-only, special allocation flags and protection modifiers are not
 * implemented by this wrapper. */
void *PE_MS_ABI VirtualAlloc(void *address, size_t size,
                             uint32_t allocation_type, uint32_t protect)
{
    if (allocation_type != XMEM_MEM_RESERVE &&
        allocation_type != (XMEM_MEM_RESERVE | XMEM_MEM_COMMIT))
        return NULL;

    switch (protect) {
    case 0x01:
    case 0x02:
    case 0x04:
    case 0x10:
    case 0x20:
    case 0x40:
        break;
    default:
        return NULL;
    }

    return host_virtual_alloc(address, size, allocation_type, 0,
                              protect, __builtin_return_address(0));
}

static __attribute__((sysv_abi, noipa)) int32_t host_allocate_physical(
    uintptr_t flags, uintptr_t *page_count, uintptr_t *pages, void *caller)
{
    if (!page_count || !pages)
        PATCH_RETURN_ERROR(0);

    size_t count = *page_count;
    log_info("XMemAllocatePhysicalPages: caller=%p flags=0x%lx count=%zu array=%p",
             caller, (unsigned long)flags, count, (void *)pages);

    /*
     * Observed physical allocation classes: 0x280 and 0x380.
     * Both currently use the same sparse host backing.
     * Semantics of the additional 0x100 flag remain unknown.
     */
    if ((flags != 0x180 && flags != 0x280 && flags != 0x380) || !count || count > INT64_MAX / XMEM_PAGE_SIZE) {
        log_err("XMemAllocatePhysicalPages: unsupported flags or count");
        *page_count = 0;
        PATCH_RETURN_ERROR(0);
    }

    int32_t result = 0;
    pthread_mutex_lock(&xmem_lock);

    if (count > (size_t)(INT64_MAX / XMEM_PAGE_SIZE) - physical_count)
        goto done;

    if (physical_fd == -1) {
        physical_fd = memfd_create("xmem-physical", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (physical_fd == -1)
            goto done;

        /* udmabuf requires a non-shrinkable memfd. Growth and hole punching
         * of unused, unexported physical pages must remain possible. */
        if (fcntl(physical_fd, F_ADD_SEALS, F_SEAL_SHRINK) == -1) {
            int error = errno;
            close(physical_fd);
            physical_fd = -1;
            errno = error;
            goto done;
        }
    }

    size_t end = physical_count + count;
    unsigned char *live = realloc(physical_live, end);
    if (!live)
        goto done;
    physical_live = live;

    uint32_t *aliases = realloc(physical_alias_count, end * sizeof(*physical_alias_count));
    if (!aliases)
        goto done;
    physical_alias_count = aliases;

    if (ftruncate(physical_fd, (off_t)(end * XMEM_PAGE_SIZE)) != 0)
        goto done;

    memset(physical_live + physical_count, 1, count);
    memset(physical_alias_count + physical_count, 0, count * sizeof(*physical_alias_count));
    for (size_t i = 0; i < count; ++i)
        pages[i] = (physical_count + i + 1) * XMEM_PFN_STRIDE;

    physical_count = end;
    physical_live_count += count;
    if (physical_live_count > physical_peak_live_count)
        physical_peak_live_count = physical_live_count;
    xmem_log_physical_checkpoint_locked();
    result = 1;

done:
    pthread_mutex_unlock(&xmem_lock);
    if (!result) {
        *page_count = 0;
        log_err("XMemAllocatePhysicalPages: failed");
    } else {
        log_info("XMemAllocatePhysicalPages: allocated %zu pages (%zu bytes), first PFN=0x%lx",
                 count, count * XMEM_PAGE_SIZE, (unsigned long)pages[0]);
    }
    return result;
}

static int32_t PE_MS_ABI XMemAllocatePhysicalPages(uintptr_t flags,
                                                   uintptr_t *page_count, uintptr_t *pages)
{
    return host_allocate_physical(flags, page_count, pages,
                                  __builtin_return_address(0));
}

/* Caller holds xmem_lock. */
static int valid_pfn(uintptr_t pfn)
{
    return pfn && !(pfn % XMEM_PFN_STRIDE) &&
           pfn / XMEM_PFN_STRIDE <= physical_count &&
           physical_live[pfn / XMEM_PFN_STRIDE - 1];
}

/* Caller holds xmem_lock. Build the scatter/gather list in guest virtual
 * order, not PFN allocation order. Adjacent backing offsets can be coalesced
 * even when the guest range crosses two reservation boundaries. */
static int build_dma_buf_list_locked(uintptr_t address, size_t size, struct udmabuf_create_list **out)
{
    *out = NULL;

    size_t capacity = 8;
    struct udmabuf_create_list *list = calloc(1, sizeof(*list) + capacity * sizeof(list->list[0]));

    if (list == NULL)
        return -1;

    list->flags = UDMABUF_FLAGS_CLOEXEC;
    size_t remaining = size;
    uintptr_t cursor = address;

    while (remaining != 0) {
        struct xmem_region *region = find_region(cursor, 1);

        if (region == NULL || region->mapped_pfns == NULL) {
            errno = EFAULT;
            goto fail;
        }

        size_t region_offset = cursor - region->base;
        size_t page_offset = region_offset % XMEM_PAGE_SIZE;
        uintptr_t pfn = region->mapped_pfns[region_offset / XMEM_PAGE_SIZE];

        if (!valid_pfn(pfn)) {
            errno = EFAULT;
            goto fail;
        }

        size_t chunk = XMEM_PAGE_SIZE - page_offset;

        if (chunk > remaining)
            chunk = remaining;

        uint64_t offset = (uint64_t)(pfn / XMEM_PFN_STRIDE - 1) * XMEM_PAGE_SIZE + page_offset;
        struct udmabuf_create_item *previous = list->count != 0 ? &list->list[list->count - 1] : NULL;

        if (previous != NULL && previous->offset + previous->size == offset) {
            previous->size += chunk;
        } else {
            if (list->count == capacity) {
                if (capacity > UINT32_MAX / 2 || capacity > (SIZE_MAX - sizeof(*list)) / sizeof(list->list[0]) / 2) {
                    errno = EOVERFLOW;
                    goto fail;
                }

                capacity *= 2;
                struct udmabuf_create_list *expanded = realloc(list, sizeof(*list) + capacity * sizeof(list->list[0]));

                if (expanded == NULL)
                    goto fail;

                list = expanded;
            }

            list->list[list->count++] = (struct udmabuf_create_item) {
                .memfd = (uint32_t)physical_fd,
                .offset = offset,
                .size = chunk,
            };
        }

        cursor += chunk;
        remaining -= chunk;
    }

    *out = list;
    return 0;

fail:
    free(list);
    return -1;
}

__attribute__((visibility("default")))
int xmem_dma_buf_export(uintptr_t address, size_t size, int *fd, struct xmem_dma_buf **out)
{
    if (fd == NULL || out == NULL)
        return -1;

    *fd = -1;
    *out = NULL;

    long page_size = sysconf(_SC_PAGESIZE);

    if (page_size <= 0 || address == 0 || size == 0 || size > UINTPTR_MAX - address ||
        address % (size_t)page_size != 0 || size % (size_t)page_size != 0) {
        log_err("XMem DMA-BUF: invalid range address=%p size=%#zx", (void *)address, size);
        return -1;
    }

    int result = -1;
    int control = -1;
    int exported = -1;
    struct udmabuf_create_list *list = NULL;
    struct xmem_dma_buf *buffer = NULL;
    pthread_mutex_lock(&xmem_lock);

    if (physical_fd == -1 || size > SIZE_MAX - dma_buf_bytes) {
        errno = physical_fd == -1 ? ENODEV : EOVERFLOW;
        goto done;
    }

    if (build_dma_buf_list_locked(address, size, &list) != 0)
        goto done;

    buffer = malloc(sizeof(*buffer));

    if (buffer == NULL)
        goto done;

    control = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);

    if (control == -1)
        goto done;

    /* Export only the requested resource range. Pinning all sparse xmem
     * backing would unnecessarily commit CPU-only pages and unused pools. */
    exported = ioctl(control, UDMABUF_CREATE_LIST, list);

    if (exported == -1)
        goto done;

    buffer->address = address;
    buffer->size = size;
    buffer->next = dma_bufs;
    dma_bufs = buffer;
    dma_buf_bytes += size;
    *fd = exported;
    *out = buffer;
    result = 0;

    log_info("XMem DMA-BUF: exported address=%p size=%#zx runs=%u active_exported_bytes=%zu MiB",
             (void *)address, size, list->count, dma_buf_bytes / (1024u * 1024u));

done:
    {
        int error = errno;
        if (control != -1)
            close(control);
        if (result != 0) {
            free(buffer);
            log_err("XMem DMA-BUF export failed: address=%p size=%#zx runs=%u errno=%d (%s)",
                    (void *)address, size, list != NULL ? list->count : 0, error, strerror(error));
        }
        free(list);
        pthread_mutex_unlock(&xmem_lock);
        return result;
    }
}

__attribute__((visibility("default")))
void xmem_dma_buf_release(struct xmem_dma_buf *buffer)
{
    if (buffer == NULL)
        return;

    pthread_mutex_lock(&xmem_lock);
    struct xmem_dma_buf **link = &dma_bufs;

    while (*link != NULL && *link != buffer)
        link = &(*link)->next;

    if (*link == NULL) {
        log_err("XMem DMA-BUF: unknown mapping lease %p", (void *)buffer);
        pthread_mutex_unlock(&xmem_lock);
        return;
    }

    *link = buffer->next;
    dma_buf_bytes -= buffer->size;
    log_dbg("XMem DMA-BUF: released address=%p size=%#zx active_exported_bytes=%zu MiB",
            (void *)buffer->address, buffer->size, dma_buf_bytes / (1024u * 1024u));
    pthread_mutex_unlock(&xmem_lock);
    free(buffer);
}

/* Caller holds xmem_lock. Keep backing alive while any mapped alias exists.
 * An active DMA-BUF lease prevents removing its virtual aliases. */
static void reclaim_physical_page_locked(size_t page_index)
{
    if (physical_live[page_index] || physical_alias_count[page_index] != 0 ||
        physical_fd == -1 || physical_reclaim_failed)
        return;

    off_t offset = (off_t)(page_index * XMEM_PAGE_SIZE);

    if (fallocate(physical_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                  offset, XMEM_PAGE_SIZE) != 0) {
        if (!physical_reclaim_failed) {
            log_warn("XMem physical backing reclamation disabled: fallocate failed errno=%d", errno);
            physical_reclaim_failed = true;
        }

        return;
    }

    ++physical_reclaimed_pages;
}

/* Caller holds xmem_lock. Allocate per-reservation alias tracking on demand. */
static int ensure_region_mapping_tracking_locked(struct xmem_region *region)
{
    if (region->mapped_pfns)
        return 1;

    size_t page_count = region->size / XMEM_PAGE_SIZE;
    region->mapped_pfns = calloc(page_count, sizeof(*region->mapped_pfns));

    return region->mapped_pfns != NULL;
}

/* Caller holds xmem_lock. Update alias counts after a successful mmap. */
static void set_region_page_pfn_locked(struct xmem_region *region,
                                       uintptr_t address,
                                       uintptr_t pfn)
{
    size_t region_page = (address - region->base) / XMEM_PAGE_SIZE;
    uintptr_t previous = region->mapped_pfns[region_page];

    if (previous == pfn)
        return;

    region->mapped_pfns[region_page] = pfn;

    if (previous) {
        size_t previous_index = previous / XMEM_PFN_STRIDE - 1;

        if (physical_alias_count[previous_index] != 0)
            --physical_alias_count[previous_index];
        else
            log_err("XMem alias accounting underflow for PFN 0x%lx", (unsigned long)previous);

        reclaim_physical_page_locked(previous_index);
    }

    if (pfn)
        ++physical_alias_count[pfn / XMEM_PFN_STRIDE - 1];
}

/* Caller holds xmem_lock and the virtual range has already been unmapped. */
static void clear_region_mapping_locked(struct xmem_region *region,
                                        uintptr_t address,
                                        size_t page_count)
{
    if (!region->mapped_pfns)
        return;

    for (size_t i = 0; i < page_count; ++i)
        set_region_page_pfn_locked(region, address + i * XMEM_PAGE_SIZE, 0);
}

/* Host-side writer for DirectStorage. PFNs refer to the same backing file
 * used by XMemMapPhysicalPages, including pages not yet mapped by the title. */
__attribute__((visibility("default"))) int xmem_write_physical_pages(const uintptr_t *pages, uint16_t page_offset,
                                                                     const void *data, size_t size)
{
    if (!pages || !data || !size || size > SIZE_MAX - page_offset) {
        log_err("XMem physical write: invalid page array or range");
        return -1;
    }

    size_t page_count = (size + page_offset - 1) / XMEM_PAGE_SIZE + 1;
    int result = -1;
    pthread_mutex_lock(&xmem_lock);

    /* Reject invalid or freed pages before changing any destination bytes. */
    for (size_t i = 0; i < page_count; ++i) {
        if (!valid_pfn(pages[i])) {
            log_err("XMem physical write: invalid PFN at index %zu: 0x%lx",
                    i, (unsigned long)pages[i]);
            goto done;
        }
    }

    const unsigned char *source = data;
    size_t remaining = size;
    size_t offset = page_offset;

    for (size_t i = 0; i < page_count; ++i) {
        size_t bytes = XMEM_PAGE_SIZE - offset;
        if (bytes > remaining)
            bytes = remaining;

        off_t file_offset = (off_t)((pages[i] / XMEM_PFN_STRIDE - 1) * XMEM_PAGE_SIZE + offset);
        for (size_t written = 0; written < bytes;) {
            ssize_t n = pwrite(physical_fd, source + written, bytes - written,
                               file_offset + (off_t)written);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                log_err("XMem physical write: failed PFN=0x%lx offset=0x%zx errno=%d",
                        (unsigned long)pages[i], offset + written, n < 0 ? errno : EIO);
                goto done;
            }
            written += (size_t)n;
        }

        source += bytes;
        remaining -= bytes;
        offset = 0;
    }

    result = 0;

done:
    pthread_mutex_unlock(&xmem_lock);
    return result;
}

static __attribute__((sysv_abi, noipa)) void *host_map_physical(
    void *address, uintptr_t page_count, const uintptr_t *pages, void *caller)
{
    log_info("XMemMapPhysicalPages: caller=%p address=%p count=%lu array=%p",
             caller, address, (unsigned long)page_count, (const void *)pages);

    if (!address || (uintptr_t)address % XMEM_PAGE_SIZE || !page_count ||
        page_count > SIZE_MAX / XMEM_PAGE_SIZE)
        PATCH_RETURN_ERROR(NULL);

    size_t size = page_count * XMEM_PAGE_SIZE;
    void *result = NULL;
    pthread_mutex_lock(&xmem_lock);

    struct xmem_region *r = find_region((uintptr_t)address, size);
    if (!r || dma_buf_range_busy_locked((uintptr_t)address, size))
        goto done;

    if (!pages) {
        void *p = mmap(address, size, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE,
                       -1, 0);
        if (p != MAP_FAILED) {
            clear_region_mapping_locked(r, (uintptr_t)address, page_count);
            r->untouched_placeholder = false;
            result = p;
        }
        goto done;
    }

    for (size_t i = 0; i < page_count; ++i)
        if (!valid_pfn(pages[i]))
            goto done;

    if (!ensure_region_mapping_tracking_locked(r))
        goto done;

    /* A physical mapping may change this region, even on partial failure. */
    r->untouched_placeholder = false;

    /* Map contiguous runs together to avoid thousands of separate VMAs. */
    for (size_t i = 0; i < page_count;) {
        size_t run = 1;
        while (run < page_count - i &&
               pages[i + run] == pages[i + run - 1] + XMEM_PFN_STRIDE)
            ++run;

        off_t offset = (off_t)((pages[i] / XMEM_PFN_STRIDE - 1) * XMEM_PAGE_SIZE);
        void *p = mmap((char *)address + i * XMEM_PAGE_SIZE,
                       run * XMEM_PAGE_SIZE, r->protection,
                       MAP_SHARED | MAP_FIXED, physical_fd, offset);
        if (p == MAP_FAILED) {
            /* Earlier runs may already be mapped; no transactional rollback. */
            log_err("XMemMapPhysicalPages: failed after %zu pages, errno=%d", i, errno);
            goto done;
        }

        for (size_t j = 0; j < run; ++j)
            set_region_page_pfn_locked(r,
                                       (uintptr_t)address + (i + j) * XMEM_PAGE_SIZE,
                                       pages[i + j]);

        i += run;
    }
    result = address;

done:
    pthread_mutex_unlock(&xmem_lock);
    if (!result)
        PATCH_LOG(err, "XMemMapPhysicalPages: caller=%p failed result=%p", caller, result);
    else
        log_info("XMemMapPhysicalPages: result=%p", result);
    return result;
}

static void *PE_MS_ABI XMemMapPhysicalPages(void *address,
                                            uintptr_t page_count, const uintptr_t *pages)
{
    return host_map_physical(address, page_count, pages,
                             __builtin_return_address(0));
}

static __attribute__((sysv_abi, noipa))
int32_t
host_map_physical_scatter(
    void *const *addresses,
    uintptr_t count,
    const uintptr_t *pages,
    void *caller)
{
    log_info(
        "XMemMapPhysicalPagesScatter: "
        "caller=%p addresses=%p count=%lu pages=%p",
        caller,
        (const void *)addresses,
        (unsigned long)count,
        (const void *)pages);

    if (!addresses || !count ||
        count > SIZE_MAX / XMEM_PAGE_SIZE)
        PATCH_RETURN_ERROR(0);

    int32_t result = 0;
    pthread_mutex_lock(&xmem_lock);

    /* Validate every destination and PFN before mapping. */
    for (size_t i = 0; i < count; ++i) {
        uintptr_t address = (uintptr_t)addresses[i];

        if (!address ||
            address % XMEM_PAGE_SIZE ||
            !find_region(address, XMEM_PAGE_SIZE)) {
            log_err(
                "Scatter: invalid address at index %zu: %p",
                i, addresses[i]);
            goto done;
        }

        if (dma_buf_range_busy_locked(address, XMEM_PAGE_SIZE))
            goto done;

        if (pages && pages[i] && !valid_pfn(pages[i])) {
            log_err(
                "Scatter: invalid PFN at index %zu: 0x%lx",
                i, (unsigned long)pages[i]);
            goto done;
        }

        if (!ensure_region_mapping_tracking_locked(find_region(address, XMEM_PAGE_SIZE)))
            goto done;
    }

    for (size_t i = 0; i < count; ++i) {
        void *address = addresses[i];
        uintptr_t pfn = pages ? pages[i] : 0;

        struct xmem_region *r =
            find_region((uintptr_t)address, XMEM_PAGE_SIZE);

        void *p;

        if (!pfn) {
            p = mmap(
                address,
                XMEM_PAGE_SIZE,
                PROT_NONE,
                MAP_PRIVATE | MAP_ANONYMOUS |
                    MAP_FIXED | MAP_NORESERVE,
                -1,
                0);
        } else {
            off_t offset = (off_t)((pfn / XMEM_PFN_STRIDE - 1) *
                                   XMEM_PAGE_SIZE);

            p = mmap(
                address,
                XMEM_PAGE_SIZE,
                r->protection,
                MAP_SHARED | MAP_FIXED,
                physical_fd,
                offset);
        }

        if (p == MAP_FAILED) {
            log_err(
                "Scatter: mmap failed at index %zu "
                "address=%p errno=%d",
                i, address, errno);
            goto done;
        }

        set_region_page_pfn_locked(r, (uintptr_t)address, pfn);
        r->untouched_placeholder = false;
    }

    result = 1;

done:
    pthread_mutex_unlock(&xmem_lock);

    if (!result)
        PATCH_LOG(err, "XMemMapPhysicalPagesScatter: caller=%p failed count=%lu",
                  caller, (unsigned long)count);
    else
        log_info("XMemMapPhysicalPagesScatter: result=%d", result);

    return result;
}

static int32_t PE_MS_ABI XMemMapPhysicalPagesScatter(
    void *const *addresses,
    uintptr_t count,
    const uintptr_t *pages)
{
    return host_map_physical_scatter(
        addresses,
        count,
        pages,
        __builtin_return_address(0));
}

static __attribute__((sysv_abi, noipa)) int32_t host_free_physical(
    uintptr_t page_count, const uintptr_t *pages, void *caller)
{
    log_info("XMemFreePhysicalPages: caller=%p count=%lu array=%p",
             caller, (unsigned long)page_count, (const void *)pages);

    if (!pages || !page_count)
        PATCH_RETURN_ERROR(0);

    int32_t result = 0;
    pthread_mutex_lock(&xmem_lock);

    /* Validate and mark as we go, restoring on invalid or duplicate PFNs. */
    size_t i = 0;
    for (; i < page_count; ++i) {
        if (!valid_pfn(pages[i]))
            break;
        physical_live[pages[i] / XMEM_PFN_STRIDE - 1] = 0;
    }
    if (i == page_count) {
        physical_live_count -= page_count;
        for (size_t j = 0; j < page_count; ++j)
            reclaim_physical_page_locked(pages[j] / XMEM_PFN_STRIDE - 1);
        result = 1;
    } else {
        while (i) {
            --i;
            physical_live[pages[i] / XMEM_PFN_STRIDE - 1] = 1;
        }
    }

    pthread_mutex_unlock(&xmem_lock);
    if (!result)
        PATCH_LOG(err, "XMemFreePhysicalPages: caller=%p failed result=%d", caller, result);
    else
        log_info("XMemFreePhysicalPages: result=%d", result);
    return result;
}

static int32_t PE_MS_ABI XMemFreePhysicalPages(uintptr_t page_count,
                                               const uintptr_t *pages)
{
    return host_free_physical(page_count, pages, __builtin_return_address(0));
}

/* Caller holds xmem_lock. Split metadata only; keep the mapping reserved. */
static int32_t split_placeholder(uintptr_t address, size_t size)
{
    struct xmem_region *r = find_region(address, size);
    if (!r || !(r->flags & XMEM_MEM_RESERVE_PLACEHOLDER) ||
        !r->untouched_placeholder)
        return 0;

    size_t prefix_size = address - r->base;
    size_t suffix_size = r->size - prefix_size - size;
    struct xmem_region *prefix = NULL;
    struct xmem_region *suffix = NULL;

    if (prefix_size) {
        prefix = malloc(sizeof(*prefix));
        if (!prefix)
            return 0;
        *prefix = *r;
        prefix->size = prefix_size;
    }

    if (suffix_size) {
        suffix = malloc(sizeof(*suffix));
        if (!suffix) {
            free(prefix);
            return 0;
        }
        *suffix = *r;
        suffix->base = address + size;
        suffix->size = suffix_size;
    }

    /* Commit the metadata changes only after all allocations succeed. */
    r->base = address;
    r->size = size;

    if (prefix) {
        prefix->next = xmem_regions;
        xmem_regions = prefix;
    }
    if (suffix) {
        suffix->next = xmem_regions;
        xmem_regions = suffix;
    }

    log_info("XMem placeholder split: address=%p size=0x%zx prefix=0x%zx suffix=0x%zx",
             (void *)address, size, prefix_size, suffix_size);
    return 1;
}

static __attribute__((sysv_abi, noipa)) int32_t host_virtual_free(
    void *address, size_t size, uint32_t flags, void *caller)
{
    log_info("VirtualFree: caller=%p address=%p size=0x%zx flags=0x%x",
             caller, address, size, flags);

    if (flags == XMEM_MEM_RELEASE) {
        if (!address || size != 0 || (uintptr_t)address % XMEM_PAGE_SIZE) {
            log_err("VirtualFree: invalid release address or size");
            return 0;
        }

        pthread_mutex_lock(&xmem_lock);
        struct xmem_region **link = &xmem_regions;
        while (*link && (*link)->base != (uintptr_t)address)
            link = &(*link)->next;

        int32_t result = 0;
        if (*link) {
            struct xmem_region *region = *link;
            if (!dma_buf_range_busy_locked(region->base, region->size) && munmap(address, region->size) == 0) {
                clear_region_mapping_locked(region,
                                            region->base,
                                            region->size / XMEM_PAGE_SIZE);
                *link = region->next;
                log_info("XMem region released: address=%p size=0x%zx",
                         address, region->size);
                free(region->mapped_pfns);
                free(region);
                result = 1;
            }
        }
        pthread_mutex_unlock(&xmem_lock);

        if (!result)
            log_err("VirtualFree: release failed address=%p", address);
        return result;
    }

    if (flags != (XMEM_MEM_RELEASE | XMEM_MEM_PRESERVE_PLACEHOLDER)) {
        log_err("VirtualFree: unsupported flags=0x%x", flags);
        return 0;
    }

    if (!address || !size || (uintptr_t)address % XMEM_PAGE_SIZE ||
        size % XMEM_PAGE_SIZE) {
        log_err("VirtualFree: invalid placeholder range");
        return 0;
    }

    pthread_mutex_lock(&xmem_lock);
    int32_t result = split_placeholder((uintptr_t)address, size);
    pthread_mutex_unlock(&xmem_lock);

    if (!result)
        log_err("VirtualFree: placeholder split failed address=%p size=0x%zx",
                address, size);
    return result;
}

int32_t PE_MS_ABI VirtualFree(void *address, size_t size, uint32_t flags)
{
    return host_virtual_free(address, size, flags, __builtin_return_address(0));
}

/*
 * The display hook forwards one request for its entire pool to XMem. Class
 * 2 requests 4 MiB pages; provide their alignment on ordinary Linux memory.
 * Keep this list separate from VirtualAlloc reservations so a slice from a
 * title suballocator cannot accidentally release an unrelated mapping.
 */
struct default_allocation {
    void *address;
    size_t mapped_size; /* 0 for posix_memalign blocks */
    size_t accounted_size;
    struct default_allocation *next;
};

static struct default_allocation *default_allocations;

typedef void *(PE_MS_ABI *xmem_alloc_hook_t)(size_t, uint64_t);
typedef void(PE_MS_ABI *xmem_free_hook_t)(void *, uint64_t);
static xmem_alloc_hook_t xmem_alloc_hook;
static xmem_free_hook_t xmem_free_hook;

static void *xmem_map_aligned(size_t size, size_t alignment, size_t *mapped_size)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (page == 0 || page == SIZE_MAX || (page & (page - 1)) != 0)
        return NULL;
    if (alignment < page)
        alignment = page;
    if (size > SIZE_MAX - (page - 1))
        return NULL;
    size_t rounded = (size + page - 1) & ~(page - 1);
    if (rounded > SIZE_MAX - alignment)
        return NULL;
    size_t total = rounded + alignment;
    void *raw = mmap(NULL, total, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED)
        return NULL;
    uintptr_t aligned = ((uintptr_t)raw + alignment - 1) & ~(alignment - 1);
    size_t prefix = aligned - (uintptr_t)raw;
    size_t suffix = total - prefix - rounded;
    if (prefix && munmap(raw, prefix) != 0) {
        munmap(raw, total);
        return NULL;
    }
    if (suffix && munmap((void *)(aligned + rounded), suffix) != 0) {
        munmap((void *)aligned, rounded + suffix);
        return NULL;
    }
    *mapped_size = rounded;
    return (void *)aligned;
}

static __attribute__((sysv_abi, noipa)) void *default_display_alloc(size_t size, uint64_t attributes)
{
    const bool display_pool = attributes == UINT64_C(0x808000);
    unsigned page_class = (unsigned)((attributes >> 14) & 3u);
    unsigned align_log2 = (unsigned)((attributes >> 24) & 31u);
    unsigned memory_type = (unsigned)((attributes >> 29) & 15u);
    size_t alignment = (size_t)1 << (align_log2 < 4 ? 4 : align_log2);
    size_t bytes = size ? size : 1;

    /* Preserve the original display-pool allocation path exactly. */
    if (display_pool) {
        if (!size)
            return NULL;
        alignment = 4u << 20;
    } else if (memory_type || page_class) {
        size_t grain = page_class == 2 ? (size_t)0x400000 : XMEM_PAGE_SIZE;
        if (alignment < grain)
            alignment = grain;
        if (bytes > SIZE_MAX - (grain - 1))
            return NULL;
        bytes = (bytes + grain - 1) & ~(grain - 1);
    }

    struct default_allocation *allocation = malloc(sizeof(*allocation));
    if (!allocation)
        return NULL;
    allocation->mapped_size = 0;
    allocation->accounted_size = bytes;
    allocation->address = NULL;

    if (!display_pool && (bytes >= XMEM_PAGE_SIZE || alignment >= XMEM_PAGE_SIZE)) {
        allocation->address = xmem_map_aligned(bytes, alignment, &allocation->mapped_size);
    } else if (posix_memalign(&allocation->address, alignment, bytes) == 0) {
        if (!display_pool)
            memset(allocation->address, 0, bytes);
    } else {
        allocation->address = NULL;
    }
    if (!allocation->address) {
        free(allocation);
        log_err("XMemAllocDefault: failed size=%#zx attributes=%#llx", size,
                (unsigned long long)attributes);
        return NULL;
    }

    void *address = allocation->address;

    pthread_mutex_lock(&xmem_lock);
    allocation->next = default_allocations;
    default_allocations = allocation;
    default_live_bytes += allocation->accounted_size;
    if (default_live_bytes > default_peak_live_bytes)
        default_peak_live_bytes = default_live_bytes;
    xmem_log_default_checkpoint_locked();
    pthread_mutex_unlock(&xmem_lock);
    if (display_pool)
        log_info("XMemAllocDefault: allocated display pool %p, %#zx bytes", address, size);
    else
        log_info("XMemAllocDefault: size=%#zx attributes=%#llx alignment=%#zx result=%p",
                 size, (unsigned long long)attributes, alignment, address);
    return address;
}

static void *PE_MS_ABI XMemAllocDefault(size_t size, uint64_t attributes)
{
    return default_display_alloc(size, attributes);
}

static __attribute__((sysv_abi, noipa)) void default_display_free(void *address, uint64_t attributes)
{
    if (address == NULL)
        return;

    pthread_mutex_lock(&xmem_lock);
    struct default_allocation **link = &default_allocations;

    while (*link != NULL && (*link)->address != address)
        link = &(*link)->next;

    struct default_allocation *allocation = *link;

    if (allocation != NULL)
        *link = allocation->next;

    if (allocation != NULL)
        default_live_bytes -= allocation->accounted_size;

    pthread_mutex_unlock(&xmem_lock);

    if (allocation == NULL) {
        log_warn("XMemFreeDefault: unknown allocation %p, attributes %#llx", address, (unsigned long long)attributes);
        return;
    }

    if (allocation->mapped_size) {
        if (munmap(address, allocation->mapped_size) != 0)
            log_err("XMemFreeDefault: munmap failed address=%p errno=%d", address, errno);
    } else {
        free(address);
    }
    free(allocation);
}

static void PE_MS_ABI XMemFreeDefault(void *address, uint64_t attributes)
{
    default_display_free(address, attributes);
}

static void *PE_MS_ABI XMemAlloc(size_t size, uint64_t attributes)
{
    pthread_mutex_lock(&xmem_lock);
    xmem_alloc_hook_t hook = xmem_alloc_hook;
    pthread_mutex_unlock(&xmem_lock);
    return hook ? hook(size, attributes) : XMemAllocDefault(size, attributes);
}

static void PE_MS_ABI XMemFree(void *address, uint64_t attributes)
{
    pthread_mutex_lock(&xmem_lock);
    xmem_free_hook_t hook = xmem_free_hook;
    pthread_mutex_unlock(&xmem_lock);
    if (hook)
        hook(address, attributes);
    else
        XMemFreeDefault(address, attributes);
}

static void PE_MS_ABI XMemSetAllocationHooks(xmem_alloc_hook_t alloc, xmem_free_hook_t release)
{
    pthread_mutex_lock(&xmem_lock);
    xmem_alloc_hook = alloc;
    xmem_free_hook = alloc ? release : NULL;
    pthread_mutex_unlock(&xmem_lock);
    log_info("XMemSetAllocationHooks: %s", alloc ? "installed" : "cleared");
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("xmem.dll", "XMemAlloc", XMemAlloc, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xmem.dll", "XMemFree", XMemFree, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xmem.dll", "XMemSetAllocationHooks", XMemSetAllocationHooks, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xmem.dll", "XMemAllocDefault", XMemAllocDefault, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xmem.dll", "XMemFreeDefault", XMemFreeDefault, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xmem.dll", "XMemVirtualAlloc", XMemVirtualAlloc, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xmem.dll", "XMemAllocatePhysicalPages", XMemAllocatePhysicalPages, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xmem.dll", "XMemMapPhysicalPages", XMemMapPhysicalPages, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xmem.dll", "XMemFreePhysicalPages", XMemFreePhysicalPages, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xmem.dll", "XMemMapPhysicalPagesScatter", XMemMapPhysicalPagesScatter, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
