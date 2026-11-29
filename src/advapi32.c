#include <stddef.h>
#include <stdint.h>

#include <iat_patch.h>
#include "patch_diagnostics.h"

static int32_t PE_MS_ABI RegOpenKeyW(void *key, const uint16_t *sub_key, void **result)
{
    (void)key;
    (void)sub_key;

    if (result != NULL)
        *result = NULL;

    PATCH_RETURN_WARN(2); /* registry unavailable in this backend */
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("ADVAPI32.dll", "RegOpenKeyW", RegOpenKeyW, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
