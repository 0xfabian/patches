#ifndef D3D12_XS_VULKAN_DEVICE_H
#define D3D12_XS_VULKAN_DEVICE_H

#include "internal/types.h"

/* Internal entry points owned by vulkan/device.c. */
D3D12_INTERNAL bool vulkan_check_result(VkResult r, const char *op);
extern D3D12_INTERNAL unsigned (*window_axis_config)(void);
extern D3D12_INTERNAL bool (*window_debug_hud)(void);
extern D3D12_INTERNAL bool debug_hud_initial;
extern D3D12_INTERNAL unsigned (*window_debug_mode)(void);
extern D3D12_INTERNAL unsigned geometry_debug_initial_mode;
extern D3D12_INTERNAL bool (*window_surface)(VkInstance, VkSurfaceKHR *, uint32_t *, uint32_t *);
extern D3D12_INTERNAL struct vulkan_device_context vulkan;
extern D3D12_INTERNAL struct vulkan_image_backing *dummy_texture;
D3D12_INTERNAL bool vulkan_initialize(void);

#endif
