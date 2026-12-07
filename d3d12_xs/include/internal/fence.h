#ifndef D3D12_XS_FENCE_H
#define D3D12_XS_FENCE_H

#include "internal/types.h"

/* Internal entry points owned by fence.c. */
D3D12_INTERNAL int32_t PE_MS_ABI fence_signal(struct xbox_fence *fence, uint64_t value);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_fence(struct xbox_device *device,
                                                     uint64_t initial_value,
                                                     uint32_t flags,
                                                     const uint8_t *iid,
                                                     void **out);

#endif
