#include <vulkan/vulkan.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

#include <win_types.h>
#include <com.h>
#include <log.h>

#include "command_allocator.h"
#include "command_list.h"
#include "command_queue.h"
#include "descriptor.h"
#include "device.h"
#include "fence.h"
#include "frame.h"
#include "heap.h"

struct vkxs_queue_slot {
    uint32_t family_index;
    uint32_t queue_index;
    atomic_bool reserved;
};

struct vkxs_device {
    struct com_object base;

    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;

    uint32_t graphics_family;
    uint32_t compute_family;

    struct vkxs_queue_slot *queue_slots;
    size_t queue_slot_count;

    struct vkxs_frame frame;
};

struct vkxs_device_vtable {
    HRESULT (PE_MS_ABI *query_interface)(struct vkxs_device *, const IID *, void **);
    ULONG (PE_MS_ABI *add_ref)(struct vkxs_device *);
    ULONG (PE_MS_ABI *release)(struct vkxs_device *);
    HRESULT (PE_MS_ABI *get_private_data)(struct vkxs_device *, const GUID *, UINT *, void *);
    HRESULT (PE_MS_ABI *set_private_data)(struct vkxs_device *, const GUID *, UINT, const void *);
    HRESULT (PE_MS_ABI *set_private_data_interface)(struct vkxs_device *, const GUID *, const void *);
    HRESULT (PE_MS_ABI *set_name)(struct vkxs_device *, LPCWSTR);
    UINT (PE_MS_ABI *get_node_count)(struct vkxs_device *);
    HRESULT (PE_MS_ABI *create_command_queue)(struct vkxs_device *, const struct d3d12_command_queue_desc *, const IID *, void **);

    HRESULT (PE_MS_ABI *create_command_allocator)(struct vkxs_device *, enum d3d12_command_list_type, const IID *, void **);

    void (PE_MS_ABI *reserved_10_14[5])(void);

    UINT (PE_MS_ABI *get_descriptor_handle_increment_size)(struct vkxs_device *, enum d3d12_descriptor_heap_type);

    void (PE_MS_ABI *reserved_16_25[10])(void);

    struct d3d12_heap_properties (PE_MS_ABI *get_custom_heap_properties)(struct vkxs_device *, UINT, enum d3d12_heap_type);

    void (PE_MS_ABI *reserved_27_35[9])(void);

    HRESULT (PE_MS_ABI *create_fence)(struct vkxs_device *, UINT64, enum d3d12_fence_flags, const IID *, void **);

    void (PE_MS_ABI *reserved_37_47[11])(void);

    HRESULT (PE_MS_ABI *create_command_queue_x)(struct vkxs_device *, const struct d3d12_command_queue_desc_x *, const IID *, void **);

    void (PE_MS_ABI *reserved_49_72[24])(void);

    HRESULT (PE_MS_ABI *create_command_list_x)(struct vkxs_device *, const struct d3d12_command_list_desc_x *, struct vkxs_command_allocator *, struct vkxs_pipeline *, const IID *, void **);

    void (PE_MS_ABI *reserved_74_77[4])(void);

    HRESULT (PE_MS_ABI *set_frame_interval_x)(struct vkxs_device *, struct dxgi_output *, UINT, UINT, enum d3d12_frame_interval_flags);

    HRESULT (PE_MS_ABI *schedule_frame_event_x)(struct vkxs_device *, enum d3d12_frame_event, UINT, const struct d3d12_schedule_frame_object_list *, enum d3d12_schedule_frame_event_flags);

    void (PE_MS_ABI *reserved_80_133[54])(void);
};

_Static_assert(offsetof(struct vkxs_device_vtable, schedule_frame_event_x) == 0x278, "Invalid ScheduleFrameEventX vtable offset");
_Static_assert(offsetof(struct vkxs_device_vtable, set_frame_interval_x) == 0x270, "Invalid SetFrameIntervalX vtable offset");
_Static_assert(offsetof(struct vkxs_device_vtable, create_command_list_x) == 0x248, "Invalid CreateCommandListX vtable offset");
_Static_assert(offsetof(struct vkxs_device_vtable, create_command_queue_x) == 0x180, "Invalid CreateCommandQueueX vtable offset");
_Static_assert(offsetof(struct vkxs_device_vtable, create_fence) == 36 * sizeof(void *), "Invalid CreateFence vtable offset");
_Static_assert(sizeof(struct vkxs_device_vtable) == 134 * sizeof(void *), "Invalid device vtable size");

static const IID iunknown_iid = GUID_INIT(0x00000000, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
static const IID object_iid = GUID_INIT(0xc4fec28f, 0x7966, 0x4e95, 0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8);
static const IID device_base_iid = GUID_INIT(0x189819f1, 0x1db6, 0x4b57, 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7);
static const IID device_iid = GUID_INIT(0x5405c344, 0xd457, 0x444e, 0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39);

static bool vkxs_device_supports_interface(const IID *iid)
{
    return guid_equal(iid, &iunknown_iid) ||
           guid_equal(iid, &object_iid) ||
           guid_equal(iid, &device_base_iid) ||
           guid_equal(iid, &device_iid);
}

static void vkxs_device_destroy(struct vkxs_device *device)
{
    if (device->device != VK_NULL_HANDLE)
        vkDestroyDevice(device->device, NULL);

    if (device->instance != VK_NULL_HANDLE)
        vkDestroyInstance(device->instance, NULL);

    vkxs_frame_destroy(&device->frame);
    free(device->queue_slots);
    free(device);
}

unsigned int vkxs_device_ref(struct vkxs_device *device)
{
    return com_object_add_ref(&device->base);
}

unsigned int vkxs_device_unref(struct vkxs_device *device)
{
    unsigned int refs = com_object_release(&device->base);

    if (refs == 0)
        vkxs_device_destroy(device);

    return refs;
}

VkDevice vkxs_device_get_handle(struct vkxs_device *device)
{
    return device->device;
}

static HRESULT PE_MS_ABI vkxs_device_query_interface(struct vkxs_device *device,
                                                     const IID *iid,
                                                     void **out)
{
    log_dbg("ID3D12Device::QueryInterface: this=%p iid=%p out=%p",
            (void *)device, (void *)iid, (void *)out);

    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!vkxs_device_supports_interface(iid))
        return E_NOINTERFACE;

    com_object_add_ref(&device->base);
    *out = device;

    return S_OK;
}

static ULONG PE_MS_ABI vkxs_device_add_ref(struct vkxs_device *device)
{
    unsigned int refs = vkxs_device_ref(device);

    log_dbg("ID3D12Device::AddRef: this=%p refs=%u", (void *)device, refs);

    return refs;
}

static ULONG PE_MS_ABI vkxs_device_release(struct vkxs_device *device)
{
    log_dbg("ID3D12Device::Release: this=%p", (void *)device);

    return vkxs_device_unref(device);
}

static HRESULT PE_MS_ABI vkxs_device_get_private_data(struct vkxs_device *device,
                                                      const GUID *guid,
                                                      UINT *size,
                                                      void *data)
{
    log_dbg("ID3D12Device::GetPrivateData: this=%p guid=%p size=%p data=%p",
            (void *)device, (void *)guid, (void *)size, data);

    return E_NOTIMPL;
}

static HRESULT PE_MS_ABI vkxs_device_set_private_data(struct vkxs_device *device,
                                                      const GUID *guid,
                                                      UINT size,
                                                      const void *data)
{
    log_dbg("ID3D12Device::SetPrivateData: this=%p guid=%p size=%u data=%p",
            (void *)device, (void *)guid, size, (void *)data);

    return E_NOTIMPL;
}

static HRESULT PE_MS_ABI vkxs_device_set_private_data_interface(struct vkxs_device *device,
                                                                const GUID *guid,
                                                                const void *data)
{
    log_dbg("ID3D12Device::SetPrivateDataInterface: this=%p guid=%p data=%p",
            (void *)device, (void *)guid, (void *)data);

    return E_NOTIMPL;
}

static HRESULT PE_MS_ABI vkxs_device_set_name(struct vkxs_device *device, LPCWSTR name)
{
    log_dbg("ID3D12Device::SetName: this=%p name=%p", (void *)device, (void *)name);

    return E_NOTIMPL;
}

static UINT PE_MS_ABI vkxs_device_get_node_count(struct vkxs_device *device)
{
    log_dbg("ID3D12Device::GetNodeCount: this=%p", (void *)device);

    return 1;
}

static struct d3d12_heap_properties PE_MS_ABI vkxs_device_get_custom_heap_properties(struct vkxs_device *device,
                                                                                   UINT node_mask,
                                                                                   enum d3d12_heap_type heap_type)
{
    log_dbg("ID3D12Device::GetCustomHeapProperties: this=%p node_mask=%#x heap_type=%u",
            (void *)device, node_mask, (unsigned int)heap_type);

    return vkxs_heap_get_custom_properties(node_mask, heap_type);
}

static HRESULT PE_MS_ABI vkxs_device_create_command_queue(struct vkxs_device *device,
                                                         const struct d3d12_command_queue_desc *desc,
                                                         const IID *iid,
                                                         void **out)
{
    log_dbg("ID3D12Device::CreateCommandQueue: this=%p desc=%p iid=%p out=%p",
            (void *)device, (void *)desc, (void *)iid, (void *)out);

    return vkxs_command_queue_create(device, desc, iid, out);
}

static HRESULT PE_MS_ABI vkxs_device_create_command_allocator(struct vkxs_device *device,
                                                             enum d3d12_command_list_type type,
                                                             const IID *iid,
                                                             void **out)
{
    log_dbg("ID3D12Device::CreateCommandAllocator: this=%p type=%u iid=%p out=%p",
            (void *)device, (unsigned int)type, (void *)iid, (void *)out);

    return vkxs_command_allocator_create(device, type, iid, out);
}

static UINT PE_MS_ABI vkxs_device_get_descriptor_handle_increment_size(struct vkxs_device *device,
                                                                     enum d3d12_descriptor_heap_type type)
{
    UINT size = vkxs_descriptor_get_increment_size(type);

    log_dbg("ID3D12Device::GetDescriptorHandleIncrementSize: this=%p type=%u size=%u",
            (void *)device, (unsigned int)type, size);

    return size;
}

static HRESULT PE_MS_ABI vkxs_device_create_fence(struct vkxs_device *device,
                                                 UINT64 initial_value,
                                                 enum d3d12_fence_flags flags,
                                                 const IID *iid,
                                                 void **out)
{
    log_dbg("ID3D12Device::CreateFence: this=%p initial_value=%llu flags=%#x iid=%p out=%p",
            (void *)device, (unsigned long long)initial_value, (unsigned int)flags, (void *)iid, (void *)out);

    return vkxs_fence_create(device, initial_value, flags, iid, out);
}

static HRESULT PE_MS_ABI vkxs_device_create_command_queue_x(struct vkxs_device *device,
                                                           const struct d3d12_command_queue_desc_x *desc,
                                                           const IID *iid,
                                                           void **out)
{
    log_dbg("ID3D12Device::CreateCommandQueueX: this=%p desc=%p iid=%p out=%p",
            (void *)device, (void *)desc, (void *)iid, (void *)out);

    return vkxs_command_queue_create_x(device, desc, iid, out);
}

static HRESULT PE_MS_ABI vkxs_device_create_command_list_x(struct vkxs_device *device,
                                                           const struct d3d12_command_list_desc_x *desc,
                                                           struct vkxs_command_allocator *allocator,
                                                           struct vkxs_pipeline *pipeline,
                                                           const IID *iid,
                                                           void **out)
{
    log_dbg("ID3D12Device::CreateCommandListX: this=%p desc=%p allocator=%p pipeline=%p iid=%p out=%p",
            (void *)device, (void *)desc, (void *)allocator, (void *)pipeline, (void *)iid, (void *)out);

    return vkxs_command_list_create_x(device, desc, allocator, pipeline, iid, out);
}

static HRESULT PE_MS_ABI vkxs_device_set_frame_interval_x(struct vkxs_device *device,
                                                          struct dxgi_output *output,
                                                          UINT interval_us,
                                                          UINT period,
                                                          enum d3d12_frame_interval_flags flags)
{
    log_dbg("ID3D12Device::SetFrameIntervalX: this=%p output=%p interval_us=%u period=%u flags=%#x",
            (void *)device, (void *)output, interval_us, period, (unsigned int)flags);

    return vkxs_frame_set_interval(&device->frame, output, interval_us, period, flags);
}

static HRESULT PE_MS_ABI vkxs_device_schedule_frame_event_x(struct vkxs_device *device,
                                                           enum d3d12_frame_event event,
                                                           UINT offset_us,
                                                           const struct d3d12_schedule_frame_object_list *objects,
                                                           enum d3d12_schedule_frame_event_flags flags)
{
    log_dbg("ID3D12Device::ScheduleFrameEventX: this=%p event=%u offset_us=%u objects=%p flags=%#x",
            (void *)device, (unsigned int)event, offset_us, (void *)objects, (unsigned int)flags);

    return vkxs_frame_schedule_event(&device->frame, event, offset_us, objects, flags);
}

static const struct vkxs_device_vtable device_vtable = {
    .query_interface = vkxs_device_query_interface,
    .add_ref = vkxs_device_add_ref,
    .release = vkxs_device_release,
    .get_private_data = vkxs_device_get_private_data,
    .set_private_data = vkxs_device_set_private_data,
    .set_private_data_interface = vkxs_device_set_private_data_interface,
    .set_name = vkxs_device_set_name,
    .get_node_count = vkxs_device_get_node_count,
    .create_command_queue = vkxs_device_create_command_queue,
    .create_command_allocator = vkxs_device_create_command_allocator,
    .get_descriptor_handle_increment_size = vkxs_device_get_descriptor_handle_increment_size,
    .get_custom_heap_properties = vkxs_device_get_custom_heap_properties,
    .create_fence = vkxs_device_create_fence,
    .create_command_queue_x = vkxs_device_create_command_queue_x,
    .create_command_list_x = vkxs_device_create_command_list_x,
    .set_frame_interval_x = vkxs_device_set_frame_interval_x,
    .schedule_frame_event_x = vkxs_device_schedule_frame_event_x,
};

_Static_assert(offsetof(struct vkxs_device_vtable, create_command_queue) == 0x40, "Invalid CreateCommandQueue vtable offset");
_Static_assert(offsetof(struct vkxs_device_vtable, create_command_allocator) == 0x48, "Invalid CreateCommandAllocator vtable offset");
_Static_assert(offsetof(struct vkxs_device_vtable, get_descriptor_handle_increment_size) == 0x78, "Invalid GetDescriptorHandleIncrementSize vtable offset");
_Static_assert(offsetof(struct vkxs_device_vtable, get_custom_heap_properties) == 0xd0, "Invalid GetCustomHeapProperties vtable offset");
_Static_assert(sizeof(struct vkxs_device_vtable) == 134 * sizeof(void *), "Invalid device vtable size");

static int vkxs_device_select_physical_device(struct vkxs_device *device)
{
    uint32_t count = 0;
    VkResult result = vkEnumeratePhysicalDevices(device->instance, &count, NULL);

    if (result != VK_SUCCESS || count == 0) {
        log_err("no Vulkan physical devices available");
        return -1;
    }

    VkPhysicalDevice *devices = calloc(count, sizeof(*devices));

    if (devices == NULL)
        return -1;

    result = vkEnumeratePhysicalDevices(device->instance, &count, devices);

    if (result != VK_SUCCESS) {
        log_err("vkEnumeratePhysicalDevices failed: %d", (int)result);
        free(devices);
        return -1;
    }

    int best_score = -1;

    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties properties;

        vkGetPhysicalDeviceProperties(devices[i], &properties);

        if (properties.apiVersion < VK_API_VERSION_1_3)
            continue;

        int score = 0;

        if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
            score = 2;
        else if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
            score = 1;

        if (score <= best_score)
            continue;

        uint32_t family_count = 0;

        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &family_count, NULL);

        if (family_count == 0)
            continue;

        VkQueueFamilyProperties *families = calloc(family_count, sizeof(*families));

        if (families == NULL) {
            free(devices);
            return -1;
        }

        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &family_count, families);

        VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;

        for (uint32_t j = 0; j < family_count; ++j) {
            if (families[j].queueCount == 0)
                continue;

            if ((families[j].queueFlags & required) != required)
                continue;

            device->physical_device = devices[i];
            device->graphics_family = j;
            best_score = score;

            break;
        }

        free(families);
    }

    free(devices);

    if (device->physical_device == VK_NULL_HANDLE) {
        log_err("no suitable Vulkan 1.3 physical device");
        return -1;
    }

    return 0;
}

static int vkxs_device_create_native_device(struct vkxs_device *device)
{
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline_features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
    };
    VkPhysicalDeviceFeatures2 features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &timeline_features,
    };

    vkGetPhysicalDeviceFeatures2(device->physical_device, &features);

    if (!timeline_features.timelineSemaphore) {
        log_err("Vulkan timeline semaphores are not supported");
        return -1;
    }

    uint32_t family_count = 0;

    vkGetPhysicalDeviceQueueFamilyProperties(device->physical_device, &family_count, NULL);

    if (family_count == 0)
        return -1;

    VkQueueFamilyProperties *families = calloc(family_count, sizeof(*families));

    if (families == NULL)
        return -1;

    vkGetPhysicalDeviceQueueFamilyProperties(device->physical_device, &family_count, families);

    /* Prefer a compute-only family while retaining a graphics-family fallback. */
    device->compute_family = device->graphics_family;

    uint32_t best_compute_count = 0;

    for (uint32_t i = 0; i < family_count; ++i) {
        if (!(families[i].queueFlags & VK_QUEUE_COMPUTE_BIT))
            continue;

        if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
            continue;

        if (families[i].queueCount <= best_compute_count)
            continue;

        device->compute_family = i;
        best_compute_count = families[i].queueCount;
    }

    uint32_t graphics_count = families[device->graphics_family].queueCount;
    uint32_t compute_count = families[device->compute_family].queueCount;
    uint32_t priority_count = graphics_count > compute_count ? graphics_count : compute_count;

    free(families);

    float *priorities = calloc(priority_count, sizeof(*priorities));

    if (priorities == NULL)
        return -1;

    for (uint32_t i = 0; i < priority_count; ++i)
        priorities[i] = 1.0f;

    /*
     * D3D12 creates queues on demand, but Vulkan requests them at device
     * creation. Reserve the available native indices for later guest calls.
     * A shared graphics/compute family needs only one queue create entry.
     */
    VkDeviceQueueCreateInfo queue_infos[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = device->graphics_family,
            .queueCount = graphics_count,
            .pQueuePriorities = priorities,
        },
    };
    uint32_t queue_info_count = 1;

    if (device->compute_family != device->graphics_family) {
        queue_infos[1] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = device->compute_family,
            .queueCount = compute_count,
            .pQueuePriorities = priorities,
        };
        queue_info_count++;
    }

    size_t slot_count = 0;

    for (uint32_t i = 0; i < queue_info_count; ++i)
        slot_count += queue_infos[i].queueCount;

    device->queue_slots = calloc(slot_count, sizeof(*device->queue_slots));

    if (device->queue_slots == NULL) {
        free(priorities);
        return -1;
    }

    device->queue_slot_count = slot_count;

    size_t slot = 0;

    for (uint32_t i = 0; i < queue_info_count; ++i) {
        for (uint32_t j = 0; j < queue_infos[i].queueCount; ++j) {
            device->queue_slots[slot].family_index = queue_infos[i].queueFamilyIndex;
            device->queue_slots[slot].queue_index = j;
            atomic_init(&device->queue_slots[slot].reserved, false);
            slot++;
        }
    }

    const VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &timeline_features,
        .queueCreateInfoCount = queue_info_count,
        .pQueueCreateInfos = queue_infos,
    };

    VkResult result = vkCreateDevice(device->physical_device, &device_info, NULL, &device->device);

    free(priorities);

    if (result != VK_SUCCESS) {
        log_err("vkCreateDevice failed: %d", (int)result);
        return -1;
    }

    for (uint32_t i = 0; i < queue_info_count; ++i) {
        log_info("Created Vulkan queue family: family=%u queues=%u",
                 queue_infos[i].queueFamilyIndex, queue_infos[i].queueCount);
    }

    return 0;
}

int vkxs_device_get_queue_family(struct vkxs_device *device,
                                 enum d3d12_command_list_type type,
                                 uint32_t *family_index)
{
    switch (type) {
    case D3D12_COMMAND_LIST_TYPE_DIRECT:
        *family_index = device->graphics_family;
        return 0;

    case D3D12_COMMAND_LIST_TYPE_COMPUTE:
        *family_index = device->compute_family;
        return 0;

    default:
        log_err("Unsupported command list type: %u", (unsigned int)type);
        return -1;
    }
}

int vkxs_device_acquire_queue(struct vkxs_device *device,
                              enum d3d12_command_list_type type,
                              VkQueue *queue,
                              uint32_t *family_index,
                              uint32_t *queue_index)
{
    uint32_t family;

    *queue = VK_NULL_HANDLE;

    if (vkxs_device_get_queue_family(device, type, &family) != 0)
        return -1;

    for (size_t i = 0; i < device->queue_slot_count; ++i) {
        struct vkxs_queue_slot *slot = &device->queue_slots[i];

        if (slot->family_index != family)
            continue;

        /* Preserve the first graphics queue for direct work. */
        if (type == D3D12_COMMAND_LIST_TYPE_COMPUTE && family == device->graphics_family && slot->queue_index == 0)
            continue;

        bool expected = false;

        /* Exclusive reservations avoid aliasing independent guest queues. */
        if (!atomic_compare_exchange_strong(&slot->reserved, &expected, true))
            continue;

        vkGetDeviceQueue(device->device, slot->family_index, slot->queue_index, queue);

        *family_index = slot->family_index;
        *queue_index = slot->queue_index;

        return 0;
    }

    /*
     * Sharing queues without dependency-aware scheduling can block a signal
     * behind a wait that needs it. Fail explicitly until multiplexing exists.
     */
    log_err("No available native queue: type=%u family=%u", (unsigned int)type, family);

    return -1;
}

void vkxs_device_release_queue(struct vkxs_device *device, uint32_t family_index, uint32_t queue_index)
{
    for (size_t i = 0; i < device->queue_slot_count; ++i) {
        struct vkxs_queue_slot *slot = &device->queue_slots[i];

        if (slot->family_index != family_index || slot->queue_index != queue_index)
            continue;

        atomic_store(&slot->reserved, false);

        return;
    }

    log_err("Invalid native queue reservation: family=%u queue=%u", family_index, queue_index);
}

static int vkxs_device_initialize(struct vkxs_device *device)
{
    const VkApplicationInfo application_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "VKXS",
        .pEngineName = "VKXS",
        .apiVersion = VK_API_VERSION_1_3,
    };

    const VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &application_info,
    };

    VkResult result = vkCreateInstance(&instance_info, NULL, &device->instance);

    if (result != VK_SUCCESS) {
        log_err("vkCreateInstance failed: %d", (int)result);
        return -1;
    }

    if (vkxs_device_select_physical_device(device) != 0)
        return -1;

    if (vkxs_device_create_native_device(device) != 0)
        return -1;

    VkPhysicalDeviceProperties properties;

    vkGetPhysicalDeviceProperties(device->physical_device, &properties);

    log_info("initialized Vulkan device %s", properties.deviceName);
    log_dbg("Vulkan instance=%p physical_device=%p device=%p graphics_family=%u compute_family=%u",
            (void *)device->instance,
            (void *)device->physical_device,
            (void *)device->device,
            device->graphics_family, device->compute_family);

    return 0;
}

HRESULT PE_MS_ABI vkxs_device_create(struct graphics_unknown *adapter,
                                     const struct d3d12_xbox_create_device_parameters *parameters,
                                     const IID *iid,
                                     void **out)
{
    log_dbg("D3D12XboxCreateDevice: adapter=%p parameters=%p iid=%p out=%p",
            (void *)adapter, (void *)parameters, (void *)iid, (void *)out);

    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!vkxs_device_supports_interface(iid))
        return E_NOINTERFACE;

    /*
     * TODO: Decode the Xbox device creation parameters and adapter
     * selection contract. Currently selects a suitable host Vulkan device
     * independently of the guest configuration.
     */

    struct vkxs_device *device = calloc(1, sizeof(*device));

    if (device == NULL)
        return E_OUTOFMEMORY;

    com_object_init(&device->base, &device_vtable);

    if (vkxs_frame_init(&device->frame) != 0) {
        free(device);
        return E_FAIL;
    }

    if (vkxs_device_initialize(device) != 0) {
        vkxs_device_destroy(device);
        return E_FAIL;
    }

    *out = device;

    log_dbg("D3D12XboxCreateDevice: created device=%p", (void *)device);

    return S_OK;
}
