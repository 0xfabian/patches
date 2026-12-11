#ifndef __XMEM_DMA_BUF_H__
#define __XMEM_DMA_BUF_H__

#include <stddef.h>
#include <stdint.h>

struct xmem_dma_buf;

/**
 * @brief Export the backing of an existing guest virtual range as a DMA-BUF.
 *
 * Resolve PFNs in virtual address order, including across XMem reservations.
 * The caller owns the returned descriptor. The lease keeps the guest mapping
 * stable and prevents physical backing reclamation while the import exists.
 *
 * @param address Guest virtual address, aligned to the Linux page size.
 * @param size Export length, aligned to the Linux page size.
 * @param fd Receives the owned DMA-BUF descriptor.
 * @param out Receives the owned mapping lease.
 *
 * @return Zero on success, nonzero on failure.
 */
int xmem_dma_buf_export(uintptr_t address, size_t size, int *fd, struct xmem_dma_buf **out);

/**
 * @brief Release the guest mapping lease after the external memory is released.
 *
 * @param buffer Lease returned by xmem_dma_buf_export, or NULL.
 *
 * @note Close the exported descriptor, or free the importing VkDeviceMemory,
 *       and retire any GPU use before releasing the lease.
 */
void xmem_dma_buf_release(struct xmem_dma_buf *buffer);

#endif /* __XMEM_DMA_BUF_H__ */
