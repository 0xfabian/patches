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
#include "win32_time.h"
#include "game_file.h"

/* The Windows APIs use current timezone rules; this uses host historical rules.
 * Ambiguous local wall times are resolved by libc. */
static int32_t filetime_local(const struct win_filetime *in, struct win_filetime *out, int to_local)
{
    if (!in || !out) {
        SetLastError(87);
        return 0;
    }
    uint64_t ticks = ((uint64_t)in->high << 32) | in->low;
    if (ticks > INT64_MAX) {
        SetLastError(87);
        return 0;
    }
    time_t sec = (int64_t)(ticks / 10000000) - INT64_C(11644473600);
    struct tm t;
    if (!(to_local ? localtime_r(&sec, &t) : gmtime_r(&sec, &t))) {
        SetLastError(87);
        return 0;
    }
    t.tm_isdst = -1;
    errno = 0;
    time_t changed = to_local ? timegm(&t) : mktime(&t);
    if ((changed == -1 && errno) || changed < -INT64_C(11644473600) || changed > INT64_MAX / INT64_C(10000000) - INT64_C(11644473600)) {
        SetLastError(87);
        return 0;
    }
    uint64_t v = (uint64_t)(changed + INT64_C(11644473600)) * 10000000 + ticks % 10000000;
    if (v > INT64_MAX) {
        SetLastError(87);
        return 0;
    }
    *out = (struct win_filetime){(uint32_t)v, (uint32_t)(v >> 32)};
    return 1;
}
static int32_t PE_MS_ABI FileTimeToLocalFileTime(const struct win_filetime *in, struct win_filetime *out)
{
    return filetime_local(in, out, 1);
}
static int32_t PE_MS_ABI LocalFileTimeToFileTime(const struct win_filetime *in, struct win_filetime *out)
{
    return filetime_local(in, out, 0);
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileSizeEx", GetFileSizeEx, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileTime", GetFileTime, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "CreateDirectoryW", CreateDirectoryW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "DeleteFileW", DeleteFileW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "RemoveDirectoryW", RemoveDirectoryW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "CreateFileW", CreateFileW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "ReadFile", ReadFile, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "WriteFile", WriteFile, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileAttributesExW", GetFileAttributesExW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "SetFilePointerEx", SetFilePointerEx, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "FindFirstFileW", FindFirstFileW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "FindNextFileW", FindNextFileW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "FindClose", FindClose, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "FlushFileBuffers", FlushFileBuffers, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "SetEndOfFile", SetEndOfFile, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetDiskFreeSpaceExW", GetDiskFreeSpaceExW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "SetFileTime", SetFileTime, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileAttributesW", GetFileAttributesW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileAttributesA", GetFileAttributesA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "FileTimeToLocalFileTime", FileTimeToLocalFileTime, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "LocalFileTimeToFileTime", LocalFileTimeToFileTime, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
