#ifndef D3D12_XS_QUERY_HEAP_H
#define D3D12_XS_QUERY_HEAP_H

#include "internal/types.h"

/* Internal entry points owned by query_heap.c. */
D3D12_INTERNAL int32_t PE_MS_ABI device_create_query_heap(struct xbox_device *device,
                                                          const struct query_heap_desc *desc,
                                                          const uint8_t *iid,
                                                          void **out);

#endif
