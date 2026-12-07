#ifndef D3D12_XS_RESOURCE_H
#define D3D12_XS_RESOURCE_H

#include "internal/types.h"

/* Internal entry points owned by resource.c. */
D3D12_INTERNAL int32_t PE_MS_ABI device_create_placed_resource_x(struct xbox_device *device,
                                                                 uint64_t address,
                                                                 const struct d3d12_resource_desc *desc,
                                                                 uint32_t initial_state,
                                                                 const void *clear_value,
                                                                 const uint8_t *iid,
                                                                 void **out);
D3D12_INTERNAL struct d3d12_resource_allocation_info *PE_MS_ABI
device_get_resource_allocation_info(struct d3d12_resource_allocation_info *out,
                                    struct xbox_device *device,
                                    uint32_t visible_mask,
                                    uint32_t count,
                                    const struct d3d12_resource_desc *descs);
D3D12_INTERNAL struct d3d12_resource_allocation_info *PE_MS_ABI
device_get_resource_allocation_info_2(struct d3d12_resource_allocation_info *out,
                                      struct xbox_device *device,
                                      uint32_t visible_mask,
                                      uint32_t count,
                                      const struct d3d12_resource_desc *descs,
                                      struct d3d12_resource_allocation_info1 *details);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_committed_resource(struct xbox_device *device,
                                                                  const struct d3d12_heap_properties *heap,
                                                                  uint32_t flags,
                                                                  const struct d3d12_resource_desc *desc,
                                                                  uint32_t state,
                                                                  const void *clear_value,
                                                                  const uint8_t *iid,
                                                                  void **out);
D3D12_INTERNAL int32_t PE_MS_ABI
device_create_committed_resource_x(struct xbox_device *device,
                                   const struct d3d12_heap_properties *heap,
                                   uint32_t heap_flags,
                                   const struct d3d12_resource_desc *desc,
                                   uint32_t state,
                                   const void *clear_value,
                                   uintptr_t ext1,
                                   uint32_t ext2,
                                   uintptr_t ext3,
                                   const uint8_t *iid,
                                   void **out);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_placed_resource_pc(struct xbox_device *d,
                                                                  void *heap,
                                                                  uint64_t offset,
                                                                  const struct d3d12_resource_desc *desc,
                                                                  uint32_t state,
                                                                  const void *clear,
                                                                  const uint8_t *iid,
                                                                  void **out);
D3D12_INTERNAL int32_t PE_MS_ABI
device_create_committed_resource_76(struct xbox_device *d,
                                    const struct d3d12_heap_properties *heap,
                                    uint32_t flags,
                                    const struct d3d12_resource_desc *desc,
                                    uint32_t state,
                                    const void *clear,
                                    const uint8_t *iid,
                                    void **out);
D3D12_INTERNAL void PE_MS_ABI device_get_copyable_footprints(struct xbox_device *d,
                                                             const struct d3d12_resource_desc *desc,
                                                             uint32_t first,
                                                             uint32_t num,
                                                             uint64_t base,
                                                             struct software_footprint *layouts,
                                                             uint32_t *rows,
                                                             uint64_t *row_sizes,
                                                             uint64_t *total);
D3D12_INTERNAL struct vulkan_image_backing *resource_get_vulkan_image(struct xbox_resource *resource,
                                                                      bool create);
D3D12_INTERNAL struct vulkan_image_backing *device_get_vulkan_image(struct xbox_device *device,
                                                                    uint64_t address);
D3D12_INTERNAL bool find_texture_resource(struct xbox_device *device, uint64_t address,
                                          unsigned width, unsigned height, unsigned format,
                                          struct xbox_resource *snapshot,
                                          struct vulkan_image_backing **image);
D3D12_INTERNAL struct vulkan_image_backing *resource_get_copy_source(struct xbox_resource *resource);
D3D12_INTERNAL struct xbox_resource *device_acquire_copy_resource(struct xbox_device *device,
                                                                  struct xbox_resource *pointer);

#endif
