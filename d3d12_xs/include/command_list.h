#ifndef __VKXS_COMMAND_LIST_H__
#define __VKXS_COMMAND_LIST_H__

#include <win_types.h>
#include <hresult.h>
#include <guid.h>

enum d3d12_command_list_type {
    D3D12_COMMAND_LIST_TYPE_DIRECT = 0,
    D3D12_COMMAND_LIST_TYPE_BUNDLE = 1,
    D3D12_COMMAND_LIST_TYPE_COMPUTE = 2,
    D3D12_COMMAND_LIST_TYPE_COPY = 3,
};

_Static_assert(sizeof(enum d3d12_command_list_type) == 4, "Invalid command list type ABI");

/*
 * Observed 16-byte Xbox creation descriptor, not the desktop D3D12 signature.
 * Unknown fields are retained verbatim until their semantics are established.
 */
struct d3d12_command_list_desc_x {
    enum d3d12_command_list_type type;
    UINT unknown_04;
    UINT unknown_08;
    UINT unknown_0c;
};

_Static_assert(sizeof(struct d3d12_command_list_desc_x) == 16, "Invalid Xbox command list descriptor ABI");

struct vkxs_command_list;
struct vkxs_command_allocator;
struct vkxs_device;
struct vkxs_pipeline;

/**
 * @brief Create an initially recording Xbox command list.
 *
 * @param device Parent device.
 * @param desc Guest Xbox command list descriptor.
 * @param allocator Compatible command allocator.
 * @param pipeline Optional initial pipeline, currently unsupported if non-NULL.
 * @param iid Requested interface identifier.
 * @param out Receives the owned interface on success.
 *
 * @return HRESULT indicating success or failure.
 *
 * @note The list retains its allocator, which retains the device.
 *       A supplied output slot is set to NULL on failure.
 */
HRESULT vkxs_command_list_create_x(struct vkxs_device *device,
                                   const struct d3d12_command_list_desc_x *desc,
                                   struct vkxs_command_allocator *allocator,
                                   struct vkxs_pipeline *pipeline,
                                   const IID *iid,
                                   void **out);

#endif /* __VKXS_COMMAND_LIST_H__ */
