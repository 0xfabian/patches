#include <log.h>

#include "descriptor.h"

uint32_t vkxs_descriptor_get_increment_size(enum d3d12_descriptor_heap_type type)
{
    /*
     * Xbox descriptor handles are advanced by the guest's slot stride.
     * Keep this independent of Vulkan descriptor storage so that heap
     * allocation, descriptor writes and handle arithmetic agree.
     */
    switch (type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_XBOX_EXTRA_CBV_SRV_UAV:
        return 32;

    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER:
        /* GFX10 sampler descriptors occupy four 32-bit words. */
        return 16;

    default:
        log_err("Unknown descriptor heap type: %u", (unsigned int)type);
        return 0;
    }
}
