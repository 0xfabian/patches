#include <stdint.h>

#include <iat_patch.h>

typedef void(PE_MS_ABI *invalid_parameter_handler)(const uint16_t *expression, const uint16_t *function, const uint16_t *file, uint32_t line, uintptr_t reserved);
typedef void(PE_MS_ABI *purecall_handler)(void);

static invalid_parameter_handler current_invalid_parameter_handler;
static purecall_handler current_purecall_handler;

static invalid_parameter_handler PE_MS_ABI set_invalid_parameter_handler(invalid_parameter_handler handler)
{
    invalid_parameter_handler previous = current_invalid_parameter_handler;
    current_invalid_parameter_handler = handler;

    return previous;
}

static purecall_handler PE_MS_ABI set_purecall_handler(purecall_handler handler)
{
    purecall_handler previous = current_purecall_handler;
    current_purecall_handler = handler;

    return previous;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_set_invalid_parameter_handler", set_invalid_parameter_handler, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "_set_purecall_handler", set_purecall_handler, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
