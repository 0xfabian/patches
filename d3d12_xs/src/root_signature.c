#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/root_signature.h"

struct rs_guest_param {
    uint32_t type, pad;
    union {
        struct {
            uint32_t count, pad;
            const uint32_t *ranges;
        } table;
        uint32_t words[4];
    } u;
    uint32_t visibility, pad2;
};

_Static_assert(sizeof(struct rs_guest_param) == 32, "root parameter ABI");

static uint32_t PE_MS_ABI rs_add(struct rs_blob *b)
{
    return atomic_fetch_add(&b->refs, 1) + 1;
}

static uint32_t PE_MS_ABI rs_release(struct rs_blob *b)
{
    unsigned n = atomic_fetch_sub(&b->refs, 1) - 1;
    if (!n)
        free(b);
    return n;
}

static int32_t PE_MS_ABI rs_query(struct rs_blob *b, const void *iid, void **out)
{
    static const uint8_t unknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
    static const uint8_t blob[16] = {0x08, 0xfb, 0xa5, 0x8b, 0x95, 0x51, 0xe2, 0x40, 0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02};
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (!iid || (!iid_equal(iid, unknown) && !iid_equal(iid, blob)))
        return E_NOINTERFACE;
    *out = b;
    rs_add(b);
    return S_OK;
}

static void *PE_MS_ABI rs_pointer(struct rs_blob *b)
{
    return b->data;
}

static size_t PE_MS_ABI rs_size(struct rs_blob *b)
{
    return b->length;
}

static const struct rs_blob_vtable rs_vtable = {rs_query, rs_add, rs_release, rs_pointer, rs_size};

/* Standard MD5 compression, with DXBC container's different final padding.
 * DWORDs in these containers are little-endian (the loader is x86-64 only). */
static void rs_hash_block(uint32_t state[4], const uint8_t bytes[64])
{
    static const uint32_t k[64] = {
        0xd76aa478u,
        0xe8c7b756u,
        0x242070dbu,
        0xc1bdceeeu,
        0xf57c0fafu,
        0x4787c62au,
        0xa8304613u,
        0xfd469501u,
        0x698098d8u,
        0x8b44f7afu,
        0xffff5bb1u,
        0x895cd7beu,
        0x6b901122u,
        0xfd987193u,
        0xa679438eu,
        0x49b40821u,
        0xf61e2562u,
        0xc040b340u,
        0x265e5a51u,
        0xe9b6c7aau,
        0xd62f105du,
        0x02441453u,
        0xd8a1e681u,
        0xe7d3fbc8u,
        0x21e1cde6u,
        0xc33707d6u,
        0xf4d50d87u,
        0x455a14edu,
        0xa9e3e905u,
        0xfcefa3f8u,
        0x676f02d9u,
        0x8d2a4c8au,
        0xfffa3942u,
        0x8771f681u,
        0x6d9d6122u,
        0xfde5380cu,
        0xa4beea44u,
        0x4bdecfa9u,
        0xf6bb4b60u,
        0xbebfbc70u,
        0x289b7ec6u,
        0xeaa127fau,
        0xd4ef3085u,
        0x04881d05u,
        0xd9d4d039u,
        0xe6db99e5u,
        0x1fa27cf8u,
        0xc4ac5665u,
        0xf4292244u,
        0x432aff97u,
        0xab9423a7u,
        0xfc93a039u,
        0x655b59c3u,
        0x8f0ccc92u,
        0xffeff47du,
        0x85845dd1u,
        0x6fa87e4fu,
        0xfe2ce6e0u,
        0xa3014314u,
        0x4e0811a1u,
        0xf7537e82u,
        0xbd3af235u,
        0x2ad7d2bbu,
        0xeb86d391u,
    };
    static const unsigned shifts[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
    uint32_t w[16];
    memcpy(w, bytes, 64);
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    for (unsigned i = 0; i < 64; i++) {
        uint32_t f;
        unsigned g;
        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) % 16;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3 * i + 5) % 16;
        } else {
            f = c ^ (b | ~d);
            g = (7 * i) % 16;
        }
        uint32_t t = a + f + k[i] + w[g];
        unsigned s = shifts[i / 16][i % 4];
        a = d;
        d = c;
        c = b;
        b += (t << s) | (t >> (32 - s));
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

static void rs_hash(const uint8_t *p, size_t n, uint32_t out[4])
{
    uint32_t bits = (uint32_t)n * 8, state[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    while (n >= 64) {
        rs_hash_block(state, p);
        p += 64;
        n -= 64;
    }
    uint8_t block[64] = {0};
    if (n >= 56) {
        memcpy(block, p, n);
        block[n] = 0x80;
        rs_hash_block(state, block);
        memset(block, 0, 64);
    } else {
        memcpy(block + 4, p, n);
        block[4 + n] = 0x80;
    }
    uint32_t end = (bits >> 2) | 1u;
    memcpy(block, &bits, 4);
    memcpy(block + 60, &end, 4);
    rs_hash_block(state, block);
    memcpy(out, state, 16);
}

int32_t PE_MS_ABI serialize_versioned_root_signature(const struct rs_guest_desc *d, struct rs_blob **out, struct rs_blob **diagnostic)
{
    if (diagnostic)
        *diagnostic = NULL;
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (!d || (d->version != 1 && d->version != 2) || d->count > 64 || d->samplers > 2048 || (d->count && !d->params) || (d->samplers && !d->static_samplers))
        return E_INVALIDARG;
    const struct rs_guest_param *params = d->params;
    unsigned range_words = d->version == 1 ? 5 : 6;
    size_t words = 6 + 3 * d->count;
    for (unsigned i = 0; i < d->count; i++) {
        const struct rs_guest_param *p = params + i;
        if (p->type > 4)
            return E_INVALIDARG;
        if (p->type == 0) {
            if (p->u.table.count > 65536 || (p->u.table.count && !p->u.table.ranges))
                return E_INVALIDARG;
            words += 2 + (size_t)p->u.table.count * range_words;
        } else
            words += p->type == 1 || d->version == 2 ? 3 : 2;
    }
    size_t sampler_off = words;
    words += (size_t)d->samplers * 13;
    if (words > SIZE_MAX / 4 - 11 || words > 16u * 1024u * 1024u / 4)
        return E_INVALIDARG;
    size_t bytes = (words + 11) * 4;
    struct rs_blob *b = calloc(1, sizeof(*b) + bytes);
    if (!b)
        return E_OUTOFMEMORY;
    b->vtable = &rs_vtable;
    atomic_init(&b->refs, 1);
    b->length = bytes;
    uint32_t *h = b->data, *r = h + 11;
    h[0] = 0x43425844;
    h[5] = 1;
    h[6] = (uint32_t)bytes;
    h[7] = 1;
    h[8] = 36;
    h[9] = 0x30535452;
    h[10] = (uint32_t)words * 4;
    r[0] = d->version;
    r[1] = d->count;
    r[2] = 24;
    r[3] = d->samplers;
    r[4] = (uint32_t)sampler_off * 4;
    r[5] = d->flags;
    size_t cursor = 6 + 3 * d->count;
    for (unsigned i = 0; i < d->count; i++) {
        const struct rs_guest_param *p = params + i;
        uint32_t *head = r + 6 + i * 3;
        head[0] = p->type;
        head[1] = p->visibility;
        head[2] = (uint32_t)cursor * 4;
        if (p->type == 0) {
            r[cursor++] = p->u.table.count;
            r[cursor] = (uint32_t)(cursor + 1) * 4;
            cursor++;
            size_t n = (size_t)p->u.table.count * range_words;
            if (n)
                memcpy(r + cursor, p->u.table.ranges, n * 4);
            cursor += n;
        } else {
            unsigned n = p->type == 1 || d->version == 2 ? 3 : 2;
            memcpy(r + cursor, p->u.words, n * 4);
            cursor += n;
        }
    }
    if (d->samplers)
        memcpy(r + sampler_off, d->static_samplers, (size_t)d->samplers * 52);
    rs_hash((uint8_t *)h + 20, bytes - 20, h + 1);
    *out = b;
    return S_OK;
}

uint32_t blob_word(const uint8_t *bytes)
{
    uint32_t value;
    memcpy(&value, bytes, sizeof(value));
    return value;
}

int32_t PE_MS_ABI device_create_root_signature(struct xbox_device *device,
                                               uint32_t mask,
                                               const uint8_t *bytes,
                                               size_t size,
                                               const uint8_t *iid,
                                               void **out)
{
    static const uint8_t signature_iid[] = {
        0x66,
        0x6b,
        0x4a,
        0xc5,
        0xdf,
        0x72,
        0xe8,
        0x4e,
        0x8b,
        0xe5,
        0xa9,
        0x46,
        0xa1,
        0x42,
        0x92,
        0x14,
    };

    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (iid == NULL || bytes == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, signature_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if (mask > 1 || size < 36 || size > SIZE_MAX - sizeof(struct xbox_root_signature) ||
        memcmp(bytes, "DXBC", 4) != 0 || blob_word(bytes + 24) != size ||
        blob_word(bytes + 28) != 1)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    size_t chunk = blob_word(bytes + 32);

    if (chunk < 36 || chunk > size - 8 || memcmp(bytes + chunk, "RTS0", 4) != 0 ||
        blob_word(bytes + chunk + 4) != size - chunk - 8 || size - chunk - 8 < 24)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    struct xbox_root_signature *signature = (struct xbox_root_signature *)com_create(
        sizeof(*signature) + size, "RootSignature", iid, &device->base, false);

    if (signature == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    memcpy(signature->bytes, bytes, size);
    signature->size = size;
    *out = signature;
    log_dbg("CreateRootSignature: retained %zu serialized bytes", size);
    return S_OK;
}
