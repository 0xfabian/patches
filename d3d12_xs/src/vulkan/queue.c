#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/debug/geometry.h"
#include "internal/debug/skinning.h"
#include "internal/vulkan/command.h"
#include "internal/vulkan/device.h"
#include "internal/vulkan/memory.h"
#include "internal/vulkan/present.h"
#include "internal/vulkan/queue.h"
#include "internal/vulkan/texture.h"

pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;

bool vulkan_begin_command_buffer(VkCommandPool *pool, VkCommandBuffer *cmd)
{
    VkCommandPoolCreateInfo p = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                 .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                 .queueFamilyIndex = vulkan.graphics_family};
    if (!VK(vkCreateCommandPool(vulkan.device, &p, NULL, pool)))
        return false;
    VkCommandBufferAllocateInfo a = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                     .commandPool = *pool,
                                     .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                     .commandBufferCount = 1};
    if (!VK(vkAllocateCommandBuffers(vulkan.device, &a, cmd)))
        return false;
    VkCommandBufferBeginInfo b = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                  .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    return VK(vkBeginCommandBuffer(*cmd, &b));
}

static bool vulkan_submit_command_buffers(VkQueue target_queue,
                                          uint32_t count,
                                          const VkCommandBuffer *cmds,
                                          VkFence fence,
                                          VkSemaphore signal)
{
    VkSubmitInfo s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                      .commandBufferCount = count,
                      .pCommandBuffers = cmds,
                      .signalSemaphoreCount = signal ? 1 : 0,
                      .pSignalSemaphores = signal ? &signal : NULL};
    pthread_mutex_lock(&queue_lock);
    bool ok = VK(vkQueueSubmit(target_queue, 1, &s, fence));
    pthread_mutex_unlock(&queue_lock);
    return ok;
}

bool vulkan_submit_command_buffer(VkQueue target_queue, VkCommandBuffer cmd,
                                  VkFence fence, VkSemaphore signal)
{
    return vulkan_submit_command_buffers(target_queue, 1, &cmd, fence, signal);
}

static void queue_retire_completed_segments(struct xbox_command_queue *command_queue)
{
    while (command_queue->in_flight_head &&
           vkGetFenceStatus(vulkan.device, command_queue->in_flight_head->fence) == VK_SUCCESS) {
        struct in_flight *p = command_queue->in_flight_head;
        command_queue->in_flight_head = p->next;
        if (!command_queue->in_flight_head)
            command_queue->in_flight_tail = NULL;
        command_queue->in_flight_count--;
        vkDestroyFence(vulkan.device, p->fence, NULL);
        p->record->complete = true;
        cache_finish(p->record, true);
        command_segment_release(p->record);
        free(p);
    }
}

bool queue_wait_vulkan(struct xbox_command_queue *command_queue)
{
    if (!command_queue || !command_queue->in_flight_tail)
        return true;
    if (!VK(vkWaitForFences(
            vulkan.device, 1, &command_queue->in_flight_tail->fence, VK_TRUE, UINT64_MAX)))
        return false;
    queue_retire_completed_segments(command_queue);
    return true;
}

void queue_destroy_vulkan_state(struct xbox_command_queue *command_queue)
{
    if (!command_queue)
        return;
    queue_destroy_presentation(command_queue);
    if (!queue_wait_vulkan(command_queue))
        log_err("[native] Vulkan queue wait failed");
    while (command_queue->in_flight_head) {
        struct in_flight *p = command_queue->in_flight_head;
        command_queue->in_flight_head = p->next;
        vkDestroyFence(vulkan.device, p->fence, NULL);
        command_segment_release(p->record);
        free(p);
    }
    command_queue->in_flight_tail = NULL;
    command_queue->in_flight_count = 0;
}

bool queue_submit_segment_with_signal(struct xbox_command_queue *command_queue,
                                      struct vulkan_command_segment *segment,
                                      VkSemaphore signal)
{
    if (!segment || !segment->work)
        return true;
    if (!command_queue || command_queue->desc.base.type != segment->type || !segment->closed ||
        segment->submitted)
        return false;
    queue_retire_completed_segments(command_queue);
    if (command_queue->in_flight_count >= 128 && !queue_wait_vulkan(command_queue))
        return false;
    for (struct pending_read *p = segment->reads; p; p = p->next)
        if (!run_pending_read(p)) {
            log_err("[native] guest upload failed va=%#llx bytes=%zu",
                    (unsigned long long)p->va,
                    p->bytes);
            return false;
        }
    /* Resolve animation actions in native queue order, after preceding guest
     * writes/waits, and before any command buffer using their outputs is submitted. */
    if (!skin_prepare_segment(segment))
        return false;
    struct in_flight *p = calloc(1, sizeof(*p));
    if (!p)
        return false;
    VkFenceCreateInfo f = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!VK(vkCreateFence(vulkan.device, &f, NULL, &p->fence))) {
        free(p);
        return false;
    }
    /* The ordered wrapper and PresentX hold geometry_submit_lock. */
    VkCommandBuffer cmds[2];
    uint32_t cmd_count = 0;
    if (segment->skin_preamble)
        cmds[cmd_count++] = segment->skin_preamble->command_buffer;
    cmds[cmd_count++] = segment->command_buffer;
    bool submitted = vulkan_submit_command_buffers(
        command_queue->vulkan_queue, cmd_count, cmds, p->fence, signal);
    if (submitted && segment->debug_mesh_draws) {
        geometry_submitted_draws += segment->debug_mesh_draws;
        geometry_submitted_triangles += segment->debug_mesh_triangles;
    }
    if (!submitted) {
        vkDestroyFence(vulkan.device, p->fence, NULL);
        free(p);
        return false;
    }
    command_segment_retain(segment);
    p->record = segment;
    if (command_queue->in_flight_tail)
        command_queue->in_flight_tail->next = p;
    else
        command_queue->in_flight_head = p;
    command_queue->in_flight_tail = p;
    command_queue->in_flight_count++;
    segment->submitted = true;
    return true;
}

/* Start the guest's color frame with the reconstructed scene, before the
 * first real UI draw on an observed presentation backing. This is a fallback
 * for the unimplemented deferred lighting/resolve pass, not an alpha-key
 * overlay. Both the scene and all subsequent guest draws use the same queue. */
static bool queue_resolve_geometry_locked(struct xbox_command_queue *queue,
                                          struct vulkan_image_backing *target)
{
    struct vulkan_image_backing *source;
    pthread_mutex_lock(&geometry_target_lock);
    source = geometry_color;
    pthread_mutex_unlock(&geometry_target_lock);
    if (!source || !target || source == target || target->swap ||
        target->desc.samples > 1 || target->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        !(target->desc.flags & 1u) || !target->attachment)
        return false;
    struct vulkan_command_segment *r = command_segment_create(0);
    if (!r)
        return false;
    struct vulkan_upload_slice b = command_segment_upload(r, 256);
    const float black[4] = {0, 0, 0, 0};
    struct vulkan_draw_parameters d = {
        .target = target, .textures = {{source, 0}}, .vb = b, .constants = b, .mode = 12, .blend = 2, .topology = 4, .count = 3, .instances = 1, .viewport = {0, 0, (float)target->desc.width, (float)target->desc.height, 0, 1}, .scissor = {0, 0, (int32_t)target->desc.width, (int32_t)target->desc.height}};
    /* Prepare and submit clear + resolve together. A failed recording cannot
     * clear the guest image without the matching scene draw. */
    bool ok = b.va && command_segment_clear_color(r, target, black, 0, NULL) &&
              vulkan_record_draw(r, &d) && command_segment_close(r) &&
              queue_submit_segment_with_signal(queue, r, VK_NULL_HANDLE);
    command_segment_release(r);
    if (ok)
        target->scene_epoch = geometry_scene_epoch;
    return ok;
}

bool queue_submit_segment(struct xbox_command_queue *command_queue,
                          struct vulkan_command_segment *segment)
{
    pthread_mutex_lock(&geometry_submit_lock);
    struct vulkan_image_backing *target = segment ? segment->scene_target : NULL;
    if (segment && segment->work && target && geometry_debug_mode() &&
        geometry_submitted_draws && target->scene_epoch != geometry_scene_epoch &&
        atomic_load_explicit(&target->present_seen, memory_order_acquire)) {
        /* Best effort: a missing resolve must not suppress the guest UI. */
        (void)queue_resolve_geometry_locked(command_queue, target);
    }
    bool ok = queue_submit_segment_with_signal(command_queue, segment, VK_NULL_HANDLE);
    pthread_mutex_unlock(&geometry_submit_lock);
    return ok;
}
