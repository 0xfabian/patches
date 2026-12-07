#ifndef D3D12_XS_VULKAN_PIPELINE_H
#define D3D12_XS_VULKAN_PIPELINE_H

#include "internal/types.h"

/* Internal entry points owned by vulkan/pipeline.c. */
D3D12_INTERNAL VkPipeline vulkan_get_replacement_pipeline(
    VkFormat rt, VkFormat ds, unsigned blend, unsigned topology, unsigned samples,
    bool alpha_target, bool reverse_z);

#endif
