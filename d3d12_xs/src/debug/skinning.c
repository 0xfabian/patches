#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/command_list.h"
#include "internal/debug/geometry.h"
#include "internal/debug/shader_dump.h"
#include "internal/debug/skinning.h"
#include "internal/memory.h"
#include "internal/vulkan/command.h"
#include "internal/vulkan/device.h"
#include "internal/vulkan/memory.h"
#include "replacement_cs.h"
#include "rage_mesh_debug.h"

/* Native position-only skinning for the geometry preview. The known direct
 * Family A bindings are captured at recording; producer execution, palette
 * staging and exact consumer resolution happen in guest queue submission order.
 * Each producer runs once and its native position buffer is retained until its
 * consumers retire. Family B uses a separate captured batched position ABI.
 * Neither path reproduces the original guest orientation UAV. */
#define SKIN_FAMILY_B_HASH UINT64_C(0x40e0db31b37693c8)
#define SKIN_FACE_HASH UINT64_C(0xaa20b54d7712cd51)

#define SKIN_MAX_VERTICES 65536u

#define SKIN_CACHE_SIZE 8192u

struct skin_result {
    struct skin_job job;
    struct upload_page *page;
    VkDeviceSize offset, bytes;
    uint64_t generation;
};

#define SKIN_CACHE_BYTES (128u * 1024u * 1024u)

static struct skin_result skin_jobs[SKIN_CACHE_SIZE];

static size_t skin_cache_bytes;

static uint64_t skin_generation;

static pthread_mutex_t skin_jobs_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t skin_pipeline_lock = PTHREAD_MUTEX_INITIALIZER;

static VkDescriptorSetLayout skin_set_layout;

static VkPipelineLayout skin_pipeline_layout;

static VkPipeline skin_pipeline;

static bool skin_pipeline_failed;

static atomic_uint skin_recorded;

static atomic_uint skin_matched;

static atomic_uint skin_rejected;

static atomic_uint skin_inferred;

static atomic_uint skin_missing;
static atomic_uint skin_face_issues[6];
static atomic_uint skin_face_modes[4];

bool skin_enabled(void)
{
    const char *s = getenv("LOADER_NATIVE_SKINNING");
    return geometry_debug_mode() && (!s || strcmp(s, "0"));
}

/* The permissive experiment preserves all byte-range checks. Setting this to
 * zero restores the original Family A layout/hash restrictions. */
static bool skin_permissive(void)
{
    const char *s = getenv("LOADER_NATIVE_SKINNING_PERMISSIVE");
    return !s || strcmp(s, "0");
}

static void skin_notice(atomic_uint *counter, const char *what, uint64_t hash, unsigned nvert)
{
    unsigned n = atomic_fetch_add_explicit(counter, 1, memory_order_relaxed) + 1;
    if (n <= 8 || !(n & (n - 1))) {
        if (hash == SKIN_FACE_HASH && counter == &skin_rejected)
            log_warn("[skinning] %s shader=%016llx vertices=%u total=%u", what, (unsigned long long)hash, nvert, n);
        else
            log_dbg("[skinning] %s shader=%016llx vertices=%u total=%u", what, (unsigned long long)hash, nvert, n);
    }
}

static bool skin_create_pipeline(void)
{
    pthread_mutex_lock(&skin_pipeline_lock);
    if (!skin_pipeline && !skin_pipeline_failed) {
        VkDescriptorSetLayoutBinding b[2] = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo sl = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                              .bindingCount = 2,
                                              .pBindings = b};
        VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                         .setLayoutCount = 1,
                                         .pSetLayouts = &skin_set_layout};
        VkShaderModule module = VK_NULL_HANDLE;
        VkShaderModuleCreateInfo sm = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                       .codeSize = sizeof(replacement_cs),
                                       .pCode = replacement_cs};
        if (VK(vkCreateDescriptorSetLayout(vulkan.device, &sl, NULL, &skin_set_layout)) &&
            VK(vkCreatePipelineLayout(vulkan.device, &pl, NULL, &skin_pipeline_layout)) &&
            VK(vkCreateShaderModule(vulkan.device, &sm, NULL, &module))) {
            VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                              .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                        .module = module,
                                                        .pName = "main"},
                                              .layout = skin_pipeline_layout};
            /* Avoid sharing the externally synchronized graphics pipeline cache. */
            if (!VK(vkCreateComputePipelines(vulkan.device, VK_NULL_HANDLE, 1, &ci, NULL, &skin_pipeline)))
                skin_pipeline = VK_NULL_HANDLE;
        }
        if (module)
            vkDestroyShaderModule(vulkan.device, module, NULL);
        if (!skin_pipeline) {
            if (skin_pipeline_layout)
                vkDestroyPipelineLayout(vulkan.device, skin_pipeline_layout, NULL);
            if (skin_set_layout)
                vkDestroyDescriptorSetLayout(vulkan.device, skin_set_layout, NULL);
            skin_pipeline_layout = VK_NULL_HANDLE;
            skin_set_layout = VK_NULL_HANDLE;
            skin_pipeline_failed = true;
        }
    }
    bool ok = skin_pipeline != VK_NULL_HANDLE;
    pthread_mutex_unlock(&skin_pipeline_lock);
    return ok;
}

static bool skin_bindless(struct xbox_command_list *list, uint32_t index,
                          struct geometry_debug_binding *out)
{
    for (unsigned i = 0; i < list->descriptor_heap_count && i < 2; i++) {
        const struct xbox_descriptor_heap *h = list->descriptor_heaps[i];
        if (!h || h->desc.type != 0 || h->increment_size != 32 || !h->memory ||
            index >= h->desc.num_descriptors || (uint64_t)index * 32u + 32u > h->memory_size)
            continue;
        return geometry_debug_read_binding((void *)list->base.parent, (uintptr_t)h->memory, index, out);
    }
    return false;
}

static bool skin_stream_valid(uint32_t p, uint32_t stride, uint32_t count, uint32_t bytes,
                              uint32_t min_offset)
{
    return stride && (p & 255u) == stride && !((p >> 8) & 3u) && (p >> 8) >= min_offset &&
           (uint64_t)(p >> 8) + (uint64_t)stride * count <= bytes;
}

/* Captured job records establish a nine-bit format and a DWORD offset.
 * Bit 9 is the low offset bit, not part of the stream format. */
static uint32_t skin_header_format(uint32_t word)
{
    return word & 0x1ffu;
}

static uint32_t skin_header_offset(uint32_t word)
{
    return (word >> 9u) * 4u;
}

/* Header format 0x42 is the captured packed 8-byte position; 0x63 is
 * the float3 position format already used by the geometry preview. */
static bool skin_position_valid(const uint32_t h[32], uint32_t p, uint32_t count,
                                uint32_t bytes, bool permissive)
{
    uint32_t fmt = skin_header_format(h[0]), stride = p & 255u;
    uint32_t min_offset = permissive && fmt == 0x63u ? 96u : 128u;
    if (skin_header_offset(h[0]) != p >> 8 || !skin_stream_valid(p, stride, count, bytes, min_offset))
        return false;
    return (fmt == 0x42u && stride == 8 && h[27] <= 2u) ||
           (permissive && fmt == 0x63u && stride == 12);
}

/* The 8-byte index layout is an experimental 4xuint16 interpretation. Only
 * admit it when the vertex header encodes an 8-byte stride and the offsets
 * agree with the dispatch; never infer an index stream from stride alone. */
static bool skin_pair_valid(const uint32_t h[32], const uint32_t v[7], unsigned set,
                            uint32_t count, uint32_t bytes, bool permissive)
{
    uint32_t wp = v[4 + 2 * set], ip = v[3 + 2 * set], is = ip & 255u;
    uint32_t wh = h[6 + set], ih = h[8 + set], fmt = skin_header_format(ih);
    uint32_t min_offset = permissive && (skin_header_format(h[0])) == 0x63u ? 96u : 128u;
    if (skin_header_format(wh) != 0x26u || skin_header_offset(wh) != (wp >> 8) || skin_header_offset(ih) != (ip >> 8) ||
        !skin_stream_valid(wp, 4, count, bytes, min_offset) ||
        !skin_stream_valid(ip, is, count, bytes, min_offset))
        return false;
    return (is == 4 && fmt == 0x25u) || (is == 16 && fmt == 0x8cu) ||
           (permissive && is == 8 && ((fmt >> 3) & 60u) == 8u);
}

static uint32_t skin_bone_index(const unsigned char *src, unsigned stride, unsigned lane)
{
    if (stride == 4)
        return src[lane];
    if (stride == 8) {
        uint16_t b;
        memcpy(&b, src + lane * 2u, 2);
        return b & 4095u;
    }
    uint32_t b;
    memcpy(&b, src + lane * 4u, 4);
    return b & 4095u;
}

/* Family B, original ISA 0x64..0xd0: scan 176-byte records selected
 * by root constants 0/1. This decoder handles the bit-1-clear position
 * path (0x150..0x168, 0x18e8..0x1900): no remap/auxiliary deformation.
 * Matrix base is record+0x38, and a float bone bias at +0x74 is added
 * before masking to 12 bits. The shader writes only the current position. */
static bool skin_b_decode_record(struct xbox_device *dev, const uint32_t w[44],
                                 uint64_t lanes, const struct geometry_debug_binding *src,
                                 const struct geometry_debug_binding *mat,
                                 const uint32_t h[32], struct skin_job *j)
{
    uint32_t n = w[17];
    if (!n || n > SKIN_MAX_VERTICES || (uint64_t)w[16] + n > lanes ||
        !src->va || src->encoding != 0x31016facu || src->bytes < 128 ||
        src->bytes > 16u * 1024u * 1024u || src->va > UINT64_MAX - src->bytes ||
        !mat->va || mat->stride != 48 || w[14] >= mat->count ||
        mat->va > UINT64_MAX - mat->bytes)
        return false;
    uint32_t stream[7] = {0};
    /* Original record offsets: position +0, index0 +24, weight0 +32,
     * index1 +40, weight1 +48. Normal at +8 is not read by this preview. */
    const unsigned field[5] = {0, 6, 8, 10, 12}, dst[5] = {0, 3, 4, 5, 6};
    bool second = w[11] != 0;
    if (!w[7] || w[9] != 4 || (second && w[13] != 4) ||
        (!second && w[13] != 0))
        return false;
    for (unsigned k = 0; k < (second ? 5u : 3u); k++) {
        unsigned f = field[k];
        if (w[f] > 0xffffffu || w[f + 1] > 255u)
            return false;
        stream[dst[k]] = (w[f] << 8) | w[f + 1];
    }
    if (!skin_position_valid(h, stream[0], n, (uint32_t)src->bytes, true))
        return false;
    for (unsigned k = 0; k < (second ? 2u : 1u); k++)
        if (!skin_pair_valid(h, stream, k, n, (uint32_t)src->bytes, true))
            return false;
    float bias;
    memcpy(&bias, w + 29, 4);
    if (!isfinite(bias) || bias < 0.0f || (double)bias >= 4294967296.0)
        return false;
    *j = (struct skin_job){.dev = dev, .hash = SKIN_FAMILY_B_HASH, .vertex = src->va, .matrices = mat->va, .allocation = 0, .palette = {w[14], 0}, .remap_base = UINT32_MAX, .count = n, .input_bytes = (uint32_t)src->bytes, .matrix_count = mat->count, .influences = second ? 8u : 4u, .bone_bias = (uint32_t)bias};
    memcpy(j->stream, stream, sizeof(stream));
    return true;
}

static unsigned skin_job_slot(const struct skin_job *j)
{
    uint64_t h = (j->vertex >> 4) ^ ((uint64_t)j->allocation * UINT64_C(0x9e3779b97f4a7c15)) ^
                 ((uint64_t)j->palette[0] << 16) ^ j->palette[1] ^
                 ((uint64_t)j->remap_base * UINT64_C(0xd6e8feb86659fd93)) ^ (uintptr_t)j->dev;
    h ^= h >> 33;
    h *= UINT64_C(0xff51afd7ed558ccd);
    h ^= h >> 33;
    return (unsigned)h & (SKIN_CACHE_SIZE - 1u);
}

static bool skin_same(const struct skin_job *a, const struct skin_job *b)
{
    return a->dev == b->dev && a->vertex == b->vertex && a->allocation == b->allocation &&
           a->palette[0] == b->palette[0] && a->palette[1] == b->palette[1] && a->remap_base == b->remap_base;
}

/* Cache owns only output pages, never entire producer command lists. The
 * original draw key is still the verified preview association, not a decoded
 * guest UAV address. All native queues share one VkQueue. */
static void skin_drop(unsigned i)
{
    struct skin_result *r = &skin_jobs[i];
    if (!r->page)
        return;
    if (--r->page->skin_cache_refs == 0)
        skin_cache_bytes -= r->page->size;
    upload_put(r->page);
    memset(r, 0, sizeof(*r));
}

void skin_forget_device(struct xbox_device *dev)
{
    pthread_mutex_lock(&skin_jobs_lock);
    for (unsigned i = 0; i < SKIN_CACHE_SIZE; ++i)
        if (skin_jobs[i].job.dev == dev)
            skin_drop(i);
    pthread_mutex_unlock(&skin_jobs_lock);
}

static void skin_invalidate(const struct skin_job *job)
{
    unsigned s = skin_job_slot(job);
    pthread_mutex_lock(&skin_jobs_lock);
    for (unsigned i = 0; i < 8; ++i) {
        unsigned k = (s + i) & (SKIN_CACHE_SIZE - 1u);
        if (skin_jobs[k].page && skin_same(&skin_jobs[k].job, job))
            skin_drop(k);
    }
    pthread_mutex_unlock(&skin_jobs_lock);
}

static void skin_remember(const struct skin_job *job, struct upload_page *page,
                          VkDeviceSize offset, VkDeviceSize bytes)
{
    unsigned s = skin_job_slot(job), victim = s;
    pthread_mutex_lock(&skin_jobs_lock);
    /* Find an existing exact key before considering any empty/old slot. */
    bool exact = false;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned k = (s + i) & (SKIN_CACHE_SIZE - 1u);
        if (skin_jobs[k].page && skin_same(&skin_jobs[k].job, job)) {
            if (!exact) {
                victim = k;
                exact = true;
            } else
                skin_drop(k);
        }
    }
    if (!exact)
        for (unsigned i = 0; i < 8; ++i) {
            unsigned k = (s + i) & (SKIN_CACHE_SIZE - 1u);
            if (!skin_jobs[k].page) {
                victim = k;
                break;
            }
            if (skin_jobs[k].generation < skin_jobs[victim].generation)
                victim = k;
        }
    skin_drop(victim);
    while (!page->skin_cache_refs && page->size > SKIN_CACHE_BYTES - skin_cache_bytes) {
        unsigned oldest = SKIN_CACHE_SIZE;
        for (unsigned i = 0; i < SKIN_CACHE_SIZE; ++i)
            if (skin_jobs[i].page && (oldest == SKIN_CACHE_SIZE ||
                                      skin_jobs[i].generation < skin_jobs[oldest].generation))
                oldest = i;
        if (oldest == SKIN_CACHE_SIZE)
            break;
        skin_drop(oldest);
    }
    if (page->skin_cache_refs || page->size <= SKIN_CACHE_BYTES - skin_cache_bytes) {
        upload_retain(page);
        if (page->skin_cache_refs++ == 0)
            skin_cache_bytes += page->size;
        skin_jobs[victim] = (struct skin_result){.job = *job, .page = page, .offset = offset, .bytes = bytes, .generation = ++skin_generation};
    }
    pthread_mutex_unlock(&skin_jobs_lock);
}

static bool skin_lookup(const struct skin_job *key, struct skin_result *out)
{
    unsigned s = skin_job_slot(key);
    bool found = false;
    pthread_mutex_lock(&skin_jobs_lock);
    for (unsigned i = 0; i < 8; i++) {
        const struct skin_result *r = &skin_jobs[(s + i) & (SKIN_CACHE_SIZE - 1u)];
        if (r->page && skin_same(&r->job, key) && r->job.count >= key->count &&
            (!found || r->generation > out->generation)) {
            *out = *r;
            found = true;
        }
    }
    if (found)
        upload_retain(out->page);
    pthread_mutex_unlock(&skin_jobs_lock);
    return found;
}

void skin_append_action(struct vulkan_command_segment *segment, struct skin_action *a)
{
    if (segment->skin_tail)
        segment->skin_tail->next = a;
    else
        segment->skin_head = a;
    segment->skin_tail = a;
    segment->work = true;
}

void skin_release_segment(struct vulkan_command_segment *segment)
{
    while (segment->skin_head) {
        struct skin_action *a = segment->skin_head;
        segment->skin_head = a->next;
        free(a);
    }
    while (segment->skin_page_refs) {
        struct skin_page_ref *r = segment->skin_page_refs;
        segment->skin_page_refs = r->next;
        upload_put(r->page);
        free(r);
    }
}

/* Direct dispatches supply the actual stream parameters, not guessed header
 * offsets. Validate every descriptor and stream before staging data. */
static bool skin_decode_job(struct xbox_command_list *list, uint32_t x, uint32_t y, uint32_t z,
                            struct skin_job *j)
{
    if (!skin_enabled() || list->closed || (list->desc.type != 0 && list->desc.type != 2) ||
        y != 1 || z != 1 || !x || !list->pipeline_state)
        return false;
    const struct com_object *obj = list->pipeline_state;
    if (!obj->name || strcmp(obj->name, "ComputePipelineStateX"))
        return false;
    const struct xbox_compute_pipeline_state *p = (const void *)obj;
    if (!p->parts[2].data || !p->parts[2].size)
        return false;
    const bool permissive = skin_permissive();
    const size_t shader_size = p->parts[2].size;
    bool known_size = false;
    switch (shader_size) {
    case 6272:
    case 8768:
    case 9600:
    case 12608:
    case 15040:
        known_size = true;
        break;
    default:
        break;
    }
    /* Try unknown direct-layout programs only in the experimental mode. The
     * actual descriptor and vertex stream signature must still match. */
    if (!known_size && (!permissive || shader_size > 65536u))
        return false;
    uint64_t hash = known_size ? shader_blob_hash(p->parts[2].data, shader_size) : 0;
    unsigned influences = 0;
    bool known = true;
    switch (hash) {
    case UINT64_C(0x4690a632f47c5160):
        influences = 4;
        break;
    case UINT64_C(0x8e2a7a0fbf1bae99):
        influences = 8;
        break;
    case UINT64_C(0x4826f3608437e78e):
    case UINT64_C(0x6cc9e302914ef4c0):
    case SKIN_FACE_HASH:
        break;
    default:
        known = false;
        break;
    }
    if (!known && !permissive)
        return false;
    const struct discovery_root_binding *r = list->graphics.compute;
    if (r[0].kind != DISCOVERY_ROOT_TABLE || r[1].kind != DISCOVERY_ROOT_TABLE)
        return false;
    struct xbox_device *dev = (void *)list->base.parent;
    struct geometry_debug_binding cb, mat, src, remap;
    uint32_t v[24];
    if (!geometry_debug_read_binding(dev, r[1].address, 8, &cb) || cb.encoding != 0x0002403cu || cb.bytes < 96 ||
        !native_guest_read(dev, cb.va, v, sizeof(v)) || !v[14] || v[14] > SKIN_MAX_VERTICES ||
        (uint64_t)x * 32u < v[14] || (!known && x != (v[14] + 31u) / 32u) || !v[13] ||
        !geometry_debug_read_binding(dev, r[0].address, 1, &mat) || mat.stride != 48 || !mat.count ||
        !skin_bindless(list, v[16], &src) || !src.va || src.encoding != 0x31016facu || src.bytes > 16u * 1024u * 1024u ||
        src.va > UINT64_MAX - src.bytes ||
        !skin_bindless(list, v[17], &remap) || !remap.va || remap.stride != 2 || !remap.count ||
        !mat.va || mat.va > UINT64_MAX - mat.bytes || remap.va > UINT64_MAX - remap.bytes ||
        v[12] >= remap.count || v[10] >= mat.count || v[11] >= mat.count)
        goto reject;
    uint32_t h[32];
    if (src.bytes < sizeof(h) || !native_guest_read(dev, src.va, h, sizeof(h)) ||
        !skin_position_valid(h, v[0], v[14], (uint32_t)src.bytes, permissive))
        goto reject;
    if (!hash)
        hash = shader_blob_hash(p->parts[2].data, shader_size);
    /* Family B uses a separate batched job ABI, not this direct CBV. */
    if (hash == UINT64_C(0x40e0db31b37693c8))
        return false;
    if (hash == SKIN_FACE_HASH) {
        influences = (v[23] & 1u) ? 8u : 4u;
        /* ISA 11bc/11f4: bit zero selects 8 rather than 4 influences.
         * Other flag bits do not select the position deformation mode. */
    }
    if (!influences) {
        bool second = v[5] && v[6];
        if (second && !skin_pair_valid(h, v, 1, v[14], (uint32_t)src.bytes, permissive)) {
            /* Auxiliary stream data is not a second influence set. This is
             * a position-only approximation; unknown programs must match both. */
            if (!permissive || !known)
                goto reject;
            second = false;
        }
        influences = second ? 8u : 4u;
    }
    for (unsigned set = 0; set < influences / 4; set++)
        if (!skin_pair_valid(h, v, set, v[14], (uint32_t)src.bytes, permissive))
            goto reject;
    if (!known)
        skin_notice(&skin_inferred, "inferred direct layout", hash, v[14]);
    *j = (struct skin_job){.dev = dev, .hash = hash, .vertex = src.va, .remap = remap.va, .matrices = mat.va, .allocation = v[13], .palette = {v[10], v[11]}, .remap_base = v[12], .count = v[14], .input_bytes = (uint32_t)src.bytes, .matrix_count = mat.count, .remap_count = remap.count, .influences = influences};
    memcpy(j->stream, v, sizeof(j->stream));
    if (hash == SKIN_FACE_HASH && (v[3] & 255u) == 16u) {
        /* The first index stream carries B6/54 tags. They are independent
         * of the number of bone influences. A zero descriptor is legal. */
        const uint64_t table = r[1].address;
        j->face_control_known = geometry_debug_read_binding(dev, table, 9, &j->face_control);
        geometry_debug_read_binding(dev, table, 5, &j->face_delta);
        geometry_debug_read_binding(dev, table, 0, &j->face_pose[0]);
        geometry_debug_read_binding(dev, table, 3, &j->face_pose[1]);
    }

    return true;
reject:
    if (known)
        skin_notice(&skin_rejected, "unsupported bindings", hash, 0);
    return false;
}

/* Native SSBO header word 18: 0 = base, 1 = additive float3,
 * 2 = additive packed, 3 = dual replacement. Words 19..22 hold
 * offset/length pairs in DWORDs. This is a private ABI, not a guest CBV. */
enum skin_face_mode {
    FACE_BASE,
    FACE_ADD_FLOAT,
    FACE_ADD_PACKED,
    FACE_REPLACE
};
struct skin_face_data {
    enum skin_face_mode mode;
    unsigned char *data[2];
    size_t bytes[2];
};
enum skin_face_issue {
    FACE_CONTROL,
    FACE_TABLE,
    FACE_EMPTY,
    FACE_RANGE,
    FACE_READ,
    FACE_STAGING
};
static void skin_face_warning(const struct skin_job *j, enum skin_face_issue issue,
                              const char *why, uint64_t va, size_t bytes)
{
    unsigned n = atomic_fetch_add_explicit(&skin_face_issues[issue], 1, memory_order_relaxed) + 1;
    if (n <= 8 || !(n & (n - 1)))
        log_warn("[face] %s mesh=%#llx allocation=%#x palettes=%u/%u remap=%u vertices=%u table=%#llx bytes=%zu total=%u",
                 why, (unsigned long long)j->vertex, j->allocation, j->palette[0], j->palette[1],
                 j->remap_base, j->count, (unsigned long long)va, bytes, n);
}
static void skin_face_free(struct skin_face_data *f)
{
    free(f->data[0]);
    free(f->data[1]);
    *f = (struct skin_face_data){0};
}
static bool skin_face_read(const struct skin_job *j, const struct geometry_debug_binding *b,
                           size_t offset, void *dst, size_t bytes)
{
    return b->va && b->va <= UINT64_MAX - b->bytes && offset <= b->bytes &&
           bytes <= b->bytes - offset && native_guest_read(j->dev, b->va + offset, dst, bytes);
}
static bool skin_face_raw(const struct geometry_debug_binding *b)
{
    /* Raw SRV/UAV views. Descriptor length is bytes when stride is zero. */
    return b->va && (b->encoding == 0x31016facu || b->encoding == 0x01016facu) &&
           !(b->bytes & 3u) && b->va <= UINT64_MAX - b->bytes;
}
static bool skin_face_float_words(const uint32_t *p, unsigned n)
{
    for (unsigned k = 0; k < n; k++) {
        float x;
        memcpy(&x, p + k, 4);
        if (!isfinite(x))
            return false;
    }
    return true;
}
static bool skin_face_index(const uint32_t ix[4], bool replace, uint32_t *index)
{
    uint32_t tag = ix[3] >> 24;
    if (!replace) {
        uint32_t id = ix[2] >> 16;
        if (tag != 0xb6u || !id)
            return false;
        *index = id - 1u;
        return true;
    }
    if (tag == 0xb6u) {
        /* 0c50..0c90: a different index word and a sentinel. */
        uint32_t id = ix[1] >> 16;
        if (ix[1] == 0xffffu || !id)
            return false;
        *index = id - 1u;
        return true;
    }
    if (tag == 0x54u) {
        /* 0f24..0f44: zero-based sixteen-bit index. */
        *index = ((ix[2] >> 28) << 12) | ((ix[3] >> 12) & 4095u);
        return true;
    }
    return false;
}
/* Stage only the prefix containing referenced entries of the selected table.
 * Do not interpret mode-1 data as slot-5 additive deltas. A missing optional
 * table leaves the skeletal position intact; genuine bone/stream errors
 * remain fatal. Per-vertex bounds are checked again by the compute shader.
 * This is a position preview, not a translation of the orientation UAV. */
static struct skin_face_data skin_face_stage(const struct skin_job *j, const unsigned char *indices)
{
    struct skin_face_data f = {0};
    if (j->hash != SKIN_FACE_HASH || (j->stream[3] & 255u) != 16u)
        return f;
    uint32_t control[4] = {0};
    const struct geometry_debug_binding *c = &j->face_control;
    if (!j->face_control_known || (c->va &&
                                   ((c->encoding != 0x0002403cu && c->encoding != 0x31016facu && c->encoding != 0x01016facu) ||
                                    !skin_face_read(j, c, 0, control, sizeof(control))))) {
        skin_face_warning(j, FACE_CONTROL, "control unavailable; skeletal only", c->va, c->bytes);
        return f;
    }
    const bool replace = control[3] != 0;
    const size_t base = replace ? (control[0] & ~UINT32_C(3)) : 0;
    const struct geometry_debug_binding *b[2] = {replace ? &j->face_pose[0] : &j->face_delta, &j->face_pose[1]};
    const unsigned tables = replace ? 2u : 1u;
    if (!replace && !b[0]->va)
        return f; /* valid null additive descriptor */
    uint32_t header[2][8] = {{0}};
    size_t prefix = replace ? 28u : 32u, stride = 8u, capacity = SIZE_MAX;
    for (unsigned t = 0; t < tables; t++) {
        if (!skin_face_raw(b[t]) || base > b[t]->bytes || b[t]->bytes - base < prefix) {
            skin_face_warning(j, FACE_TABLE, replace ? "dual position table unavailable; skeletal only" : "additive table unavailable; skeletal only", b[t]->va, b[t]->bytes);
            return f;
        }
        if (!skin_face_read(j, b[t], base, header[t], prefix)) {
            skin_face_warning(j, FACE_READ, "deformation header read failed; skeletal only", b[t]->va, b[t]->bytes);
            return f;
        }
        if (replace) {
            /* In the current loader both pose resources have been observed
             * entirely zero. Decoding those as real positions collapses the
             * mesh. This is a preview fallback for unavailable upstream data. */
            bool empty = true;
            for (unsigned k = 0; k < 7; k++)
                if (header[t][k])
                    empty = false;
            if (empty) {
                skin_face_warning(j, FACE_EMPTY, "dual position header zero; missing upstream data; skeletal only", b[t]->va + base, b[t]->bytes - base);
                return f;
            }
            if (!skin_face_float_words(header[t], 3) || !skin_face_float_words(header[t] + 4, 3)) {
                skin_face_warning(j, FACE_TABLE, "invalid dual position header; skeletal only", b[t]->va + base, b[t]->bytes - base);
                return f;
            }
        } else {
            /* 0b44..0b58: zero is float3; ANY nonzero selects packed. */
            stride = header[t][0] ? 8u : 12u;
            if (header[t][0] && !skin_face_float_words(header[t] + 1, 6)) {
                skin_face_warning(j, FACE_TABLE, "invalid packed delta header; skeletal only", b[t]->va, b[t]->bytes);
                return f;
            }
        }
        size_t count = (b[t]->bytes - base - prefix) / stride;
        if (count < capacity)
            capacity = count;
    }
    size_t needed = 0;
    unsigned invalid = 0;
    for (uint32_t v = 0; v < j->count; v++) {
        uint32_t ix[4], idx;
        memcpy(ix, indices + (size_t)v * 16u, sizeof(ix));
        if (!skin_face_index(ix, replace, &idx))
            continue;
        if (idx >= capacity) {
            ++invalid;
            continue;
        }
        if ((size_t)idx + 1u > needed)
            needed = (size_t)idx + 1u;
    }
    if (invalid) {
        /* A truncated/wrong table is not trustworthy for this instance.
         * Keep the whole mesh skeletal instead of mixing unrelated face
         * shapes or dropping the draw. Never touch original index bits. */
        skin_face_warning(j, FACE_RANGE, "deformation indices outside selected table; skeletal only", b[0]->va + base, b[0]->bytes - base);
        return f;
    }
    if (!needed)
        return f;
    const size_t size = prefix + needed * stride;
    for (unsigned t = 0; t < tables; t++) {
        f.data[t] = malloc(size);
        if (!f.data[t] || !skin_face_read(j, b[t], base, f.data[t], size)) {
            skin_face_warning(j, FACE_READ, "deformation table read failed; skeletal only", b[t]->va + base, size);
            skin_face_free(&f);
            return f;
        }
        f.bytes[t] = size;
    }
    /* Reject a zero/uninitialized dual snapshot, not a zero position. The
     * header was checked before the payload copy; recheck the staged header
     * in case the resource changed between reads. */
    for (unsigned t = 0; t < tables; t++) {
        if (memcmp(f.data[t], header[t], prefix) != 0) {
            skin_face_warning(j, FACE_READ, "deformation header changed during staging; skeletal only", b[t]->va + base, size);
            skin_face_free(&f);
            return f;
        }
    }
    f.mode = replace ? FACE_REPLACE : (stride == 8u ? FACE_ADD_PACKED : FACE_ADD_FLOAT);
    return f;
}

/* Gather consecutive active palette indices once, then scatter them back to
 * the shader's unchanged compact layout. Duplicate remaps read only once;
 * unused gaps and unmapped pages are never touched. */
static bool skin_read_palette(const struct skin_job *j, const bool used[4096], unsigned max_bone,
                              const uint16_t remap[4096], float *palette)
{
    const bool family_b = j->hash == SKIN_FAMILY_B_HASH;
    unsigned palettes = family_b ? 1u : 2u, unique = 0;
    bool wanted[4096] = {false};
    uint16_t indices[4096], compact[4096];
    if (max_bone >= 4096 || j->palette[0] >= j->matrix_count ||
        (!family_b && j->palette[1] >= j->matrix_count))
        return false;
    for (unsigned b = 0; b <= max_bone; b++)
        if (used[b]) {
            unsigned r = family_b ? (b + j->bone_bias) & 4095u : remap[b] & 4095u;
            for (unsigned t = 0; t < palettes; t++)
                if (r >= j->matrix_count - j->palette[t])
                    return false;
            indices[b] = (uint16_t)r;
            if (!wanted[r]) {
                wanted[r] = true;
                ++unique;
            }
        }
    if (!unique)
        return true;
    float *scratch = malloc((size_t)unique * palettes * 48u);
    struct native_read_range *reads = malloc((size_t)unique * palettes * sizeof(*reads));
    if (!scratch || !reads) {
        free(scratch);
        free(reads);
        return false;
    }
    unsigned cursor = 0, nreads = 0;
    for (unsigned r = 0; r < 4096;) {
        if (!wanted[r]) {
            ++r;
            continue;
        }
        unsigned first = r, off = cursor;
        do {
            compact[r++] = (uint16_t)cursor++;
        } while (r < 4096 && wanted[r]);
        for (unsigned t = 0; t < palettes; t++)
            reads[nreads++] = (struct native_read_range){j->matrices + ((uint64_t)j->palette[t] + first) * 48u,
                                                         scratch + ((size_t)t * unique + off) * 12u, (size_t)(r - first) * 48u};
    }
    bool ok = native_guest_gather(j->dev, reads, nreads);
    if (ok)
        for (unsigned b = 0; b <= max_bone; b++)
            if (used[b]) {
                for (unsigned t = 0; t < palettes; t++) {
                    float *m = scratch + ((size_t)t * unique + compact[indices[b]]) * 12u;
                    for (unsigned k = 0; k < 12; k++)
                        if (!isfinite(m[k]) || fabsf(m[k]) > 1.0e5f) {
                            ok = false;
                            goto done;
                        }
                    memcpy(palette + b * 24u + t * 12u, m, 48);
                }
            }
done:
    free(reads);
    free(scratch);
    return ok;
}

/* Stage only the active local bone entries. The compute shader looks up the
 * compact table using the original packed vertex bone indices. No CPU vertex
 * transformation; both position streams are written by vkCmdDispatch. */
static struct vulkan_upload_slice skin_record_job(struct vulkan_command_segment *segment,
                                                  const struct skin_job *j)
{
    struct vulkan_upload_slice fail = {0};
    if (!segment || segment->closed || !skin_create_pipeline())
        return fail;
    uint32_t header[32];
    unsigned char *src = NULL;
    float *palette = NULL;
    struct skin_face_data face = {0};
    uint32_t n = j->count, max_bone = 0;
    bool used[4096] = {false};
    const bool family_b = j->hash == SKIN_FAMILY_B_HASH;
    const bool permissive = family_b || skin_permissive();
    if (!n || n > SKIN_MAX_VERTICES || (j->influences != 4 && j->influences != 8) ||
        (!family_b && (j->remap_base >= j->remap_count || j->palette[1] >= j->matrix_count)) ||
        j->palette[0] >= j->matrix_count ||
        j->input_bytes < sizeof(header) || j->vertex > UINT64_MAX - j->input_bytes ||
        !native_guest_read(j->dev, j->vertex, header, sizeof(header)) ||
        !skin_position_valid(header, j->stream[0], n, j->input_bytes, permissive))
        goto out;
    uint32_t position_stride = j->stream[0] & 255u;
    for (unsigned k = 0; position_stride == 8 && k < 3; k++) {
        float b, scale;
        memcpy(&b, header + 24 + k, 4);
        memcpy(&scale, header + 28 + k, 4);
        if (!isfinite(b) || !isfinite(scale) || (j->hash != SKIN_FACE_HASH && scale < 0.0f))
            goto out;
    }
    /* Stage only the streams actually read by the position shader. */
    uint32_t off[7] = {0};
    size_t raw_bytes = (size_t)n * position_stride;
    for (unsigned set = 0; set < j->influences / 4; set++) {
        uint32_t is = j->stream[3 + 2 * set] & 255u;
        if (!skin_pair_valid(header, j->stream, set, n, j->input_bytes, permissive))
            goto out;
        off[4 + 2 * set] = (uint32_t)raw_bytes;
        raw_bytes += (size_t)n * 4u;
        off[3 + 2 * set] = (uint32_t)raw_bytes;
        raw_bytes += (size_t)n * is;
    }
    src = malloc(raw_bytes);
    if (!src)
        goto out;
    struct native_read_range streams[5] = {{j->vertex + (j->stream[0] >> 8), src, (size_t)n * position_stride}};
    unsigned nstreams = 1;
    for (unsigned set = 0; set < j->influences / 4; set++) {
        streams[nstreams++] = (struct native_read_range){j->vertex + (j->stream[4 + 2 * set] >> 8), src + off[4 + 2 * set], (size_t)n * 4u};
        streams[nstreams++] = (struct native_read_range){j->vertex + (j->stream[3 + 2 * set] >> 8), src + off[3 + 2 * set], (size_t)n * (j->stream[3 + 2 * set] & 255u)};
    }
    if (!native_guest_gather(j->dev, streams, nstreams))
        goto out;
    face = skin_face_stage(j, src + off[3]);
    if (position_stride == 12) {
        for (size_t k = 0; k < (size_t)n * 3u; k++) {
            float f;
            memcpy(&f, src + k * 4u, 4);
            if (!isfinite(f) || fabsf(f) > 1.0e6f)
                goto out;
        }
    }
    for (unsigned set = 0; set < j->influences / 4; set++) {
        uint32_t w = off[4 + 2 * set], ix = off[3 + 2 * set], is = j->stream[3 + 2 * set] & 255u;
        if (!family_b)
            for (uint32_t i = 0; i < n; i++)
                for (unsigned k = 0; k < 4; k++) {
                    if (!src[w + i * 4u + k])
                        continue;
                    uint32_t b = skin_bone_index(src + ix + (size_t)i * is, is, k);
                    if (b >= j->remap_count - j->remap_base)
                        goto out;
                    used[b] = true;
                    if (b > max_bone)
                        max_bone = b;
                }
    }
    /* Family B loads the first index even for a zero first weight; a zero
     * later weight terminates the nested ISA branches. Do not fetch matrices
     * for the unexecuted tail of the influence chain. */
    if (family_b)
        for (uint32_t i = 0; i < n; i++)
            for (unsigned k = 0; k < j->influences; k++) {
                unsigned set = k / 4u, lane = k % 4u, is = j->stream[3 + 2 * set] & 255u;
                if (k && !src[off[4 + 2 * set] + i * 4u + lane])
                    break;
                uint32_t b = skin_bone_index(src + off[3 + 2 * set] + (size_t)i * is, is, lane);
                used[b] = true;
                if (b > max_bone)
                    max_bone = b;
            }
    size_t matrix_words = (size_t)(max_bone + 1u) * 24u;
    palette = calloc(matrix_words, sizeof(float));
    if (!palette)
        goto out;
    uint16_t remap[4096];
    if (!family_b && !native_guest_read(j->dev, j->remap + (uint64_t)j->remap_base * 2u, remap, (max_bone + 1u) * 2u))
        goto out;
    if (!skin_read_palette(j, used, max_bone, remap, palette))
        goto out;
    /* One input SSBO and one output SSBO fit the existing descriptor allocator.
     * Raw source and compact matrices are independent aligned word ranges. */
    size_t raw_words = raw_bytes / 4u, prefix = 24u;
    size_t face_words = (face.bytes[0] + face.bytes[1]) / 4u;
    struct vulkan_upload_slice input = command_segment_upload(segment, (prefix + raw_words + face_words + matrix_words) * 4u);
    if (!input.va && face.mode != FACE_BASE) {
        skin_face_warning(j, FACE_STAGING, "deformation upload allocation failed; skeletal only", 0, face_words * 4u);
        skin_face_free(&face);
        face_words = 0;
        input = command_segment_upload(segment, (prefix + raw_words + matrix_words) * 4u);
    }
    struct vulkan_upload_slice output = command_segment_upload_from(segment, &segment->skin_uploads, (size_t)n * (family_b ? 12u : 24u));
    if (!input.va || !output.va)
        goto out;
    uint32_t *h = input.cpu;
    h[0] = n;
    h[1] = j->influences;
    h[2] = prefix;
    h[3] = position_stride / 4u;
    h[9] = 0;
    h[11] = family_b ? 1u : 0u;
    h[18] = (uint32_t)face.mode;
    size_t cursor = prefix + raw_words;
    for (unsigned t = 0; t < 2; t++) {
        h[19 + 2 * t] = face.bytes[t] ? (uint32_t)cursor : 0u;
        h[20 + 2 * t] = (uint32_t)(face.bytes[t] / 4u);
        if (face.bytes[t])
            memcpy(h + cursor, face.data[t], face.bytes[t]);
        cursor += face.bytes[t] / 4u;
    }
    h[23] = 0;
    for (unsigned s = 0; s < j->influences / 4; s++) {
        h[4 + 2 * s] = prefix + off[4 + 2 * s] / 4u;
        h[5 + 2 * s] = prefix + off[3 + 2 * s] / 4u;
        h[9] |= ((j->stream[3 + 2 * s] & 255u) / 4u) << (8u * s);
    }
    h[8] = (uint32_t)(prefix + raw_words + face_words);
    h[10] = position_stride == 8 ? header[27] : 2u;
    if (position_stride == 8) {
        memcpy(h + 12, header + 24, 12);
        memcpy(h + 15, header + 28, 12);
    }
    memcpy(h + prefix, src, raw_bytes);
    memcpy(h + h[8], palette, matrix_words * 4u);
    VkDescriptorBufferInfo bi[2];
    if (!command_segment_buffer_info(segment, input, bi) || !command_segment_buffer_info(segment, output, bi + 1))
        goto out;
    VkDescriptorSet set = command_segment_allocate_descriptor_set(segment, skin_set_layout);
    if (!set)
        goto out;
    VkWriteDescriptorSet wr[2] = {0};
    for (unsigned i = 0; i < 2; i++)
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstSet = set,
                                       .dstBinding = i,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                       .pBufferInfo = bi + i};
    vkUpdateDescriptorSets(vulkan.device, 2, wr, 0, NULL);
    VkCommandBuffer command_buffer = command_segment_begin_commands(segment, false);
    vkCmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, skin_pipeline);
    vkCmdBindDescriptorSets(segment->command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, skin_pipeline_layout, 0, 1, &set, 0, NULL);
    vkCmdDispatch(segment->command_buffer, (n + 31u) / 32u, 1, 1);
    VkBufferMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                     .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                     .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                                     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .buffer = bi[1].buffer,
                                     .offset = bi[1].offset,
                                     .size = bi[1].range};
    vkCmdPipelineBarrier(segment->command_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &barrier, 0, NULL);
    segment->work = true;
    if (j->hash == SKIN_FACE_HASH) {
        unsigned hits = atomic_fetch_add_explicit(&skin_face_modes[face.mode], 1, memory_order_relaxed) + 1;
        if (hits <= 4 || !(hits & (hits - 1)))
            log_warn("[face] staged position mode=%u mesh=%#llx allocation=%#x vertices=%u total=%u",
                     (unsigned)face.mode, (unsigned long long)j->vertex, j->allocation, n, hits);
    }
    skin_face_free(&face);
    free(src);
    free(palette);
    skin_notice(&skin_recorded, "native compute", j->hash, n);
    return output;
out:
    skin_face_free(&face);
    free(src);
    free(palette);
    if (j->hash == SKIN_FACE_HASH)
        skin_face_warning(j, FACE_STAGING, "required skeletal input/staging failed", j->vertex, j->input_bytes);
    skin_notice(&skin_rejected, "staging failed", j->hash, j->count);
    return fail;
}

/* Capture validated producer metadata in command-list order, not globally in
 * CPU recording order. No native compute is recorded until queue submission. */
static bool skin_record_producer(struct xbox_command_list *list, const struct skin_job *j)
{
    /* Keep producer-only runs separate from normal native commands. This
     * preserves their position relative to draws/copies and deferred writes. */
    struct vulkan_command_segment *segment = NULL;
    if (list->segment_count) {
        struct native_segment *last = &list->segments[list->segment_count - 1];
        if (last->before == list->write_count && last->record->skin_producer_only)
            segment = last->record;
    }
    if (!segment) {
        segment = command_list_get_vulkan_segment(list);
        if (segment && (segment->work || segment->scene_target))
            segment = command_list_split_vulkan_segment(list);
    }
    if (!segment)
        return false;
    struct skin_action *a = calloc(1, sizeof(*a));
    if (!a)
        return false;
    a->producer = true;
    a->job = *j;
    segment->skin_producer_only = true;
    skin_append_action(segment, a);
    return true;
}

/* Root 0 slot 14 = structured job table (ISA 0x1c0), slot 1 =
 * 48-byte matrix table (ISA 0x20). Root 2 supplies start/count/flags.
 * Only the verified flags==1 path is enabled. Other flags may select the
 * remap/extra deformation branch and must not run this position shader. */
static bool skin_record_family_b(struct xbox_command_list *list, uint32_t x, uint32_t y, uint32_t z)
{
    const struct discovery_root_binding *r = list->graphics.compute;
    struct xbox_device *dev = (void *)list->base.parent;
    struct geometry_debug_binding table, mat;
    uint32_t start = r[2].constants[0], count = r[2].constants[1];
    if (!x || y != 1 || z != 1 || r[0].kind != DISCOVERY_ROOT_TABLE ||
        r[2].kind != DISCOVERY_ROOT_CONSTANTS || (r[2].constant_mask & 7u) != 7u ||
        r[2].constants[2] != 1u || !count || count > SKIN_MAX_VERTICES ||
        !geometry_debug_read_binding(dev, r[0].address, 14, &table) || table.stride != 176 ||
        !table.va || table.va > UINT64_MAX - table.bytes || start >= table.count || count > table.count - start ||
        !geometry_debug_read_binding(dev, r[0].address, 1, &mat) || mat.stride != 48) {
        skin_notice(&skin_rejected, "Family B unsupported dispatch", SKIN_FAMILY_B_HASH, 0);
        return false;
    }
    uint64_t lanes = (uint64_t)x * 32u, end = 0;
    bool recorded = false;
    /* A record corresponds to one complete mesh. The original dispatch may
     * end in spare lanes; those lanes are ignored (ISA 0xcc). */
    for (uint32_t i = 0; i < count; i++) {
        uint32_t w[44], h[32];
        struct geometry_debug_binding src;
        struct skin_job j;
        if (!native_guest_read(dev, table.va + (uint64_t)(start + i) * 176u, w, sizeof(w)))
            break;
        if (w[16] < end || (uint64_t)w[16] + w[17] > lanes)
            break;
        end = (uint64_t)w[16] + w[17];
        if (!skin_bindless(list, w[18], &src) || !src.va || src.bytes < sizeof(h) ||
            !native_guest_read(dev, src.va, h, sizeof(h)) ||
            !skin_b_decode_record(dev, w, lanes, &src, &mat, h, &j)) {
            skin_notice(&skin_rejected, "Family B unsupported job", SKIN_FAMILY_B_HASH, w[17]);
            continue;
        }
        if (skin_record_producer(list, &j))
            recorded = true;
    }
    return recorded;
}

bool command_list_record_skin_compute(struct xbox_command_list *list, uint32_t x, uint32_t y, uint32_t z)
{
    const struct com_object *obj = list->pipeline_state;
    if (skin_enabled() && !list->closed && (list->desc.type == 0 || list->desc.type == 2) &&
        obj && obj->name && !strcmp(obj->name, "ComputePipelineStateX")) {
        const struct xbox_compute_pipeline_state *p = (const void *)list->pipeline_state;
        if (p->parts[2].data && p->parts[2].size == 7488 &&
            shader_blob_hash(p->parts[2].data, 7488) == SKIN_FAMILY_B_HASH)
            return skin_record_family_b(list, x, y, z);
    }
    struct skin_job j;
    return skin_decode_job(list, x, y, z, &j) && skin_record_producer(list, &j);
}

/* The vertex header is the source of the weight/index stream declaration.
 * Do not turn a rejected skinned draw into a static rest-pose draw. */
bool skin_weighted_mesh(const unsigned char header[128])
{
    uint32_t w = rage_debug_u32(header + 6u * 4u);
    uint32_t i = rage_debug_u32(header + 8u * 4u);
    return skin_header_format(w) == 0x26u && skin_header_offset(w) != 0 &&
           skin_header_offset(i) != 0;
}

static void skin_missing_notice(const struct skin_action *a, const char *why)
{
    unsigned n = atomic_fetch_add_explicit(&skin_missing, 1, memory_order_relaxed) + 1;
    if (n <= 24 || !(n & (n - 1))) {
        const struct skin_draw_key *k = &a->keys[0];
        log_warn("[skinning] %s vertex=%#llx model=%#llx metadata=%#llx "
                 "keys=%u allocation=%#x palettes=%u/%u remap=%u/%u vertices=%u total=%u",
                 why,
                 (unsigned long long)a->job.vertex, (unsigned long long)a->model_va,
                 (unsigned long long)k->descriptor, a->key_count, k->allocation, k->palette[0],
                 k->palette[1], k->remap[0], k->remap[1], a->job.count, n);
    }
}

/* Matrix records and skinning metadata can be distinct 128-byte descriptors.
 * In particular, words 12 and 13 are translation in a model matrix, but
 * palette indices in a skin record. Keep the bounded root-table candidates
 * captured for this draw, and resolve them uniquely in submission order. */
static bool skin_b_draw_metadata(const uint32_t p[32])
{
    return !p[21] && p[29] == UINT32_MAX && p[30] == UINT32_MAX &&
           p[22] == 1u && p[23] == 5u && p[26] == 4u;
}

struct skin_action *skin_mesh_consumer(struct xbox_command_list *list,
                                       struct vulkan_command_segment *segment,
                                       uint64_t vertex, uint64_t model_va,
                                       const struct geometry_debug_binding *bindings, const bool *valid, unsigned slots,
                                       uint32_t count,
                                       struct vulkan_draw_parameters *draw)
{
    struct skin_action *a = calloc(1, sizeof(*a));
    if (!a)
        return NULL;
    a->job = (struct skin_job){.dev = (void *)list->base.parent, .vertex = vertex, .count = count};
    a->model_va = model_va;
    if (!count || count > SKIN_MAX_VERTICES || draw->instances != 1) {
        skin_missing_notice(a, "unsupported weighted draw binding");
        free(a);
        return NULL;
    }
    if (slots > GEOMETRY_DEBUG_SCAN_SLOTS)
        slots = GEOMETRY_DEBUG_SCAN_SLOTS;
    for (unsigned i = 0; i < slots; i++) {
        struct geometry_debug_binding d = bindings[i];
        uint32_t p[32];
        if (!valid[i] ||
            d.encoding != 0x31016facu || d.bytes != sizeof(p) || !d.va ||
            !native_guest_read(a->job.dev, d.va, p, sizeof(p)))
            continue;
        /* All six captured Family B consumers use the current palette at
         * word 12, allocation zero, and both remap sentinels. B writes only
         * current positions, so the prior palette is not part of its key.
         * A producers require a nonzero allocation: these keys cannot alias. */
        if (!p[21]) {
            if (!skin_b_draw_metadata(p))
                continue;
            a->keys[a->key_count++] = (struct skin_draw_key){.descriptor = d.va,
                                                             .allocation = 0,
                                                             .palette = {p[12], 0},
                                                             .remap = {UINT32_MAX, UINT32_MAX}};
        } else
            a->keys[a->key_count++] = (struct skin_draw_key){.descriptor = d.va,
                                                             .allocation = p[21],
                                                             .palette = {p[12], p[13]},
                                                             .remap = {p[29], p[30]}};
    }
    if (!a->key_count) {
        skin_missing_notice(a, "no skin metadata in bound table");
        free(a);
        return NULL;
    }
    a->output = command_segment_upload(segment, (size_t)count * 12u);
    a->indirect = command_segment_upload(segment, sizeof(a->draw));
    if (!a->output.va || !a->indirect.va) {
        free(a);
        return NULL;
    }
    /* Indirect arguments are initially zero, and only enabled once a real
     * producer output has been selected and a copy has been recorded. */
    a->draw = (VkDrawIndexedIndirectCommand){.indexCount = draw->count,
                                             .instanceCount = draw->instances,
                                             .firstIndex = draw->first,
                                             .vertexOffset = draw->base,
                                             .firstInstance = draw->first_instance};
    a->triangles = (uint64_t)(draw->count / (draw->topology == 2 ? 6u : 3u)) * draw->instances;
    draw->vb = a->output;
    draw->indirect = a->indirect;
    draw->stride = 12;
    return a;
}

/* A candidate must match every producer key field and cover the draw's
 * complete vertex range. Multiple aliases of the SAME result are harmless;
 * competing distinct outputs are ambiguous and cannot be selected safely. */
static bool skin_resolve_consumer(const struct skin_action *a, struct skin_result *out)
{
    bool found = false;
    for (unsigned i = 0; i < a->key_count; i++) {
        const struct skin_draw_key *k = &a->keys[i];
        if (k->remap[0] != k->remap[1] && !skin_permissive())
            continue;
        struct skin_job key = a->job;
        key.allocation = k->allocation;
        key.palette[0] = k->palette[0];
        key.palette[1] = k->palette[1];
        unsigned remaps = k->remap[0] == k->remap[1] ? 1u : 2u;
        for (unsigned j = 0; j < remaps; j++) {
            key.remap_base = k->remap[j];
            struct skin_result candidate = {0};
            if (!skin_lookup(&key, &candidate))
                continue;
            if (found) {
                bool same = out->generation == candidate.generation;
                upload_put(candidate.page);
                if (!same) {
                    upload_put(out->page);
                    memset(out, 0, sizeof(*out));
                    skin_missing_notice(a, "ambiguous exact producer");
                    return false;
                }
            } else {
                *out = candidate;
                found = true;
            }
        }
    }
    if (!found)
        skin_missing_notice(a, "no submitted producer");
    return found;
}

/* Take ownership of the lookup's page reference until the submission fence
 * signals. It remains valid even when another producer replaces the cache key. */
bool skin_hold_page(struct vulkan_command_segment *segment, struct upload_page *page)
{
    for (struct skin_page_ref *r = segment->skin_page_refs; r; r = r->next)
        if (r->page == page) {
            upload_put(page);
            return true;
        }
    struct skin_page_ref *r = malloc(sizeof(*r));
    if (!r) {
        upload_put(page);
        return false;
    }
    *r = (struct skin_page_ref){.next = segment->skin_page_refs, .page = page};
    segment->skin_page_refs = r;
    return true;
}

bool skin_prepare_segment(struct vulkan_command_segment *segment)
{
    if (!segment->skin_head)
        return true;
    if (segment->skin_preamble)
        return false;
    struct vulkan_command_segment *pre = command_segment_create(segment->type);
    if (!pre)
        return false;
    for (struct skin_action *a = segment->skin_head; a; a = a->next) {
        if (a->producer) {
            /* Supersede any older result even if the new staging fails. */
            skin_invalidate(&a->job);
            struct vulkan_upload_slice out = skin_record_job(pre, &a->job);
            size_t offset = 0;
            struct upload_page *page = out.va ? upload_owner(pre, out.cpu, &offset) : NULL;
            if (page)
                skin_remember(&a->job, page, offset, out.size);
            continue;
        }
        struct skin_result r = {0};
        if (!skin_resolve_consumer(a, &r))
            continue;
        size_t dest_off = 0;
        struct upload_page *dest = upload_owner(segment, a->output.cpu, &dest_off);
        VkDeviceSize bytes = (VkDeviceSize)a->job.count * 12u;
        if (!dest || bytes > a->output.size || bytes > dest->size - dest_off ||
            bytes > r.bytes || r.offset > r.page->size || bytes > r.page->size - r.offset) {
            upload_put(r.page);
            skin_missing_notice(a, "invalid native output range");
            continue;
        }
        if (!skin_hold_page(pre, r.page)) {
            skin_missing_notice(a, "output lifetime allocation failed");
            continue;
        }
        /* Producer's shader-write -> transfer-read barrier and this copy's
         * transfer-write -> vertex-read barrier cover both prior submissions
         * and earlier actions in this preamble on the shared native queue. */
        VkBufferCopy copy = {.srcOffset = r.offset, .dstOffset = dest_off, .size = bytes};
        vkCmdCopyBuffer(pre->command_buffer, r.page->buffer, dest->buffer, 1, &copy);
        VkBufferMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                         .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                                         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .buffer = dest->buffer,
                                         .offset = dest_off,
                                         .size = bytes};
        vkCmdPipelineBarrier(pre->command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 0, NULL, 1, &barrier, 0, NULL);
        memcpy(a->indirect.cpu, &a->draw, sizeof(a->draw));
        pre->work = true;
        ++segment->debug_mesh_draws;
        segment->debug_mesh_triangles += a->triangles;
        skin_notice(&skin_matched, "submitted mesh consumer", r.job.hash, a->job.count);
    }
    if (!pre->work) {
        command_segment_release(pre);
        return true;
    }
    if (!command_segment_close(pre)) {
        command_segment_release(pre);
        return false;
    }
    /* Submit both command buffers together under the same fence. The draw
     * segment owns the preamble and all its retained buffers until retirement. */
    segment->skin_preamble = pre;
    return true;
}
