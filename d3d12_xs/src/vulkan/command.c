#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/command_queue.h"
#include "internal/debug/skinning.h"
#include "internal/format.h"
#include "internal/vulkan/command.h"
#include "internal/vulkan/device.h"
#include "internal/vulkan/image.h"
#include "internal/vulkan/memory.h"
#include "internal/vulkan/pipeline.h"
#include "internal/vulkan/queue.h"
#include "internal/vulkan/texture.h"

void command_segment_end_rendering(struct vulkan_command_segment *segment)
{
    if (segment->active_target) {
        vkCmdEndRendering(segment->command_buffer);
        segment->active_target = NULL;
        segment->active_depth = NULL;
    }
}

void vulkan_memory_barrier(VkCommandBuffer c)
{
    VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(c,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0,
                         1,
                         &b,
                         0,
                         NULL,
                         0,
                         NULL);
}

VkCommandBuffer command_segment_begin_commands(
    struct vulkan_command_segment *segment, bool synchronize)
{
    command_segment_end_rendering(segment);
    if (synchronize)
        vulkan_memory_barrier(segment->command_buffer);
    return segment->command_buffer;
}

bool command_segment_retain_image(struct vulkan_command_segment *segment,
                                  struct vulkan_image_backing *i)
{
    if (!i)
        return true;
    for (struct image_ref *p = segment->images; p; p = p->next)
        if (p->image == i)
            return true;
    struct image_ref *p = malloc(sizeof(*p));
    if (!p)
        return false;
    image_backing_retain(i);
    p->image = i;
    p->next = segment->images;
    segment->images = p;
    return true;
}

struct vulkan_command_segment *command_segment_create(unsigned type)
{
    if (!vulkan.device || !queue_type_supported(type))
        return NULL;
    struct vulkan_command_segment *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    atomic_init(&r->refs, 1);
    r->type = type;
    if (!vulkan_begin_command_buffer(&r->pool, &r->command_buffer)) {
        command_segment_release(r);
        return NULL;
    }
    return r;
}

void command_segment_retain(struct vulkan_command_segment *segment)
{
    if (segment)
        atomic_fetch_add_explicit(&segment->refs, 1, memory_order_relaxed);
}

void command_segment_release(struct vulkan_command_segment *segment)
{
    if (!segment || atomic_fetch_sub_explicit(&segment->refs, 1, memory_order_acq_rel) != 1)
        return;
    cache_finish(segment, segment->complete);
    skin_release_segment(segment);
    command_segment_release(segment->skin_preamble);
    while (segment->skin_uploads) {
        struct upload_page *p = segment->skin_uploads;
        segment->skin_uploads = p->next;
        upload_put(p);
    }
    if (segment->pool)
        vkDestroyCommandPool(vulkan.device, segment->pool, NULL);
    while (segment->uploads) {
        struct upload_page *p = segment->uploads;
        segment->uploads = p->next;
        upload_put(p);
    }
    while (segment->reads) {
        struct pending_read *p = segment->reads;
        segment->reads = p->next;
        free(p);
    }
    while (segment->ranges) {
        struct uploaded_range *p = segment->ranges;
        segment->ranges = p->next;
        free(p);
    }
    while (segment->descriptors) {
        struct descriptor_page *p = segment->descriptors;
        segment->descriptors = p->next;
        descriptor_put(p);
    }
    while (segment->images) {
        struct image_ref *p = segment->images;
        segment->images = p->next;
        image_backing_release(p->image);
        free(p);
    }
    free(segment);
}

bool command_segment_close(struct vulkan_command_segment *segment)
{
    if (!segment)
        return true;
    if (!segment->closed) {
        command_segment_end_rendering(segment);
        segment->closed = VK(vkEndCommandBuffer(segment->command_buffer));
    }
    return segment->closed;
}

bool command_segment_buffer_info(struct vulkan_command_segment *segment,
                                 struct vulkan_upload_slice b,
                                 VkDescriptorBufferInfo *info)
{
    size_t off;
    struct upload_page *p = upload_owner(segment, b.cpu, &off);
    if (!p || !b.size || b.size > p->size - off)
        return false;
    *info = (VkDescriptorBufferInfo){p->buffer, off, (b.size + 3u) & ~3u};
    return true;
}

static VkDescriptorSet command_segment_bind_descriptors(struct vulkan_command_segment *segment,
                                                        const struct vulkan_draw_parameters *draw)
{
    VkDescriptorImageInfo im[3];
    VkDescriptorBufferInfo buf[2];
    if (!command_segment_buffer_info(segment, draw->vb, buf) || !command_segment_buffer_info(segment, draw->constants, buf + 1))
        return VK_NULL_HANDLE;
    for (unsigned i = 0; i < 3; i++) {
        const struct vulkan_sampled_image *binding = &draw->textures[i];
        VkFormat format = sampled_image_format(binding);
        /* The current replacement shaders declare sampler2D, not usampler2D
         * or isampler2D. Never bind an incompatible numeric image type. */
        if (!format || vulkan_format_is_integer(format))
            return VK_NULL_HANDLE;
        VkImageView view = sample_view(binding);
        if (!view)
            return VK_NULL_HANDLE;
        struct vulkan_image_backing *image = binding->image ? binding->image : dummy_texture;
        bool linear = image->linear_filter;
        if (format != image->format) {
            VkFormatProperties properties;
            vkGetPhysicalDeviceFormatProperties(vulkan.physical_device, format, &properties);
            linear = (properties.optimalTilingFeatures &
                      VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        }
        im[i] = (VkDescriptorImageInfo){linear ? vulkan.linear_sampler : vulkan.nearest_sampler,
                                        view, VK_IMAGE_LAYOUT_GENERAL};
    }
    VkDescriptorSet set = command_segment_allocate_descriptor_set(
        segment, vulkan.replacement_set_layout);
    if (!set)
        return VK_NULL_HANDLE;
    VkWriteDescriptorSet w[5] = {0};
    for (unsigned i = 0; i < 5; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType =
            i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        if (i < 3)
            w[i].pImageInfo = &im[i];
        else
            w[i].pBufferInfo = &buf[i - 3];
    }
    vkUpdateDescriptorSets(vulkan.device, 5, w, 0, NULL);
    return set;
}

static VkRect2D vulkan_clamp_rect(const struct vulkan_rect *rectangle, unsigned w, unsigned h)
{
    int64_t x = rectangle ? rectangle->left : 0, y = rectangle ? rectangle->top : 0,
            x1 = rectangle ? rectangle->right : (int64_t)w,
            y1 = rectangle ? rectangle->bottom : (int64_t)h;
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (x > w)
        x = w;
    if (y > h)
        y = h;
    if (x1 > (int64_t)w)
        x1 = w;
    if (y1 > (int64_t)h)
        y1 = h;
    if (x1 < x)
        x1 = x;
    if (y1 < y)
        y1 = y;
    return (VkRect2D){{(int32_t)x, (int32_t)y}, {(uint32_t)(x1 - x), (uint32_t)(y1 - y)}};
}

static VkRenderingAttachmentInfo image_backing_attachment(struct vulkan_image_backing *image)
{
    return (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                       .imageView = image->attachment,
                                       .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                       .loadOp = image->swap ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                                                             : VK_ATTACHMENT_LOAD_OP_LOAD,
                                       .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
}

static void command_segment_begin_draw_rendering(struct vulkan_command_segment *segment,
                                                 struct vulkan_image_backing *target,
                                                 struct vulkan_image_backing *depth_target)
{
    VkRenderingAttachmentInfo color = image_backing_attachment(target), depth = {0};
    if (depth_target)
        depth = image_backing_attachment(depth_target);
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {target->desc.width, target->desc.height}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color,
        .pDepthAttachment = depth_target ? &depth : NULL,
        .pStencilAttachment =
            depth_target && (depth_target->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? &depth : NULL};
    if (segment->active_target != target || segment->active_depth != depth_target) {
        vkCmdBeginRendering(command_segment_begin_commands(segment, true), &ri);
        segment->active_target = target;
        segment->active_depth = depth_target;
    }
}

bool vulkan_record_draw(struct vulkan_command_segment *segment,
                        const struct vulkan_draw_parameters *draw)
{
    if (!segment || segment->closed || segment->type != 0 || !draw || !draw->target ||
        vulkan_format_is_integer(draw->target->format) ||
        !(draw->target->desc.flags & 1) || !draw->target->attachment || !draw->count ||
        !draw->instances || draw->topology < 1 || draw->topology > 5 ||
        (draw->depth && (!(draw->depth->desc.flags & 2) ||
                         draw->depth->desc.samples != draw->target->desc.samples ||
                         draw->depth->desc.width < draw->target->desc.width ||
                         draw->depth->desc.height < draw->target->desc.height)))
        return false;
    for (unsigned i = 0; i < 3; i++)
        if (draw->textures[i].image &&
            (draw->textures[i].image == draw->target || draw->textures[i].image->desc.samples > 1 ||
             !command_segment_retain_image(segment, draw->textures[i].image)))
            return false;
    if (!command_segment_retain_image(segment, draw->target) ||
        !command_segment_retain_image(segment, draw->depth))
        return false;
    size_t index_off = 0;
    struct upload_page *index_page = NULL;
    if (draw->indexed) {
        if (draw->index_format != 57 && draw->index_format != 42)
            return false;
        index_page = upload_owner(segment, draw->ib.cpu, &index_off);
        if (!index_page)
            return false;
    }
    size_t indirect_off = 0;
    struct upload_page *indirect_page = NULL;
    if (draw->indirect.va) {
        if (!draw->indexed || draw->indirect.size != sizeof(VkDrawIndexedIndirectCommand) ||
            draw->first_instance != 0)
            return false;
        indirect_page = upload_owner(segment, draw->indirect.cpu, &indirect_off);
        if (!indirect_page || indirect_off % 4u ||
            draw->indirect.size > indirect_page->size - indirect_off)
            return false;
    }
    bool alpha_target = draw->target->desc.format == 65;
    VkPipeline p = vulkan_get_replacement_pipeline(
        draw->target->format,
        draw->depth ? draw->depth->format : VK_FORMAT_UNDEFINED,
        draw->blend,
        draw->topology,
        draw->target->desc.samples ? draw->target->desc.samples : 1,
        alpha_target, draw->mode >= 20 && draw->mode <= 27);
    if (!p)
        return false;
    VkDescriptorSet set = command_segment_bind_descriptors(segment, draw);
    if (!set)
        return false;
    VkRect2D sc =
        vulkan_clamp_rect(&draw->scissor, draw->target->desc.width, draw->target->desc.height);
    if (!sc.extent.width || !sc.extent.height)
        return true;
    command_segment_begin_draw_rendering(segment, draw->target, draw->depth);
    vkCmdBindPipeline(segment->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(segment->command_buffer,
                            VK_PIPELINE_BIND_POINT_GRAPHICS,
                            vulkan.replacement_pipeline_layout,
                            0,
                            1,
                            &set,
                            0,
                            NULL);
    /* The guest uses D3D clip-space Y. A negative viewport performs the one
     * required Y flip without rewriting original vertex streams. */
    VkViewport vp = {draw->viewport.x,
                     draw->viewport.y + draw->viewport.h,
                     draw->viewport.w,
                     -draw->viewport.h,
                     draw->viewport.minz,
                     draw->viewport.maxz};
    vkCmdSetViewport(segment->command_buffer, 0, 1, &vp);
    vkCmdSetScissor(segment->command_buffer, 0, 1, &sc);
    uint32_t args[12] = {
        draw->mode,
        draw->stride,
        draw->cb_bytes,
        draw->rect,
        draw->first,
        draw->position_offset,
        draw->position_stride,
        draw->color_offset,
        draw->blend,
        (draw->video_linearize ? 1u : 0u) |
            (vulkan_format_is_srgb(draw->target->format) ? 2u : 0u) |
            (draw->textures[0].image && vulkan_format_is_srgb(sampled_image_format(&draw->textures[0]))
                 ? 4u
                 : 0u) |
            (alpha_target ? 8u : 0u) |
            (draw->mode == 12 && draw->textures[1].image ? 16u : 0u) |
            (draw->mode == 12 && draw->textures[1].image &&
                     vulkan_format_is_srgb(sampled_image_format(&draw->textures[1]))
                 ? 32u
                 : 0u)};
    float gamma_exponent = draw->video_gamma > 0.0f ? draw->video_gamma : 1.0f;
    memcpy(&args[10], &gamma_exponent, sizeof(gamma_exponent));
    vkCmdPushConstants(segment->command_buffer,
                       vulkan.replacement_pipeline_layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0,
                       sizeof(args),
                       args);
    if (draw->indexed) {
        vkCmdBindIndexBuffer(segment->command_buffer,
                             index_page->buffer,
                             index_off,
                             draw->index_format == 57 ? VK_INDEX_TYPE_UINT16
                                                      : VK_INDEX_TYPE_UINT32);
        if (indirect_page)
            vkCmdDrawIndexedIndirect(segment->command_buffer, indirect_page->buffer,
                                     indirect_off, 1, sizeof(VkDrawIndexedIndirectCommand));
        else
            vkCmdDrawIndexed(segment->command_buffer,
                             draw->count,
                             draw->instances,
                             draw->first,
                             draw->base,
                             draw->first_instance);
    } else
        vkCmdDraw(segment->command_buffer,
                  draw->rect ? 4 : draw->count,
                  draw->instances,
                  draw->rect ? 0 : draw->first,
                  draw->first_instance);
    segment->work = true;
    return true;
}

static bool clear_attachment(struct vulkan_command_segment *segment,
                             struct vulkan_image_backing *image,
                             VkImageAspectFlags aspect,
                             VkClearValue value,
                             unsigned n,
                             const struct vulkan_rect *rects)
{
    if (!segment || segment->closed || segment->type != 0 || !image || !image->attachment ||
        !aspect || (n && !rects) || !command_segment_retain_image(segment, image))
        return false;
    VkRenderingAttachmentInfo a = image_backing_attachment(image);
    bool color = aspect & VK_IMAGE_ASPECT_COLOR_BIT;
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {image->desc.width, image->desc.height}},
        .layerCount = 1,
        .colorAttachmentCount = color ? 1 : 0,
        .pColorAttachments = color ? &a : NULL,
        .pDepthAttachment = !color && (image->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? &a : NULL,
        .pStencilAttachment = !color && (image->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? &a : NULL};
    vkCmdBeginRendering(command_segment_begin_commands(segment, true), &ri);
    VkClearAttachment ca = {.aspectMask = aspect, .colorAttachment = 0, .clearValue = value};
    for (unsigned i = 0; i < (n ? n : 1); i++) {
        VkClearRect cr = {
            .rect = vulkan_clamp_rect(n ? rects + i : NULL, image->desc.width, image->desc.height),
            .layerCount = 1};
        if (cr.rect.extent.width && cr.rect.extent.height)
            vkCmdClearAttachments(segment->command_buffer, 1, &ca, 1, &cr);
    }
    vkCmdEndRendering(segment->command_buffer);
    segment->work = true;
    return true;
}

bool command_segment_clear_color(struct vulkan_command_segment *segment,
                                 struct vulkan_image_backing *image,
                                 const float c[4],
                                 unsigned n,
                                 const struct vulkan_rect *rects)
{
    if (!image || !(image->desc.flags & 1))
        return false;
    VkClearValue v;
    if (vulkan_format_is_uint(image->format)) {
        for (unsigned i = 0; i < 4; i++)
            v.color.uint32[i] = isnan(c[i]) || c[i] <= 0    ? 0
                                : c[i] >= (float)UINT32_MAX ? UINT32_MAX
                                                            : (uint32_t)c[i];
    } else if (vulkan_format_is_sint(image->format)) {
        for (unsigned i = 0; i < 4; ++i)
            v.color.int32[i] = isnan(c[i]) ? 0 : c[i] <= (float)INT32_MIN ? INT32_MIN
                                             : c[i] >= (float)INT32_MAX   ? INT32_MAX
                                                                          : (int32_t)c[i];
    } else {
        memcpy(v.color.float32, c, 16);
        if (image->desc.format == 65)
            v.color.float32[0] = c[3];
    }
    return clear_attachment(segment, image, VK_IMAGE_ASPECT_COLOR_BIT, v, n, rects);
}

bool command_segment_clear_depth(struct vulkan_command_segment *segment,
                                 struct vulkan_image_backing *image,
                                 unsigned flags,
                                 float depth,
                                 uint8_t stencil,
                                 unsigned n,
                                 const struct vulkan_rect *rects)
{
    if (!image || !(image->desc.flags & 2))
        return false;
    VkImageAspectFlags a =
        (flags & 1 ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (flags & 2 ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    if (!(a & image->aspect))
        return true;
    return clear_attachment(segment,
                            image,
                            a & image->aspect,
                            (VkClearValue){.depthStencil = {depth, stencil}},
                            n,
                            rects);
}

bool image_copy_region_valid(const struct vulkan_image_backing *image,
                             unsigned mip, unsigned x, unsigned y,
                             unsigned width, unsigned height)
{
    if (!image || image->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        mip >= image_mip_count(&image->desc) || !width || !height)
        return false;
    unsigned mip_width = image_mip_extent(image->desc.width, mip);
    unsigned mip_height = image_mip_extent(image->desc.height, mip);
    if (x > mip_width || width > mip_width - x || y > mip_height || height > mip_height - y)
        return false;
    bool compressed;
    if (!dxgi_format_block_bytes(image->desc.format, &compressed))
        return false;
    if (compressed && ((x & 3u) || (y & 3u) ||
                       ((width & 3u) && x + width != mip_width) ||
                       ((height & 3u) && y + height != mip_height)))
        return false;
    if (image->desc.samples > 1 && (x || y || width != mip_width || height != mip_height))
        return false;
    return true;
}

bool command_segment_copy_image_region(struct vulkan_command_segment *segment,
                                       struct vulkan_image_backing *destination,
                                       unsigned destination_mip, unsigned dx, unsigned dy,
                                       struct vulkan_image_backing *source,
                                       unsigned source_mip, unsigned sx, unsigned sy,
                                       unsigned width, unsigned height)
{
    if (!segment || segment->closed || !destination || !source || destination == source ||
        !dxgi_views_compatible(destination->desc.format, source->desc.format) ||
        destination->desc.samples != source->desc.samples ||
        !image_copy_region_valid(destination, destination_mip, dx, dy, width, height) ||
        !image_copy_region_valid(source, source_mip, sx, sy, width, height) ||
        !command_segment_retain_image(segment, destination) ||
        !command_segment_retain_image(segment, source))
        return false;
    VkImageCopy copy = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, source_mip, 0, 1},
        .srcOffset = {(int32_t)sx, (int32_t)sy, 0},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, destination_mip, 0, 1},
        .dstOffset = {(int32_t)dx, (int32_t)dy, 0},
        .extent = {width, height, 1},
    };
    VkCommandBuffer command_buffer = command_segment_begin_commands(segment, true);
    vkCmdCopyImage(command_buffer, source->image, VK_IMAGE_LAYOUT_GENERAL,
                   destination->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    vulkan_memory_barrier(segment->command_buffer);
    atomic_store_explicit(&destination->copy_recorded, true, memory_order_release);
    segment->work = true;
    return true;
}

bool command_segment_copy_image(struct vulkan_command_segment *segment,
                                struct vulkan_image_backing *destination,
                                struct vulkan_image_backing *source)
{
    if (!destination || !source || destination->desc.width != source->desc.width ||
        destination->desc.height != source->desc.height ||
        image_mip_count(&destination->desc) != image_mip_count(&source->desc))
        return false;
    for (unsigned mip = 0; mip < image_mip_count(&source->desc); ++mip) {
        if (!command_segment_copy_image_region(segment, destination, mip, 0, 0, source, mip, 0, 0,
                                               image_mip_extent(source->desc.width, mip), image_mip_extent(source->desc.height, mip)))
            return false;
    }
    return true;
}
