#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/gfx10/texture.h"
#include "internal/vulkan/device.h"
#include "internal/vulkan/memory.h"

static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;

static struct upload_page *upload_pool;

static struct descriptor_page *descriptor_pool;

static size_t pooled_bytes;

static unsigned pooled_descriptors;

bool vulkan_allocate_memory(VkMemoryRequirements req, VkMemoryPropertyFlags flags, VkDeviceMemory *out)
{
    for (unsigned i = 0; i < vulkan.memory_properties.memoryTypeCount; i++)
        if ((req.memoryTypeBits & (1u << i)) &&
            (vulkan.memory_properties.memoryTypes[i].propertyFlags & flags) == flags) {
            VkMemoryAllocateInfo a = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                      .allocationSize = req.size,
                                      .memoryTypeIndex = i};
            return VK(vkAllocateMemory(vulkan.device, &a, NULL, out));
        }
    return false;
}

static void upload_destroy(struct upload_page *p)
{
    if (p->cpu)
        vkUnmapMemory(vulkan.device, p->memory);
    if (p->buffer)
        vkDestroyBuffer(vulkan.device, p->buffer, NULL);
    if (p->memory)
        vkFreeMemory(vulkan.device, p->memory, NULL);
    free(p);
}

struct upload_page *upload_new_kind(size_t n, bool geometry)
{
    struct upload_page *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    atomic_init(&p->refs, 1);
    p->size = n;
    p->geometry_dedicated = geometry;
    VkBufferCreateInfo b = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = n,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkMemoryRequirements req;
    if (!VK(vkCreateBuffer(vulkan.device, &b, NULL, &p->buffer)))
        goto fail;
    vkGetBufferMemoryRequirements(vulkan.device, p->buffer, &req);
    VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    bool allocated = false;
    if (geometry) {
        /* Prefer local memory only when the device exposes a coherent CPU
         * mapping. No extra copy or queue ownership transition is needed. */
        for (uint32_t i = 0; i < vulkan.memory_properties.memoryTypeCount; i++) {
            VkMemoryPropertyFlags flags = vulkan.memory_properties.memoryTypes[i].propertyFlags;
            if ((req.memoryTypeBits & (1u << i)) && (flags & (visible | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) == (visible | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = i};
                if (vkAllocateMemory(vulkan.device, &ai, NULL, &p->memory) == VK_SUCCESS) {
                    allocated = true;
                    break;
                }
                p->memory = VK_NULL_HANDLE;
            }
        }
    }
    if ((!allocated && !vulkan_allocate_memory(req, visible, &p->memory)) ||
        !VK(vkBindBufferMemory(vulkan.device, p->buffer, p->memory, 0)) ||
        !VK(vkMapMemory(vulkan.device, p->memory, 0, n, 0, (void **)&p->cpu)))
        goto fail;
    return p;
fail:
    upload_destroy(p);
    return NULL;
}

void upload_retain(struct upload_page *p)
{
    atomic_fetch_add_explicit(&p->refs, 1, memory_order_relaxed);
}

void upload_put(struct upload_page *p)
{
    if (!p || atomic_fetch_sub_explicit(&p->refs, 1, memory_order_acq_rel) != 1)
        return;
    pthread_mutex_lock(&pool_lock);
    if (!p->geometry_dedicated && p->size <= UPLOAD_CHUNK && pooled_bytes + p->size <= 64u * 1024u * 1024u) {
        p->used = 0;
        p->next = upload_pool;
        upload_pool = p;
        pooled_bytes += p->size;
        p = NULL;
    }
    pthread_mutex_unlock(&pool_lock);
    if (p)
        upload_destroy(p);
}

static struct upload_page *upload_get(size_t n)
{
    pthread_mutex_lock(&pool_lock);
    struct upload_page *p = NULL;
    if (n <= UPLOAD_CHUNK && upload_pool) {
        p = upload_pool;
        upload_pool = p->next;
        pooled_bytes -= p->size;
        p->next = NULL;
        atomic_store_explicit(&p->refs, 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&pool_lock);
    return p ? p : upload_new_kind(n > UPLOAD_CHUNK ? n : UPLOAD_CHUNK, false);
}

void descriptor_put(struct descriptor_page *p)
{
    pthread_mutex_lock(&pool_lock);
    if (pooled_descriptors < 64 && vkResetDescriptorPool(vulkan.device, p->pool, 0) == VK_SUCCESS) {
        p->used = 0;
        p->next = descriptor_pool;
        descriptor_pool = p;
        pooled_descriptors++;
        p = NULL;
    }
    pthread_mutex_unlock(&pool_lock);
    if (p) {
        vkDestroyDescriptorPool(vulkan.device, p->pool, NULL);
        free(p);
    }
}

static struct descriptor_page *descriptor_get(void)
{
    pthread_mutex_lock(&pool_lock);
    struct descriptor_page *p = descriptor_pool;
    if (p) {
        descriptor_pool = p->next;
        p->next = NULL;
        pooled_descriptors--;
    }
    pthread_mutex_unlock(&pool_lock);
    if (p)
        return p;
    p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * SETS},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * SETS}};
    VkDescriptorPoolCreateInfo c = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                    .maxSets = SETS,
                                    .poolSizeCount = 2,
                                    .pPoolSizes = sizes};
    if (!VK(vkCreateDescriptorPool(vulkan.device, &c, NULL, &p->pool))) {
        free(p);
        return NULL;
    }
    return p;
}

VkDescriptorSet command_segment_allocate_descriptor_set(
    struct vulkan_command_segment *segment, VkDescriptorSetLayout layout)
{
    struct descriptor_page *page = segment->descriptors;
    if (!page || page->used >= SETS) {
        page = descriptor_get();
        if (!page)
            return VK_NULL_HANDLE;
        page->next = segment->descriptors;
        segment->descriptors = page;
    }
    VkDescriptorSetAllocateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = page->pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &layout,
    };
    VkDescriptorSet set;
    if (!VK(vkAllocateDescriptorSets(vulkan.device, &info, &set)))
        return VK_NULL_HANDLE;
    page->used++;
    return set;
}

/* va is an opaque nonzero token: CPU address of this record's upload slice,
 * never a guest address or a Vulkan device address. Descriptor offsets are
 * resolved against the owning upload page. */
struct vulkan_upload_slice command_segment_upload_from(struct vulkan_command_segment *segment,
                                                       struct upload_page **pages, size_t n)
{
    struct vulkan_upload_slice fail = {0};
    if (!segment || !n || n > MAX_IMAGE_BYTES || segment->closed ||
        n > vulkan.physical_properties.limits.maxStorageBufferRange)
        return fail;
    size_t a = vulkan.physical_properties.limits.minStorageBufferOffsetAlignment;
    if (a < 512)
        a = 512;
    size_t aligned = (n + a - 1) & ~(a - 1);
    struct upload_page *p = *pages;
    if (!p || aligned > p->size - p->used) {
        p = upload_get(aligned);
        if (!p)
            return fail;
        p->next = *pages;
        *pages = p;
    }
    struct vulkan_upload_slice b = {
        .va = (uintptr_t)(p->cpu + p->used), .size = (uint32_t)n, .cpu = p->cpu + p->used};
    memset(b.cpu, 0, aligned);
    p->used += aligned;
    return b;
}

struct vulkan_upload_slice command_segment_upload(struct vulkan_command_segment *segment,
                                                  size_t n)
{
    return segment ? command_segment_upload_from(segment, &segment->uploads, n) : (struct vulkan_upload_slice){0};
}

bool command_segment_defer_read(struct vulkan_command_segment *segment,
                                void *ctx,
                                guest_memory_read_fn read,
                                uint64_t va,
                                void *dest,
                                size_t bytes)
{
    if (!segment || !read || !va || !dest || !bytes)
        return false;
    struct pending_read *p = malloc(sizeof(*p));
    if (!p)
        return false;
    *p = (struct pending_read){
        .ctx = ctx, .read = read, .va = va, .dest = dest, .bytes = bytes, .next = segment->reads};
    segment->reads = p;
    return true;
}

struct vulkan_upload_slice
command_segment_upload_guest(struct vulkan_command_segment *segment,
                             void *ctx,
                             guest_memory_read_fn read,
                             uint64_t va,
                             size_t n)
{
    if (!segment || !va || !n)
        return (struct vulkan_upload_slice){0};
    for (struct uploaded_range *p = segment->ranges; p; p = p->next)
        if (p->ctx == ctx && p->va == va && p->bytes == n && p->read == read)
            return p->buffer;
    struct vulkan_upload_slice b = command_segment_upload(segment, n);
    if (!b.va || !command_segment_defer_read(segment, ctx, read, va, b.cpu, n))
        return (struct vulkan_upload_slice){0};
    struct uploaded_range *p = malloc(sizeof(*p));
    if (p) {
        *p = (struct uploaded_range){ctx, read, va, n, b, segment->ranges};
        segment->ranges = p;
    }
    return b;
}

bool upload_rows_later(struct vulkan_command_segment *segment,
                       void *ctx,
                       guest_memory_read_fn read,
                       uint64_t va,
                       void *dst,
                       size_t bytes,
                       size_t rows,
                       size_t sp,
                       size_t dp)
{
    if (!command_segment_defer_read(segment, ctx, read, va, dst, bytes))
        return false;
    segment->reads->rows = rows;
    segment->reads->source_pitch = sp;
    segment->reads->dest_pitch = dp;
    return true;
}

bool run_pending_read(struct pending_read *p)
{
    if (p->tile_mode) {
        if (!p->element_bytes || !p->tile_width || !p->tile_height || !p->tile_columns ||
            !p->tile_bytes || p->tiled_footprint < p->element_bytes ||
            p->tiled_footprint > MAX_IMAGE_BYTES || p->bytes % p->element_bytes)
            return false;
        unsigned char *raw = malloc(p->tiled_footprint);
        if (!raw)
            return false;
        bool ok = p->read(p->ctx, p->va, raw, p->tiled_footprint);
        unsigned elements = (unsigned)(p->bytes / p->element_bytes);
        for (size_t y = 0; y < p->rows && ok; ++y) {
            for (unsigned x = 0; x < elements; ++x) {
                unsigned sx = p->source_x + x;
                unsigned sy = p->source_y + (unsigned)y;
                size_t position = ((size_t)(sy / p->tile_height) * p->tile_columns +
                                   sx / p->tile_width) *
                                      p->tile_bytes +
                                  ui_tile_offset(p->tile_mode, p->element_bytes, true, sx, sy);
                if (position > p->tiled_footprint - p->element_bytes) {
                    ok = false;
                    break;
                }
                memcpy((char *)p->dest + y * p->dest_pitch + (size_t)x * p->element_bytes,
                       raw + position, p->element_bytes);
            }
        }
        free(raw);
        return ok;
    }
    if (!p->rows)
        return p->read(p->ctx, p->va, p->dest, p->bytes);
    if (p->source_pitch == p->dest_pitch && p->bytes == p->source_pitch)
        return p->read(p->ctx, p->va, p->dest, p->bytes * p->rows);
    size_t n = (p->rows - 1) * p->source_pitch + p->bytes;
    if (n > MAX_IMAGE_BYTES)
        return false;
    unsigned char *tmp = malloc(n);
    if (!tmp)
        return false;
    bool ok = p->read(p->ctx, p->va, tmp, n);
    if (ok)
        for (size_t y = 0; y < p->rows; y++)
            memcpy(
                (unsigned char *)p->dest + y * p->dest_pitch, tmp + y * p->source_pitch, p->bytes);
    free(tmp);
    return ok;
}

struct upload_page *
upload_owner(struct vulkan_command_segment *segment, const void *ptr, size_t *off)
{
    uintptr_t a = (uintptr_t)ptr;
    struct upload_page *heads[] = {segment->uploads, segment->skin_uploads};
    for (unsigned i = 0; i < 2; ++i)
        for (struct upload_page *p = heads[i]; p; p = p->next) {
            uintptr_t b = (uintptr_t)p->cpu;
            if (a >= b && a - b < p->size) {
                *off = a - b;
                return p;
            }
        }
    for (struct skin_page_ref *r = segment->skin_page_refs; r; r = r->next) {
        uintptr_t b = (uintptr_t)r->page->cpu;
        if (a >= b && a - b < r->page->size) {
            *off = a - b;
            return r->page;
        }
    }
    return NULL;
}
