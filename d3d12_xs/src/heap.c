#include <log.h>

#include "heap.h"

struct d3d12_heap_properties vkxs_heap_get_custom_properties(uint32_t node_mask, enum d3d12_heap_type heap_type)
{
    /*
     * Report the guest unified-memory heap model independently of the host
     * memory topology. Actual RAM/VRAM placement belongs to resource allocation.
     */
    enum d3d12_cpu_page_property cpu_page_property;

    switch (heap_type) {
    case D3D12_HEAP_TYPE_DEFAULT:
        cpu_page_property = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
        break;

    case D3D12_HEAP_TYPE_UPLOAD:
        cpu_page_property = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
        break;

    case D3D12_HEAP_TYPE_READBACK:
        cpu_page_property = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
        break;

    default:
        log_err("Unsupported heap type: %u", (unsigned int)heap_type);
        return (struct d3d12_heap_properties){0};
    }

    if (node_mask == 0)
        node_mask = 1;

    return (struct d3d12_heap_properties){
        .type = D3D12_HEAP_TYPE_CUSTOM,
        .cpu_page_property = cpu_page_property,
        .memory_pool_preference = D3D12_MEMORY_POOL_L0,
        .creation_node_mask = node_mask,
        .visible_node_mask = node_mask,
    };
}
