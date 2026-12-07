#include <iat_patch.h>
#include "virtual_memory.h"

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-memory-l1-1-0.dll", "VirtualAlloc", VirtualAlloc, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-memory-l1-1-0.dll", "VirtualFree", VirtualFree, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
