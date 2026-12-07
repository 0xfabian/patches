#ifndef D3D12_XS_COMMAND_ALLOCATOR_H
#define D3D12_XS_COMMAND_ALLOCATOR_H

#include "internal/types.h"

/* Internal entry points owned by command_allocator.c. */
D3D12_INTERNAL int32_t PE_MS_ABI device_create_command_allocator(struct xbox_device *device,
                                                                 uint32_t type,
                                                                 const uint8_t *iid,
                                                                 void **out);

#endif
