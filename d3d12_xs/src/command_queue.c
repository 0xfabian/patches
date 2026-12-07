#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/command_queue.h"
#include "internal/debug/frame_capture.h"
#include "internal/fence.h"
#include "internal/memory.h"
#include "internal/resource.h"
#include "internal/vulkan/command.h"
#include "internal/vulkan/image.h"
#include "internal/vulkan/present.h"
#include "internal/vulkan/queue.h"

#define GPU_TIMESTAMP_FREQUENCY UINT64_C(1000000000)

struct xbox_present_plane {
    uint64_t token;
    uint32_t resource_count;
    uint32_t padding;

    struct xbox_resource *const *resources;
    const struct d3d12_rect *source_rects;
    const float *destination_placement;

    int32_t color_space;
    int32_t scale_filter;

    uint32_t extended_desc_count;
    uint32_t padding2;
    const void *extended_descs;

    uint32_t flags;
    uint32_t padding3;
};

_Static_assert(sizeof(struct xbox_present_plane) == 0x48, "Invalid presentation plane layout");

static void queue_job_free(struct queue_job *job);

static void PE_MS_ABI queue_execute_command_lists_x(struct xbox_command_queue *queue,
                                                    uint32_t count,
                                                    struct xbox_command_list *const *lists,
                                                    uint64_t frame_token,
                                                    uint32_t flags);

static int32_t PE_MS_ABI queue_present_x(struct xbox_command_queue *queue,
                                         uint32_t plane_count,
                                         const struct xbox_present_plane *planes,
                                         const void *parameters);

static void *queue_worker_main(void *arg);

static void queue_publish_present(struct xbox_command_queue *queue,
                                  struct vulkan_image_backing *image);

static const uint8_t queue_iid[16] = {
    0xa6,
    0x70,
    0xc8,
    0x0e,
    0x7e,
    0x5d,
    0x22,
    0x4c,
    0x8c,
    0xfc,
    0x5b,
    0xaa,
    0xe0,
    0x76,
    0x16,
    0xed,
};

bool queue_type_supported(unsigned t)
{
    return t == 0 || t == 2 || t == 3;
}

static bool queue_enqueue(struct xbox_command_queue *queue, struct queue_job *job)
{
    pthread_mutex_lock(&queue->work_lock);
    if (queue->work_stop || queue->work_count >= 4096 ||
        job->bytes > 512u * 1024u * 1024u - queue->work_bytes) {
        pthread_mutex_unlock(&queue->work_lock);
        return false;
    }
    fc_enqueue(queue, job);
    if (queue->work_tail)
        queue->work_tail->next = job;
    else
        queue->work_head = job;
    queue->work_tail = job;
    queue->work_count++;
    queue->work_bytes += job->bytes;
    pthread_cond_signal(&queue->work_ready);
    pthread_mutex_unlock(&queue->work_lock);
    return true;
}

static void native_queue_destroy(struct com_object *object)
{
    struct xbox_command_queue *queue = (struct xbox_command_queue *)object;
    pthread_mutex_lock(&queue->work_lock);
    queue->work_stop = true;
    pthread_cond_signal(&queue->work_ready);
    pthread_mutex_unlock(&queue->work_lock);
    pthread_join(queue->worker, NULL);
    pthread_cond_destroy(&queue->work_ready);
    pthread_mutex_destroy(&queue->work_lock);
    queue_destroy_vulkan_state(queue);
}

static int32_t PE_MS_ABI queue_get_timestamp_frequency(struct xbox_command_queue *queue,
                                                       uint64_t *frequency)
{
    if (!frequency)
        PATCH_RETURN_ERROR(E_POINTER);

    *frequency = GPU_TIMESTAMP_FREQUENCY;

    log_info("D3D12CommandQueue::GetTimestampFrequency: "
             "caller=%p queue=%p frequency=%llu",
             __builtin_return_address(0),
             (void *)queue,
             (unsigned long long)*frequency);

    return S_OK;
}

static int32_t PE_MS_ABI queue_signal(struct xbox_command_queue *queue,
                                      struct xbox_fence *fence,
                                      uint64_t value)
{
    if (!fence)
        PATCH_RETURN_ERROR(E_POINTER);

    log_info("D3D12CommandQueue::Signal: "
             "caller=%p queue=%p fence=%p value=%llu",
             __builtin_return_address(0),
             (void *)queue,
             (void *)fence,
             (unsigned long long)value);

    struct queue_job *job = calloc(1, sizeof(*job));
    if (!job)
        return E_OUTOFMEMORY;
    job->kind = QUEUE_JOB_SIGNAL;
    job->bytes = sizeof(*job);
    job->fence = fence;
    job->fence_value = value;
    com_add_ref(&fence->base);
    if (!queue_enqueue(queue, job)) {
        queue_job_free(job);
        return E_FAIL;
    }
    return S_OK;
}

static int32_t create_queue(struct xbox_device *device,
                            const struct d3d12_command_queue_desc_x *desc,
                            bool is_extended,
                            const uint8_t *iid,
                            void **out)
{
    log_iid("CreateCommandQueue", iid);
    if (!iid_equal(iid, queue_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_command_queue *queue = (struct xbox_command_queue *)com_create(
        sizeof(*queue), "CommandQueue", queue_iid, &device->base, true);
    if (queue == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    queue->desc = *desc;
    queue->is_extended = is_extended;
    queue->vulkan_queue =
        queue_type_supported(desc->base.type) ? device->vulkan->graphics_queue : VK_NULL_HANDLE;
    if (!queue->vulkan_queue) {
        com_release(&queue->base);
        return E_FAIL;
    }
    if (pthread_mutex_init(&queue->work_lock, NULL) != 0) {
        queue_destroy_vulkan_state(queue);
        com_release(&queue->base);
        return E_FAIL;
    }
    if (pthread_cond_init(&queue->work_ready, NULL) != 0) {
        pthread_mutex_destroy(&queue->work_lock);
        queue_destroy_vulkan_state(queue);
        com_release(&queue->base);
        return E_FAIL;
    }
    if (pthread_create(&queue->worker, NULL, queue_worker_main, queue) != 0) {
        pthread_cond_destroy(&queue->work_ready);
        pthread_mutex_destroy(&queue->work_lock);
        queue_destroy_vulkan_state(queue);
        com_release(&queue->base);
        return E_FAIL;
    }
    queue->base.destroy = native_queue_destroy;

    COM_METHOD(&queue->base, 16, queue_signal);
    COM_METHOD(&queue->base, 18, queue_get_timestamp_frequency);
    COM_METHOD(&queue->base, 31, queue_copy_page_mappings_batch_x);
    COM_METHOD(&queue->base, 32, queue_present_x);
    COM_METHOD(&queue->base, 35, queue_execute_command_lists_x);

    *out = queue;
    com_log_created(&queue->base);
    return S_OK;
}

int32_t PE_MS_ABI device_create_command_queue(struct xbox_device *device,
                                              const struct d3d12_command_queue_desc *desc,
                                              const uint8_t *iid,
                                              void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_info(
        "D3D12Device::CreateCommandQueue: caller=%p type=%u priority=%d flags=0x%x node_mask=0x%x",
        __builtin_return_address(0),
        desc->type,
        desc->priority,
        desc->flags,
        desc->node_mask);

    struct d3d12_command_queue_desc_x full = {.base = *desc};
    return create_queue(device, &full, false, iid, out);
}

int32_t PE_MS_ABI
device_create_command_queue_x(struct xbox_device *device,
                              const struct d3d12_command_queue_desc_x *desc,
                              const uint8_t *iid,
                              void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_info(
        "D3D12Device::CreateCommandQueueX: caller=%p type=%u priority=%d flags=0x%x node_mask=0x%x "
        "extended=[0x%x, 0x%x, 0x%x, 0x%x]",
        __builtin_return_address(0),
        desc->base.type,
        desc->base.priority,
        desc->base.flags,
        desc->base.node_mask,
        desc->extended[0],
        desc->extended[1],
        desc->extended[2],
        desc->extended[3]);
    return create_queue(device, desc, true, iid, out);
}

static void queue_job_free(struct queue_job *job)
{
    if (!job)
        return;
    if (job->lists) {
        for (uint32_t i = 0; i < job->count; i++) {
            struct queue_submission_list *l = job->lists + i;
            free(l->writes);
            for (size_t j = 0; j < l->segment_count; j++)
                command_segment_release(l->segments[j].record);
            free(l->segments);
            if (l->allocator)
                com_release(&l->allocator->base);
        }
        free(job->lists);
    }
    if (job->fence)
        com_release(&job->fence->base);
    image_backing_release(job->present_image);
    free(job);
}

static void queue_execute_submission(struct xbox_command_queue *queue,
                                     uint32_t count,
                                     struct queue_submission_list *lists,
                                     uint64_t frame_token)
{
    (void)frame_token;
    for (uint32_t i = 0; i < count; i++) {
        struct queue_submission_list *list = &lists[i];
        size_t segment = 0;
        for (size_t j = 0; j <= list->write_count; j++) {
            while (segment < list->segment_count && list->segments[segment].before == j) {
                if (!queue_submit_segment(queue, list->segments[segment++].record)) {
                    log_err("[native] command submission failed list=%p", list->origin);
                    PATCH_ABORT();
                }
            }
            if (j == list->write_count)
                break;
            /* Host writes, waits, and CPU-backed bulk copies are ordered after preceding real GPU
             * work. */
            if (!queue_wait_vulkan(queue))
                PATCH_ABORT();
            if (!execute_gpu_write((struct xbox_device *)queue->base.parent, &list->writes[j])) {
                const char *v = getenv("LOADER_D3D12_SKIP_FAILED_OPS");
                const struct deferred_gpu_write *op = &list->writes[j];
                log_err("[queue] deferred %s failed: list=%p op=%zu address=%#llx value=%#llx "
                        "comparison=%u",
                        op->is_wait ? "wait" : "write",
                        list->origin,
                        j,
                        (unsigned long long)op->address,
                        (unsigned long long)op->value,
                        op->comparison);
                if (!v || strcmp(v, "1"))
                    PATCH_ABORT();
            }
        }
    }
}

static void *queue_worker_main(void *arg)
{
    struct xbox_command_queue *queue = arg;
    for (;;) {
        pthread_mutex_lock(&queue->work_lock);
        while (!queue->work_head && !queue->work_stop)
            pthread_cond_wait(&queue->work_ready, &queue->work_lock);
        struct queue_job *job = queue->work_head;
        if (!job) {
            pthread_mutex_unlock(&queue->work_lock);
            return NULL;
        }
        queue->work_head = job->next;
        if (!queue->work_head)
            queue->work_tail = NULL;
        queue->work_count--;
        queue->work_bytes -= job->bytes;
        pthread_mutex_unlock(&queue->work_lock);
        fc_worker(queue, job, false);
        switch (job->kind) {
        case QUEUE_JOB_EXECUTE:
            queue_execute_submission(queue, job->count, job->lists, job->token);
            break;
        case QUEUE_JOB_SIGNAL:
            if (!queue_wait_vulkan(queue))
                PATCH_ABORT();
            fence_signal(job->fence, job->fence_value);
            break;
        case QUEUE_JOB_PRESENT:
            queue_publish_present(queue, job->present_image);
            break;
        }
        fc_worker(queue, job, true);
        queue_job_free(job);
    }
}

static void PE_MS_ABI queue_execute_command_lists_x(struct xbox_command_queue *queue,
                                                    uint32_t count,
                                                    struct xbox_command_list *const *lists,
                                                    uint64_t frame_token,
                                                    uint32_t flags)
{
    (void)flags;
    if (count && !lists)
        PATCH_ABORT();
    if (!count)
        return;
    struct queue_job *job = calloc(1, sizeof(*job));
    if (!job)
        PATCH_ABORT();
    job->kind = QUEUE_JOB_EXECUTE;
    job->count = count;
    job->token = frame_token;
    if (count > 4096)
        goto fail;
    job->bytes = sizeof(*job) + (size_t)count * sizeof(*job->lists);
    job->lists = calloc(count, sizeof(*job->lists));
    if (!job->lists)
        goto fail;
    for (uint32_t i = 0; i < count; i++) {
        struct xbox_command_list *src = lists[i];
        struct queue_submission_list *dst = job->lists + i;
        if (!src)
            goto fail;
        dst->origin = src;
        fc_snapshot_list(dst, src);
        dst->type = src->desc.type;
        dst->closed = src->closed;
        dst->draw_count = src->graphics.draw_count;
        dst->dispatch_count = src->graphics.dispatch_count;
        dst->indirect_count = src->graphics.indirect_count;
        dst->allocator = src->allocator;
        if (dst->allocator)
            com_add_ref(&dst->allocator->base);
        if (src->write_count) {
            if (src->write_count > SIZE_MAX / sizeof(*dst->writes))
                goto fail;
            size_t bytes = src->write_count * sizeof(*dst->writes);
            if (bytes > 512u * 1024u * 1024u - job->bytes)
                goto fail;
            dst->writes = malloc(bytes);
            if (!dst->writes)
                goto fail;
            job->bytes += bytes;
            memcpy(dst->writes, src->writes, src->write_count * sizeof(*dst->writes));
            dst->write_count = src->write_count;
        }
        if (src->segment_count) {
            if (!src->closed || src->native_error)
                goto fail;
            dst->segments = calloc(src->segment_count, sizeof(*dst->segments));
            if (!dst->segments)
                goto fail;
            for (size_t j = 0; j < src->segment_count; j++) {
                dst->segments[j] = src->segments[j];
                command_segment_retain(dst->segments[j].record);
                dst->segment_count++;
            }
        }
    }
    if (!queue_enqueue(queue, job))
        goto fail;
    return;
fail:
    queue_job_free(job);
    log_err("D3D12 queue submission snapshot/enqueue failed");
    PATCH_ABORT();
}

static int32_t PE_MS_ABI queue_present_x(struct xbox_command_queue *queue,
                                         uint32_t plane_count,
                                         const struct xbox_present_plane *planes,
                                         const void *parameters)
{
    log_info("D3D12CommandQueue::PresentX: "
             "caller=%p queue=%p planes=%u parameters=%p",
             __builtin_return_address(0),
             (void *)queue,
             plane_count,
             (const void *)parameters);

    if (plane_count && !planes)
        PATCH_RETURN_ERROR(E_POINTER);

    for (uint32_t i = 0; i < plane_count; ++i) {
        const struct xbox_present_plane *plane = &planes[i];

        log_info("Present plane[%u]: token=%llu resources=%u "
                 "color_space=%d scale_filter=%d flags=0x%x",
                 i,
                 (unsigned long long)plane->token,
                 plane->resource_count,
                 plane->color_space,
                 plane->scale_filter,
                 plane->flags);

        if (plane->resource_count && !plane->resources)
            PATCH_RETURN_ERROR(E_POINTER);

        for (uint32_t j = 0; j < plane->resource_count; ++j) {
            struct xbox_resource *resource = plane->resources[j];

            if (!resource)
                PATCH_RETURN_ERROR(E_POINTER);

            log_info("Present resource[%u]: object=%p "
                     "address=0x%llx size=%llux%u format=%u",
                     j,
                     (void *)resource,
                     (unsigned long long)resource->gpu_address,
                     (unsigned long long)resource->desc.width,
                     resource->desc.height,
                     resource->desc.format);
        }

        if (plane->source_rects) {
            const struct d3d12_rect *rect = plane->source_rects;

            log_info("Present source rectangle: [%d,%d,%d,%d]",
                     rect->left,
                     rect->top,
                     rect->right,
                     rect->bottom);
        }
    }

    struct queue_job *job = calloc(1, sizeof(*job));
    if (!job)
        return E_OUTOFMEMORY;
    job->kind = QUEUE_JOB_PRESENT;
    job->bytes = sizeof(*job);
    job->has_plane = plane_count != 0;
    if (plane_count) {
        job->token = planes[0].token;
        if (planes[0].resource_count) {
            job->present_address = planes[0].resources[0]->gpu_address;
            job->present_image = resource_get_vulkan_image(planes[0].resources[0], true);
            if (job->present_image)
                atomic_store_explicit(&job->present_image->present_seen, true, memory_order_release);
        }
    }
    if (!queue_enqueue(queue, job)) {
        queue_job_free(job);
        return E_FAIL;
    }
    return S_OK;
}

static void queue_publish_present(struct xbox_command_queue *queue,
                                  struct vulkan_image_backing *image)
{
    if (!image)
        return;
    if (!queue_present_vulkan(queue, image)) {
        static atomic_uint misses;
        unsigned n = atomic_fetch_add(&misses, 1) + 1;
        if (n <= 8 || !(n & (n - 1)))
            log_err("[native] PresentX failed (%u)", n);
    }
}
