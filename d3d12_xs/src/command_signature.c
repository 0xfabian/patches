#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/command_signature.h"

/* These single-operation signatures need no root parameters. Their descriptors
 * live on the guest stack, so retain the semantic fields in the COM object. */
int32_t PE_MS_ABI device_create_command_signature(struct xbox_device *device,
                                                  const struct command_signature_desc *desc,
                                                  void *root_signature,
                                                  const uint8_t *iid,
                                                  void **out)
{
    static const uint8_t signature_iid[] = {
        0x7c,
        0x79,
        0x6a,
        0xc3,
        0x80,
        0xec,
        0x0a,
        0x4f,
        0x89,
        0x85,
        0xa7,
        0xb2,
        0x47,
        0x50,
        0x82,
        0xd1,
    };

    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (iid == NULL || desc == NULL || desc->arguments == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, signature_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if (desc->argument_count != 1 || root_signature != NULL || desc->node_mask > 1)
        PATCH_RETURN_ERROR(E_NOTIMPL);

    uint32_t type = desc->arguments[0].type;

    uint32_t minimum;
    switch (type) {
    case 0:
        minimum = 16;
        break; /* Draw */
    case 1:
        minimum = 20;
        break; /* DrawIndexed */
    case 2:
    case 10:
        minimum = 12;
        break; /* Dispatch or DispatchMesh */
    case 105:
        /* Observed console descriptor. Preserve the opaque union for a
         * future ExecuteIndirect backend; only its 12-byte form is known. */
        minimum = desc->byte_stride == 12 ? 12 : 0;
        break;
    default:
        minimum = 0;
        break;
    }

    if (minimum == 0 || desc->byte_stride < minimum || (desc->byte_stride & 3) != 0) {
        log_err("Unsupported indirect command: type %u, stride %u", type, desc->byte_stride);
        return E_NOTIMPL;
    }

    struct xbox_command_signature *signature = (struct xbox_command_signature *)com_create(
        sizeof(*signature), "CommandSignature", iid, &device->base, true);

    if (signature == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    signature->byte_stride = desc->byte_stride;
    signature->argument = desc->arguments[0];
    *out = signature;
    log_info("CreateCommandSignature: argument type %u, stride %u", type, desc->byte_stride);
    return S_OK;
}
