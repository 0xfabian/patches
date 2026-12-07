#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/query_heap.h"

struct xbox_query_heap {
    struct com_object base;
    struct query_heap_desc desc;
};

int32_t PE_MS_ABI device_create_query_heap(struct xbox_device *device,
                                           const struct query_heap_desc *desc,
                                           const uint8_t *iid,
                                           void **out)
{
    static const uint8_t query_heap_iid[16] = {
        0xae,
        0x58,
        0x96,
        0x0d,
        0x45,
        0xed,
        0x9e,
        0x46,
        0xa6,
        0x1d,
        0x97,
        0x0e,
        0xc5,
        0x83,
        0xca,
        0xb4,
    };

    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, query_heap_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if ((desc->type != 0 && desc->type != 2) || desc->count == 0 || desc->node_mask > 1) {
        log_err("Unsupported query heap: type %u, count %u, node mask %#x",
                desc->type,
                desc->count,
                desc->node_mask);
        return E_INVALIDARG;
    }

    struct xbox_query_heap *heap = (struct xbox_query_heap *)com_create(
        sizeof(*heap), "QueryHeap", query_heap_iid, &device->base, true);

    if (heap == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    /* Query recording and GPU result resolution belong to the command list. */
    heap->desc = *desc;
    *out = heap;
    log_info("CreateQueryHeap: %u occlusion queries, node mask %#x", desc->count, desc->node_mask);
    return S_OK;
}
