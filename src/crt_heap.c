#include <stddef.h>
#include <stdlib.h>

#include <iat_patch.h>
#include "patch_diagnostics.h"

static void *PE_MS_ABI runtime_calloc(size_t count, size_t size)
{
    void *result = calloc(count, size);
    if (!result && count && size)
        PATCH_LOG(err, "calloc: caller=%p count=%zu size=%zu errno=%d", __builtin_return_address(0), count, size, errno);
    return result;
}

static void PE_MS_ABI runtime_free(void *allocation)
{
    free(allocation);
}

static void *PE_MS_ABI runtime_malloc(size_t size)
{
    void *result = malloc(size);
    if (!result && size)
        PATCH_LOG(err, "malloc: caller=%p size=%zu errno=%d", __builtin_return_address(0), size, errno);
    return result;
}

static void *PE_MS_ABI runtime_realloc(void *allocation, size_t size)
{
    void *result = realloc(allocation, size);
    if (!result && size)
        PATCH_LOG(err, "realloc: caller=%p size=%zu errno=%d", __builtin_return_address(0), size, errno);
    return result;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-heap-l1-1-0.dll", "calloc", runtime_calloc, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-heap-l1-1-0.dll", "free", runtime_free, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-heap-l1-1-0.dll", "malloc", runtime_malloc, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-heap-l1-1-0.dll", "realloc", runtime_realloc, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
