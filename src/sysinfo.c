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
#include "game_path.h"
#include "patch_diagnostics.h"

struct win_filetime {
    uint32_t low;
    uint32_t high;
};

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

static _Thread_local uint32_t win32_last_error;

_Static_assert(sizeof(struct win_system_logical_processor_information) == 32, "Windows x64 processor topology records must be 32 bytes");

static __attribute__((sysv_abi, noipa)) void host_set_last_error(uint32_t error_code)
{
    win32_last_error = error_code;
}

static __attribute__((sysv_abi, noipa)) uint32_t host_get_last_error(void)
{
    return win32_last_error;
}

__attribute__((visibility("default")))
void PE_MS_ABI SetLastError(uint32_t error_code)
{
    host_set_last_error(error_code);
}

__attribute__((visibility("default")))
uint32_t PE_MS_ABI GetLastError(void)
{
    return host_get_last_error();
}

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
        'e', 'n', '-', 'U', 'S', 0
    };

    const int32_t length = sizeof(locale) / sizeof(locale[0]);

    if (!buffer || count < length)
        PATCH_RETURN_ERROR(0);

    memcpy(buffer, locale, sizeof(locale));

    log_dbg("GetUserDefaultLocaleName: en-US");

    return length;
}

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

/*
 * Resolve guest install paths beneath the HDD root. openat2 keeps symlinks
 * and parent components from escaping that root during the lookup.
 */
static uint32_t PE_MS_ABI GetFileAttributesW(const uint16_t *path)
{
    struct stat info;
    int fd = open_game_path(path, O_PATH, 0);
    if (fd < 0) {
        SetLastError(errno == ENOENT ? 2 : 5);
        return UINT32_MAX;
    }

    int result = fstat(fd, &info);
    close(fd);
    if (result < 0) {
        SetLastError(5);
        return UINT32_MAX;
    }

    return S_ISDIR(info.st_mode) ? 0x10 : 0x80;
}

static uint32_t PE_MS_ABI LocaleNameToLCID(
    const uint16_t *name,
    uint32_t flags)
{
    (void)flags;

    static const uint16_t en_us[] = {
        'e', 'n', '-', 'U', 'S', 0
    };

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
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileAttributesW", GetFileAttributesW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-string-l1-1-0.dll", "MultiByteToWideChar", MultiByteToWideChar, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-errorhandling-l1-1-0.dll", "GetLastError", GetLastError, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-errorhandling-l1-1-0.dll", "SetLastError", SetLastError, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-1-0.dll", "GetLogicalProcessorInformation", GetLogicalProcessorInformation, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-1-0.dll", "GetSystemTimeAsFileTime", GetSystemTimeAsFileTime, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-2-0.dll", "GetSystemTimePreciseAsFileTime", GetSystemTimePreciseAsFileTime, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-localization-l1-2-3.dll", "GetUserDefaultGeoName", GetUserDefaultGeoName, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-sysinfo-l1-1-0.dll", "GetTickCount64", GetTickCount64, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-localization-l1-2-0.dll", "GetUserDefaultLocaleName", GetUserDefaultLocaleName, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-localization-l1-2-0.dll", "LocaleNameToLCID", LocaleNameToLCID, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
