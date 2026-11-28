#include <stdint.h>
#include <time.h>

#include <iat_patch.h>

static int64_t PE_MS_ABI runtime_time64(int64_t *result)
{
    int64_t current_time = (int64_t)time(NULL);

    if (result != NULL)
        *result = current_time;

    return current_time;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-time-l1-1-0.dll", "_time64", runtime_time64, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
