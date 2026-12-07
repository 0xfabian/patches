#define _GNU_SOURCE

#include <stddef.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "win32_error.h"
#include <stdint.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"

struct win_large_integer {
    int64_t quad_part;
};
static int32_t PE_MS_ABI QueryPerformanceCounter(struct win_large_integer *counter)
{
    struct timespec now;

    if (counter == NULL || clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        PATCH_RETURN_ERROR(0);

    counter->quad_part = (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;

    return 1;
}

static int32_t PE_MS_ABI QueryPerformanceFrequency(struct win_large_integer *frequency)
{
    if (frequency == NULL)
        PATCH_RETURN_ERROR(0);

    frequency->quad_part = 1000000000LL;

    return 1;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-profile-l1-1-0.dll", "QueryPerformanceCounter", QueryPerformanceCounter, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-profile-l1-1-0.dll", "QueryPerformanceFrequency", QueryPerformanceFrequency, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
