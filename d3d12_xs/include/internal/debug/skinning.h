#ifndef D3D12_XS_DEBUG_SKINNING_H
#define D3D12_XS_DEBUG_SKINNING_H

#include "internal/types.h"

/* Internal entry points owned by debug/skinning.c. */
D3D12_INTERNAL bool skin_enabled(void);
D3D12_INTERNAL void skin_forget_device(struct xbox_device *dev);
D3D12_INTERNAL void skin_append_action(struct vulkan_command_segment *segment, struct skin_action *a);
D3D12_INTERNAL void skin_release_segment(struct vulkan_command_segment *segment);
D3D12_INTERNAL bool command_list_record_skin_compute(struct xbox_command_list *list, uint32_t x, uint32_t y, uint32_t z);
D3D12_INTERNAL bool skin_weighted_mesh(const unsigned char header[128]);
D3D12_INTERNAL struct skin_action *skin_mesh_consumer(struct xbox_command_list *list,
                                                      struct vulkan_command_segment *segment,
                                                      uint64_t vertex, uint64_t model_va,
                                                      const struct geometry_debug_binding *bindings, const bool *valid, unsigned slots,
                                                      uint32_t count,
                                                      struct vulkan_draw_parameters *draw);
D3D12_INTERNAL bool skin_hold_page(struct vulkan_command_segment *segment, struct upload_page *page);
D3D12_INTERNAL bool skin_prepare_segment(struct vulkan_command_segment *segment);

#endif
