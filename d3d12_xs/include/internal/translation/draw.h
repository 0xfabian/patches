#ifndef D3D12_XS_TRANSLATION_DRAW_H
#define D3D12_XS_TRANSLATION_DRAW_H

#include "internal/types.h"

/* Internal entry points owned by translation/draw.c. */
D3D12_INTERNAL void command_list_record_guest_clear_color(struct xbox_command_list *l,
                                                          uintptr_t handle,
                                                          const float *c,
                                                          uint32_t n,
                                                          const struct d3d12_rect *rects);
D3D12_INTERNAL void command_list_record_guest_clear_depth(struct xbox_command_list *l,
                                                          uintptr_t handle,
                                                          uint32_t flags,
                                                          float depth,
                                                          uint8_t stencil,
                                                          uint32_t n,
                                                          const struct d3d12_rect *rects);
D3D12_INTERNAL void command_list_record_guest_draw(struct xbox_command_list *list,
                                                   bool indexed,
                                                   uint32_t count,
                                                   uint32_t instances,
                                                   uint32_t first,
                                                   int32_t base,
                                                   uint32_t first_instance);

#endif
