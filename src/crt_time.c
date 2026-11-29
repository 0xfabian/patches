#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <errno.h>

#include <iat_patch.h>
#include "patch_diagnostics.h"

static int64_t PE_MS_ABI runtime_time64(int64_t *result)
{
    int64_t current_time = (int64_t)time(NULL);

    if (result != NULL)
        *result = current_time;

    return current_time;
}

struct windows_tm {
    int32_t tm_sec;
    int32_t tm_min;
    int32_t tm_hour;
    int32_t tm_mday;
    int32_t tm_mon;
    int32_t tm_year;
    int32_t tm_wday;
    int32_t tm_yday;
    int32_t tm_isdst;
};

_Static_assert(sizeof(struct windows_tm) == 36,
               "Windows tm layout must be 36 bytes");

static _Thread_local struct windows_tm time_buffer;

static struct windows_tm *PE_MS_ABI _gmtime64(
    const int64_t *timestamp)
{
    if (timestamp == NULL || *timestamp < 0 ||
        *timestamp > INT64_C(32535215999)) {
        errno = EINVAL;
        PATCH_RETURN_ERROR(NULL);
    }

    time_t native_time = (time_t)*timestamp;
    struct tm result;

    if (gmtime_r(&native_time, &result) == NULL)
        PATCH_RETURN_ERROR(NULL);

    time_buffer = (struct windows_tm){
        .tm_sec   = result.tm_sec,
        .tm_min   = result.tm_min,
        .tm_hour  = result.tm_hour,
        .tm_mday  = result.tm_mday,
        .tm_mon   = result.tm_mon,
        .tm_year  = result.tm_year,
        .tm_wday  = result.tm_wday,
        .tm_yday  = result.tm_yday,
        .tm_isdst = result.tm_isdst,
    };

    return &time_buffer;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_time64", runtime_time64, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_gmtime64", _gmtime64, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
