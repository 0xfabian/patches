#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/device.h"
#include "internal/root_signature.h"

/*
 * This Xbox virtual-memory configuration has no host-side
 * D3D equivalent yet.
 */
static int32_t PE_MS_ABI D3D12ConfigureVirtualMemoryX(void *configuration)
{
    log_dbg("D3D12ConfigureVirtualMemoryX: caller=%p configuration=%p",
            __builtin_return_address(0),
            configuration);

    return S_OK;
}

/*
 * Instrumented discovery device.
 *
 * Currently provides COM object identity, reference counting,
 * and identifiable sentinels for unimplemented virtual methods.
 *
 * Supported graphics calls record Vulkan commands on the host device.
 */
static int32_t PE_MS_ABI D3D12XboxCreateDevice(void *adapter,
                                               const void *parameters,
                                               const uint8_t *iid,
                                               void **out)
{
    log_info("D3D12XboxCreateDevice: caller=%p "
             "adapter=%p parameters=%p iid=%p out=%p",
             __builtin_return_address(0),
             adapter,
             (const void *)parameters,
             (const void *)iid,
             (void *)out);

    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (iid == NULL)
        PATCH_RETURN_WARN(E_NOINTERFACE);

    log_iid("D3D12XboxCreateDevice", iid);

    if (!iid_equal(iid, device_iid) && !iid_equal(iid, device_base_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_device *device = host_create_device();

    if (device == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    *out = device;

    return S_OK;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("d3d12_xs.dll",
                     "D3D12ConfigureVirtualMemoryX",
                     D3D12ConfigureVirtualMemoryX,
                     IAT_PATCH_STUB),
    IAT_PATCH_EXPORT(
        "d3d12_xs.dll", "D3D12XboxCreateDevice", D3D12XboxCreateDevice, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("d3d12_xs.dll",
                     "D3D12SerializeVersionedRootSignature",
                     serialize_versioned_root_signature,
                     IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
