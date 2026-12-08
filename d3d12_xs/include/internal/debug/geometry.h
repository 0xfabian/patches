#ifndef D3D12_XS_DEBUG_GEOMETRY_H
#define D3D12_XS_DEBUG_GEOMETRY_H

#include "internal/types.h"

/* Internal entry points owned by debug/geometry.c. */
D3D12_INTERNAL unsigned geometry_debug_mode(void);
extern D3D12_INTERNAL pthread_mutex_t geometry_target_lock;
extern D3D12_INTERNAL pthread_mutex_t geometry_submit_lock;
extern D3D12_INTERNAL struct vulkan_image_backing *geometry_color;
extern D3D12_INTERNAL struct vulkan_image_backing *geometry_depth;
extern D3D12_INTERNAL uint64_t geometry_submitted_draws;
extern D3D12_INTERNAL uint64_t geometry_submitted_triangles;
extern D3D12_INTERNAL uint64_t geometry_scene_epoch;
D3D12_INTERNAL bool geometry_debug_read_binding(struct xbox_device *dev, uint64_t table,
                                        unsigned slot, struct geometry_debug_binding *out);
/* Optional source orientation stream. Return false without rejecting geometry. */
D3D12_INTERNAL bool geometry_debug_read_normals(struct xbox_device *dev,
    uint64_t vertex, const unsigned char *header, size_t header_bytes,
    uint32_t count, uint64_t extent, void *packed);
D3D12_INTERNAL void geo_clear_cache(void);
D3D12_INTERNAL void command_list_record_debug_mesh(struct xbox_command_list *list,
                                            uint32_t x, uint32_t y, uint32_t z, bool indirect);

#endif
