#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/command_allocator.h"
#include "internal/command_list.h"
#include "internal/command_queue.h"
#include "internal/command_signature.h"
#include "internal/debug/geometry.h"
#include "internal/debug/skinning.h"
#include "internal/descriptor.h"
#include "internal/device.h"
#include "internal/fence.h"
#include "internal/memory.h"
#include "internal/pipeline.h"
#include "internal/query_heap.h"
#include "internal/resource.h"
#include "internal/root_signature.h"
#include "internal/vulkan/device.h"

const uint8_t device_base_iid[16] = {
    0xf1,
    0x19,
    0x98,
    0x18,
    0xb6,
    0x1d,
    0x57,
    0x4b,
    0xbe,
    0x54,
    0x18,
    0x21,
    0x33,
    0x9b,
    0x85,
    0xf7,
};

const uint8_t device_iid[16] = {
    0x44,
    0xc3,
    0x05,
    0x54,
    0x57,
    0xd4,
    0x4e,
    0x44,
    0xb4,
    0xdd,
    0x23,
    0x66,
    0xe4,
    0x5a,
    0xee,
    0x39,
};

static struct d3d12_heap_properties *PE_MS_ABI
device_get_custom_heap_properties(struct d3d12_heap_properties *out,
                                  struct xbox_device *device,
                                  uint32_t node_mask,
                                  uint32_t heap_type)
{
    log_info("D3D12Device::GetCustomHeapProperties: "
             "caller=%p device=%p node_mask=0x%x heap_type=%u",
             __builtin_return_address(0),
             (void *)device,
             node_mask,
             heap_type);

    *out = (struct d3d12_heap_properties){
        .type = 4,                   /* CUSTOM */
        .memory_pool_preference = 1, /* L0 */
        .creation_node_mask = node_mask ? node_mask : 1,
        .visible_node_mask = node_mask ? node_mask : 1,
    };

    switch (heap_type) {
    case 1:                         /* DEFAULT */
        out->cpu_page_property = 1; /* NOT_AVAILABLE */
        break;

    case 2:                         /* UPLOAD */
        out->cpu_page_property = 2; /* WRITE_COMBINE */
        break;

    case 3:                         /* READBACK */
        out->cpu_page_property = 3; /* WRITE_BACK */
        break;

    default:
        log_err("Unsupported D3D12 heap type: %u", heap_type);
        *out = (struct d3d12_heap_properties){0};
        break;
    }

    return out;
}

static void device_destroy(struct com_object *object)
{
    struct xbox_device *device = (struct xbox_device *)object;
    skin_forget_device(device);
    geo_clear_cache();
    free(device->mappings);
    pthread_mutex_destroy(&device->frame_lock);
    pthread_mutex_destroy(&device->resource_lock);
}

static int32_t PE_MS_ABI device_set_frame_interval_x(
    struct xbox_device *device, void *output, uint32_t interval_us, uint32_t period, uint32_t flags)
{
    if (interval_us != 0) {
        pthread_mutex_lock(&device->frame_lock);
        device->frame_interval_ns = (uint64_t)interval_us * 1000;
        pthread_mutex_unlock(&device->frame_lock);
    }

    log_info("D3D12Device::SetFrameIntervalX: "
             "caller=%p device=%p output=%p "
             "interval_us=%u period=%u flags=0x%x",
             __builtin_return_address(0),
             (void *)device,
             output,
             interval_us,
             period,
             flags);

    return S_OK;
}

static int32_t PE_MS_ABI device_schedule_frame_event_x(struct xbox_device *device,
                                                       uint32_t type,
                                                       uint32_t offset_us,
                                                       const void *ancillary,
                                                       uint32_t flags)
{
    log_info("D3D12Device::ScheduleFrameEventX: "
             "caller=%p device=%p type=%u "
             "offset_us=%u ancillary=%p flags=0x%x",
             __builtin_return_address(0),
             (void *)device,
             type,
             offset_us,
             ancillary,
             flags);

    return S_OK;
}

static _Atomic uint64_t next_frame_token = 1;

static uint64_t monotonic_time_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;

    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static void wait_until_monotonic_ns(uint64_t deadline_ns)
{
    struct timespec deadline = {
        .tv_sec = (time_t)(deadline_ns / UINT64_C(1000000000)),
        .tv_nsec = (long)(deadline_ns % UINT64_C(1000000000)),
    };

    int result;

    do {
        result = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL);
    } while (result == EINTR);
}

/* Xbox frame-origin waits pace the game loop; returning immediately here
 * makes the guest spin through frames and grow its transient GPU workload. */
static uint64_t device_next_frame_origin(struct xbox_device *device)
{
    const uint64_t default_interval_ns = UINT64_C(16666667);
    uint64_t now = monotonic_time_ns();
    uint64_t interval_ns;
    uint64_t deadline_ns;

    pthread_mutex_lock(&device->frame_lock);

    interval_ns = device->frame_interval_ns != 0 ? device->frame_interval_ns : default_interval_ns;
    deadline_ns = device->next_frame_origin_ns;

    if (deadline_ns == 0 || deadline_ns <= now) {
        deadline_ns = now;
        device->next_frame_origin_ns = now + interval_ns;
    } else
        device->next_frame_origin_ns = deadline_ns + interval_ns;

    ++device->frame_wait_count;

    pthread_mutex_unlock(&device->frame_lock);

    return deadline_ns;
}

static int32_t PE_MS_ABI device_wait_frame_event_x(struct xbox_device *device,
                                                   uint32_t event_type,
                                                   uint32_t timeout_ms,
                                                   void *ancillary,
                                                   uint32_t flags,
                                                   uint64_t *token)
{
    if (!token)
        PATCH_RETURN_ERROR(E_POINTER);

    uint64_t deadline_ns = 0;

    if (event_type == 2) {
        deadline_ns = device_next_frame_origin(device);

        uint64_t now_ns = monotonic_time_ns();
        if (timeout_ms != UINT32_MAX && deadline_ns > now_ns &&
            deadline_ns - now_ns > (uint64_t)timeout_ms * UINT64_C(1000000)) {
            wait_until_monotonic_ns(now_ns + (uint64_t)timeout_ms * UINT64_C(1000000));
            *token = 0;
            return 1;
        }

        wait_until_monotonic_ns(deadline_ns);
    }

    *token = atomic_fetch_add_explicit(&next_frame_token, 1, memory_order_relaxed);

    if (*token <= 8 || ((*token & (*token - 1)) == 0))
        log_info("D3D12Device::WaitFrameEventX: "
                 "type=%u timeout=%u ancillary=%p "
                 "flags=0x%x token=%llu%s",
                 event_type,
                 timeout_ms,
                 ancillary,
                 flags,
                 (unsigned long long)*token,
                 event_type == 2 ? " (paced)" : "");

    return S_OK;
}

/* Device ABI coverage: XCL console_slots(Device), independently implemented
 * for the CPU-only discovery backend. Known HRESULT methods fail explicitly
 * rather than letting the generic permissive stub report false success. */
static int32_t PE_MS_ABI device_get_frame_statistics_x(
    struct xbox_device *device, uint64_t token, uint32_t type, uint32_t *count, void *statistics)
{
    log_dbg("GetFrameStatisticsX: device=%p token=%llu type=%#x (no actual flip)",
            (void *)device,
            (unsigned long long)token,
            type);
    if (!count || !statistics)
        PATCH_RETURN_ERROR(E_INVALIDARG);
    *count = 0;
    PATCH_RETURN_WARN((int32_t)UINT32_C(0x80004005)); /* E_FAIL: frame not flipped */
}

static uint32_t PE_MS_ABI device_get_node_count(struct xbox_device *device)
{
    (void)device;
    return 1;
}

static int32_t PE_MS_ABI device_set_debug_flags_x(struct xbox_device *device, uint32_t flags)
{
    atomic_store_explicit(&device->debug_flags, flags, memory_order_relaxed);
    log_dbg("SetDebugFlagsX: flags=%#x (stored only)", flags);
    return S_OK;
}

struct xbox_device *host_create_device(void)
{
    if (!vulkan_initialize())
        return NULL;
    struct xbox_device *device =
        (struct xbox_device *)com_create(sizeof(*device), "Device", device_iid, NULL, false);
    if (device == NULL)
        return NULL;

    if (pthread_mutex_init(&device->resource_lock, NULL) != 0) {
        com_release(&device->base);
        return NULL;
    }

    if (pthread_mutex_init(&device->frame_lock, NULL) != 0) {
        pthread_mutex_destroy(&device->resource_lock);
        com_release(&device->base);
        return NULL;
    }

    device->vulkan = &vulkan;
    device->base.destroy = device_destroy;
    atomic_init(&device->debug_flags, 0);
    COM_METHOD(&device->base, 7, device_get_node_count);
    COM_METHOD(&device->base, 10, device_create_graphics_pso_pc);
    COM_METHOD(&device->base, 11, device_create_compute_pso_pc);
    COM_METHOD(&device->base, 12, device_create_command_list_pc);
    COM_METHOD(&device->base, 17, device_create_cbv);
    COM_METHOD(&device->base, 22, device_create_sampler_pc);
    COM_METHOD(&device->base, 23, device_copy_descriptors);
    COM_METHOD(&device->base, 29, device_create_placed_resource_pc);
    COM_METHOD(&device->base, 38, device_get_copyable_footprints);
    COM_METHOD(&device->base, 44, device_create_placed_resource_x);
    COM_METHOD(&device->base, 52, device_set_debug_flags_x);
    COM_METHOD(&device->base, 56, device_serialize_pso_x);
    COM_METHOD(&device->base, 60, device_create_graphics_pso_x);
    COM_METHOD(&device->base, 62, device_create_compute_pso_x);
    COM_METHOD(&device->base, 66, device_serialize_pso_x);
    COM_METHOD(&device->base, 71, device_create_raw_uav_x);
    COM_METHOD(&device->base, 75, device_unregister_page_pool_x);
    COM_METHOD(&device->base, 76, device_create_committed_resource_76);
    COM_METHOD(&device->base, 81, device_get_frame_statistics_x);
    COM_METHOD(&device->base, 8, device_create_command_queue);
    COM_METHOD(&device->base, 9, device_create_command_allocator);
    COM_METHOD(&device->base, 14, device_create_descriptor_heap);
    COM_METHOD(&device->base, 15, device_get_descriptor_handle_increment_size);
    COM_METHOD(&device->base, 16, device_create_root_signature);
    COM_METHOD(&device->base, 18, device_create_shader_resource_view);
    COM_METHOD(&device->base, 19, device_create_unordered_access_view);
    COM_METHOD(&device->base, 20, device_create_render_target_view);
    COM_METHOD(&device->base, 21, device_create_depth_stencil_view);
    COM_METHOD(&device->base, 24, device_copy_descriptors_simple);
    COM_METHOD(&device->base, 25, device_get_resource_allocation_info);
    COM_METHOD(&device->base, 26, device_get_custom_heap_properties);
    COM_METHOD(&device->base, 27, device_create_committed_resource);
    COM_METHOD(&device->base, 36, device_create_fence);
    COM_METHOD(&device->base, 39, device_create_query_heap);
    COM_METHOD(&device->base, 41, device_create_command_signature);
    COM_METHOD(&device->base, 48, device_create_command_queue_x);
    COM_METHOD(&device->base, 55, device_create_derived_pipeline_state_x);
    COM_METHOD(&device->base, 57, device_deserialize_graphics_pipeline_state_x);
    COM_METHOD(&device->base, 61, device_create_sampler_x);
    COM_METHOD(&device->base, 67, device_deserialize_compute_pipeline_state_x);
    COM_METHOD(&device->base, 70, device_create_raw_srv_x);
    COM_METHOD(&device->base, 73, device_create_command_list_x);
    COM_METHOD(&device->base, 74, device_register_page_pool_x);
    COM_METHOD(&device->base, 78, device_set_frame_interval_x);
    COM_METHOD(&device->base, 79, device_schedule_frame_event_x);
    COM_METHOD(&device->base, 80, device_wait_frame_event_x);
    COM_METHOD(&device->base, 86, device_create_pipeline_state_x);
    COM_METHOD(&device->base, 108, device_get_resource_allocation_info_2);
    COM_METHOD(&device->base, 127, device_create_committed_resource_x);
    COM_METHOD(&device->base, 133, device_create_placed_resource_x);

    log_info("D3D12 COM mode: %s (all interfaces)", com_permissive() ? "permissive" : "strict");
    com_log_created(&device->base);
    return device;
}
