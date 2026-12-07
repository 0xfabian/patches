#ifndef D3D12_XS_TRANSLATION_TEXTURE_H
#define D3D12_XS_TRANSLATION_TEXTURE_H

#include "internal/types.h"

/* Internal entry points owned by translation/texture.c. */
D3D12_INTERNAL struct vulkan_sampled_image native_texture(struct vulkan_command_segment *r,
                                                          struct xbox_device *dev,
                                                          uint64_t table,
                                                          unsigned offset,
                                                          bool dynamic);
D3D12_INTERNAL struct vulkan_image_backing *
native_view_image(struct xbox_device *dev, uintptr_t handle, bool depth);

#endif
