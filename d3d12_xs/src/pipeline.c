#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/debug/shader_dump.h"
#include "internal/memory.h"
#include "internal/pipeline.h"

struct ui_stream_pipeline {
    struct xbox_pipeline_state pipeline;
    enum ui_cpu_shader_id shader_id;
};

/* The captured DXBC/XDAT payloads decompress to native PS_Clear and
 * PS_BlitCalibration. Identify the exact compressed shader pair, not size. */
static enum ui_cpu_shader_id ui_identify_stream(const void *stream, size_t size)
{
    uint8_t sub[48];
    if (size < 64 || !page_mapping_read(sub, (uintptr_t)stream + 16, sizeof(sub)))
        return UI_CPU_UNKNOWN;
    uint32_t tag1, tag2;
    uint64_t a, b, na, nb;
    memcpy(&tag1, sub, 4);
    memcpy(&a, sub + 8, 8);
    memcpy(&na, sub + 16, 8);
    memcpy(&tag2, sub + 24, 4);
    memcpy(&b, sub + 32, 8);
    memcpy(&nb, sub + 40, 8);
    if (tag1 != 1 || tag2 != 2 || na > 2048 || nb > 2048 || !na || !nb)
        return UI_CPU_UNKNOWN;
    uint8_t raw[2048];
    if (!page_mapping_read(raw, a, na))
        return UI_CPU_UNKNOWN;
    uint64_t va = shader_blob_hash(raw, na);
    if (!page_mapping_read(raw, b, nb))
        return UI_CPU_UNKNOWN;
    uint64_t pa = shader_blob_hash(raw, nb);
    if (va == UINT64_C(0xe5fcb71cbca948c4) && pa == UINT64_C(0x7ba0e3e2345b876d))
        return UI_CPU_STREAM_CLEAR;
    if (va == UINT64_C(0xac2db5ab29dcc4e1) && pa == UINT64_C(0x47ee3e08b61101df))
        return UI_CPU_STREAM_CALIBRATION;
    return UI_CPU_UNKNOWN;
}

int32_t PE_MS_ABI
device_create_pipeline_state_x(struct xbox_device *device,
                               const struct pipeline_state_stream_desc *desc,
                               const uint8_t *iid,
                               void **out)
{
    static const uint8_t pipeline_iid[16] = {
        0xf3,
        0x30,
        0x5a,
        0x76,
        0x24,
        0xf6,
        0x6f,
        0x4c,
        0xa8,
        0x28,
        0xac,
        0xe9,
        0x48,
        0x62,
        0x24,
        0x45,
    };

    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, pipeline_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if (desc->size == 0 || desc->stream == NULL)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    struct xbox_pipeline_state *pipeline = (struct xbox_pipeline_state *)com_create(
        sizeof(struct ui_stream_pipeline), "PipelineState", pipeline_iid, &device->base, true);

    if (pipeline == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    pipeline->stream_size = desc->size;
    ((struct ui_stream_pipeline *)pipeline)->shader_id =
        ui_identify_stream(desc->stream, desc->size);
    shader_dump_stream(pipeline, __builtin_return_address(0), desc->stream, desc->size);

    *out = pipeline;

    log_info("CreatePipelineStateX: caller=%p "
             "stream=%p size=0x%zx (discovery only)",
             __builtin_return_address(0),
             desc->stream,
             desc->size);

    com_log_created(&pipeline->base);

    return S_OK;
}

static void compute_pipeline_destroy(struct com_object *object)
{
    struct xbox_compute_pipeline_state *pipeline = (struct xbox_compute_pipeline_state *)object;

    if (pipeline->root_signature)
        com_release(&pipeline->root_signature->base);
}

int32_t PE_MS_ABI
device_deserialize_compute_pipeline_state_x(struct xbox_device *device,
                                            const struct compute_pipeline_desc_x *desc,
                                            const uint8_t *iid,
                                            void **out)
{
    static const uint8_t expected_iid[16] = {
        0xf3,
        0x30,
        0x5a,
        0x76,
        0x24,
        0xf6,
        0x6f,
        0x4c,
        0xa8,
        0x28,
        0xac,
        0xe9,
        0x48,
        0x62,
        0x24,
        0x45,
    };

    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (!desc || !iid)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, expected_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if (!desc->parts[2].data || !desc->parts[2].size)
        PATCH_RETURN_ERROR((int32_t)0x80070057u);

    size_t size = sizeof(struct xbox_compute_pipeline_state);

    for (size_t i = 0; i < 4; ++i) {
        if (desc->parts[i].size && !desc->parts[i].data)
            PATCH_RETURN_ERROR(E_POINTER);

        if (desc->parts[i].size > SIZE_MAX - size)
            PATCH_RETURN_ERROR(E_OUTOFMEMORY);

        size += desc->parts[i].size;
    }

    struct xbox_compute_pipeline_state *pipeline = (struct xbox_compute_pipeline_state *)com_create(
        size, "ComputePipelineStateX", expected_iid, &device->base, true);

    if (!pipeline)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    pipeline->pipeline.base.destroy = compute_pipeline_destroy;
    pipeline->root_signature = desc->root_signature;

    if (pipeline->root_signature)
        com_add_ref(&pipeline->root_signature->base);

    uint8_t *cursor = pipeline->bytes;

    for (size_t i = 0; i < 4; ++i) {
        size_t length = desc->parts[i].size;

        pipeline->parts[i].data = length ? cursor : NULL;
        pipeline->parts[i].size = length;

        if (length) {
            memcpy(cursor, desc->parts[i].data, length);
            cursor += length;
        }
    }

    if (shader_dump_active()) {
        char dir[256];
        FILE *meta = shader_dump_begin(dir, "compute", pipeline, __builtin_return_address(0));
        if (meta) {
            shader_dump_root(meta, dir, pipeline->root_signature);
            for (unsigned i = 0; i < 4; ++i) {
                char label[32];
                snprintf(label, sizeof(label), "part%u", i);
                shader_dump_blob(
                    meta, dir, label, pipeline->parts[i].data, pipeline->parts[i].size);
            }
            fclose(meta);
        }
    }

    log_info("D3D12Device::DeserializeComputePipelineStateX: "
             "caller=%p object=%p root=%p "
             "kind0=%zu kind1=%zu kind6=%zu kind7=%zu "
             "(discovery only)",
             __builtin_return_address(0),
             (void *)pipeline,
             (void *)pipeline->root_signature,
             pipeline->parts[0].size,
             pipeline->parts[1].size,
             pipeline->parts[2].size,
             pipeline->parts[3].size);

    com_log_created(&pipeline->pipeline.base);

    *out = pipeline;

    return S_OK;
}

static void derived_pipeline_destroy(struct com_object *object)
{
    struct xbox_derived_pipeline_state *pipeline = (struct xbox_derived_pipeline_state *)object;

    if (pipeline->original)
        com_release(&pipeline->original->base);
}

int32_t PE_MS_ABI
device_create_derived_pipeline_state_x(struct xbox_device *device,
                                       struct xbox_pipeline_state *original,
                                       uint32_t count,
                                       const struct derived_pipeline_record *records,
                                       const uint8_t *iid,
                                       void **out)
{
    static const uint8_t expected_iid[16] = {
        0xf3,
        0x30,
        0x5a,
        0x76,
        0x24,
        0xf6,
        0x6f,
        0x4c,
        0xa8,
        0x28,
        0xac,
        0xe9,
        0x48,
        0x62,
        0x24,
        0x45,
    };

    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (!original || (count && !records))
        PATCH_RETURN_ERROR(E_INVALIDARG);

    if (!iid || !iid_equal(iid, expected_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    size_t records_size;

    if (__builtin_mul_overflow((size_t)count, sizeof(*records), &records_size))
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    size_t size;

    if (__builtin_add_overflow(sizeof(struct xbox_derived_pipeline_state), records_size, &size))
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    struct xbox_derived_pipeline_state *pipeline = (struct xbox_derived_pipeline_state *)com_create(
        size, "DerivedPipelineStateX", expected_iid, &device->base, true);

    if (!pipeline)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    pipeline->pipeline.base.destroy = derived_pipeline_destroy;

    pipeline->original = original;
    pipeline->record_count = count;

    com_add_ref(&original->base);

    if (records_size)
        memcpy(pipeline->records, records, records_size);

    if (shader_dump_active()) {
        char dir[256];
        FILE *meta = shader_dump_begin(dir, "derived", pipeline, __builtin_return_address(0));
        if (meta) {
            fprintf(meta,
                    "original=%p\nrecord_count=%u\nrecord_stride=%zu\n",
                    (void *)original,
                    count,
                    sizeof(*records));
            shader_dump_blob(meta, dir, "records", pipeline->records, records_size);
            for (uint32_t i = 0; i < count; ++i)
                fprintf(meta, "record[%u].type=%u\n", i, pipeline->records[i].type);
            fclose(meta);
        }
    }

    log_info("D3D12Device::CreateDerivedPipelineStateX: "
             "caller=%p object=%p original=%p "
             "records=%u bytes=%zu (discovery only)",
             __builtin_return_address(0),
             (void *)pipeline,
             (void *)original,
             count,
             records_size);

    for (uint32_t i = 0; i < count; ++i) {
        log_info("Derived pipeline record[%u]: type=%u", i, pipeline->records[i].type);
    }

    com_log_created(&pipeline->pipeline.base);

    *out = pipeline;

    return S_OK;
}

const struct xbox_graphics_pipeline_state *ui_cpu_original_graphics(const void *p)
{
    for (unsigned depth = 0; p && depth < 16; ++depth) {
        const struct com_object *object = p;
        if (!object->name)
            return NULL;
        if (!strcmp(object->name, "GraphicsPipelineStateX"))
            return p;
        if (strcmp(object->name, "DerivedPipelineStateX"))
            return NULL;
        p = ((const struct xbox_derived_pipeline_state *)p)->original;
    }
    return NULL;
}

/* Native shader pair identified from the uploaded menu parts, not stride.
 * Hashes cover the complete serialized code parts, including headers. */
static enum ui_cpu_shader_id ui_cpu_classify(const struct xbox_graphics_pipeline_state *g)
{
    static const struct {
        size_t ps_size, vs_size;
        uint64_t ps, vs;
        enum ui_cpu_shader_id id;
    } known[] = {
        {448,
         576,
         UINT64_C(0x78eb8869f264a785),
         UINT64_C(0x8967f662b14bdce6),
         UI_CPU_VECTOR_BATCHED},
        {384,
         512,
         UINT64_C(0xf39fabe063eda276),
         UINT64_C(0xefc741a5af6c9890),
         UI_CPU_VECTOR_SINGLE},
        {448, 512, UINT64_C(0x0d1bb629e156a4bb), UINT64_C(0xedaaf18eb8b83453), UI_CPU_TEXTURE_RGBA},
        {384,
         448,
         UINT64_C(0x15c19444076e51b4),
         UINT64_C(0x2a0edfe6a665e123),
         UI_CPU_TEXTURE_ALPHA},
        {576,
         512,
         UINT64_C(0x1af9eb83c25b6107),
         UINT64_C(0xb22a616bd1de62a9),
         UI_CPU_TEXTURE_DITHER},
        {384, 320, UINT64_C(0xc4ec50ad3da88a5a), UINT64_C(0x66479e9f045dd1aa), UI_CPU_TINT},
        {448,
         512,
         UINT64_C(0xf961cb1ad25eb42f),
         UINT64_C(0x1493f104502f79e8),
         UI_CPU_TEXTURE_MODULATE},
        {576, 512, UINT64_C(0xa88b2180f4358252), UINT64_C(0x2c35f740d0911d14), UI_CPU_TEXTURE_SRGB},
        {576, 576, UINT64_C(0xa2f907d81dd1ab7c), UINT64_C(0x88bc8ab5a612f077), UI_CPU_BINK},
        {448,
         512,
         UINT64_C(0x91e348dabbf73b39),
         UINT64_C(0x297556b05597c286),
         UI_CPU_TEXTURE_MASKED},
        {512,
         640,
         UINT64_C(0x93a5c4ff6391b38f),
         UINT64_C(0x8fcdb37a64869c24),
         UI_CPU_VECTOR_MASKED_BATCHED},
        {512, 576, UINT64_C(0x4eae45546a20a061), UINT64_C(0xab7281183f23f2bc),
         UI_CPU_RGBA_MASKED},
        {512, 768, UINT64_C(0xbc54e8345ce0769e), UINT64_C(0x825a14cc15b992e5),
         UI_CPU_RGBA_MASKED_BATCHED},
        {448, 576, UINT64_C(0x6782f4c0ad1e9c62), UINT64_C(0xc02d0ccbf388ee00),
         UI_CPU_VECTOR_MASKED_SINGLE},
        {448, 640, UINT64_C(0xfc986b6b1999e0ff), UINT64_C(0x0e056cae78ed711e),
         UI_CPU_ALPHA_MASKED_BATCHED},
        {384, 576, UINT64_C(0x2f09c21fbc7812a3), UINT64_C(0x598d62fae6eeae6e),
         UI_CPU_ALPHA_BATCHED},
    };
    if (!g || !g->parts[2].data || !g->parts[4].data)
        return UI_CPU_UNKNOWN;
    for (size_t i = 0; i < sizeof(known) / sizeof(*known); ++i)
        if (g->parts[2].size == known[i].ps_size && g->parts[4].size == known[i].vs_size &&
            shader_blob_hash(g->parts[2].data, g->parts[2].size) == known[i].ps &&
            shader_blob_hash(g->parts[4].data, g->parts[4].size) == known[i].vs)
            return known[i].id;
    return UI_CPU_UNKNOWN;
}

enum ui_cpu_shader_id ui_cpu_identify(const void *p)
{
    for (unsigned depth = 0; p && depth < 16; ++depth) {
        const struct com_object *o = p;
        if (!o->name)
            return UI_CPU_UNKNOWN;
        if (!strcmp(o->name, "PipelineState"))
            return ((const struct ui_stream_pipeline *)p)->shader_id;
        if (!strcmp(o->name, "GraphicsPipelineStateX"))
            return ((const struct xbox_graphics_pipeline_state *)p)->shader_id;
        if (strcmp(o->name, "DerivedPipelineStateX"))
            break;
        p = ((const struct xbox_derived_pipeline_state *)p)->original;
    }
    return UI_CPU_UNKNOWN;
}

/* Known GFX10 CB_BLEND0_CONTROL patterns from captured PSOs. Derived
 * overrides are not decoded yet; retain the original register as fallback. */
uint8_t ui_pipeline_blend(const void *p)
{
    const struct xbox_graphics_pipeline_state *g = ui_cpu_original_graphics(p);
    uint32_t reg = 0;
    if (!g || g->parts[0].size < 0xd4)
        return 0;
    memcpy(&reg, (const uint8_t *)g->parts[0].data + 0xd0, 4);
    switch (reg) {
    case 0xe5010501u:
        return 1;
    case 0xe5040504u:
        return 3;
    default:
        return 0;
    }
}

static void graphics_pipeline_destroy(struct com_object *object)
{
    struct xbox_graphics_pipeline_state *pipeline = (struct xbox_graphics_pipeline_state *)object;

    if (pipeline->root_signature)
        com_release(&pipeline->root_signature->base);
}

int32_t PE_MS_ABI
device_deserialize_graphics_pipeline_state_x(struct xbox_device *device,
                                             const struct graphics_pipeline_desc_x *desc,
                                             const uint8_t *iid,
                                             void **out)
{
    static const uint8_t expected_iid[16] = {
        0xf3,
        0x30,
        0x5a,
        0x76,
        0x24,
        0xf6,
        0x6f,
        0x4c,
        0xa8,
        0x28,
        0xac,
        0xe9,
        0x48,
        0x62,
        0x24,
        0x45,
    };

    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (!desc || !iid)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, expected_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    size_t size = sizeof(struct xbox_graphics_pipeline_state);

    for (size_t i = 0; i < 6; ++i) {
        if (desc->parts[i].size && !desc->parts[i].data)
            PATCH_RETURN_ERROR(E_POINTER);

        if (desc->parts[i].size > SIZE_MAX - size)
            PATCH_RETURN_ERROR(E_OUTOFMEMORY);

        size += desc->parts[i].size;
    }

    struct xbox_graphics_pipeline_state *pipeline =
        (struct xbox_graphics_pipeline_state *)com_create(
            size, "GraphicsPipelineStateX", expected_iid, &device->base, true);

    if (!pipeline)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    pipeline->pipeline.base.destroy = graphics_pipeline_destroy;
    pipeline->root_signature = desc->root_signature;

    if (pipeline->root_signature)
        com_add_ref(&pipeline->root_signature->base);

    uint8_t *cursor = pipeline->bytes;

    for (size_t i = 0; i < 6; ++i) {
        size_t length = desc->parts[i].size;

        pipeline->parts[i].data = length ? cursor : NULL;
        pipeline->parts[i].size = length;

        if (length) {
            memcpy(cursor, desc->parts[i].data, length);
            cursor += length;
        }
    }

    if (shader_dump_active()) {
        char dir[256];
        FILE *meta = shader_dump_begin(dir, "graphics", pipeline, __builtin_return_address(0));
        if (meta) {
            shader_dump_root(meta, dir, pipeline->root_signature);
            for (unsigned i = 0; i < 6; ++i) {
                char label[32];
                snprintf(label, sizeof(label), "part%u", i);
                shader_dump_blob(
                    meta, dir, label, pipeline->parts[i].data, pipeline->parts[i].size);
            }
            fclose(meta);
        }
    }

    pipeline->shader_id = ui_cpu_classify(pipeline);

    log_info("D3D12Device::DeserializeGraphicsPipelineStateX: "
             "caller=%p object=%p root=%p "
             "sizes=[%zu, %zu, %zu, %zu, %zu, %zu] "
             "(discovery only)",
             __builtin_return_address(0),
             (void *)pipeline,
             (void *)pipeline->root_signature,
             pipeline->parts[0].size,
             pipeline->parts[1].size,
             pipeline->parts[2].size,
             pipeline->parts[3].size,
             pipeline->parts[4].size,
             pipeline->parts[5].size);

    com_log_created(&pipeline->pipeline.base);

    *out = pipeline;

    return S_OK;
}

int32_t PE_MS_ABI device_serialize_pso_x(struct xbox_device *device, void *pipeline)
{
    log_err("SerializePipelineStateX: device=%p pipeline=%p unavailable", (void *)device, pipeline);
    PATCH_RETURN_ERROR((int32_t)UINT32_C(0x80070005)); /* E_ACCESSDENIED */
}

/* PSO creation is discovery-only, just like the existing stream PSO path.
 * No caller descriptor pointers survive the call. */
static int32_t create_discovery_pso(
    struct xbox_device *device, const void *desc, const uint8_t *iid, void **out, const char *name)
{
    static const uint8_t pipeline_iid[16] = {0xf3,
                                             0x30,
                                             0x5a,
                                             0x76,
                                             0x24,
                                             0xf6,
                                             0x6f,
                                             0x4c,
                                             0xa8,
                                             0x28,
                                             0xac,
                                             0xe9,
                                             0x48,
                                             0x62,
                                             0x24,
                                             0x45};
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!desc || !iid)
        PATCH_RETURN_ERROR(E_POINTER);
    if (!iid_equal(iid, pipeline_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);
    struct xbox_pipeline_state *p = (struct xbox_pipeline_state *)com_create(
        sizeof(*p), name, pipeline_iid, &device->base, true);
    if (!p)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);
    *out = p;
    com_log_created(&p->base);
    log_info("%s: desc=%p (placeholder PSO, no shader compilation)", name, desc);
    return S_OK;
}

int32_t PE_MS_ABI device_create_graphics_pso_pc(struct xbox_device *d,
                                                const void *desc,
                                                const uint8_t *iid,
                                                void **out)
{
    return create_discovery_pso(d, desc, iid, out, "GraphicsPipelineState");
}

int32_t PE_MS_ABI device_create_compute_pso_pc(struct xbox_device *d,
                                               const void *desc,
                                               const uint8_t *iid,
                                               void **out)
{
    return create_discovery_pso(d, desc, iid, out, "ComputePipelineState");
}

int32_t PE_MS_ABI device_create_graphics_pso_x(struct xbox_device *d,
                                               const void *desc,
                                               uint32_t count,
                                               const void *extensions,
                                               const uint8_t *iid,
                                               void **out)
{
    log_dbg("CreateGraphicsPipelineStateX: extensions=%u ptr=%p (ignored)", count, extensions);
    return device_create_graphics_pso_pc(d, desc, iid, out);
}

int32_t PE_MS_ABI device_create_compute_pso_x(struct xbox_device *d,
                                              const void *desc,
                                              uintptr_t a,
                                              uintptr_t b,
                                              const uint8_t *iid,
                                              void **out)
{
    log_dbg("CreateComputePipelineStateX: extensions=%#llx/%#llx (ignored)",
            (unsigned long long)a,
            (unsigned long long)b);
    return device_create_compute_pso_pc(d, desc, iid, out);
}
