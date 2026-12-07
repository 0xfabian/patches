#ifndef D3D12_XS_COM_H
#define D3D12_XS_COM_H

#include "internal/types.h"

/* Internal entry points owned by com.c. */
D3D12_INTERNAL bool iid_equal(const void *a, const void *b);
D3D12_INTERNAL void log_iid(const char *name, const uint8_t *iid);
D3D12_INTERNAL bool com_permissive(void);
D3D12_INTERNAL uintptr_t com_fallback_method(unsigned slot);
D3D12_INTERNAL uint32_t PE_MS_ABI com_add_ref(struct com_object *object);
D3D12_INTERNAL uint32_t PE_MS_ABI com_release(struct com_object *object);
D3D12_INTERNAL void com_set_method(struct com_object *object, size_t slot, iat_patch_target method);
D3D12_INTERNAL struct com_object *com_create_internal(size_t size,
                                                      const char *name,
                                                      const uint8_t iid[16],
                                                      struct com_object *parent,
                                                      bool pageable,
                                                      bool isolate);
D3D12_INTERNAL struct com_object *com_create(
    size_t size, const char *name, const uint8_t iid[16], struct com_object *parent, bool pageable);
D3D12_INTERNAL void com_log_created(const struct com_object *object);

#endif
