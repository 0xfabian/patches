#ifndef RAGE_MESH_DEBUG_H
#define RAGE_MESH_DEBUG_H

/* RAGE geometry frontend. Layouts below follow the mesh shader ISA, not
 * the native preview's vertex-buffer representation. The caller still owns
 * guest descriptor discovery and validation of GPU memory ranges. */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define RAGE_DEBUG_MAX_MESHLETS 0x1ffffu
#define RAGE_MESHLET_MAX_ITEMS 128u
/* Largest resident table addressable by a 17-bit offset and 7-bit count.
 * Used as a discovery/read budget; the pure decoder accepts padded views. */
#define RAGE_MESHLET_MAX_TABLE_ITEMS (0x1ffffu + RAGE_MESHLET_MAX_ITEMS)
#define RAGE_DEBUG_MAX_TOPOLOGY (12u + RAGE_DEBUG_MAX_MESHLETS * 16u + \
                                 RAGE_MESHLET_MAX_TABLE_ITEMS * 6u)

struct rage_debug_mesh {
    uint32_t *indices;
    float *positions;
    uint32_t index_count, vertex_count;
};

static inline uint32_t rage_debug_u32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint16_t rage_debug_u16(const void *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline float rage_debug_f32(const void *p)
{
    float v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void rage_debug_mesh_free(struct rage_debug_mesh *mesh)
{
    free(mesh->indices);
    free(mesh->positions);
    memset(mesh, 0, sizeof(*mesh));
}

struct rage_debug_topology_layout {
    uint32_t meshlets, triangles, remaps;
    size_t triangle_offset, remap_offset, bytes;
};

/* The caller may provide only the 12-byte header here: view_bytes is the
 * declared extent of the backing resource, not the size of the header. */
static inline bool rage_debug_topology_layout(const void *header, size_t view_bytes,
                                               struct rage_debug_topology_layout *out)
{
    if (!header || !out || view_bytes < 12u)
        return false;
    const unsigned char *p = header;
    uint32_t nm = rage_debug_u32(p) & RAGE_DEBUG_MAX_MESHLETS;
    uint32_t nt = rage_debug_u32(p + 4), nr = rage_debug_u32(p + 8);
    if (!nm || !nt || !nr)
        return false;
    uint64_t tri = 12u + (uint64_t)nm * 16u;
    uint64_t remap = tri + (uint64_t)nt * 4u;
    uint64_t end = remap + (uint64_t)nr * 2u;
    if (end > view_bytes || end > SIZE_MAX)
        return false;
    *out = (struct rage_debug_topology_layout){nm, nt, nr,
        (size_t)tri, (size_t)remap, (size_t)end};
    return true;
}

struct rage_debug_meshlet {
    uint32_t vertices, triangles, vertex_offset, triangle_offset;
};

/* ISA example: 015a9df7b4d779ee, 0x015c..0x01bc. The high
 * offset bits are in the count word, not the packed offset word. */
static inline bool rage_debug_meshlet(const unsigned char *data,
                                       const struct rage_debug_topology_layout *layout,
                                       uint32_t id, struct rage_debug_meshlet *out)
{
    if (id >= layout->meshlets)
        return false;
    const unsigned char *p = data + 12u + (size_t)id * 16u;
    uint32_t counts = rage_debug_u32(p), offsets = rage_debug_u32(p + 4);
    struct rage_debug_meshlet m = {
        (counts & 127u) + 1u,
        ((counts >> 7) & 127u) + 1u,
        (offsets & 0xffffu) | ((counts & 0x4000u) << 2),
        (offsets >> 16) | ((counts & 0x8000u) << 1)
    };
    if (m.vertex_offset > layout->remaps || m.vertices > layout->remaps - m.vertex_offset ||
        m.triangle_offset > layout->triangles || m.triangles > layout->triangles - m.triangle_offset)
        return false;
    *out = m;
    return true;
}

/* Root constant used by the direct/selected meshlet branches (e.g.
 * 17a212bf5996844e, 0x0098..0x0128). Selection entries are low 16 bits
 * of the typed X-component load, not triangle IDs. */
static inline bool rage_debug_meshlet_remapped(uint32_t control)
{
    return (control & 0x10000000u) != 0;
}

static inline uint32_t rage_debug_meshlet_selection_descriptor(uint32_t control)
{
    return control & 0x3ffu;
}

static inline uint32_t rage_debug_meshlet_selection_first(uint32_t control)
{
    return (control >> 6) & 0x1ffff0u;
}

static inline uint32_t rage_debug_meshlet_id(const uint16_t *selection,
                                             uint32_t group, uint32_t count)
{
    /* The direct ISA multiplies the group ID by (group < meshlet_count). */
    return selection ? selection[group] : group < count ? group : 0u;
}

/* Expand precisely the selected meshlets in dispatch order. A NULL selection
 * denotes the direct path. The full resident preview passes groups=meshlets.
 * Do not assume cumulative offsets, or use triangle bits 21..31 as IDs.
 * Those bits are not consumed by the ordinary primitive export path. */
static inline bool rage_debug_topology_selected(const void *data, size_t size,
                                                 uint32_t groups, const uint16_t *selection,
                                                 struct rage_debug_mesh *mesh)
{
    struct rage_debug_topology_layout layout;
    if (!mesh || !groups || !rage_debug_topology_layout(data, size, &layout))
        return false;
    const unsigned char *p = data;
    uint64_t count = 0;
    for (uint32_t group = 0; group < groups; ++group) {
        struct rage_debug_meshlet m;
        uint32_t id = rage_debug_meshlet_id(selection, group, layout.meshlets);
        if (!rage_debug_meshlet(p, &layout, id, &m))
            return false;
        count += (uint64_t)m.triangles * 3u;
        if (count > UINT32_MAX || count > SIZE_MAX / sizeof(uint32_t))
            return false;
    }
    uint32_t *indices = malloc((size_t)count * sizeof(*indices));
    if (!indices)
        return false;
    uint32_t at = 0, max_index = 0;
    for (uint32_t group = 0; group < groups; ++group) {
        struct rage_debug_meshlet m;
        uint32_t id = rage_debug_meshlet_id(selection, group, layout.meshlets);
        if (!rage_debug_meshlet(p, &layout, id, &m)) {
            free(indices);
            return false;
        }
        uint32_t remap[RAGE_MESHLET_MAX_ITEMS];
        for (uint32_t k = 0; k < m.vertices; ++k) {
            remap[k] = rage_debug_u16(p + layout.remap_offset +
                                      ((size_t)m.vertex_offset + k) * 2u);
            if (remap[k] > max_index)
                max_index = remap[k];
        }
        for (uint32_t k = 0; k < m.triangles; ++k) {
            uint32_t word = rage_debug_u32(p + layout.triangle_offset +
                                           ((size_t)m.triangle_offset + k) * 4u);
            for (unsigned lane = 0; lane < 3; ++lane) {
                uint32_t index = (word >> (lane * 7u)) & 127u;
                /* Original primitive export clamps each local index to vc-1. */
                if (index >= m.vertices)
                    index = m.vertices - 1u;
                indices[at++] = remap[index];
            }
        }
    }
    mesh->indices = indices;
    mesh->index_count = at;
    mesh->vertex_count = max_index + 1u;
    return true;
}

static inline bool rage_debug_topology(const void *data, size_t size, uint32_t groups,
                                       struct rage_debug_mesh *mesh)
{
    return rage_debug_topology_selected(data, size, groups, NULL, mesh);
}

/* All ordinary vertex streams share these fields (ISA 0x024c..0x026c
 * in 015a9df7b4d779ee). Bit 9 is the LOW OFFSET BIT. */
struct rage_debug_vertex_stream {
    uint32_t format, stride, offset;
};

static inline struct rage_debug_vertex_stream rage_debug_stream(uint32_t descriptor)
{
    return (struct rage_debug_vertex_stream){descriptor & 15u,
        (descriptor >> 3u) & 60u, (descriptor >> 9u) * 4u};
}

/* The original mesh shader reads a packed orientation DWORD from stream 2
 * (header + 8), independently of the position quantization axis. Its high
 * bit selects the 8-bit or 10-bit octahedral representation. Format 1 is
 * the verified packed orientation stream in captured scene geometry. */
static inline bool rage_debug_normal_layout(const unsigned char *header,
    size_t header_bytes, uint32_t count, uint64_t extent,
    struct rage_debug_vertex_stream *stream, size_t *bytes)
{
    if (!header || header_bytes < 12u || !count || !stream || !bytes)
        return false;
    struct rage_debug_vertex_stream s = rage_debug_stream(rage_debug_u32(header + 8u));
    if (s.format != 1u || s.stride < 4u || s.offset < header_bytes)
        return false;
    uint64_t n = (uint64_t)(count - 1u) * s.stride + 4u;
    if (n > SIZE_MAX || s.offset > extent || n > extent - s.offset)
        return false;
    *stream = s;
    *bytes = (size_t)n;
    return true;
}

struct rage_debug_position_layout {
    uint32_t offset, stride, format, axis, element_bytes;
    float bias[3], scale[3];
};

static inline bool rage_debug_position_layout(const unsigned char *header, size_t bytes,
                                              uint32_t count,
                                              struct rage_debug_position_layout *layout)
{
    if (!header || !layout || bytes < 96u || !count || count > 65536u)
        return false;
    struct rage_debug_vertex_stream stream = rage_debug_stream(rage_debug_u32(header));
    uint32_t elem = stream.format == 2u ? 8u : stream.format == 3u ? 12u : 0u;
    if (!elem || stream.stride < elem || stream.offset < (elem == 8u ? 128u : 96u))
        return false;
    *layout = (struct rage_debug_position_layout){.offset = stream.offset,
        .stride = stream.stride, .format = stream.format, .element_bytes = elem};
    /* Other streams are not independent allocation bounds: they may be
     * interleaved or point elsewhere. The caller validates the actual read. */
    if (elem == 8u) {
        if (bytes < 128u)
            return false;
        uint32_t axis = rage_debug_u32(header + 0x6c);
        layout->axis = axis < 2u ? axis : 2u;
        for (unsigned j = 0; j < 3; ++j) {
            layout->bias[j] = rage_debug_f32(header + 0x60 + j * 4u);
            layout->scale[j] = rage_debug_f32(header + 0x70 + j * 4u);
            if (!isfinite(layout->bias[j]) || !isfinite(layout->scale[j]))
                return false;
        }
    }
    return true;
}

/* The original compare/select sequence maps axis 0 to ZYX, 1 to YZX,
 * and every other selector to XYZ. No runtime experimental permutation. */
static inline const unsigned char *rage_debug_axis_permutation(unsigned axis)
{
    static const unsigned char permutations[3][3] = {
        {2, 1, 0}, {1, 2, 0}, {0, 1, 2}
    };
    return permutations[axis < 2u ? axis : 2u];
}

/* Only read through the last position element, not its trailing padding. */
static inline size_t rage_debug_position_bytes(const struct rage_debug_position_layout *layout,
                                                uint32_t count)
{
    if (!count || !layout->element_bytes || layout->stride < layout->element_bytes ||
        (size_t)(count - 1u) > (SIZE_MAX - layout->element_bytes) / layout->stride)
        return 0;
    return (size_t)(count - 1u) * layout->stride + layout->element_bytes;
}

/* The preview SSBO expects dense packed positions. Strip any intervening
 * attributes/padding in-place after reading the original strided stream. */
static inline void rage_debug_compact_positions(unsigned char *data, uint32_t count,
                                                 const struct rage_debug_position_layout *layout)
{
    if (layout->stride == layout->element_bytes)
        return;
    for (uint32_t i = 0; i < count; ++i)
        memmove(data + (size_t)i * layout->element_bytes,
                data + (size_t)i * layout->stride, layout->element_bytes);
}

static inline bool rage_debug_positions(const void *data, size_t bytes,
                                         const struct rage_debug_position_layout *layout,
                                         struct rage_debug_mesh *mesh)
{
    size_t required = rage_debug_position_bytes(layout, mesh->vertex_count);
    if (!data || !required || bytes < required || mesh->vertex_count > 65536u)
        return false;
    const unsigned char *permutation = rage_debug_axis_permutation(layout->axis);
    float *positions = malloc((size_t)mesh->vertex_count * 3u * sizeof(float));
    if (!positions)
        return false;
    const unsigned char *p = data;
    for (uint32_t i = 0; i < mesh->vertex_count; ++i) {
        float *out = positions + i * 3u;
        const unsigned char *v = p + (size_t)i * layout->stride;
        if (layout->format == 3u) {
            memcpy(out, v, 3u * sizeof(float));
        } else if (layout->format == 2u) {
            uint32_t lo = rage_debug_u32(v), hi = rage_debug_u32(v + 4);
            uint32_t q[3] = {lo >> 8u, (lo & 255u) | ((hi & 65535u) << 8u), hi >> 16u};
            float d[3];
            for (unsigned j = 0; j < 3; ++j)
                d[j] = layout->bias[j] + layout->scale[j] * (float)q[j];
            for (unsigned j = 0; j < 3; ++j)
                out[j] = d[permutation[j]];
        } else {
            free(positions);
            return false;
        }
        /* Do not discard the entire draw because one vertex is nonfinite.
         * replacement.vert handles invalid positions per vertex. */
    }
    mesh->positions = positions;
    return true;
}
#endif
