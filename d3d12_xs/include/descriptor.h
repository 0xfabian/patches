#ifndef __VKXS_DESCRIPTOR_H__
#define __VKXS_DESCRIPTOR_H__

#include <stdint.h>

enum d3d12_descriptor_heap_type {
    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV = 0,
    D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER = 1,
    D3D12_DESCRIPTOR_HEAP_TYPE_RTV = 2,
    D3D12_DESCRIPTOR_HEAP_TYPE_DSV = 3,
    D3D12_DESCRIPTOR_HEAP_TYPE_XBOX_EXTRA_CBV_SRV_UAV = 4,
};

_Static_assert(sizeof(enum d3d12_descriptor_heap_type) == 4, "Invalid descriptor heap type ABI");

/**
 * @brief Get the byte stride of a guest descriptor heap slot.
 *
 * @param type Guest descriptor heap type.
 *
 * @return Guest descriptor stride in bytes, or zero for an unknown type.
 *
 * @note This describes the Xbox heap layout, not native Vulkan descriptors.
 */
uint32_t vkxs_descriptor_get_increment_size(enum d3d12_descriptor_heap_type type);

#endif /* __VKXS_DESCRIPTOR_H__ */
