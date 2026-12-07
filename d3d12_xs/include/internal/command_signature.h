#ifndef D3D12_XS_COMMAND_SIGNATURE_H
#define D3D12_XS_COMMAND_SIGNATURE_H

#include "internal/types.h"

/* Internal entry points owned by command_signature.c. */
D3D12_INTERNAL int32_t PE_MS_ABI device_create_command_signature(struct xbox_device *device,
                                                                 const struct command_signature_desc *desc,
                                                                 void *root_signature,
                                                                 const uint8_t *iid,
                                                                 void **out);

#endif
