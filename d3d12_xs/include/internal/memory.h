#ifndef D3D12_XS_MEMORY_H
#define D3D12_XS_MEMORY_H

#include "internal/types.h"

/* Internal entry points owned by memory.c. */
extern D3D12_INTERNAL pthread_rwlock_t page_mapping_lock;
D3D12_INTERNAL void owned_host_register(void *ptr, size_t size);
D3D12_INTERNAL void owned_host_unmap(void *ptr, size_t size);
D3D12_INTERNAL bool page_mapping_read(void *out, uint64_t address, size_t size);
D3D12_INTERNAL void PE_MS_ABI
queue_copy_page_mappings_batch_x(struct xbox_command_queue *queue,
                                 uint32_t batch_count,
                                 const struct xbox_page_mapping_batch *batches,
                                 uint64_t pool,
                                 uint32_t pool_pages,
                                 uint32_t flags);
D3D12_INTERNAL bool execute_gpu_write(struct xbox_device *device, const struct deferred_gpu_write *write);
D3D12_INTERNAL int32_t PE_MS_ABI device_register_page_pool_x(struct xbox_device *device,
                                                             uint64_t address,
                                                             uint32_t page_count,
                                                             void **out);
D3D12_INTERNAL int32_t PE_MS_ABI device_unregister_page_pool_x(struct xbox_device *device, uint64_t handle);
D3D12_INTERNAL bool native_guest_read(void *ctx, uint64_t va, void *dst, size_t n);
D3D12_INTERNAL bool native_guest_gather(struct xbox_device *dev, const struct native_read_range *ranges, size_t count);

#endif
