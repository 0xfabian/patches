#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/command_list.h"
#include "internal/command_queue.h"
#include "internal/debug/frame_capture.h"
#include "internal/debug/geometry.h"
#include "internal/debug/hud.h"
#include "internal/debug/shader_dump.h"
#include "internal/debug/skinning.h"
#include "internal/translation/copy.h"
#include "internal/translation/draw.h"
#include "internal/vulkan/command.h"

struct d3d12_barrier_group {
    uint32_t type;
    uint32_t count;
    const void *barriers;
};

_Static_assert(sizeof(struct d3d12_barrier_group) == 16, "Invalid barrier group layout");

static void PE_MS_ABI list_copy_resource(struct xbox_command_list *list,
                                         struct xbox_resource *dst,
                                         struct xbox_resource *src);

static void PE_MS_ABI list_copy_buffer(struct xbox_command_list *list,
                                       struct xbox_resource *dst,
                                       uint64_t doff,
                                       struct xbox_resource *src,
                                       uint64_t soff,
                                       uint64_t size);

static const uint8_t command_list_x_iid[16] = {
    0x90,
    0x78,
    0x82,
    0xc3,
    0x24,
    0x40,
    0x4c,
    0x47,
    0x98,
    0xcf,
    0x64,
    0x5b,
    0x51,
    0xdc,
    0x48,
    0x74,
};

static const uint8_t graphics_command_list_iid[16] = {
    0x0f,
    0x0d,
    0x16,
    0x5b,
    0x1b,
    0xac,
    0x85,
    0x41,
    0x8b,
    0xa8,
    0xb3,
    0xae,
    0x42,
    0xa5,
    0xa4,
    0x55,
};

static void command_list_release_segments(struct xbox_command_list *l)
{
    for (size_t i = 0; i < l->segment_count; i++)
        command_segment_release(l->segments[i].record);
    free(l->segments);
    l->segments = NULL;
    l->segment_count = l->segment_capacity = 0;
    l->native_error = false;
}

static bool command_list_close_segments(struct xbox_command_list *l)
{
    for (size_t i = 0; i < l->segment_count; i++)
        if (!command_segment_close(l->segments[i].record))
            return false;
    return !l->native_error;
}

static struct vulkan_command_segment *command_list_get_vulkan_segment_impl(
    struct xbox_command_list *l, bool split)
{
    if (l->closed || l->native_error || !queue_type_supported(l->desc.type))
        return NULL;
    if (!split && l->segment_count && l->segments[l->segment_count - 1].before == l->write_count &&
        !l->segments[l->segment_count - 1].record->skin_producer_only)
        return l->segments[l->segment_count - 1].record;
    if (l->segment_count == l->segment_capacity) {
        size_t cap = l->segment_capacity ? l->segment_capacity * 2 : 4;
        void *p = realloc(l->segments, cap * sizeof(*l->segments));
        if (!p) {
            l->native_error = true;
            return NULL;
        }
        l->segments = p;
        l->segment_capacity = cap;
    }
    struct vulkan_command_segment *r = command_segment_create(l->desc.type);
    if (!r) {
        l->native_error = true;
        return NULL;
    }
    l->segments[l->segment_count++] = (struct native_segment){l->write_count, r};
    return r;
}

struct vulkan_command_segment *command_list_get_vulkan_segment(struct xbox_command_list *l)
{
    return command_list_get_vulkan_segment_impl(l, false);
}

struct vulkan_command_segment *command_list_split_vulkan_segment(struct xbox_command_list *list)
{
    return command_list_get_vulkan_segment_impl(list, true);
}

struct vulkan_command_segment *command_list_get_ui_segment(
    struct xbox_command_list *l, struct vulkan_image_backing *target, bool eligible)
{
    struct vulkan_command_segment *r = command_list_get_vulkan_segment(l);
    if (!r || !eligible || r->scene_target == target)
        return r;
    /* Split only at a target/pass boundary, never for every UI draw. A scene
     * resolve must follow earlier recorded clears, copies and mesh draws. */
    if (r->work || r->scene_target)
        r = command_list_get_vulkan_segment_impl(l, true);
    /* Commit the marker only after a real draw succeeds. The native draw
     * retains its target, so the marker never owns a dangling reference. */
    return r;
}

static void command_list_reset_discovery_state(struct xbox_command_list *list)
{
    memset(&list->graphics, 0, sizeof(list->graphics));
    list->graphics.max_depth_bounds = 1.0f;
    for (unsigned i = 0; i < 4; ++i)
        list->graphics.blend_factor[i] = 1.0f;
}

static void command_list_destroy(struct com_object *object)
{
    struct xbox_command_list *list = (struct xbox_command_list *)object;

    if (list->writes)
        free(list->writes);
    command_list_release_segments(list);

    if (list->allocator != NULL)
        com_release(&list->allocator->base);
}

static int32_t PE_MS_ABI command_list_close(struct xbox_command_list *list)
{
    log_dbg("D3D12CommandList::Close: object=%p type=%u", (void *)list, list->desc.type);

    list->closed = true;

    return command_list_close_segments(list) ? S_OK : E_FAIL;
}

static int32_t PE_MS_ABI command_list_reset_x(struct xbox_command_list *list,
                                              struct xbox_command_allocator *allocator,
                                              void *pipeline_state,
                                              uint32_t flags)
{
    if (!allocator)
        PATCH_RETURN_ERROR(E_POINTER);

    com_add_ref(&allocator->base);

    if (list->allocator)
        com_release(&list->allocator->base);

    list->allocator = allocator;
    list->pipeline_state = pipeline_state;
    list->closed = false;
    list->descriptor_heap_count = 0;
    memset(list->descriptor_heaps, 0, sizeof(list->descriptor_heaps));
    list->write_count = 0;
    command_list_release_segments(list);
    list->primitive_topology = 0;
    list->shading_rate = 0;
    list->shading_rate_combiners[0] = 0;
    list->shading_rate_combiners[1] = 0;
    list->graphics_root_signature = NULL;
    command_list_reset_discovery_state(list);
    list->slot_75_enabled = false;
    list->compute_unit_mask = 0;
    fc_list_begin(list);

    log_info("D3D12CommandList::ResetX: "
             "list=%p allocator=%p pipeline=%p flags=0x%x",
             (void *)list,
             (void *)allocator,
             pipeline_state,
             flags);

    return S_OK;
}

static void PE_MS_ABI command_list_set_descriptor_heaps(struct xbox_command_list *list,
                                                        uint32_t count,
                                                        void *const *heaps)
{
    if (count > 2 || (count && !heaps)) {
        log_err("SetDescriptorHeaps: invalid count=%u", count);
        return;
    }

    list->descriptor_heap_count = count;

    memset(list->descriptor_heaps, 0, sizeof(list->descriptor_heaps));

    for (uint32_t i = 0; i < count; ++i)
        list->descriptor_heaps[i] = heaps[i];

    log_info("D3D12CommandList::SetDescriptorHeaps: "
             "list=%p count=%u heaps=[%p, %p]",
             (void *)list,
             count,
             list->descriptor_heaps[0],
             list->descriptor_heaps[1]);
}

static void command_list_record_memory_op(struct xbox_command_list *list,
                                          struct deferred_gpu_write op)
{
    if (list->write_count == list->write_capacity) {
        size_t capacity = list->write_capacity ? list->write_capacity * 2 : 64;

        if (capacity < list->write_capacity || capacity > SIZE_MAX / sizeof(*list->writes))
            PATCH_ABORT();

        void *memory = realloc(list->writes, capacity * sizeof(*list->writes));

        if (!memory)
            PATCH_ABORT();

        list->writes = memory;
        list->write_capacity = capacity;
    }

    fc_aux(list, "memory-op", &op, sizeof(op), op.address, op.source, op.size);
    list->writes[list->write_count++] = op;

    log_info("D3D12CommandList::%s%uBitValueX: "
             "list=%p address=0x%llx value=0x%llx "
             "comparison=%u flush=0x%x flags=0x%x pending=%zu",
             op.is_wait ? "Wait" : "Write",
             op.width * 8,
             (void *)list,
             (unsigned long long)op.address,
             (unsigned long long)op.value,
             op.comparison,
             op.flush,
             op.flags,
             list->write_count);
}

static void PE_MS_ABI command_list_write32_bottom_of_pipe_x(struct xbox_command_list *list,
                                                            uint64_t address,
                                                            uint32_t value,
                                                            uint32_t flush,
                                                            uint32_t flags)
{
    command_list_record_memory_op(list,
                                  (struct deferred_gpu_write){
                                      .address = address,
                                      .value = value,
                                      .flush = flush,
                                      .flags = flags,
                                      .width = 4,
                                  });
}

static void PE_MS_ABI command_list_write64_bottom_of_pipe_x(struct xbox_command_list *list,
                                                            uint64_t address,
                                                            uint64_t value,
                                                            uint32_t flush,
                                                            uint32_t flags)
{
    command_list_record_memory_op(list,
                                  (struct deferred_gpu_write){
                                      .address = address,
                                      .value = value,
                                      .flush = flush,
                                      .flags = flags,
                                      .width = 8,
                                  });
}

static void PE_MS_ABI command_list_wait64_x(struct xbox_command_list *list,
                                            uint64_t address,
                                            uint32_t comparison,
                                            uint64_t reference,
                                            uint32_t flags)
{
    command_list_record_memory_op(list,
                                  (struct deferred_gpu_write){
                                      .address = address,
                                      .value = reference,
                                      .flags = flags,
                                      .width = 8,
                                      .is_wait = true,
                                      .comparison = comparison,
                                      .mask = UINT64_MAX,
                                  });
}

static void PE_MS_ABI command_list_barrier(struct xbox_command_list *list,
                                           uint32_t count,
                                           const struct d3d12_barrier_group *groups)
{
    log_info("D3D12CommandList::Barrier: "
             "caller=%p list=%p groups=%u",
             __builtin_return_address(0),
             (void *)list,
             count);

    if (count && !groups)
        PATCH_ABORT();

    for (uint32_t i = 0; i < count; ++i) {
        /* PC enhanced barrier sizes; console payload layout is not yet verified. */
        size_t stride = groups[i].type == 0 ? 16 : groups[i].type == 1 ? 64
                                               : groups[i].type == 2   ? 40
                                                                       : 0;
        fc_aux(list, "barrier-group-PC-layout-candidate", groups[i].barriers,
               stride * (size_t)groups[i].count, groups[i].type, groups[i].count, stride);
        log_info("Barrier group[%u]: "
                 "type=%u count=%u barriers=%p",
                 i,
                 groups[i].type,
                 groups[i].count,
                 groups[i].barriers);
    }
    if (count && !list->closed && list->segment_count) {
        struct native_segment *last = &list->segments[list->segment_count - 1];
        if (last->before == list->write_count && last->record->work) {
            command_segment_begin_commands(last->record, true);
        }
    }
}

static void PE_MS_ABI command_list_clear_render_target_view(struct xbox_command_list *list,
                                                            uintptr_t destination,
                                                            const float *color,
                                                            uint32_t rect_count,
                                                            const struct d3d12_rect *rects)
{
    if (!destination || !color)
        PATCH_ABORT();

    fc_aux(list, "clear-color", color, 4 * sizeof(float), destination, rect_count, 0);
    if (rect_count && rects)
        fc_aux(list, "clear-rects", rects, (size_t)rect_count * sizeof(*rects), destination, 0, 0);
    fc_aux(list, "clear-rtv", (const void *)destination, 32, destination, 0, 0);
    command_list_record_guest_clear_color(list, destination, color, rect_count, rects);

    log_info("D3D12CommandList::ClearRenderTargetView: "
             "caller=%p list=%p rtv=%p "
             "rgba=[%.4f, %.4f, %.4f, %.4f] "
             "rect_count=%u rects=%p",
             __builtin_return_address(0),
             (void *)list,
             (void *)destination,
             color[0],
             color[1],
             color[2],
             color[3],
             rect_count,
             (const void *)rects);
}

static uint32_t PE_MS_ABI command_list_get_type(struct xbox_command_list *list)
{
    return list->desc.type;
}

static void PE_MS_ABI command_list_ia_set_primitive_topology(struct xbox_command_list *list,
                                                             uint32_t topology)
{
    list->primitive_topology = topology;

    log_info("D3D12CommandList::IASetPrimitiveTopology: "
             "caller=%p list=%p topology=%u",
             __builtin_return_address(0),
             (void *)list,
             topology);
}

static void PE_MS_ABI command_list_rs_set_shading_rate(struct xbox_command_list *list,
                                                       uint32_t rate,
                                                       const uint32_t *combiners)
{
    list->shading_rate = rate;

    list->shading_rate_combiners[0] = combiners ? combiners[0] : 0;

    list->shading_rate_combiners[1] = combiners ? combiners[1] : 0;

    log_info("D3D12CommandList::RSSetShadingRate: "
             "caller=%p list=%p rate=0x%x "
             "combiners=[%u, %u]",
             __builtin_return_address(0),
             (void *)list,
             rate,
             list->shading_rate_combiners[0],
             list->shading_rate_combiners[1]);
}

static void PE_MS_ABI command_list_set_pipeline_state(struct xbox_command_list *list,
                                                      void *pipeline_state)
{
    list->pipeline_state = pipeline_state;

    log_info("D3D12CommandList::SetPipelineState: "
             "caller=%p list=%p pipeline=%p",
             __builtin_return_address(0),
             (void *)list,
             pipeline_state);
}

static void PE_MS_ABI command_list_set_graphics_root_signature(
    struct xbox_command_list *list, struct xbox_root_signature *signature)
{
    if (list->graphics_root_signature != signature)
        memset(list->graphics.graphics, 0, sizeof(list->graphics.graphics));
    list->graphics_root_signature = signature;

    log_info("D3D12CommandList::SetGraphicsRootSignature: "
             "caller=%p list=%p signature=%p",
             __builtin_return_address(0),
             (void *)list,
             (void *)signature);
}

static void PE_MS_ABI command_list_draw_instanced(struct xbox_command_list *list,
                                                  uint32_t vertices,
                                                  uint32_t instances,
                                                  uint32_t first_vertex,
                                                  uint32_t first_instance)
{
    ++list->graphics.draw_count;
    fc_draw(list, __builtin_return_address(0), "draw", vertices, instances, first_vertex, 0, first_instance, NULL, NULL, 0, NULL, 0);
    shader_dump_draw(list,
                     __builtin_return_address(0),
                     "draw",
                     vertices,
                     instances,
                     first_vertex,
                     0,
                     first_instance);
    command_list_record_guest_draw(
        list, false, vertices, instances, first_vertex, 0, first_instance);
    log_info("D3D12CommandList::DrawInstanced: caller=%p list=%p vertices=%u instances=%u "
             "first_vertex=%u first_instance=%u topology=%u pipeline=%p",
             __builtin_return_address(0),
             (void *)list,
             vertices,
             instances,
             first_vertex,
             first_instance,
             list->primitive_topology,
             list->pipeline_state);
}

static void PE_MS_ABI command_list_draw_indexed_instanced(struct xbox_command_list *list,
                                                          uint32_t indices,
                                                          uint32_t instances,
                                                          uint32_t first_index,
                                                          int32_t base_vertex,
                                                          uint32_t first_instance)
{
    ++list->graphics.draw_count;
    fc_draw(list, __builtin_return_address(0), "indexed", indices, instances, first_index, base_vertex, first_instance, NULL, NULL, 0, NULL, 0);
    shader_dump_draw(list,
                     __builtin_return_address(0),
                     "indexed",
                     indices,
                     instances,
                     first_index,
                     base_vertex,
                     first_instance);
    log_info("D3D12CommandList::DrawIndexedInstanced: caller=%p list=%p indices=%u instances=%u "
             "first_index=%u base_vertex=%d first_instance=%u topology=%u pipeline=%p",
             __builtin_return_address(0),
             (void *)list,
             indices,
             instances,
             first_index,
             base_vertex,
             first_instance,
             list->primitive_topology,
             list->pipeline_state);
    command_list_record_guest_draw(
        list, true, indices, instances, first_index, base_vertex, first_instance);
}

static void PE_MS_ABI command_list_dispatch(struct xbox_command_list *list,
                                            uint32_t x,
                                            uint32_t y,
                                            uint32_t z)
{
    ++list->graphics.dispatch_count;
    fc_draw(list, __builtin_return_address(0), "dispatch_xyz", x, y, z, 0, 0, NULL, NULL, 0, NULL, 0);
    shader_dump_draw(list, __builtin_return_address(0), "dispatch_xyz", x, y, z, 0, 0);
    if (command_list_record_skin_compute(list, x, y, z))
        return;
    log_info("D3D12CommandList::Dispatch: caller=%p list=%p groups=[%u,%u,%u] pipeline=%p "
             "(discovery only)",
             __builtin_return_address(0),
             (void *)list,
             x,
             y,
             z,
             list->pipeline_state);
}

static void PE_MS_ABI command_list_rs_set_viewports(struct xbox_command_list *list,
                                                    uint32_t count,
                                                    const struct discovery_viewport *views)
{
    log_info("D3D12CommandList::RSSetViewports: caller=%p list=%p count=%u views=%p",
             __builtin_return_address(0),
             (void *)list,
             count,
             (const void *)views);
    if (count > DISCOVERY_VIEWPORTS || (count && !views))
        PATCH_ABORT();
    list->graphics.viewport_count = count;
    memset(list->graphics.viewports, 0, sizeof(list->graphics.viewports));
    if (count)
        memcpy(list->graphics.viewports, views, count * sizeof(*views));
    for (uint32_t i = 0; i < count; ++i)
        log_info("Viewport[%u]: xy=[%f,%f] size=[%f,%f] depth=[%f,%f]",
                 i,
                 views[i].x,
                 views[i].y,
                 views[i].width,
                 views[i].height,
                 views[i].min_depth,
                 views[i].max_depth);
}

static void PE_MS_ABI command_list_rs_set_scissor_rects(struct xbox_command_list *list,
                                                        uint32_t count,
                                                        const struct d3d12_rect *rects)
{
    log_info("D3D12CommandList::RSSetScissorRects: caller=%p list=%p count=%u rects=%p",
             __builtin_return_address(0),
             (void *)list,
             count,
             (const void *)rects);
    if (count > DISCOVERY_VIEWPORTS || (count && !rects))
        PATCH_ABORT();
    list->graphics.scissor_count = count;
    memset(list->graphics.scissors, 0, sizeof(list->graphics.scissors));
    if (count)
        memcpy(list->graphics.scissors, rects, count * sizeof(*rects));
    for (uint32_t i = 0; i < count; ++i)
        log_info("Scissor[%u]: [%d,%d,%d,%d]",
                 i,
                 rects[i].left,
                 rects[i].top,
                 rects[i].right,
                 rects[i].bottom);
}

static void PE_MS_ABI command_list_om_set_blend_factor(struct xbox_command_list *list,
                                                       const float *factor)
{
    for (unsigned i = 0; i < 4; ++i)
        list->graphics.blend_factor[i] = factor ? factor[i] : 1.0f;
    const float *f = list->graphics.blend_factor;
    log_info("D3D12CommandList::OMSetBlendFactor: caller=%p list=%p factor=[%f,%f,%f,%f]",
             __builtin_return_address(0),
             (void *)list,
             f[0],
             f[1],
             f[2],
             f[3]);
}

/* Newer Scarlett layout: slot 70 (older layout: slot 68). */
static void PE_MS_ABI command_list_om_set_depth_bounds_x(struct xbox_command_list *list,
                                                         float min_depth,
                                                         float max_depth)
{
    list->graphics.min_depth_bounds = min_depth;
    list->graphics.max_depth_bounds = max_depth;
    log_info(
        "D3D12CommandList::OMSetDepthBoundsX: caller=%p list=%p min=%f max=%f (discovery only)",
        __builtin_return_address(0),
        (void *)list,
        min_depth,
        max_depth);
}

static void PE_MS_ABI command_list_om_set_stencil_ref(struct xbox_command_list *list, uint32_t ref)
{
    list->graphics.stencil_ref = ref;
    log_info("D3D12CommandList::OMSetStencilRef: caller=%p list=%p ref=%u",
             __builtin_return_address(0),
             (void *)list,
             ref);
}

static void PE_MS_ABI command_list_set_compute_root_signature(struct xbox_command_list *list,
                                                              struct xbox_root_signature *signature)
{
    if (list->graphics.compute_root_signature != signature)
        memset(list->graphics.compute, 0, sizeof(list->graphics.compute));
    list->graphics.compute_root_signature = signature;
    log_info("D3D12CommandList::SetComputeRootSignature: caller=%p list=%p signature=%p",
             __builtin_return_address(0),
             (void *)list,
             (void *)signature);
}

static struct discovery_root_binding *command_list_root_binding(struct xbox_command_list *list,
                                                                bool compute,
                                                                uint32_t index,
                                                                enum discovery_root_kind kind)
{
    if (index >= DISCOVERY_ROOT_SLOTS) {
        log_warn("Root parameter index out of bounds: %u", index);
        abort();
    }
    struct discovery_root_binding *binding =
        compute ? &list->graphics.compute[index] : &list->graphics.graphics[index];
    if (binding->kind != kind) {
        memset(binding, 0, sizeof(*binding));
        binding->kind = kind;
    }
    return binding;
}

static void command_list_root_address(struct xbox_command_list *list,
                                      bool compute,
                                      uint32_t index,
                                      uint64_t address,
                                      enum discovery_root_kind kind)
{
    command_list_root_binding(list, compute, index, kind)->address = address;
}

static void command_list_root_constants(struct xbox_command_list *list,
                                        bool compute,
                                        uint32_t index,
                                        uint32_t count,
                                        const void *values,
                                        uint32_t offset)
{
    if (offset > 64 || count > 64 - offset || (count && !values)) {
        log_err("Root constants: invalid index=%u offset=%u count=%u", index, offset, count);
        abort();
    }
    struct discovery_root_binding *binding =
        command_list_root_binding(list, compute, index, DISCOVERY_ROOT_CONSTANTS);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t value;
        memcpy(&value, (const uint8_t *)values + i * sizeof(value), sizeof(value));
        binding->constants[offset + i] = value;
        binding->constant_mask |= UINT64_C(1) << (offset + i);
        log_info("Root constant: %s parameter=%u offset=%u value=0x%x",
                 compute ? "compute" : "graphics",
                 index,
                 offset + i,
                 value);
    }
}

static void PE_MS_ABI command_list_set_compute_root_descriptor_table(struct xbox_command_list *list,
                                                                     uint32_t index,
                                                                     uint64_t address)
{
    log_info("D3D12CommandList::SetComputeRootDescriptorTable: caller=%p list=%p index=%u "
             "address=0x%llx",
             __builtin_return_address(0),
             (void *)list,
             index,
             (unsigned long long)address);
    command_list_root_address(list, true, index, address, DISCOVERY_ROOT_TABLE);
}

static void PE_MS_ABI command_list_set_compute_root_constant_buffer_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetComputeRootConstantBufferView: caller=%p list=%p index=%u "
             "address=0x%llx",
             __builtin_return_address(0),
             (void *)list,
             index,
             (unsigned long long)address);
    command_list_root_address(list, true, index, address, DISCOVERY_ROOT_CBV);
}

static void PE_MS_ABI command_list_set_compute_root_shader_resource_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetComputeRootShaderResourceView: caller=%p list=%p index=%u "
             "address=0x%llx",
             __builtin_return_address(0),
             (void *)list,
             index,
             (unsigned long long)address);
    command_list_root_address(list, true, index, address, DISCOVERY_ROOT_SRV);
}

static void PE_MS_ABI command_list_set_compute_root_unordered_access_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetComputeRootUnorderedAccessView: caller=%p list=%p index=%u "
             "address=0x%llx",
             __builtin_return_address(0),
             (void *)list,
             index,
             (unsigned long long)address);
    command_list_root_address(list, true, index, address, DISCOVERY_ROOT_UAV);
}

static void PE_MS_ABI command_list_set_compute_root_32bit_constant(struct xbox_command_list *list,
                                                                   uint32_t index,
                                                                   uint32_t value,
                                                                   uint32_t offset)
{
    log_info("D3D12CommandList::SetComputeRoot32BitConstant: caller=%p list=%p index=%u offset=%u",
             __builtin_return_address(0),
             (void *)list,
             index,
             offset);
    command_list_root_constants(list, true, index, 1, &value, offset);
}

static void PE_MS_ABI command_list_set_compute_root_32bit_constants(struct xbox_command_list *list,
                                                                    uint32_t index,
                                                                    uint32_t count,
                                                                    const void *values,
                                                                    uint32_t offset)
{
    log_info("D3D12CommandList::SetComputeRoot32BitConstants: caller=%p list=%p index=%u offset=%u",
             __builtin_return_address(0),
             (void *)list,
             index,
             offset);
    command_list_root_constants(list, true, index, count, values, offset);
}

static void PE_MS_ABI command_list_set_graphics_root_descriptor_table(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetGraphicsRootDescriptorTable: caller=%p list=%p index=%u "
             "address=0x%llx",
             __builtin_return_address(0),
             (void *)list,
             index,
             (unsigned long long)address);
    command_list_root_address(list, false, index, address, DISCOVERY_ROOT_TABLE);
}

static void PE_MS_ABI command_list_set_graphics_root_constant_buffer_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetGraphicsRootConstantBufferView: caller=%p list=%p index=%u "
             "address=0x%llx",
             __builtin_return_address(0),
             (void *)list,
             index,
             (unsigned long long)address);
    command_list_root_address(list, false, index, address, DISCOVERY_ROOT_CBV);
}

static void PE_MS_ABI command_list_set_graphics_root_shader_resource_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetGraphicsRootShaderResourceView: caller=%p list=%p index=%u "
             "address=0x%llx",
             __builtin_return_address(0),
             (void *)list,
             index,
             (unsigned long long)address);
    command_list_root_address(list, false, index, address, DISCOVERY_ROOT_SRV);
}

static void PE_MS_ABI command_list_set_graphics_root_unordered_access_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetGraphicsRootUnorderedAccessView: caller=%p list=%p index=%u "
             "address=0x%llx",
             __builtin_return_address(0),
             (void *)list,
             index,
             (unsigned long long)address);
    command_list_root_address(list, false, index, address, DISCOVERY_ROOT_UAV);
}

static void PE_MS_ABI command_list_set_graphics_root_32bit_constant(struct xbox_command_list *list,
                                                                    uint32_t index,
                                                                    uint32_t value,
                                                                    uint32_t offset)
{
    log_info("D3D12CommandList::SetGraphicsRoot32BitConstant: caller=%p list=%p index=%u offset=%u",
             __builtin_return_address(0),
             (void *)list,
             index,
             offset);
    command_list_root_constants(list, false, index, 1, &value, offset);
}

static void PE_MS_ABI command_list_set_graphics_root_32bit_constants(struct xbox_command_list *list,
                                                                     uint32_t index,
                                                                     uint32_t count,
                                                                     const void *values,
                                                                     uint32_t offset)
{
    log_info(
        "D3D12CommandList::SetGraphicsRoot32BitConstants: caller=%p list=%p index=%u offset=%u",
        __builtin_return_address(0),
        (void *)list,
        index,
        offset);
    command_list_root_constants(list, false, index, count, values, offset);
}

static void PE_MS_ABI command_list_ia_set_index_buffer(struct xbox_command_list *list,
                                                       const struct discovery_buffer_view *view)
{
    list->graphics.has_index_buffer = view != NULL;
    list->graphics.index_buffer = view ? *view : (struct discovery_buffer_view){0};
    const struct discovery_buffer_view *v = &list->graphics.index_buffer;
    log_info("D3D12CommandList::IASetIndexBuffer: caller=%p list=%p address=0x%llx size=%u "
             "format=%u bound=%d",
             __builtin_return_address(0),
             (void *)list,
             (unsigned long long)v->address,
             v->size,
             v->stride_or_format,
             list->graphics.has_index_buffer);
}

static void PE_MS_ABI command_list_ia_set_vertex_buffers(struct xbox_command_list *list,
                                                         uint32_t start,
                                                         uint32_t count,
                                                         const struct discovery_buffer_view *views)
{
    log_info("D3D12CommandList::IASetVertexBuffers: caller=%p list=%p start=%u count=%u views=%p",
             __builtin_return_address(0),
             (void *)list,
             start,
             count,
             (const void *)views);
    if (start > DISCOVERY_VERTEX_SLOTS || count > DISCOVERY_VERTEX_SLOTS - start ||
        (count && !views))
        PATCH_ABORT();
    for (uint32_t i = 0; i < count; ++i) {
        list->graphics.vertex_buffers[start + i] = views[i];
        log_info("VertexBuffer[%u]: address=0x%llx size=%u stride=%u",
                 start + i,
                 (unsigned long long)views[i].address,
                 views[i].size,
                 views[i].stride_or_format);
    }
}

static void PE_MS_ABI command_list_om_set_render_targets(struct xbox_command_list *list,
                                                         uint32_t count,
                                                         const uintptr_t *targets,
                                                         int32_t contiguous,
                                                         const uintptr_t *depth)
{
    log_info("D3D12CommandList::OMSetRenderTargets: caller=%p list=%p count=%u targets=%p "
             "contiguous=%d depth=%p",
             __builtin_return_address(0),
             (void *)list,
             count,
             (const void *)targets,
             contiguous,
             (const void *)depth);
    if (count > DISCOVERY_RENDER_TARGETS || (count && !targets))
        PATCH_ABORT();
    memset(list->graphics.render_targets, 0, sizeof(list->graphics.render_targets));
    list->graphics.render_target_count = count;
    list->graphics.depth_target = depth ? *depth : 0;
    for (uint32_t i = 0; i < count; ++i) {
        /* The existing software RTV heap uses a 32-byte increment. */
        uintptr_t target = contiguous ? targets[0] + (uintptr_t)i * 32 : targets[i];
        list->graphics.render_targets[i] = target;
        log_info("RenderTarget[%u]: handle=0x%llx", i, (unsigned long long)target);
    }
    log_info("DepthTarget: handle=0x%llx", (unsigned long long)list->graphics.depth_target);
}

static void PE_MS_ABI command_list_clear_depth_stencil_view(struct xbox_command_list *list,
                                                            uintptr_t target,
                                                            uint32_t flags,
                                                            float depth,
                                                            uint8_t stencil,
                                                            uint32_t count,
                                                            const struct d3d12_rect *rects)
{
    log_info("D3D12CommandList::ClearDepthStencilView: caller=%p list=%p target=0x%llx flags=0x%x "
             "depth=%f stencil=%u rect_count=%u rects=%p (discovery only)",
             __builtin_return_address(0),
             (void *)list,
             (unsigned long long)target,
             flags,
             depth,
             (unsigned)stencil,
             count,
             (const void *)rects);
    if (!target || (count && !rects))
        PATCH_ABORT();
    uint32_t depth_bits;
    memcpy(&depth_bits, &depth, sizeof(depth_bits));
    fc_aux(list, "clear-depth", NULL, 0, target, ((uint64_t)flags << 32) | depth_bits, ((uint64_t)count << 32) | stencil);
    fc_aux(list, "clear-dsv", (const void *)target, 32, target, 0, 0);
    if (count)
        fc_aux(list, "clear-depth-rects", rects, (size_t)count * sizeof(*rects), target, 0, 0);
    command_list_record_guest_clear_depth(list, target, flags, depth, stencil, count, rects);
}

static void PE_MS_ABI command_list_set_marker(struct xbox_command_list *list,
                                              uint32_t metadata,
                                              const void *data,
                                              uint32_t size)
{
    log_info("D3D12CommandList::SetMarker: caller=%p list=%p metadata=%u data=%p size=%u",
             __builtin_return_address(0),
             (void *)list,
             metadata,
             data,
             size);
}

static void PE_MS_ABI command_list_begin_event(struct xbox_command_list *list,
                                               uint32_t metadata,
                                               const void *data,
                                               uint32_t size)
{
    log_info("D3D12CommandList::BeginEvent: caller=%p list=%p metadata=%u data=%p size=%u",
             __builtin_return_address(0),
             (void *)list,
             metadata,
             data,
             size);
}

static void PE_MS_ABI command_list_end_event(struct xbox_command_list *list)
{
    log_info(
        "D3D12CommandList::EndEvent: caller=%p list=%p", __builtin_return_address(0), (void *)list);
}

static void PE_MS_ABI command_list_execute_indirect(struct xbox_command_list *list,
                                                    struct xbox_command_signature *signature,
                                                    uint32_t max_count,
                                                    struct xbox_resource *arguments,
                                                    uint64_t argument_offset,
                                                    struct xbox_resource *count_buffer,
                                                    uint64_t count_offset)
{
    ++list->graphics.indirect_count;
    fc_draw(list, __builtin_return_address(0), "indirect", max_count, 0, 0, 0, 0, signature, arguments, argument_offset, count_buffer, count_offset);
    hud_record_mesh_call(true);
    /* Diagnostic only: a single DISPATCH_MESH packet with no count buffer.
     * Ignore its generated dimensions and decode the full resident mesh.
     * Do not change guest memory or pretend to execute GPU culling. */
    if (signature && signature->argument.type == 10) {
        hud_record_mesh_pass(list, true);
        if (geometry_debug_mode()) {
            if (max_count == 1 && arguments && !count_buffer)
                command_list_record_debug_mesh(list, 0, 1, 1, true);
            else
                hud_record_filter(HUD_F_INDIRECT);
        }
    }
    log_info(
        "D3D12CommandList::ExecuteIndirect: caller=%p list=%p signature=%p max_count=%u "
        "arguments=%p argument_offset=0x%llx count_buffer=%p count_offset=0x%llx (discovery only)",
        __builtin_return_address(0),
        (void *)list,
        (void *)signature,
        max_count,
        (void *)arguments,
        (unsigned long long)argument_offset,
        (void *)count_buffer,
        (unsigned long long)count_offset);
}

static void PE_MS_ABI command_list_slot_75(struct xbox_command_list *list, uint32_t enabled)
{
    list->slot_75_enabled = enabled != 0;

    log_info("D3D12CommandListX::Slot75: "
             "caller=%p list=%p enabled=%u",
             __builtin_return_address(0),
             (void *)list,
             enabled);
}

static void PE_MS_ABI command_list_slot_142(struct xbox_command_list *list, uint64_t mask)
{
    list->compute_unit_mask = mask;

    log_info("D3D12CommandListX::Slot142: "
             "caller=%p list=%p mask=0x%016llx",
             __builtin_return_address(0),
             (void *)list,
             (unsigned long long)mask);
}

/* XCL newer Scarlett layout: 127 shading-rate image, 129 mesh dispatch,
 * 148 upload memory. Slots 10 and 31 retain standard D3D12 semantics.
 * These are independent software/discovery implementations, not a GPU backend. */
static int32_t PE_MS_ABI command_list_reset(struct xbox_command_list *list,
                                            struct xbox_command_allocator *allocator,
                                            void *pipeline_state)
{
    return command_list_reset_x(list, allocator, pipeline_state, 0);
}

static void PE_MS_ABI command_list_rs_set_shading_rate_image(struct xbox_command_list *list,
                                                             struct xbox_resource *resource)
{
    list->graphics.shading_rate_image = resource;
    log_info("RSSetShadingRateImage: list=%p resource=%p", (void *)list, (void *)resource);
}

static void PE_MS_ABI command_list_dispatch_mesh(struct xbox_command_list *list,
                                                 uint32_t x,
                                                 uint32_t y,
                                                 uint32_t z)
{
    ++list->graphics.mesh_dispatch_count;
    fc_draw(list, __builtin_return_address(0), "mesh", x, y, z, 0, 0, NULL, NULL, 0, NULL, 0);
    hud_record_mesh_call(false);
    hud_record_mesh_pass(list, false);
    shader_dump_draw(list, __builtin_return_address(0), "mesh", x, y, z, 0, 0);
    shader_dump_mesh_dispatch(list, __builtin_return_address(0), x, y, z);
    if (geometry_debug_mode())
        command_list_record_debug_mesh(list, x, y, z, false);
    log_info("DispatchMesh: list=%p groups=[%u,%u,%u] (discovery only)", (void *)list, x, y, z);
}

static void PE_MS_ABI command_list_set_predication(struct xbox_command_list *list,
                                                   struct xbox_resource *buffer,
                                                   uint64_t offset,
                                                   uint32_t operation)
{
    list->graphics.predicate_buffer = buffer;
    list->graphics.predicate_offset = offset;
    list->graphics.predicate_operation = operation;
    log_info("SetPredication: list=%p buffer=%p offset=%llu op=%u (discovery only)",
             (void *)list,
             (void *)buffer,
             (unsigned long long)offset,
             operation);
}

static void *PE_MS_ABI command_list_allocate_upload_memory(struct xbox_command_list *list,
                                                           uint64_t size,
                                                           uint64_t alignment)
{
    if (!list->allocator || !size || !alignment || (alignment & (alignment - 1)) ||
        size > SIZE_MAX || alignment > SIZE_MAX)
        PATCH_RETURN_ERROR(NULL);
    if (alignment < sizeof(void *))
        alignment = sizeof(void *);

    struct xbox_upload_block *block = malloc(sizeof(*block));
    if (!block)
        PATCH_RETURN_ERROR(NULL);
    if (posix_memalign(&block->memory, (size_t)alignment, (size_t)size)) {
        free(block);
        PATCH_RETURN_ERROR(NULL);
    }
    block->next = list->allocator->uploads;
    list->allocator->uploads = block;
    log_info("AllocateUploadMemory: list=%p size=%llu align=%llu address=%p",
             (void *)list,
             (unsigned long long)size,
             (unsigned long long)alignment,
             block->memory);
    return block->memory;
}

static void PE_MS_ABI list_clear_state(struct xbox_command_list *list, void *pipeline)
{
    uint64_t draws = list->graphics.draw_count, dispatches = list->graphics.dispatch_count;
    uint64_t indirect = list->graphics.indirect_count, mesh = list->graphics.mesh_dispatch_count;
    command_list_reset_discovery_state(list);
    list->graphics.draw_count = draws;
    list->graphics.dispatch_count = dispatches;
    list->graphics.indirect_count = indirect;
    list->graphics.mesh_dispatch_count = mesh;
    list->pipeline_state = pipeline;
    list->graphics_root_signature = NULL;
    list->descriptor_heap_count = 0;
    memset(list->descriptor_heaps, 0, sizeof(list->descriptor_heaps));
    list->primitive_topology = 0;
    list->shading_rate = 0;
    memset(list->shading_rate_combiners, 0, sizeof(list->shading_rate_combiners));
    list->slot_75_enabled = false;
    list->compute_unit_mask = 0;
    /* ClearState does not discard commands already recorded. */
}

static void PE_MS_ABI list_copy_memory(
    struct xbox_command_list *list, uint64_t dst, uint64_t src, uint64_t size, uint32_t flags)
{
    if (flags || !size || (size & 3)) {
        log_err("CopyMemoryToMemoryX: unsupported size/flags");
        return;
    }
    command_list_record_memory_op(
        list,
        (struct deferred_gpu_write){.address = dst, .source = src, .size = size, .bulk_kind = 1});
}

static void list_fill(struct xbox_command_list *list,
                      uint64_t dst,
                      uint64_t size,
                      const void *pattern,
                      unsigned width)
{
    if (!pattern || !size || size % width || size > (UINT64_C(256) << 20)) {
        log_err("FillMemoryX: invalid size/pattern");
        return;
    }
    struct deferred_gpu_write op = {.address = dst, .size = size, .bulk_kind = 2};
    for (unsigned i = 0; i < 16; i += width)
        memcpy(op.pattern + i, pattern, width);
    command_list_record_memory_op(list, op);
}

static void PE_MS_ABI list_fill32(struct xbox_command_list *l, uint64_t a, uint64_t n, uint32_t v)
{
    list_fill(l, a, n, &v, 4);
}

static void PE_MS_ABI list_fill64(struct xbox_command_list *l, uint64_t a, uint64_t n, uint64_t v)
{
    list_fill(l, a, n, &v, 8);
}

static void PE_MS_ABI list_fill128(struct xbox_command_list *l,
                                   uint64_t a,
                                   uint64_t n,
                                   const void *v)
{
    list_fill(l, a, n, v, 16);
}

static void PE_MS_ABI list_wait32(struct xbox_command_list *l,
                                  uint64_t a,
                                  uint32_t cmp,
                                  uint32_t v,
                                  uint32_t mask,
                                  uint32_t flags)
{
    command_list_record_memory_op(l,
                                  (struct deferred_gpu_write){.address = a,
                                                              .value = v,
                                                              .width = 4,
                                                              .is_wait = true,
                                                              .comparison = cmp,
                                                              .mask = mask,
                                                              .flags = flags});
}

static void PE_MS_ABI
list_dispatch_x(struct xbox_command_list *l, uint32_t x, uint32_t y, uint32_t z, uint32_t flags)
{
    log_dbg("DispatchX flags=%#x", flags);
    command_list_dispatch(l, x, y, z);
}

static void PE_MS_ABI list_write32_top(struct xbox_command_list *l,
                                       uint64_t a,
                                       uint32_t v,
                                       uint32_t flags)
{
    command_list_write32_bottom_of_pipe_x(l, a, v, 0, 0);
    (void)flags;
}

static void PE_MS_ABI list_write64_top(struct xbox_command_list *l,
                                       uint64_t a,
                                       uint64_t v,
                                       uint32_t flags)
{
    command_list_write64_bottom_of_pipe_x(l, a, v, 0, (flags & 0xC) ? 1 : 0);
}

static void PE_MS_ABI list_write32_shader(struct xbox_command_list *l,
                                          uint64_t a,
                                          uint32_t v,
                                          uint32_t stage)
{
    command_list_write32_bottom_of_pipe_x(l, a, v, 0, 0);
    (void)stage;
}

static void PE_MS_ABI list_depth_bias(struct xbox_command_list *l,
                                      float b,
                                      float clamp,
                                      float slope)
{
    l->graphics.depth_bias = b;
    l->graphics.depth_bias_clamp = clamp;
    l->graphics.slope_scaled_depth_bias = slope;
    log_dbg("RSSetDepthBiasX: %f %f %f", b, clamp, slope);
}

static void PE_MS_ABI list_flush_pipeline(struct xbox_command_list *l,
                                          uint32_t flags,
                                          uint64_t address,
                                          uint64_t bytes)
{
    fc_aux(l, "flush-pipeline", NULL, 0, flags, address, bytes);
    log_dbg("FlushPipelineX: list=%p flags=%#x address=%llx bytes=%llu (software ordering)",
            (void *)l,
            flags,
            (unsigned long long)address,
            (unsigned long long)bytes);
}

static void PE_MS_ABI list_flush_cache(
    struct xbox_command_list *l, uint32_t flags, uint32_t wait, uint64_t address, uint64_t bytes)
{
    log_dbg("FlushCacheRangeX: wait=%#x", wait);
    list_flush_pipeline(l, flags, address, bytes);
}

static void PE_MS_ABI list_copy_resource_flags(struct xbox_command_list *l,
                                               struct xbox_resource *dst,
                                               struct xbox_resource *src,
                                               uint32_t flags)
{
    if (flags)
        log_warn("CopyResourceX: flags %#x not emulated", flags);
    if (dst != src)
        list_copy_resource(l, dst, src);
}

/* HRESULT-returning metadata methods must not pretend to succeed. */
static int32_t PE_MS_ABI list_metadata_unsupported(struct xbox_command_list *l)
{
    log_err("D3D12 list metadata unsupported: list=%p caller=%p",
            (void *)l,
            __builtin_return_address(0));
    return E_NOTIMPL;
}

/* Known void methods without a working GPU backend. Their arguments are not
 * interpreted; their side effects are intentionally absent. */
static void list_install_extra(struct xbox_command_list *list)
{
    static const unsigned skipped[] = {18, 19, 26, 27, 28, 29, 30, 49, 53, 54, 55, 59,
                                       60, 68, 78, 81, 83, 84, 85, 87, 88, 89, 93, 94, 128};
    for (size_t i = 0; i < sizeof(skipped) / sizeof(skipped[0]); ++i)
        list->base.methods[skipped[i]] = com_fallback_method(skipped[i]);
    for (unsigned i = 3; i <= 6; ++i)
        COM_METHOD(&list->base, i, list_metadata_unsupported);
    COM_METHOD(&list->base, 69, list_flush_pipeline);
    COM_METHOD(&list->base, 86, list_copy_resource_flags);
    COM_METHOD(&list->base, 96, list_depth_bias);
    COM_METHOD(&list->base, 131, list_flush_cache);
    COM_METHOD(&list->base, 132, list_flush_cache);
    COM_METHOD(&list->base, 11, list_clear_state);
    COM_METHOD(&list->base, 15, list_copy_buffer);
    COM_METHOD(&list->base, 16, list_copy_texture_region);
    COM_METHOD(&list->base, 17, list_copy_resource);
    COM_METHOD(&list->base, 61, command_list_execute_indirect);
    COM_METHOD(&list->base, 62, list_copy_memory);
    COM_METHOD(&list->base, 63, list_fill32);
    COM_METHOD(&list->base, 64, list_fill64);
    COM_METHOD(&list->base, 65, list_fill128);
    COM_METHOD(&list->base, 73, list_wait32);
    COM_METHOD(&list->base, 80, list_dispatch_x);
    COM_METHOD(&list->base, 90, list_write32_top);
    COM_METHOD(&list->base, 91, list_write64_top);
    COM_METHOD(&list->base, 92, list_write32_shader);
}

static void PE_MS_ABI command_list_driver_hint_x(struct xbox_command_list *list,
                                                 uint32_t feature,
                                                 uint32_t value)
{
    log_info("D3D12CommandList::DriverHintX: "
             "list=%p feature=%u value=%u",
             (void *)list,
             feature,
             value);
}

int32_t PE_MS_ABI device_create_command_list_x(struct xbox_device *device,
                                               const struct d3d12_command_list_desc_x *desc,
                                               struct xbox_command_allocator *allocator,
                                               void *pipeline_state,
                                               const uint8_t *iid,
                                               void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (desc == NULL || allocator == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreateCommandListX", iid);

    log_info("D3D12Device::CreateCommandListX: "
             "caller=%p type=%u "
             "reserved=[0x%x, 0x%x, 0x%x] "
             "allocator=%p pipeline=%p",
             __builtin_return_address(0),
             desc->type,
             desc->reserved[0],
             desc->reserved[1],
             desc->reserved[2],
             (void *)allocator,
             pipeline_state);

    bool is_extended = iid_equal(iid, command_list_x_iid);

    if (!is_extended && !iid_equal(iid, graphics_command_list_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_command_list *list =
        (struct xbox_command_list *)com_create(sizeof(*list),
                                               is_extended ? "CommandListX" : "GraphicsCommandList",
                                               iid,
                                               &device->base,
                                               false);

    if (list == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    list->desc = *desc;
    list->allocator = allocator;
    list->pipeline_state = pipeline_state;
    list->closed = false;

    command_list_reset_discovery_state(list);
    fc_list_begin(list);
    list->base.destroy = command_list_destroy;

    com_add_ref(&allocator->base);

    COM_METHOD(&list->base, 8, command_list_get_type);
    COM_METHOD(&list->base, 9, command_list_close);
    COM_METHOD(&list->base, 10, command_list_reset);
    COM_METHOD(&list->base, 31, command_list_set_predication);

    /* Standard methods using the console vtable mapping. */
    COM_METHOD(&list->base, 12, command_list_draw_instanced);
    COM_METHOD(&list->base, 13, command_list_draw_indexed_instanced);
    COM_METHOD(&list->base, 14, command_list_dispatch);
    COM_METHOD(&list->base, 21, command_list_rs_set_viewports);
    COM_METHOD(&list->base, 22, command_list_rs_set_scissor_rects);
    COM_METHOD(&list->base, 23, command_list_om_set_blend_factor);
    COM_METHOD(&list->base, 24, command_list_om_set_stencil_ref);
    COM_METHOD(&list->base, 33, command_list_set_compute_root_signature);
    COM_METHOD(&list->base, 35, command_list_set_compute_root_descriptor_table);
    COM_METHOD(&list->base, 36, command_list_set_graphics_root_descriptor_table);
    COM_METHOD(&list->base, 37, command_list_set_compute_root_32bit_constant);
    COM_METHOD(&list->base, 38, command_list_set_graphics_root_32bit_constant);
    COM_METHOD(&list->base, 39, command_list_set_compute_root_32bit_constants);
    COM_METHOD(&list->base, 40, command_list_set_graphics_root_32bit_constants);
    COM_METHOD(&list->base, 41, command_list_set_compute_root_constant_buffer_view);
    COM_METHOD(&list->base, 42, command_list_set_graphics_root_constant_buffer_view);
    COM_METHOD(&list->base, 43, command_list_set_compute_root_shader_resource_view);
    COM_METHOD(&list->base, 44, command_list_set_graphics_root_shader_resource_view);
    COM_METHOD(&list->base, 45, command_list_set_compute_root_unordered_access_view);
    COM_METHOD(&list->base, 46, command_list_set_graphics_root_unordered_access_view);
    COM_METHOD(&list->base, 47, command_list_ia_set_index_buffer);
    COM_METHOD(&list->base, 48, command_list_ia_set_vertex_buffers);
    COM_METHOD(&list->base, 50, command_list_om_set_render_targets);
    COM_METHOD(&list->base, 51, command_list_clear_depth_stencil_view);
    COM_METHOD(&list->base, 56, command_list_set_marker);
    COM_METHOD(&list->base, 57, command_list_begin_event);
    COM_METHOD(&list->base, 58, command_list_end_event);
    COM_METHOD(&list->base, 20, command_list_ia_set_primitive_topology);
    COM_METHOD(&list->base, 25, command_list_set_pipeline_state);
    COM_METHOD(&list->base, 34, command_list_set_graphics_root_signature);
    COM_METHOD(&list->base, 32, command_list_set_descriptor_heaps);
    COM_METHOD(&list->base, 52, command_list_clear_render_target_view);
    COM_METHOD(&list->base, 70, command_list_om_set_depth_bounds_x);
    COM_METHOD(&list->base, 71, command_list_write32_bottom_of_pipe_x);
    COM_METHOD(&list->base, 72, command_list_write64_bottom_of_pipe_x);
    COM_METHOD(&list->base, 74, command_list_wait64_x);
    COM_METHOD(&list->base, 75, command_list_slot_75);
    COM_METHOD(&list->base, 101, command_list_driver_hint_x);
    COM_METHOD(&list->base, 142, command_list_slot_142);
    COM_METHOD(&list->base, 126, command_list_rs_set_shading_rate);
    COM_METHOD(&list->base, 127, command_list_rs_set_shading_rate_image);
    COM_METHOD(&list->base, 129, command_list_dispatch_mesh);
    COM_METHOD(&list->base, 148, command_list_allocate_upload_memory);
    COM_METHOD(&list->base, 139, command_list_reset_x);
    COM_METHOD(&list->base, 146, command_list_barrier);

    // if (is_extended) {
    // }

    list_install_extra(list);
    *out = list;

    com_log_created(&list->base);

    return S_OK;
}

static void PE_MS_ABI list_copy_buffer(struct xbox_command_list *list,
                                       struct xbox_resource *dst,
                                       uint64_t doff,
                                       struct xbox_resource *src,
                                       uint64_t soff,
                                       uint64_t size)
{
    if (!dst || !src || dst->desc.dimension != 1 || src->desc.dimension != 1 ||
        doff > dst->desc.width || size > dst->desc.width - doff || soff > src->desc.width ||
        size > src->desc.width - soff || doff > UINT64_MAX - dst->gpu_address ||
        soff > UINT64_MAX - src->gpu_address) {
        log_err("CopyBufferRegion: unsupported or out of bounds");
        return;
    }
    if (size)
        command_list_record_memory_op(
            list,
            (struct deferred_gpu_write){.address = dst->gpu_address + doff,
                                        .source = src->gpu_address + soff,
                                        .size = size,
                                        .bulk_kind = 1});
}

static void PE_MS_ABI list_copy_resource(struct xbox_command_list *list,
                                         struct xbox_resource *dst,
                                         struct xbox_resource *src)
{
    if (dst && src && dst->desc.dimension == 3 && src->desc.dimension == 3) {
        fc_aux(list, "copy-texture-resource", NULL, 0, dst->gpu_address, src->gpu_address, 0);
        if (dst != src && !list_copy_texture_resource(list, dst, src))
            log_warn("CopyResource: unsupported texture pair");
        return;
    }
    if (!dst || !src || dst->desc.width != src->desc.width || dst->desc.dimension != 1 ||
        src->desc.dimension != 1) {
        log_warn("CopyResource: only equal-sized buffers supported");
        return;
    }
    list_copy_buffer(list, dst, 0, src, 0, src->desc.width);
}

int32_t PE_MS_ABI device_create_command_list_pc(struct xbox_device *device,
                                                uint32_t node,
                                                uint32_t type,
                                                struct xbox_command_allocator *allocator,
                                                void *pipeline,
                                                const uint8_t *iid,
                                                void **out)
{
    struct d3d12_command_list_desc_x desc = {.type = type, .reserved = {0, node, 0}};
    if (node > 1 || type == 0x10) {
        if (out)
            *out = NULL;
        PATCH_RETURN_ERROR(E_NOTIMPL); /* separate DMA vtable not implemented */
    }
    return device_create_command_list_x(device, &desc, allocator, pipeline, iid, out);
}
