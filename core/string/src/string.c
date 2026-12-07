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

/*
 * Startup converts UTF-8 paths to Windows UTF-16 code units. A size
 * query uses the same converter so supplementary characters count twice.
 */
static int32_t PE_MS_ABI MultiByteToWideChar(uint32_t page, uint32_t flags, const char *input, int32_t length, uint16_t *output, int32_t capacity)
{
    char scratch[256];
    size_t units = 0;

    if (page != 65001 || input == NULL || length < -1 || length == 0 || capacity < 0 || (capacity != 0 && output == NULL)) {
        SetLastError(87);
        PATCH_RETURN_ERROR(0);
    }

    if ((flags & ~8u) != 0) {
        SetLastError(1004);
        PATCH_RETURN_ERROR(0);
    }

    iconv_t converter = iconv_open("UTF-16LE", "UTF-8");
    if (converter == (iconv_t)-1) {
        SetLastError(8);
        PATCH_RETURN_ERROR(0);
    }

    char *cursor = (char *)input;
    size_t remaining = length == -1 ? strlen(input) + 1 : (size_t)length;

    while (remaining != 0) {
        char *dst = capacity == 0 ? scratch : (char *)(output + units);
        size_t available = capacity == 0 ? sizeof(scratch) : ((size_t)capacity - units) * 2;
        size_t before = available;
        size_t status = iconv(converter, &cursor, &remaining, &dst, &available);

        units += (before - available) / 2;
        if (status != (size_t)-1 || (capacity == 0 && errno == E2BIG))
            continue;

        /* Invalid UTF-8 currently takes the strict failure path in both modes. */
        SetLastError(errno == E2BIG ? 122 : 1113);
        iconv_close(converter);
        PATCH_RETURN_WARN(0);
    }

    iconv_close(converter);
    if (units > INT_MAX) {
        SetLastError(122);
        PATCH_RETURN_WARN(0);
    }

    return (int32_t)units;
}
/* UTF-8 only. Strict invalid input handling; default-character replacement and
 * Windows ANSI/OEM codepages are not implemented. */
static int32_t PE_MS_ABI WideCharToMultiByte(uint32_t page, uint32_t flags, const uint16_t *input, int32_t length, char *output, int32_t capacity, const char *def, int32_t *used)
{
    if (page != 65001 || !input || length == 0 || length < -1 || capacity < 0 || (capacity && !output) || def || used) {
        SetLastError(87);
        return 0;
    }
    if (flags & ~0x80u) {
        SetLastError(1004);
        return 0;
    }
    size_t units = 0;
    if (length == -1) {
        while (input[units])
            ++units;
        ++units;
    } else
        units = (size_t)length;
    if (units > INT_MAX) {
        SetLastError(122);
        return 0;
    }
    size_t remaining = units * 2, total = 0;
    iconv_t cd = iconv_open("UTF-8", "UTF-16LE");
    if (cd == (iconv_t)-1) {
        SetLastError(8);
        return 0;
    }
    char *src = (char *)input, scratch[256];
    while (remaining) {
        char *dst = capacity ? output + total : scratch;
        size_t room = capacity ? (size_t)capacity - total : sizeof(scratch), before = room;
        size_t rc = iconv(cd, &src, &remaining, &dst, &room);
        total += before - room;
        if (rc == (size_t)-1 && !(errno == E2BIG && !capacity)) {
            int error = errno;
            iconv_close(cd);
            SetLastError(error == E2BIG ? 122 : 1113);
            return 0;
        }
    }
    iconv_close(cd);
    if (total > INT_MAX) {
        SetLastError(122);
        return 0;
    }
    return (int32_t)total;
}

extern int32_t PE_MS_ABI runtime_wcscmp(const uint16_t *, const uint16_t *);
static int32_t PE_MS_ABI runtime_lstrcmpW(const uint16_t *a, const uint16_t *b)
{
    return runtime_wcscmp(a, b);
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-string-l1-1-0.dll", "MultiByteToWideChar", MultiByteToWideChar, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-string-l1-1-0.dll", "WideCharToMultiByte", WideCharToMultiByte, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-string-obsolete-l1-1-0.dll", "lstrcmpW", runtime_lstrcmpW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
