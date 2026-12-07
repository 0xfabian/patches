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

struct win_system_logical_processor_information {
    uint64_t processor_mask;
    uint32_t relationship;
    union {
        struct {
            uint8_t flags;
            uint8_t reserved[3];
        } processor_core;
        uint64_t reserved[2];
    } data;
};
_Static_assert(sizeof(struct win_system_logical_processor_information) == 32, "Windows x64 processor topology records must be 32 bytes");
static int cpu_topology_value(unsigned int cpu, const char *field, int *value)
{
    char path[128];
    int length = snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/topology/%s", cpu, field);

    if (length < 0 || (size_t)length >= sizeof(path))
        return -1;

    FILE *file = fopen(path, "r");

    if (file == NULL)
        return -1;

    int status = fscanf(file, "%d", value) == 1 ? 0 : -1;
    fclose(file);

    return status;
}

static size_t host_processor_core_records(struct win_system_logical_processor_information *records, size_t capacity)
{
    cpu_set_t allowed_cpus;

    if (sched_getaffinity(0, sizeof(allowed_cpus), &allowed_cpus) != 0)
        return 0;

    size_t record_count = 0;

    for (unsigned int cpu = 0; cpu < CPU_SETSIZE && cpu < 64; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed_cpus))
            continue;

        int package_id = 0;
        int core_id = (int)cpu;
        (void)cpu_topology_value(cpu, "physical_package_id", &package_id);
        (void)cpu_topology_value(cpu, "core_id", &core_id);

        size_t record_index;

        for (record_index = 0; record_index < record_count; ++record_index) {
            unsigned int first_cpu = (unsigned int)__builtin_ctzll(records[record_index].processor_mask);
            int first_package_id = 0;
            int first_core_id = (int)first_cpu;
            (void)cpu_topology_value(first_cpu, "physical_package_id", &first_package_id);
            (void)cpu_topology_value(first_cpu, "core_id", &first_core_id);

            if (first_package_id == package_id && first_core_id == core_id)
                break;
        }

        if (record_index == record_count) {
            if (record_count >= capacity)
                continue;

            memset(&records[record_count], 0, sizeof(records[record_count]));
            records[record_count].relationship = 0;
            ++record_count;
        }

        records[record_index].processor_mask |= UINT64_C(1) << cpu;
    }

    for (size_t index = 0; index < record_count; ++index)
        records[index].data.processor_core.flags = __builtin_popcountll(records[index].processor_mask) > 1;

    return record_count;
}

static int32_t PE_MS_ABI GetLogicalProcessorInformation(struct win_system_logical_processor_information *buffer, uint32_t *returned_length)
{
    if (returned_length == NULL) {
        SetLastError(87);
        PATCH_RETURN_ERROR(0);
    }

    struct win_system_logical_processor_information records[64] = {0};
    size_t record_count = host_processor_core_records(records, sizeof(records) / sizeof(records[0]));

    if (record_count == 0) {
        SetLastError(31);
        PATCH_RETURN_ERROR(0);
    }

    uint32_t required_length = (uint32_t)(record_count * sizeof(records[0]));

    if (buffer == NULL || *returned_length < required_length) {
        *returned_length = required_length;
        SetLastError(122);
        PATCH_RETURN_WARN(0);
    }

    memcpy(buffer, records, required_length);
    *returned_length = required_length;

    return 1;
}

static void PE_MS_ABI GetSystemTimeAsFileTime(struct win_filetime *result)
{
    struct timespec now;

    if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
        result->low = 0;
        result->high = 0;
        return;
    }

    uint64_t ticks = ((uint64_t)now.tv_sec + 11644473600ULL) * 10000000ULL + (uint64_t)now.tv_nsec / 100;

    result->low = (uint32_t)ticks;
    result->high = (uint32_t)(ticks >> 32);
}

static void PE_MS_ABI GetSystemTimePreciseAsFileTime(struct win_filetime *result)
{
    GetSystemTimeAsFileTime(result);
}

static uint64_t PE_MS_ABI GetTickCount64(void)
{
    struct timespec elapsed;
    clockid_t clock_id = CLOCK_MONOTONIC;

#ifdef CLOCK_BOOTTIME
    clock_id = CLOCK_BOOTTIME;
#endif

    if (clock_gettime(clock_id, &elapsed) != 0)
        PATCH_RETURN_ERROR(0);

    return (uint64_t)elapsed.tv_sec * 1000 + (uint64_t)elapsed.tv_nsec / 1000000;
}
static void get_systemtime(struct win_systemtime *out, int local)
{
    struct timespec ts;
    struct tm t;
    if (!out)
        return;
    if (clock_gettime(CLOCK_REALTIME, &ts) || !(local ? localtime_r(&ts.tv_sec, &t) : gmtime_r(&ts.tv_sec, &t))) {
        memset(out, 0, sizeof(*out));
        return;
    }
    fill_systemtime(out, &t, (unsigned)(ts.tv_nsec / 1000000));
}
static void PE_MS_ABI GetSystemTime(struct win_systemtime *out)
{
    get_systemtime(out, 0);
}
static void PE_MS_ABI GetLocalTime(struct win_systemtime *out)
{
    get_systemtime(out, 1);
}
struct win_memory_status {
    uint32_t length, load;
    uint64_t total_phys, avail_phys, total_pagefile, avail_pagefile, total_virtual, avail_virtual, avail_extended_virtual;
};
_Static_assert(sizeof(struct win_memory_status) == 64, "MEMORYSTATUSEX ABI");
static int32_t PE_MS_ABI GlobalMemoryStatusEx(struct win_memory_status *out)
{
    if (!out || out->length != sizeof(*out)) {
        SetLastError(87);
        return 0;
    }
    struct sysinfo info;
    if (sysinfo(&info)) {
        SetLastError(win32_from_errno(errno));
        return 0;
    }
    uint64_t total = (uint64_t)info.totalram * info.mem_unit;
    uint64_t avail = ((uint64_t)info.freeram + info.bufferram) * info.mem_unit;
    /* Host MemAvailable includes reclaimable cache; no guest commit accounting. */
    FILE *fp = fopen("/proc/meminfo", "r");
    if (fp) {
        char line[256];
        unsigned long long kb;
        while (fgets(line, sizeof(line), fp))
            if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
                avail = kb * 1024;
                break;
            }
        fclose(fp);
    }
    if (avail > total)
        avail = total;
    *out = (struct win_memory_status){.length = sizeof(*out), .load = total ? (uint32_t)((total - avail) * 100 / total) : 0, .total_phys = total, .avail_phys = avail, .total_pagefile = total + (uint64_t)info.totalswap * info.mem_unit, .avail_pagefile = avail + (uint64_t)info.freeswap * info.mem_unit, .total_virtual = UINT64_C(1) << 47, .avail_virtual = UINT64_C(1) << 47};
    return 1;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-1-0.dll", "GetLogicalProcessorInformation", GetLogicalProcessorInformation, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-1-0.dll", "GetSystemTimeAsFileTime", GetSystemTimeAsFileTime, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-2-0.dll", "GetSystemTimePreciseAsFileTime", GetSystemTimePreciseAsFileTime, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-1-0.dll", "GetTickCount64", GetTickCount64, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-1-0.dll", "GetSystemTime", GetSystemTime, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-1-0.dll", "GetLocalTime", GetLocalTime, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-1-0.dll", "GlobalMemoryStatusEx", GlobalMemoryStatusEx, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
