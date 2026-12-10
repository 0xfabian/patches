#include <vulkan/vulkan.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

#include <win_types.h>
#include <iat_patch.h>
#include <com.h>
#include <log.h>

#include "command_queue.h"
#include "device.h"

struct vkxs_command_queue {
    struct com_object base;

    struct vkxs_device *device;
    struct d3d12_command_queue_desc desc;
    bool xbox;
    struct d3d12_command_queue_desc_x desc_x;

    VkQueue queue;
    uint32_t family_index;
    uint32_t queue_index;
};

struct vkxs_command_queue_vtable {
    HRESULT (PE_MS_ABI *query_interface)(struct vkxs_command_queue *, const IID *, void **);
    ULONG (PE_MS_ABI *add_ref)(struct vkxs_command_queue *);
    ULONG (PE_MS_ABI *release)(struct vkxs_command_queue *);

    void (PE_MS_ABI *reserved_3_35[33])(void);
};

_Static_assert(offsetof(struct vkxs_command_queue, base) == 0, "COM object ABI");
_Static_assert(sizeof(struct vkxs_command_queue_vtable) == 36 * sizeof(void *), "Command queue vtable ABI");

static const IID iunknown_iid = GUID_INIT(0x00000000, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
static const IID command_queue_iid = GUID_INIT(0x0ec870a6, 0x5d7e, 0x4c22, 0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed);

static bool vkxs_command_queue_supports_interface(const IID *iid)
{
    return guid_equal(iid, &iunknown_iid) ||
           guid_equal(iid, &command_queue_iid);
}

static void vkxs_command_queue_destroy(struct vkxs_command_queue *queue)
{
    /*
     * VkQueue is owned by VkDevice; releasing a guest queue only returns
     * its native index to the reservation pool.
     * TODO: Retire outstanding submissions before releasing the reservation.
     */
    vkxs_device_release_queue(queue->device, queue->family_index, queue->queue_index);
    vkxs_device_unref(queue->device);

    free(queue);
}

static HRESULT PE_MS_ABI vkxs_command_queue_query_interface(struct vkxs_command_queue *queue,
                                                           const IID *iid,
                                                           void **out)
{
    log_dbg("ID3D12CommandQueue::QueryInterface: this=%p iid=%p out=%p",
            (void *)queue, (void *)iid, (void *)out);

    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!vkxs_command_queue_supports_interface(iid))
        return E_NOINTERFACE;

    com_object_add_ref(&queue->base);
    *out = queue;

    return S_OK;
}

static ULONG PE_MS_ABI vkxs_command_queue_add_ref(struct vkxs_command_queue *queue)
{
    unsigned int refs = com_object_add_ref(&queue->base);

    log_dbg("ID3D12CommandQueue::AddRef: this=%p refs=%u", (void *)queue, refs);

    return refs;
}

static ULONG PE_MS_ABI vkxs_command_queue_release(struct vkxs_command_queue *queue)
{
    log_dbg("ID3D12CommandQueue::Release: this=%p", (void *)queue);

    unsigned int refs = com_object_release(&queue->base);

    if (refs == 0)
        vkxs_command_queue_destroy(queue);

    return refs;
}

static const struct vkxs_command_queue_vtable command_queue_vtable = {
    .query_interface = vkxs_command_queue_query_interface,
    .add_ref = vkxs_command_queue_add_ref,
    .release = vkxs_command_queue_release,
};

static HRESULT vkxs_command_queue_create_inner(struct vkxs_device *device,
                                               const struct d3d12_command_queue_desc *desc,
                                               const struct d3d12_command_queue_desc_x *desc_x,
                                               const IID *iid,
                                               void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (desc == NULL)
        return E_INVALIDARG;

    if (!vkxs_command_queue_supports_interface(iid))
        return E_NOINTERFACE;

    if (desc->node_mask > 1)
        return E_INVALIDARG;

    if ((desc->type != D3D12_COMMAND_LIST_TYPE_DIRECT && desc->type != D3D12_COMMAND_LIST_TYPE_COMPUTE) ||
        desc->priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL ||
        desc->flags != D3D12_COMMAND_QUEUE_FLAG_NONE) {
        log_warn("Unsupported command queue configuration: type=%u priority=%d flags=%#x",
                 (unsigned int)desc->type, desc->priority, (unsigned int)desc->flags);
        return E_NOTIMPL;
    }

    struct vkxs_command_queue *queue = calloc(1, sizeof(*queue));

    if (queue == NULL)
        return E_OUTOFMEMORY;

    vkxs_device_ref(device);

    if (vkxs_device_acquire_queue(device, desc->type, &queue->queue, &queue->family_index, &queue->queue_index) != 0) {
        vkxs_device_unref(device);
        free(queue);
        return E_FAIL;
    }

    com_object_init(&queue->base, &command_queue_vtable);

    queue->device = device;
    queue->desc = *desc;
    queue->xbox = desc_x != NULL;

    if (desc_x != NULL)
        queue->desc_x = *desc_x;

    *out = queue;

    log_dbg("Created command queue: object=%p native=%p family=%u index=%u type=%u priority=%d flags=%#x node_mask=%#x",
            (void *)queue, (void *)queue->queue, queue->family_index, queue->queue_index,
            (unsigned int)desc->type, desc->priority, (unsigned int)desc->flags, desc->node_mask);

    return S_OK;
}

HRESULT vkxs_command_queue_create(struct vkxs_device *device,
                                  const struct d3d12_command_queue_desc *desc,
                                  const IID *iid,
                                  void **out)
{
    return vkxs_command_queue_create_inner(device, desc, NULL, iid, out);
}

HRESULT vkxs_command_queue_create_x(struct vkxs_device *device,
                                    const struct d3d12_command_queue_desc_x *desc,
                                    const IID *iid,
                                    void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (desc == NULL)
        return E_INVALIDARG;

    log_dbg("Xbox queue descriptor: type=%u flags=%#x engine_or_pipe_index=%u queue_index=%u",
            (unsigned int)desc->type, desc->flags, desc->engine_or_pipe_index, desc->queue_index);

    /* TODO: Decode Xbox queue flags and scheduling requirements. */
    if (desc->flags != 0) {
        log_warn("Unsupported Xbox command queue flags: %#x", desc->flags);
        return E_NOTIMPL;
    }

    /*
     * Xbox engine/pipe indices describe guest scheduling topology, not
     * Vulkan family indices. Select a compatible native queue by type and
     * retain the original Xbox descriptor for future scheduling support.
     */
    const struct d3d12_command_queue_desc normalized_desc = {
        .type = desc->type,
        .priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
        .flags = D3D12_COMMAND_QUEUE_FLAG_NONE,
        .node_mask = 1,
    };

    return vkxs_command_queue_create_inner(device, &normalized_desc, desc, iid, out);
}
