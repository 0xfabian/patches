#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/command_list.h"
#include "internal/debug/geometry.h"
#include "internal/debug/hud.h"
#include "internal/debug/skinning.h"
#include "internal/memory.h"
#include "internal/vulkan/command.h"
#include "internal/vulkan/device.h"
#include "internal/vulkan/image.h"
#include "internal/vulkan/memory.h"
#include "rage_mesh_debug.h"

#define GEOMETRY_WIDTH 2560u

#define GEOMETRY_HEIGHT 1440u

/* Observed instance records: three rows of float4 (rotation and absolute
 * world translation), followed by four metadata words. Convert to the
 * row-vector convention and camera-relative space of the preview shader.
 * Do not interpret the trailing metadata as floats. */
#define GEOMETRY_DEBUG_MAX_INSTANCES 128u

/* The preview has no immutable-resource contract. Always read original bytes;
 * cached topology is reused only after an exact content comparison. */
#define GEO_TOPO_SLOTS 1024u

#define GEO_TOPO_BUDGET (32u*1024u*1024u)

struct geo_topo_entry {
    uint64_t va,stamp;size_t bytes;
    uint32_t groups,vertex_count,index_count;
    unsigned char *raw;uint32_t *indices;
};

/* Content-validated reusable Vulkan buffers. Cache references and segment
 * references are separate; eviction never overwrites an in-flight slice. */
#define GEO_GPU_SLOTS 4096u

#define GEO_GPU_BUDGET (64u*1024u*1024u)

#define GEO_GPU_HOST_BUDGET (32u*1024u*1024u)

struct geo_gpu_entry {
    uint64_t key,stamp;unsigned kind;size_t bytes;
    unsigned char *copy;struct upload_page *page;size_t offset;
};



unsigned geometry_debug_mode(void)
{
    return window_debug_mode ? window_debug_mode() : geometry_debug_initial_mode;
}

/* All guest queues use the same native graphics queue. Separate debug images
 * never alias a guest RTV/DSV. Keep them alive for the process lifetime. */
pthread_mutex_t geometry_target_lock = PTHREAD_MUTEX_INITIALIZER;

pthread_mutex_t geometry_submit_lock = PTHREAD_MUTEX_INITIALIZER;

struct vulkan_image_backing *geometry_color;

struct vulkan_image_backing *geometry_depth;

uint64_t geometry_submitted_draws;

uint64_t geometry_submitted_triangles;

uint64_t geometry_scene_epoch = 1;

static bool geometry_debug_targets(struct vulkan_image_backing **color,
                                   struct vulkan_image_backing **depth)
{
    static bool failed;
    pthread_mutex_lock(&geometry_target_lock);
    if (!geometry_color && !failed) {
        struct vulkan_image_desc desc = {.address = UINT64_MAX,
            .width = GEOMETRY_WIDTH, .height = GEOMETRY_HEIGHT,
            .format = 28, .flags = 1, .levels = 1, .layers = 1, .samples = 1};
        struct vulkan_image_backing *c = image_backing_create(&desc);
        desc.format = 40;
        desc.flags = 2;
        struct vulkan_image_backing *d = c ? image_backing_create(&desc) : NULL;
        if (c && d) {
            geometry_color = c;
            geometry_depth = d;
            log_dbg("[geometry] debug RGBA8 + D32 targets ready");
        } else {
            image_backing_release(c);
            image_backing_release(d);
            failed = true;
            log_err("[geometry] debug target allocation failed; leaving guest rendering intact");
        }
    }
    *color = geometry_color;
    *depth = geometry_depth;
    pthread_mutex_unlock(&geometry_target_lock);
    return *color && *depth;
}

static void geometry_debug_decode_binding(const uint32_t words[8],struct geometry_debug_binding *out)
{
    out->va=words[0]|((uint64_t)(words[1]&0xffffu)<<32);
    unsigned stride=(words[1]>>16)&0x3fffu;
    out->bytes=(size_t)words[2]*(stride?stride:1u);
    out->encoding=words[3];out->stride=stride;out->count=words[2];
}

bool geometry_debug_read_binding(struct xbox_device *dev, uint64_t table,
                                        unsigned slot, struct geometry_debug_binding *out)
{
    uint32_t words[8];
    uint64_t offset = (uint64_t)slot * 32u;
    if (!table || table > UINT64_MAX - offset ||
        (!page_mapping_read(words, table + offset, sizeof(words)) &&
         !native_guest_read(dev, table + offset, words, sizeof(words))))
        return false;
    geometry_debug_decode_binding(words,out);
    return true;
}

static bool geometry_debug_matrices_valid(const float m[16], const float camera[120])
{
    for (unsigned i = 0; i < 16; ++i)
        if (!isfinite(m[i]))
            return false;
    for (unsigned i = 0; i < 16; ++i)
        if (!isfinite(camera[i]) || !isfinite(camera[16+i]) || !isfinite(camera[88+i]))
            return false;
    if (fabsf(m[3]) > 0.0001f || fabsf(m[7]) > 0.0001f ||
        fabsf(m[11]) > 0.0001f || fabsf(m[15] - 1.0f) > 0.0001f)
        return false;
    /* Verify the observed reverse-Z perspective layout and V*P rather than
     * treating an arbitrary 480-byte CBV as a camera. */
    const float *v = camera, *p = camera + 16, *vp = camera + 88;
    if (!(p[0] > 0 && p[5] > 0 && p[14] > 0) ||
        fabsf(p[11] + 1.0f) > 0.001f || fabsf(p[15]) > 0.001f)
        return false;
    for (unsigned i = 0; i < 4; ++i) {
        for (unsigned j = 0; j < 4; ++j) {
            float value = 0;
            for (unsigned k = 0; k < 4; ++k)
                value += v[i*4+k] * p[k*4+j];
            if (fabsf(value - vp[i*4+j]) > 0.002f * (1.0f + fabsf(value)))
                return false;
        }
    }
    return true;
}

static bool geometry_debug_instance_matrix(const float record[16],
                                           const float camera[120], float model[16])
{
    for (unsigned i = 0; i < 12; ++i)
        if (!isfinite(record[i])) return false;
    float length_sq[3];
    for (unsigned i = 0; i < 3; ++i) {
        if (!isfinite(camera[48+i])) return false;
        length_sq[i] = 0;
        for (unsigned k = 0; k < 3; ++k)
            length_sq[i] += record[i*4+k] * record[i*4+k];
        if (!(length_sq[i] > 0.0001f && length_sq[i] < 10000.0f))
            return false;
    }
    /* Observed records have orthonormal rotations. Permit bounded scale,
     * but reject degenerate or substantially nonorthogonal data. */
    for (unsigned i = 0; i < 3; ++i) {
        for (unsigned j = i+1; j < 3; ++j) {
            float dot = 0;
            for (unsigned k = 0; k < 3; ++k)
                dot += record[i*4+k] * record[j*4+k];
            if (!isfinite(dot) || fabsf(dot) > 0.02f * sqrtf(length_sq[i] * length_sq[j]))
                return false;
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        for (unsigned j = 0; j < 3; ++j)
            model[i*4+j] = record[j*4+i];
        model[i*4+3] = 0;
        model[12+i] = record[i*4+3] + camera[48+i];
        if (!isfinite(model[12+i])) return false;
    }
    model[15] = 1;
    return true;
}

/* Require the duplicated 64-byte structured SRV observed before topology in
 * both captures. A lone 64-byte-stride SRV might be an unrelated palette. */
static const struct geometry_debug_binding *geometry_debug_instance_binding(
    const struct geometry_debug_binding *d, unsigned j)
{
    if (j < 3) return NULL;
    const struct geometry_debug_binding *r = &d[j-1];
    if (r->encoding != 0x01016facu || r->stride != 64 || !r->va ||
        !r->count || r->count > GEOMETRY_DEBUG_MAX_INSTANCES)
        return NULL;
    for (unsigned i = 0; i+1 < j; ++i)
        if (d[i].encoding == r->encoding && d[i].va == r->va &&
            d[i].stride == r->stride && d[i].count == r->count)
            return r;
    return NULL;
}

static float *geometry_debug_instance_models(struct xbox_device *dev,
    const struct geometry_debug_binding *r, const float camera[120])
{
    float *models = malloc(r->bytes);
    if (!models) return NULL;
    if (!native_guest_read(dev, r->va, models, r->bytes)) {
        free(models);
        return NULL;
    }
    for (unsigned i = 0; i < r->count; ++i) {
        float m[16];
        if (!geometry_debug_instance_matrix(models + i*16, camera, m)) {
            free(models);
            return NULL;
        }
        memcpy(models + i*16, m, sizeof(m));
    }
    return models;
}



static void geometry_debug_read_table(struct xbox_device *dev,uint64_t table,unsigned slots,
                                      struct geometry_debug_binding *out,bool *valid)
{
    uint32_t words[GEOMETRY_DEBUG_SCAN_SLOTS][8];
    if(slots>GEOMETRY_DEBUG_SCAN_SLOTS) slots=GEOMETRY_DEBUG_SCAN_SLOTS;
    if(!slots) return;
    size_t bytes=slots*sizeof(words[0]);
    if(table && page_mapping_read(words,table,bytes)) {
        for(unsigned i=0;i<slots;i++) {geometry_debug_decode_binding(words[i],out+i);valid[i]=true;}
    } else for(unsigned i=0;i<slots;i++) valid[i]=geometry_debug_read_binding(dev,table,i,out+i);
}

/* The mesh shader uses root constant 4[0] to choose its meshlets. Direct
 * draws have a known group count. Read the selected typed UINT view through
 * the same heap convention used by the skinning binding resolver.
 * GPU-generated indirect selections are NOT read at recording time. */
static bool geometry_debug_meshlet_selection(struct xbox_command_list *list,
                                             uint32_t control, uint32_t groups,
                                             uint16_t **selection)
{
    uint32_t slot = rage_debug_meshlet_selection_descriptor(control);
    uint32_t first = rage_debug_meshlet_selection_first(control);
    struct geometry_debug_binding view = {0};
    struct xbox_device *dev = (void *)list->base.parent;
    bool found = false;
    for (unsigned i = 0; i < list->descriptor_heap_count && i < 2; ++i) {
        const struct xbox_descriptor_heap *h = list->descriptor_heaps[i];
        if (!h || h->desc.type != 0 || !h->memory || h->increment_size != 32 ||
            slot >= h->desc.num_descriptors || (uint64_t)slot * 32u + 32u > h->memory_size)
            continue;
        found = geometry_debug_read_binding(dev, (uintptr_t)h->memory, slot, &view);
        break;
    }
    if (!found || !view.va || !groups || first > view.count || groups > view.count - first)
        return false;
    /* GFX10 SQ_BUF_RSRC_WORD3: 7-bit FORMAT, 3-bit DST_SEL_X.
     * These UINT formats provide the low sixteen bits consumed by
     * s_pack_ll_b32_b16 in the original shader. No float-to-int guess. */
    unsigned format = (view.encoding >> 12u) & 127u;
    unsigned elem, record_bytes;
    switch (format) {
    case 11u: elem = 2; record_bytes = 2; break; /* R16_UINT */
    case 27u: elem = 2; record_bytes = 4; break; /* RG16_UINT */
    case 69u: elem = 2; record_bytes = 8; break; /* RGBA16_UINT */
    case 20u: elem = 4; record_bytes = 4; break; /* R32_UINT */
    case 62u: elem = 4; record_bytes = 8; break; /* RG32_UINT */
    case 75u: elem = 4; record_bytes = 16; break; /* RGBA32_UINT */
    default: return false;
    }
    /* gfx10_build_buffer_view emits tightly strided typed records. */
    if ((view.encoding & 7u) != 4u || view.stride != record_bytes)
        return false;
    uint64_t start = (uint64_t)first * view.stride;
    uint64_t bytes = (uint64_t)(groups - 1u) * view.stride + elem;
    if (start > view.bytes || bytes > view.bytes - start || bytes > SIZE_MAX ||
        start > UINT64_MAX - view.va || bytes > UINT64_MAX - view.va - start)
        return false;
    unsigned char *raw = malloc((size_t)bytes);
    uint16_t *ids = malloc((size_t)groups * sizeof(*ids));
    if (!raw || !ids || !native_guest_read(dev, view.va + start, raw, (size_t)bytes)) {
        free(raw);
        free(ids);
        return false;
    }
    for (uint32_t i = 0; i < groups; ++i)
        ids[i] = rage_debug_u16(raw + (size_t)i * view.stride);
    free(raw);
    *selection = ids;
    return true;
}

/* The high-bit marker is a descriptor-discovery discriminator from the
 * captures, not a required field in the shader's topology decoder. The
 * exact table size comes from the header; a padded view is legal. */
static bool geometry_debug_topology_header(struct xbox_device *dev,
    const struct geometry_debug_binding *view, struct rage_debug_topology_layout *layout)
{
    uint32_t header[3];
    return view->va && view->encoding == 0x31016facu && view->bytes >= sizeof(header) &&
        native_guest_read(dev, view->va, header, sizeof(header)) &&
        (header[0] & 0x80000000u) &&
        rage_debug_topology_layout(header, view->bytes, layout) &&
        layout->bytes <= RAGE_DEBUG_MAX_TOPOLOGY &&
        layout->bytes <= UINT64_MAX - view->va;
}

static unsigned geometry_debug_table_slots(const struct xbox_command_list *list, uint64_t table)
{
    for (unsigned i = 0; i < list->descriptor_heap_count && i < 2; ++i) {
        const struct xbox_descriptor_heap *heap = list->descriptor_heaps[i];
        if (!heap || !heap->memory || heap->increment_size != 32 || heap->desc.type != 0)
            continue;
        uint64_t base = (uintptr_t)heap->memory;
        if (table < base || table - base >= heap->memory_size || (table - base) % 32)
            continue;
        size_t available = (heap->memory_size - (size_t)(table - base)) / 32u;
        unsigned slots = available < GEOMETRY_DEBUG_SCAN_SLOTS ?
                         (unsigned)available : GEOMETRY_DEBUG_SCAN_SLOTS;
        for (unsigned j = 0; j < DISCOVERY_ROOT_SLOTS; ++j) {
            const struct discovery_root_binding *r = &list->graphics.graphics[j];
            if (r->kind == DISCOVERY_ROOT_TABLE && r->address > table &&
                (r->address - table) / 32u < slots)
                slots = (unsigned)((r->address - table) / 32u);
        }
        return slots;
    }
    return 0;
}

/* A fallback layout may omit the 288-byte viewport parameters, or contain
 * unrelated SRVs between topology, model and camera. Stop at the next
 * per-mesh metadata record or first camera CBV, even if it is null/invalid.
 * The caller still validates topology, dimensions (when present), and matrices. */
static bool geometry_debug_relaxed_layout(const struct geometry_debug_binding *d,
    unsigned slots, unsigned j, unsigned *params, unsigned *camera)
{
    *params = slots;
    *camera = slots;
    for (unsigned i = j+1; i < slots; ++i) {
        if (d[i].encoding == 0x0002403cu && d[i].bytes == 480) {
            *camera = i;
            return true;
        }
        if (d[i].encoding != 0x31016facu) continue;
        /* The observed 68-byte metadata begins the next mesh's group. */
        if (d[i].bytes == 68) return false;
        if (d[i].bytes == 288) {
            if (*params != slots) return false;
            *params = i;
        }
    }
    return false;
}

static struct geo_topo_entry geo_topo[GEO_TOPO_SLOTS];

static size_t geo_topo_bytes;

static uint64_t geo_topo_clock;

static pthread_mutex_t geo_topo_lock=PTHREAD_MUTEX_INITIALIZER;

static unsigned geo_cache_slot(uint64_t va,size_t bytes,unsigned kind,unsigned mask)
{
    uint64_t h=va^((uint64_t)bytes<<17)^((uint64_t)kind<<39);
    h^=h>>33;h*=UINT64_C(0xff51afd7ed558ccd);h^=h>>33;
    return (unsigned)h&mask;
}

static void geo_topo_drop(struct geo_topo_entry *e)
{
    if(!e->raw) return;
    geo_topo_bytes-=e->bytes+(size_t)e->index_count*4u;
    free(e->raw);free(e->indices);memset(e,0,sizeof(*e));
}

static bool geo_topology(uint64_t va,const unsigned char *raw,size_t bytes,uint32_t groups,
                         const uint16_t *selection,struct rage_debug_mesh *mesh)
{
    /* The selected list can change while the topology bytes stay the same.
     * Bypass the resident CPU topology cache for selected draws. The native
     * index-buffer cache already compares the complete expanded payload. */
    if (selection)
        return rage_debug_topology_selected(raw, bytes, groups, selection, mesh);
    unsigned slot=geo_cache_slot(va,bytes,groups,GEO_TOPO_SLOTS-1u),victim=slot;
    pthread_mutex_lock(&geo_topo_lock);
    for(unsigned i=0;i<4;i++) {
        unsigned k=(slot+i)&(GEO_TOPO_SLOTS-1u);struct geo_topo_entry *e=&geo_topo[k];
        if(e->raw && e->va==va && e->bytes==bytes && e->groups==groups && !memcmp(e->raw,raw,bytes)) {
            uint32_t *indices=malloc((size_t)e->index_count*4u);
            if(indices) {
                memcpy(indices,e->indices,(size_t)e->index_count*4u);
                mesh->indices=indices;mesh->index_count=e->index_count;mesh->vertex_count=e->vertex_count;
                e->stamp=++geo_topo_clock;
                pthread_mutex_unlock(&geo_topo_lock);return true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&geo_topo_lock);
    if(!rage_debug_topology(raw,bytes,groups,mesh)) return false;
    size_t ib=(size_t)mesh->index_count*4u,cost=bytes+ib;
    if(cost>GEO_TOPO_BUDGET) return true;
    unsigned char *copy=malloc(bytes);uint32_t *indices=malloc(ib);
    if(!copy||!indices) {free(copy);free(indices);return true;}
    memcpy(copy,raw,bytes);memcpy(indices,mesh->indices,ib);
    pthread_mutex_lock(&geo_topo_lock);
    for(unsigned i=0;i<4;i++) {
        unsigned k=(slot+i)&(GEO_TOPO_SLOTS-1u);
        if(!geo_topo[k].raw || geo_topo[k].stamp<geo_topo[victim].stamp) victim=k;
        if(!geo_topo[k].raw) break;
    }
    geo_topo_drop(&geo_topo[victim]);
    while(cost>GEO_TOPO_BUDGET-geo_topo_bytes) {
        unsigned oldest=GEO_TOPO_SLOTS;
        for(unsigned i=0;i<GEO_TOPO_SLOTS;i++) if(geo_topo[i].raw &&
            (oldest==GEO_TOPO_SLOTS || geo_topo[i].stamp<geo_topo[oldest].stamp)) oldest=i;
        if(oldest==GEO_TOPO_SLOTS) break;
        geo_topo_drop(&geo_topo[oldest]);
    }
    geo_topo[victim]=(struct geo_topo_entry){va,++geo_topo_clock,bytes,groups,mesh->vertex_count,mesh->index_count,copy,indices};
    geo_topo_bytes+=cost;
    pthread_mutex_unlock(&geo_topo_lock);
    return true;
}

static struct geo_gpu_entry geo_gpu[GEO_GPU_SLOTS];

static pthread_mutex_t geo_gpu_lock=PTHREAD_MUTEX_INITIALIZER;

static struct upload_page *geo_gpu_arena;

static size_t geo_gpu_bytes;

static size_t geo_gpu_host_bytes;

static uint64_t geo_gpu_clock;

static void geo_gpu_ref(struct upload_page *p)
{
    if(!p->geometry_cache_refs++) geo_gpu_bytes+=p->size;
    upload_retain(p);
}

static void geo_gpu_unref(struct upload_page *p)
{
    if(!--p->geometry_cache_refs) geo_gpu_bytes-=p->size;
    upload_put(p);
}

static void geo_gpu_drop(struct geo_gpu_entry *e)
{
    if(!e->page) return;
    geo_gpu_host_bytes-=e->bytes;free(e->copy);geo_gpu_unref(e->page);memset(e,0,sizeof(*e));
}

static bool geo_gpu_evict(void)
{
    unsigned oldest=GEO_GPU_SLOTS;
    for(unsigned i=0;i<GEO_GPU_SLOTS;i++) if(geo_gpu[i].page &&
        (oldest==GEO_GPU_SLOTS || geo_gpu[i].stamp<geo_gpu[oldest].stamp)) oldest=i;
    if(oldest==GEO_GPU_SLOTS) return false;
    geo_gpu_drop(&geo_gpu[oldest]);return true;
}

static struct vulkan_upload_slice geo_cached_upload(struct vulkan_command_segment *segment,
    uint64_t key,unsigned kind,const void *data,size_t bytes)
{
    struct vulkan_upload_slice result={0};
    if(!segment || segment->closed || !bytes || bytes>MAX_IMAGE_BYTES ||
       bytes>vulkan.physical_properties.limits.maxStorageBufferRange) return result;
    size_t a=vulkan.physical_properties.limits.minStorageBufferOffsetAlignment;if(a<512) a=512;
    size_t aligned=(bytes+a-1)&~(a-1);
    unsigned slot=geo_cache_slot(key,bytes,kind,GEO_GPU_SLOTS-1u),victim=slot;
    pthread_mutex_lock(&geo_gpu_lock);
    for(unsigned i=0;i<8;i++) {
        unsigned k=(slot+i)&(GEO_GPU_SLOTS-1u);struct geo_gpu_entry *e=&geo_gpu[k];
        if(e->page && e->key==key && e->kind==kind && e->bytes==bytes && !memcmp(e->copy,data,bytes)) {
            upload_retain(e->page);
            if(skin_hold_page(segment,e->page)) {
                result=(struct vulkan_upload_slice){(uintptr_t)(e->page->cpu+e->offset),(uint32_t)bytes,e->page->cpu+e->offset};
                e->stamp=++geo_gpu_clock;
            }
            goto done;
        }
        if(!e->page || (geo_gpu[victim].page && e->stamp<geo_gpu[victim].stamp)) victim=k;
    }
    if(bytes>GEO_GPU_HOST_BUDGET || aligned>GEO_GPU_BUDGET) goto done;
    geo_gpu_drop(&geo_gpu[victim]);
    while(bytes>GEO_GPU_HOST_BUDGET-geo_gpu_host_bytes) if(!geo_gpu_evict()) goto done;
    if(!geo_gpu_arena || aligned>geo_gpu_arena->size-geo_gpu_arena->used) {
        if(geo_gpu_arena) {geo_gpu_unref(geo_gpu_arena);geo_gpu_arena=NULL;}
        size_t page_bytes=aligned>UPLOAD_CHUNK?aligned:UPLOAD_CHUNK;
        while(page_bytes>GEO_GPU_BUDGET-geo_gpu_bytes) if(!geo_gpu_evict()) goto done;
        struct upload_page *p=upload_new_kind(page_bytes,true);if(!p) goto done;
        geo_gpu_ref(p);upload_put(p);geo_gpu_arena=p;
    }
    unsigned char *copy=malloc(bytes);if(!copy) goto done;
    memcpy(copy,data,bytes);
    struct upload_page *p=geo_gpu_arena;size_t off=p->used;
    memcpy(p->cpu+off,data,bytes);memset(p->cpu+off+bytes,0,aligned-bytes);p->used+=aligned;
    geo_gpu_ref(p);geo_gpu[victim]=(struct geo_gpu_entry){key,++geo_gpu_clock,kind,bytes,copy,p,off};
    geo_gpu_host_bytes+=bytes;
    upload_retain(p);
    if(skin_hold_page(segment,p)) result=(struct vulkan_upload_slice){(uintptr_t)(p->cpu+off),(uint32_t)bytes,p->cpu+off};
done:
    pthread_mutex_unlock(&geo_gpu_lock);
    /* A cache allocation failure is not a new rendering path: use the same
     * transient allocation the preview used before this optimization. */
    if(!result.va) {result=command_segment_upload(segment,bytes);if(result.va) memcpy(result.cpu,data,bytes);}
    return result;
}

/* Entries are content-keyed rather than tied to a device address-space.
 * Drop the shared cache on guest-device teardown; in-flight segment refs
 * still own their native pages. */
void geo_clear_cache(void)
{
    pthread_mutex_lock(&geo_topo_lock);
    for(unsigned i=0;i<GEO_TOPO_SLOTS;i++) geo_topo_drop(&geo_topo[i]);
    pthread_mutex_unlock(&geo_topo_lock);
    pthread_mutex_lock(&geo_gpu_lock);
    for(unsigned i=0;i<GEO_GPU_SLOTS;i++) geo_gpu_drop(&geo_gpu[i]);
    if(geo_gpu_arena) {geo_gpu_unref(geo_gpu_arena);geo_gpu_arena=NULL;}
    pthread_mutex_unlock(&geo_gpu_lock);
}

bool geometry_debug_read_normals(struct xbox_device *dev, uint64_t vertex,
    const unsigned char *header, size_t header_bytes, uint32_t count,
    uint64_t extent, void *packed)
{
    struct rage_debug_vertex_stream stream;
    size_t bytes;
    if (!packed || !vertex ||
        !rage_debug_normal_layout(header, header_bytes, count, extent, &stream, &bytes) ||
        stream.offset > UINT64_MAX - vertex || bytes > UINT64_MAX - vertex - stream.offset)
        return false;
    unsigned char *tmp = stream.stride == 4u ? packed : malloc(bytes);
    if (!tmp) return false;
    /* Optional gather avoids turning an absent normal stream into a noisy
     * GPU VA error. Position staging and acceptance remain independent. */
    const struct native_read_range range = {vertex + stream.offset, tmp, bytes};
    bool ok = native_guest_gather(dev, &range, 1);
    if (stream.stride != 4u) {
        if (ok) for (uint32_t k = 0; k < count; ++k)
            memcpy((unsigned char *)packed + (size_t)k * 4u,
                   tmp + (size_t)k * stream.stride, 4u);
        free(tmp);
    }
    return ok;
}

void command_list_record_debug_mesh(struct xbox_command_list *list,
                                            uint32_t x, uint32_t y, uint32_t z, bool indirect)
{
    unsigned mode = geometry_debug_mode();
    const struct discovery_graphics_state *g = &list->graphics;
    if (!mode || mode > 5) return;
    enum hud_filter_kind filter = HUD_F_COUNT;
    const struct discovery_viewport *viewport = &g->viewports[0];
    if ((!indirect && (!x || x > RAGE_DEBUG_MAX_MESHLETS)) || y != 1 || z != 1)
        filter = HUD_F_GROUPS;
    else if (list->closed || list->desc.type != 0) filter = HUD_F_STATE;
    else if (g->render_target_count != 6 || !g->depth_target) filter = HUD_F_PASS;
    else if (!g->viewport_count || viewport->width != (float)GEOMETRY_WIDTH ||
             viewport->height != (float)GEOMETRY_HEIGHT || viewport->x != 0 || viewport->y != 0)
        filter = HUD_F_VIEW;
    else if (g->graphics[1].kind != DISCOVERY_ROOT_TABLE ||
             g->graphics[3].kind != DISCOVERY_ROOT_SRV || !g->graphics[3].address)
        filter = HUD_F_ROOT;
    if (filter != HUD_F_COUNT) {
        hud_record_filter(filter);
        return;
    }
    hud_record_candidate();
    struct xbox_device *dev = (void *)list->base.parent;
    struct rage_debug_mesh mesh = {0};
    float model[16], camera[120];
    uint64_t model_va=0, topology_va=0;
    struct skin_action *skin_consumer=NULL;
    float *instance_models = NULL;
    unsigned instance_count = 1;
    unsigned char *topology = NULL, *raw = NULL, *raw_storage=NULL;
    uint32_t *line_indices=NULL;
    uint16_t *selected_meshlets = NULL;
    enum hud_reject_kind reason = HUD_R_LAYOUT;
    bool bindings = false;
    uint64_t table = g->graphics[1].address, vertex = g->graphics[3].address;
    const struct discovery_root_binding *selection_root = &g->graphics[4];
    if (!indirect && selection_root->kind == DISCOVERY_ROOT_CONSTANTS &&
        (selection_root->constant_mask & 1u) &&
        rage_debug_meshlet_remapped(selection_root->constants[0]) &&
        !geometry_debug_meshlet_selection(list, selection_root->constants[0], x, &selected_meshlets)) {
        static atomic_uint missing_selection;
        unsigned n = atomic_fetch_add_explicit(&missing_selection, 1, memory_order_relaxed) + 1u;
        if (n <= 8u || !(n & (n - 1u)))
            log_warn("[geometry] unsupported/unavailable selected meshlets: control=%#x groups=%u",
                     selection_root->constants[0], x);
        reason = HUD_R_TOPOLOGY_DATA;
        goto out;
    }

    unsigned slots = geometry_debug_table_slots(list, table);
    struct geometry_debug_binding d[GEOMETRY_DEBUG_SCAN_SLOTS]={0};
    bool valid[GEOMETRY_DEBUG_SCAN_SLOTS]={0};
    geometry_debug_read_table(dev,table,slots,d,valid);
    /* Preserve the already working compact direct layout as a fast path. */
    for (unsigned j = 1; !indirect && j <= 2; ++j) {
        struct geometry_debug_binding t, params, model_desc, camera_desc;
        /* The compact direct path historically reads these four slots even
         * when the relaxed scan bound is smaller. Preserve that behavior. */
        bool direct_ok=true;
        for(unsigned k=j;k<=j+3;k++) if(!valid[k]) valid[k]=geometry_debug_read_binding(dev,table,k,d+k);
        for(unsigned k=j;k<=j+3;k++) if(!valid[k]) direct_ok=false;
        t=d[j];params=d[j+1];model_desc=d[j+2];camera_desc=d[j+3];
        if (!direct_ok ||
            !t.va || t.bytes < 12 ||
            t.encoding != 0x31016facu || params.encoding != 0x31016facu ||
            params.bytes != 288 || !params.va || model_desc.encoding != 0x31016facu ||
            model_desc.bytes != 128 || !model_desc.va ||
            camera_desc.encoding != 0x0002403cu || camera_desc.bytes != 480 || !camera_desc.va)
            continue;
        struct rage_debug_topology_layout layout;
        if (!geometry_debug_topology_header(dev, &t, &layout))
            continue;
        const struct native_read_range matrices[]={{model_desc.va,model,sizeof(model)},{camera_desc.va,camera,sizeof(camera)}};
        if (!native_guest_gather(dev,matrices,2) ||
            !geometry_debug_matrices_valid(model, camera))
            continue;
        float dimensions[2];
        if (params.va > UINT64_MAX - 0x44 ||
            !native_guest_read(dev, params.va + 0x44, dimensions, sizeof(dimensions)) ||
            dimensions[0] != viewport->width || dimensions[1] != viewport->height)
            continue;
        topology = malloc(layout.bytes);
        if (!topology) { reason = HUD_R_TOPOLOGY_ALLOC; goto out; }
        if (!native_guest_read(dev, t.va, topology, layout.bytes) ||
            !geo_topology(t.va, topology, layout.bytes, x, selected_meshlets, &mesh)) {
            free(topology);
            topology = NULL;
            continue;
        }
        model_va=model_desc.va;topology_va=t.va;
        bindings = true;
        break;
    }
    /* Prefer the existing strict scanner to preserve working matches. Only
     * retry rejected submissions with the bounded relaxed layout rules. */
    if (!bindings) {
        for (unsigned relaxed = 0; relaxed < 2 && !bindings; ++relaxed) {
            for (unsigned j = 0; j + 1 < slots && !bindings; ++j) {
                const struct geometry_debug_binding *t = &d[j];
                if (t->encoding != 0x31016facu || !t->va || t->bytes < 12)
                    continue;
                unsigned p = j+1, c = slots;
                if (relaxed) {
                    if (!geometry_debug_relaxed_layout(d, slots, j, &p, &c))
                        continue;
                } else {
                    for (; p < slots && d[p].encoding == 0x01016facu; ++p) {}
                    if (p >= slots || d[p].encoding != 0x31016facu || d[p].bytes != 288)
                        continue;
                }
                const struct geometry_debug_binding *params = p < slots ? &d[p] : NULL;
                if (params && (!params->va || params->va > UINT64_MAX - 0x44))
                    continue;
                if (reason < HUD_R_TOPOLOGY_HEADER) reason = HUD_R_TOPOLOGY_HEADER;
                struct rage_debug_topology_layout layout;
                if (!geometry_debug_topology_header(dev, t, &layout))
                    continue;
                /* ExecuteIndirect still previews the full resident mesh:
                 * its GPU culling arguments and selection list are not
                 * populated by this backend. Direct draws use real groups. */
                uint32_t groups = indirect ? layout.meshlets : x;
                if (reason < HUD_R_PARAMS) reason = HUD_R_PARAMS;
                float dimensions[2];
                if (params &&
                    (!native_guest_read(dev, params->va + 0x44, dimensions, sizeof(dimensions)) ||
                     dimensions[0] != viewport->width || dimensions[1] != viewport->height))
                    continue;
                if (reason < HUD_R_MODEL) reason = HUD_R_MODEL;
                const struct geometry_debug_binding *instances =
                    geometry_debug_instance_binding(d, j);
                static const float identity[16] = {
                    1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
                /* Locate the first camera CBV following parameters. Stop at a
                 * plausible next table's metadata/parameters instead of borrowing
                 * unrelated transforms from later descriptor records. */
                unsigned first_model = params ? p+1 : j+1;
                bool model_candidate = false;
                if (!relaxed) {
                    c = first_model;
                    for (; c < slots; ++c) {
                        if (d[c].encoding == 0x0002403cu && d[c].bytes == 480)
                            break;
                        if (d[c].encoding == 0x31016facu) {
                            if (d[c].bytes != 128) { c = slots; break; }
                            if (d[c].va) model_candidate = true;
                        } else if (d[c].encoding != 0x01016facu &&
                                   d[c].encoding != 0x0002403cu) {
                            c = slots;
                            break;
                        }
                    }
                } else {
                    for (unsigned k = first_model; k < c; ++k)
                        if (d[k].encoding == 0x31016facu && d[k].bytes == 128 && d[k].va)
                            model_candidate = true;
                }
                if ((model_candidate || instances) && reason < HUD_R_CAMERA)
                    reason = HUD_R_CAMERA;
                if (c >= slots || !d[c].va ||
                    !native_guest_read(dev, d[c].va, camera, sizeof(camera)) ||
                    !geometry_debug_matrices_valid(identity, camera))
                    continue;
                bool matrices = false;
                uint64_t candidate_va=0;
                /* Preserve the selected model transform; skin metadata is
                 * resolved separately against exact submitted producer keys. */
                for (unsigned k = c; k > first_model;) {
                    --k;
                    if (d[k].encoding == 0x31016facu && d[k].bytes == 128 && d[k].va &&
                        native_guest_read(dev, d[k].va, model, sizeof(model)) &&
                        geometry_debug_matrices_valid(model, camera)) {
                        matrices = true;
                        candidate_va=d[k].va;
                        break;
                    }
                }
                float *candidate_models = NULL;
                if (instances) {
                    bool offset_only = !matrices;
                    if (matrices) {
                        offset_only = true;
                        for (unsigned i = 0; i < 12; ++i)
                            if (fabsf(model[i] - identity[i]) > 0.001f) offset_only = false;
                        for (unsigned i = 0; i < 3; ++i)
                            if (!isfinite(camera[48+i]) ||
                                fabsf(model[12+i] - camera[48+i]) > 0.05f) offset_only = false;
                    }
                    if (offset_only)
                        candidate_models = geometry_debug_instance_models(dev, instances, camera);
                }
                if (!matrices && !candidate_models)
                    continue;
                if (reason < HUD_R_TOPOLOGY_DATA) reason = HUD_R_TOPOLOGY_DATA;
                topology = malloc(layout.bytes);
                if (!topology) { free(candidate_models); reason = HUD_R_TOPOLOGY_ALLOC; goto out; }
                if (!native_guest_read(dev, t->va, topology, layout.bytes) ||
                    !geo_topology(t->va, topology, layout.bytes, groups, selected_meshlets, &mesh)) {
                    free(topology);
                    free(candidate_models);
                    topology = NULL;
                    continue;
                }
                instance_models = candidate_models;
                if (candidate_models) instance_count = instances->count;
                if (matrices && !candidate_models) model_va=candidate_va;
                x = groups;topology_va=t->va;
                bindings = true;
            }
        }
    }
    if (!bindings)
        goto out;

    unsigned char vertex_header[128] = {0};
    struct rage_debug_position_layout pos = {0};
    reason = HUD_R_HEADER_READ;
    if (!native_guest_read(dev, vertex, vertex_header, 96))
        goto out;
    uint32_t descriptor = rage_debug_u32(vertex_header);
    struct rage_debug_vertex_stream stream = rage_debug_stream(descriptor);
    /* Preserve the existing HUD buckets for ordinary 0x42 / 0x63 streams,
     * but exclude the low offset bit from the reported descriptor code. */
    unsigned format = descriptor & 0x1ffu;
    hud_record_format(format, false);
    if (stream.format != 2u && stream.format != 3u) {
        hud_record_format(format, true);
        reason = HUD_R_FORMAT;
        goto out;
    }
    size_t header_size = 96;
    if (stream.format == 2u) {
        if (!native_guest_read(dev, vertex, vertex_header, sizeof(vertex_header)))
            goto out;
        header_size = sizeof(vertex_header);
    }
    reason = HUD_R_POSITION_LAYOUT;
    if (!rage_debug_position_layout(vertex_header, header_size, mesh.vertex_count, &pos) ||
        vertex > UINT64_MAX - pos.offset)
        goto out;
    size_t raw_bytes = rage_debug_position_bytes(&pos, mesh.vertex_count);
    if (!raw_bytes || raw_bytes > SIZE_MAX - 32u || raw_bytes > UINT64_MAX - vertex - pos.offset)
        goto out;
    reason = HUD_R_POSITION_DECODE;
    raw_storage = malloc(raw_bytes + 32u);
    if (!raw_storage) goto out;
    raw = raw_storage + 32u;
    reason = HUD_R_POSITION_READ;
    if (!native_guest_read(dev, vertex + pos.offset, raw, raw_bytes)) goto out;

    /* The shader's compare/select sequence fixes the axis permutation.
     * Keep the existing dense SSBO ABI, even for strided source streams. */
    unsigned permutation = 0u | (1u << 2) | (2u << 4);
    if (pos.format == 2u) {
        const unsigned char *p = rage_debug_axis_permutation(pos.axis);
        permutation = p[0] | ((unsigned)p[1] << 2) | ((unsigned)p[2] << 4);
    }
    const char *cpu_decode = getenv("LOADER_GEOMETRY_CPU_DECODE");
    bool packed = pos.format == 2u && !(cpu_decode && cpu_decode[0] == '1');
    const void *vertex_data = raw;
    unsigned vertex_stride = pos.element_bytes;
    if (!packed) {
        reason = HUD_R_POSITION_DECODE;
        if (!rage_debug_positions(raw, raw_bytes, &pos, &mesh)) goto out;
        vertex_data = mesh.positions;
        vertex_stride = 12u;
    } else {
        rage_debug_compact_positions(raw, mesh.vertex_count, &pos);
    }
    /* Keep topology as emitted by the original shader. In particular do
     * not discard rest-pose zero-area triangles before skeletal animation. */
    reason = HUD_R_DEGENERATE;
    if (!mesh.index_count) goto out;

    /* Preserve the original shader ABI for the first instance:
     * model0 at 0, VP at 64; extend with bias/scale at 128/144,
     * and additional model matrices at 160 + (instance-1)*64.
     * The legacy float3 path can use exactly the old first 128 bytes. */
    struct vulkan_draw_parameters draw = {
        .mode = mode == 5 ? (pos.format == 2u ? 24u + pos.axis : 27u) : 19u + mode,
        .blend = 2, .topology = mode == 2 ? 2 : 4,
        .stride = vertex_stride, .indexed = true, .index_format = 42,
        .instances = instance_count, .position_offset = permutation,
        .count = mode == 2 ? mesh.index_count * 2u : mesh.index_count,
        .cb_bytes = 160u + 64u * (instance_count - 1u),
        .viewport = {0, 0, (float)GEOMETRY_WIDTH, (float)GEOMETRY_HEIGHT, 0, 1},
        .scissor = {0, 0, GEOMETRY_WIDTH, GEOMETRY_HEIGHT}};
    reason = HUD_R_TARGET;
    if (!geometry_debug_targets(&draw.target, &draw.depth)) goto out;
    reason = HUD_R_UPLOAD;
    struct vulkan_command_segment *segment = command_list_get_vulkan_segment(list);
    if (segment && segment->scene_target)
        segment = command_list_split_vulkan_segment(list);
    if (!segment) goto out;
    size_t vertex_bytes = (size_t)mesh.vertex_count * vertex_stride;
    /* The packed stream is self-contained: 32-byte header, then 8-byte
     * vertices. Keep decode metadata out of the matrix SSBO and push
     * constants; the float3 path retains its original layout. */
    size_t packed_header_bytes = packed ? 32u : 0u;
    bool weighted=skin_enabled() && skin_weighted_mesh(vertex_header);
    if (weighted) {
        skin_consumer=skin_mesh_consumer(list,segment,vertex,model_va,d,valid,slots,
                                         mesh.vertex_count,&draw);
        if (!skin_consumer) goto out;
    } else {
        const void *payload=vertex_data;
        if(packed) {
            const uint32_t magic=0x52414745u;
            memcpy(raw_storage,pos.bias,12);memcpy(raw_storage+12,&permutation,4);
            memcpy(raw_storage+16,pos.scale,12);memcpy(raw_storage+28,&magic,4);
            payload=raw_storage;
        }
        const size_t position_bytes = packed_header_bytes + vertex_bytes;
        const size_t normal_bytes = (size_t)mesh.vertex_count * 4u;
        unsigned char *with_normals = malloc(position_bytes + normal_bytes);
        if (with_normals) {
            if (geometry_debug_read_normals(dev, vertex, vertex_header, header_size,
                    mesh.vertex_count, UINT64_MAX - vertex, with_normals + position_bytes)) {
                memcpy(with_normals, payload, position_bytes);
                draw.vb = geo_cached_upload(segment, vertex, packed ? 5u : 6u,
                    with_normals, position_bytes + normal_bytes);
                if (draw.vb.va) {
                    /* Geometry modes reuse these otherwise unused push constants:
                     * color_offset = normal stream byte offset, position_stride =
                     * normal element size (4 packed, 12 float3, 0 absent). */
                    draw.color_offset = (unsigned)position_bytes;
                    draw.position_stride = 4u;
                }
            }
            free(with_normals);
        }
        if (!draw.vb.va)
            draw.vb=geo_cached_upload(segment,vertex,packed?1u:2u,payload,position_bytes);
    }
    const uint32_t *index_payload=mesh.indices;
    if(mode==2) {
        line_indices=malloc((size_t)draw.count*4u);if(!line_indices) goto out;
        uint32_t *dst=line_indices;
        for(uint32_t i=0;i<mesh.index_count;i+=3) {
            uint32_t a=mesh.indices[i],b=mesh.indices[i+1],c=mesh.indices[i+2];
            *dst++=a;*dst++=b;*dst++=b;*dst++=c;*dst++=c;*dst++=a;
        }
        index_payload=line_indices;
    }
    draw.ib=geo_cached_upload(segment,topology_va,mode==2?4u:3u,index_payload,(size_t)draw.count*4u);
    draw.constants=command_segment_upload(segment,draw.cb_bytes);
    if(!draw.vb.va || !draw.ib.va || !draw.constants.va) goto out;
    unsigned char *constants = draw.constants.cpu;
    const float *models = instance_models ? instance_models : model;
    memcpy(constants, models, 64);
    memcpy(constants + 64, camera + 88, 64);
    memcpy(constants + 128, pos.bias, sizeof(pos.bias));
    memcpy(constants + 144, pos.scale, sizeof(pos.scale));
    if (instance_count > 1)
        memcpy(constants + 160, models + 16, (size_t)(instance_count - 1u) * 64u);
    /* One actual indexed Vulkan draw per mesh, with the original instance
     * count. gl_InstanceIndex selects a matrix in the same SSBO. */
    reason = HUD_R_DRAW;
    if (!vulkan_record_draw(segment, &draw)) goto out;
    if (skin_consumer) {
        skin_append_action(segment,skin_consumer);
        skin_consumer=NULL;
    }
    if (!weighted) {
        ++segment->debug_mesh_draws;
        segment->debug_mesh_triangles += (uint64_t)(mesh.index_count / 3u) * instance_count;
    }
    if (indirect)
        hud_record_indirect_draw();
    reason = HUD_R_COUNT;
    static atomic_uint recorded;
    unsigned n = atomic_fetch_add_explicit(&recorded, 1, memory_order_relaxed) + 1;
    if (n <= 12 || !(n & (n - 1)))
        log_dbg("[geometry] draw=%u meshlets=%u vertices=%u triangles=%u format=%u stride=%u offset=%u axis=%u mode=%u",
                n, x, mesh.vertex_count, mesh.index_count/3, pos.format, pos.stride, pos.offset, pos.axis, mode);
out:
    if (reason != HUD_R_COUNT)
        hud_record_rejection(reason);
    free(skin_consumer);
    free(topology);
    free(raw_storage);
    free(line_indices);
    free(selected_meshlets);
    free(instance_models);
    rage_debug_mesh_free(&mesh);
}
