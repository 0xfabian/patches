#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <iat_patch.h>
#include <log.h>

/*
 * At 0x142479435 the caller allocates 24 bytes before invoking the
 * constructor. Treat its contents as opaque until a builder method needs
 * them. Build and query imports keep their individual discovery sentinels.
 */
struct xbox_bvh_builder {
    uint8_t opaque[24];
};

static struct xbox_bvh_builder *PE_MS_ABI xbox_bvh_construct(struct xbox_bvh_builder *self, void *device, bool option)
{
    memset(self, 0, sizeof(*self));
    log_dbg("XboxBvhBuilder discovery constructor: object %p, device %p, option %u", (void *)self, device, (unsigned)option);
    return self;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("XboxBvhBuilder.dll", "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z", xbox_bvh_construct, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
