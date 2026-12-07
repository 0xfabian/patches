#ifndef D3D12_XS_TRANSLATION_COPY_H
#define D3D12_XS_TRANSLATION_COPY_H

#include "internal/types.h"

/* Internal entry points owned by translation/copy.c. */
D3D12_INTERNAL bool list_copy_texture_resource(struct xbox_command_list *list,
                                               struct xbox_resource *destination,
                                               struct xbox_resource *source);
D3D12_INTERNAL void PE_MS_ABI list_copy_texture_region(struct xbox_command_list *list,
                                                       const struct xbox_texture_copy_location *destination, uint32_t dx, uint32_t dy, uint32_t dz,
                                                       const struct xbox_texture_copy_location *source, const struct xbox_texture_copy_box *box);

#endif
