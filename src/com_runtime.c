#define _GNU_SOURCE
#include <stdint.h>
#include <sys/random.h>
#include <errno.h>
#include <stdio.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include <iat_patch.h>
#include <host.h>
#include <log.h>
#include "patch_diagnostics.h"

#define COM_S_OK              ((int32_t)0)
#define COM_S_FALSE           ((int32_t)1)
#define COM_E_INVALIDARG      ((int32_t)UINT32_C(0x80070057))
#define COM_E_UNEXPECTED      ((int32_t)UINT32_C(0x8000ffff))
#define COM_RPC_E_CHANGED_MODE ((int32_t)UINT32_C(0x80010106))
#define COM_COINIT_STA        UINT32_C(0x2)
#define COM_COINIT_VALID      UINT32_C(0xe)

/* Host TLS is distinct from guest Windows TLS on x86-64 Linux.
 * Assumes each guest thread is backed by a dedicated host thread.
 * This models initialization bookkeeping only, not COM activation or RPC. */
static const uint8_t audio_enumerator_iid[16] = {0xd2,0x64,0x56,0xa9,0x14,0x96,0x35,0x4f,0xa7,0x46,0xde,0x8d,0xb6,0x36,0x17,0xe6};
static const uint8_t audio_enumerator_clsid[16] = {0x95,0x03,0xde,0xbc,0x2f,0xe5,0x7c,0x46,0x8e,0x3d,0xc4,0x57,0x92,0x91,0x69,0x2e};

struct audio_com_object { const uintptr_t *vtable; atomic_uint references; };

static uint32_t PE_MS_ABI audio_add_ref(struct audio_com_object *object)
{
    return atomic_fetch_add(&object->references, 1) + 1;
}

static uint32_t PE_MS_ABI audio_release(struct audio_com_object *object)
{
    uint32_t count = atomic_fetch_sub(&object->references, 1) - 1;
    if (count == 0)
        free(object);
    return count;
}

static int32_t PE_MS_ABI audio_query_interface(struct audio_com_object *object, const uint8_t *iid, void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(COM_E_INVALIDARG);

    *out = NULL;
    if (iid == NULL || memcmp(iid, audio_enumerator_iid, 16) != 0)
        PATCH_RETURN_WARN((int32_t)UINT32_C(0x80004002));

    audio_add_ref(object);
    *out = object;
    return COM_S_OK;
}

static int32_t PE_MS_ABI audio_enum_endpoints(struct audio_com_object *object, uint32_t flow, uint32_t state, void **out)
{
    (void)object;
    (void)flow;
    (void)state;
    if (out != NULL) *out = NULL;
    return out == NULL ? COM_E_INVALIDARG : (int32_t)UINT32_C(0x80070490);
}

static int32_t PE_MS_ABI audio_default_endpoint(struct audio_com_object *object, uint32_t flow, uint32_t role, void **out)
{
    (void)object;
    (void)flow;
    (void)role;
    if (out != NULL) *out = NULL;
    log_info("IMMDeviceEnumerator::GetDefaultAudioEndpoint: no host audio endpoint");
    return out == NULL ? COM_E_INVALIDARG : (int32_t)UINT32_C(0x80070490);
}

static int32_t PE_MS_ABI audio_register_notifications(struct audio_com_object *object, void *callback)
{
    (void)object;
    (void)callback;
    log_warn("IMMDeviceEnumerator::RegisterEndpointNotificationCallback: audio notifications unavailable (partial)");
    return COM_S_OK;
}

static int32_t PE_MS_ABI audio_unregister_notifications(struct audio_com_object *object, void *callback)
{
    (void)object;
    (void)callback;
    return COM_S_OK;
}

static int32_t PE_MS_ABI audio_get_device(struct audio_com_object *object, const uint16_t *id, void **out)
{
    (void)object;
    (void)id;
    if (out != NULL) *out = NULL;
    return out == NULL ? COM_E_INVALIDARG : (int32_t)UINT32_C(0x80070490);
}

static const uintptr_t audio_enumerator_vtable[8] = {
    (uintptr_t)audio_query_interface, (uintptr_t)audio_add_ref, (uintptr_t)audio_release,
    (uintptr_t)audio_enum_endpoints, (uintptr_t)audio_default_endpoint, (uintptr_t)audio_get_device,
    (uintptr_t)audio_register_notifications, (uintptr_t)audio_unregister_notifications,
};

static int32_t PE_MS_ABI co_create_instance(const uint8_t *clsid, void *outer, uint32_t context, const uint8_t *iid, void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(COM_E_INVALIDARG);

    *out = NULL;
    if (clsid == NULL || iid == NULL || outer != NULL)
        PATCH_RETURN_ERROR(COM_E_INVALIDARG);

    if (memcmp(clsid, audio_enumerator_clsid, 16) != 0)
        PATCH_RETURN_ERROR((int32_t)UINT32_C(0x80040154));

    if (memcmp(iid, audio_enumerator_iid, 16) != 0)
        PATCH_RETURN_WARN((int32_t)UINT32_C(0x80004002));

    struct audio_com_object *object = calloc(1, sizeof(*object));
    if (object == NULL)
        PATCH_RETURN_ERROR((int32_t)UINT32_C(0x8007000e));

    object->vtable = audio_enumerator_vtable;
    atomic_init(&object->references, 1);
    *out = object;
    log_info("CoCreateInstance: MMDeviceEnumerator context=%#x", context);
    return COM_S_OK;
}

static _Thread_local uint32_t com_init_count;
static _Thread_local uint32_t com_apartment;

static __attribute__((sysv_abi, noipa)) int32_t host_com_initialize_ex(void *reserved, uint32_t flags)
{
    if (reserved != NULL || (flags & ~COM_COINIT_VALID) != 0) {
        log_err("CoInitializeEx: caller=%p invalid reserved=%p flags=%#x",
                 __builtin_return_address(0), reserved, (unsigned)flags);
        PATCH_RETURN_ERROR(COM_E_INVALIDARG);
    }

    uint32_t apartment = flags & COM_COINIT_STA;
    int32_t result;
    if (com_init_count != 0 && com_apartment != apartment) {
        result = COM_RPC_E_CHANGED_MODE;
    } else if (com_init_count == UINT32_MAX) {
        result = COM_E_UNEXPECTED;
    } else {
        result = com_init_count == 0 ? COM_S_OK : COM_S_FALSE;
        com_apartment = apartment;
        ++com_init_count;
    }

    log_info("CoInitializeEx: caller=%p flags=%#x apartment=%s count=%u HRESULT=%#x",
             __builtin_return_address(0), (unsigned)flags,
             apartment ? "STA" : "MTA", (unsigned)com_init_count,
             (unsigned)result);
    return result;
}

static __attribute__((sysv_abi, noipa)) void host_com_uninitialize(void)
{
    if (com_init_count != 0) {
        --com_init_count;
        if (com_init_count == 0)
            com_apartment = 0;
    } else {
        log_info("CoUninitialize: unmatched call caller=%p",
                 __builtin_return_address(0));
        return;
    }
    log_info("CoUninitialize: caller=%p count=%u",
             __builtin_return_address(0), (unsigned)com_init_count);
}

static int32_t PE_MS_ABI com_initialize_ex(void *r, uint32_t f) { return host_com_initialize_ex(r,f); }
static void PE_MS_ABI com_uninitialize(void) { host_com_uninitialize(); }

static int32_t PE_MS_ABI co_create_guid(uint8_t *out)
{
    if (!out) return COM_E_INVALIDARG;
    uint8_t b[16]; size_t off=0;
    while (off<sizeof(b)) { ssize_t got=getrandom(b+off,sizeof(b)-off,0); if (got<0 && errno==EINTR) continue; if (got<=0) return (int32_t)0x80004005u; off+=(size_t)got; }
    /* Version nibble is in byte 7 for little-endian GUID.Data3. */
    b[7]=(b[7]&15)|0x40; b[8]=(b[8]&63)|0x80;
    memcpy(out,b,sizeof(b)); return COM_S_OK;
}
static int32_t PE_MS_ABI string_from_guid2(const uint8_t *g,uint16_t *out,int32_t count)
{
    if (!g || !out || count<39) return 0;
    char text[39];
    int n=snprintf(text,sizeof(text),"{%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        g[3],g[2],g[1],g[0],g[5],g[4],g[7],g[6],g[8],g[9],g[10],g[11],g[12],g[13],g[14],g[15]);
    if (n!=38) return 0;
    for (int i=0;i<=n;++i) out[i]=(uint8_t)text[i];
    return n+1;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "CoCreateInstance", co_create_instance, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "CoInitializeEx", com_initialize_ex, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "CoUninitialize", com_uninitialize, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "CoCreateGuid", co_create_guid, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "StringFromGUID2", string_from_guid2, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
