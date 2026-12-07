#define _GNU_SOURCE

#include <iconv.h>
#include <limits.h>
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include <linux/openat2.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <fcntl.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"
#include "win32_error.h"
#include <sys/sysinfo.h>
#include <sys/resource.h>

static int32_t PE_MS_ABI GetUserDefaultGeoName(uint16_t *geo_name, int32_t geo_name_count)
{
    static const uint16_t default_geo_name[] = {'R', 'O', 0};
    const int32_t required_count = sizeof(default_geo_name) / sizeof(default_geo_name[0]);

    if (geo_name_count < 0) {
        SetLastError(87);
        PATCH_RETURN_ERROR(0);
    }

    if (geo_name_count == 0)
        return required_count;

    if (geo_name == NULL || geo_name_count < required_count) {
        SetLastError(122);
        PATCH_RETURN_WARN(0);
    }

    memcpy(geo_name, default_geo_name, sizeof(default_geo_name));

    return required_count;
}

static int32_t PE_MS_ABI GetUserDefaultLocaleName(
    uint16_t *buffer,
    int32_t count)
{
    static const uint16_t locale[] = {
        'e', 'n', '-', 'U', 'S', 0};

    const int32_t length = sizeof(locale) / sizeof(locale[0]);

    if (count == 0)
        return length;
    if (!buffer || count < length) {
        SetLastError(count < 0 || !buffer ? 87 : 122);
        PATCH_RETURN_ERROR(0);
    }

    memcpy(buffer, locale, sizeof(locale));

    log_dbg("GetUserDefaultLocaleName: en-US");

    return length;
}
static uint32_t PE_MS_ABI LocaleNameToLCID(
    const uint16_t *name,
    uint32_t flags)
{
    (void)flags;

    static const uint16_t en_us[] = {
        'e', 'n', '-', 'U', 'S', 0};

    if (name == NULL)
        return 0x0409;

    if (*name == 0)
        return 0x007f;

    for (size_t i = 0; i < sizeof(en_us) / sizeof(en_us[0]); ++i) {
        if (name[i] != en_us[i])
            PATCH_RETURN_ERROR(0);
    }

    log_dbg("LocaleNameToLCID: en-US -> 0x0409");

    return 0x0409;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-localization-l1-2-3.dll", "GetUserDefaultGeoName", GetUserDefaultGeoName, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-localization-l1-2-0.dll", "GetUserDefaultLocaleName", GetUserDefaultLocaleName, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-localization-l1-2-0.dll", "LocaleNameToLCID", LocaleNameToLCID, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
