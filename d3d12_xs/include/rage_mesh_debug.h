#ifndef RAGE_MESH_DEBUG_H
#define RAGE_MESH_DEBUG_H

/* Experimental RAGE meshlet/position decoding. No guest TLS or PE addresses.
 * These are observed format layouts, not a general mesh shader interpreter. */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define RAGE_DEBUG_MAX_TOPOLOGY (2u * 1024u * 1024u)
#define RAGE_DEBUG_MAX_MESHLETS 1024u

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

/* Require the layout independently validated on live dispatches: cumulative
 * meshlet offsets, three 7-bit local indices and an 11-bit meshlet ID. */
static inline bool rage_debug_topology(const void *data, size_t size, uint32_t groups,
                                       struct rage_debug_mesh *mesh)
{
    if (!data || size < 12 || size > RAGE_DEBUG_MAX_TOPOLOGY ||
        !groups || groups > RAGE_DEBUG_MAX_MESHLETS)
        return false;
    const unsigned char *p = data;
    uint32_t flags = rage_debug_u32(p), nm = flags & 0x7fffu;
    uint32_t nt = rage_debug_u32(p + 4), nr = rage_debug_u32(p + 8);
    if (!(flags & 0x80000000u) || nm != groups || !nt || !nr ||
        nt > nm * 128u || nr > nm * 128u)
        return false;
    size_t tri_off = 12u + (size_t)nm * 16u;
    size_t remap_off = tri_off + (size_t)nt * 4u;
    size_t required = remap_off + (size_t)nr * 2u;
    if (required > size)
        return false;
    uint32_t ti = 0, vi = 0, max_index = 0;
    for (uint32_t j = 0; j < nm; ++j) {
        uint32_t counts = rage_debug_u32(p + 12u + j * 16u);
        uint32_t offsets = rage_debug_u32(p + 16u + j * 16u);
        uint32_t tc = ((counts >> 7) & 127u) + 1u, vc = (counts & 127u) + 1u;
        if ((offsets >> 16) != ti || (offsets & 0xffffu) != vi ||
            tc > nt - ti || vc > nr - vi)
            return false;
        ti += tc;
        vi += vc;
    }
    if (ti != nt || vi != nr)
        return false;
    uint32_t *indices = malloc((size_t)nt * 3u * sizeof(*indices));
    if (!indices)
        return false;
    for (uint32_t j = 0; j < nt; ++j) {
        uint32_t word = rage_debug_u32(p + tri_off + j * 4u);
        uint32_t id = word >> 21;
        if (id >= nm)
            goto invalid;
        uint32_t counts = rage_debug_u32(p + 12u + id * 16u);
        uint32_t offsets = rage_debug_u32(p + 16u + id * 16u);
        uint32_t tc = ((counts >> 7) & 127u) + 1u, vc = (counts & 127u) + 1u;
        uint32_t start = offsets >> 16, base = offsets & 0xffffu;
        if (j < start || j - start >= tc)
            goto invalid;
        for (unsigned k = 0; k < 3; ++k) {
            uint32_t index = (word >> (k * 7u)) & 127u;
            if (index >= vc)
                goto invalid;
            uint32_t v = rage_debug_u16(p + remap_off + (base + index) * 2u);
            indices[j * 3u + k] = v;
            if (v > max_index)
                max_index = v;
        }
    }
    mesh->indices = indices;
    mesh->index_count = nt * 3u;
    mesh->vertex_count = max_index + 1u;
    return true;
invalid:
    free(indices);
    return false;
}

struct rage_debug_position_layout {
    uint32_t offset, stride, format, axis;
    unsigned permutation_config; /* One snapshot per decoded mesh. */
    float bias[3], scale[3];
};

static inline bool rage_debug_position_layout(const unsigned char *header, size_t bytes,
                                              uint32_t count,
                                              struct rage_debug_position_layout *layout)
{
    if (bytes < 96 || !count || count > 65536u)
        return false;
    uint32_t word = rage_debug_u32(header);
    layout->format = word & 0x3ffu;
    layout->offset = (word >> 10) * 8u;
    layout->stride = layout->format == 0x42u ? 8u : layout->format == 0x63u ? 12u
                                                                            : 0u;
    if (!layout->stride || layout->offset < (layout->format == 0x42u ? 128u : 96u) ||
        layout->offset > 16u * 1024u * 1024u)
        return false;
    uint64_t end = (uint64_t)layout->offset + (uint64_t)layout->stride * count;
    /* The next stream provides an independent upper bound on vertex reads. */
    for (unsigned i = 1; i < 23; ++i) {
        uint32_t desc = rage_debug_u32(header + i * 4u);
        uint32_t off = (desc >> 10) * 8u;
        if (desc && off > layout->offset && end > off)
            return false;
    }
    if (layout->format == 0x42u) {
        if (bytes < 128)
            return false;
        layout->axis = rage_debug_u32(header + 0x6c);
        /* Axis 2 is experimental: preserve the relative order of the two
         * 24-bit components and put the 16-bit component on Z. */
        if (layout->axis > 2u)
            return false;
        for (unsigned j = 0; j < 3; ++j) {
            layout->bias[j] = rage_debug_f32(header + 0x60 + j * 4u);
            layout->scale[j] = rage_debug_f32(header + 0x70 + j * 4u);
            if (!isfinite(layout->bias[j]) || !isfinite(layout->scale[j]) ||
                layout->scale[j] < 0.0f)
                return false;
        }
    }
    return true;
}

/* A bit per reduced-precision axis. Config 0 preserves the previous decoder. */
static inline const unsigned char *rage_debug_axis_permutation(unsigned axis, unsigned config)
{
    static const unsigned char permutations[3][2][3] = {
        {{2, 1, 0}, {2, 0, 1}},
        {{1, 2, 0}, {0, 2, 1}},
        {{1, 0, 2}, {0, 1, 2}}};
    return axis < 3u ? permutations[axis][(config >> axis) & 1u] : NULL;
}

static inline bool rage_debug_positions(const void *data, size_t bytes,
                                        const struct rage_debug_position_layout *layout,
                                        struct rage_debug_mesh *mesh)
{
    if (!data || !mesh->vertex_count ||
        bytes < (size_t)mesh->vertex_count * layout->stride)
        return false;
    const unsigned char *permutation = NULL;
    if (layout->format == 0x42u) {
        permutation = rage_debug_axis_permutation(layout->axis, layout->permutation_config);
        if (!permutation)
            return false;
    }
    float *positions = malloc((size_t)mesh->vertex_count * 3u * sizeof(float));
    if (!positions)
        return false;
    const unsigned char *p = data;
    for (uint32_t i = 0; i < mesh->vertex_count; ++i) {
        float *out = positions + i * 3u;
        const unsigned char *v = p + (size_t)i * layout->stride;
        if (layout->format == 0x63u) {
            memcpy(out, v, 3u * sizeof(float));
        } else if (layout->format == 0x42u) {
            uint64_t w;
            memcpy(&w, v, sizeof(w));
            uint32_t q[3] = {(uint32_t)((w >> 8) & 0xffffffu),
                             (uint32_t)((w & 0xffu) | ((w >> 24) & 0xffff00u)),
                             (uint32_t)(w >> 48)};
            float d[3];
            for (unsigned j = 0; j < 3; ++j)
                d[j] = layout->bias[j] + layout->scale[j] * (float)q[j];
            for (unsigned j = 0; j < 3; ++j)
                out[j] = d[permutation[j]];
        } else {
            free(positions);
            return false;
        }
        for (unsigned j = 0; j < 3; ++j) {
            if (!isfinite(out[j]) || fabsf(out[j]) > 1.0e7f) {
                free(positions);
                return false;
            }
        }
    }
    mesh->positions = positions;
    return true;
}

/* Cable/ribbon geometry is shader-expanded and may have zero-area positions.
 * Keep ordinary triangles; do not invent width or normals for these ribbons. */
static inline void rage_debug_remove_degenerate(struct rage_debug_mesh *mesh)
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < mesh->index_count; i += 3) {
        uint32_t a = mesh->indices[i], b = mesh->indices[i + 1], c = mesh->indices[i + 2];
        const float *p = mesh->positions + a * 3u, *q = mesh->positions + b * 3u,
                    *r = mesh->positions + c * 3u;
        float u[3], v[3];
        for (unsigned j = 0; j < 3; ++j) {
            u[j] = q[j] - p[j];
            v[j] = r[j] - p[j];
        }
        float x = u[1] * v[2] - u[2] * v[1], y = u[2] * v[0] - u[0] * v[2], z = u[0] * v[1] - u[1] * v[0];
        if (a == b || a == c || b == c || (x == 0 && y == 0 && z == 0))
            continue;
        mesh->indices[count++] = a;
        mesh->indices[count++] = b;
        mesh->indices[count++] = c;
    }
    mesh->index_count = count;
}
#endif
