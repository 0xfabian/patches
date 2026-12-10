#include <iat_patch.h>
#include <hresult.h>
#include <log.h>

#include "device.h"

static HRESULT PE_MS_ABI vkxs_configure_virtual_memory(void *configuration)
{
    log_dbg("D3D12ConfigureVirtualMemoryX: configuration=%p", configuration);

    /*
     * TODO: Decode the Xbox virtual memory configuration and integrate
     * it with guest GPU address space management.
     */
    log_warn("D3D12ConfigureVirtualMemoryX: not implemented, returning S_OK");

    return S_OK;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("d3d12_xs.dll", "D3D12ConfigureVirtualMemoryX", vkxs_configure_virtual_memory, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("d3d12_xs.dll", "D3D12XboxCreateDevice", vkxs_device_create, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
