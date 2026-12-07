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
#include "win32_time_helpers.h"

static int32_t PE_MS_ABI FileTimeToSystemTime(const struct win_filetime *in, struct win_systemtime *out)
{
    if (!in || !out) {
        SetLastError(87);
        return 0;
    }
    uint64_t ticks = ((uint64_t)in->high << 32) | in->low;
    time_t seconds = (int64_t)(ticks / 10000000) - INT64_C(11644473600);
    struct tm t;
    if (ticks > INT64_MAX || !gmtime_r(&seconds, &t) || t.tm_year + 1900 > 30827) {
        SetLastError(87);
        return 0;
    }
    fill_systemtime(out, &t, (ticks / 10000) % 1000);
    return 1;
}
static int32_t PE_MS_ABI SystemTimeToFileTime(const struct win_systemtime *in, struct win_filetime *out)
{
    if (!in || !out || in->year < 1601 || in->year > 30827 || in->month < 1 || in->month > 12 ||
        in->day < 1 || in->day > 31 || in->hour > 23 || in->minute > 59 || in->second > 59 || in->millisecond > 999) {
        SetLastError(87);
        return 0;
    }
    struct tm t = {.tm_year = in->year - 1900, .tm_mon = in->month - 1, .tm_mday = in->day, .tm_hour = in->hour, .tm_min = in->minute, .tm_sec = in->second};
    time_t sec = timegm(&t);
    if (t.tm_year != in->year - 1900 || t.tm_mon != in->month - 1 || t.tm_mday != in->day) {
        SetLastError(87);
        return 0;
    }
    uint64_t ticks = (uint64_t)(sec + INT64_C(11644473600)) * 10000000 + (uint64_t)in->millisecond * 10000;
    *out = (struct win_filetime){(uint32_t)ticks, (uint32_t)(ticks >> 32)};
    return 1;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-timezone-l1-1-0.dll", "FileTimeToSystemTime", FileTimeToSystemTime, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-timezone-l1-1-0.dll", "SystemTimeToFileTime", SystemTimeToFileTime, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
