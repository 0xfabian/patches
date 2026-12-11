#ifndef __VKXS_HEAP_H__
#define __VKXS_HEAP_H__

#include <stdint.h>

#include "win_types.h"

enum d3d12_heap_type {
    D3D12_HEAP_TYPE_DEFAULT = 1,
    D3D12_HEAP_TYPE_UPLOAD = 2,
    D3D12_HEAP_TYPE_READBACK = 3,
    D3D12_HEAP_TYPE_CUSTOM = 4,
};

enum d3d12_heap_flags {
    D3D12_HEAP_FLAG_NONE = 0,
    D3D12_HEAP_FLAG_ALLOW_DISPLAY = 0x8,
};

enum d3d12_cpu_page_property {
    D3D12_CPU_PAGE_PROPERTY_UNKNOWN = 0,
    D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE = 1,
    D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE = 2,
    D3D12_CPU_PAGE_PROPERTY_WRITE_BACK = 3,
};

enum d3d12_memory_pool {
    D3D12_MEMORY_POOL_UNKNOWN = 0,
    D3D12_MEMORY_POOL_L0 = 1,
    D3D12_MEMORY_POOL_L1 = 2,
};

struct d3d12_heap_properties {
    enum d3d12_heap_type type;
    enum d3d12_cpu_page_property cpu_page_property;
    enum d3d12_memory_pool memory_pool_preference;
    UINT creation_node_mask;
    UINT visible_node_mask;
};

_Static_assert(sizeof(enum d3d12_heap_type) == 4, "Invalid heap type ABI");
_Static_assert(sizeof(enum d3d12_cpu_page_property) == 4, "Invalid CPU page property ABI");
_Static_assert(sizeof(enum d3d12_memory_pool) == 4, "Invalid memory pool ABI");
_Static_assert(sizeof(struct d3d12_heap_properties) == 20, "Invalid heap properties ABI");

struct vkxs_heap;

/**
 * @brief Get the custom heap properties associated with a guest heap type.
 *
 * The returned properties describe the guest memory architecture rather
 * than the host Vulkan memory architecture.
 *
 * @param node_mask Guest device node mask.
 * @param heap_type Guest heap type.
 *
 * @return Corresponding custom heap properties, or a zero-initialized
 *         structure if the heap type is unsupported.
 */
struct d3d12_heap_properties vkxs_heap_get_custom_properties(uint32_t node_mask, enum d3d12_heap_type heap_type);

#endif /* __VKXS_HEAP_H__ */
