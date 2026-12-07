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

/* Wine implements this clock using QueryPerformanceCounter. Our QPC uses
 * CLOCK_MONOTONIC, with a 1 GHz counter frequency. */
static int64_t PE_MS_ABI MFGetSystemTime(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        return 0;
    return (int64_t)t.tv_sec * INT64_C(10000000) + t.tv_nsec / 100;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("MFPlat.DLL", "MFGetSystemTime", MFGetSystemTime, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
