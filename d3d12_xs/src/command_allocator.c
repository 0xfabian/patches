#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/command_allocator.h"

static const uint8_t allocator_iid[16] = {
    0xe4,
    0xde,
    0x02,
    0x61,
    0x59,
    0xaf,
    0x09,
    0x4b,
    0xb9,
    0x99,
    0xb4,
    0x4d,
    0x73,
    0xf0,
    0x9b,
    0x24,
};

static void allocator_free_uploads(struct xbox_command_allocator *allocator)
{
    while (allocator->uploads) {
        struct xbox_upload_block *block = allocator->uploads;
        allocator->uploads = block->next;
        free(block->memory);
        free(block);
    }
}

static void allocator_destroy(struct com_object *object)
{
    allocator_free_uploads((struct xbox_command_allocator *)object);
}

static int32_t PE_MS_ABI allocator_reset(struct xbox_command_allocator *allocator)
{
    allocator_free_uploads(allocator);
    log_dbg("D3D12CommandAllocator::Reset: object=%p", (void *)allocator);
    return S_OK;
}

static int32_t PE_MS_ABI allocator_set_allocation_callback_x(
    struct xbox_command_allocator *allocator, uintptr_t callback, void *context)
{
    log_dbg("D3D12CommandAllocator::SetAllocationCallbackX: "
            "caller=%p object=%p callback=0x%llx context=%p",
            __builtin_return_address(0),
            (void *)allocator,
            (unsigned long long)callback,
            context);

    return S_OK;
}

int32_t PE_MS_ABI device_create_command_allocator(struct xbox_device *device,
                                                  uint32_t type,
                                                  const uint8_t *iid,
                                                  void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreateCommandAllocator", iid);
    log_info("D3D12Device::CreateCommandAllocator: caller=%p type=%u",
             __builtin_return_address(0),
             type);
    if (!iid_equal(iid, allocator_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_command_allocator *allocator = (struct xbox_command_allocator *)com_create(
        sizeof(*allocator), "CommandAllocator", allocator_iid, &device->base, true);
    if (allocator == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    allocator->type = type;
    allocator->base.destroy = allocator_destroy;
    COM_METHOD(&allocator->base, 8, allocator_reset);
    COM_METHOD(&allocator->base, 9, allocator_set_allocation_callback_x);
    *out = allocator;
    com_log_created(&allocator->base);
    return S_OK;
}
