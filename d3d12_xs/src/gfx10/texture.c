#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/format.h"
#include "internal/gfx10/texture.h"
#include "internal/memory.h"

unsigned ui_tile_offset(unsigned mode, unsigned bytes, bool rbplus, unsigned x, unsigned y)
{
    static const int8_t display[5][8] = {{1, 2, 3, -2, -1, -3, 4, -4},
                                         {0, 1, 2, 3, -1, -2, -3, 4},
                                         {0, 0, 1, 2, -1, -2, -3, 3},
                                         {0, 0, 0, 1, -1, 2, 3, -2},
                                         {0, 0, 0, 0, 1, -1, 2, -2}};
    static const int8_t standard[5][12] = {{1, 2, 3, 4, -1, -2, -3, -4, -5, 5, -6, 6},
                                           {0, 1, 2, 3, -1, -2, -3, 4, -4, 5, -5, 6},
                                           {0, 0, 1, 2, -1, -2, -3, 3, -4, 4, -5, 5},
                                           {0, 0, 0, 1, -1, -2, 2, 3, -3, 4, -4, 5},
                                           {0, 0, 0, 0, -1, -2, 1, 2, -3, 3, -4, 4}};
    /* SW_64KB_D, 16-byte BC blocks: verified against a live 0x10a BC7
     * texture. The 64x64 block tile is row-major at the macro level.
     * Each address bit below is a single coordinate bit, no XOR. */
    if (mode == 10) {
        static const int8_t display64[12] = {1, -1, 2, -2, -3, 3, -4, 4, -5, 5, -6, 6};
        unsigned offset = 0;
        for (unsigned i = 0; i < 12; ++i) {
            int bit = display64[i];
            unsigned value = bit > 0 ? x >> (bit - 1) : y >> (-bit - 1);
            offset |= (value & 1u) << (i + 4);
        }
        return offset;
    }
    unsigned b = (unsigned)__builtin_ctz(bytes), n = mode == 2 ? 8 : 12, off = 0;
    const int8_t *pat = mode == 2 ? display[b] : standard[b];
    for (unsigned i = 0; i < n; ++i) {
        int bit = pat[i];
        if (mode == 2 && bytes == 4 && rbplus && i >= 6)
            bit = pat[13 - i];
        if (bit > 0)
            off |= ((x >> (bit - 1)) & 1u) << i;
        else if (bit < 0)
            off |= ((y >> (-bit - 1)) & 1u) << i;
    }
    return off;
}

/* Verified Xbox layouts 0x100/0x102/0x105, plus single-mip 16-byte BC
 * 0x10a (64 KiB display tiling). Opaque layout is never
 * interpreted as linear RAM. Width/height used for tile allocation are ceil
 * shifted; logical dimensions used by Vulkan are floor shifted. */
bool guest_texture_level_layout(unsigned width, unsigned height, unsigned levels,
                                unsigned mip, unsigned mode, unsigned bytes,
                                bool compressed, unsigned linear_pitch,
                                struct guest_texture_level *level)
{
    if (!width || !height || width > 16384 || height > 16384 || !levels || levels > 16 ||
        mip >= levels || !bytes || bytes > 16 || (bytes & (bytes - 1)) ||
        (mode != 0 && mode != 2 && mode != 5 && mode != 10))
        return false;
    if (mode == 10 && (!compressed || bytes != 16 || levels != 1))
        return false;
    memset(level, 0, sizeof(*level));
    level->width = image_mip_extent(width, mip);
    level->height = image_mip_extent(height, mip);
    if (!mode) {
        if (compressed || levels != 1 || mip || linear_pitch < width)
            return false;
        level->row_pitch = (size_t)linear_pitch * bytes;
        if (height > MAX_IMAGE_BYTES / level->row_pitch)
            return false;
        level->footprint = level->row_pitch * height;
        return true;
    }
    if (mode == 5 && levels != 1)
        return false;
    static const unsigned tile_widths[2][5] = {{16, 16, 8, 8, 4}, {64, 64, 32, 32, 16}};
    static const unsigned tile_heights[2][5] = {{16, 8, 8, 4, 4}, {64, 32, 32, 16, 16}};
    unsigned index = (unsigned)__builtin_ctz(bytes);
    if (mode == 10) {
        level->tile_width = 64;
        level->tile_height = 64;
        level->tile_bytes = 65536;
    } else {
        level->tile_width = tile_widths[mode == 5][index];
        level->tile_height = tile_heights[mode == 5][index];
        level->tile_bytes = mode == 5 ? 4096 : 256;
    }
    unsigned storage_width = width, storage_height = height;
    for (unsigned current = 0; current < levels; ++current) {
        unsigned elements_x = compressed ? (storage_width + 3u) / 4u : storage_width;
        unsigned elements_y = compressed ? (storage_height + 3u) / 4u : storage_height;
        unsigned columns = (elements_x + level->tile_width - 1u) / level->tile_width;
        unsigned rows = (elements_y + level->tile_height - 1u) / level->tile_height;
        uint64_t size = (uint64_t)columns * rows * level->tile_bytes;
        if (current == mip) {
            if (!size || size > MAX_IMAGE_BYTES)
                return false;
            level->footprint = (size_t)size;
            level->tile_columns = columns;
        } else if (current > mip) {
            level->offset += size;
        }
        storage_width = (storage_width + 1u) / 2u;
        storage_height = (storage_height + 1u) / 2u;
    }
    return level->footprint != 0;
}

bool detile_guest_level(struct xbox_device *device, uint64_t base,
                        const struct guest_texture_level *level, unsigned mode,
                        unsigned bytes, bool compressed, void *linear)
{
    if (!level->footprint || level->offset > UINT64_MAX - base ||
        level->footprint > UINT64_MAX - base - level->offset)
        return false;
    unsigned char *raw = malloc(level->footprint);
    if (!raw)
        return false;
    bool ok = native_guest_read(device, base + level->offset, raw, level->footprint);
    unsigned width = compressed ? (level->width + 3u) / 4u : level->width;
    unsigned height = compressed ? (level->height + 3u) / 4u : level->height;
    size_t row = (size_t)width * bytes;
    if (ok) {
        for (unsigned y = 0; y < height && ok; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                size_t position = ((size_t)(y / level->tile_height) * level->tile_columns +
                                   x / level->tile_width) *
                                      level->tile_bytes +
                                  ui_tile_offset(mode, bytes, true, x, y);
                if (position > level->footprint - bytes) {
                    ok = false;
                    break;
                }
                memcpy((char *)linear + (size_t)y * row + (size_t)x * bytes,
                       raw + position, bytes);
            }
        }
    }
    free(raw);
    return ok;
}
