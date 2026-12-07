#ifndef D3D12_XS_DEVICE_H
#define D3D12_XS_DEVICE_H

#include "internal/types.h"

/* Internal entry points owned by device.c. */
extern D3D12_INTERNAL const uint8_t device_base_iid[16];
extern D3D12_INTERNAL const uint8_t device_iid[16];
D3D12_INTERNAL struct xbox_device *host_create_device(void);

#endif
