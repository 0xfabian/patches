#include <stddef.h>
#include <stdlib.h>

#include <iat_patch.h>

static void *PE_MS_ABI runtime_calloc(size_t count, size_t size)
{
    return calloc(count, size);
}

static void PE_MS_ABI runtime_free(void *allocation)
{
    free(allocation);
}

static void *PE_MS_ABI runtime_malloc(size_t size)
{
    return malloc(size);
}

static void *PE_MS_ABI runtime_realloc(void *allocation, size_t size)
{
    return realloc(allocation, size);
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-heap-l1-1-0.dll", "calloc", runtime_calloc, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-heap-l1-1-0.dll", "free", runtime_free, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-heap-l1-1-0.dll", "malloc", runtime_malloc, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-heap-l1-1-0.dll", "realloc", runtime_realloc, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
