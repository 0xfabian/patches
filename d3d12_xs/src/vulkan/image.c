#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/format.h"
#include "internal/vulkan/device.h"
#include "internal/vulkan/image.h"
#include "internal/vulkan/memory.h"
#include "internal/vulkan/queue.h"

static pthread_mutex_t view_lock = PTHREAD_MUTEX_INITIALIZER;

VkImageSubresourceRange image_backing_subresource_range(const struct vulkan_image_backing *i)
{
    return (VkImageSubresourceRange){
        i->aspect, 0, i->desc.levels ? i->desc.levels : 1, 0, i->desc.layers ? i->desc.layers : 1};
}

void vulkan_image_barrier(VkCommandBuffer c,
                          struct vulkan_image_backing *i,
                          VkImageLayout old,
                          VkImageLayout new)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = old == VK_IMAGE_LAYOUT_UNDEFINED || old == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                             ? 0
                             : VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
        .dstAccessMask = new == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                             ? 0
                             : VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
        .oldLayout = old,
        .newLayout = new,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = i->image,
        .subresourceRange = image_backing_subresource_range(i)};
    vkCmdPipelineBarrier(c,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0,
                         0,
                         NULL,
                         0,
                         NULL,
                         1,
                         &b);
}

VkImageView image_backing_create_view(struct vulkan_image_backing *i, VkComponentMapping m)
{
    VkImageView v = VK_NULL_HANDLE;
    VkImageViewCreateInfo c = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                               .image = i->image,
                               .viewType = VK_IMAGE_VIEW_TYPE_2D,
                               .format = i->format,
                               .components = m,
                               .subresourceRange = {i->aspect, 0, 1, 0, 1}};
    if (!VK(vkCreateImageView(vulkan.device, &c, NULL, &v)))
        return VK_NULL_HANDLE;
    return v;
}

static bool image_initialize(struct vulkan_image_backing *i, bool clear)
{
    VkCommandBuffer cmd;
    if (!vulkan_begin_command_buffer(&i->init_pool, &cmd))
        return false;
    vulkan_image_barrier(cmd, i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    if (clear) {
        VkImageSubresourceRange rr = image_backing_subresource_range(i);
        if (i->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
            VkClearDepthStencilValue d = {0.0f, 0}; /* reverse-Z debug depth */
            vkCmdClearDepthStencilImage(cmd, i->image, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &rr);
        } else {
            VkClearColorValue c = {{0, 0, 0, 0}};
            vkCmdClearColorImage(cmd, i->image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &rr);
        }
    }
    if (!VK(vkEndCommandBuffer(cmd)))
        return false;
    VkFenceCreateInfo f = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    if (!VK(vkCreateFence(vulkan.device, &f, NULL, &fence)))
        return false;
    if (!vulkan_submit_command_buffer(vulkan.graphics_queue, cmd, fence, VK_NULL_HANDLE)) {
        vkDestroyFence(vulkan.device, fence, NULL);
        return false;
    }
    i->init_fence = fence;
    return true;
}

struct vulkan_image_backing *
image_backing_create(const struct vulkan_image_desc *description)
{
    if (!vulkan.device || !description || !description->width || !description->height ||
        description->width > vulkan.physical_properties.limits.maxImageDimension2D ||
        description->height > vulkan.physical_properties.limits.maxImageDimension2D ||
        description->layers > 1)
        return NULL;
    VkFormat f = vulkan_format_from_dxgi(description->format);
    if (!f)
        return NULL;
    struct vulkan_image_backing *i = calloc(1, sizeof(*i));
    if (!i)
        return NULL;
    atomic_init(&i->refs, 1);
    atomic_init(&i->copy_recorded, false);
    atomic_init(&i->present_seen, false);
    i->desc = *description;
    i->desc.levels = image_mip_count(description);
    i->format = f;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vulkan.physical_device, f, &fp);
    i->linear_filter =
        (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    i->aspect = description->flags & 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    if (f == VK_FORMAT_D24_UNORM_S8_UINT)
        i->aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (description->flags & 2)
        use |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else {
        use |= VK_IMAGE_USAGE_SAMPLED_BIT;
        if (description->flags & 1)
            use |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if ((description->flags & 4) &&
            (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
            use |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    i->mutable_format = description->mutable_views &&
                        i->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
                        dxgi_format_family(description->format) != 0;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                            .flags = i->mutable_format ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                            .imageType = VK_IMAGE_TYPE_2D,
                            .format = f,
                            .extent = {description->width, description->height, 1},
                            .mipLevels = description->levels ? description->levels : 1,
                            .arrayLayers = 1,
                            .samples =
                                description->samples ? description->samples : VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = use,
                            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImageFormatProperties ip;
    VkResult format_result = vkGetPhysicalDeviceImageFormatProperties(
        vulkan.physical_device, f, ci.imageType, ci.tiling, use, ci.flags, &ip);
    if (format_result == VK_ERROR_FORMAT_NOT_SUPPORTED && i->mutable_format) {
        ci.flags = 0;
        i->mutable_format = false;
        format_result = vkGetPhysicalDeviceImageFormatProperties(
            vulkan.physical_device, f, ci.imageType, ci.tiling, use, ci.flags, &ip);
    }
    if (format_result != VK_SUCCESS ||
        !(ip.sampleCounts & ci.samples) || ci.mipLevels > ip.maxMipLevels ||
        description->width > ip.maxExtent.width || description->height > ip.maxExtent.height)
        goto fail;
    VkMemoryRequirements req;
    if (!VK(vkCreateImage(vulkan.device, &ci, NULL, &i->image)))
        goto fail;
    vkGetImageMemoryRequirements(vulkan.device, i->image, &req);
    if (!vulkan_allocate_memory(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &i->memory) ||
        !VK(vkBindImageMemory(vulkan.device, i->image, i->memory, 0)))
        goto fail;
    if (description->flags & 3) {
        i->attachment = image_backing_create_view(i, (VkComponentMapping){0, 0, 0, 0});
        if (!i->attachment)
            goto fail;
    }
    if (!image_initialize(i, description->address == UINT64_MAX))
        goto fail;
    return i;
fail:
    image_backing_release(i);
    return NULL;
}

void image_backing_retain(struct vulkan_image_backing *i)
{
    if (i)
        atomic_fetch_add_explicit(&i->refs, 1, memory_order_relaxed);
}

void image_backing_release(struct vulkan_image_backing *i)
{
    if (!i || atomic_fetch_sub_explicit(&i->refs, 1, memory_order_acq_rel) != 1)
        return;
    if (i->init_fence) {
        vkWaitForFences(vulkan.device, 1, &i->init_fence, VK_TRUE, UINT64_MAX);
        vkDestroyFence(vulkan.device, i->init_fence, NULL);
    }
    if (i->init_pool)
        vkDestroyCommandPool(vulkan.device, i->init_pool, NULL);
    while (i->views) {
        struct view_entry *v = i->views;
        i->views = v->next;
        vkDestroyImageView(vulkan.device, v->view, NULL);
        free(v);
    }
    if (i->attachment)
        vkDestroyImageView(vulkan.device, i->attachment, NULL);
    if (i->image && !i->swap)
        vkDestroyImage(vulkan.device, i->image, NULL);
    if (i->memory)
        vkFreeMemory(vulkan.device, i->memory, NULL);
    free(i);
}

VkFormat sampled_image_format(const struct vulkan_sampled_image *binding)
{
    if (!binding->image)
        return dummy_texture ? dummy_texture->format : VK_FORMAT_UNDEFINED;
    return binding->view_format ? vulkan_format_from_dxgi(binding->view_format)
                                : binding->image->format;
}

VkImageView sample_view(const struct vulkan_sampled_image *binding)
{
    struct vulkan_image_backing *image = binding->image ? binding->image : dummy_texture;
    VkFormat format = sampled_image_format(binding);
    unsigned first = binding->first_mip;
    unsigned count = binding->mip_count ? binding->mip_count : 1;
    unsigned mapping = binding->mapping ? binding->mapping : 0x1688u;

    if (!image || image->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !format ||
        image->desc.samples > 1 || first >= image->desc.levels ||
        count > image->desc.levels - first ||
        (format != image->format &&
         (!image->mutable_format ||
          !dxgi_views_compatible(image->desc.format, binding->view_format))))
        return VK_NULL_HANDLE;

    pthread_mutex_lock(&view_lock);
    for (struct view_entry *entry = image->views; entry; entry = entry->next) {
        if (entry->mapping == mapping && entry->format == format &&
            entry->first_mip == first && entry->mip_count == count) {
            pthread_mutex_unlock(&view_lock);
            return entry->view;
        }
    }

    VkFormatProperties properties;
    vkGetPhysicalDeviceFormatProperties(vulkan.physical_device, format, &properties);
    if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        pthread_mutex_unlock(&view_lock);
        return VK_NULL_HANDLE;
    }

    static const VkComponentSwizzle swizzles[] = {
        VK_COMPONENT_SWIZZLE_R,
        VK_COMPONENT_SWIZZLE_G,
        VK_COMPONENT_SWIZZLE_B,
        VK_COMPONENT_SWIZZLE_A,
        VK_COMPONENT_SWIZZLE_ZERO,
        VK_COMPONENT_SWIZZLE_ONE,
    };
    VkComponentSwizzle selectors[4];
    for (unsigned index = 0; index < 4; ++index) {
        unsigned selector = (mapping >> (index * 3)) & 7u;
        selectors[index] = selector < 6 ? swizzles[selector] : VK_COMPONENT_SWIZZLE_ZERO;
        if (image->desc.format == 65) {
            if (selector < 3)
                selectors[index] = VK_COMPONENT_SWIZZLE_ZERO;
            else if (selector == 3)
                selectors[index] = VK_COMPONENT_SWIZZLE_R;
        }
    }

    /* A sampled sRGB view must not inherit storage-image usage. */
    VkImageViewUsageCreateInfo usage = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
    };
    VkImageViewCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = &usage,
        .image = image->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .components = {selectors[0], selectors[1], selectors[2], selectors[3]},
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, first, count, 0, 1},
    };
    struct view_entry *entry = calloc(1, sizeof(*entry));
    VkImageView view = VK_NULL_HANDLE;
    if (entry) {
        if (VK(vkCreateImageView(vulkan.device, &info, NULL, &view))) {
            entry->mapping = mapping;
            entry->format = format;
            entry->first_mip = first;
            entry->mip_count = count;
            entry->view = view;
            entry->next = image->views;
            image->views = entry;
        } else {
            free(entry);
            view = VK_NULL_HANDLE;
        }
    }
    pthread_mutex_unlock(&view_lock);
    return view;
}
