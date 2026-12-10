#ifndef __VKXS_COMMAND_QUEUE_H__
#define __VKXS_COMMAND_QUEUE_H__

#include <win_types.h>
#include <hresult.h>
#include <guid.h>

#include "command_list.h"

enum d3d12_command_queue_priority {
    D3D12_COMMAND_QUEUE_PRIORITY_NORMAL = 0,
    D3D12_COMMAND_QUEUE_PRIORITY_HIGH = 100,
    D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME = 10000,
};

enum d3d12_command_queue_flags {
    D3D12_COMMAND_QUEUE_FLAG_NONE = 0,
    D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT = 1,
};

struct d3d12_command_queue_desc {
    enum d3d12_command_list_type type;
    INT priority;
    enum d3d12_command_queue_flags flags;
    UINT node_mask;
};

/* Recovered Xbox queue descriptor prefix. */
struct d3d12_command_queue_desc_x {
    enum d3d12_command_list_type type;
    UINT flags;
    UINT engine_or_pipe_index;
    UINT queue_index;
};

_Static_assert(sizeof(struct d3d12_command_queue_desc_x) == 16, "Invalid Xbox command queue descriptor ABI");
_Static_assert(sizeof(enum d3d12_command_queue_flags) == 4, "Invalid command queue flags ABI");
_Static_assert(sizeof(struct d3d12_command_queue_desc) == 16, "Invalid command queue descriptor ABI");

struct vkxs_command_queue;
struct vkxs_device;

/**
 * @brief Create a guest command queue backed by a native Vulkan queue.
 *
 * The command queue retains a reference to its parent device.
 * Its native queue reservation is released when the command queue is destroyed.
 *
 * @param device Parent device.
 * @param desc Guest command queue descriptor.
 * @param iid Requested interface identifier.
 * @param out Receives the owned command queue interface.
 *
 * @return HRESULT indicating success or failure.
 */
HRESULT vkxs_command_queue_create(struct vkxs_device *device,
                                  const struct d3d12_command_queue_desc *desc,
                                  const IID *iid,
                                  void **out);

/**
 * @brief Create a command queue from an Xbox hardware queue descriptor.
 *
 * @param device Parent device.
 * @param desc Guest Xbox command queue descriptor.
 * @param iid Requested interface identifier.
 * @param out Receives the owned command queue interface.
 *
 * @return HRESULT indicating success or failure.
 *
 * @note Guest hardware indices are retained but are not native queue indices.
 *       Only zero Xbox flags are supported at present.
 */
HRESULT vkxs_command_queue_create_x(struct vkxs_device *device,
                                    const struct d3d12_command_queue_desc_x *desc,
                                    const IID *iid,
                                    void **out);

#endif /* __VKXS_COMMAND_QUEUE_H__ */
