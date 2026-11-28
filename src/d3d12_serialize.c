#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <dlfcn.h>

#include <iat_patch.h>
#include <log.h>

/* vkd3d-utils exposes the Windows ABI, including the returned ID3DBlob
 * methods. Keep it loaded for as long as guest blobs may refer to its code. */
typedef int32_t (PE_MS_ABI *serialize_fn)(const void *, void **, void **);

static pthread_once_t load_once = PTHREAD_ONCE_INIT;
static serialize_fn serialize_root_signature;

static void load_serializer(void)
{
    void *library = dlopen("libvkd3d-utils.so.1", RTLD_NOW | RTLD_LOCAL);

    if (library == NULL) {
        log_warn("D3D12 root signature serializer unavailable: %s", dlerror());
        return;
    }

    void *symbol = dlsym(library, "D3D12SerializeVersionedRootSignature");

    if (symbol == NULL) {
        log_warn("D3D12 root signature serializer missing from vkd3d-utils: %s", dlerror());
        dlclose(library);
        return;
    }

    _Static_assert(sizeof(symbol) == sizeof(serialize_root_signature), "function pointer size mismatch");
    memcpy(&serialize_root_signature, &symbol, sizeof(symbol));
}

static int32_t PE_MS_ABI serialize(const void *desc, void **blob, void **diagnostic)
{
    if (diagnostic != NULL)
        *diagnostic = NULL;

    if (blob == NULL)
        return (int32_t)0x80004003u;

    *blob = NULL;
    if (desc == NULL)
        return (int32_t)0x80070057u;

    pthread_once(&load_once, load_serializer);
    if (serialize_root_signature == NULL)
        return (int32_t)0x80004001u;

    int32_t result = serialize_root_signature(desc, blob, diagnostic);

    log_dbg("D3D12SerializeVersionedRootSignature: HRESULT %#x, blob %p", (unsigned)result, *blob);
    return result;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("d3d12_xs.dll", "D3D12SerializeVersionedRootSignature", serialize, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
