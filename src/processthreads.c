#define _GNU_SOURCE

#include <stddef.h>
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

struct win_startup_info_w {
    uint32_t size;
    uint8_t reserved[100];
};

_Static_assert(sizeof(struct win_startup_info_w) == 104, "Windows x64 STARTUPINFOW layout must be 104 bytes");

static uint32_t PE_MS_ABI GetCurrentThreadId(void)
{
    return (uint32_t)syscall(SYS_gettid);
}

static uint32_t PE_MS_ABI GetCurrentProcessId(void)
{
    return (uint32_t)getpid();
}

static void *PE_MS_ABI GetCurrentProcess(void)
{
    return (void *)(intptr_t)-1;
}

static int32_t PE_MS_ABI SetProcessPriorityBoost(void *process, int32_t disable_priority_boost)
{
    (void)disable_priority_boost;

    return process == (void *)(intptr_t)-1;
}

static void PE_MS_ABI GetStartupInfoW(struct win_startup_info_w *startup_info)
{
    if (startup_info == NULL)
        return;

    *startup_info = (struct win_startup_info_w){
        .size = sizeof(*startup_info),
    };
}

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

static int32_t PE_MS_ABI GetThreadPriority(void *thread)
{
    log_dbg(
        "GetThreadPriority: caller=%p thread=%p priority=0",
        __builtin_return_address(0),
        thread
    );

    return 0;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetCurrentThreadId", GetCurrentThreadId, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetCurrentProcessId", GetCurrentProcessId, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetCurrentProcess", GetCurrentProcess, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-2.dll", "SetProcessPriorityBoost", SetProcessPriorityBoost, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetStartupInfoW", GetStartupInfoW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetThreadPriority", GetThreadPriority, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-profile-l1-1-0.dll", "QueryPerformanceCounter", QueryPerformanceCounter, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-profile-l1-1-0.dll", "QueryPerformanceFrequency", QueryPerformanceFrequency, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
