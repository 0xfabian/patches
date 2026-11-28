#include <stdint.h>
#include <string.h>

#include <iat_patch.h>

struct windows_slist_header {
    uint64_t alignment;
    uint64_t region;
};

static void PE_MS_ABI InitializeSListHead(struct windows_slist_header *list_head)
{
    memset(list_head, 0, sizeof(*list_head));
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-interlocked-l1-1-0.dll", "InitializeSListHead", InitializeSListHead, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
