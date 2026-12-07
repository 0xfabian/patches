#ifndef D3D12_XS_DEBUG_SHADER_DUMP_H
#define D3D12_XS_DEBUG_SHADER_DUMP_H

#include "internal/types.h"

/* Internal entry points owned by debug/shader_dump.c. */
D3D12_INTERNAL uint64_t shader_blob_hash(const void *data, size_t size);
D3D12_INTERNAL bool shader_dump_active(void);
D3D12_INTERNAL void
shader_dump_blob(FILE *meta, const char *dir, const char *name, const void *data, size_t size);
D3D12_INTERNAL FILE *
shader_dump_begin(char dir[256], const char *kind, const void *object, const void *caller);
D3D12_INTERNAL void shader_dump_root(FILE *meta, const char *dir, const struct xbox_root_signature *root);
D3D12_INTERNAL void
shader_dump_stream(const void *object, const void *caller, const void *stream, size_t size);
D3D12_INTERNAL void shader_dump_draw(const struct xbox_command_list *list,
                                     const void *caller,
                                     const char *kind,
                                     uint32_t count,
                                     uint32_t instances,
                                     uint32_t first,
                                     int32_t base,
                                     uint32_t first_instance);
D3D12_INTERNAL bool shader_dump_gfx10_buffer_view(const uint8_t *data,
                                                  size_t size,
                                                  struct shader_dump_buffer_view *view);
D3D12_INTERNAL bool shader_dump_mesh_root_table_span(const struct xbox_root_signature *signature,
                                                     unsigned root_index,
                                                     uint64_t *descriptor_end);
D3D12_INTERNAL void shader_dump_mesh_dispatch(const struct xbox_command_list *list,
                                              const void *caller,
                                              uint32_t x,
                                              uint32_t y,
                                              uint32_t z);

#endif
