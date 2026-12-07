#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/command_list.h"
#include "internal/debug/frame_capture.h"
#include "internal/format.h"
#include "internal/gfx10/texture.h"
#include "internal/memory.h"
#include "internal/resource.h"
#include "internal/translation/copy.h"
#include "internal/vulkan/command.h"
#include "internal/vulkan/image.h"
#include "internal/vulkan/texture.h"

static bool copy_texture_from_guest(struct vulkan_command_segment *segment,
                                    struct xbox_device *device,
                                    struct vulkan_image_backing *destination,
                                    unsigned destination_mip, unsigned dx, unsigned dy,
                                    const struct xbox_texture_copy_location *source,
                                    unsigned sx, unsigned sy, unsigned width, unsigned height)
{
    struct xbox_resource *resource = source->resource;
    if (!resource || !resource->gpu_address || destination->desc.samples > 1 ||
        !image_copy_region_valid(destination, destination_mip, dx, dy, width, height))
        return false;
    unsigned format = destination->desc.format;
    bool compressed;
    unsigned bytes = dxgi_format_block_bytes(format, &compressed);
    if (!bytes)
        return false;
    unsigned unit = compressed ? 4u : 1u;
    size_t row_bytes = (size_t)((width + unit - 1u) / unit) * bytes;
    unsigned rows = (height + unit - 1u) / unit;
    if ((sx % unit) || (sy % unit) || !row_bytes || rows > MAX_IMAGE_BYTES / row_bytes)
        return false;
    uint64_t address = resource->gpu_address;
    uint64_t limit = resource->owned_size;
    size_t pitch = 0;
    unsigned source_width, source_height;
    struct guest_texture_level layout = {0};
    unsigned mode = 0;
    if (source->type == 1) {
        if (resource->desc.dimension != 1 || source->data.placed.depth != 1 ||
            !dxgi_views_compatible(format, source->data.placed.format))
            return false;
        source_width = source->data.placed.width;
        source_height = source->data.placed.height;
        pitch = source->data.placed.row_pitch;
        uint64_t offset = source->data.placed.offset;
        limit = resource->desc.width;
        if (resource->owned_size && resource->owned_size < limit)
            limit = resource->owned_size;
        if (offset > limit || offset > UINT64_MAX - address)
            return false;
        address += offset;
        limit -= offset;
        if (!limit)
            return false;
    } else if (source->type == 0) {
        const struct d3d12_resource_desc *description = &resource->desc;
        if (description->dimension != 3 || description->depth_or_array_size != 1 ||
            description->sample_count != 1 || description->width > 16384 ||
            !dxgi_views_compatible(format, description->format))
            return false;
        if (description->layout == 0x100 || description->layout == 1)
            mode = 0;
        else if (description->layout == 0x102)
            mode = 2;
        else if (description->layout == 0x105)
            mode = 5;
        else if (description->layout == 0x10a)
            mode = 10;
        else
            return false;
        unsigned padded_pitch = (((unsigned)description->width * bytes + 255u) & ~255u) / bytes;
        if (!guest_texture_level_layout((unsigned)description->width, description->height,
                                        description->mip_levels, source->data.subresource, mode, bytes, compressed,
                                        padded_pitch, &layout) ||
            (limit && (layout.offset > limit ||
                       layout.footprint > limit - layout.offset)))
            return false;
        source_width = layout.width;
        source_height = layout.height;
        pitch = layout.row_pitch;
    } else {
        return false;
    }
    if (!source_width || !source_height || source_width > 16384 || source_height > 16384 ||
        sx > source_width || width > source_width - sx || sy > source_height ||
        height > source_height - sy ||
        (compressed && (((width & 3u) && sx + width != source_width) ||
                        ((height & 3u) && sy + height != source_height))))
        return false;
    if (mode) {
        if (layout.offset > UINT64_MAX - address ||
            layout.footprint > UINT64_MAX - address - layout.offset)
            return false;
        if (!command_segment_upload_image_region(segment, destination, destination_mip,
                                                 dx, dy, width, height, NULL, row_bytes, device, native_guest_read,
                                                 address + layout.offset))
            return false;
        struct pending_read *read = segment->reads;
        read->tile_mode = mode;
        read->tile_width = layout.tile_width;
        read->tile_height = layout.tile_height;
        read->tile_bytes = layout.tile_bytes;
        read->tile_columns = layout.tile_columns;
        read->element_bytes = bytes;
        read->source_x = sx / unit;
        read->source_y = sy / unit;
        read->tiled_footprint = layout.footprint;
        return true;
    }
    size_t full_row = (size_t)((source_width + unit - 1u) / unit) * bytes;
    if (pitch < full_row || pitch > MAX_IMAGE_BYTES || rows > MAX_IMAGE_BYTES / row_bytes)
        return false;
    uint64_t offset = (uint64_t)(sy / unit) * pitch + (uint64_t)(sx / unit) * bytes;
    uint64_t span = (uint64_t)(rows - 1u) * pitch + row_bytes;
    if (offset > UINT64_MAX - address || span > UINT64_MAX - address - offset ||
        (limit && (offset > limit || span > limit - offset)))
        return false;
    return command_segment_upload_image_region(segment, destination, destination_mip,
                                               dx, dy, width, height, NULL, pitch, device, native_guest_read, address + offset);
}

bool list_copy_texture_resource(struct xbox_command_list *list,
                                struct xbox_resource *destination,
                                struct xbox_resource *source)
{
    if (!destination || !source || destination == source ||
        destination->desc.dimension != 3 || source->desc.dimension != 3 ||
        destination->desc.depth_or_array_size != 1 || source->desc.depth_or_array_size != 1 ||
        destination->desc.width != source->desc.width || destination->desc.height != source->desc.height ||
        destination->desc.mip_levels != source->desc.mip_levels ||
        destination->desc.sample_count != source->desc.sample_count ||
        !dxgi_views_compatible(destination->desc.format, source->desc.format) ||
        (destination->desc.flags & 2u) || (source->desc.flags & 2u))
        return false;
    struct vulkan_image_backing *src = resource_get_copy_source(source);
    if (!src && !source->desc.layout)
        return false;
    struct vulkan_command_segment *segment = command_list_get_vulkan_segment(list);
    struct vulkan_image_backing *dst = segment ? resource_get_vulkan_image(destination, true) : NULL;
    bool ok = dst != NULL;
    if (ok && src) {
        ok = command_segment_copy_image(segment, dst, src);
    } else if (ok) {
        struct xbox_device *device = (void *)list->base.parent;
        for (unsigned mip = 0; mip < destination->desc.mip_levels && ok; ++mip) {
            struct xbox_texture_copy_location location = {
                .resource = source,
                .type = 0,
                .data.subresource = mip,
            };
            ok = copy_texture_from_guest(segment, device, dst, mip, 0, 0, &location, 0, 0,
                                         image_mip_extent(dst->desc.width, mip), image_mip_extent(dst->desc.height, mip));
        }
    }
    image_backing_release(dst);
    image_backing_release(src);
    return ok;
}

void PE_MS_ABI list_copy_texture_region(struct xbox_command_list *list,
                                        const struct xbox_texture_copy_location *destination, uint32_t dx, uint32_t dy, uint32_t dz,
                                        const struct xbox_texture_copy_location *source, const struct xbox_texture_copy_box *box)
{
    /* Slots 0..27 follow the standard D3D12 layout. Validate guest copy
     * location pointers before using this newly implemented slot. */
    struct xbox_device *device = (void *)list->base.parent;
    struct xbox_texture_copy_location destination_copy, source_copy;
    struct xbox_texture_copy_box box_copy;
    struct xbox_resource *destination_reference = NULL, *source_reference = NULL;
    if (!page_mapping_read(&destination_copy, (uintptr_t)destination, sizeof(destination_copy)) ||
        !page_mapping_read(&source_copy, (uintptr_t)source, sizeof(source_copy)) ||
        (box && !page_mapping_read(&box_copy, (uintptr_t)box, sizeof(box_copy))))
        goto unsupported;
    destination = &destination_copy;
    source = &source_copy;
    if (box)
        box = &box_copy;
    fc_aux(list, "copy-texture-destination", destination, sizeof(*destination), dx, dy, dz);
    fc_aux(list, "copy-texture-source", source, sizeof(*source), 0, 0, 0);
    if (box)
        fc_aux(list, "copy-texture-box", box, sizeof(*box), 0, 0, 0);
    destination_reference = device_acquire_copy_resource(device, destination->resource);
    source_reference = device_acquire_copy_resource(device, source->resource);
    if (!destination_reference || !source_reference || dz ||
        destination->type != 0 || source->type > 1 ||
        destination->resource->desc.dimension != 3 ||
        destination->resource->desc.depth_or_array_size != 1 ||
        destination->data.subresource >= destination->resource->desc.mip_levels ||
        (destination->resource->desc.flags & 2u))
        goto unsupported;
    struct xbox_resource *source_resource = source->resource;
    unsigned source_width, source_height;
    if (source->type == 0) {
        if (source_resource->desc.dimension != 3 || source_resource->desc.depth_or_array_size != 1 ||
            source_resource->desc.width > 16384 ||
            source->data.subresource >= source_resource->desc.mip_levels ||
            (source_resource->desc.flags & 2u))
            goto unsupported;
        source_width = image_mip_extent((unsigned)source_resource->desc.width, source->data.subresource);
        source_height = image_mip_extent(source_resource->desc.height, source->data.subresource);
    } else {
        if (source_resource->desc.dimension != 1 || source->data.placed.depth != 1)
            goto unsupported;
        source_width = source->data.placed.width;
        source_height = source->data.placed.height;
    }
    unsigned sx = box ? box->left : 0;
    unsigned sy = box ? box->top : 0;
    unsigned right = box ? box->right : source_width;
    unsigned bottom = box ? box->bottom : source_height;
    if ((box && (box->front != 0 || box->back != 1)) || right <= sx || bottom <= sy ||
        right > source_width || bottom > source_height)
        goto unsupported;
    unsigned width = right - sx, height = bottom - sy;
    struct vulkan_image_backing *src = source->type == 0 ? resource_get_copy_source(source_resource) : NULL;
    if (!src && source->type == 0 && !source_resource->desc.layout)
        goto unsupported;
    struct vulkan_command_segment *segment = command_list_get_vulkan_segment(list);
    struct vulkan_image_backing *dst = segment ? resource_get_vulkan_image(destination->resource, true) : NULL;
    bool ok = false;
    if (dst && src) {
        ok = command_segment_copy_image_region(segment, dst, destination->data.subresource,
                                               dx, dy, src, source->data.subresource, sx, sy, width, height);
    } else if (dst) {
        ok = copy_texture_from_guest(segment, (void *)list->base.parent, dst,
                                     destination->data.subresource, dx, dy, source, sx, sy, width, height);
    }
    image_backing_release(dst);
    image_backing_release(src);
    if (ok) {
        com_release(&source_reference->base);
        com_release(&destination_reference->base);
        return;
    }
unsupported:
    if (source_reference)
        com_release(&source_reference->base);
    if (destination_reference)
        com_release(&destination_reference->base);
    log_warn("CopyTextureRegion: unsupported location, layout or region");
}
