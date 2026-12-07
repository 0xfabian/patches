#ifndef DEBUG_HUD_H
#define DEBUG_HUD_H

/* Host-only 5x7 bitmap text, emitted as ordinary colored triangle vertices.
 * No font library, texture atlas, guest memory or extra shader required. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

struct debug_hud_vertex {
    float x, y, z;
    uint32_t rgba;
    float u, v;
};
_Static_assert(sizeof(struct debug_hud_vertex) == 24, "replacement mode 1 vertex layout");

static const uint8_t debug_hud_font[36][7] = {
    {14, 17, 17, 31, 17, 17, 17}, {30, 17, 17, 30, 17, 17, 30}, /* A B */
    {14, 17, 16, 16, 16, 17, 14},
    {30, 17, 17, 17, 17, 17, 30},
    {31, 16, 16, 30, 16, 16, 31},
    {31, 16, 16, 30, 16, 16, 16},
    {14, 17, 16, 23, 17, 17, 15},
    {17, 17, 17, 31, 17, 17, 17},
    {14, 4, 4, 4, 4, 4, 14},
    {7, 2, 2, 2, 18, 18, 12},
    {17, 18, 20, 24, 20, 18, 17},
    {16, 16, 16, 16, 16, 16, 31},
    {17, 27, 21, 21, 17, 17, 17},
    {17, 25, 21, 19, 17, 17, 17},
    {14, 17, 17, 17, 17, 17, 14},
    {30, 17, 17, 30, 16, 16, 16},
    {14, 17, 17, 17, 21, 18, 13},
    {30, 17, 17, 30, 20, 18, 17},
    {15, 16, 16, 14, 1, 1, 30},
    {31, 4, 4, 4, 4, 4, 4},
    {17, 17, 17, 17, 17, 17, 14},
    {17, 17, 17, 17, 17, 10, 4},
    {17, 17, 17, 21, 21, 21, 10},
    {17, 17, 10, 4, 10, 17, 17},
    {17, 17, 10, 4, 4, 4, 4},
    {31, 1, 2, 4, 8, 16, 31},
    {14, 17, 19, 21, 25, 17, 14},
    {4, 12, 4, 4, 4, 4, 14}, /* 0 1 */
    {14, 17, 1, 2, 4, 8, 31},
    {30, 1, 1, 14, 1, 1, 30},
    {2, 6, 10, 18, 31, 2, 2},
    {31, 16, 16, 30, 1, 1, 30},
    {14, 16, 16, 30, 17, 17, 14},
    {31, 1, 2, 4, 8, 8, 8},
    {14, 17, 17, 14, 17, 17, 14},
    {14, 17, 17, 15, 1, 1, 14}};

static uint8_t debug_hud_row(unsigned char c, unsigned row)
{
    if (c >= 'a' && c <= 'z')
        c = (unsigned char)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z')
        return debug_hud_font[c - 'A'][row];
    if (c >= '0' && c <= '9')
        return debug_hud_font[26 + c - '0'][row];
    switch (c) {
    case ' ':
        return 0;
    case '.':
        return row == 6 ? 4 : 0;
    case ':':
        return row == 2 || row == 4 ? 4 : 0;
    case '-':
        return row == 3 ? 14 : 0;
    case '/':
        return (uint8_t)(1u << (row * 4 / 6));
    case '|':
        return 4;
    case '+':
        return row == 3 ? 31 : (row >= 1 && row <= 5 ? 4 : 0);
    case '(':
        return row == 0 || row == 6 ? 2 : 4;
    case ')':
        return row == 0 || row == 6 ? 8 : 4;
    case '_':
        return row == 6 ? 31 : 0;
    case '=':
        return row == 2 || row == 4 ? 31 : 0;
    default: {
        static const uint8_t q[7] = {14, 17, 1, 2, 4, 0, 4};
        return q[row];
    }
    }
}

struct debug_hud_builder {
    struct debug_hud_vertex *vertices;
    size_t count, capacity;
    unsigned width, height;
    int overflow;
};

static void debug_hud_rect(struct debug_hud_builder *b, unsigned x, unsigned y,
                           unsigned w, unsigned h, uint32_t color)
{
    if (x >= b->width || y >= b->height || !w || !h)
        return;
    if (w > b->width - x)
        w = b->width - x;
    if (h > b->height - y)
        h = b->height - y;
    if (b->vertices) {
        if (b->count > b->capacity || b->capacity - b->count < 6) {
            b->overflow = 1;
            return;
        }
        float l = 2.0f * (float)x / (float)b->width - 1.0f;
        float r = 2.0f * (float)(x + w) / (float)b->width - 1.0f;
        float t = 1.0f - 2.0f * (float)y / (float)b->height;
        float d = 1.0f - 2.0f * (float)(y + h) / (float)b->height;
        const struct debug_hud_vertex v[6] = {
            {l, t, 0, color, 0, 0}, {r, t, 0, color, 0, 0}, {l, d, 0, color, 0, 0}, {l, d, 0, color, 0, 0}, {r, t, 0, color, 0, 0}, {r, d, 0, color, 0, 0}};
        memcpy(b->vertices + b->count, v, sizeof(v));
    }
    b->count += 6;
}

/* Build twice: first count, then write exactly that many vertices. Horizontal
 * runs of set bits become a single quad; no per-character Vulkan commands. */
static size_t debug_hud_build(struct debug_hud_vertex *vertices, size_t capacity,
                              unsigned width, unsigned height,
                              const char *const *lines, size_t n)
{
    if (width < 64 || height < 32 || !n || n > 24)
        return 0;
    struct debug_hud_builder b = {vertices, 0, capacity, width, height, 0};
    /* One physical framebuffer pixel per bitmap font cell. */
    const unsigned scale = 1;
    size_t columns = 0;
    for (size_t i = 0; i < n; ++i) {
        size_t len = strlen(lines[i]);
        if (len > 80)
            len = 80;
        if (len > columns)
            columns = len;
    }
    unsigned margin = 4 * scale, padding = 4 * scale;
    size_t max_cols = (width > 2 * (margin + padding)) ? (width - 2 * (margin + padding)) / (6 * scale) : 0;
    if (columns > max_cols)
        columns = max_cols;
    if (!columns)
        return 0;
    unsigned panel_w = (unsigned)(columns * 6) * scale + 2 * padding;
    unsigned panel_h = (unsigned)(n * 9) * scale + 2 * padding;
    /* Straight-alpha dark panel; text is opaque. Packed low-byte R. */
    debug_hud_rect(&b, margin, margin, panel_w, panel_h, UINT32_C(0xe51a1410));
    for (size_t line = 0; line < n; ++line) {
        uint32_t color = line == 0 ? UINT32_C(0xffa4ef80) : UINT32_C(0xfff0eee8);
        for (size_t col = 0; col < columns && lines[line][col]; ++col) {
            for (unsigned row = 0; row < 7; ++row) {
                unsigned bits = debug_hud_row((unsigned char)lines[line][col], row);
                for (unsigned x = 0; x < 5;) {
                    if (!(bits & (16u >> x))) {
                        ++x;
                        continue;
                    }
                    unsigned end = x + 1;
                    while (end < 5 && (bits & (16u >> end)))
                        ++end;
                    debug_hud_rect(&b, margin + padding + ((unsigned)col * 6 + x) * scale,
                                   margin + padding + ((unsigned)line * 9 + row) * scale,
                                   (end - x) * scale, scale, color);
                    x = end;
                }
            }
        }
    }
    return b.overflow ? 0 : b.count;
}
#endif
