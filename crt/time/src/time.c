#define _GNU_SOURCE

#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>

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

static __attribute__((sysv_abi, noipa)) struct windows_tm *host_gmtime64(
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
        .tm_sec = result.tm_sec,
        .tm_min = result.tm_min,
        .tm_hour = result.tm_hour,
        .tm_mday = result.tm_mday,
        .tm_mon = result.tm_mon,
        .tm_year = result.tm_year,
        .tm_wday = result.tm_wday,
        .tm_yday = result.tm_yday,
        .tm_isdst = result.tm_isdst,
    };

    return &time_buffer;
}

static struct windows_tm *PE_MS_ABI _gmtime64(const int64_t *v)
{
    return host_gmtime64(v);
}

static void tm_to_win(struct windows_tm *out, const struct tm *t)
{
    *out = (struct windows_tm){t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday, t->tm_isdst};
}
static struct tm win_to_tm(const struct windows_tm *t)
{
    return (struct tm){.tm_sec = t->tm_sec, .tm_min = t->tm_min, .tm_hour = t->tm_hour, .tm_mday = t->tm_mday, .tm_mon = t->tm_mon, .tm_year = t->tm_year, .tm_wday = t->tm_wday, .tm_yday = t->tm_yday, .tm_isdst = t->tm_isdst};
}
static int32_t time_convert(struct windows_tm *out, const int64_t *value, int local)
{
    if (!out) {
        errno = EINVAL;
        return EINVAL;
    }
    if (!value || *value < 0 || *value > INT64_C(32535215999)) {
        memset(out, 0xff, sizeof(*out));
        errno = EINVAL;
        return EINVAL;
    }
    time_t v = *value;
    struct tm t;
    if (!(local ? localtime_r(&v, &t) : gmtime_r(&v, &t))) {
        memset(out, 0xff, sizeof(*out));
        errno = EINVAL;
        return EINVAL;
    }
    tm_to_win(out, &t);
    return 0;
}
static int32_t PE_MS_ABI runtime_gmtime64_s(struct windows_tm *out, const int64_t *v)
{
    return time_convert(out, v, 0);
}
static int32_t PE_MS_ABI runtime_localtime64_s(struct windows_tm *out, const int64_t *v)
{
    return time_convert(out, v, 1);
}
static double PE_MS_ABI runtime_difftime64(int64_t a, int64_t b)
{
    return difftime(a, b);
}
static int64_t make_time(struct windows_tm *value, int local)
{
    if (!value) {
        errno = EINVAL;
        return -1;
    }
    struct tm t = win_to_tm(value);
    time_t sec = local ? mktime(&t) : timegm(&t);
    if (sec < 0 || sec > INT64_C(32535215999)) {
        errno = EINVAL;
        return -1;
    }
    tm_to_win(value, &t);
    return sec;
}
static int64_t PE_MS_ABI runtime_mkgmtime64(struct windows_tm *v)
{
    return make_time(v, 0);
}
static int64_t PE_MS_ABI runtime_mktime64(struct windows_tm *v)
{
    return make_time(v, 1);
}
static size_t PE_MS_ABI runtime_strftime(char *out, size_t size, const char *format, const struct windows_tm *value)
{
    if (!out || !size || !format || !value) {
        errno = EINVAL;
        return 0;
    }
    struct tm t = win_to_tm(value);
    return strftime(out, size, format, &t);
}
struct windows_timeb {
    int64_t time;
    uint16_t millitm;
    int16_t timezone, dstflag;
};
_Static_assert(sizeof(struct windows_timeb) == 16, "_timeb64 ABI");
static void PE_MS_ABI runtime_ftime64(struct windows_timeb *out)
{
    if (!out) {
        errno = EINVAL;
        return;
    }
    struct timespec ts;
    struct tm local;
    if (clock_gettime(CLOCK_REALTIME, &ts) || !localtime_r(&ts.tv_sec, &local)) {
        memset(out, 0, sizeof(*out));
        return;
    }
    tzset();
    *out = (struct windows_timeb){ts.tv_sec, ts.tv_nsec / 1000000, (int16_t)(timezone / 60), local.tm_isdst > 0};
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_time64", runtime_time64, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_gmtime64", _gmtime64, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_gmtime64_s", runtime_gmtime64_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_localtime64_s", runtime_localtime64_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_difftime64", runtime_difftime64, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_mkgmtime64", runtime_mkgmtime64, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_mktime64", runtime_mktime64, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "strftime", runtime_strftime, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_ftime64", runtime_ftime64, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
