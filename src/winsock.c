#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <iat_patch.h>

struct winsock_data {
    uint16_t version;
    uint16_t high_version;
    uint16_t max_sockets;
    uint16_t max_udp_datagram;
    const char *vendor_info;
    char description[257];
    char system_status[129];
};

_Static_assert(sizeof(struct winsock_data) == 408, "Windows x64 WSADATA layout must be 408 bytes");

static int32_t PE_MS_ABI WSAStartup(uint16_t version_requested, struct winsock_data *data)
{
    if (data == NULL || (version_requested & 0xffu) != 2u || (version_requested >> 8) != 0)
        return 10092;

    memset(data, 0, sizeof(*data));
    data->version = version_requested;
    data->high_version = UINT16_C(0x0202);
    memcpy(data->description, "Winsock 2.0 compatibility layer", sizeof("Winsock 2.0 compatibility layer"));
    memcpy(data->system_status, "Running", sizeof("Running"));

    return 0;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT_ORDINAL("WS2_32.dll", 115, WSAStartup, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
