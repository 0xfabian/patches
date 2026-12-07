#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/debug/frame_capture.h"
#include "internal/debug/shader_dump.h"
#include "internal/gfx10/descriptor.h"
#include "internal/gfx10/texture.h"
#include "internal/memory.h"

/* One-shot guest command capture. This observes the existing implementation;
 * it does not execute missing guest shaders or change Vulkan synchronization.
 * All dump offsets refer to blobs.bin; commands/resources are linked by event.
 * Lock order: work_lock -> fc_lock -> page_mapping_lock/resource_lock.
 * No capture hook is called while holding either of the latter locks. */
#define FC_TOTAL_LIMIT (UINT64_C(1024) * 1024 * 1024)

#define FC_BULK_LIMIT (UINT64_C(768) * 1024 * 1024)

#define FC_BLOB_LIMIT (16u * 1024u * 1024u)

#define FC_HEAP_LIMIT (64u * 1024u * 1024u)

#define FC_TABLE_SLOTS 64u

#define FC_CACHE_SIZE 65536u

struct fc_cache_entry {
    uint64_t a, b, c, id;
};

static void fc_descriptor(uint64_t event, const struct xbox_command_list *l,
                          uint64_t handle, const uint32_t w[8], bool follow);

static pthread_mutex_t fc_lock = PTHREAD_MUTEX_INITIALIZER;

static atomic_bool fc_active;

static bool fc_started;

static bool fc_finished;

static FILE *fc_events;

static FILE *fc_refs;

static FILE *fc_blobs;

static FILE *fc_index;

static struct xbox_command_queue *fc_present_queue;

static unsigned fc_phase;

static uint64_t fc_serial;

static uint64_t fc_list_serial;

static uint64_t fc_bytes;

static uint64_t fc_pending;

static uint64_t fc_skips;

static char fc_dir[256];

static struct fc_cache_entry *fc_blob_cache;

static struct fc_cache_entry *fc_range_cache;

static struct fc_cache_entry *fc_object_cache;

static struct fc_cache_entry *fc_cache_find(struct fc_cache_entry *table,
                                            uint64_t a, uint64_t b, uint64_t c)
{
    if (!table)
        return NULL;
    uint64_t h = (a ^ (b * UINT64_C(0x9e3779b97f4a7c15)) ^
                  (c * UINT64_C(0xbf58476d1ce4e5b9)));
    h ^= h >> 30;
    h *= UINT64_C(0xbf58476d1ce4e5b9);
    h ^= h >> 27;
    size_t i = (size_t)h & (FC_CACHE_SIZE - 1);
    for (unsigned n = 0; n < 128; ++n, i = (i + 1) & (FC_CACHE_SIZE - 1))
        if (!table[i].id || (table[i].a == a && table[i].b == b && table[i].c == c))
            return &table[i];
    return NULL;
}

static void fc_cache_set(struct fc_cache_entry *e, uint64_t a, uint64_t b,
                         uint64_t c, uint64_t id)
{
    if (e)
        *e = (struct fc_cache_entry){a, b, c, id};
}

static void fc_skip(uint64_t event, const char *role, uint64_t va, uint64_t size,
                    const char *why)
{
    ++fc_skips;
    fprintf(fc_refs, "%llu\t%s\t%#llx\t%llu\t0\t-\t%s\n",
            (unsigned long long)event, role, (unsigned long long)va,
            (unsigned long long)size, why);
}

/* Blob id is byte offset + 1, so zero means missing. Hash only deduplicates;
 * all payloads and their exact byte counts remain available in the archive. */
static uint64_t fc_store(uint64_t event, const char *role, uint64_t va,
                         uint64_t requested, const void *p, size_t n)
{
    if (!p || !n) {
        fc_skip(event, role, va, requested, "empty");
        return 0;
    }
    uint64_t hash = shader_blob_hash(p, n);
    struct fc_cache_entry *e = fc_cache_find(fc_blob_cache, hash, n, 0);
    uint64_t id = e ? e->id : 0;
    if (!id) {
        if (n > FC_TOTAL_LIMIT - fc_bytes) {
            fc_skip(event, role, va, requested, "capture-budget");
            return 0;
        }
        id = fc_bytes + 1;
        if (fwrite(p, 1, n, fc_blobs) != n) {
            /* Subsequent blobs cannot be assigned reliable offsets. */
            fc_bytes = FC_TOTAL_LIMIT;
            fc_skip(event, role, va, requested, "blob-write-failed");
            return 0;
        }
        fc_bytes += n;
        fc_cache_set(e, hash, n, 0, id);
        fprintf(fc_index, "%llu\t%llu\t%zu\t%016llx\n",
                (unsigned long long)id, (unsigned long long)(id - 1), n,
                (unsigned long long)hash);
    }
    fprintf(fc_refs, "%llu\t%s\t%#llx\t%llu\t%zu\t%llu\t%s\n",
            (unsigned long long)event, role, (unsigned long long)va,
            (unsigned long long)requested, n, (unsigned long long)id,
            n == requested ? "snapshot" : "prefix");
    return id;
}

static uint64_t fc_host_blob(uint64_t event, const char *role, const void *p, size_t n)
{
    if (!n)
        return 0;
    if (n > FC_BLOB_LIMIT) {
        fc_skip(event, role, (uintptr_t)p, n, "host-blob-limit");
        return 0;
    }
    return fc_store(event, role, (uintptr_t)p, n, p, n);
}

/* For bulk geometry, record the first observed version, not a fictional
 * execution-time snapshot. Small constants and root tables are versioned. */
static uint64_t fc_memory(uint64_t event, const char *role, struct xbox_device *dev,
                          uint64_t va, uint64_t requested, size_t limit,
                          bool host, bool first_only, void *inspect, size_t inspect_size)
{
    if (!va || !requested || requested > UINT64_MAX - va) {
        fc_skip(event, role, va, requested, "invalid-range");
        return 0;
    }
    size_t n = requested < limit ? (size_t)requested : limit;
    uint64_t key = (uintptr_t)dev ^ (host ? 1u : 0u) ^ ((uint64_t)fc_phase << 56);
    struct fc_cache_entry *e = first_only ? fc_cache_find(fc_range_cache, va, n, key) : NULL;
    if (e && e->id && !inspect) {
        fprintf(fc_refs, "%llu\t%s\t%#llx\t%llu\t%zu\t%llu\tfirst-version-reused\n",
                (unsigned long long)event, role, (unsigned long long)va,
                (unsigned long long)requested, n, (unsigned long long)e->id);
        return e->id;
    }
    if (fc_bytes >= FC_TOTAL_LIMIT || (n > 65536 && fc_bytes >= FC_BULK_LIMIT)) {
        fc_skip(event, role, va, requested, "capture-budget");
        return 0;
    }
    void *p = malloc(n);
    if (!p) {
        fc_skip(event, role, va, requested, "allocation-failed");
        return 0;
    }
    bool ok = host ? page_mapping_read(p, va, n) : native_guest_read(dev, va, p, n);
    uint64_t id = 0;
    if (ok) {
        if (inspect && inspect_size <= n)
            memcpy(inspect, p, inspect_size);
        id = fc_store(event, role, va, requested, p, n);
        if (id)
            fc_cache_set(e, va, n, key, id);
    } else
        fc_skip(event, role, va, requested, "unreadable");
    free(p);
    return id;
}

static void fc_root(uint64_t event, const char *role, const struct xbox_root_signature *r)
{
    if (r)
        fc_host_blob(event, role, r->bytes, r->size);
}

static void fc_pipeline(uint64_t event, const void *p)
{
    for (unsigned depth = 0; p && depth < 16; ++depth) {
        const struct com_object *o = p;
        if (!o->name) {
            fc_skip(event, "pipeline", (uintptr_t)p, 0, "unnamed");
            return;
        }
        fprintf(fc_events, "%llu\tpipeline\t%p\t%s\t%u\n",
                (unsigned long long)event, p, o->name, depth);
        if (!strcmp(o->name, "DerivedPipelineStateX")) {
            const struct xbox_derived_pipeline_state *d = p;
            fc_host_blob(event, "derived-records", d->records,
                         (size_t)d->record_count * sizeof(*d->records));
            p = d->original;
            continue;
        }
        const struct compute_pipeline_part *parts = NULL;
        unsigned count = 0;
        if (!strcmp(o->name, "ComputePipelineStateX")) {
            const struct xbox_compute_pipeline_state *q = p;
            parts = q->parts;
            count = 4;
            fc_root(event, "pso-root", q->root_signature);
        } else if (!strcmp(o->name, "GraphicsPipelineStateX")) {
            const struct xbox_graphics_pipeline_state *q = p;
            parts = q->parts;
            count = 6;
            fc_root(event, "pso-root", q->root_signature);
        }
        if (!parts) {
            fc_skip(event, "pipeline", (uintptr_t)p, 0, "original-parts-not-retained");
            return;
        }
        for (unsigned i = 0; i < count; ++i) {
            char role[32];
            snprintf(role, sizeof(role), "pipeline-part-%u", i);
            fc_host_blob(event, role, parts[i].data, parts[i].size);
        }
        return;
    }
}

static void fc_resource_manifest(uint64_t event, struct xbox_device *dev)
{
    uint64_t key = (uintptr_t)dev;
    uint64_t version = 1 + ((uint64_t)fc_phase << 56);
    struct fc_cache_entry *e = fc_cache_find(fc_object_cache, key, 0, version);
    if (e && e->id)
        return;
    fc_cache_set(e, key, 0, version, 1);
    pthread_rwlock_rdlock(&page_mapping_lock);
    if (dev->mapping_capacity)
        fc_host_blob(event, "mapping-table-baseline", dev->mappings,
                     dev->mapping_capacity * sizeof(*dev->mappings));
    pthread_rwlock_unlock(&page_mapping_lock);
    pthread_mutex_lock(&dev->resource_lock);
    for (struct xbox_resource *r = dev->resources; r; r = r->resource_next)
        fprintf(fc_events, "%llu\tresource\t%p\t%p\t%#llx\t%llu\t%u\t%llu\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\n",
                (unsigned long long)event, (void *)dev, (void *)r,
                (unsigned long long)r->gpu_address, (unsigned long long)r->owned_size,
                r->desc.dimension, (unsigned long long)r->desc.width, r->desc.height,
                (unsigned)r->desc.depth_or_array_size, (unsigned)r->desc.mip_levels,
                r->desc.format, r->desc.sample_count, r->desc.layout, r->desc.flags,
                r->initial_state, r->vulkan_image != NULL);
    pthread_mutex_unlock(&dev->resource_lock);
}

static void fc_texture(uint64_t event, struct xbox_device *dev, const uint32_t w[8])
{
    uint64_t va = ((uint64_t)(w[1] & 255u) << 40) | ((uint64_t)w[0] << 8);
    if (!va)
        return;
    /* Raw CPU backing only if allocation size is known. Render target content
     * in VkImage is deliberately not represented as a guest-memory snapshot. */
    uint64_t n = 0;
    bool native = false, found = false;
    pthread_mutex_lock(&dev->resource_lock);
    for (struct xbox_resource *r = dev->resources; r; r = r->resource_next)
        if (r->gpu_address == va && r->desc.dimension != 1) {
            n = r->owned_size;
            native = r->vulkan_image != NULL;
            found = true;
            break;
        }
    pthread_mutex_unlock(&dev->resource_lock);
    if (native) {
        fc_skip(event, "texture-raw", va, n, "native-image-no-readback");
        return;
    }
    if (!n && w[7] != NATIVE_RT_SRV_TAG && (w[2] & 0x80000000u)) {
        unsigned width = (((w[2] & 0x3fffu) << 2) | (w[1] >> 30)) + 1;
        unsigned height = ((w[2] >> 14) & 0x3fffu) + 1;
        unsigned mode = (w[3] >> 20) & 31u, levels = ((w[5] >> 4) & 15u) + 1;
        unsigned dx = 0, b = 0, ch = 0;
        bool bc = false;
        struct guest_texture_level layout;
        if (native_format((w[1] >> 20) & 511u, &dx, &b, &ch, &bc) &&
            guest_texture_level_layout(width, height, levels, 0, mode, b, bc, (w[4] & 0x1fffu) + 1, &layout))
            n = layout.offset + layout.footprint;
    }
    if (n)
        fc_memory(event, "texture-raw", dev, va, n, FC_BLOB_LIMIT, false, true, NULL, 0);
    else
        fc_skip(event, "texture-raw", va, n, found ? "unknown-allocation-size" : "unregistered-or-unsupported-layout");
}

static void fc_bindless(uint64_t event, const struct xbox_command_list *l, uint32_t index)
{
    for (unsigned i = 0; i < l->descriptor_heap_count && i < 2; ++i) {
        const struct xbox_descriptor_heap *h = l->descriptor_heaps[i];
        if (!h || h->desc.type != 0 || h->increment_size != 32 || index >= h->desc.num_descriptors ||
            (uint64_t)index * 32 + 32 > h->memory_size)
            continue;
        uint64_t handle = (uintptr_t)h->memory + (uint64_t)index * 32;
        uint32_t w[8];
        if (page_mapping_read(w, handle, sizeof(w))) {
            /* Only follow observed buffer descriptors, not arbitrary integer
             * constants that happen to land on an occupied texture slot. */
            if (w[3] == 0x31016facu || w[3] == 0x01016facu || w[3] == 0x0002403cu) {
                fc_store(event, "bindless-candidate", handle, sizeof(w), w, sizeof(w));
                fc_descriptor(event, l, handle, w, false);
            }
        }
        return;
    }
}

static void fc_descriptor(uint64_t event, const struct xbox_command_list *l,
                          uint64_t handle, const uint32_t w[8], bool follow)
{
    struct xbox_device *dev = (void *)l->base.parent;
    if ((w[3] >> 28) == 9) {
        fc_texture(event, dev, w);
        return;
    }
    uint64_t va = w[0] | ((uint64_t)(w[1] & 65535u) << 32), n = 0;
    unsigned stride = (w[1] >> 16) & 0x3fffu;
    struct shader_dump_buffer_view view;
    if (w[3] == 0x0002403cu)
        n = (uint64_t)w[2] * (stride ? stride : 1);
    else if (w[3] == 0x31016facu)
        n = (uint64_t)w[2] * (stride ? stride : 1);
    else if (w[3] == 0x01016facu && stride)
        n = (uint64_t)w[2] * stride;
    else if (shader_dump_gfx10_buffer_view((const uint8_t *)w, 32, &view))
        n = view.span;
    if (!va || !n)
        return;
    fprintf(fc_events, "%llu\tview\t%#llx\t%#llx\t%llu\t%#x\t%u\t%u\n",
            (unsigned long long)event, (unsigned long long)handle, (unsigned long long)va,
            (unsigned long long)n, w[3], stride, w[2]);
    uint32_t cb[24];
    bool cb_follow = follow && w[3] == 0x0002403cu && n >= sizeof(cb) && n <= 65536;
    bool batch = follow && w[3] == 0x01016facu && stride == 176 && w[2] >= 1 && w[2] <= 6144;
    /* Batch records are copied separately so the candidate scan sees the same
     * bytes stored in the blob, rather than a later CPU update. */
    if (batch) {
        uint64_t batch_key = 2 + ((uint64_t)fc_phase << 56);
        struct fc_cache_entry *e = fc_cache_find(fc_object_cache, va, (uintptr_t)dev, batch_key);
        if (e && e->id) {
            fc_memory(event, "job-table", dev, va, n, FC_BLOB_LIMIT, false, true, NULL, 0);
            return;
        }
        if (fc_bytes >= FC_BULK_LIMIT) {
            fc_skip(event, "job-table", va, n, "capture-budget");
            return;
        }
        uint32_t *jobs = malloc((size_t)n);
        if (jobs && native_guest_read(dev, va, jobs, (size_t)n)) {
            uint64_t id = fc_store(event, "job-table", va, n, jobs, (size_t)n);
            uint64_t range_key = (uintptr_t)dev ^ ((uint64_t)fc_phase << 56);
            fc_cache_set(fc_cache_find(fc_range_cache, va, n, range_key), va, n, range_key, id);
            fc_cache_set(e, va, (uintptr_t)dev, batch_key, id);
            for (unsigned j = 0; j < w[2]; ++j) {
                const uint32_t *row = jobs + j * 44;
                if (row[17] && row[17] < 1000000u)
                    fc_bindless(event, l, row[18]);
            }
        } else
            fc_skip(event, "job-table", va, n, "unreadable-or-allocation");
        free(jobs);
        return;
    }
    uint64_t id = fc_memory(event, w[3] == 0x0002403cu ? "cbv" : "buffer", dev, va, n, FC_BLOB_LIMIT,
                            false, n > 65536, cb_follow ? cb : NULL, cb_follow ? sizeof(cb) : 0);
    if (id && cb_follow && cb[14] && cb[14] < 1000000u) {
        /* The observed direct animation ABI: source/remap/output candidates.
         * Label as candidates; not every constant buffer uses this ABI. */
        for (unsigned i = 16; i <= 18; ++i)
            fc_bindless(event, l, cb[i]);
    }
}

static void fc_tables(uint64_t event, const struct xbox_command_list *l,
                      const struct discovery_root_binding *roots,
                      const struct xbox_root_signature *sig)
{
    struct xbox_device *dev = (void *)l->base.parent;
    for (unsigned i = 0; i < l->descriptor_heap_count && i < 2; ++i) {
        const struct xbox_descriptor_heap *h = l->descriptor_heaps[i];
        if (!h)
            continue;
        fprintf(fc_events, "%llu\theap\t%u\t%p\t%u\t%p\t%zu\t%u\t%u\n",
                (unsigned long long)event, i, (const void *)h, h->desc.type, h->memory,
                h->memory_size, h->desc.num_descriptors, h->increment_size);
        fc_memory(event, "heap-first-version", dev, (uintptr_t)h->memory, h->memory_size,
                  FC_HEAP_LIMIT, true, true, NULL, 0);
    }
    for (unsigned i = 0; i < DISCOVERY_ROOT_SLOTS; ++i) {
        const struct discovery_root_binding *r = roots + i;
        if (!r->kind)
            continue;
        char role[40];
        snprintf(role, sizeof(role), "root-%u", i);
        fprintf(fc_events, "%llu\troot\t%u\t%u\t%#llx\t%#llx\n",
                (unsigned long long)event, i, (unsigned)r->kind,
                (unsigned long long)r->address, (unsigned long long)r->constant_mask);
        if (r->kind == DISCOVERY_ROOT_CONSTANTS) {
            fc_host_blob(event, role, r->constants, sizeof(r->constants));
            continue;
        }
        if (r->kind != DISCOVERY_ROOT_TABLE) {
            fc_memory(event, role, dev, r->address, 256, 256, false, false, NULL, 0);
            continue;
        }
        const struct xbox_descriptor_heap *heap = NULL;
        for (unsigned j = 0; j < l->descriptor_heap_count && j < 2; ++j) {
            const struct xbox_descriptor_heap *h = l->descriptor_heaps[j];
            if (h && h->memory && h->increment_size && r->address >= (uintptr_t)h->memory &&
                r->address - (uintptr_t)h->memory < h->memory_size) {
                heap = h;
                break;
            }
        }
        if (!heap) {
            fc_skip(event, role, r->address, 0, "table-not-in-bound-heap");
            continue;
        }
        uint64_t span = 0;
        bool verified = shader_dump_mesh_root_table_span(sig, i, &span);
        uint64_t avail = (heap->memory_size - (r->address - (uintptr_t)heap->memory)) / heap->increment_size;
        uint64_t slots = verified && span < avail ? span : avail;
        uint64_t requested = slots * heap->increment_size;
        uint32_t words[FC_TABLE_SLOTS * 8];
        size_t limit = FC_TABLE_SLOTS * (size_t)heap->increment_size;
        if (limit > sizeof(words))
            limit = sizeof(words);
        size_t bytes = requested < limit ? (size_t)requested : limit;
        if (!bytes)
            continue;
        if (!fc_memory(event, role, dev, r->address, requested, limit, true, false, words, bytes))
            continue;
        if (!verified)
            fprintf(fc_events, "%llu\ttable-span-unknown\t%u\n", (unsigned long long)event, i);
        if (heap->desc.type == 0 && heap->increment_size == 32)
            for (size_t off = 0; off + 32 <= bytes; off += 32)
                fc_descriptor(event, l, r->address + off, words + off / 4, true);
    }
}

static uint64_t fc_new_event(struct xbox_command_list *l, const char *kind)
{
    if (!l->capture_id) {
        l->capture_id = ++fc_list_serial;
        fprintf(fc_events, "%llu\tlist-begin\t%llu\t%p\tpartial\n",
                (unsigned long long)++fc_serial, (unsigned long long)l->capture_id, (void *)l);
    }
    uint64_t event = ++fc_serial;
    ++l->capture_events;
    fprintf(fc_events, "%llu\tcommand\t%llu\t%p\t%s\t%zu\n",
            (unsigned long long)event, (unsigned long long)l->capture_id, (void *)l, kind, l->write_count);
    return event;
}

void fc_list_begin(struct xbox_command_list *l)
{
    l->capture_id = 0;
    l->capture_events = 0;
    if (!atomic_load_explicit(&fc_active, memory_order_relaxed))
        return;
    pthread_mutex_lock(&fc_lock);
    if (atomic_load_explicit(&fc_active, memory_order_relaxed)) {
        l->capture_id = ++fc_list_serial;
        fprintf(fc_events, "%llu\tlist-begin\t%llu\t%p\tcomplete-from-reset-or-create\n",
                (unsigned long long)++fc_serial, (unsigned long long)l->capture_id, (void *)l);
    }
    pthread_mutex_unlock(&fc_lock);
}

void fc_draw(struct xbox_command_list *l, const void *caller, const char *kind,
             uint32_t x, uint32_t y, uint32_t z, int32_t base_vertex, uint32_t first_instance,
             const struct xbox_command_signature *signature, struct xbox_resource *args,
             uint64_t arg_offset, struct xbox_resource *counts, uint64_t count_offset)
{
    if (!atomic_load_explicit(&fc_active, memory_order_relaxed))
        return;
    pthread_mutex_lock(&fc_lock);
    if (!atomic_load_explicit(&fc_active, memory_order_relaxed))
        goto out;
    uint64_t event = fc_new_event(l, kind);
    const struct discovery_graphics_state *g = &l->graphics;
    struct xbox_device *dev = (void *)l->base.parent;
    bool compute = !strcmp(kind, "dispatch_xyz") || (signature && signature->argument.type == 2);
    fprintf(fc_events, "%llu\targuments\t%p\t%p\t%u\t%u\t%u\t%d\t%u\t%u\t%u\n",
            (unsigned long long)event, caller, l->pipeline_state, x, y, z, base_vertex, first_instance,
            l->primitive_topology, compute);
    fc_resource_manifest(event, dev);
    fc_pipeline(event, l->pipeline_state);
    fc_root(event, "bound-graphics-root", l->graphics_root_signature);
    fc_root(event, "bound-compute-root", g->compute_root_signature);
    fc_tables(event, l, compute ? g->compute : g->graphics,
              compute ? g->compute_root_signature : l->graphics_root_signature);
    {
        /* Record the full discovery state (including all roots, IA, viewport,
         * scissor, target handles, blend, depth and predication). Host pointer
         * values are opaque IDs, not dereferenceable replay pointers. */
        fc_host_blob(event, "discovery-state", g, sizeof(*g));
        fprintf(fc_events, "%llu\tlist-state\t%u\t%u\t%u\t%u\t%u\t%#llx\n",
                (unsigned long long)event, l->desc.type, l->shading_rate, l->shading_rate_combiners[0],
                l->shading_rate_combiners[1], (unsigned)l->slot_75_enabled, (unsigned long long)l->compute_unit_mask);
    }
    if (!compute) {
        for (unsigned i = 0; i < DISCOVERY_VERTEX_SLOTS; ++i) {
            const struct discovery_buffer_view *v = g->vertex_buffers + i;
            if (v->address && v->size)
                fc_memory(event, "ia-vertex", dev, v->address, v->size,
                          FC_BLOB_LIMIT, false, true, NULL, 0);
        }
        if (g->has_index_buffer && g->index_buffer.address && g->index_buffer.size)
            fc_memory(event, "ia-index", dev, g->index_buffer.address, g->index_buffer.size,
                      FC_BLOB_LIMIT, false, true, NULL, 0);
        for (unsigned i = 0; i < g->render_target_count && i < DISCOVERY_RENDER_TARGETS; ++i)
            fc_memory(event, "rtv", dev, g->render_targets[i], 32, 32, true, false, NULL, 0);
        if (g->depth_target)
            fc_memory(event, "dsv", dev, g->depth_target, 32, 32, true, false, NULL, 0);
    }
    if (g->predicate_buffer)
        fprintf(fc_events, "%llu\tpredicate\t%p\t%llu\t%u\n",
                (unsigned long long)event, (void *)g->predicate_buffer,
                (unsigned long long)g->predicate_offset, g->predicate_operation);
    if (signature || args || counts) {
        fprintf(fc_events, "%llu\tindirect\t%p\t%u\t%u\t%p\t%#llx\t%llu\t%p\t%#llx\t%llu\n",
                (unsigned long long)event, (const void *)signature, signature ? signature->argument.type : UINT32_MAX,
                signature ? signature->byte_stride : 0, (void *)args,
                (unsigned long long)(args ? args->gpu_address : 0), (unsigned long long)arg_offset, (void *)counts,
                (unsigned long long)(counts ? counts->gpu_address : 0), (unsigned long long)count_offset);
        if (signature)
            fc_host_blob(event, "indirect-signature", &signature->argument, sizeof(signature->argument));
        if (args && signature && args->desc.dimension == 1 && arg_offset <= args->desc.width) {
            uint64_t n = (uint64_t)x * signature->byte_stride;
            if (n > args->desc.width - arg_offset)
                n = args->desc.width - arg_offset;
            if (n)
                fc_memory(event, "indirect-args-cpu-visible", dev, args->gpu_address + arg_offset, n,
                          FC_BLOB_LIMIT, false, false, NULL, 0);
        }
        if (counts && counts->desc.dimension == 1 && count_offset <= counts->desc.width &&
            counts->desc.width - count_offset >= 4)
            fc_memory(event, "indirect-count-cpu-visible", dev, counts->gpu_address + count_offset, 4, 4,
                      false, false, NULL, 0);
    }
out:
    pthread_mutex_unlock(&fc_lock);
}

void fc_aux(struct xbox_command_list *l, const char *kind, const void *data, size_t size,
            uint64_t a, uint64_t b, uint64_t c)
{
    if (!atomic_load_explicit(&fc_active, memory_order_relaxed))
        return;
    pthread_mutex_lock(&fc_lock);
    if (atomic_load_explicit(&fc_active, memory_order_relaxed)) {
        uint64_t event = fc_new_event(l, kind);
        fprintf(fc_events, "%llu\taux\t%#llx\t%#llx\t%#llx\n",
                (unsigned long long)event, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);
        if (data && size)
            fc_memory(event, kind, (void *)l->base.parent, (uintptr_t)data, size,
                      FC_BLOB_LIMIT, true, false, NULL, 0);
        if (!strcmp(kind, "memory-op") && size == sizeof(struct deferred_gpu_write)) {
            const struct deferred_gpu_write *op = data;
            if (op && op->bulk_kind == 1 && op->source && op->size)
                fc_memory(event, "copy-source-cpu-visible", (void *)l->base.parent, op->source,
                          op->size, FC_BLOB_LIMIT, false, true, NULL, 0);
        }
    }
    pthread_mutex_unlock(&fc_lock);
}

void fc_snapshot_list(struct queue_submission_list *dst, const struct xbox_command_list *src)
{
    if (!atomic_load_explicit(&fc_active, memory_order_relaxed))
        return;
    /* Same caller owns the source list; never retain it for the worker. */
    dst->capture_id = src->capture_id;
    dst->capture_events = src->capture_events;
}

static void fc_close(void)
{
    if (fc_finished || !fc_started || fc_phase < 3 || fc_pending)
        return;
    fprintf(fc_events, "%llu\tend\tbytes=%llu\tskips=%llu\n", (unsigned long long)++fc_serial,
            (unsigned long long)fc_bytes, (unsigned long long)fc_skips);
    bool ok = !ferror(fc_events) && !ferror(fc_refs) && !ferror(fc_index) && !ferror(fc_blobs);
    if (fclose(fc_events))
        ok = false;
    if (fclose(fc_refs))
        ok = false;
    if (fclose(fc_index))
        ok = false;
    if (fclose(fc_blobs))
        ok = false;
    fc_events = fc_refs = fc_index = fc_blobs = NULL;
    free(fc_blob_cache);
    free(fc_range_cache);
    free(fc_object_cache);
    fc_blob_cache = fc_range_cache = fc_object_cache = NULL;
    fc_finished = true;
    char path[320];
    snprintf(path, sizeof(path), "%s/%s", fc_dir, ok ? "complete.marker" : "io-error.marker");
    FILE *f = fopen(path, "w");
    if (f)
        fclose(f);
    if (ok)
        log_info("[frame capture] finished: %s (%llu skipped reads/limits)", fc_dir, (unsigned long long)fc_skips);
    else
        log_err("[frame capture] I/O error: %s (%llu skipped reads/limits)", fc_dir, (unsigned long long)fc_skips);
}

static bool fc_open(void)
{
    /* No mkdir or file creation in the loader directory. The request file
     * is created externally under ../tmp and consumed once per process. */
    if (access("../tmp/frame_capture.request", F_OK))
        return false;
    snprintf(fc_dir, sizeof(fc_dir), "../tmp/frame_capture-XXXXXX");
    if (!mkdtemp(fc_dir)) {
        log_err("[frame capture] mkdtemp: %s", strerror(errno));
        return false;
    }
    fc_started = true;
    unlink("../tmp/frame_capture.request");
    char path[320];
#define FC_OPEN_FILE(member, name, mode)                     \
    do {                                                     \
        snprintf(path, sizeof(path), "%s/%s", fc_dir, name); \
        member = fopen(path, mode);                          \
    } while (0)
    FC_OPEN_FILE(fc_events, "events.tsv", "w");
    FC_OPEN_FILE(fc_refs, "references.tsv", "w");
    FC_OPEN_FILE(fc_index, "blobs.tsv", "w");
    FC_OPEN_FILE(fc_blobs, "blobs.bin", "wb");
#undef FC_OPEN_FILE
    fc_blob_cache = calloc(FC_CACHE_SIZE, sizeof(*fc_blob_cache));
    fc_range_cache = calloc(FC_CACHE_SIZE, sizeof(*fc_range_cache));
    fc_object_cache = calloc(FC_CACHE_SIZE, sizeof(*fc_object_cache));
    if (!fc_events || !fc_refs || !fc_index || !fc_blobs || !fc_blob_cache || !fc_range_cache || !fc_object_cache) {
        if (fc_events)
            fclose(fc_events);
        if (fc_refs)
            fclose(fc_refs);
        if (fc_index)
            fclose(fc_index);
        if (fc_blobs)
            fclose(fc_blobs);
        free(fc_blob_cache);
        free(fc_range_cache);
        free(fc_object_cache);
        fc_finished = true;
        log_err("[frame capture] initialization failed: %s", fc_dir);
        return false;
    }
    setvbuf(fc_events, NULL, _IOFBF, 256 * 1024);
    setvbuf(fc_refs, NULL, _IOFBF, 256 * 1024);
    setvbuf(fc_blobs, NULL, _IOFBF, 1024 * 1024);
    fputs("event\trole\taddress\trequested_bytes\tcaptured_bytes\tblob_id\tstatus\n", fc_refs);
    fputs("blob_id\toffset\tbytes\tfnv1a64\n", fc_index);
    fputs("# guest-frame-capture-v1; recording-time CPU-visible resources; not GPU readback\n", fc_events);
    fprintf(fc_events, "# ABI discovery_state=%zu root_binding=%zu graphics_roots=%zu compute_roots=%zu viewports=%zu scissors=%zu vb=%zu ib=%zu render_targets=%zu memory_op=%zu\n",
            sizeof(struct discovery_graphics_state), sizeof(struct discovery_root_binding),
            offsetof(struct discovery_graphics_state, graphics), offsetof(struct discovery_graphics_state, compute),
            offsetof(struct discovery_graphics_state, viewports), offsetof(struct discovery_graphics_state, scissors),
            offsetof(struct discovery_graphics_state, vertex_buffers), offsetof(struct discovery_graphics_state, index_buffer),
            offsetof(struct discovery_graphics_state, render_targets), sizeof(struct deferred_gpu_write));
    fc_phase = 1;
    atomic_store_explicit(&fc_active, true, memory_order_relaxed);
    log_info("[frame capture] started: %s", fc_dir);
    return true;
}

/* Called only after enqueue capacity validation, while work_lock is held.
 * Enqueue serial is an observation of CPU submission order, NOT a global
 * total order of execution on multiple independent GPU queues. */
void fc_enqueue(struct xbox_command_queue *q, struct queue_job *job)
{
    if (!atomic_load_explicit(&fc_active, memory_order_relaxed) &&
        (job->kind != QUEUE_JOB_PRESENT || !job->has_plane || !job->present_address))
        return;
    pthread_mutex_lock(&fc_lock);
    if (fc_finished)
        goto out;
    bool boundary = job->kind == QUEUE_JOB_PRESENT && job->has_plane && job->present_address;
    if (!fc_started) {
        if (!boundary || !fc_open())
            goto out;
        fc_present_queue = q;
        boundary = false; /* first Present is the pre-roll start */
    }
    if (!atomic_load_explicit(&fc_active, memory_order_relaxed))
        goto out;
    if (boundary && q == fc_present_queue)
        ++fc_phase;
    job->capture_seq = ++fc_serial;
    ++fc_pending;
    fprintf(fc_events, "%llu\tenqueue\t%p\t%u\t%u\t%llu\t%u\t%p\t%llu\t%#llx\t%u\n",
            (unsigned long long)job->capture_seq, (void *)q, q->desc.base.type, (unsigned)job->kind,
            (unsigned long long)job->token, job->count, (void *)job->fence,
            (unsigned long long)job->fence_value, (unsigned long long)job->present_address, fc_phase);
    if (job->kind == QUEUE_JOB_EXECUTE)
        for (uint32_t i = 0; i < job->count; ++i) {
            const struct queue_submission_list *l = job->lists + i;
            fprintf(fc_events, "%llu\tsubmitted-list\t%u\t%llu\t%p\t%u\t%llu\t%llu\t%llu\t%llu\t%zu\t%zu\n",
                    (unsigned long long)job->capture_seq, i, (unsigned long long)l->capture_id, l->origin, l->type,
                    (unsigned long long)l->capture_events, (unsigned long long)l->draw_count,
                    (unsigned long long)l->dispatch_count, (unsigned long long)l->indirect_count,
                    l->write_count, l->segment_count);
            if (l->write_count)
                fc_host_blob(job->capture_seq, "submitted-memory-ops", l->writes,
                             l->write_count * sizeof(*l->writes));
        }
    if (fc_phase >= 3) {
        atomic_store_explicit(&fc_active, false, memory_order_relaxed);
        fflush(fc_events);
        fflush(fc_refs);
        fflush(fc_index);
        fflush(fc_blobs);
        log_info("[frame capture] recording ended; draining captured queue jobs");
    }
out:
    pthread_mutex_unlock(&fc_lock);
}

void fc_worker(struct xbox_command_queue *q, const struct queue_job *job, bool done)
{
    if (!job->capture_seq)
        return;
    pthread_mutex_lock(&fc_lock);
    fprintf(fc_events, "%llu\tworker-%s\t%llu\t%p\n", (unsigned long long)++fc_serial,
            done ? "end" : "begin", (unsigned long long)job->capture_seq, (void *)q);
    if (done) {
        --fc_pending;
        fc_close();
    }
    pthread_mutex_unlock(&fc_lock);
}

void fc_mapping(struct xbox_command_queue *q, const struct xbox_page_mapping *p, size_t n)
{
    if (!atomic_load_explicit(&fc_active, memory_order_relaxed))
        return;
    pthread_mutex_lock(&fc_lock);
    if (atomic_load_explicit(&fc_active, memory_order_relaxed)) {
        uint64_t event = ++fc_serial;
        fprintf(fc_events, "%llu\tpage-mapping-update\t%p\t%p\t%zu\n",
                (unsigned long long)event, (void *)q, (void *)q->base.parent, n);
        if (n)
            fc_host_blob(event, "mapping-updates", p, n * sizeof(*p));
    }
    pthread_mutex_unlock(&fc_lock);
}
