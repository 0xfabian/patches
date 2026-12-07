#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/debug/shader_dump.h"
#include "internal/memory.h"
#include "internal/root_signature.h"

/* Optional, per-process capture. No guest-facing object layout changes. */
#define SHADER_DUMP_MAX_BLOB (16u * 1024u * 1024u)

#define SHADER_DUMP_MAX_TRACE 200000u

#define SHADER_DUMP_MESH_DISPATCH_LIMIT 8u

#define SHADER_DUMP_MESH_DISPATCH_BUDGET (1024u * 1024u)

#define SHADER_DUMP_MESH_ROOT_SIGNATURE_LIMIT (128u * 1024u)

#define SHADER_DUMP_MESH_TABLE_LIMIT (16u * 1024u)

#define SHADER_DUMP_MESH_TABLE_COUNT_LIMIT 16u

#define SHADER_DUMP_MESH_ROOT_PREVIEW_LIMIT 4096u

#define SHADER_DUMP_MESH_INPUT_BUDGET (256u * 1024u)

#define SHADER_DUMP_MESH_INPUT_VIEW_LIMIT 8u

#define SHADER_DUMP_MESH_INPUT_VIEW_SIZE (64u * 1024u)

#define SHADER_DUMP_MESH_DESCRIPTOR_SCAN_LIMIT 4096u

struct shader_dump_mesh_scan {
    uint64_t captured_bases[SHADER_DUMP_MESH_INPUT_VIEW_LIMIT];
    unsigned captured_count;
    unsigned descriptor_slots_scanned;
    size_t input_remaining;
};

static void shader_dump_pipeline_state(FILE *meta,
                                       const char *dir,
                                       const void *pipeline,
                                       size_t *remaining);

static pthread_once_t shader_dump_once = PTHREAD_ONCE_INIT;

static pthread_mutex_t shader_dump_lock = PTHREAD_MUTEX_INITIALIZER;

static char shader_dump_dir[128];

static bool shader_dump_enabled;

static bool shader_dump_draws;

static uint64_t shader_dump_serial;

static FILE *shader_dump_trace;

static unsigned shader_dump_trace_count;

static unsigned shader_dump_mesh_count;

uint64_t shader_blob_hash(const void *data, size_t size)
{
    const uint8_t *p = data;
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < size; ++i) {
        h ^= p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static void shader_dump_init(void)
{
    const char *value = getenv("LOADER_DUMP_SHADERS");
    if (!value || strcmp(value, "1"))
        return;
    const char *base_dir = getenv("LOADER_SHADER_DUMP_DIR");
    if (!base_dir || !base_dir[0])
        base_dir = "../tmp/shader_dump";
    if (mkdir(base_dir, 0700) && errno != EEXIST) {
        log_err("shader dump: cannot create %s: %s", base_dir, strerror(errno));
        return;
    }
    int path_length = snprintf(shader_dump_dir,
                               sizeof(shader_dump_dir),
                               "%s/run-%ld-XXXXXX",
                               base_dir,
                               (long)getpid());
    if (path_length < 0 || (size_t)path_length >= sizeof(shader_dump_dir)) {
        log_err("shader dump: output directory path is too long");
        return;
    }
    if (!mkdtemp(shader_dump_dir)) {
        log_err("shader dump: cannot create run directory: %s", strerror(errno));
        return;
    }
    shader_dump_enabled = true;
    value = getenv("LOADER_DUMP_SHADER_DRAWS");
    shader_dump_draws = value && !strcmp(value, "1");
    if (shader_dump_draws) {
        char path[256];
        snprintf(path, sizeof(path), "%s/draws.tsv", shader_dump_dir);
        shader_dump_trace = fopen(path, "w");
        if (shader_dump_trace) {
            setvbuf(shader_dump_trace, NULL, _IOLBF, 0);
            fputs("kind\tlist\tpso\tcaller\tcount\tinstances\tfirst\tbase\tfirst_"
                  "instance\ttopology\tvb0\tvb_size\tstride\tib\tib_size\tib_format\troot0_"
                  "kind\troot0_address\trtv0\tdepth\troot_bindings\theaps\n",
                  shader_dump_trace);
            fflush(shader_dump_trace);
        } else
            log_err("shader dump: cannot create draw trace: %s", strerror(errno));
    }
    log_info("shader dump: %s", shader_dump_dir);
}

bool shader_dump_active(void)
{
    pthread_once(&shader_dump_once, shader_dump_init);
    return shader_dump_enabled;
}

/* All callers pass an immutable, host-owned copy except the raw stream path. */
void shader_dump_blob(FILE *meta, const char *dir, const char *name, const void *data, size_t size)
{
    if (!size) {
        fprintf(meta, "%s size=0\n", name);
        return;
    }
    if (!data || size > SHADER_DUMP_MAX_BLOB) {
        fprintf(meta, "%s size=%zu skipped=null-or-size-limit\n", name, size);
        return;
    }
    char path[384];
    snprintf(path, sizeof(path), "%s/%s.bin", dir, name);
    FILE *f = fopen(path, "wb");
    bool ok = false;
    if (f) {
        ok = fwrite(data, 1, size, f) == size;
        if (fclose(f))
            ok = false;
        if (!ok)
            unlink(path);
    }
    fprintf(meta,
            "%s size=%zu fnv1a64=%016llx %s\n",
            name,
            size,
            (unsigned long long)shader_blob_hash(data, size),
            ok ? "saved" : "write-failed");
    if (!ok)
        log_err("shader dump: failed writing %s", path);
}

FILE *
shader_dump_begin(char dir[256], const char *kind, const void *object, const void *caller)
{
    if (!shader_dump_active())
        return NULL;
    pthread_mutex_lock(&shader_dump_lock);
    uint64_t serial = ++shader_dump_serial;
    pthread_mutex_unlock(&shader_dump_lock);
    snprintf(
        dir, 256, "%s/%08llu-%s-%p", shader_dump_dir, (unsigned long long)serial, kind, object);
    if (mkdir(dir, 0700)) {
        log_err("shader dump: mkdir failed: %s", strerror(errno));
        return NULL;
    }
    char path[320];
    snprintf(path, sizeof(path), "%s/meta.txt", dir);
    FILE *meta = fopen(path, "w");
    if (!meta) {
        log_err("shader dump: metadata open failed: %s", strerror(errno));
        return NULL;
    }
    fprintf(meta, "kind=%s\nobject=%p\ncaller=%p\n", kind, object, caller);
    return meta;
}

void shader_dump_root(FILE *meta, const char *dir, const struct xbox_root_signature *root)
{
    fprintf(meta, "root=%p\n", (const void *)root);
    if (root)
        shader_dump_blob(meta, dir, "root_signature", root->bytes, root->size);
}

/* CreatePipelineStateX has an unknown Xbox-specific stream layout. Save the
 * exact stream and conservatively probe aligned {type,padding,pointer,size}
 * candidates for PC-compatible shader subobjects. These are NOT verified
 * subobject boundaries; the metadata explicitly labels them candidates. */
void shader_dump_stream(const void *object, const void *caller, const void *stream, size_t size)
{
    char dir[256];
    FILE *meta = shader_dump_begin(dir, "stream", object, caller);
    if (!meta)
        return;
    fprintf(meta, "stream_address=%p\nstream_size=%zu\n", stream, size);
    uint8_t *copy = size && size <= SHADER_DUMP_MAX_BLOB ? malloc(size) : NULL;
    if (!copy || !page_mapping_read(copy, (uintptr_t)stream, size)) {
        fputs("stream unavailable or over size limit\n", meta);
        free(copy);
        fclose(meta);
        return;
    }
    shader_dump_blob(meta, dir, "stream", copy, size);
    size_t budget = SHADER_DUMP_MAX_BLOB;
    unsigned found = 0;
    for (size_t i = 0; i + 24 <= size && found < 32; i += 8) {
        uint32_t tag;
        uint64_t address, length;
        memcpy(&tag, copy + i, 4);
        memcpy(&address, copy + i + 8, 8);
        memcpy(&length, copy + i + 16, 8);
        if (!((tag >= 1 && tag <= 6) || tag == 24 || tag == 25) || address < 4096 || length < 4 ||
            length > budget || length > SHADER_DUMP_MAX_BLOB || address > UINT64_MAX - length)
            continue;
        uint8_t *payload = malloc((size_t)length);
        if (!payload)
            break;
        if (page_mapping_read(payload, address, (size_t)length)) {
            char label[64];
            snprintf(label, sizeof(label), "candidate_tag%u_off%zx", tag, i);
            fprintf(meta,
                    "candidate offset=%#zx tag=%u address=%#llx (unverified)\n",
                    i,
                    tag,
                    (unsigned long long)address);
            shader_dump_blob(meta, dir, label, payload, (size_t)length);
            budget -= (size_t)length;
            ++found;
        }
        free(payload);
    }
    free(copy);
    fclose(meta);
}

/* Optional bounded draw trace, independent of log_info being compiled out. */
void shader_dump_draw(const struct xbox_command_list *list,
                      const void *caller,
                      const char *kind,
                      uint32_t count,
                      uint32_t instances,
                      uint32_t first,
                      int32_t base,
                      uint32_t first_instance)
{
    if (!shader_dump_active() || !shader_dump_draws || !shader_dump_trace)
        return;
    pthread_mutex_lock(&shader_dump_lock);
    if (shader_dump_trace_count < SHADER_DUMP_MAX_TRACE) {
        const struct discovery_graphics_state *g = &list->graphics;
        const struct discovery_buffer_view *vb = &g->vertex_buffers[0], *ib = &g->index_buffer;
        const struct discovery_root_binding *roots =
            !strcmp(kind, "dispatch_xyz") ? g->compute : g->graphics;
        const struct discovery_root_binding *root = &roots[0];
        fprintf(shader_dump_trace,
                "%s\t%p\t%p\t%p\t%u\t%u\t%u\t%d\t%u\t%u\t%#llx\t%u\t%u\t%#llx\t%u\t%u\t%u\t%#llx\t%"
                "#llx\t%#llx",
                kind,
                (const void *)list,
                list->pipeline_state,
                caller,
                count,
                instances,
                first,
                base,
                first_instance,
                list->primitive_topology,
                (unsigned long long)vb->address,
                vb->size,
                vb->stride_or_format,
                (unsigned long long)ib->address,
                ib->size,
                ib->stride_or_format,
                (unsigned)root->kind,
                (unsigned long long)root->address,
                (unsigned long long)g->render_targets[0],
                (unsigned long long)g->depth_target);

        fputc('\t', shader_dump_trace);
        bool first_root = true;

        for (unsigned i = 0; i < DISCOVERY_ROOT_SLOTS; ++i) {
            const struct discovery_root_binding *binding = &roots[i];

            if (binding->kind == DISCOVERY_ROOT_NONE)
                continue;

            fprintf(shader_dump_trace,
                    "%s%u:%u:%#llx:%#llx",
                    first_root ? "" : ";",
                    i,
                    (unsigned)binding->kind,
                    (unsigned long long)binding->address,
                    (unsigned long long)binding->constant_mask);
            first_root = false;

            if (binding->kind == DISCOVERY_ROOT_CONSTANTS) {
                for (unsigned j = 0; j < 64; ++j) {
                    if (binding->constant_mask & (UINT64_C(1) << j))
                        fprintf(shader_dump_trace, ",%u=%#x", j, binding->constants[j]);
                }
            }
        }

        fputc('\t', shader_dump_trace);

        for (unsigned i = 0; i < list->descriptor_heap_count; ++i) {
            const struct xbox_descriptor_heap *heap = list->descriptor_heaps[i];

            if (i != 0)
                fputc(';', shader_dump_trace);

            if (heap != NULL)
                fprintf(shader_dump_trace,
                        "%u:%u:%p:%zu:%u:%u",
                        i,
                        heap->desc.type,
                        heap->memory,
                        heap->memory_size,
                        heap->desc.num_descriptors,
                        heap->increment_size);
        }

        fputc('\n', shader_dump_trace);
        ++shader_dump_trace_count;
        if (!(shader_dump_trace_count & 63u) || shader_dump_trace_count == SHADER_DUMP_MAX_TRACE)
            fflush(shader_dump_trace);
        if (shader_dump_trace_count == SHADER_DUMP_MAX_TRACE)
            log_info("shader dump: draw trace reached %u records", SHADER_DUMP_MAX_TRACE);
    }
    pthread_mutex_unlock(&shader_dump_lock);
}

static void shader_dump_mesh_blob(FILE *meta,
                                  const char *dir,
                                  const char *name,
                                  const void *data,
                                  size_t size,
                                  size_t *remaining)
{
    if (size > *remaining) {
        fprintf(meta, "%s size=%zu skipped=dispatch-budget\n", name, size);

        return;
    }

    shader_dump_blob(meta, dir, name, data, size);
    *remaining -= size;
}

bool shader_dump_gfx10_buffer_view(const uint8_t *data,
                                   size_t size,
                                   struct shader_dump_buffer_view *view)
{
    static const uint8_t format_sizes[256] = {
        [11] = 2,
        [20] = 4,
        [21] = 4,
        [22] = 4,
        [27] = 4,
        [62] = 8,
        [63] = 8,
        [64] = 8,
        [69] = 8,
        [71] = 8,
        [75] = 16,
        [76] = 16,
        [77] = 16,
    };

    if (size < 32)
        return false;

    uint32_t words[8];
    memcpy(words, data, sizeof(words));

    uint32_t format = (words[3] >> 12) & 0xffu;
    uint32_t stride = (words[1] >> 16) & 0x3fffu;
    uint32_t count = words[2];
    uint32_t oob = (words[3] >> 28) & 0xfu;

    if (words[4] || words[5] || words[6] || words[7] || !(words[3] & (1u << 24)) ||
        ((words[3] >> 25) & 7u) != 0 || !count || !format_sizes[format])
        return false;

    uint32_t element_size;
    const char *profile;

    if (format == 22 && stride == 0 && oob == 3) {
        element_size = 4;
        profile = "raw";
    } else if (oob == 0 && stride != 0 && stride % 4 == 0) {
        if (format != 22 && stride != format_sizes[format])
            return false;

        element_size = stride;
        profile = format == 22 ? "structured" : "formatted";
    } else {
        return false;
    }

    uint64_t base = words[0] | ((uint64_t)(words[1] & 0xffffu) << 32);
    uint64_t span = (uint64_t)count * element_size;

    if (!base || base >= (UINT64_C(1) << 48) || !span ||
        span > (UINT64_C(1) << 48) - base)
        return false;

    *view = (struct shader_dump_buffer_view){
        .base = base,
        .span = span,
        .count = count,
        .stride = stride,
        .format = format,
        .profile = profile,
    };

    return true;
}

static struct xbox_resource *shader_dump_pin_buffer_resource(struct xbox_device *device,
                                                             uint64_t address,
                                                             uint64_t span,
                                                             uint64_t *offset_out)
{
    struct xbox_resource *found = NULL;

    if (!device || !address || !span || address > UINT64_MAX - span)
        return NULL;

    pthread_mutex_lock(&device->resource_lock);

    for (struct xbox_resource *resource = device->resources; resource;
         resource = resource->resource_next) {
        if (resource->desc.dimension != 1 || address < resource->gpu_address)
            continue;

        uint64_t resource_size = resource->desc.width;

        if (resource->owned_size && resource->owned_size < resource_size)
            resource_size = resource->owned_size;

        uint64_t offset = address - resource->gpu_address;

        if (offset > resource_size || span > resource_size - offset)
            continue;

        unsigned refs = atomic_load_explicit(&resource->base.refs, memory_order_relaxed);

        while (refs && refs != UINT_MAX) {
            if (atomic_compare_exchange_weak_explicit(&resource->base.refs,
                                                      &refs,
                                                      refs + 1,
                                                      memory_order_acquire,
                                                      memory_order_relaxed)) {
                *offset_out = offset;
                found = resource;
                break;
            }
        }

        if (found)
            break;
    }

    pthread_mutex_unlock(&device->resource_lock);

    return found;
}

static void shader_dump_mesh_scan_table(struct xbox_device *device,
                                        unsigned root_index,
                                        size_t table_offset,
                                        const uint8_t *table_data,
                                        size_t table_size,
                                        FILE *meta,
                                        const char *dir,
                                        size_t *remaining,
                                        struct shader_dump_mesh_scan *scan)
{
    if (!table_data || table_size < 32 || table_offset % 32 != 0)
        return;

    size_t descriptor_count = table_size / 32;

    for (size_t slot = 0; slot < descriptor_count; ++slot) {
        if (scan->descriptor_slots_scanned >= SHADER_DUMP_MESH_DESCRIPTOR_SCAN_LIMIT)
            return;

        ++scan->descriptor_slots_scanned;
        struct shader_dump_buffer_view view;

        if (!shader_dump_gfx10_buffer_view(table_data + slot * 32, 32, &view))
            continue;

        uint64_t resource_offset = 0;
        struct xbox_resource *resource =
            shader_dump_pin_buffer_resource(device, view.base, view.span, &resource_offset);

        if (!resource) {
            fprintf(meta,
                    "v#_candidate root=%u heap_offset=%zu descriptor_offset=%zu slot=%zu "
                    "profile=%s base=%#llx span=%#llx count=%u stride=%u format=%u "
                    "resource=unmatched heuristic=yes\n",
                    root_index,
                    table_offset,
                    table_offset + slot * 32,
                    slot,
                    view.profile,
                    (unsigned long long)view.base,
                    (unsigned long long)view.span,
                    view.count,
                    view.stride,
                    view.format);
            continue;
        }

        bool duplicate = false;

        for (unsigned i = 0; i < scan->captured_count && i < SHADER_DUMP_MESH_INPUT_VIEW_LIMIT; ++i) {
            if (scan->captured_bases[i] == view.base) {
                duplicate = true;
                break;
            }
        }

        if (duplicate || scan->captured_count >= SHADER_DUMP_MESH_INPUT_VIEW_LIMIT ||
            !scan->input_remaining || !*remaining) {
            fprintf(meta,
                    "v#_candidate root=%u heap_offset=%zu descriptor_offset=%zu slot=%zu "
                    "profile=%s base=%#llx span=%#llx bytes=0 resource=matched skipped=%s "
                    "heuristic=yes\n",
                    root_index,
                    table_offset,
                    table_offset + slot * 32,
                    slot,
                    view.profile,
                    (unsigned long long)view.base,
                    (unsigned long long)view.span,
                    duplicate ? "duplicate-base" : "input-budget");
            com_release(&resource->base);
            continue;
        }

        size_t capture_size = view.span < SHADER_DUMP_MESH_INPUT_VIEW_SIZE ? (size_t)view.span : SHADER_DUMP_MESH_INPUT_VIEW_SIZE;

        if (capture_size > scan->input_remaining)
            capture_size = scan->input_remaining;

        if (capture_size > *remaining)
            capture_size = *remaining;

        uint8_t *payload = malloc(capture_size);
        bool readable = payload && native_guest_read(device, view.base, payload, capture_size);

        if (readable) {
            char name[64];
            snprintf(name, sizeof(name), "candidate_%02u", scan->captured_count);
            fprintf(meta,
                    "v#_candidate root=%u heap_offset=%zu descriptor_offset=%zu slot=%zu "
                    "profile=%s base=%#llx "
                    "span=%#llx count=%u stride=%u format=%u resource_offset=%#llx "
                    "bytes=%zu truncated=%u file=%s.bin heuristic=yes\n",
                    root_index,
                    table_offset,
                    table_offset + slot * 32,
                    slot,
                    view.profile,
                    (unsigned long long)view.base,
                    (unsigned long long)view.span,
                    view.count,
                    view.stride,
                    view.format,
                    (unsigned long long)resource_offset,
                    capture_size,
                    capture_size < view.span,
                    name);
            shader_dump_mesh_blob(meta, dir, name, payload, capture_size, remaining);
            scan->captured_bases[scan->captured_count++] = view.base;
            scan->input_remaining -= capture_size;
        } else {
            fprintf(meta,
                    "v#_candidate root=%u heap_offset=%zu descriptor_offset=%zu slot=%zu "
                    "profile=%s base=%#llx span=%#llx bytes=0 resource=matched skipped=%s "
                    "heuristic=yes\n",
                    root_index,
                    table_offset,
                    table_offset + slot * 32,
                    slot,
                    view.profile,
                    (unsigned long long)view.base,
                    (unsigned long long)view.span,
                    payload ? "unreadable" : "out-of-memory");
        }

        free(payload);
        com_release(&resource->base);
    }
}

/* Heap descriptors past the active root ranges can be stale or unrelated views. */
bool shader_dump_mesh_root_table_span(const struct xbox_root_signature *signature,
                                      unsigned root_index,
                                      uint64_t *descriptor_end)
{
    if (!signature || !descriptor_end || signature->size < 36)
        return false;

    size_t chunk_offset = blob_word(signature->bytes + 32);

    if (chunk_offset > signature->size - 8 ||
        blob_word(signature->bytes + chunk_offset) != UINT32_C(0x30535452))
        return false;

    size_t payload_size = blob_word(signature->bytes + chunk_offset + 4);

    if (payload_size > signature->size - chunk_offset - 8 || payload_size < 24 ||
        payload_size % sizeof(uint32_t) != 0)
        return false;

    const uint8_t *payload = signature->bytes + chunk_offset + 8;
    size_t payload_words = payload_size / sizeof(uint32_t);
    uint32_t version = blob_word(payload);
    uint32_t parameter_count = blob_word(payload + 4);
    uint32_t parameters_offset = blob_word(payload + 8);

    if ((version != 1 && version != 2) || parameter_count > DISCOVERY_ROOT_SLOTS ||
        root_index >= parameter_count || parameters_offset % sizeof(uint32_t) != 0)
        return false;

    size_t parameters_word = parameters_offset / sizeof(uint32_t);

    if (parameters_word > payload_words ||
        parameter_count > (payload_words - parameters_word) / 3)
        return false;

    size_t parameter_word = parameters_word + (size_t)root_index * 3;

    if (blob_word(payload + parameter_word * 4) != 0)
        return false;

    uint32_t table_offset = blob_word(payload + (parameter_word + 2) * 4);

    if (table_offset % sizeof(uint32_t) != 0)
        return false;

    size_t table_word = table_offset / sizeof(uint32_t);

    if (table_word > payload_words || payload_words - table_word < 2)
        return false;

    uint32_t range_count = blob_word(payload + table_word * 4);
    uint32_t ranges_offset = blob_word(payload + (table_word + 1) * 4);
    size_t range_words = version == 1 ? 5 : 6;

    if (ranges_offset % sizeof(uint32_t) != 0)
        return false;

    size_t ranges_word = ranges_offset / sizeof(uint32_t);

    if (ranges_word > payload_words || range_count > (payload_words - ranges_word) / range_words)
        return false;

    uint64_t append_offset = 0;
    uint64_t maximum_end = 0;

    for (uint32_t i = 0; i < range_count; ++i) {
        size_t range_word = ranges_word + (size_t)i * range_words;
        uint32_t range_size = blob_word(payload + (range_word + 1) * 4);
        size_t range_offset_word = range_word + (version == 1 ? 4 : 5);
        uint32_t range_offset = blob_word(payload + range_offset_word * 4);
        uint64_t start = range_offset == UINT32_MAX ? append_offset : range_offset;

        if (range_size == UINT32_MAX) {
            *descriptor_end = UINT64_MAX;

            return true;
        }

        uint64_t end = start + range_size;

        if (end > UINT32_MAX)
            return false;

        if (end > maximum_end)
            maximum_end = end;

        append_offset = end;
    }

    *descriptor_end = maximum_end;

    return true;
}

static void shader_dump_mesh_root_table(const struct xbox_command_list *list,
                                        unsigned root_index,
                                        uint64_t address,
                                        FILE *meta,
                                        const char *dir,
                                        size_t *remaining,
                                        struct shader_dump_mesh_scan *scan)
{
    unsigned heap_count = list->descriptor_heap_count;

    if (heap_count > 2)
        heap_count = 2;

    for (unsigned heap_index = 0; heap_index < heap_count; ++heap_index) {
        const struct xbox_descriptor_heap *heap = list->descriptor_heaps[heap_index];

        if (!heap || !heap->memory || !heap->increment_size ||
            !heap->desc.num_descriptors || !heap->memory_size)
            continue;

        if ((size_t)heap->desc.num_descriptors > SIZE_MAX / heap->increment_size)
            continue;

        size_t descriptor_bytes = (size_t)heap->desc.num_descriptors * heap->increment_size;
        size_t heap_bytes = descriptor_bytes < heap->memory_size ? descriptor_bytes : heap->memory_size;
        uintptr_t heap_base = (uintptr_t)heap->memory;

        if (address < heap_base || address - heap_base >= heap_bytes)
            continue;

        size_t offset = (size_t)(address - heap_base);
        size_t available = heap_bytes - offset;
        size_t capture_size = available < SHADER_DUMP_MESH_TABLE_LIMIT ? available : SHADER_DUMP_MESH_TABLE_LIMIT;
        uint64_t descriptor_end = UINT64_MAX;
        bool span_verified = shader_dump_mesh_root_table_span(list->graphics_root_signature,
                                                              root_index,
                                                              &descriptor_end);

        if (span_verified && descriptor_end != UINT64_MAX) {
            if (descriptor_end > SIZE_MAX / heap->increment_size)
                capture_size = 0;
            else {
                size_t table_bytes = (size_t)descriptor_end * heap->increment_size;

                if (table_bytes < capture_size)
                    capture_size = table_bytes;
            }
        }

        if (capture_size > *remaining)
            capture_size = *remaining;

        if (!capture_size) {
            fprintf(meta, "root_table[%u] skipped=dispatch-budget\n", root_index);

            return;
        }

        uint8_t *copy = malloc(capture_size);

        if (!copy) {
            fprintf(meta, "root_table[%u] skipped=out-of-memory\n", root_index);

            return;
        }

        if (!page_mapping_read(copy, address, capture_size)) {
            fprintf(meta,
                    "root_table[%u] heap=%u address=%#llx size=%zu skipped=unreadable\n",
                    root_index,
                    heap_index,
                    (unsigned long long)address,
                    capture_size);
            free(copy);

            return;
        }

        char name[48];
        snprintf(name, sizeof(name), "root_%02u_table", root_index);
        fprintf(meta,
                "root_table[%u] heap=%u type=%u address=%#llx heap_base=%p heap_bytes=%zu "
                "offset=%zu increment=%u aligned=%u captured=%zu truncated=%u\n",
                root_index,
                heap_index,
                heap->desc.type,
                (unsigned long long)address,
                heap->memory,
                heap_bytes,
                offset,
                heap->increment_size,
                offset % heap->increment_size == 0,
                capture_size,
                capture_size < available);
        if (!span_verified)
            fprintf(meta, "root_table[%u]_range_span=unverified\n", root_index);
        else if (descriptor_end == UINT64_MAX)
            fprintf(meta, "root_table[%u]_range_span=unbounded\n", root_index);
        else
            fprintf(meta,
                    "root_table[%u]_range_span=%llu descriptors\n",
                    root_index,
                    (unsigned long long)descriptor_end);
        shader_dump_mesh_blob(meta, dir, name, copy, capture_size, remaining);

        if (heap->desc.type == 0 && heap->increment_size == 32 && offset % 32 == 0)
            shader_dump_mesh_scan_table((struct xbox_device *)list->base.parent,
                                        root_index,
                                        offset,
                                        copy,
                                        capture_size,
                                        meta,
                                        dir,
                                        remaining,
                                        scan);

        free(copy);

        /* Keep a one-descriptor lookahead separate from the legal table
         * snapshot. Some shader metadata offsets appear to address the next
         * slot past the serialized root range; this lets a later capture
         * inspect those bytes without treating them as declared bindings. */
        if (span_verified && descriptor_end != UINT64_MAX &&
            descriptor_end <= SIZE_MAX / heap->increment_size) {
            size_t table_bytes = (size_t)descriptor_end * heap->increment_size;

            if (table_bytes <= capture_size && table_bytes <= available &&
                heap->increment_size <= 256 &&
                heap->increment_size <= available - table_bytes &&
                *remaining >= heap->increment_size) {
                uint8_t tail[256];
                uintptr_t tail_address = heap_base + offset + table_bytes;

                if (page_mapping_read(tail, tail_address, heap->increment_size)) {
                    char tail_name[48];

                    fprintf(meta,
                            "root_table[%u]_tail index=%llu bytes=%u outside=declared_range\n",
                            root_index,
                            (unsigned long long)descriptor_end,
                            heap->increment_size);
                    snprintf(tail_name, sizeof(tail_name), "root_%02u_table_tail", root_index);
                    shader_dump_mesh_blob(meta,
                                          dir,
                                          tail_name,
                                          tail,
                                          heap->increment_size,
                                          remaining);
                } else {
                    fprintf(meta,
                            "root_table[%u]_tail index=%llu skipped=unreadable\n",
                            root_index,
                            (unsigned long long)descriptor_end);
                }
            } else {
                fprintf(meta,
                        "root_table[%u]_tail index=%llu skipped=unavailable\n",
                        root_index,
                        (unsigned long long)descriptor_end);
            }
        }

        return;
    }

    fprintf(meta, "root_table[%u] address=%#llx skipped=outside-bound-heaps\n",
            root_index,
            (unsigned long long)address);
}

void shader_dump_mesh_dispatch(const struct xbox_command_list *list,
                               const void *caller,
                               uint32_t x,
                               uint32_t y,
                               uint32_t z)
{
    if (!shader_dump_active() || !shader_dump_draws || !shader_dump_trace ||
        !x || !y || !z || list->graphics.render_target_count < 3 ||
        !list->graphics.depth_target)
        return;

    pthread_mutex_lock(&shader_dump_lock);

    if (shader_dump_mesh_count >= SHADER_DUMP_MESH_DISPATCH_LIMIT) {
        pthread_mutex_unlock(&shader_dump_lock);

        return;
    }

    unsigned capture_index = ++shader_dump_mesh_count;
    pthread_mutex_unlock(&shader_dump_lock);

    char dir[256];
    FILE *meta = shader_dump_begin(dir, "mesh-dispatch", list, caller);

    if (!meta)
        return;

    size_t remaining = SHADER_DUMP_MESH_DISPATCH_BUDGET;
    struct shader_dump_mesh_scan scan;
    memset(&scan, 0, sizeof(scan));
    scan.input_remaining = SHADER_DUMP_MESH_INPUT_BUDGET;
    const struct com_object *pipeline = list->pipeline_state;
    struct xbox_device *device = (struct xbox_device *)list->base.parent;
    const struct xbox_root_signature *signature = list->graphics_root_signature;

    fprintf(meta,
            "capture_index=%u\ngroups=%u,%u,%u\nselection=nonzero_groups_3plus_rt_depth\n"
            "command_list=%p\ncaller=%p\npipeline=%p\npipeline_name=%s\n"
            "render_target_count=%u\n",
            capture_index,
            x,
            y,
            z,
            (const void *)list,
            caller,
            (const void *)pipeline,
            pipeline && pipeline->name ? pipeline->name : "unknown",
            list->graphics.render_target_count);

    shader_dump_pipeline_state(meta, dir, pipeline, &remaining);

    for (unsigned i = 0; i < DISCOVERY_RENDER_TARGETS; ++i) {
        if (i >= list->graphics.render_target_count)
            break;

        uintptr_t handle = list->graphics.render_targets[i];
        uint8_t descriptor[32];
        char name[48];

        fprintf(meta, "rtv[%u]=%#llx\n", i, (unsigned long long)handle);

        if (handle && page_mapping_read(descriptor, handle, sizeof(descriptor))) {
            snprintf(name, sizeof(name), "rtv_%02u_descriptor", i);
            shader_dump_mesh_blob(meta, dir, name, descriptor, sizeof(descriptor), &remaining);
        } else {
            fprintf(meta, "rtv[%u]_descriptor skipped=unreadable\n", i);
        }
    }

    uintptr_t depth_handle = list->graphics.depth_target;
    uint8_t depth_descriptor[32];

    fprintf(meta,
            "dsv=%#llx\nprimitive_topology=%u\nviewport_count=%u\nscissor_count=%u\n"
            "blend_factor=%.9g,%.9g,%.9g,%.9g\nstencil_ref=%u\n"
            "depth_bounds=%.9g,%.9g\ndepth_bias=%.9g,%.9g,%.9g\n",
            (unsigned long long)list->graphics.depth_target,
            list->primitive_topology,
            list->graphics.viewport_count,
            list->graphics.scissor_count,
            list->graphics.blend_factor[0],
            list->graphics.blend_factor[1],
            list->graphics.blend_factor[2],
            list->graphics.blend_factor[3],
            list->graphics.stencil_ref,
            list->graphics.min_depth_bounds,
            list->graphics.max_depth_bounds,
            list->graphics.depth_bias,
            list->graphics.depth_bias_clamp,
            list->graphics.slope_scaled_depth_bias);

    if (depth_handle && page_mapping_read(depth_descriptor, depth_handle, sizeof(depth_descriptor)))
        shader_dump_mesh_blob(meta, dir, "dsv_descriptor", depth_descriptor, sizeof(depth_descriptor), &remaining);
    else
        fputs("dsv_descriptor skipped=unreadable\n", meta);

    for (unsigned i = 0; i < list->graphics.viewport_count && i < DISCOVERY_VIEWPORTS; ++i) {
        const struct discovery_viewport *viewport = &list->graphics.viewports[i];

        fprintf(meta,
                "viewport[%u]=%.9g,%.9g,%.9g,%.9g,%.9g,%.9g\n",
                i,
                viewport->x,
                viewport->y,
                viewport->width,
                viewport->height,
                viewport->min_depth,
                viewport->max_depth);
    }

    for (unsigned i = 0; i < list->graphics.scissor_count && i < DISCOVERY_VIEWPORTS; ++i) {
        const struct d3d12_rect *scissor = &list->graphics.scissors[i];

        fprintf(meta,
                "scissor[%u]=%d,%d,%d,%d\n",
                i,
                scissor->left,
                scissor->top,
                scissor->right,
                scissor->bottom);
    }

    if (signature && signature->size <= SHADER_DUMP_MESH_ROOT_SIGNATURE_LIMIT) {
        fprintf(meta, "root_signature=%p size=%zu\n", (const void *)signature, signature->size);
        shader_dump_mesh_blob(meta, dir, "root_signature", signature->bytes, signature->size, &remaining);
    } else {
        fprintf(meta,
                "root_signature=%p size=%zu skipped=%s\n",
                (const void *)signature,
                signature ? signature->size : 0,
                signature ? "size-limit" : "unset");
    }

    /* A mesh shader can index the shader-visible heap independently of the
     * bound root-table start. Preserve only its first eight descriptors; this
     * is enough to resolve index-zero lookups without copying a large heap. */
    for (unsigned i = 0; i < list->descriptor_heap_count && i < 2; ++i) {
        const struct xbox_descriptor_heap *heap = list->descriptor_heaps[i];

        if (heap == NULL || heap->memory == NULL || heap->increment_size == 0)
            continue;

        size_t preview_size = (size_t)heap->increment_size * 8;

        if (preview_size > heap->memory_size)
            preview_size = heap->memory_size;

        uint8_t preview[8 * 32];
        char name[48];

        if (preview_size > sizeof(preview) ||
            !page_mapping_read(preview, (uintptr_t)heap->memory, preview_size)) {
            fprintf(meta,
                    "descriptor_heap[%u]_head skipped=unreadable size=%zu\n",
                    i,
                    preview_size);

            continue;
        }

        fprintf(meta,
                "descriptor_heap[%u]_head type=%u base=%p count=%u increment=%u bytes=%zu\n",
                i,
                heap->desc.type,
                heap->memory,
                heap->desc.num_descriptors,
                heap->increment_size,
                preview_size);
        snprintf(name, sizeof(name), "descriptor_heap_%u_head", i);
        shader_dump_mesh_blob(meta, dir, name, preview, preview_size, &remaining);
    }

    unsigned table_count = 0;

    for (unsigned i = 0; i < DISCOVERY_ROOT_SLOTS; ++i) {
        const struct discovery_root_binding *binding = &list->graphics.graphics[i];

        if (binding->kind == DISCOVERY_ROOT_NONE)
            continue;

        fprintf(meta,
                "root[%u] kind=%u address=%#llx constant_mask=%#llx\n",
                i,
                (unsigned)binding->kind,
                (unsigned long long)binding->address,
                (unsigned long long)binding->constant_mask);

        if (binding->kind == DISCOVERY_ROOT_CONSTANTS) {
            uint8_t constants[sizeof(binding->constant_mask) + sizeof(binding->constants)];
            char name[48];

            memcpy(constants, &binding->constant_mask, sizeof(binding->constant_mask));
            memcpy(constants + sizeof(binding->constant_mask),
                   binding->constants,
                   sizeof(binding->constants));
            snprintf(name, sizeof(name), "root_%02u_constants", i);
            shader_dump_mesh_blob(meta, dir, name, constants, sizeof(constants), &remaining);
        } else if (binding->kind == DISCOVERY_ROOT_TABLE) {
            if (table_count >= SHADER_DUMP_MESH_TABLE_COUNT_LIMIT) {
                fprintf(meta, "root_table[%u] skipped=table-count-limit\n", i);

                continue;
            }

            ++table_count;
            shader_dump_mesh_root_table(list, i, binding->address, meta, dir, &remaining, &scan);
        } else if (binding->kind == DISCOVERY_ROOT_CBV ||
                   binding->kind == DISCOVERY_ROOT_SRV ||
                   binding->kind == DISCOVERY_ROOT_UAV) {
            size_t preview_size = SHADER_DUMP_MESH_ROOT_PREVIEW_LIMIT;
            uint8_t *preview;
            char name[48];

            if (preview_size > remaining)
                preview_size = remaining;

            if (!preview_size) {
                fprintf(meta, "root[%u] skipped=dispatch-budget\n", i);

                continue;
            }

            preview = malloc(preview_size);

            if (!preview) {
                fprintf(meta, "root[%u] skipped=out-of-memory\n", i);

                continue;
            }

            if (!device || !native_guest_read(device, binding->address, preview, preview_size)) {
                fprintf(meta, "root[%u] preview_size=%zu skipped=unreadable\n", i, preview_size);
                free(preview);

                continue;
            }

            snprintf(name, sizeof(name), "root_%02u_address", i);
            shader_dump_mesh_blob(meta, dir, name, preview, preview_size, &remaining);
            free(preview);
        }
    }

    fclose(meta);
}

static void shader_dump_pipeline_state(FILE *meta,
                                       const char *dir,
                                       const void *pipeline,
                                       size_t *remaining)
{
    for (unsigned depth = 0; pipeline && depth < 16; ++depth) {
        const struct com_object *object = pipeline;

        if (!object->name) {
            fprintf(meta, "pipeline_chain[%u] skipped=unnamed-object address=%p\n", depth, pipeline);

            return;
        }

        fprintf(meta, "pipeline_chain[%u] address=%p name=%s\n", depth, pipeline, object->name);

        if (!strcmp(object->name, "GraphicsPipelineStateX")) {
            const struct xbox_graphics_pipeline_state *graphics = pipeline;

            for (unsigned i = 0; i < 6; ++i) {
                const struct compute_pipeline_part *part = &graphics->parts[i];
                char name[48];

                fprintf(meta,
                        "pipeline_part[%u] address=%p size=%zu\n",
                        i,
                        part->data,
                        part->size);
                snprintf(name, sizeof(name), "pipeline_part_%u", i);
                shader_dump_mesh_blob(meta, dir, name, part->data, part->size, remaining);
            }

            return;
        }

        if (strcmp(object->name, "DerivedPipelineStateX")) {
            fprintf(meta, "pipeline_chain[%u] skipped=unsupported-pipeline-type\n", depth);

            return;
        }

        const struct xbox_derived_pipeline_state *derived = pipeline;
        size_t records_size;

        fprintf(meta,
                "derived_record_count=%u derived_record_stride=%zu\n",
                derived->record_count,
                sizeof(*derived->records));

        if (derived->record_count > 64 ||
            __builtin_mul_overflow((size_t)derived->record_count,
                                   sizeof(*derived->records),
                                   &records_size)) {
            fputs("derived_records skipped=count-limit\n", meta);
        } else {
            shader_dump_mesh_blob(meta,
                                  dir,
                                  "derived_records",
                                  derived->records,
                                  records_size,
                                  remaining);

            for (uint32_t i = 0; i < derived->record_count; ++i)
                fprintf(meta, "derived_record[%u].type=%u\n", i, derived->records[i].type);
        }

        pipeline = derived->original;
    }

    if (!pipeline)
        fputs("pipeline_state skipped=null\n", meta);
    else
        fputs("pipeline_state skipped=chain-depth-limit\n", meta);
}
