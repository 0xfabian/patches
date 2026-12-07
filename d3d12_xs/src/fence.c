#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/fence.h"

static const uint8_t fence_iid[16] = {
    0xcf,
    0x3d,
    0x75,
    0x0a,
    0xd8,
    0xc4,
    0x91,
    0x4b,
    0xad,
    0xf6,
    0xbe,
    0x5a,
    0x60,
    0xd9,
    0x5a,
    0x76,
};

static uint64_t PE_MS_ABI fence_get_completed_value(struct xbox_fence *fence)
{
    return atomic_load(&fence->value);
}

int32_t PE_MS_ABI fence_signal(struct xbox_fence *fence, uint64_t value)
{
    atomic_store(&fence->value, value);
    log_dbg("D3D12Fence::Signal: fence=%p value=%llu", (void *)fence, (unsigned long long)value);
    return S_OK;
}

static void *PE_MS_ABI fence_get_completed_value_address_x(struct xbox_fence *fence,
                                                           uint64_t target,
                                                           const void *descriptor,
                                                           uint32_t flags)
{
    log_info("D3D12Fence::GetCompletedValueAddressX: "
             "caller=%p fence=%p target=%llu "
             "completed=%llu address=%p "
             "descriptor=%p flags=0x%x",
             __builtin_return_address(0),
             (void *)fence,
             (unsigned long long)target,
             (unsigned long long)atomic_load(&fence->value),
             (void *)&fence->value,
             descriptor,
             flags);

    return &fence->value;
}

int32_t PE_MS_ABI device_create_fence(struct xbox_device *device,
                                      uint64_t initial_value,
                                      uint32_t flags,
                                      const uint8_t *iid,
                                      void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreateFence", iid);
    log_info("D3D12Device::CreateFence: caller=%p initial_value=%llu flags=0x%x",
             __builtin_return_address(0),
             (unsigned long long)initial_value,
             flags);
    if (!iid_equal(iid, fence_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_fence *fence =
        (struct xbox_fence *)com_create(sizeof(*fence), "Fence", fence_iid, &device->base, true);
    if (fence == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    atomic_init(&fence->value, initial_value);
    fence->flags = flags;
    COM_METHOD(&fence->base, 8, fence_get_completed_value);
    COM_METHOD(&fence->base, 10, fence_signal);
    COM_METHOD(&fence->base, 12, fence_get_completed_value_address_x);
    /* Slot 9 (SetEventOnCompletion) remains an intentional sentinel. */
    *out = fence;
    com_log_created(&fence->base);
    return S_OK;
}
