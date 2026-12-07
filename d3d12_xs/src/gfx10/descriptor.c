#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/gfx10/descriptor.h"

/* Discovery-only GFX10 buffer descriptors (V#), using the public AMD
 * SQ_BUF_RSRC fields and LLVM GFX10 format numbers. The GPU address is
 * currently a guest/host VA, NOT a Vulkan buffer device address. Do not
 * submit these directly to a real GPU. Image T# encoding is separate. */
bool gfx10_buffer_views_enabled(void)
{
    /* Enabled by default; explicit 0 retains the discovery-only path. */
    const char *v = getenv("LOADER_GFX10_BUFFER_VIEWS");
    return !v || strcmp(v, "0") != 0;
}

static bool gfx10_buffer_format(uint32_t dxgi, uint32_t *bytes, uint32_t *code)
{
    switch (dxgi) {
    case 2:
        *bytes = 16;
        *code = 77;
        return true; /* RGBA32_FLOAT */
    case 3:
        *bytes = 16;
        *code = 75;
        return true;
    case 4:
        *bytes = 16;
        *code = 76;
        return true;
    case 10:
        *bytes = 8;
        *code = 71;
        return true; /* RGBA16_FLOAT */
    case 12:
        *bytes = 8;
        *code = 69;
        return true; /* RGBA16_UINT */
    case 57:
        *bytes = 2;
        *code = 11;
        return true; /* R16_UINT */
    case 16:
        *bytes = 8;
        *code = 64;
        return true;
    case 17:
        *bytes = 8;
        *code = 62;
        return true;
    case 18:
        *bytes = 8;
        *code = 63;
        return true;
    case 36:
        *bytes = 4;
        *code = 27;
        return true; /* RG16_UINT */
    case 41:
        *bytes = 4;
        *code = 22;
        return true;
    case 42:
        *bytes = 4;
        *code = 20;
        return true;
    case 43:
        *bytes = 4;
        *code = 21;
        return true;
    default:
        return false;
    }
}

bool gfx10_build_buffer_view(const struct xbox_resource *resource,
                             uint32_t format,
                             uint32_t mapping,
                             uint64_t first,
                             uint32_t count,
                             uint32_t structure_stride,
                             uint32_t flags,
                             uint32_t words[8])
{
    if (!resource || resource->desc.dimension != 1 || !resource->gpu_address || !count ||
        !(mapping & 0x1000) || (mapping & ~0x1fffu))
        return false;

    uint32_t bytes, code, stride, records, oob;
    if (flags == 1 && format == 39 && structure_stride == 0) {
        /* Raw R32_TYPELESS: API elements are DWORDs; V# bounds are bytes. */
        if (count > UINT32_MAX / 4u)
            return false;
        bytes = 4;
        code = 22;
        stride = 0;
        records = count * 4u;
        oob = 3;
    } else if (flags == 0 && format == 0 && structure_stride && structure_stride <= 0x3fff &&
               !(structure_stride & 3u)) {
        /* Structured views use unformatted buffer operations. */
        bytes = structure_stride;
        code = 22;
        stride = bytes;
        records = count;
        oob = 0;
    } else if (flags == 0 && structure_stride == 0 && gfx10_buffer_format(format, &bytes, &code)) {
        stride = bytes;
        records = count;
        oob = 0;
    } else {
        return false;
    }

    uint64_t width = resource->desc.width;
    if (first > width / bytes)
        return false;
    uint64_t offset = first * bytes;
    uint64_t span = (uint64_t)count * bytes;
    if (span > width - offset || offset > UINT64_MAX - resource->gpu_address)
        return false;
    uint64_t va = resource->gpu_address + offset;
    if (va >= (UINT64_C(1) << 48) || span > (UINT64_C(1) << 48) - va)
        return false;

    uint32_t selectors = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t component = (mapping >> (3 * i)) & 7u;
        if (component > 5)
            return false;
        uint32_t selector = component < 4 ? component + 4 : component - 4;
        selectors |= selector << (3 * i);
    }

    memset(words, 0, 8 * sizeof(*words));
    words[0] = (uint32_t)va;
    words[1] = (uint32_t)(va >> 32) | (stride << 16);
    words[2] = records;
    words[3] = selectors | (code << 12) | (1u << 24) | (oob << 28);
    return true;
}

/* Experimental GFX10.3 T# descriptors for explicit, non-XOR
 * color surfaces (including 256-byte microtiled mip chains). References: Mesa gfx10-rsrc.json
 * (SQ_IMG_RSRC) and ac_descriptors.c (GFX10 texture descriptors and linear pitch). Guest VA is not
 * a Vulkan device address. Never submit these to a GPU. Layout 0, depth/stencil, MSAA and
 * macrotiled mip chains require additional surface metadata; do not guess their addressing or
 * compression. */
static bool gfx10_image_views_enabled(void)
{
    /* Enabled by default; explicit 0 retains the discovery-only path. */
    const char *v = getenv("LOADER_GFX10_IMAGE_VIEWS");
    return !v || strcmp(v, "0") != 0;
}

bool gfx10_image_format(uint32_t dxgi, uint32_t *bytes, uint32_t *code, uint32_t *channels)
{
    switch (dxgi) {
    case 2:
        *bytes = 16;
        *code = 77;
        *channels = 4;
        return true;
    case 10:
        *bytes = 8;
        *code = 71;
        *channels = 4;
        return true;
    case 16:
        *bytes = 8;
        *code = 64;
        *channels = 2;
        return true;
    case 26:
        *bytes = 4;
        *code = 43;
        *channels = 3;
        return true;
    case 28:
        *bytes = 4;
        *code = 56;
        *channels = 4;
        return true;
    case 29:
        *bytes = 4;
        *code = 130;
        *channels = 4;
        return true;
    case 49:
        *bytes = 2;
        *code = 14;
        *channels = 2;
        return true; /* RG8 UNORM */
    case 56:
        *bytes = 2;
        *code = 7;
        *channels = 1;
        return true; /* R16 UNORM */
    case 58:
        *bytes = 2;
        *code = 8;
        *channels = 1;
        return true; /* R16 SNORM */
    case 54:
        *bytes = 2;
        *code = 13;
        *channels = 1;
        return true; /* R16 FLOAT */
    case 35:
        *bytes = 4;
        *code = 23;
        *channels = 2;
        return true; /* RG16 UNORM */
    case 71:
        *bytes = 8;
        *code = 169;
        *channels = 4;
        return true;
    case 72:
        *bytes = 8;
        *code = 170;
        *channels = 4;
        return true;
    case 74:
        *bytes = 16;
        *code = 171;
        *channels = 4;
        return true;
    case 75:
        *bytes = 16;
        *code = 172;
        *channels = 4;
        return true;
    case 77:
        *bytes = 16;
        *code = 173;
        *channels = 4;
        return true;
    case 78:
        *bytes = 16;
        *code = 174;
        *channels = 4;
        return true;
    case 80:
        *bytes = 8;
        *code = 175;
        *channels = 1;
        return true;
    case 81:
        *bytes = 8;
        *code = 176;
        *channels = 1;
        return true;
    case 83:
        *bytes = 16;
        *code = 177;
        *channels = 2;
        return true;
    case 84:
        *bytes = 16;
        *code = 178;
        *channels = 2;
        return true;
    case 95:
        *bytes = 16;
        *code = 179;
        *channels = 3;
        return true;
    case 96:
        *bytes = 16;
        *code = 180;
        *channels = 3;
        return true;
    case 98:
        *bytes = 16;
        *code = 181;
        *channels = 4;
        return true;
    case 99:
        *bytes = 16;
        *code = 182;
        *channels = 4;
        return true;
    case 34:
        *bytes = 4;
        *code = 29;
        *channels = 2;
        return true;
    case 41:
        *bytes = 4;
        *code = 22;
        *channels = 1;
        return true;
    case 42:
        *bytes = 4;
        *code = 20;
        *channels = 1;
        return true;
    case 57:
        *bytes = 2;
        *code = 11;
        *channels = 1;
        return true;
    case 61:
    case 65:
        *bytes = 1;
        *code = 1;
        *channels = 1;
        return true;
    case 62:
        *bytes = 1;
        *code = 5;
        *channels = 1;
        return true;
    case 3:
        *bytes = 16;
        *code = 75;
        *channels = 4;
        return true;
    case 4:
        *bytes = 16;
        *code = 76;
        *channels = 4;
        return true;
    case 11:
        *bytes = 8;
        *code = 65;
        *channels = 4;
        return true;
    case 12:
        *bytes = 8;
        *code = 69;
        *channels = 4;
        return true;
    case 13:
        *bytes = 8;
        *code = 66;
        *channels = 4;
        return true;
    case 14:
        *bytes = 8;
        *code = 70;
        *channels = 4;
        return true;
    case 17:
        *bytes = 8;
        *code = 62;
        *channels = 2;
        return true;
    case 18:
        *bytes = 8;
        *code = 63;
        *channels = 2;
        return true;
    case 24:
        *bytes = 4;
        *code = 44;
        *channels = 4;
        return true;
    case 25:
        *bytes = 4;
        *code = 48;
        *channels = 4;
        return true;
    case 30:
        *bytes = 4;
        *code = 60;
        *channels = 4;
        return true;
    case 31:
        *bytes = 4;
        *code = 57;
        *channels = 4;
        return true;
    case 32:
        *bytes = 4;
        *code = 61;
        *channels = 4;
        return true;
    case 36:
        *bytes = 4;
        *code = 27;
        *channels = 2;
        return true;
    case 37:
        *bytes = 4;
        *code = 24;
        *channels = 2;
        return true;
    case 38:
        *bytes = 4;
        *code = 28;
        *channels = 2;
        return true;
    case 43:
        *bytes = 4;
        *code = 21;
        *channels = 1;
        return true;
    case 50:
        *bytes = 2;
        *code = 18;
        *channels = 2;
        return true;
    case 51:
        *bytes = 2;
        *code = 15;
        *channels = 2;
        return true;
    case 52:
        *bytes = 2;
        *code = 19;
        *channels = 2;
        return true;
    case 59:
        *bytes = 2;
        *code = 12;
        *channels = 1;
        return true;
    case 63:
        *bytes = 1;
        *code = 2;
        *channels = 1;
        return true;
    case 64:
        *bytes = 1;
        *code = 6;
        *channels = 1;
        return true;
    default:
        return false;
    }
}

/* GFX10 AddrLib ComputeSurfaceInfoMicroTiled: no packed mip tail;
 * each level is padded to a 256-byte microtile, smallest level first.
 * ShiftCeil dimensions are used for storage, not logical view dimensions.
 * Restricted here to uncompressed 2D color surfaces. */
bool gfx10_micro_mip_size(
    uint64_t width, uint32_t height, uint32_t bytes, uint32_t levels, uint64_t *out)
{
    static const uint8_t tw[] = {16, 16, 8, 8, 4};
    static const uint8_t th[] = {16, 8, 8, 4, 4};
    if (!width || width > 16384 || !height || height > 16384 || !bytes || bytes > 16 ||
        (bytes & (bytes - 1)) || !levels)
        return false;
    uint32_t extent = width > height ? (uint32_t)width : height;
    uint32_t max_levels = 1;
    while (extent > 1) {
        extent >>= 1;
        ++max_levels;
    }
    if (levels > max_levels)
        return false;
    unsigned b = (unsigned)__builtin_ctz(bytes);
    uint64_t total = 0, w = width, h = height;
    for (uint32_t i = 0; i < levels; ++i) {
        total += ((w + tw[b] - 1) / tw[b]) * ((h + th[b] - 1) / th[b]) * 256u;
        w = (w + 1) / 2;
        h = (h + 1) / 2;
    }
    *out = total;
    return true;
}

/* AddrLib Gfx10Lib::Block4K_Log2_3d: thick non-XOR 4 KiB blocks.
 * Single mip, uncompressed storage, bounded to D3D12 3D extents.
 * This describes allocation geometry, not a CPU swizzle implementation. */
bool gfx10_volume_4k_size(uint64_t width, uint32_t height, uint32_t depth, uint32_t bytes, uint64_t *out)
{
    static const uint8_t log2_block[5][3] = {{4, 4, 4}, {3, 4, 4}, {3, 4, 3}, {3, 3, 3}, {2, 3, 3}};
    if (!width || width > 2048 || !height || height > 2048 || !depth || depth > 2048 || !bytes ||
        bytes > 16 || (bytes & (bytes - 1)))
        return false;
    unsigned b = (unsigned)__builtin_ctz(bytes);
    uint32_t x = 1u << log2_block[b][0];
    uint32_t y = 1u << log2_block[b][1];
    uint32_t z = 1u << log2_block[b][2];
    *out = ((width + x - 1) / x) * ((height + y - 1) / y) * ((depth + z - 1) / z) * UINT64_C(4096);
    return true;
}

uint32_t gfx10_view_dword(const void *data, unsigned index)
{
    uint32_t value;
    memcpy(&value, (const uint8_t *)data + 4u * index, sizeof(value));
    return value;
}

/* Return a reason on failure, NULL on success. The union is decoded by
 * view dimension: in particular, unused UAV union words are not inputs. */
const char *gfx10_build_image_view(const struct xbox_resource *r,
                                   uint32_t format,
                                   uint32_t dim,
                                   uint32_t mapping,
                                   const void *data,
                                   bool uav,
                                   uint32_t words[8])
{
    if (!gfx10_image_views_enabled())
        return "image encoder disabled";
    if (!r || !data)
        return "missing image resource or view";
    const struct d3d12_resource_desc *d = &r->desc;
    if (d->layout == 0)
        return "opaque image layout";
    if (d->flags & 2u)
        return "depth stencil image";
    if (d->sample_count != 1 || dim == 6 || dim == 7)
        return "multisample image";
    bool volume = d->dimension == 4;
    if (volume && (dim != 8 || d->layout != 0x105 || d->mip_levels != 1 || (d->flags & 3u)))
        return "volume image layout";
    if (!d->mip_levels || d->mip_levels > 15 ||
        (d->mip_levels != 1 && (d->layout != 0x102 || (d->flags & 3u))))
        return "image mip chain layout";
    if (!volume &&
        (d->depth_or_array_size != 1 ||
         !((dim == 2 && d->dimension == 2 && d->height == 1) || (dim == 4 && d->dimension == 3))))
        return "image view dimension";

    uint32_t mode;
    if (d->layout == 0x100 || d->layout == 1)
        mode = 0;
    else if (d->layout == 0x102 && dim == 4)
        mode = 2;
    else if (d->layout == 0x105 && (dim == 4 || volume))
        mode = 5;
    else if (d->layout == 0x10a && dim == 4 && !volume)
        mode = 10;
    else
        return "unsupported image swizzle";

    uint32_t bytes, code, channels;
    if (format != d->format || !gfx10_image_format(format, &bytes, &code, &channels))
        return "unsupported image format";
    bool bc = code >= 169 && code <= 182;
    if (bc && (uav || volume || !mode))
        return "BC image layout unsupported";
    if (mode == 10 && (!bc || bytes != 16 || d->mip_levels != 1 || uav || (d->flags & 3u)))
        return "unverified 64K image layout";
    if (uav && (!(d->flags & 4u) || format == 29))
        return "unsupported image UAV format or flags";

    uint32_t mip = gfx10_view_dword(data, 0);
    if (mip >= d->mip_levels)
        return "image mip out of range";
    uint32_t last_mip = mip;
    uint32_t first_slice = 0, last_slice = 0;
    if (volume) {
        uint32_t depth = d->depth_or_array_size;
        if (!depth || depth > 2048)
            return "volume depth unsupported";
        last_slice = depth - 1;
        if (uav) {
            first_slice = gfx10_view_dword(data, 1);
            uint32_t count = gfx10_view_dword(data, 2);
            if (first_slice >= depth)
                return "volume first slice out of range";
            if (count == UINT32_MAX)
                count = depth - first_slice;
            if (!count || count > depth - first_slice)
                return "volume slice count out of range";
            last_slice = first_slice + count - 1;
        }
    }
    if (uav) {
        if (dim == 4 && gfx10_view_dword(data, 1))
            return "image plane unsupported";
    } else {
        uint32_t levels = gfx10_view_dword(data, 1);
        if (levels == UINT32_MAX)
            levels = d->mip_levels - mip;
        if (!levels || levels > d->mip_levels - mip)
            return "image mip range unsupported";
        last_mip = mip + levels - 1;
        if (dim == 4 && gfx10_view_dword(data, 2))
            return "image plane unsupported";
        uint32_t lod = gfx10_view_dword(data, dim == 4 ? 3 : 2);
        if (lod & 0x7fffffffu)
            return "image minimum LOD unsupported";
    }
    if (!(mapping & 0x1000u) || (mapping & ~0x1fffu))
        return "invalid image component mapping";

    uint32_t selectors = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t c = (mapping >> (3 * i)) & 7u, sel;
        if (c > 5)
            return "invalid image component selector";
        if (c >= 4)
            sel = c - 4; /* constant 0 / 1 */
        else if (format == 65)
            sel = c == 3 ? 4 : 0; /* A8 stored in R */
        else if (c < channels)
            sel = c + 4;
        else
            sel = c == 3 ? 1 : 0;
        selectors |= sel << (3 * i);
    }

    uint64_t va = r->gpu_address;
    uint64_t alignment = mode == 10 ? 65536 : mode == 5 ? 4096
                                                        : 256;
    if (!va || (va & (alignment - 1)) || va >= (UINT64_C(1) << 48))
        return "image address unsupported";
    if (!d->width || d->width > 16384 || !d->height || d->height > 16384)
        return "image extent unsupported";

    uint32_t width = (uint32_t)d->width;
    uint32_t height = d->height;
    uint32_t pitch = 0;
    uint64_t footprint;
    if (volume) {
        if (!gfx10_volume_4k_size(width, height, d->depth_or_array_size, bytes, &footprint))
            return "volume footprint unsupported";
    } else if (!mode) {
        pitch = ((width * bytes + 255u) & ~255u) / bytes;
        /* Restrict to low pitch bits; no GFX10.3 PITCH_MSB needed. */
        if (pitch > 8192)
            return "linear image pitch unsupported";
        footprint = (uint64_t)pitch * bytes * height;
    } else if (mode == 2) {
        if (bc) {
            unsigned b = (unsigned)__builtin_ctz(bytes);
            static const unsigned tw[] = {16, 16, 8, 8, 4}, th[] = {16, 8, 8, 4, 4};
            footprint = 0;
            unsigned w = width, h = height;
            for (unsigned m = 0; m < d->mip_levels; ++m) {
                unsigned ew = (w + 3) / 4, eh = (h + 3) / 4;
                footprint +=
                    (uint64_t)((ew + tw[b] - 1) / tw[b]) * ((eh + th[b] - 1) / th[b]) * 256;
                w = (w + 1) / 2;
                h = (h + 1) / 2;
            }
        } else if (!gfx10_micro_mip_size(width, height, bytes, d->mip_levels, &footprint))
            return "image mip footprint unsupported";
    } else if (mode == 10) {
        /* A 64 KiB tile holds 64x64 sixteen-byte BC blocks (256x256 texels). */
        footprint = (uint64_t)((width + 255u) / 256u) * ((height + 255u) / 256u) * 65536u;
    } else {
        static const uint8_t tw[2][5] = {{16, 16, 8, 8, 4}, {64, 64, 32, 32, 16}};
        static const uint8_t th[2][5] = {{16, 8, 8, 4, 4}, {64, 32, 32, 16, 16}};
        unsigned m = mode == 5, b = (unsigned)__builtin_ctz(bytes);
        unsigned ew = bc ? (width + 3) / 4 : width, eh = bc ? (height + 3) / 4 : height;
        footprint = (uint64_t)((ew + tw[m][b] - 1) / tw[m][b]) * ((eh + th[m][b] - 1) / th[m][b]) *
                    alignment;
    }
    if (footprint > (UINT64_C(1) << 48) - va || (r->owned_size && footprint > r->owned_size))
        return "image footprint out of bounds";

    uint32_t w = width - 1, h = height - 1;
    memset(words, 0, 8 * sizeof(*words));
    words[0] = (uint32_t)(va >> 8);
    words[1] = (uint32_t)(va >> 40) | (code << 20) | ((w & 3u) << 30);
    words[2] = (w >> 2) | (h << 14) | (1u << 31);
    /* Base VA and dimensions describe the entire surface, not the selected mip. */
    words[3] = selectors | (mip << 12) | (last_mip << 16) | (mode << 20) |
               ((volume     ? 10u
                 : dim == 2 ? 8u
                            : 9u)
                << 28);
    words[4] = volume ? (last_slice | (first_slice << 16)) : (mode ? 0 : pitch - 1);
    /* GFX10 ARRAY_PITCH bit 0 selects UAV slice semantics for 3D. */
    words[5] = (4u << 20) | ((d->mip_levels - 1u) << 4) | (volume && uav ? 1u : 0u);
    return NULL;
}

void gfx10_store_image_view(const char *kind, uint64_t destination, const uint32_t words[8])
{
    memcpy((void *)(uintptr_t)destination, words, 32);
    log_dbg("GFX10 image %s: dst=%#llx words=%08x %08x %08x %08x "
            "%08x %08x %08x %08x (experimental)",
            kind,
            (unsigned long long)destination,
            words[0],
            words[1],
            words[2],
            words[3],
            words[4],
            words[5],
            words[6],
            words[7]);
}

void gfx10_log_view(const char *kind,
                    const struct xbox_resource *r,
                    uint32_t format,
                    uint32_t dimension,
                    uint64_t destination,
                    const char *reason)
{
    const char *dbg = getenv("LOADER_UI_SHADER_DEBUG");
    if (dbg && !strcmp(dbg, "1") && r) {
        static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        static uint64_t keys[64];
        static unsigned used;
        uint64_t key = ((uint64_t)format << 32) | ((uint64_t)dimension << 24) | r->desc.layout;
        pthread_mutex_lock(&lock);
        unsigned i;
        for (i = 0; i < used; ++i)
            if (keys[i] == key)
                break;
        if (i == used && used < 64) {
            keys[used++] = key;
            log_dbg("UI shader image view rejected: %s format=%u dim=%u layout=%#x mips=%u "
                    "size=%llux%u",
                    reason,
                    format,
                    dimension,
                    r->desc.layout,
                    r->desc.mip_levels,
                    (unsigned long long)r->desc.width,
                    r->desc.height);
        }
        pthread_mutex_unlock(&lock);
    }
    log_err("Non-null %s encoding not implemented: reason=%s format=%u view_dim=%u "
            "resource_dim=%u resource_format=%u width=%llu height=%u depth=%u "
            "mips=%u layout=%#x resource_flags=%#x va=%#llx destination=%#llx",
            kind,
            reason,
            format,
            dimension,
            r ? r->desc.dimension : 0,
            r ? r->desc.format : 0,
            (unsigned long long)(r ? r->desc.width : 0),
            r ? r->desc.height : 0,
            r ? r->desc.depth_or_array_size : 0,
            r ? r->desc.mip_levels : 0,
            r ? r->desc.layout : 0,
            r ? r->desc.flags : 0,
            (unsigned long long)(r ? r->gpu_address : 0),
            (unsigned long long)destination);
}

const char *gfx10_build_raw_srv_x(const struct d3d12_resource_desc *description,
                                  const struct d3d12_raw_srv_desc_x *raw_view,
                                  uint32_t words[8])
{
    const struct d3d12_srv_desc *view = &raw_view->view;

    /* The encoder only needs resource metadata, not a COM object. Do not
     * register this temporary snapshot as an owned resource or allocate a
     * Vulkan image here: streaming may populate the guest VA later. */
    struct xbox_resource resource = {
        .gpu_address = raw_view->gpu_address,
        .desc = *description,
    };

    /* Buffer ABI verified at CreateRawSRVX for the 174 MiB raw arena:
     * FirstElement at +0x10, NumElements at +0x18, stride at +0x1c,
     * flags at +0x20, GPU VA at +0x28. Ignore union padding at +0x24.
     * Use the same validation and V# encoding as ordinary buffer SRVs. */
    if (description->dimension == 1 && view->dimension == 1) {
        if (!gfx10_buffer_views_enabled())
            return "buffer encoder disabled";
        if (!gfx10_build_buffer_view(&resource,
                                     view->format,
                                     view->component_mapping,
                                     view->data[0],
                                     (uint32_t)view->data[1],
                                     (uint32_t)(view->data[1] >> 32),
                                     gfx10_view_dword(view->data, 4),
                                     words))
            return "unsupported raw buffer profile";
        return NULL;
    }

    if (description->dimension != 3 || view->dimension != 4)
        return "unverified raw SRV dimension";

    /* Preserve the real T# address fields, not a private reference tag.
     * The guest can copy or update those fields after creation. Reads at
     * draw time resolve the current GPU VA through the device page map. */
    return gfx10_build_image_view(&resource,
                                  view->format,
                                  view->dimension,
                                  view->component_mapping,
                                  view->data,
                                  false,
                                  words);
}

bool native_format(unsigned code, unsigned *dx, unsigned *b, unsigned *channels, bool *bc)
{
    *bc = false;
    switch (code) {
    case 1:
        *dx = 61;
        *b = 1;
        *channels = 1;
        return true;
    case 7:
        *dx = 56;
        *b = 2;
        *channels = 1;
        return true;
    case 8:
        *dx = 58;
        *b = 2;
        *channels = 1;
        return true;
    case 13:
        *dx = 54;
        *b = 2;
        *channels = 1;
        return true;
    case 23:
        *dx = 35;
        *b = 4;
        *channels = 2;
        return true;
    case 14:
        *dx = 49;
        *b = 2;
        *channels = 2;
        return true;
    case 22:
        *dx = 41;
        *b = 4;
        *channels = 1;
        return true;
    case 29:
        *dx = 34;
        *b = 4;
        *channels = 2;
        return true;
    case 56:
        *dx = 28;
        *b = 4;
        *channels = 4;
        return true;
    case 64:
        *dx = 16;
        *b = 8;
        *channels = 2;
        return true;
    case 71:
        *dx = 10;
        *b = 8;
        *channels = 4;
        return true;
    case 77:
        *dx = 2;
        *b = 16;
        *channels = 4;
        return true;
    case 130:
        *dx = 29;
        *b = 4;
        *channels = 4;
        return true;
    case 169:
    case 170:
    case 171:
    case 172:
    case 173:
    case 174:
        *dx = 71 + 3 * ((code - 169) / 2) + ((code - 169) % 2);
        *b = code <= 170 ? 8 : 16;
        *channels = 4;
        *bc = true;
        return true;
    case 175:
        *dx = 80;
        *b = 8;
        *channels = 1;
        *bc = true;
        return true;
    case 176:
        *dx = 81;
        *b = 8;
        *channels = 1;
        *bc = true;
        return true;
    case 177:
        *dx = 83;
        *b = 16;
        *channels = 2;
        *bc = true;
        return true;
    case 178:
        *dx = 84;
        *b = 16;
        *channels = 2;
        *bc = true;
        return true;
    case 179:
    case 180:
        *dx = 95 + code - 179;
        *b = 16;
        *channels = 3;
        *bc = true;
        return true;
    case 181:
    case 182:
        *dx = 98 + code - 181;
        *b = 16;
        *channels = 4;
        *bc = true;
        return true;
    case 75:
        *dx = 3;
        *b = 16;
        *channels = 4;
        return true;
    case 76:
        *dx = 4;
        *b = 16;
        *channels = 4;
        return true;
    case 65:
        *dx = 11;
        *b = 8;
        *channels = 4;
        return true;
    case 69:
        *dx = 12;
        *b = 8;
        *channels = 4;
        return true;
    case 66:
        *dx = 13;
        *b = 8;
        *channels = 4;
        return true;
    case 70:
        *dx = 14;
        *b = 8;
        *channels = 4;
        return true;
    case 62:
        *dx = 17;
        *b = 8;
        *channels = 2;
        return true;
    case 63:
        *dx = 18;
        *b = 8;
        *channels = 2;
        return true;
    case 44:
        *dx = 24;
        *b = 4;
        *channels = 4;
        return true;
    case 48:
        *dx = 25;
        *b = 4;
        *channels = 4;
        return true;
    case 60:
        *dx = 30;
        *b = 4;
        *channels = 4;
        return true;
    case 57:
        *dx = 31;
        *b = 4;
        *channels = 4;
        return true;
    case 61:
        *dx = 32;
        *b = 4;
        *channels = 4;
        return true;
    case 27:
        *dx = 36;
        *b = 4;
        *channels = 2;
        return true;
    case 24:
        *dx = 37;
        *b = 4;
        *channels = 2;
        return true;
    case 28:
        *dx = 38;
        *b = 4;
        *channels = 2;
        return true;
    case 21:
        *dx = 43;
        *b = 4;
        *channels = 1;
        return true;
    case 18:
        *dx = 50;
        *b = 2;
        *channels = 2;
        return true;
    case 15:
        *dx = 51;
        *b = 2;
        *channels = 2;
        return true;
    case 19:
        *dx = 52;
        *b = 2;
        *channels = 2;
        return true;
    case 12:
        *dx = 59;
        *b = 2;
        *channels = 1;
        return true;
    case 5:
        *dx = 62;
        *b = 1;
        *channels = 1;
        return true;
    case 2:
        *dx = 63;
        *b = 1;
        *channels = 1;
        return true;
    case 6:
        *dx = 64;
        *b = 1;
        *channels = 1;
        return true;
    case 43:
        *dx = 26;
        *b = 4;
        *channels = 3;
        return true;
    case 20:
        *dx = 42;
        *b = 4;
        *channels = 1;
        return true;
    case 11:
        *dx = 57;
        *b = 2;
        *channels = 1;
        return true;
    default:
        return false;
    }
}
