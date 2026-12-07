#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/format.h"
#include "internal/vulkan/command.h"
#include "internal/vulkan/image.h"
#include "internal/vulkan/memory.h"
#include "internal/vulkan/texture.h"

#define CACHE_SLOTS 96u

#define CACHE_BYTES (192u * 1024u * 1024u)

struct tex_entry {
    struct vulkan_image_backing *image;
    unsigned char *raw;
    size_t bytes, pitch;
    uint64_t stamp;
    struct vulkan_command_segment *creator;
};

static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

static struct tex_entry textures[CACHE_SLOTS];

static size_t texture_bytes;

static uint64_t cache_clock;

static void cache_drop(unsigned i)
{
    struct tex_entry *e = &textures[i];
    if (!e->image)
        return;
    texture_bytes -= e->bytes;
    free(e->raw);
    image_backing_release(e->image);
    memset(e, 0, sizeof(*e));
}

void cache_finish(struct vulkan_command_segment *segment, bool ok)
{
    pthread_mutex_lock(&cache_lock);
    for (unsigned i = 0; i < CACHE_SLOTS; i++)
        if (textures[i].creator == segment) {
            if (ok)
                textures[i].creator = NULL;
            else
                cache_drop(i);
        }
    pthread_mutex_unlock(&cache_lock);
}

bool command_segment_upload_image_region(struct vulkan_command_segment *segment,
                                         struct vulkan_image_backing *image,
                                         unsigned mip, unsigned x, unsigned y,
                                         unsigned width, unsigned height,
                                         const void *raw, size_t source_pitch,
                                         void *context, guest_memory_read_fn read,
                                         uint64_t address)
{
    if (!segment || segment->closed || !image || image->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        image->desc.samples > 1 || mip >= image_mip_count(&image->desc) || !width || !height)
        return false;
    unsigned mip_width = image_mip_extent(image->desc.width, mip);
    unsigned mip_height = image_mip_extent(image->desc.height, mip);
    if (x > mip_width || width > mip_width - x || y > mip_height || height > mip_height - y)
        return false;
    bool compressed;
    unsigned bytes = dxgi_format_block_bytes(image->desc.format, &compressed);
    if (!bytes || (compressed && ((x & 3u) || (y & 3u) ||
                                  ((width & 3u) && x + width != mip_width) ||
                                  ((height & 3u) && y + height != mip_height))))
        return false;
    size_t row = (size_t)(compressed ? (width + 3u) / 4u : width) * bytes;
    size_t rows = compressed ? (height + 3u) / 4u : height;
    if (!row || source_pitch < row || rows > MAX_IMAGE_BYTES / row ||
        (rows - 1) > (MAX_IMAGE_BYTES - row) / source_pitch)
        return false;
    struct vulkan_upload_slice upload = command_segment_upload(segment, row * rows);
    if (!upload.va)
        return false;
    size_t offset;
    struct upload_page *page = upload_owner(segment, upload.cpu, &offset);
    if (!page || !command_segment_retain_image(segment, image))
        return false;
    if (raw) {
        for (size_t index = 0; index < rows; ++index)
            memcpy((char *)upload.cpu + index * row,
                   (const char *)raw + index * source_pitch, row);
    } else if (!upload_rows_later(segment, context, read, address, upload.cpu,
                                  row, rows, source_pitch, row)) {
        return false;
    }
    VkBufferImageCopy copy = {
        .bufferOffset = offset,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1},
        .imageOffset = {(int32_t)x, (int32_t)y, 0},
        .imageExtent = {width, height, 1},
    };
    VkCommandBuffer command_buffer = command_segment_begin_commands(segment, true);
    vkCmdCopyBufferToImage(command_buffer, page->buffer, image->image,
                           VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    vulkan_memory_barrier(segment->command_buffer);
    atomic_store_explicit(&image->copy_recorded, true, memory_order_release);
    segment->work = true;
    return true;
}

static bool texture_copy(struct vulkan_command_segment *segment,
                         struct vulkan_image_backing *image,
                         const void *raw,
                         size_t pitch,
                         void *context,
                         guest_memory_read_fn read,
                         uint64_t address)
{
    if (image_mip_count(&image->desc) != 1)
        return false;
    return command_segment_upload_image_region(segment, image, 0, 0, 0,
                                               image->desc.width, image->desc.height,
                                               raw, pitch, context, read, address);
}

/* The multi-level cache payload contains tightly packed levels, largest first.
 * Single-level callers may still supply a padded source pitch. */
static bool texture_payload_valid(const struct vulkan_image_desc *description,
                                  size_t length, size_t pitch)
{
    size_t total = 0;
    unsigned levels = image_mip_count(description);
    if (levels > 16)
        return false;
    for (unsigned mip = 0; mip < levels; ++mip) {
        size_t row, rows;
        if (!image_mip_rows(description, mip, &row, &rows))
            return false;
        if (levels == 1)
            return pitch >= row && length >= row && (rows - 1) <= (length - row) / pitch;
        if ((!mip && pitch != row) || total > length || rows > (length - total) / row)
            return false;
        total += row * rows;
    }
    return total == length;
}

static bool texture_upload_payload(struct vulkan_command_segment *segment,
                                   struct vulkan_image_backing *image,
                                   const void *raw, size_t length, size_t pitch)
{
    if (!texture_payload_valid(&image->desc, length, pitch))
        return false;
    unsigned levels = image_mip_count(&image->desc);
    if (levels == 1)
        return texture_copy(segment, image, raw, pitch, NULL, NULL, 0);
    size_t offset = 0;
    for (unsigned mip = 0; mip < levels; ++mip) {
        size_t row, rows;
        if (!image_mip_rows(&image->desc, mip, &row, &rows) ||
            !command_segment_upload_image_region(segment, image, mip, 0, 0,
                                                 image_mip_extent(image->desc.width, mip), image_mip_extent(image->desc.height, mip),
                                                 (const char *)raw + offset, row, NULL, NULL, 0))
            return false;
        offset += row * rows;
    }
    return true;
}

static bool same_image(const struct vulkan_image_desc *a, const struct vulkan_image_desc *b)
{
    return a->address == b->address && a->width == b->width && a->height == b->height &&
           a->format == b->format && a->levels == b->levels && a->layers == b->layers &&
           a->samples == b->samples && a->flags == b->flags &&
           a->mutable_views == b->mutable_views;
}

struct vulkan_image_backing *
command_segment_texture(struct vulkan_command_segment *segment,
                        const struct vulkan_image_desc *description,
                        const void *raw,
                        size_t n,
                        size_t pitch)
{
    if (!segment || !description || !raw || !n || n > MAX_IMAGE_BYTES)
        return NULL;
    if (!texture_payload_valid(description, n, pitch))
        return NULL;
    pthread_mutex_lock(&cache_lock);
    for (unsigned i = 0; i < CACHE_SLOTS; i++) {
        struct tex_entry *e = &textures[i];
        if (e->image && (!e->creator || e->creator == segment) &&
            same_image(&e->image->desc, description) && e->bytes == n && e->pitch == pitch &&
            !memcmp(e->raw, raw, n)) {
            e->stamp = ++cache_clock;
            image_backing_retain(e->image);
            struct vulkan_image_backing *im = e->image;
            pthread_mutex_unlock(&cache_lock);
            return im;
        }
    }
    pthread_mutex_unlock(&cache_lock);
    struct vulkan_image_backing *im = image_backing_create(description);
    if (!im || !texture_upload_payload(segment, im, raw, n, pitch)) {
        image_backing_release(im);
        return NULL;
    }
    unsigned char *copy = malloc(n);
    if (copy) {
        memcpy(copy, raw, n);
        pthread_mutex_lock(&cache_lock);
        while (texture_bytes + n > CACHE_BYTES) {
            unsigned k = CACHE_SLOTS;
            for (unsigned i = 0; i < CACHE_SLOTS; i++)
                if (textures[i].image &&
                    (k == CACHE_SLOTS || textures[i].stamp < textures[k].stamp))
                    k = i;
            if (k == CACHE_SLOTS)
                break;
            cache_drop(k);
        }
        unsigned k = 0;
        for (unsigned i = 0; i < CACHE_SLOTS; i++) {
            if (!textures[i].image) {
                k = i;
                break;
            }
            if (textures[i].stamp < textures[k].stamp)
                k = i;
        }
        cache_drop(k);
        textures[k] = (struct tex_entry){im, copy, n, pitch, ++cache_clock, segment};
        image_backing_retain(im);
        texture_bytes += n;
        pthread_mutex_unlock(&cache_lock);
    }
    return im;
}

struct vulkan_image_backing *
command_segment_dynamic_texture(struct vulkan_command_segment *segment,
                                const struct vulkan_image_desc *description,
                                void *ctx,
                                guest_memory_read_fn read,
                                uint64_t va,
                                size_t pitch)
{
    struct vulkan_image_backing *im = image_backing_create(description);
    if (!im || !texture_copy(segment, im, NULL, pitch, ctx, read, va)) {
        image_backing_release(im);
        return NULL;
    }
    return im;
}
