#ifndef D3D12_XS_DESCRIPTOR_H
#define D3D12_XS_DESCRIPTOR_H

#include "internal/types.h"

/* Internal entry points owned by descriptor.c. */
D3D12_INTERNAL uint32_t PE_MS_ABI device_get_descriptor_handle_increment_size(struct xbox_device *device,
                                                                              uint32_t type);
D3D12_INTERNAL int32_t PE_MS_ABI
device_create_descriptor_heap(struct xbox_device *device,
                              const struct d3d12_descriptor_heap_desc *desc,
                              const uint8_t *iid,
                              void **out);
D3D12_INTERNAL void PE_MS_ABI device_create_shader_resource_view(struct xbox_device *device,
                                                                 struct xbox_resource *resource,
                                                                 const struct d3d12_srv_desc *desc,
                                                                 uint64_t destination);
D3D12_INTERNAL void PE_MS_ABI device_create_render_target_view(struct xbox_device *device,
                                                               struct xbox_resource *resource,
                                                               const uint32_t *desc,
                                                               uintptr_t destination);
D3D12_INTERNAL void PE_MS_ABI device_create_depth_stencil_view(struct xbox_device *device,
                                                               struct xbox_resource *resource,
                                                               const struct d3d12_dsv_desc *desc,
                                                               uintptr_t destination);
D3D12_INTERNAL void PE_MS_ABI device_create_unordered_access_view(struct xbox_device *device,
                                                                  struct xbox_resource *resource,
                                                                  struct xbox_resource *counter_resource,
                                                                  const struct d3d12_uav_desc *desc,
                                                                  uint64_t destination);
D3D12_INTERNAL void PE_MS_ABI device_create_raw_srv_x(struct xbox_device *device,
                                                      const void *resource_desc,
                                                      const void *view_desc,
                                                      uint64_t destination);
D3D12_INTERNAL void PE_MS_ABI device_create_sampler_x(struct xbox_device *device,
                                                      const void *desc,
                                                      uintptr_t destination);
D3D12_INTERNAL void PE_MS_ABI device_copy_descriptors_simple(struct xbox_device *device,
                                                             uint32_t count,
                                                             uintptr_t destination,
                                                             uintptr_t source,
                                                             uint32_t type);
D3D12_INTERNAL void PE_MS_ABI device_create_cbv(struct xbox_device *device,
                                                const void *desc,
                                                uintptr_t destination);
D3D12_INTERNAL void PE_MS_ABI device_create_sampler_pc(struct xbox_device *device,
                                                       const void *desc,
                                                       uintptr_t destination);
D3D12_INTERNAL void PE_MS_ABI device_create_raw_uav_x(struct xbox_device *device,
                                                      const void *resource_desc,
                                                      const void *view_desc,
                                                      uint64_t destination);
D3D12_INTERNAL void PE_MS_ABI device_copy_descriptors(struct xbox_device *device,
                                                      uint32_t nd,
                                                      const uintptr_t *dsts,
                                                      const uint32_t *dsizes,
                                                      uint32_t ns,
                                                      const uintptr_t *srcs,
                                                      const uint32_t *ssizes,
                                                      uint32_t type);

#endif
