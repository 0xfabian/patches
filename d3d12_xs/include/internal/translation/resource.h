#ifndef D3D12_XS_TRANSLATION_RESOURCE_H
#define D3D12_XS_TRANSLATION_RESOURCE_H

#include "internal/types.h"

/* Internal entry points owned by translation/resource.c. */
D3D12_INTERNAL bool
native_cb_desc(struct xbox_device *dev, uint64_t table, unsigned offset, uint64_t *va, size_t *size);
D3D12_INTERNAL bool native_cb_part(struct vulkan_command_segment *r,
                                   struct xbox_device *dev,
                                   uint64_t table,
                                   unsigned offset,
                                   size_t src_offset,
                                   void *dst,
                                   size_t n,
                                   bool identity);

#endif
