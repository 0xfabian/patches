#ifndef D3D12_XS_INTERNAL_DEBUG_TYPES_H
#define D3D12_XS_INTERNAL_DEBUG_TYPES_H

/* Optional capture and geometry-preview data. */
#include "internal/objects.h"
#include "internal/vulkan/types.h"

/* Atomic recording counters; one snapshot per successful host present. */
enum hud_reject_kind {
    HUD_R_LAYOUT,
    HUD_R_TOPOLOGY_HEADER,
    HUD_R_PARAMS,
    HUD_R_MODEL,
    HUD_R_CAMERA,
    HUD_R_TOPOLOGY_DATA,
    HUD_R_TOPOLOGY_ALLOC,
    HUD_R_HEADER_READ,
    HUD_R_FORMAT,
    HUD_R_AXIS,
    HUD_R_POSITION_LAYOUT,
    HUD_R_POSITION_READ,
    HUD_R_POSITION_DECODE,
    HUD_R_DEGENERATE,
    HUD_R_TARGET,
    HUD_R_UPLOAD,
    HUD_R_DRAW,
    HUD_R_COUNT
};

enum hud_filter_kind { HUD_F_PASS,
                       HUD_F_VIEW,
                       HUD_F_ROOT,
                       HUD_F_GROUPS,
                       HUD_F_STATE,
                       HUD_F_INDIRECT,
                       HUD_F_COUNT };

/* Pass buckets: 0..8 color targets, depth yes/no, viewport class:
 * 2560x1440, 2048x2048, other, or absent. Separate direct/indirect. */
#define HUD_PASS_COUNT (9u * 2u * 4u)

#define HUD_FORMAT_COUNT 1024u

struct hud_sample {
    uint64_t mesh, indirect, candidates, rejected, indirect_recorded;
    uint64_t reasons[HUD_R_COUNT], filters[HUD_F_COUNT];
    uint64_t passes[2][HUD_PASS_COUNT];
    uint64_t formats[HUD_FORMAT_COUNT], bad_formats[HUD_FORMAT_COUNT];
};

struct shader_dump_buffer_view {
    uint64_t base;
    uint64_t span;
    uint32_t count;
    uint32_t stride;
    uint32_t format;
    const char *profile;
};

/* Experimental live geometry preview. Direct and unculled indirect meshlets. The
 * original G-buffer is untouched; use the existing native upload and draw path. */
struct geometry_debug_binding {
    uint64_t va;
    size_t bytes;
    uint32_t encoding, stride, count;
};

/* The captured Xbox compact tables may contain more entries than the RTS0
 * table declares. For the diagnostic fallback, bound a short scan by the
 * backing heap and any subsequent bound root table. This is a heuristic,
 * not a general Xbox root-signature parser. */
#define GEOMETRY_DEBUG_SCAN_SLOTS 16u

struct skin_job {
    struct xbox_device *dev;
    uint64_t hash, vertex, remap, matrices;
    uint32_t allocation, palette[2], remap_base, count, input_bytes;
    uint32_t matrix_count, remap_count, stream[7], influences;
    uint32_t bone_bias; /* Family B: float-to-uint job word at 0x74 */
    /* aa20 root-1 descriptors captured with the dispatch. Control and
     * payload bytes are read in queue submission order, not at recording. */
    struct geometry_debug_binding face_control, face_delta, face_pose[2];
    bool face_control_known;
};

struct skin_draw_key {
    uint64_t descriptor;
    uint32_t allocation, palette[2], remap[2];
};

struct skin_action {
    struct skin_action *next;
    bool producer;
    struct skin_job job;
    uint64_t model_va;
    unsigned key_count;
    struct skin_draw_key keys[GEOMETRY_DEBUG_SCAN_SLOTS];
    struct vulkan_upload_slice output, indirect;
    VkDrawIndexedIndirectCommand draw;
    uint64_t triangles;
};

#endif
