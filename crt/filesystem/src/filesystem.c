#include <iat_patch.h>
#include "game_file.h"

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-filesystem-l1-1-0.dll", "_wstat64", crt_wstat64, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
