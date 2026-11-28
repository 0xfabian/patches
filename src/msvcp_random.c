#define _GNU_SOURCE

#include <errno.h>
#include <stdint.h>
#include <sys/random.h>

#include <iat_patch.h>

static uint32_t PE_MS_ABI runtime_random_device(void)
{
    uint32_t value = 0;
    size_t received = 0;

    while (received < sizeof(value)) {
        ssize_t result = getrandom((uint8_t *)&value + received, sizeof(value) - received, 0);

        if (result < 0 && errno == EINTR)
            continue;

        if (result <= 0)
            return 0;

        received += (size_t)result;
    }

    return value;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("MSVCP140.dll", "?_Random_device@std@@YAIXZ", runtime_random_device, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
