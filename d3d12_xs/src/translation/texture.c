#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/format.h"
#include "internal/gfx10/descriptor.h"
#include "internal/gfx10/texture.h"
#include "internal/memory.h"
#include "internal/resource.h"
#include "internal/translation/texture.h"
#include "internal/vulkan/image.h"
#include "internal/vulkan/texture.h"

static void native_texture_rejected(unsigned offset, const uint32_t d[8], const char *why)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static struct {
        uint32_t a, b, c;
        unsigned offset;
        const char *why;
    } seen[128];
    static unsigned used;
    uint32_t a = d[7] == NATIVE_RT_SRV_TAG ? d[4] : d[1] & 0xfff00000u;
    uint32_t b = d[2], c = d[3];
    pthread_mutex_lock(&lock);
    unsigned i;
    for (i = 0; i < used; i++)
        if (seen[i].a == a && seen[i].b == b && seen[i].c == c && seen[i].offset == offset &&
            !strcmp(seen[i].why, why))
            break;
    if (i == used && used < 128) {
        seen[used].a = a;
        seen[used].b = b;
        seen[used].c = c;
        seen[used].offset = offset;
        seen[used++].why = why;
        log_dbg("[native-texture] table+%#x %s format=%u%s layout=%u mip=%u..%u size=%ux%u words: %08x %08x %08x %08x %08x %08x %08x %08x",
                offset,
                why,
                d[7] == NATIVE_RT_SRV_TAG ? d[4] & 0xffffu : (d[1] >> 20) & 511u,
                d[7] == NATIVE_RT_SRV_TAG ? " (DXGI)" : " (GFX10)",
                (d[3] >> 20) & 31,
                (d[3] >> 12) & 15,
                (d[3] >> 16) & 15,
                (((d[2] & 0x3fff) << 2) | (d[1] >> 30)) + 1,
                ((d[2] >> 14) & 0x3fff) + 1,
                d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
    }
    pthread_mutex_unlock(&lock);
}

struct vulkan_sampled_image native_texture(struct vulkan_command_segment *r,
                                           struct xbox_device *dev,
                                           uint64_t table,
                                           unsigned offset,
                                           bool dynamic)
{
    struct vulkan_sampled_image out = {0};
    uint32_t d[8] = {0};
    const char *why = "descriptor read";
    if (!table || table > UINT64_MAX - offset ||
        (!page_mapping_read(d, table + offset, sizeof(d)) &&
         !native_guest_read(dev, table + offset, d, sizeof(d))))
        goto rejected;
    uint64_t va = ((uint64_t)(d[1] & 255) << 40) | ((uint64_t)d[0] << 8);
    if (!va || (d[3] >> 28) != 9) {
        why = "null or non-2D descriptor";
        goto rejected;
    }
    unsigned first = (d[3] >> 12) & 15u;
    unsigned last = (d[3] >> 16) & 15u;
    unsigned mode_tag = (d[3] >> 20) & 31u;
    unsigned width = (((d[2] & 0x3fff) << 2) | (d[1] >> 30)) + 1;
    unsigned height = ((d[2] >> 14) & 0x3fff) + 1;
    unsigned map = 0x1000;
    bool valid_map = true;
    for (unsigned index = 0; index < 4; ++index) {
        unsigned selector = (d[3] >> (3 * index)) & 7u;
        if (selector == 2 || selector == 3) {
            valid_map = false;
            break;
        }
        map |= (selector < 2 ? selector + 4 : selector - 4) << (3 * index);
    }
    unsigned dx = 0, b = 0, ch = 0;
    bool bc = false;
    unsigned private_format = 0;
    bool deferred = mode_tag == 31 && d[7] == NATIVE_RT_SRV_TAG;
    if (deferred) {
        private_format = d[4] & 0xffffu;
        if ((d[4] >> 16) || (d[5] & 0x7fffffffu) || !private_format || last < first) {
            why = "deferred image view plane, LOD or format unsupported";
            goto rejected;
        }
        map = d[6];
        struct xbox_resource snapshot = {0};
        if (!find_texture_resource(dev, va, width, height, private_format, &snapshot, &out.image)) {
            why = "deferred image resource not found";
            goto rejected;
        }
        if (out.image) {
            if (!vulkan_format_from_dxgi(private_format) ||
                vulkan_format_is_integer(vulkan_format_from_dxgi(private_format))) {
                image_backing_release(out.image);
                out.image = NULL;
                why = "replacement shader requires a floating-point sampler";
                goto rejected;
            }
            out.mapping = map;
            out.view_format = private_format;
            out.first_mip = first;
            out.mip_count = last - first + 1;
            return out;
        }
        if (!snapshot.desc.layout) {
            why = "opaque image has no translated producer";
            goto rejected;
        }
        /* Reconstruct the verified CPU layout using the typed view format.
         * BGRA has the same storage geometry as RGBA, but keeps its own
         * VkFormat and original component mapping at upload time. */
        unsigned storage_format = private_format == 87 ? 28 : private_format == 91 ? 29
                                                                                   : private_format;
        struct d3d12_srv_desc view = {
            .format = storage_format,
            .dimension = 4,
            .component_mapping = map,
            .data = {(uint64_t)first | ((uint64_t)(last - first + 1) << 32)},
        };
        snapshot.desc.format = storage_format;
        const char *reason = gfx10_build_image_view(&snapshot, view.format, view.dimension,
                                                    view.component_mapping, view.data, false, d);
        if (reason) {
            why = reason;
            goto rejected;
        }
        valid_map = true;
    } else if (mode_tag == 31 || d[7] == NATIVE_RT_SRV_TAG ||
               !(d[2] & 0x80000000u) || !valid_map || last < first) {
        why = "invalid image descriptor";
        goto rejected;
    }
    if (!native_format((d[1] >> 20) & 511, &dx, &b, &ch, &bc)) {
        why = "unsupported format";
        goto rejected;
    }
    if (private_format)
        dx = private_format;
    else {
        struct xbox_resource snapshot = {0};
        (void)find_texture_resource(dev, va, width, height, dx, &snapshot, &out.image);
        if (out.image) {
            if (!vulkan_format_from_dxgi(dx) ||
                vulkan_format_is_integer(vulkan_format_from_dxgi(dx))) {
                image_backing_release(out.image);
                out.image = NULL;
                why = "replacement shader requires a floating-point sampler";
                goto rejected;
            }
            out.mapping = map;
            out.view_format = dx;
            out.first_mip = first;
            out.mip_count = last - first + 1;
            return out;
        }
    }
    if (!vulkan_format_from_dxgi(dx) || vulkan_format_is_integer(vulkan_format_from_dxgi(dx))) {
        why = "replacement shader requires a floating-point sampler";
        goto rejected;
    }
    out.mapping = map;
    unsigned pitch = (d[4] & 0x1fffu) + 1u;
    unsigned mode = (d[3] >> 20) & 31u;
    unsigned levels = ((d[5] >> 4) & 15u) + 1u;
    if (width > 8192 || height > 8192 || first >= levels || last >= levels ||
        last < first || !b || (mode != 0 && mode != 2 && mode != 5 && mode != 10)) {
        why = "unsupported size, mip chain or tiling";
        goto rejected;
    }
    if (mode == 10 && (va & 65535u)) {
        why = "unaligned 64K image base";
        goto rejected;
    }
    struct guest_texture_level layout;
    if (!guest_texture_level_layout(width, height, levels, first, mode, b, bc, pitch, &layout) ||
        layout.offset > UINT64_MAX - va) {
        why = "unsupported guest texture footprint";
        goto rejected;
    }
    struct vulkan_image_desc desc = {
        .address = va + layout.offset,
        .width = layout.width,
        .height = layout.height,
        .format = dx,
        .levels = last - first + 1,
        .layers = 1,
        .samples = 1,
    };
    if (!mode) {
        if ((d[4] & ~0x1fffu) || layout.footprint > UINT64_MAX - va) {
            why = "unsupported linear pitch";
            goto rejected;
        }
        if (dynamic) {
            out.image = command_segment_dynamic_texture(r, &desc, dev, native_guest_read,
                                                        va, layout.row_pitch);
        } else {
            unsigned char *raw = malloc(layout.footprint);
            if (raw && native_guest_read(dev, va, raw, layout.footprint))
                out.image = command_segment_texture(r, &desc, raw, layout.footprint,
                                                    layout.row_pitch);
            free(raw);
        }
        if (!out.image) {
            why = "linear read/upload";
            goto rejected;
        }
        return out;
    }

    /* Detile each requested mip into a tight native compressed or color image.
     * This preserves compression blocks and does not perform CPU shading. */
    size_t total = 0, first_pitch = 0;
    for (unsigned mip = 0; mip < desc.levels; ++mip) {
        size_t row, rows;
        if (!image_mip_rows(&desc, mip, &row, &rows) || rows > (MAX_IMAGE_BYTES - total) / row) {
            why = "mip upload size overflow";
            goto rejected;
        }
        if (!mip)
            first_pitch = row;
        total += row * rows;
    }
    unsigned char *linear = malloc(total);
    if (!linear) {
        why = "mip upload allocation";
        goto rejected;
    }
    size_t destination = 0;
    bool ok = true;
    for (unsigned mip = 0; mip < desc.levels; ++mip) {
        size_t row, rows;
        if (!image_mip_rows(&desc, mip, &row, &rows) ||
            !guest_texture_level_layout(width, height, levels, first + mip, mode, b, bc, pitch,
                                        &layout) ||
            !detile_guest_level(dev, va, &layout, mode, b, bc, linear + destination)) {
            ok = false;
            break;
        }
        destination += row * rows;
    }
    if (ok)
        out.image = command_segment_texture(r, &desc, linear, total, first_pitch);
    free(linear);
    if (!out.image) {
        why = "tiled read/detile/upload";
        goto rejected;
    }
    out.mip_count = desc.levels;
    return out;
rejected:
    native_texture_rejected(offset, d, why);
    return out;
}

struct vulkan_image_backing *
native_view_image(struct xbox_device *dev, uintptr_t handle, bool depth)
{
    if (!handle)
        return NULL;
    if (depth) {
        struct software_dsv d;
        if (!native_guest_read(dev, handle, &d, sizeof(d)) || d.dimension != 3 || d.data[0])
            return NULL;
        return device_get_vulkan_image(dev, d.resource_address);
    }
    struct software_rtv v;
    if (!native_guest_read(dev, handle, &v, sizeof(v)) || v.dimension != 4 || v.mip || v.plane)
        return NULL;
    return device_get_vulkan_image(dev, v.resource_address);
}
