#ifndef D3D12_XS_ROOT_SIGNATURE_H
#define D3D12_XS_ROOT_SIGNATURE_H

#include "internal/types.h"

/* Internal entry points owned by root_signature.c. */
D3D12_INTERNAL int32_t PE_MS_ABI serialize_versioned_root_signature(const struct rs_guest_desc *d, struct rs_blob **out, struct rs_blob **diagnostic);
D3D12_INTERNAL uint32_t blob_word(const uint8_t *bytes);
D3D12_INTERNAL int32_t PE_MS_ABI device_create_root_signature(struct xbox_device *device,
                                                              uint32_t mask,
                                                              const uint8_t *bytes,
                                                              size_t size,
                                                              const uint8_t *iid,
                                                              void **out);

#endif
