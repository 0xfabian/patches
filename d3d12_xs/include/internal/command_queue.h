#ifndef D3D12_XS_COMMAND_QUEUE_H
#define D3D12_XS_COMMAND_QUEUE_H

#include "internal/types.h"

/* Internal entry points owned by command_queue.c. */
D3D12_INTERNAL bool queue_type_supported(unsigned t);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_command_queue(struct xbox_device *device,
                                                             const struct d3d12_command_queue_desc *desc,
                                                             const uint8_t *iid,
                                                             void **out);
D3D12_INTERNAL int32_t PE_MS_ABI
device_create_command_queue_x(struct xbox_device *device,
                              const struct d3d12_command_queue_desc_x *desc,
                              const uint8_t *iid,
                              void **out);

#endif
