#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/debug/geometry.h"
#include "internal/debug/hud.h"
#include "internal/vulkan/command.h"
#include "internal/vulkan/device.h"
#include "internal/vulkan/image.h"
#include "internal/vulkan/memory.h"
#include "internal/vulkan/present.h"
#include "internal/vulkan/queue.h"

static pthread_mutex_t present_lock = PTHREAD_MUTEX_INITIALIZER;

/* WSI shares the native graphics queue. Acquire waits are local to the
 * presentation worker; the GPU signals the present semaphore directly. */
static struct {
    VkSurfaceKHR surface;
    VkSwapchainKHR swap;
    VkExtent2D extent;
    VkFormat format;
    struct vulkan_image_backing **images;
    VkSemaphore *ready;
    uint32_t count;
    VkFence acquire;
    uint32_t window_w, window_h;
    struct xbox_command_queue *owner;
} wsi;

static void queue_destroy_swapchain(struct xbox_command_queue *command_queue)
{
    if (!vulkan.device)
        return;
    if (command_queue) {
        queue_wait_vulkan(command_queue);
        pthread_mutex_lock(&queue_lock);
        vkQueueWaitIdle(command_queue->vulkan_queue);
        pthread_mutex_unlock(&queue_lock);
    }
    for (unsigned i = 0; i < wsi.count; i++) {
        if (wsi.images)
            image_backing_release(wsi.images[i]);
        if (wsi.ready && wsi.ready[i])
            vkDestroySemaphore(vulkan.device, wsi.ready[i], NULL);
    }
    free(wsi.images);
    free(wsi.ready);
    wsi.images = NULL;
    wsi.ready = NULL;
    wsi.count = 0;
    if (wsi.swap)
        vkDestroySwapchainKHR(vulkan.device, wsi.swap, NULL);
    wsi.swap = VK_NULL_HANDLE;
    if (wsi.acquire)
        vkDestroyFence(vulkan.device, wsi.acquire, NULL);
    wsi.acquire = VK_NULL_HANDLE;
}

void queue_destroy_presentation(struct xbox_command_queue *command_queue)
{
    pthread_mutex_lock(&present_lock);
    if (wsi.owner == command_queue) {
        queue_destroy_swapchain(command_queue);
        if (wsi.surface)
            vkDestroySurfaceKHR(vulkan.instance, wsi.surface, NULL);
        memset(&wsi, 0, sizeof(wsi));
    }
    pthread_mutex_unlock(&present_lock);
}

static bool queue_create_swapchain(struct xbox_command_queue *command_queue)
{
    if (wsi.owner && wsi.owner != command_queue)
        return false;
    wsi.owner = command_queue;
    if (!window_surface)
        return false;
    uint32_t w = 0, h = 0;
    if (!window_surface(vulkan.instance, &wsi.surface, &w, &h) || !w || !h)
        return false;
    if (wsi.swap && wsi.window_w == w && wsi.window_h == h)
        return true;
    queue_destroy_swapchain(command_queue);
    wsi.window_w = w;
    wsi.window_h = h;
    VkBool32 supports = 0;
    if (!VK(vkGetPhysicalDeviceSurfaceSupportKHR(
            vulkan.physical_device, vulkan.graphics_family, wsi.surface, &supports)) ||
        !supports) {
        log_err("[native] graphics family cannot present to SDL surface");
        return false;
    }
    VkSurfaceCapabilitiesKHR caps;
    if (!VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
            vulkan.physical_device, wsi.surface, &caps)) ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        return false;
    uint32_t n = 0;
    if (!VK(vkGetPhysicalDeviceSurfaceFormatsKHR(vulkan.physical_device, wsi.surface, &n, NULL)) ||
        !n)
        return false;
    VkSurfaceFormatKHR *formats = calloc(n, sizeof(*formats));
    if (!formats)
        return false;
    if (!VK(vkGetPhysicalDeviceSurfaceFormatsKHR(
            vulkan.physical_device, wsi.surface, &n, formats))) {
        free(formats);
        return false;
    }
    VkSurfaceFormatKHR f = formats[0];
    for (unsigned i = 0; i < n; i++)
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
            formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            f = formats[i];
            break;
        }
    free(formats);
    if (f.format == VK_FORMAT_UNDEFINED)
        f.format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D e = caps.currentExtent;
    if (e.width == UINT32_MAX) {
        e.width = w;
        e.height = h;
        if (e.width < caps.minImageExtent.width)
            e.width = caps.minImageExtent.width;
        if (e.width > caps.maxImageExtent.width)
            e.width = caps.maxImageExtent.width;
        if (e.height < caps.minImageExtent.height)
            e.height = caps.minImageExtent.height;
        if (e.height > caps.maxImageExtent.height)
            e.height = caps.maxImageExtent.height;
    }
    if (!e.width || !e.height)
        return false;
    n = caps.minImageCount + 1;
    if (caps.maxImageCount && n > caps.maxImageCount)
        n = caps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & alpha))
        alpha = (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha &
                                              (~caps.supportedCompositeAlpha + 1));
    VkSwapchainCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
                                   .surface = wsi.surface,
                                   .minImageCount = n,
                                   .imageFormat = f.format,
                                   .imageColorSpace = f.colorSpace,
                                   .imageExtent = e,
                                   .imageArrayLayers = 1,
                                   .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                   .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                   .preTransform = caps.currentTransform,
                                   .compositeAlpha = alpha,
                                   .presentMode = VK_PRESENT_MODE_FIFO_KHR,
                                   .clipped = VK_TRUE};
    if (!VK(vkCreateSwapchainKHR(vulkan.device, &ci, NULL, &wsi.swap)))
        goto fail;
    wsi.extent = e;
    wsi.format = f.format;
    if (!VK(vkGetSwapchainImagesKHR(vulkan.device, wsi.swap, &n, NULL)) || !n)
        goto fail;
    VkImage *images = calloc(n, sizeof(*images));
    wsi.images = calloc(n, sizeof(*wsi.images));
    wsi.ready = calloc(n, sizeof(*wsi.ready));
    if (!images || !wsi.images || !wsi.ready) {
        free(images);
        goto fail;
    }
    if (!VK(vkGetSwapchainImagesKHR(vulkan.device, wsi.swap, &n, images))) {
        free(images);
        goto fail;
    }
    wsi.count = n;
    for (unsigned i = 0; i < n; i++) {
        struct vulkan_image_backing *im = calloc(1, sizeof(*im));
        if (!im) {
            free(images);
            goto fail;
        }
        atomic_init(&im->refs, 1);
        atomic_init(&im->copy_recorded, false);
        atomic_init(&im->present_seen, false);
        im->desc =
            (struct vulkan_image_desc){.width = e.width,
                                       .height = e.height,
                                       .format = f.format == VK_FORMAT_B8G8R8A8_UNORM ? 87 : 28,
                                       .flags = 1,
                                       .levels = 1,
                                       .layers = 1,
                                       .samples = 1};
        im->format = f.format;
        im->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        im->image = images[i];
        im->swap = true;
        wsi.images[i] = im;
        im->attachment = image_backing_create_view(im, (VkComponentMapping){0, 0, 0, 0});
        VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (!im->attachment || !VK(vkCreateSemaphore(vulkan.device, &si, NULL, &wsi.ready[i]))) {
            free(images);
            goto fail;
        }
    }
    free(images);
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!VK(vkCreateFence(vulkan.device, &fi, NULL, &wsi.acquire)))
        goto fail;
    log_info("[native] Vulkan swapchain %ux%u images=%u", e.width, e.height, n);
    return true;
fail:
    queue_destroy_swapchain(command_queue);
    return false;
}

bool queue_present_vulkan(struct xbox_command_queue *command_queue,
                          struct vulkan_image_backing *image)
{
    if (!command_queue || command_queue->desc.base.type != 0 || !image || image->desc.samples > 1)
        return false;
    pthread_mutex_lock(&present_lock);
    bool ok = false, geometry_locked = false;
    struct hud_sample sample = {0};
    if (!queue_create_swapchain(command_queue))
        goto out;
    uint32_t index;
    VkResult vr = vkAcquireNextImageKHR(
        vulkan.device, wsi.swap, UINT64_MAX, VK_NULL_HANDLE, wsi.acquire, &index);
    if (vr == VK_ERROR_OUT_OF_DATE_KHR) {
        queue_destroy_swapchain(command_queue);
        goto out;
    }
    if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR)
        goto out;
    if (!VK(vkWaitForFences(vulkan.device, 1, &wsi.acquire, VK_TRUE, UINT64_MAX)) ||
        !VK(vkResetFences(vulkan.device, 1, &wsi.acquire)))
        goto reset;
    struct vulkan_command_segment *r = command_segment_create(0);
    if (!r)
        goto reset;
    pthread_mutex_lock(&geometry_submit_lock);
    geometry_locked = true;
    struct vulkan_image_backing *debug_color = NULL, *debug_depth = NULL;
    uint64_t debug_draws = geometry_submitted_draws;
    if (debug_draws) {
        pthread_mutex_lock(&geometry_target_lock);
        debug_color = geometry_color;
        debug_depth = geometry_depth;
        pthread_mutex_unlock(&geometry_target_lock);
    }
    unsigned mode = geometry_debug_mode();
    bool debug_shown = mode && debug_color;
    bool integrated = debug_shown && image->scene_epoch == geometry_scene_epoch;
    struct vulkan_image_backing *source = debug_shown && !integrated ? debug_color : image;
    sample = hud_read_sample();
    struct vulkan_upload_slice b = command_segment_upload(r, 256);
    struct vulkan_draw_parameters d = {
        .target = wsi.images[index],
        .textures = {{source, 0}},
        .vb = b,
        .constants = b,
        .mode = 12,
        .blend = 2,
        .topology = 4,
        .count = 3,
        .instances = 1,
        .viewport = {0, 0, (float)wsi.extent.width, (float)wsi.extent.height, 0, 1},
        .scissor = {0, 0, (int32_t)wsi.extent.width, (int32_t)wsi.extent.height}};
    /* No black-key overlay: use the game framebuffer once it has received
     * the ordered scene resolve. If its UI target is still unknown, keep
     * the geometry-only preview rather than guessing its alpha. */
    vulkan_image_barrier(
        r->command_buffer, d.target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    ok = vulkan_record_draw(r, &d);
    if (ok) {
        debug_hud_record(r, d.target, mode, debug_shown, integrated, debug_draws,
                         geometry_submitted_triangles, &sample);
        command_segment_end_rendering(r);
        vulkan_image_barrier(
            r->command_buffer, d.target, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        /* Present first, then clear the debug images in the SAME command
         * buffer. No debug submission can slip between sampling and clearing. */
        if (debug_color && debug_depth &&
            command_segment_retain_image(r, debug_color) &&
            command_segment_retain_image(r, debug_depth)) {
            VkClearColorValue black = {{0, 0, 0, 0}};
            VkClearDepthStencilValue far_depth = {0.0f, 0};
            VkImageSubresourceRange cr = image_backing_subresource_range(debug_color);
            VkImageSubresourceRange dr = image_backing_subresource_range(debug_depth);
            vulkan_memory_barrier(r->command_buffer);
            vkCmdClearColorImage(r->command_buffer, debug_color->image,
                                 VK_IMAGE_LAYOUT_GENERAL, &black, 1, &cr);
            vkCmdClearDepthStencilImage(r->command_buffer, debug_depth->image,
                                        VK_IMAGE_LAYOUT_GENERAL, &far_depth, 1, &dr);
            /* The guest color target is cleared at the NEXT ordered scene
             * resolve, before its UI draws. Do not clear a presented image
             * here: the guest may still sample it for history or copies. */
        } else if (debug_draws) {
            /* Keep this frame's debug count if we cannot safely clear. */
            debug_draws = 0;
        }
        ok = command_segment_close(r) &&
             queue_submit_segment_with_signal(command_queue, r, wsi.ready[index]);
        if (ok)
            ++geometry_scene_epoch;
        if (ok && debug_draws) {
            geometry_submitted_draws = 0;
            geometry_submitted_triangles = 0;
            static unsigned debug_frames;
            unsigned frame = ++debug_frames;
            if (frame <= 8 || !(frame & (frame - 1)))
                log_dbg("[geometry] present frame=%u draws=%llu mode=%u",
                        frame, (unsigned long long)debug_draws, geometry_debug_mode());
        }
    }
    pthread_mutex_unlock(&geometry_submit_lock);
    geometry_locked = false;
    command_segment_release(r);
    if (!ok)
        goto reset;
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                           .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &wsi.ready[index],
                           .swapchainCount = 1,
                           .pSwapchains = &wsi.swap,
                           .pImageIndices = &index};
    pthread_mutex_lock(&queue_lock);
    vr = vkQueuePresentKHR(command_queue->vulkan_queue, &pi);
    pthread_mutex_unlock(&queue_lock);
    if (vr == VK_ERROR_OUT_OF_DATE_KHR || vr == VK_SUBOPTIMAL_KHR) {
        queue_destroy_swapchain(command_queue);
        ok = vr == VK_SUBOPTIMAL_KHR;
    } else
        ok = vr == VK_SUCCESS;
    goto out;
reset:
    queue_destroy_swapchain(command_queue);
    ok = false;
out:
    if (geometry_locked)
        pthread_mutex_unlock(&geometry_submit_lock);
    if (ok) {
        hud_commit_sample(&sample);
        hud_present_completed(hud_now_ns());
    }
    pthread_mutex_unlock(&present_lock);
    return ok;
}
