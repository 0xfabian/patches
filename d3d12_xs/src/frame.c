#define _POSIX_C_SOURCE 200809L

#include <stddef.h>
#include <time.h>

#include <log.h>

#include "frame.h"

static int vkxs_frame_now(uint64_t *now_ns)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        log_err("Failed to read monotonic frame clock");
        return -1;
    }

    *now_ns = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;

    return 0;
}

int vkxs_frame_init(struct vkxs_frame *frame)
{
    *frame = (struct vkxs_frame){0};

    int result = pthread_mutex_init(&frame->lock, NULL);

    if (result != 0)
        log_err("Failed to initialize frame clock mutex: %d", result);

    return result;
}

void vkxs_frame_destroy(struct vkxs_frame *frame)
{
    pthread_mutex_destroy(&frame->lock);
}

HRESULT vkxs_frame_set_interval(struct vkxs_frame *frame, struct dxgi_output *output, UINT interval_us, UINT period, enum d3d12_frame_interval_flags flags)
{
    if (output != NULL || flags != D3D12_FRAME_INTERVAL_FLAG_NONE) {
        log_warn("Unsupported frame interval output or flags");
        return E_NOTIMPL;
    }

    if (interval_us != 0 && period == 0)
        return E_INVALIDARG;

    /*
     * Xbox exposes a frame-origin clock independent of GPU submission.
     * The presentation period describes latency, not the origin cadence.
     * Keep the configuration and its deadline coherent under one lock.
     */
    pthread_mutex_lock(&frame->lock);

    if (interval_us == 0) {
        frame->first_tick_ns = 0;

        for (size_t i = 0; i < sizeof(frame->events) / sizeof(frame->events[0]); ++i)
            frame->events[i] = (struct vkxs_frame_event){0};
    } else if (frame->first_tick_ns != 0 && interval_us != frame->interval_us) {
        uint64_t now_ns;

        if (vkxs_frame_now(&now_ns) != 0) {
            pthread_mutex_unlock(&frame->lock);
            return E_FAIL;
        }

        /* Rebase all registered events together when the cadence changes. */
        frame->first_tick_ns = now_ns + (uint64_t)interval_us * 1000;

        for (size_t i = 0; i < sizeof(frame->events) / sizeof(frame->events[0]); ++i) {
            if (frame->events[i].scheduled)
                frame->events[i].next_deadline_ns = frame->first_tick_ns;
        }
    }

    frame->interval_us = interval_us;
    frame->period = interval_us != 0 ? period : 0;

    pthread_mutex_unlock(&frame->lock);

    /* TODO: Validate display-supported intervals when output support exists. */
    return interval_us != 0 ? S_OK : S_FALSE;
}

HRESULT vkxs_frame_schedule_event(struct vkxs_frame *frame, enum d3d12_frame_event event, UINT offset_us, const struct d3d12_schedule_frame_object_list *objects, enum d3d12_schedule_frame_event_flags flags)
{
    if ((event != D3D12_FRAME_EVENT_ORIGIN && event != D3D12_FRAME_EVENT_TYPE_2) ||
        offset_us != 0 || objects != NULL || flags != D3D12_SCHEDULE_FRAME_EVENT_FLAG_NONE) {
        log_warn("Unsupported frame event configuration: event=%u offset_us=%u objects=%p flags=%#x",
                 (unsigned int)event, offset_us, (void *)objects, (unsigned int)flags);
        return E_NOTIMPL;
    }

    pthread_mutex_lock(&frame->lock);

    if (frame->interval_us == 0) {
        pthread_mutex_unlock(&frame->lock);
        return E_INVALIDARG;
    }

    struct vkxs_frame_event *state = &frame->events[event];

    if (!state->scheduled) {
        uint64_t now_ns;

        if (vkxs_frame_now(&now_ns) != 0) {
            pthread_mutex_unlock(&frame->lock);
            return E_FAIL;
        }

        /*
         * Xbox can schedule several event types at the same frame tick.
         * Keep one clock epoch and an independent deadline per event so
         * consuming one event cannot discard another. The exact type-2
         * display semantics are not yet known; only its observed zero
         * offset registration is supported by this synthetic clock.
         */
        uint64_t interval_ns = (uint64_t)frame->interval_us * 1000;

        if (frame->first_tick_ns == 0)
            frame->first_tick_ns = now_ns + interval_ns;

        uint64_t deadline_ns = frame->first_tick_ns;

        if (now_ns >= deadline_ns)
            deadline_ns += ((now_ns - deadline_ns) / interval_ns + 1) * interval_ns;

        state->next_deadline_ns = deadline_ns;
        state->scheduled = true;
    }

    pthread_mutex_unlock(&frame->lock);

    return S_OK;
}
