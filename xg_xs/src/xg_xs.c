#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include <iat_patch.h>
#include "hresult.h"
#include <log.h>
#include "patch_diagnostics.h"

struct xg_resource_desc {
    uint32_t dimension;
    uint32_t padding;
    uint64_t alignment;
    uint64_t width;
    uint32_t height;
    uint16_t depth_or_array_size;
    uint16_t mip_levels;
    uint32_t format;
    uint32_t sample_count;
    uint32_t sample_quality;
    uint32_t layout;
    uint32_t flags;
    uint32_t reserved;
};

_Static_assert(sizeof(struct xg_resource_desc) == 56,
               "Invalid XG resource descriptor layout");

_Static_assert(offsetof(struct xg_resource_desc, layout) == 0x2c,
               "Invalid XG layout offset");

static int32_t PE_MS_ABI XGSuggestSwizzleMode(
    const struct xg_resource_desc *desc,
    uint32_t flags,
    uint32_t *layout)
{
    if (desc == NULL || layout == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!desc->width || !desc->height)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    /*
     * Provisional layout selection for discovery.
     * Actual Scarlett texture addressing is not implemented.
     */
    /* 1D resources use linear storage. A singleton 3D resource is also
     * representable by the linear path; other volume layouts remain TODO. */
    uint32_t mode = (desc->dimension == 2 ||
                     (desc->dimension == 4 && desc->depth_or_array_size == 1 &&
                      desc->width == 1 && desc->height == 1 && desc->mip_levels == 1 &&
                      !(desc->flags & 3u)))
                        ? 0x100u
                        : 0x105u;

    log_info(
        "XGSuggestSwizzleMode: caller=%p "
        "dimension=%u width=%llu height=%u "
        "depth=%u mips=%u format=%u "
        "resource_flags=0x%x flags=0x%x layout=0x%x",
        __builtin_return_address(0),
        desc->dimension,
        (unsigned long long)desc->width,
        desc->height,
        (unsigned)desc->depth_or_array_size,
        (unsigned)desc->mip_levels,
        desc->format,
        desc->flags,
        flags,
        mode);

    *layout = mode;

    return S_OK;
}

struct xg_texture_computer {
    const uintptr_t *vtable;
    struct xg_resource_desc desc;
};

/* Standard 64 KiB 2D BC tile geometry; Scarlett addressing is not
 * independently verified. Return bytes per 4x4 block (zero if not BC). */
static uint32_t xg_bc_block_bytes(uint32_t format)
{
    switch (format) {
    case 70:
    case 71:
    case 72: /* BC1 */
    case 79:
    case 80:
    case 81: /* BC4 */
        return 8;
    case 73:
    case 74:
    case 75: /* BC2 */
    case 76:
    case 77:
    case 78: /* BC3 */
    case 82:
    case 83:
    case 84: /* BC5 */
    case 94:
    case 95:
    case 96: /* BC6H */
    case 97:
    case 98:
    case 99: /* BC7 */
        return 16;
    default:
        return 0;
    }
}

/* Opt-in discovery capture of the linear INPUT, not the GPU destination.
 * Only plane 0 / subresource 0 of ordinary 2D textures is captured.
 * Bounded reads via process_vm_readv avoid faulting on an unreadable source.
 * All output goes to the host working directory, never the guest mount. */
#define XG_DUMP_MAX_BYTES (64u * 1024u * 1024u)
#define XG_DUMP_MAX_FILES 256u
static atomic_uint xg_dump_attempts;

static void xg_dump_texture_source(
    const struct xg_texture_computer *self, const void *source,
    uint32_t plane, uint32_t subresource,
    uint32_t row_pitch, uint32_t slice_pitch)
{
    const char *enabled = getenv("LOADER_DUMP_TEXTURES");
    if (!enabled || strcmp(enabled, "1") != 0 || !self || !source ||
        plane != 0 || subresource != 0)
        return;

    const struct xg_resource_desc *d = &self->desc;
    if (d->dimension != 3 || d->sample_count != 1 || !d->mip_levels ||
        !d->depth_or_array_size || !d->width || d->width > 16384 ||
        !d->height || d->height > 16384)
        return;

    uint32_t width = (uint32_t)d->width, height = d->height;
    uint32_t format = d->format;
    uint32_t block_bytes = xg_bc_block_bytes(format);
    uint32_t rows = height, tight_pitch;
    int pgm = (format == 61 || format == 65); /* R8_UNORM / A8_UNORM */

    if (block_bytes) {
        /* Give typeless BC input a concrete interpretation for viewers. */
        switch (format) {
        case 70:
        case 73:
        case 76:
        case 79:
        case 82:
        case 94:
        case 97:
            ++format;
            break;
        default:
            break;
        }
        tight_pitch = ((width + 3u) / 4u) * block_bytes;
        rows = (height + 3u) / 4u;
    } else if (pgm) {
        tight_pitch = width;
    } else if (format == 28 || format == 29 || format == 87 || format == 91) {
        tight_pitch = width * 4u;
    } else {
        return; /* unknown format: do not guess the byte layout */
    }

    if (row_pitch < tight_pitch)
        return;
    uint64_t span = (uint64_t)(rows - 1u) * row_pitch + tight_pitch;
    if (span > XG_DUMP_MAX_BYTES || span > slice_pitch ||
        span > UINTPTR_MAX - (uintptr_t)source)
        return;

    if (atomic_fetch_add_explicit(&xg_dump_attempts, 1, memory_order_relaxed) >= XG_DUMP_MAX_FILES)
        return;

    uint8_t *copy = malloc((size_t)span);
    if (!copy)
        return;
    struct iovec local = {.iov_base = copy, .iov_len = (size_t)span};
    struct iovec remote = {.iov_base = (void *)source, .iov_len = (size_t)span};
    ssize_t got;
    do {
        got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    } while (got < 0 && errno == EINTR);
    /* Some seccomp profiles disable process_vm_readv even for self. */
    if (got < 0 && (errno == EPERM || errno == ENOSYS) &&
        (uintptr_t)source <= (uintptr_t)INT64_MAX - span) {
        int mem = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
        if (mem >= 0) {
            do {
                got = pread(mem, copy, (size_t)span, (off_t)(uintptr_t)source);
            } while (got < 0 && errno == EINTR);
            int error = errno;
            close(mem);
            errno = error;
        }
    }
    if (got != (ssize_t)span) {
        log_warn("XG dump: source read failed source=%p bytes=%llu read=%lld errno=%d",
                 source, (unsigned long long)span, (long long)got, errno);
        free(copy);
        return;
    }

    if (mkdir("texture-dumps", 0700) != 0 && errno != EEXIST) {
        log_warn("XG dump: mkdir failed errno=%d", errno);
        free(copy);
        return;
    }
    char path[160];
    int n = snprintf(path, sizeof(path),
                     "texture-dumps/xg_%ux%u_fmt%u_XXXXXX.%s",
                     width, height, d->format, pgm ? "pgm" : "dds");
    if (n < 0 || (size_t)n >= sizeof(path)) {
        free(copy);
        return;
    }
    int fd = mkstemps(path, 4);
    if (fd < 0) {
        log_warn("XG dump: cannot create file errno=%d", errno);
        free(copy);
        return;
    }
    FILE *fp = fdopen(fd, "wb");
    if (!fp) {
        close(fd);
        unlink(path);
        free(copy);
        return;
    }

    int ok;
    if (pgm) {
        ok = fprintf(fp, "P5\n%u %u\n255\n", width, height) > 0;
    } else {
        /* DDS magic + 124-byte header + 20-byte DX10 extension.
         * The host and guest are little-endian x86-64. */
        uint32_t header[37] = {0};
        header[0] = 0x20534444u; /* DDS magic */
        header[1] = 124;
        header[2] = block_bytes ? 0x81007u : 0x100fu;
        header[3] = height;
        header[4] = width;
        header[5] = block_bytes ? tight_pitch * rows : tight_pitch;
        header[19] = 32;
        header[20] = 4;           /* DDPF_FOURCC */
        header[21] = 0x30315844u; /* DX10 */
        header[27] = 0x1000u;     /* DDSCAPS_TEXTURE */
        header[32] = format;
        header[33] = 3; /* TEXTURE2D */
        header[35] = 1; /* array size */
        ok = fwrite(header, sizeof(header), 1, fp) == 1;
    }
    /* Strip source row padding; compressed rows contain 4x4 blocks. */
    for (uint32_t row = 0; ok && row < rows; ++row)
        ok = fwrite(copy + (size_t)row * row_pitch, 1, tight_pitch, fp) == tight_pitch;
    if (fclose(fp) != 0)
        ok = 0;
    free(copy);
    if (!ok) {
        unlink(path);
        log_warn("XG dump: failed to write %s", path);
        return;
    }
    log_info("XG dump: %s source=%p format=%u saved_format=%u bytes=%u",
             path, source, d->format, format, tight_pitch * rows);
}

static uint32_t PE_MS_ABI texture_computer_release(
    struct xg_texture_computer *self)
{
    log_info("XGTextureComputer::Release: object=%p",
             (void *)self);

    free(self);
    return 0;
}

struct xg_packed_mip_info {
    uint8_t num_standard_mips;
    uint8_t num_packed_mips;
    uint16_t padding;
    uint32_t num_tiles_for_packed_mips;
    uint32_t start_tile_index;
};

struct xg_tile_shape {
    uint32_t width;
    uint32_t height;
    uint32_t depth;
};

struct xg_subresource_tiling {
    uint32_t width_in_tiles;
    uint16_t height_in_tiles;
    uint16_t depth_in_tiles;
    uint32_t start_tile_index;
};

_Static_assert(sizeof(struct xg_packed_mip_info) == 12,
               "Invalid packed mip info layout");

_Static_assert(sizeof(struct xg_tile_shape) == 12,
               "Invalid tile shape layout");

_Static_assert(sizeof(struct xg_subresource_tiling) == 12,
               "Invalid subresource tiling layout");

/* Standard 64 KiB 2D tile shapes, in texels. This is a discovery
 * model, not a verified Scarlett address equation. Exclude formats
 * with multiple planes, video packing, or unsupported pixel sizes. */
static int xg_standard_tile_shape_2d(uint32_t format,
                                     uint32_t *width,
                                     uint32_t *height)
{
    uint32_t block_bytes = xg_bc_block_bytes(format);
    if (block_bytes) {
        *width = block_bytes == 8 ? 512u : 256u;
        *height = 256u;
        return 1;
    }

    switch (format) {
    /* R8, A8: 8 bits per texel. */
    case 60:
    case 61:
    case 62:
    case 63:
    case 64:
    case 65:
        *width = 256;
        *height = 256;
        return 1;

    /* R8G8, R16, and packed 16-bit color. */
    case 48:
    case 49:
    case 50:
    case 51:
    case 52:
    case 53:
    case 54:
    case 55:
    case 56:
    case 57:
    case 58:
    case 59:
    case 85:
    case 86:
    case 115:
        *width = 256;
        *height = 128;
        return 1;

    /* R10G10B10A2, R11G11B10, RGBA8, R16G16, R32, packed RGB. */
    case 23:
    case 24:
    case 25:
    case 26:
    case 27:
    case 28:
    case 29:
    case 30:
    case 31:
    case 32:
    case 33:
    case 34:
    case 35:
    case 36:
    case 37:
    case 38:
    case 39:
    case 40:
    case 41:
    case 42:
    case 43:
    case 116:
    case 117:
    case 67:
    case 87:
    case 88:
    case 89:
    case 90:
    case 91:
    case 92:
    case 93:
        *width = 128;
        *height = 128;
        return 1;

    /* R16G16B16A16 and R32G32: 64 bits per texel. */
    case 9:
    case 10:
    case 11:
    case 12:
    case 13:
    case 14:
    case 15:
    case 16:
    case 17:
    case 18:
        *width = 128;
        *height = 64;
        return 1;

    /* R32G32B32A32: 128 bits per texel. */
    case 1:
    case 2:
    case 3:
    case 4:
        *width = 64;
        *height = 64;
        return 1;

    default:
        return 0;
    }
}

/* Discovery-only backing model. Neither layout 0x10a's physical addressing
 * nor the multi-mip XG layout ABI has been validated on Scarlett hardware.
 * Linear layout and supported 0x102/0x105/0x109 use GFX10-style geometry.
 * Preserve the D3D12-style synthetic 64 KiB tile metadata for 0x10a.
 * Unknown modes are deliberately not guessed.
 */
#define XG_TILE_BYTES UINT64_C(65536)
#define XG_MAX_MIPS 15u
#define XG_MAX_ARRAY 2048u
#define XG_LAYOUT_BYTES 0x1b40u
#define XG_MIP_STRIDE 0x70u /* inferred, NOT verified beyond mip 0 */
#define XG_PACKED_TILE UINT32_MAX

struct xg_mip_layout {
    uint32_t width, height, depth;
    uint32_t blocks_x, blocks_y;
    uint32_t width_in_tiles, height_in_tiles;
    uint32_t start_tile;
    uint32_t row_pitch, row_bytes;
    uint32_t packed;
    uint32_t tail_x, tail_y; /* storage-element origin inside the 4 KiB tail */
    uint64_t offset, size, slice_size;
};

struct xg_texture_layout {
    uint64_t total_size, alignment, array_stride;
    uint32_t total_tiles, tiles_per_slice;
    uint32_t standard_mips, packed_mips, packed_tiles, packed_start;
    uint32_t tile_width, tile_height;
    uint32_t tile_blocks_x, tile_blocks_y;
    uint32_t block_width, block_height, block_bytes;
    uint32_t mip_levels, array_size, tiled;
    uint32_t tile_bytes;
    struct xg_mip_layout mips[XG_MAX_MIPS];
};

static uint64_t xg_align_up(uint64_t n, uint64_t alignment)
{
    return (n + alignment - 1u) & ~(alignment - 1u);
}

static uint32_t xg_ceil_div(uint32_t n, uint32_t d)
{
    return n / d + (n % d != 0);
}

static uint32_t xg_max1(uint32_t n)
{
    return n ? n : 1u;
}

/* GFX10.3 non-XOR address equations. Positive values select x bits,
 * negative values select y bits (one-based); zero is an intra-element bit.
 * Derived from AMD Mesa addrlib gfx10SwizzlePattern.h, RBPLUS patterns
 * SW_4K_S and SW_256_D (no pipe/bank XOR for these modes).
 * https://chromium.googlesource.com/chromiumos/third_party/mesa/+/refs/heads/stabilize-13982.70.B-chromeos-amd/src/amd/addrlib/src/gfx10/gfx10SwizzlePattern.h
 * These describe positions within a single hardware block, not mip tails.
 *
 * AddrLib notice for the derived tables:
 * Copyright © 2007-2019 Advanced Micro Devices, Inc.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
 * OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NON-INFRINGEMENT. IN NO EVENT SHALL THE COPYRIGHT HOLDERS, AUTHORS
 * AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 */
static const int8_t xg_swizzle_4k_s[5][12] = {
    {1, 2, 3, 4, -1, -2, -3, -4, -5, 5, -6, 6},
    {0, 1, 2, 3, -1, -2, -3, 4, -4, 5, -5, 6},
    {0, 0, 1, 2, -1, -2, -3, 3, -4, 4, -5, 5},
    {0, 0, 0, 1, -1, -2, 2, 3, -3, 4, -4, 5},
    {0, 0, 0, 0, -1, -2, 1, 2, -3, 3, -4, 4},
};
/* SW_64KB_S: same first 12 bits as SW_4KB_S, followed by the
 * four high bits from AddrLib GFX10_SW_PATTERN_NIBBLE3 entries 1..5. */
static const int8_t xg_swizzle_64k_s[5][16] = {
    {1, 2, 3, 4, -1, -2, -3, -4, -5, 5, -6, 6, -7, 7, -8, 8},
    {0, 1, 2, 3, -1, -2, -3, 4, -4, 5, -5, 6, -6, 7, -7, 8},
    {0, 0, 1, 2, -1, -2, -3, 3, -4, 4, -5, 5, -6, 6, -7, 7},
    {0, 0, 0, 1, -1, -2, 2, 3, -3, 4, -4, 5, -5, 6, -6, 7},
    {0, 0, 0, 0, -1, -2, 1, 2, -3, 3, -4, 4, -5, 5, -6, 6},
};
static const int8_t xg_swizzle_256_d[5][8] = {
    {1, 2, 3, -2, -1, -3, 4, -4},
    {0, 1, 2, 3, -1, -2, -3, 4},
    {0, 0, 1, 2, -1, -2, 3, -3},
    {0, 0, 0, 1, -1, 2, 3, -2},
    {0, 0, 0, 0, 1, -1, 2, -2},
};

static const int8_t *xg_swizzle_pattern(uint32_t layout, uint32_t bytes,
                                        unsigned *bits)
{
    if (!bytes || bytes > 16 || (bytes & (bytes - 1)))
        return NULL;
    unsigned i = (unsigned)__builtin_ctz(bytes);
    if (layout == 0x109) {
        *bits = 16;
        return xg_swizzle_64k_s[i];
    }
    if (layout == 0x105) {
        *bits = 12;
        return xg_swizzle_4k_s[i];
    }
    if (layout == 0x102) {
        *bits = 8;
        return xg_swizzle_256_d[i];
    }
    return NULL;
}

static uint32_t xg_swizzle_offset(const int8_t *pattern, unsigned bits,
                                  uint32_t x, uint32_t y)
{
    uint32_t offset = 0;
    for (unsigned b = 0; b < bits; ++b) {
        int coord = pattern[b];
        if (coord > 0)
            offset |= ((x >> (coord - 1)) & 1u) << b;
        else if (coord < 0)
            offset |= ((y >> (-coord - 1)) & 1u) << b;
    }
    return offset;
}

static int xg_compute_texture_layout(const struct xg_resource_desc *d,
                                     struct xg_texture_layout *l)
{
    memset(l, 0, sizeof(*l));
    if (!d || d->dimension < 2 || d->dimension > 4 || d->sample_count != 1 ||
        !d->width || d->width > 16384 || !d->height || d->height > 16384 ||
        !d->mip_levels || d->mip_levels > XG_MAX_MIPS ||
        !d->depth_or_array_size || d->depth_or_array_size > XG_MAX_ARRAY)
        return 0;

    /* Reject impossible mip counts rather than repeating 1x1 indefinitely. */
    uint32_t max_dim = (uint32_t)d->width > d->height ? (uint32_t)d->width : d->height;
    uint32_t max_mips = 1;
    for (; max_dim > 1; max_dim >>= 1)
        ++max_mips;
    if (d->mip_levels > max_mips)
        return 0;

    l->tiled = d->layout == 0x109 || d->layout == 0x10a || d->layout == 0x105 || d->layout == 0x102;
    l->tile_bytes = (d->layout == 0x109 || d->layout == 0x10a) ? 65536u : d->layout == 0x105 ? 4096u
                                                                      : d->layout == 0x102   ? 256u
                                                                                             : 0u;
    if (!l->tiled && d->layout != 0x100 && d->layout != 1)
        return 0;
    if (d->dimension == 2 && (d->height != 1 || l->tiled))
        return 0;
    if (d->dimension == 4 && (l->tiled || d->mip_levels != 1 ||
                              xg_bc_block_bytes(d->format) || d->sample_quality))
        return 0;
    /* 256-byte microtiles have no packed tail. Limit new multi-mip
     * support to uncompressed surfaces; macro-tile tails are separate. */
    if (d->mip_levels != 1 && (d->layout == 0x109 ||
                               (d->layout == 0x105 && !xg_bc_block_bytes(d->format)) ||
                               (d->layout == 0x102 && xg_bc_block_bytes(d->format))))
        return 0;
    /* Allow linear R8_UNORM render targets and singleton RGBA32_FLOAT
     * render targets without auxiliary compression metadata.
     * Other render-target and depth profiles remain restricted. */
    const int linear_rt =
        !l->tiled &&
        d->layout == 0x100 &&
        d->dimension == 3 &&
        d->depth_or_array_size == 1 &&
        d->mip_levels == 1 &&
        (d->flags & 7u) == 1u &&
        (d->format == 61 ||
         (d->format == 2 && d->width == 1 && d->height == 1));
    if (d->layout != 0x10a && (d->flags & 3u) && !linear_rt)
        return 0;

    if (!xg_standard_tile_shape_2d(d->format, &l->tile_width,
                                   &l->tile_height))
        return 0;
    /* Explicit depth/stencil and typeless depth aliases need special handling.
     * D32_FLOAT (40) is also excluded: metadata/compression is not modeled. */
    if (d->format == 40 || d->format == 55 ||
        (d->flags & 2u))
        return 0;

    l->block_bytes = xg_bc_block_bytes(d->format);
    l->block_width = l->block_height = l->block_bytes ? 4u : 1u;
    if (!l->block_bytes)
        l->block_bytes = (uint32_t)(XG_TILE_BYTES /
                                    ((uint64_t)l->tile_width * l->tile_height));
    l->tile_blocks_x = l->tile_width / l->block_width;
    l->tile_blocks_y = l->tile_height / l->block_height;
    if (l->tiled && d->layout != 0x10a) {
        unsigned bits;
        const int8_t *pattern = xg_swizzle_pattern(d->layout, l->block_bytes, &bits);
        if (!pattern)
            return 0;
        unsigned xb = 0, yb = 0;
        for (unsigned i = 0; i < bits; ++i) {
            int v = pattern[i];
            if (v > 0 && (unsigned)v > xb)
                xb = (unsigned)v;
            if (v < 0 && (unsigned)-v > yb)
                yb = (unsigned)-v;
        }
        l->tile_blocks_x = 1u << xb;
        l->tile_blocks_y = 1u << yb;
        l->tile_width = l->tile_blocks_x * l->block_width;
        l->tile_height = l->tile_blocks_y * l->block_height;
        if ((uint64_t)l->tile_blocks_x * l->tile_blocks_y * l->block_bytes != l->tile_bytes)
            return 0;
    }
    l->mip_levels = d->mip_levels;
    l->array_size = d->dimension == 4 ? 1u : d->depth_or_array_size;
    l->alignment = l->tiled ? l->tile_bytes : 256u;

    const int bc_macro = d->layout == 0x105 && xg_bc_block_bytes(d->format);
    uint64_t cursor = 0;
    for (uint32_t i = 0; i < l->mip_levels; ++i) {
        struct xg_mip_layout *m = &l->mips[i];
        m->width = xg_max1((uint32_t)d->width >> i);
        m->height = xg_max1(d->height >> i);
        m->depth = d->dimension == 4 ? d->depth_or_array_size : 1u;
        m->blocks_x = xg_ceil_div(m->width, l->block_width);
        m->blocks_y = xg_ceil_div(m->height, l->block_height);
        m->row_bytes = m->blocks_x * l->block_bytes;

        /* Streamed BC surfaces use the GFX10 thin 64 KiB tail boundary:
         * at most half a tile wide, one tile high, and 12 remaining mips.
         * The engine can merge a standalone mip with this tail for I/O.
         * Keep the previous synthetic policy for non-BC surfaces and the
         * original edge-tile behavior for single-mip textures. */
        int tail_fits = xg_bc_block_bytes(d->format) ? (m->width <= l->tile_width / 2u && m->height <= l->tile_height &&
                                                        l->mip_levels - i <= 12u)
                                                     : (m->width < l->tile_width || m->height < l->tile_height);
        if (bc_macro && l->mip_levels > 1 && (l->packed_mips || (m->blocks_x <= l->tile_blocks_x / 2 && m->blocks_y <= l->tile_blocks_y && l->mip_levels - i <= 8))) {
            /* GFX10 thin macro mip-tail model, based on AMD AddrLib
             * ComputeSurfaceInfoMacroTiled (MIT notice above). A 4 KiB
             * block supports eight tail levels; Morton interleaving of
             * 256-byte microblock coordinates selects each origin. The
             * Xbox mapping to this GFX10 mode remains inferred. */
            const unsigned rel = l->packed_mips++;
            const unsigned rank = 7 - rel;
            const unsigned pos = rank == 7 ? 2048 : rank * 256;
            const unsigned upper = rel == 0 ? 4096 : (rel == 1 ? 2048 : (rank + 1) * 256);
            const unsigned micro_w = l->block_bytes == 8 ? 8 : 4;
            const unsigned micro_h = 4;
            unsigned gx = 0, gy = 0;
            for (unsigned bit = 0; bit < 2; ++bit) {
                gx |= ((pos >> (9 + 2 * bit)) & 1u) << bit;
                gy |= ((pos >> (8 + 2 * bit)) & 1u) << bit;
            }
            m->tail_x = gx * micro_w;
            m->tail_y = gy * micro_h;
            m->packed = 1;
            m->start_tile = XG_PACKED_TILE;
            m->offset = pos;
            m->size = upper - pos;
            uint32_t pitch = (l->tile_blocks_x / 2) >> rel;
            m->row_pitch = (pitch > micro_w ? pitch : micro_w) * l->block_bytes;
            unsigned bits;
            const int8_t *pat = xg_swizzle_pattern(d->layout, l->block_bytes, &bits);
            if (!pat || m->tail_x + m->blocks_x > l->tile_blocks_x ||
                m->tail_y + m->blocks_y > l->tile_blocks_y ||
                xg_swizzle_offset(pat, bits, m->tail_x, m->tail_y) != pos ||
                xg_swizzle_offset(pat, bits, m->tail_x + m->blocks_x - 1,
                                  m->tail_y + m->blocks_y - 1) +
                        l->block_bytes >
                    upper)
                return 0;
            continue; /* the one shared tail block is reserved below */
        } else if (d->layout == 0x10a && l->mip_levels > 1 &&
                   (l->packed_mips || tail_fits)) {
            if (!l->packed_mips) {
                cursor = xg_align_up(cursor, XG_TILE_BYTES);
                l->packed_start = (uint32_t)(cursor / XG_TILE_BYTES);
            }
            ++l->packed_mips;
            m->packed = 1;
            m->start_tile = XG_PACKED_TILE;
            /* Synthetic tail: tightly pitched rows; each mip starts on a
             * 256-byte boundary. No claim about actual AMD tail offsets. */
            m->row_pitch = m->row_bytes;
            cursor = xg_align_up(cursor, 256);
            m->offset = cursor;
            m->size = (uint64_t)m->row_pitch * m->blocks_y;
        } else if (l->tiled) {
            ++l->standard_mips;
            uint32_t storage_w = m->width, storage_h = m->height;
            if (d->layout == 0x102) {
                storage_w = xg_ceil_div((uint32_t)d->width, 1u << i);
                storage_h = xg_ceil_div(d->height, 1u << i);
            }
            m->width_in_tiles = xg_ceil_div(storage_w, l->tile_width);
            m->height_in_tiles = xg_ceil_div(storage_h, l->tile_height);
            cursor = xg_align_up(cursor, l->tile_bytes);
            m->offset = cursor;
            m->start_tile = (uint32_t)(cursor / l->tile_bytes);
            /* Logical padded row pitch; backing itself is tile-major. */
            m->row_pitch = m->width_in_tiles * l->tile_blocks_x * l->block_bytes;
            m->size = (uint64_t)m->width_in_tiles * m->height_in_tiles * l->tile_bytes;
        } else {
            ++l->standard_mips;
            cursor = xg_align_up(cursor, 256);
            m->offset = cursor;
            uint32_t divisor = 1u << i;
            uint32_t padded_x = xg_ceil_div(xg_ceil_div((uint32_t)d->width, l->block_width), divisor);
            uint32_t padded_y = xg_ceil_div(xg_ceil_div(d->height, l->block_height), divisor);
            m->row_pitch = (uint32_t)xg_align_up((uint64_t)padded_x * l->block_bytes, 256);
            m->slice_size = (uint64_t)m->row_pitch * padded_y;
            m->size = m->slice_size * m->depth;
        }
        cursor = m->offset + m->size;
    }

    /* Linear and 256-byte GFX10 microtiled mip chains store smallest first.
     * Each microtiled mip occupies integral 256-byte tiles, no tail. */
    if (bc_macro) {
        l->packed_tiles = l->packed_mips ? 1 : 0;
        cursor = (uint64_t)l->packed_tiles * l->tile_bytes;
        for (uint32_t i = l->standard_mips; i-- > 0;) {
            struct xg_mip_layout *m = &l->mips[i];
            m->offset = cursor;
            m->start_tile = (uint32_t)(cursor / l->tile_bytes);
            cursor += m->size;
        }
    } else if (!l->tiled || d->layout == 0x102) {
        cursor = 0;
        for (uint32_t i = l->mip_levels; i-- > 0;) {
            l->mips[i].offset = cursor;
            if (d->layout == 0x102)
                l->mips[i].start_tile = (uint32_t)(cursor / l->tile_bytes);
            cursor += l->mips[i].size;
        }
    }
    /* Scarlett streaming metadata expects the packed tail at tile zero,
     * with the standard mips following in smallest-to-largest order.
     * Observed 512x512 BC7 / 10 mips: tail=0, mip1=1, mip0=2, six
     * tiles per slice. Preserve the synthetic intra-tail offsets and
     * total footprint; this does not establish real hardware swizzling. */
    if (d->layout == 0x10a) {
        uint64_t tail_base = (uint64_t)l->packed_start * XG_TILE_BYTES;
        uint64_t tail_size = l->packed_mips ? xg_align_up(cursor - tail_base, XG_TILE_BYTES) : 0;
        if (l->packed_mips) {
            for (uint32_t i = l->standard_mips; i < l->mip_levels; ++i)
                l->mips[i].offset -= tail_base;
            l->packed_start = 0;
            l->packed_tiles = (uint32_t)(tail_size / XG_TILE_BYTES);
        }
        cursor = tail_size;
        for (uint32_t i = l->standard_mips; i-- > 0;) {
            struct xg_mip_layout *m = &l->mips[i];
            m->offset = cursor;
            m->start_tile = (uint32_t)(cursor / XG_TILE_BYTES);
            cursor += m->size;
        }
    }
    l->array_stride = xg_align_up(cursor, l->alignment);
    /* Bounds above keep intermediate calculations within uint64_t. */
    l->total_size = l->array_stride * l->array_size;
    if (l->total_size > SIZE_MAX)
        return 0;
    if (l->tiled && d->layout == 0x10a) {
        uint64_t tiles = l->total_size / XG_TILE_BYTES;
        if (tiles >= XG_PACKED_TILE)
            return 0;
        l->tiles_per_slice = (uint32_t)(l->array_stride / XG_TILE_BYTES);
        l->total_tiles = (uint32_t)tiles;
    }
    return 1;
}

static void xg_log_unsupported(const char *method,
                               const struct xg_resource_desc *d)
{
    log_err("XG %s: unsupported texture: dimension=%u width=%llu height=%u "
            "format=%u mips=%u array=%u samples=%u layout=%#x flags=%#x",
            method, d->dimension, (unsigned long long)d->width, d->height,
            d->format, (unsigned)d->mip_levels, (unsigned)d->depth_or_array_size,
            d->sample_count, d->layout, d->flags);
}

static void xg_write_u32(void *out, size_t offset, uint32_t value)
{
    memcpy((uint8_t *)out + offset, &value, sizeof(value));
}

static void xg_write_u64(void *out, size_t offset, uint64_t value)
{
    memcpy((uint8_t *)out + offset, &value, sizeof(value));
}

static int32_t PE_MS_ABI texture_computer_get_resource_layout(
    struct xg_texture_computer *computer, void *out)
{
    if (!computer || !out)
        PATCH_RETURN_ERROR(E_POINTER);

    const struct xg_resource_desc *d = &computer->desc;
    struct xg_texture_layout l;
    if (!xg_compute_texture_layout(d, &l)) {
        xg_log_unsupported("GetResourceLayout", d);
        abort(); /* preserve discovery stop on unmodeled profiles */
    }

    /* The existing 0x1b40-byte output and mip-0 offsets are preserved.
     * 0x70 mip stride, extra mip records and array field interpretations
     * are inferred; confirm at the guest caller before relying on them. */
    memset(out, 0, XG_LAYOUT_BYTES);
    xg_write_u64(out, 0x00, l.total_size);
    xg_write_u64(out, 0x08, l.alignment);
    xg_write_u32(out, 0x10, 1);
    xg_write_u32(out, 0x14, l.mip_levels);
    xg_write_u32(out, 0x1b38, d->dimension);

    uint8_t *plane = (uint8_t *)out + 0x18;
    xg_write_u32(plane, 0x00, 1);
    xg_write_u64(plane, 0x08, l.total_size);
    xg_write_u64(plane, 0x10, l.array_stride);
    xg_write_u64(plane, 0x18, 0);
    xg_write_u64(plane, 0x20, l.alignment);
    xg_write_u32(plane, 0x28, l.block_width);
    xg_write_u32(plane, 0x2c, l.block_height);
    xg_write_u32(plane, 0x30, 0);

    for (uint32_t i = 0; i < l.mip_levels; ++i) {
        const struct xg_mip_layout *m = &l.mips[i];
        uint8_t *mip = plane + 0x38 + (size_t)i * XG_MIP_STRIDE;
        xg_write_u64(mip, 0x00, m->size);
        xg_write_u64(mip, 0x08, m->offset);
        /* For linear volumes, the inferred per-Z-slice stride is distinct
         * from the full mip/array allocation. Existing 2D ABI unchanged. */
        xg_write_u64(mip, 0x10, d->dimension == 4 ? m->slice_size : l.array_stride);
        xg_write_u32(mip, 0x18, m->row_pitch);
        xg_write_u32(mip, 0x1c, m->row_pitch);
        xg_write_u32(mip, 0x20, l.tiled && !m->packed ? l.tile_bytes : 256u);
        xg_write_u32(mip, 0x24, m->row_pitch);
        xg_write_u32(mip, 0x28, m->blocks_y);
        xg_write_u32(mip, 0x2c, m->depth);
        xg_write_u32(mip, 0x30, m->width);
        xg_write_u32(mip, 0x34, m->height);
        xg_write_u32(mip, 0x38, m->blocks_x);
        xg_write_u32(mip, 0x3c, m->blocks_y);
        xg_write_u32(mip, 0x40, m->depth);
        xg_write_u32(mip, 0x44, 1);
        xg_write_u32(mip, 0x48, 0);
        xg_write_u32(mip, 0x60, l.array_size);
    }

    log_info("XGTextureComputer::GetResourceLayout: caller=%p object=%p "
             "size=0x%llx alignment=0x%llx array_stride=0x%llx "
             "format=%u mips=%u array=%u depth=%u layout=%#x (discovery model)",
             __builtin_return_address(0), (void *)computer,
             (unsigned long long)l.total_size, (unsigned long long)l.alignment,
             (unsigned long long)l.array_stride, d->format, l.mip_levels,
             l.array_size, l.mips[0].depth, d->layout);
    return S_OK;
}

static int32_t PE_MS_ABI texture_computer_get_resource_tiling(
    struct xg_texture_computer *self, uint32_t *num_tiles,
    struct xg_packed_mip_info *packed_mips, struct xg_tile_shape *tile_shape,
    uint32_t *num_subresource_tilings, uint32_t first_subresource,
    struct xg_subresource_tiling *tilings)
{
    if (!self)
        PATCH_RETURN_ERROR(E_POINTER);
    if (tilings && !num_subresource_tilings)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    const struct xg_resource_desc *d = &self->desc;
    uint32_t capacity = num_subresource_tilings ? *num_subresource_tilings : 0;
    struct xg_texture_layout l;
    if (!xg_compute_texture_layout(d, &l) || d->layout != 0x10a) {
        xg_log_unsupported("GetResourceTiling", d);
        abort();
    }

    if (num_tiles)
        *num_tiles = l.total_tiles;
    if (packed_mips) {
        *packed_mips = (struct xg_packed_mip_info){
            .num_standard_mips = (uint8_t)l.standard_mips,
            .num_packed_mips = (uint8_t)l.packed_mips,
            .num_tiles_for_packed_mips = l.packed_tiles,
            .start_tile_index = l.packed_mips ? l.packed_start : 0,
        };
    }
    if (tile_shape) {
        *tile_shape = (struct xg_tile_shape){0};
        if (l.standard_mips)
            *tile_shape = (struct xg_tile_shape){
                .width = l.tile_width,
                .height = l.tile_height,
                .depth = 1,
            };
    }

    uint32_t subresources = l.mip_levels * l.array_size;
    uint32_t written = 0;
    if (tilings && first_subresource < subresources) {
        uint32_t available = subresources - first_subresource;
        written = capacity < available ? capacity : available;
        for (uint32_t i = 0; i < written; ++i) {
            uint32_t sub = first_subresource + i;
            uint32_t slice = sub / l.mip_levels;
            const struct xg_mip_layout *m = &l.mips[sub % l.mip_levels];
            if (m->packed) {
                tilings[i] = (struct xg_subresource_tiling){
                    .start_tile_index = XG_PACKED_TILE,
                };
            } else {
                tilings[i] = (struct xg_subresource_tiling){
                    .width_in_tiles = m->width_in_tiles,
                    .height_in_tiles = (uint16_t)m->height_in_tiles,
                    .depth_in_tiles = 1,
                    .start_tile_index = slice * l.tiles_per_slice + m->start_tile,
                };
            }
        }
    }
    if (num_subresource_tilings)
        *num_subresource_tilings = written;

    log_info("XGTextureComputer::GetResourceTiling: caller=%p object=%p "
             "width=%llu height=%u format=%u mips=%u array=%u layout=%#x "
             "flags=%#x first=%u capacity=%u tiles=%u tiles_per_slice=%u "
             "standard_mips=%u packed_mips=%u packed_tiles=%u "
             "packed_start=%u written=%u (discovery model)",
             __builtin_return_address(0), (void *)self,
             (unsigned long long)d->width, d->height, d->format,
             l.mip_levels, l.array_size, d->layout, d->flags,
             first_subresource, capacity, l.total_tiles, l.tiles_per_slice,
             l.standard_mips, l.packed_mips, l.packed_tiles, l.packed_start,
             written);
    return S_OK;
}

/* Fault-aware host copy: this checks mapped memory, NOT allocation ownership.
 * A short write can partially modify memory; no rollback is possible.
 * Synthetic 0x10a destination writes remain opt-in. Supported linear and
 * non-XOR single-mip paths rely on the paired allocation estimator.
 * No direct memcpy fallback. */
static int xg_copy_span(void *dst, const void *src, size_t n)
{
    struct iovec local = {.iov_base = (void *)src, .iov_len = n};
    struct iovec remote = {.iov_base = dst, .iov_len = n};
    ssize_t got;
    do {
        got = process_vm_writev(getpid(), &local, 1, &remote, 1, 0);
    } while (got < 0 && errno == EINTR);
    return got == (ssize_t)n;
}

/* GFX10 SW_4K_S3 (thick 4 KiB non-XOR tiles), derived from AMD
 * AddrLib SW_4K_S3_PATINFO and NIBBLE01[29..33], NIBBLE2[131..135].
 * Positive 1..4 = X0..X3, 5..8 = Y0..Y3, 9..12 = Z0..Z3.
 * Zero denotes an intra-element byte bit. See the AddrLib notice above.
 * Only the observed RGBA16_FLOAT profile is enabled for writes. */
static const uint8_t xg_volume_4k_pattern[12] = {
    0, 0, 0, 1, 9, 5, 2, 10, 6, 3, 11, 7};

static uint32_t xg_volume_4k_offset(uint32_t x, uint32_t y, uint32_t z)
{
    uint32_t off = 0;
    for (unsigned b = 3; b < 12; ++b) {
        unsigned c = xg_volume_4k_pattern[b] - 1;
        uint32_t v = c < 4 ? x : c < 8 ? y
                                       : z;
        off |= ((v >> (c % 4)) & 1u) << b;
    }
    return off;
}

static int32_t xg_copy_volume_rgba16(const struct xg_resource_desc *d,
                                     void *destination, uint32_t plane, uint32_t subresource,
                                     const void *source, uint32_t row_pitch, uint32_t slice_pitch)
{
    if (d->format != 10 || d->layout != 0x105 || d->mip_levels != 1 ||
        d->sample_count != 1 || d->sample_quality != 0 || (d->flags & 3u) ||
        !d->width || d->width > 2048 || !d->height || d->height > 2048 ||
        !d->depth_or_array_size || d->depth_or_array_size > 2048)
        return E_NOTIMPL;
    if (plane || subresource)
        return E_INVALIDARG;
    uint32_t w = (uint32_t)d->width, h = d->height, depth = d->depth_or_array_size;
    uint64_t row_bytes = (uint64_t)w * 8;
    uint64_t slice_span = (uint64_t)(h - 1) * row_pitch + row_bytes;
    uint64_t source_span = (uint64_t)(depth - 1) * slice_pitch + slice_span;
    uint32_t nx = (w + 7) / 8, ny = (h + 7) / 8, nz = (depth + 7) / 8;
    uint64_t total = (uint64_t)nx * ny * nz * 4096;
    uintptr_t src = (uintptr_t)source, dst = (uintptr_t)destination;
    if (row_pitch < row_bytes || slice_span > slice_pitch ||
        source_span > UINTPTR_MAX - src || total > UINTPTR_MAX - dst ||
        (src < dst + total && dst < src + source_span))
        return E_INVALIDARG;
    const char *disabled = getenv("LOADER_XG_DISABLE_COPY");
    if (disabled && !strcmp(disabled, "1"))
        return E_NOTIMPL;

    uint8_t tile[4096], row[64];
    for (uint32_t tz = 0; tz < nz; ++tz)
        for (uint32_t ty = 0; ty < ny; ++ty)
            for (uint32_t tx = 0; tx < nx; ++tx) {
                memset(tile, 0, sizeof(tile));
                uint32_t cols = w - tx * 8;
                if (cols > 8)
                    cols = 8;
                for (uint32_t z = 0; z < 8 && tz * 8 + z < depth; ++z)
                    for (uint32_t y = 0; y < 8 && ty * 8 + y < h; ++y) {
                        size_t n = (size_t)cols * 8;
                        struct iovec local = {row, n};
                        struct iovec remote = {(void *)(src + (uint64_t)(tz * 8 + z) * slice_pitch +
                                                        (uint64_t)(ty * 8 + y) * row_pitch + (uint64_t)tx * 64),
                                               n};
                        ssize_t got;
                        do {
                            got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
                        } while (got < 0 && errno == EINTR);
                        if (got != (ssize_t)n)
                            return E_INVALIDARG;
                        for (uint32_t x = 0; x < cols; ++x)
                            memcpy(tile + xg_volume_4k_offset(x, y, z), row + x * 8, 8);
                    }
                uint64_t off = (((uint64_t)tz * ny + ty) * nx + tx) * 4096;
                if (!xg_copy_span((void *)(dst + off), tile, sizeof(tile)))
                    return E_INVALIDARG;
            }
    log_info("XG volume copy: %ux%ux%u format=%u layout=%#x bytes=%#llx total=%#llx (GFX10 thick non-XOR)",
             w, h, depth, d->format, d->layout,
             (unsigned long long)((uint64_t)w * h * depth * 8), (unsigned long long)total);
    return S_OK;
}

/* Linear 3D mip: one subresource contains all Z slices. The caller's
 * slice pitch is the stride between Z slices, not a total byte count.
 * Keep logical row writes bounded; do not overwrite destination padding. */
static int32_t xg_copy_linear_volume(const struct xg_texture_layout *l,
                                     void *destination, const void *source, uint32_t row_pitch,
                                     uint32_t slice_pitch, int into)
{
    const struct xg_mip_layout *m = &l->mips[0];
    uint64_t row_span = (uint64_t)(m->blocks_y - 1u) * row_pitch + m->row_bytes;
    if (row_pitch < m->row_bytes || row_span > slice_pitch)
        return E_INVALIDARG;
    uint64_t external_span = (uint64_t)(m->depth - 1u) * slice_pitch + row_span;
    uintptr_t dst = (uintptr_t)destination, src = (uintptr_t)source;
    uint64_t dst_span = into ? l->total_size : external_span;
    uint64_t src_span = into ? external_span : l->total_size;
    if (dst_span > UINTPTR_MAX - dst || src_span > UINTPTR_MAX - src ||
        (dst < src + src_span && src < dst + dst_span))
        return E_INVALIDARG;
    for (uint32_t z = 0; z < m->depth; ++z) {
        for (uint32_t y = 0; y < m->blocks_y; ++y) {
            uint64_t linear = (uint64_t)z * slice_pitch + (uint64_t)y * row_pitch;
            uint64_t backing = m->offset + (uint64_t)z * m->slice_size +
                               (uint64_t)y * m->row_pitch;
            if (backing > l->total_size || m->row_bytes > l->total_size - backing ||
                !xg_copy_span((void *)(dst + (into ? backing : linear)),
                              (const void *)(src + (into ? linear : backing)),
                              m->row_bytes))
                return E_INVALIDARG;
        }
    }
    return S_OK;
}

static int32_t PE_MS_ABI texture_computer_copy_into(
    struct xg_texture_computer *self, void *destination, uint32_t plane,
    uint32_t subresource, const void *source, uint32_t row_pitch,
    uint32_t slice_pitch)
{
    log_info("XGTextureComputer::CopyIntoSubresource: caller=%p object=%p "
             "dst=%p src=%p plane=%u subresource=%u row_pitch=%u slice_pitch=%u",
             __builtin_return_address(0), (void *)self, destination, source,
             plane, subresource, row_pitch, slice_pitch);
    if (!self || !destination || !source)
        PATCH_RETURN_ERROR(E_POINTER);

    int saved_errno = errno;
    xg_dump_texture_source(self, source, plane, subresource, row_pitch, slice_pitch);
    errno = saved_errno;

    if (self->desc.dimension == 4 && self->desc.layout == 0x105) {
        int32_t hr = xg_copy_volume_rgba16(&self->desc, destination, plane,
                                           subresource, source, row_pitch, slice_pitch);
        if (hr != S_OK) {
            log_err("XG volume copy: failed HRESULT=%#x (destination may be partially modified)", (unsigned)hr);
            PATCH_RETURN_ERROR(hr);
        }
        return S_OK;
    }
    struct xg_texture_layout l;
    if (!xg_compute_texture_layout(&self->desc, &l)) {
        xg_log_unsupported("CopyIntoSubresource", &self->desc);
        PATCH_RETURN_ERROR(E_NOTIMPL);
    }
    if (plane != 0 || subresource >= l.mip_levels * l.array_size)
        PATCH_RETURN_ERROR(E_INVALIDARG);
    if (self->desc.dimension == 4) {
        const char *disabled = getenv("LOADER_XG_DISABLE_COPY");
        if (disabled && !strcmp(disabled, "1"))
            PATCH_RETURN_ERROR(E_NOTIMPL);
        return xg_copy_linear_volume(&l, destination, source, row_pitch, slice_pitch, 1);
    }
    uint32_t slice = subresource / l.mip_levels;
    const struct xg_mip_layout *m = &l.mips[subresource % l.mip_levels];
    uint64_t source_span = (uint64_t)(m->blocks_y - 1u) * row_pitch + m->row_bytes;
    if (row_pitch < m->row_bytes || source_span > slice_pitch ||
        source_span > UINTPTR_MAX - (uintptr_t)source ||
        l.total_size > UINTPTR_MAX - (uintptr_t)destination)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    const char *disabled = getenv("LOADER_XG_DISABLE_COPY");
    if (disabled && strcmp(disabled, "1") == 0) {
        log_warn("XG copy: disabled by LOADER_XG_DISABLE_COPY");
        PATCH_RETURN_ERROR(E_NOTIMPL);
    }
    const char *enabled = getenv("LOADER_XG_SYNTHETIC_COPY");
    if (self->desc.layout == 0x10a && (!enabled || strcmp(enabled, "1") != 0)) {
        log_warn("XG copy: synthetic destination writes disabled; "
                 "set LOADER_XG_SYNTHETIC_COPY=1 only for controlled tests");
        PATCH_RETURN_ERROR(E_NOTIMPL);
    }

    uint64_t base_offset = (uint64_t)slice * l.array_stride + m->offset;
    /* Reject overlapping source and whole destination resource. The guest
     * API is expected to provide separate source and destination buffers. */
    uintptr_t dst_base = (uintptr_t)destination, src_base = (uintptr_t)source;
    if (src_base < dst_base + l.total_size && dst_base < src_base + source_span)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    uint8_t *tile_data = NULL;
    if (m->packed && self->desc.layout == 0x105) {
        /* Tail levels share a tile. Write only this mip's swizzled blocks;
         * clearing the entire tile would destroy its neighboring mips. */
        unsigned bits;
        const int8_t *pat = xg_swizzle_pattern(self->desc.layout, l.block_bytes, &bits);
        if (!pat)
            PATCH_RETURN_ERROR(E_NOTIMPL);
        uint8_t row[4096];
        for (uint32_t y = 0; y < m->blocks_y; ++y) {
            struct iovec local = {row, m->row_bytes};
            struct iovec remote = {(void *)(src_base + (uint64_t)y * row_pitch), m->row_bytes};
            ssize_t got;
            do {
                got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
            } while (got < 0 && errno == EINTR);
            if (got != (ssize_t)m->row_bytes)
                goto copy_failed;
            for (uint32_t x = 0; x < m->blocks_x; ++x) {
                uint32_t at = xg_swizzle_offset(pat, bits, m->tail_x + x, m->tail_y + y);
                if (at < m->offset || at - m->offset + l.block_bytes > m->size ||
                    !xg_copy_span((void *)(dst_base + base_offset + at - m->offset),
                                  row + x * l.block_bytes, l.block_bytes))
                    goto copy_failed;
            }
        }
        goto copied;
    }
    if (l.tiled && self->desc.layout != 0x10a) {
        unsigned bits;
        const int8_t *pattern = xg_swizzle_pattern(self->desc.layout, l.block_bytes, &bits);
        if (!pattern)
            PATCH_RETURN_ERROR(E_NOTIMPL);
        uint8_t row_data[4096];
        tile_data = malloc(l.tile_bytes);
        if (!tile_data)
            PATCH_RETURN_ERROR((int32_t)0x8007000eu);
        for (uint32_t ty = 0; ty < m->height_in_tiles; ++ty) {
            for (uint32_t tx = 0; tx < m->width_in_tiles; ++tx) {
                uint32_t x0 = tx * l.tile_blocks_x, y0 = ty * l.tile_blocks_y;
                uint32_t cols = x0 < m->blocks_x ? m->blocks_x - x0 : 0;
                uint32_t rows = y0 < m->blocks_y ? m->blocks_y - y0 : 0;
                if (!cols)
                    rows = 0;
                if (cols > l.tile_blocks_x)
                    cols = l.tile_blocks_x;
                if (rows > l.tile_blocks_y)
                    rows = l.tile_blocks_y;
                memset(tile_data, 0, l.tile_bytes);
                for (uint32_t y = 0; y < rows; ++y) {
                    size_t bytes = (size_t)cols * l.block_bytes;
                    struct iovec local = {row_data, bytes};
                    struct iovec remote = {(void *)(src_base + (uint64_t)(y0 + y) * row_pitch +
                                                    (uint64_t)x0 * l.block_bytes),
                                           bytes};
                    ssize_t got;
                    do {
                        got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
                    } while (got < 0 && errno == EINTR);
                    if (got != (ssize_t)bytes)
                        goto copy_failed;
                    for (uint32_t x = 0; x < cols; ++x) {
                        uint32_t off = xg_swizzle_offset(pattern, bits, x, y);
                        if (off + l.block_bytes > l.tile_bytes)
                            goto copy_failed;
                        memcpy(tile_data + off, row_data + (size_t)x * l.block_bytes, l.block_bytes);
                    }
                }
                uint64_t off = ((uint64_t)ty * m->width_in_tiles + tx) * l.tile_bytes;
                if (off + l.tile_bytes > m->size ||
                    !xg_copy_span((void *)(dst_base + base_offset + off), tile_data, l.tile_bytes))
                    goto copy_failed;
            }
        }
        goto copied;
    }

    for (uint32_t y = 0; y < m->blocks_y; ++y) {
        uint64_t src_row = (uint64_t)y * row_pitch;
        if (!l.tiled || m->packed) {
            uint64_t off = (uint64_t)y * m->row_pitch;
            if (off + m->row_bytes > m->size ||
                !xg_copy_span((void *)(dst_base + base_offset + off),
                              (const void *)(src_base + src_row), m->row_bytes))
                goto copy_failed;
        } else {
            /* Software tile-major layout with row-major blocks inside each
             * tile. This is NOT Scarlett swizzling and cannot feed real GPU
             * texture sampling without a conversion/backend. */
            uint32_t ty = y / l.tile_blocks_y;
            uint32_t iy = y % l.tile_blocks_y;
            for (uint32_t x = 0; x < m->blocks_x;) {
                uint32_t tx = x / l.tile_blocks_x;
                uint32_t count = m->blocks_x - x;
                if (count > l.tile_blocks_x)
                    count = l.tile_blocks_x;
                uint64_t tile = (uint64_t)ty * m->width_in_tiles + tx;
                uint64_t off = tile * XG_TILE_BYTES +
                               (uint64_t)iy * l.tile_blocks_x * l.block_bytes;
                uint32_t bytes = count * l.block_bytes;
                if (off + bytes > m->size ||
                    !xg_copy_span((void *)(dst_base + base_offset + off),
                                  (const void *)(src_base + src_row +
                                                 (uint64_t)x * l.block_bytes),
                                  bytes))
                    goto copy_failed;
                x += count;
            }
        }
    }
copied:
    free(tile_data);
    log_info("XG copy: slice=%u mip=%u offset=0x%llx bytes=0x%llx "
             "layout=%#x backing=%s total=0x%llx",
             slice, subresource % l.mip_levels,
             (unsigned long long)base_offset,
             (unsigned long long)((uint64_t)m->row_bytes * m->blocks_y),
             self->desc.layout, self->desc.layout == 0x10a ? "synthetic" : l.tiled ? "GFX10.3 non-XOR"
                                                                                   : "linear",
             (unsigned long long)l.total_size);
    return S_OK;

copy_failed:
    {
        int failure = errno;
        free(tile_data);
        errno = failure;
    }
    log_err("XG copy: destination/source write failed subresource=%u errno=%d "
            "(destination may be partially modified)",
            subresource, errno);
    PATCH_RETURN_ERROR(E_INVALIDARG);
}

/* Slot 6, XGTextureAddressComputer::GetTexelElementOffsetBytes.
 * Coordinates are storage elements (4x4 blocks for BC formats), not bytes.
 * Use the same backing equations as CopyIntoSubresource. Unsupported
 * hardware layouts deliberately stop discovery rather than return an offset
 * the guest could dereference without checking. */
static uint64_t PE_MS_ABI texture_computer_get_element_offset(
    struct xg_texture_computer *self, uint32_t plane, uint32_t mip,
    uint64_t x, uint32_t y, uint32_t slice, uint32_t sample, void *auxiliary)
{
    if (!self || plane || sample || auxiliary)
        goto unsupported;
    const struct xg_resource_desc *d = &self->desc;
    if (d->dimension == 4 && d->layout == 0x105) {
        /* Same observed thick-tile profile as xg_copy_volume_rgba16. */
        if (d->format != 10 || d->mip_levels != 1 || mip ||
            d->sample_count != 1 || d->sample_quality || (d->flags & 3u) ||
            !d->width || d->width > 2048 || !d->height || d->height > 2048 ||
            !d->depth_or_array_size || d->depth_or_array_size > 2048)
            goto unsupported;
        if (x >= d->width || y >= d->height || slice >= d->depth_or_array_size)
            return UINT64_MAX;
        uint64_t nx = (d->width + 7) / 8, ny = (d->height + 7) / 8;
        return (((uint64_t)(slice / 8) * ny + y / 8) * nx + x / 8) * 4096 +
               xg_volume_4k_offset((uint32_t)x % 8, y % 8, slice % 8);
    }
    struct xg_texture_layout l;
    if (!xg_compute_texture_layout(d, &l) || d->sample_quality)
        goto unsupported;
    if (d->layout == 0x10a) {
        /* The synthetic tile-major layout is not hardware addressing. Match
         * the existing opt-in policy of CopyIntoSubresource. */
        const char *enabled = getenv("LOADER_XG_SYNTHETIC_COPY");
        if (!enabled || strcmp(enabled, "1"))
            goto unsupported;
    }
    if (d->dimension == 4) {
        const struct xg_mip_layout *m = &l.mips[0];
        if (mip || slice >= m->depth || x >= m->blocks_x || y >= m->blocks_y)
            return UINT64_MAX;
        return m->offset + (uint64_t)slice * m->slice_size +
               (uint64_t)y * m->row_pitch + x * l.block_bytes;
    }
    if (mip >= l.mip_levels || slice >= l.array_size)
        return UINT64_MAX;
    const struct xg_mip_layout *m = &l.mips[mip];
    if (x >= m->blocks_x || y >= m->blocks_y)
        return UINT64_MAX;
    uint64_t off;
    if (m->packed && d->layout == 0x105) {
        unsigned bits;
        const int8_t *pat = xg_swizzle_pattern(d->layout, l.block_bytes, &bits);
        if (!pat)
            goto unsupported;
        uint32_t at = xg_swizzle_offset(pat, bits, m->tail_x + (uint32_t)x, m->tail_y + y);
        if (at < m->offset)
            goto unsupported;
        off = at - m->offset;
    } else if (!l.tiled || m->packed) {
        off = (uint64_t)y * m->row_pitch + x * l.block_bytes;
    } else {
        uint64_t tx = x / l.tile_blocks_x, ty = y / l.tile_blocks_y;
        uint32_t ix = (uint32_t)(x % l.tile_blocks_x), iy = y % l.tile_blocks_y;
        uint64_t intra;
        if (d->layout == 0x10a) {
            intra = ((uint64_t)iy * l.tile_blocks_x + ix) * l.block_bytes;
        } else {
            unsigned bits;
            const int8_t *pattern = xg_swizzle_pattern(d->layout, l.block_bytes, &bits);
            if (!pattern)
                goto unsupported;
            intra = xg_swizzle_offset(pattern, bits, ix, iy);
        }
        if (intra + l.block_bytes > l.tile_bytes)
            goto unsupported;
        off = (ty * m->width_in_tiles + tx) * l.tile_bytes + intra;
    }
    if (off > m->size || l.block_bytes > m->size - off)
        goto unsupported;
    uint64_t result = (uint64_t)slice * l.array_stride + m->offset + off;
    if (result > l.total_size || l.block_bytes > l.total_size - result)
        goto unsupported;
    return result;

unsupported:
    if (self)
        xg_log_unsupported("GetTexelElementOffsetBytes", &self->desc);
    log_err("XG slot 6: unsupported address query caller=%p plane=%u mip=%u "
            "x=%llu y=%u slice=%u sample=%u auxiliary=%p",
            __builtin_return_address(0), plane, mip, (unsigned long long)x,
            y, slice, sample, auxiliary);
    abort();
}

/* Scarlett slot 9 has an extra UINT before the source pointer, unlike
 * the currently observed slot 8 ABI. Only zero is understood here. */
static int xg_read_span(void *dst, const void *src, size_t n)
{
    struct iovec local = {dst, n}, remote = {(void *)src, n};
    ssize_t got;
    do {
        got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    } while (got < 0 && errno == EINTR);
    return got == (ssize_t)n;
}

static int32_t PE_MS_ABI texture_computer_copy_from(
    struct xg_texture_computer *self, void *destination, uint32_t plane,
    uint32_t subresource, uint32_t flags, const void *source,
    uint32_t row_pitch, uint32_t slice_pitch)
{
    log_info("XGTextureComputer::CopyFromSubresource: caller=%p object=%p "
             "dst=%p src=%p plane=%u subresource=%u flags=%#x row_pitch=%#x slice_pitch=%#x",
             __builtin_return_address(0), (void *)self, destination, source,
             plane, subresource, flags, row_pitch, slice_pitch);
    if (!self || !destination || !source)
        PATCH_RETURN_ERROR(E_POINTER);
    if (flags)
        PATCH_RETURN_ERROR(E_NOTIMPL);
    const struct xg_resource_desc *d = &self->desc;
    struct xg_texture_layout l;
    if (!xg_compute_texture_layout(d, &l) || d->sample_quality) {
        xg_log_unsupported("CopyFromSubresource", d);
        PATCH_RETURN_ERROR(E_NOTIMPL);
    }
    if (plane || subresource >= l.mip_levels * l.array_size)
        PATCH_RETURN_ERROR(E_INVALIDARG);
    const char *disabled = getenv("LOADER_XG_DISABLE_COPY");
    if (disabled && !strcmp(disabled, "1"))
        PATCH_RETURN_ERROR(E_NOTIMPL);
    const char *enabled = getenv("LOADER_XG_SYNTHETIC_COPY");
    if (d->layout == 0x10a && (!enabled || strcmp(enabled, "1")))
        PATCH_RETURN_ERROR(E_NOTIMPL);

    if (d->dimension == 4)
        return xg_copy_linear_volume(&l, destination, source, row_pitch, slice_pitch, 0);
    uint32_t slice = subresource / l.mip_levels;
    const struct xg_mip_layout *m = &l.mips[subresource % l.mip_levels];
    uint64_t span = (uint64_t)(m->blocks_y - 1u) * row_pitch + m->row_bytes;
    uint64_t base = (uint64_t)slice * l.array_stride + m->offset;
    uintptr_t dst = (uintptr_t)destination, src = (uintptr_t)source;
    /* slice_pitch is a stride, not proof of the actual allocation size.
     * Only touch the logical rows, never clear slice_pitch bytes. */
    if (row_pitch < m->row_bytes || span > slice_pitch ||
        span > UINTPTR_MAX - dst || l.total_size > UINTPTR_MAX - src ||
        base > l.total_size || m->size > l.total_size - base ||
        (dst < src + l.total_size && src < dst + span))
        PATCH_RETURN_ERROR(E_INVALIDARG);

    uint8_t *tile = NULL, *row = NULL;
    unsigned bits = 0;
    const int8_t *pat = NULL;
    if (l.tiled && d->layout != 0x10a) {
        pat = xg_swizzle_pattern(d->layout, l.block_bytes, &bits);
        if (!pat)
            PATCH_RETURN_ERROR(E_NOTIMPL);
    }

    if (m->packed && d->layout == 0x105) {
        /* Read just the selected mip's interval in its shared tail tile. */
        tile = malloc((size_t)m->size);
        row = malloc(m->row_bytes);
        if (!tile || !row)
            goto oom;
        if (!xg_read_span(tile, (const void *)(src + base), (size_t)m->size))
            goto failed;
        for (uint32_t y = 0; y < m->blocks_y; ++y) {
            for (uint32_t x = 0; x < m->blocks_x; ++x) {
                uint64_t at = xg_swizzle_offset(pat, bits, m->tail_x + x, m->tail_y + y);
                if (at < m->offset || at - m->offset > m->size ||
                    l.block_bytes > m->size - (at - m->offset))
                    goto failed;
                memcpy(row + (size_t)x * l.block_bytes, tile + at - m->offset,
                       l.block_bytes);
            }
            if (!xg_copy_span((void *)(dst + (uint64_t)y * row_pitch), row, m->row_bytes))
                goto failed;
        }
    } else if (!l.tiled || m->packed) {
        for (uint32_t y = 0; y < m->blocks_y; ++y) {
            uint64_t off = (uint64_t)y * m->row_pitch;
            if (off > m->size || m->row_bytes > m->size - off ||
                !xg_copy_span((void *)(dst + (uint64_t)y * row_pitch),
                              (const void *)(src + base + off), m->row_bytes))
                goto failed;
        }
    } else {
        /* One fault-aware read per tile, one write per valid row segment.
         * Invert the exact same swizzle used by CopyIntoSubresource. */
        tile = malloc(l.tile_bytes);
        row = malloc((size_t)l.tile_blocks_x * l.block_bytes);
        if (!tile || !row)
            goto oom;
        for (uint32_t ty = 0; ty < m->height_in_tiles; ++ty) {
            for (uint32_t tx = 0; tx < m->width_in_tiles; ++tx) {
                uint32_t x0 = tx * l.tile_blocks_x, y0 = ty * l.tile_blocks_y;
                if (x0 >= m->blocks_x || y0 >= m->blocks_y)
                    continue;
                uint32_t cols = m->blocks_x - x0, rows = m->blocks_y - y0;
                if (cols > l.tile_blocks_x)
                    cols = l.tile_blocks_x;
                if (rows > l.tile_blocks_y)
                    rows = l.tile_blocks_y;
                uint64_t off = ((uint64_t)ty * m->width_in_tiles + tx) * l.tile_bytes;
                if (off > m->size || l.tile_bytes > m->size - off ||
                    !xg_read_span(tile, (const void *)(src + base + off), l.tile_bytes))
                    goto failed;
                for (uint32_t y = 0; y < rows; ++y) {
                    for (uint32_t x = 0; x < cols; ++x) {
                        uint32_t at = pat ? xg_swizzle_offset(pat, bits, x, y) : (y * l.tile_blocks_x + x) * l.block_bytes;
                        if (at > l.tile_bytes || l.block_bytes > l.tile_bytes - at)
                            goto failed;
                        memcpy(row + (size_t)x * l.block_bytes, tile + at, l.block_bytes);
                    }
                    if (!xg_copy_span((void *)(dst + (uint64_t)(y0 + y) * row_pitch +
                                               (uint64_t)x0 * l.block_bytes),
                                      row,
                                      (size_t)cols * l.block_bytes))
                        goto failed;
                }
            }
        }
    }
    free(row);
    free(tile);
    log_info("XG detile: slice=%u mip=%u offset=%#llx bytes=%#llx layout=%#x",
             slice, subresource % l.mip_levels, (unsigned long long)base,
             (unsigned long long)((uint64_t)m->row_bytes * m->blocks_y), d->layout);
    return S_OK;

oom:
    free(row);
    free(tile);
    PATCH_RETURN_ERROR(E_OUTOFMEMORY);
failed:
    free(row);
    free(tile);
    log_err("XG detile failed: subresource=%u (destination may be partially modified)",
            subresource);
    PATCH_RETURN_ERROR(E_INVALIDARG);
}

static const uintptr_t texture_computer_vtable[32] = {
    [1] = (uintptr_t)texture_computer_release,
    [2] = (uintptr_t)texture_computer_get_resource_layout,
    [6] = (uintptr_t)texture_computer_get_element_offset,
    [8] = (uintptr_t)texture_computer_copy_into,
    [9] = (uintptr_t)texture_computer_copy_from,
    [10] = (uintptr_t)texture_computer_get_resource_tiling,
};

static int32_t PE_MS_ABI XGCreateTextureComputer(
    const struct xg_resource_desc *desc,
    void **out)
{
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (!desc)
        PATCH_RETURN_ERROR(E_POINTER);

    struct xg_texture_computer *computer =
        calloc(1, sizeof(*computer));

    if (!computer)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    computer->vtable = texture_computer_vtable;
    computer->desc = *desc;

    *out = computer;

    log_info(
        "XGCreateTextureComputer: caller=%p "
        "object=%p width=%llu height=%u "
        "format=%u mips=%u layout=0x%x dimension=%u array/depth=%u samples=%u flags=%#x alignment=%#llx",
        __builtin_return_address(0),
        (void *)computer,
        (unsigned long long)desc->width,
        desc->height,
        desc->format,
        (unsigned)desc->mip_levels,
        desc->layout, desc->dimension, (unsigned)desc->depth_or_array_size,
        desc->sample_count, desc->flags, (unsigned long long)desc->alignment);

    return S_OK;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("xg_xs.dll", "XGSuggestSwizzleMode", XGSuggestSwizzleMode, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xg_xs.dll", "XGCreateTextureComputer", XGCreateTextureComputer, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
