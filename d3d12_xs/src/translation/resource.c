#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/memory.h"
#include "internal/translation/resource.h"
#include "internal/vulkan/memory.h"

bool native_cb_desc(struct xbox_device *dev, uint64_t table, unsigned offset, uint64_t *va, size_t *size)
{
    uint32_t d[4];
    if (!table || table > UINT64_MAX - offset ||
        (!page_mapping_read(d, table + offset, sizeof(d)) &&
         !native_guest_read(dev, table + offset, d, sizeof(d))))
        return false;
    *va = (uint64_t)d[0] | ((uint64_t)(d[1] & 0xffffu) << 32);
    unsigned stride = (d[1] >> 16) & 0x3fff;
    *size = (size_t)d[2] * (stride ? stride : 1);
    return *va != 0;
}

bool native_cb_part(struct vulkan_command_segment *r,
                    struct xbox_device *dev,
                    uint64_t table,
                    unsigned offset,
                    size_t src_offset,
                    void *dst,
                    size_t n,
                    bool identity)
{
    uint64_t va;
    size_t bytes;
    if (!native_cb_desc(dev, table, offset, &va, &bytes)) {
        if (!identity || n != 64)
            return false;
        float m[16] = {0};
        for (unsigned i = 0; i < 4; i++)
            m[i * 5] = 1;
        memcpy(dst, m, 64);
        return true;
    }
    /* The native buffer descriptor is sometimes a formatted view, so use
     * the known shader accesses rather than guessing an unverified range. */
    if (va > UINT64_MAX - src_offset)
        return false;
    return command_segment_defer_read(r, dev, native_guest_read, va + src_offset, dst, n);
}
