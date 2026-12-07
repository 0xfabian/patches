#include <stdint.h>
#include <stdatomic.h>
#include <stddef.h>

#include <iat_patch.h>

typedef int32_t(PE_MS_ABI *top_level_exception_filter_fn)(void *exception_pointers);

static _Atomic(top_level_exception_filter_fn) top_level_exception_filter;

static void *PE_MS_ABI SetUnhandledExceptionFilter(top_level_exception_filter_fn filter)
{
    union {
        void *address;
        top_level_exception_filter_fn function;
    } previous = {.function = atomic_exchange(&top_level_exception_filter, filter)};

    return previous.address;
}

static int32_t PE_MS_ABI UnhandledExceptionFilter(void *exception_pointers)
{
    top_level_exception_filter_fn filter = atomic_load(&top_level_exception_filter);
    if (filter == NULL)
        return 0;

    return filter(exception_pointers);
}

#include "win32_error.h"

static _Thread_local uint32_t win32_last_error;
static __attribute__((sysv_abi, noipa)) void host_set_last_error(uint32_t error_code)
{
    win32_last_error = error_code;
}

static __attribute__((sysv_abi, noipa)) uint32_t host_get_last_error(void)
{
    return win32_last_error;
}

__attribute__((visibility("default"))) void PE_MS_ABI SetLastError(uint32_t error_code)
{
    host_set_last_error(error_code);
}

__attribute__((visibility("default")))
uint32_t PE_MS_ABI
GetLastError(void)
{
    return host_get_last_error();
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-errorhandling-l1-1-0.dll", "SetUnhandledExceptionFilter", SetUnhandledExceptionFilter, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-errorhandling-l1-1-0.dll", "UnhandledExceptionFilter", UnhandledExceptionFilter, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-errorhandling-l1-1-0.dll", "GetLastError", GetLastError, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-errorhandling-l1-1-0.dll", "SetLastError", SetLastError, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
