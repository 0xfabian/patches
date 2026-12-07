#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/command_list.h"
#include "internal/debug/geometry.h"
#include "internal/debug/shader_dump.h"
#include "internal/memory.h"
#include "internal/pipeline.h"
#include "internal/translation/draw.h"
#include "internal/translation/resource.h"
#include "internal/translation/texture.h"
#include "internal/vulkan/command.h"
#include "internal/vulkan/image.h"
#include "internal/vulkan/memory.h"

static void native_skip(unsigned shader, const char *why)
{
    static atomic_uint counts[UI_CPU_SHADER_COUNT];
    if (shader >= UI_CPU_SHADER_COUNT)
        shader = 0;
    unsigned n = atomic_fetch_add_explicit(&counts[shader], 1, memory_order_relaxed) + 1;
    if (n <= 4 || !(n & (n - 1)))
        log_dbg("[native] unsupported draw shader=%u: %s (%u)", shader, why, n);
}

void command_list_record_guest_clear_color(struct xbox_command_list *l,
                                           uintptr_t handle,
                                           const float *c,
                                           uint32_t n,
                                           const struct d3d12_rect *rects)
{
    if (l->desc.type != 0 || (n && !rects))
        return;
    struct xbox_device *dev = (void *)l->base.parent;
    struct vulkan_image_backing *im = native_view_image(dev, handle, false);
    if (im) {
        struct vulkan_command_segment *r = command_list_get_vulkan_segment(l);
        if (r && !command_segment_clear_color(r, im, c, n, (const struct vulkan_rect *)rects))
            l->native_error = true;
        image_backing_release(im);
    }
}

void command_list_record_guest_clear_depth(struct xbox_command_list *l,
                                           uintptr_t handle,
                                           uint32_t flags,
                                           float depth,
                                           uint8_t stencil,
                                           uint32_t n,
                                           const struct d3d12_rect *rects)
{
    if (l->desc.type != 0 || (n && !rects))
        return;
    struct xbox_device *dev = (void *)l->base.parent;
    struct vulkan_image_backing *im = native_view_image(dev, handle, true);
    if (im) {
        struct vulkan_command_segment *r = command_list_get_vulkan_segment(l);
        if (r && !command_segment_clear_depth(
                     r, im, flags, depth, stencil, n, (const struct vulkan_rect *)rects))
            l->native_error = true;
        image_backing_release(im);
    }
}

static void native_unknown_shader(const struct xbox_command_list *l)
{
    const struct xbox_graphics_pipeline_state *p = ui_cpu_original_graphics(l->pipeline_state);
    if (!p || !p->parts[2].data || !p->parts[4].data)
        return;
    uint64_t ps = shader_blob_hash(p->parts[2].data, p->parts[2].size),
             vs = shader_blob_hash(p->parts[4].data, p->parts[4].size);
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static struct {
        uint64_t ps, vs;
    } seen[128];
    static unsigned used;
    pthread_mutex_lock(&lock);
    unsigned i;
    for (i = 0; i < used; i++)
        if (seen[i].ps == ps && seen[i].vs == vs)
            break;
    if (i == used && used < 128) {
        seen[used].ps = ps;
        seen[used++].vs = vs;
        log_dbg("[native-shader] untranslated PS=%016llx/%zu VS=%016llx/%zu topology=%u stride=%u "
                "RTVs=%u viewport=%gx%g",
                (unsigned long long)ps,
                p->parts[2].size,
                (unsigned long long)vs,
                p->parts[4].size,
                l->primitive_topology,
                l->graphics.vertex_buffers[0].stride_or_format,
                l->graphics.render_target_count,
                l->graphics.viewports[0].width,
                l->graphics.viewports[0].height);
    }
    pthread_mutex_unlock(&lock);
}

/* The Bink transfer curve is not yet fully recovered. This correction is
 * local to video pixels, before scene linearization, and preserves black
 * and white. 1.0 disables it. Larger values reduce midtone brightness. */
static float video_gamma = 1.0f;

static pthread_once_t video_gamma_once = PTHREAD_ONCE_INIT;

static void initialize_video_gamma(void)
{
    const char *value = getenv("LOADER_VIDEO_GAMMA");
    if (!value || !*value)
        return;
    char *end;
    float gamma = strtof(value, &end);
    if (*end || !isfinite(gamma) || gamma < 0.1f || gamma > 4.0f) {
        log_warn("[video] invalid LOADER_VIDEO_GAMMA; using 1.0");
        return;
    }
    video_gamma = gamma;
}

static float video_gamma_exponent(void)
{
    pthread_once(&video_gamma_once, initialize_video_gamma);
    return video_gamma;
}

void command_list_record_guest_draw(struct xbox_command_list *list,
                                    bool indexed,
                                    uint32_t count,
                                    uint32_t instances,
                                    uint32_t first,
                                    int32_t base,
                                    uint32_t first_instance)
{
    enum ui_cpu_shader_id shader = ui_cpu_identify(list->pipeline_state);
    const struct discovery_graphics_state *graphics = &list->graphics;
    const struct discovery_buffer_view *vertex_buffer = &graphics->vertex_buffers[0],
                                       *index_buffer = &graphics->index_buffer;
    const struct discovery_root_binding *binding = &graphics->graphics[0];
    struct xbox_device *device = (void *)list->base.parent;
    const char *failure_reason = "untranslated shader";
    struct vulkan_draw_parameters draw = {.mode = (unsigned)shader,
                                          .blend = ui_pipeline_blend(list->pipeline_state),
                                          .topology = list->primitive_topology,
                                          .stride = vertex_buffer->stride_or_format,
                                          .indexed = indexed,
                                          .count = count,
                                          .instances = instances,
                                          .first = first,
                                          .first_instance = first_instance,
                                          .base = base,
                                          .index_format = index_buffer->stride_or_format};
    if (!count || !instances || list->closed || list->desc.type != 0)
        return;
    if (!shader) {
        native_unknown_shader(list);
        goto out;
    }
    if (graphics->render_target_count > 1) {
        failure_reason = "multiple render targets not yet translated";
        goto out;
    }
    failure_reason = "render target or viewport";
    if (!graphics->render_target_count || !graphics->viewport_count)
        goto out;
    draw.target = native_view_image(device, graphics->render_targets[0], false);
    if (!draw.target)
        goto out;
    const struct discovery_viewport *vp = &graphics->viewports[0];
    if (!isfinite(vp->x) || !isfinite(vp->y) || !isfinite(vp->min_depth) ||
        !isfinite(vp->max_depth) || !isfinite(vp->width) || !isfinite(vp->height) ||
        vp->width < 1 || vp->height < 1 || vp->width > 16384 || vp->height > 16384)
        goto out;
    draw.viewport =
        (struct vulkan_viewport){vp->x, vp->y, vp->width, vp->height, vp->min_depth, vp->max_depth};
    draw.scissor = (struct vulkan_rect){
        0, 0, (int32_t)ceilf(vp->x + vp->width), (int32_t)ceilf(vp->y + vp->height)};
    if (graphics->scissor_count)
        memcpy(&draw.scissor, graphics->scissors, sizeof(draw.scissor));
    failure_reason = "unsupported topology or input layout";
    if (draw.topology == 17 && !indexed && count == 3) {
        draw.rect = true;
        draw.topology = 5;
    }
    if (draw.topology < 1 || draw.topology > 5)
        goto out;
    if (indexed) {
        unsigned b = index_buffer->stride_or_format == 57   ? 2
                     : index_buffer->stride_or_format == 42 ? 4
                                                            : 0;
        if (!graphics->has_index_buffer || !b || (uint64_t)first + count > index_buffer->size / b)
            goto out;
    }
    unsigned stride = 24;
    switch (shader) {
    case UI_CPU_VECTOR_BATCHED:
    case UI_CPU_VECTOR_SINGLE:
    case UI_CPU_VECTOR_MASKED_BATCHED:
    case UI_CPU_VECTOR_MASKED_SINGLE:
        stride = 16;
        break;
    case UI_CPU_TEXTURE_ALPHA:
    case UI_CPU_TEXTURE_MASKED:
        stride = 20;
        break;
    case UI_CPU_TEXTURE_RGBA:
    case UI_CPU_TEXTURE_DITHER:
    case UI_CPU_RGBA_MASKED:
    case UI_CPU_RGBA_MASKED_BATCHED:
        stride = 12;
        break;
    default:
        break;
    }
    if (shader != UI_CPU_STREAM_CLEAR &&
        (vertex_buffer->stride_or_format != stride || !vertex_buffer->size ||
         vertex_buffer->size > 64u * 1024u * 1024u ||
         (!indexed && (uint64_t)first + count > vertex_buffer->size / stride)))
        goto out;
    failure_reason = "native command recording";
    bool scene_ui = geometry_debug_mode() && shader != UI_CPU_BINK &&
                    shader != UI_CPU_STREAM_CLEAR && shader != UI_CPU_STREAM_CALIBRATION &&
                    (atomic_load_explicit(&draw.target->present_seen, memory_order_acquire) ||
                     (draw.target->desc.width >= 1280 && draw.target->desc.height >= 720));
    struct vulkan_command_segment *segment = command_list_get_ui_segment(list, draw.target, scene_ui);
    if (!segment)
        goto out;
    uint64_t table = binding->address;
    uint64_t constant_address;
    size_t constant_size;
    failure_reason = "guest vertex/index upload";
    if (shader == UI_CPU_STREAM_CLEAR) {
        uint32_t h[4];
        if (indexed || count != 3 || first || binding->kind != DISCOVERY_ROOT_SRV ||
            !native_guest_read(device, table, h, sizeof(h)) || (h[0] & 15) != 3 || (h[3] & 15) != 4)
            goto out;
        draw.position_stride = (h[0] >> 3) & 60;
        draw.position_offset = (h[0] >> 7) & 0x1fffffc;
        draw.color_offset = (h[3] >> 7) & 0x1fffffc;
        if (draw.position_stride < 12 || draw.position_offset > 65536 || draw.color_offset > 65536)
            goto out;
        size_t bytes = draw.position_offset + 2 * draw.position_stride + 12;
        if (bytes < draw.color_offset + 16)
            bytes = draw.color_offset + 16;
        draw.vb = command_segment_upload_guest(segment, device, native_guest_read, table, bytes);
        draw.constants = command_segment_upload(segment, 16);
        draw.blend = 2;
    } else {
        if (binding->kind != DISCOVERY_ROOT_TABLE || !table)
            goto out;
        draw.vb = command_segment_upload_guest(
            segment, device, native_guest_read, vertex_buffer->address, vertex_buffer->size);
        if (indexed)
            draw.ib = command_segment_upload_guest(
                segment, device, native_guest_read, index_buffer->address, index_buffer->size);
        failure_reason = "replacement shader bindings";
        switch (shader) {
        case UI_CPU_VECTOR_BATCHED:
        case UI_CPU_VECTOR_SINGLE:
            if (!native_cb_desc(device, table, 0, &constant_address, &constant_size))
                goto out;
            if (shader == UI_CPU_VECTOR_SINGLE)
                constant_size = 64;
            else {
                if (constant_size < 64)
                    goto out;
                if (constant_size > 16384)
                    constant_size = 16384;
            }
            draw.constants = command_segment_upload_guest(
                segment, device, native_guest_read, constant_address, constant_size);
            draw.cb_bytes = (unsigned)constant_size;
            break;
        case UI_CPU_TEXTURE_RGBA:
        case UI_CPU_TEXTURE_ALPHA:
        case UI_CPU_TEXTURE_DITHER: {
            unsigned constant_offset = shader == UI_CPU_TEXTURE_DITHER ? 64 : 32,
                     texture_offset = shader == UI_CPU_TEXTURE_DITHER ? 32 : 0;
            failure_reason = "textured UI constant descriptor";
            if (!native_cb_desc(device, table, constant_offset, &constant_address, &constant_size))
                goto out;
            constant_size = shader == UI_CPU_TEXTURE_ALPHA ? 64 : 96;
            draw.constants = command_segment_upload_guest(
                segment, device, native_guest_read, constant_address, constant_size);
            draw.cb_bytes = (unsigned)constant_size;
            failure_reason = "textured UI source SRV";
            draw.textures[0] = native_texture(segment, device, table, texture_offset, false);
            if (!draw.textures[0].image)
                goto out;
            break;
        }
        case UI_CPU_TEXTURE_MASKED:
            /* T# at +0x00 and +0x20, VS constant buffer at +0x40. */
            failure_reason = "masked texture constant descriptor";
            if (!native_cb_desc(device, table, 64, &constant_address, &constant_size))
                goto out;
            draw.constants = command_segment_upload_guest(
                segment, device, native_guest_read, constant_address, 96);
            draw.cb_bytes = 96;
            failure_reason = "masked texture source SRV (table+0x00)";
            draw.textures[0] = native_texture(segment, device, table, 0, false);
            if (!draw.textures[0].image)
                goto out;
            failure_reason = "masked texture mask SRV (table+0x20)";
            draw.textures[1] = native_texture(segment, device, table, 32, false);
            if (!draw.textures[1].image)
                goto out;
            break;
        case UI_CPU_VECTOR_MASKED_BATCHED:
            /* The vertex selector is an 8-bit index into six float4 rows.
             * Match the original shader's maximum 256-entry address range. */
            failure_reason = "masked vector constant descriptor (table+0x20)";
            if (!native_cb_desc(device, table, 32, &constant_address, &constant_size) ||
                constant_size < 96)
                goto out;
            if (constant_size > 256u * 96u)
                constant_size = 256u * 96u;
            draw.constants = command_segment_upload_guest(
                segment, device, native_guest_read, constant_address, constant_size);
            draw.cb_bytes = (unsigned)constant_size;
            failure_reason = "masked vector mask SRV (table+0x00)";
            draw.textures[0] = native_texture(segment, device, table, 0, false);
            if (!draw.textures[0].image)
                goto out;
            break;
        case UI_CPU_RGBA_MASKED:
        case UI_CPU_RGBA_MASKED_BATCHED:
        case UI_CPU_VECTOR_MASKED_SINGLE:
        case UI_CPU_ALPHA_MASKED_BATCHED:
        case UI_CPU_ALPHA_BATCHED: {
            bool rgba_masked = shader == UI_CPU_RGBA_MASKED ||
                               shader == UI_CPU_RGBA_MASKED_BATCHED;
            bool vector_single = shader == UI_CPU_VECTOR_MASKED_SINGLE;
            bool alpha_masked = shader == UI_CPU_ALPHA_MASKED_BATCHED;
            bool batched = shader == UI_CPU_RGBA_MASKED_BATCHED ||
                           shader == UI_CPU_ALPHA_MASKED_BATCHED ||
                           shader == UI_CPU_ALPHA_BATCHED;
            bool two_textures = rgba_masked || alpha_masked;
            size_t record_size = rgba_masked ? 128 : shader == UI_CPU_ALPHA_BATCHED ? 64
                                                                                    : 96;
            unsigned constant_offset = two_textures ? 64 : 32;
            failure_reason = "settings UI constant descriptor";
            if (!native_cb_desc(device, table, constant_offset,
                                &constant_address, &constant_size))
                goto out;
            if (batched) {
                if (constant_size < record_size)
                    goto out;
                if (constant_size > record_size * 256)
                    constant_size = record_size * 256;
            } else {
                constant_size = record_size;
            }
            draw.constants = command_segment_upload_guest(
                segment, device, native_guest_read, constant_address, constant_size);
            draw.cb_bytes = (unsigned)constant_size;
            failure_reason = vector_single ? "settings vector mask SRV" : "settings UI source SRV";
            draw.textures[0] = native_texture(segment, device, table, 0, false);
            if (!draw.textures[0].image)
                goto out;
            if (two_textures) {
                failure_reason = "settings UI mask SRV";
                draw.textures[1] = native_texture(segment, device, table, 32, false);
                if (!draw.textures[1].image)
                    goto out;
            }
            break;
        }
        case UI_CPU_TINT:
            draw.constants = command_segment_upload(segment, 16);
            if (!draw.constants.va ||
                !native_cb_part(segment, device, table, 0, 32, draw.constants.cpu, 16, false))
                goto out;
            break;
        case UI_CPU_TEXTURE_MODULATE:
        case UI_CPU_TEXTURE_SRGB:
        case UI_CPU_BINK: {
            bool video = shader == UI_CPU_BINK;
            unsigned view_offset = video ? 160 : 64;
            if (video) {
                const char *linearize = getenv("LOADER_VIDEO_LINEARIZE");
                draw.video_linearize = !linearize || strcmp(linearize, "0") != 0;
                draw.video_gamma = video_gamma_exponent();
                static atomic_bool logged;
                if (!atomic_exchange(&logged, true))
                    log_info("[video] gamma exponent=%.3f, linearize=%d",
                             draw.video_gamma,
                             draw.video_linearize);
            }
            if (video) { /* Locate the table used by the three known Bink planes. */
                bool found = false;
                for (unsigned i = 0; i < DISCOVERY_ROOT_SLOTS; i++)
                    if (graphics->graphics[i].kind == DISCOVERY_ROOT_TABLE) {
                        uint32_t td[32];
                        uint64_t a = graphics->graphics[i].address;
                        if (native_guest_read(device, a, td, sizeof(td)) &&
                            ((td[9] >> 20) & 511) == 1 && ((td[17] >> 20) & 511) == 1 &&
                            ((td[25] >> 20) & 511) == 1 && (td[11] >> 28) == 9 &&
                            (td[19] >> 28) == 9 && (td[27] >> 28) == 9) {
                            table = a;
                            found = true;
                            break;
                        }
                    }
                if (!found)
                    goto out;
            }
            failure_reason = "replacement transform upload";
            draw.constants = command_segment_upload(segment, 256);
            if (!draw.constants.va)
                goto out;
            failure_reason = "replacement object transform CB";
            if (!native_cb_part(segment, device, table, 0, 0, draw.constants.cpu, 64, true))
                goto out;
            failure_reason = "replacement view transform CB";
            if (!native_cb_part(segment,
                                device,
                                table,
                                view_offset,
                                0x160,
                                (char *)draw.constants.cpu + 64,
                                64,
                                false))
                goto out;
            failure_reason = "replacement video bindings";
            if (video) {
                if (!native_cb_part(segment,
                                    device,
                                    table,
                                    192,
                                    0,
                                    (char *)draw.constants.cpu + 128,
                                    64,
                                    false) ||
                    !native_cb_part(segment,
                                    device,
                                    table,
                                    192,
                                    0x60,
                                    (char *)draw.constants.cpu + 224,
                                    16,
                                    false) ||
                    !native_cb_part(segment,
                                    device,
                                    table,
                                    192,
                                    0x80,
                                    (char *)draw.constants.cpu + 240,
                                    4,
                                    false))
                    goto out;
                draw.textures[0] = native_texture(segment, device, table, 64, true);
                draw.textures[1] = native_texture(segment, device, table, 96, true);
                draw.textures[2] = native_texture(segment, device, table, 32, true);
                if (!draw.textures[0].image || !draw.textures[1].image || !draw.textures[2].image)
                    goto out;
            } else {
                failure_reason = "replacement compositing source SRV (table+0x20)";
                draw.textures[0] = native_texture(segment, device, table, 32, false);
                if (!draw.textures[0].image)
                    goto out;
            }
            break;
        }
        case UI_CPU_STREAM_CALIBRATION:
            draw.constants = command_segment_upload(segment, 16);
            if (!draw.constants.va ||
                !native_cb_part(segment, device, table, 64, 0x30, draw.constants.cpu, 16, false))
                goto out;
            draw.textures[0] = native_texture(segment, device, table, 0, false);
            draw.textures[1] = native_texture(segment, device, table, 32, false);
            if (!draw.textures[0].image || !draw.textures[1].image)
                goto out;
            draw.blend = 2;
            break;
        default:
            goto out;
        }
    }
    failure_reason = "native GPU draw";
    if (!draw.vb.va || !draw.constants.va || (indexed && !draw.ib.va) ||
        !vulkan_record_draw(segment, &draw))
        goto out;
    if (scene_ui)
        segment->scene_target = draw.target;
    failure_reason = NULL;
    static atomic_uint draws;
    unsigned n = atomic_fetch_add(&draws, 1) + 1;
    if (n <= 8 || !(n & (n - 1)))
        log_dbg("[native] recorded guest draw shader=%u indexed=%d count=%u (%u total)",
                shader,
                indexed,
                count,
                n);
out:
    if (failure_reason)
        native_skip(shader, failure_reason);
    image_backing_release(draw.target);
    image_backing_release(draw.depth);
    for (unsigned i = 0; i < 3; i++)
        image_backing_release(draw.textures[i].image);
}
