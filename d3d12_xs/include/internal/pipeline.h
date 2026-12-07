#ifndef D3D12_XS_PIPELINE_H
#define D3D12_XS_PIPELINE_H

#include "internal/types.h"

/* Internal entry points owned by pipeline.c. */
D3D12_INTERNAL int32_t PE_MS_ABI
device_create_pipeline_state_x(struct xbox_device *device,
                               const struct pipeline_state_stream_desc *desc,
                               const uint8_t *iid,
                               void **out);
D3D12_INTERNAL int32_t PE_MS_ABI
device_deserialize_compute_pipeline_state_x(struct xbox_device *device,
                                            const struct compute_pipeline_desc_x *desc,
                                            const uint8_t *iid,
                                            void **out);
D3D12_INTERNAL int32_t PE_MS_ABI
device_create_derived_pipeline_state_x(struct xbox_device *device,
                                       struct xbox_pipeline_state *original,
                                       uint32_t count,
                                       const struct derived_pipeline_record *records,
                                       const uint8_t *iid,
                                       void **out);
D3D12_INTERNAL const struct xbox_graphics_pipeline_state *ui_cpu_original_graphics(const void *p);
D3D12_INTERNAL enum ui_cpu_shader_id ui_cpu_identify(const void *p);
D3D12_INTERNAL uint8_t ui_pipeline_blend(const void *p);
D3D12_INTERNAL int32_t PE_MS_ABI
device_deserialize_graphics_pipeline_state_x(struct xbox_device *device,
                                             const struct graphics_pipeline_desc_x *desc,
                                             const uint8_t *iid,
                                             void **out);
D3D12_INTERNAL int32_t PE_MS_ABI device_serialize_pso_x(struct xbox_device *device, void *pipeline);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_graphics_pso_pc(struct xbox_device *d,
                                                               const void *desc,
                                                               const uint8_t *iid,
                                                               void **out);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_compute_pso_pc(struct xbox_device *d,
                                                              const void *desc,
                                                              const uint8_t *iid,
                                                              void **out);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_graphics_pso_x(struct xbox_device *d,
                                                              const void *desc,
                                                              uint32_t count,
                                                              const void *extensions,
                                                              const uint8_t *iid,
                                                              void **out);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_compute_pso_x(struct xbox_device *d,
                                                             const void *desc,
                                                             uintptr_t a,
                                                             uintptr_t b,
                                                             const uint8_t *iid,
                                                             void **out);

#endif
