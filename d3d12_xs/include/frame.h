#ifndef __VKXS_FRAME_H__
#define __VKXS_FRAME_H__

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include <win_types.h>
#include <hresult.h>

struct dxgi_output;
struct d3d12_schedule_frame_object_list;

enum d3d12_frame_interval_flags {
    D3D12_FRAME_INTERVAL_FLAG_NONE = 0,
};

enum d3d12_frame_event {
    D3D12_FRAME_EVENT_ORIGIN = 0,
    D3D12_FRAME_EVENT_TYPE_2 = 2,
};

enum d3d12_schedule_frame_event_flags {
    D3D12_SCHEDULE_FRAME_EVENT_FLAG_NONE = 0,
};

_Static_assert(sizeof(enum d3d12_frame_interval_flags) == 4, "Invalid frame interval flags ABI");
_Static_assert(sizeof(enum d3d12_frame_event) == 4, "Invalid frame event ABI");
_Static_assert(sizeof(enum d3d12_schedule_frame_event_flags) == 4, "Invalid frame event flags ABI");

struct vkxs_frame_event {
    bool scheduled;
    uint64_t next_deadline_ns;
};

struct vkxs_frame {
    pthread_mutex_t lock;
    uint32_t interval_us;
    uint32_t period;
    uint64_t first_tick_ns;
    struct vkxs_frame_event events[3];
};

/**
 * @brief Initialize the device-owned frame clock.
 *
 * @param frame Frame state to initialize.
 *
 * @return Zero on success, nonzero on failure.
 */
int vkxs_frame_init(struct vkxs_frame *frame);

/**
 * @brief Destroy the frame clock after all users have released the device.
 *
 * @param frame Successfully initialized frame state.
 */
void vkxs_frame_destroy(struct vkxs_frame *frame);

/**
 * @brief Configure the frame origin cadence and presentation period.
 *
 * @param frame Device frame state.
 * @param output Optional guest display output (currently unsupported).
 * @param interval_us Time between frame origins in microseconds.
 * @param period Number of intervals from origin to target presentation.
 * @param flags Guest frame interval flags.
 *
 * @return HRESULT indicating success or failure.
 */
HRESULT vkxs_frame_set_interval(struct vkxs_frame *frame, struct dxgi_output *output, UINT interval_us, UINT period, enum d3d12_frame_interval_flags flags);

/**
 * @brief Register periodic frame events on the host monotonic clock.
 *
 * @param frame Device frame state.
 * @param event Guest event type (currently origin and numeric type 2).
 * @param offset_us Event offset in microseconds (currently zero only).
 * @param objects Optional guest objects to signal (currently unsupported).
 * @param flags Guest scheduling flags.
 *
 * @return HRESULT indicating success or failure.
 *
 * @note Registration does not block or submit GPU work.
 */
HRESULT vkxs_frame_schedule_event(struct vkxs_frame *frame, enum d3d12_frame_event event, UINT offset_us, const struct d3d12_schedule_frame_object_list *objects, enum d3d12_schedule_frame_event_flags flags);

#endif /* __VKXS_FRAME_H__ */
