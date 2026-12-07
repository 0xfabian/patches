#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/debug/hud.h"
#include "internal/vulkan/command.h"
#include "internal/vulkan/device.h"
#include "internal/vulkan/memory.h"
#include "debug_hud.h"

/* Recording statistics are sampled across host presents, not guest frame IDs. */
static atomic_uint_fast64_t hud_mesh_calls;

static atomic_uint_fast64_t hud_indirect_calls;

static atomic_uint_fast64_t hud_candidates;

static atomic_uint_fast64_t hud_rejected;

static atomic_uint_fast64_t hud_indirect_recorded;

static _Atomic(const char *) hud_last_reject;

static const char *const hud_reject_names[HUD_R_COUNT] = {
    "descriptor layout", "topology header", "camera parameters", "model matrix",
    "camera/matrix validation", "topology read/decode", "topology allocation",
    "position header unreadable", "unsupported position format", "unsupported position axis",
    "position layout invalid", "position stream unreadable", "position decode/allocation",
    "no nondegenerate triangles", "debug target allocation", "command segment/upload allocation",
    "native debug draw"};

static atomic_uint_fast64_t hud_reasons[HUD_R_COUNT];

static atomic_uint_fast64_t hud_filters[HUD_F_COUNT];

static atomic_uint_fast64_t hud_passes[2][HUD_PASS_COUNT];

static atomic_uint_fast64_t hud_formats[HUD_FORMAT_COUNT];

static atomic_uint_fast64_t hud_bad_formats[HUD_FORMAT_COUNT];

static unsigned hud_pass_index(unsigned rt, bool depth, unsigned view)
{
    return ((rt > 8 ? 8 : rt) * 2u + (unsigned)depth) * 4u + view;
}

static struct hud_sample hud_previous;

/* All following presentation statistics are protected by present_lock. */
static uint64_t hud_rate_start;

static uint64_t hud_rate_frames;

static uint64_t hud_previous_present;

static double hud_fps;

static double hud_ms;

uint64_t hud_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

void hud_present_completed(uint64_t now)
{
    if (!now)
        return;
    if (hud_previous_present && now > hud_previous_present)
        hud_ms = (double)(now - hud_previous_present) / 1e6;
    hud_previous_present = now;
    if (!hud_rate_start) {
        hud_rate_start = now;
        return;
    }
    ++hud_rate_frames;
    uint64_t elapsed = now - hud_rate_start;
    if (elapsed >= UINT64_C(500000000)) {
        hud_fps = (double)hud_rate_frames * 1e9 / (double)elapsed;
        hud_rate_frames = 0;
        hud_rate_start = now;
    }
}

struct hud_sample hud_read_sample(void)
{
    struct hud_sample sample = {
        .mesh = atomic_load_explicit(&hud_mesh_calls, memory_order_relaxed),
        .indirect = atomic_load_explicit(&hud_indirect_calls, memory_order_relaxed),
        .candidates = atomic_load_explicit(&hud_candidates, memory_order_relaxed),
        .rejected = atomic_load_explicit(&hud_rejected, memory_order_relaxed),
        .indirect_recorded = atomic_load_explicit(&hud_indirect_recorded, memory_order_relaxed)};
    for (unsigned i = 0; i < HUD_R_COUNT; ++i)
        sample.reasons[i] = atomic_load_explicit(&hud_reasons[i], memory_order_relaxed);
    for (unsigned i = 0; i < HUD_F_COUNT; ++i)
        sample.filters[i] = atomic_load_explicit(&hud_filters[i], memory_order_relaxed);
    for (unsigned i = 0; i < HUD_PASS_COUNT; ++i)
        for (unsigned j = 0; j < 2; ++j)
            sample.passes[j][i] = atomic_load_explicit(&hud_passes[j][i], memory_order_relaxed);
    for (unsigned i = 0; i < HUD_FORMAT_COUNT; ++i) {
        sample.formats[i] = atomic_load_explicit(&hud_formats[i], memory_order_relaxed);
        sample.bad_formats[i] = atomic_load_explicit(&hud_bad_formats[i], memory_order_relaxed);
    }
    return sample;
}

/* Draw in the existing swapchain rendering scope after the fullscreen blit.
 * Mode 1 reads float3/rgba8/float2 vertices and multiplies color by cb(0).
 * It already exists in the shipped replacement shaders. */
void debug_hud_record(struct vulkan_command_segment *segment,
                      struct vulkan_image_backing *target, unsigned mode,
                      bool debug_shown, bool integrated, uint64_t draws,
                      uint64_t triangles, const struct hud_sample *sample)
{
    if (!(window_debug_hud ? window_debug_hud() : debug_hud_initial))
        return;
    static const char *const names[] = {"ORIGINAL", "SOLID", "WIREFRAME", "DEPTH", "NORMALS", "AXIS COLORS"};
    char title[80], rate[80], calls[80], matched[80], submitted[80], status[80], reject[80], indirect[80];
    snprintf(title, sizeof(title), "MODE %u: %s  %s / %s", mode,
             mode < 6 ? names[mode] : "UNKNOWN",
             window_debug_mode ? "F6: NEXT" : "F6: UNAVAILABLE",
             window_debug_hud ? "F7: HUD" : "F7: UNAVAILABLE");
    if (hud_fps > 0.0)
        snprintf(rate, sizeof(rate), "PRESENT FPS: %.1f  FRAME: %.1f MS", hud_fps, hud_ms);
    else
        snprintf(rate, sizeof(rate), "PRESENT FPS: --  FRAME: -- MS");
    snprintf(calls, sizeof(calls), "MESH CALLS: %llu  INDIRECT: %llu",
             (unsigned long long)(sample->mesh - hud_previous.mesh),
             (unsigned long long)(sample->indirect - hud_previous.indirect));
    snprintf(matched, sizeof(matched), "CANDIDATES: %llu  REJECTED: %llu",
             (unsigned long long)(sample->candidates - hud_previous.candidates),
             (unsigned long long)(sample->rejected - hud_previous.rejected));
    snprintf(submitted, sizeof(submitted), "DRAW CALLS: %llu  TRIANGLES: %llu",
             (unsigned long long)draws, (unsigned long long)triangles);
    snprintf(status, sizeof(status), "%s", !mode ? "SHOWING: ORIGINAL (DEBUG OFF)" : integrated ? "SHOWING: ORDERED SCENE + GAME UI"
                                                                                 : debug_shown  ? "SHOWING: GEOMETRY FALLBACK (UI TARGET NOT RESOLVED)"
                                                                                                : "SHOWING: ORIGINAL (NO SUBMITTED GEOMETRY)");
    const char *reason = atomic_load_explicit(&hud_last_reject, memory_order_relaxed);
    snprintf(reject, sizeof(reject), "LAST REJECT: %s", reason ? reason : "NONE");
    snprintf(indirect, sizeof(indirect), "UNCULLED INDIRECT RECORDED: %llu",
             (unsigned long long)(sample->indirect_recorded - hud_previous.indirect_recorded));
    /* Display all rejection categories compactly, plus the most common
     * unsupported formats and offscreen pass buckets. No extra guest reads. */
    char counts[5][96], filter[96], format[96], bad[96], pass[4][96];
    uint64_t r[HUD_R_COUNT], f[HUD_F_COUNT];
    for (unsigned i = 0; i < HUD_R_COUNT; ++i)
        r[i] = sample->reasons[i] - hud_previous.reasons[i];
    for (unsigned i = 0; i < HUD_F_COUNT; ++i)
        f[i] = sample->filters[i] - hud_previous.filters[i];
#define HUD_N(v) ((unsigned long long)(v))
    snprintf(counts[0], sizeof(counts[0]), "REJ LAYOUT:%llu TOPO HDR:%llu PARAM:%llu MODEL:%llu",
             HUD_N(r[HUD_R_LAYOUT]), HUD_N(r[HUD_R_TOPOLOGY_HEADER]), HUD_N(r[HUD_R_PARAMS]), HUD_N(r[HUD_R_MODEL]));
    snprintf(counts[1], sizeof(counts[1]), "REJ CAMERA:%llu TOPO DATA:%llu ALLOC:%llu",
             HUD_N(r[HUD_R_CAMERA]), HUD_N(r[HUD_R_TOPOLOGY_DATA]), HUD_N(r[HUD_R_TOPOLOGY_ALLOC]));
    snprintf(counts[2], sizeof(counts[2]), "REJ HDR READ:%llu FORMAT/AXIS:%llu POS LAYOUT:%llu",
             HUD_N(r[HUD_R_HEADER_READ]), HUD_N(r[HUD_R_FORMAT] + r[HUD_R_AXIS]), HUD_N(r[HUD_R_POSITION_LAYOUT]));
    snprintf(counts[3], sizeof(counts[3]), "REJ POS READ:%llu DECODE:%llu DEGENERATE:%llu",
             HUD_N(r[HUD_R_POSITION_READ]), HUD_N(r[HUD_R_POSITION_DECODE]), HUD_N(r[HUD_R_DEGENERATE]));
    snprintf(counts[4], sizeof(counts[4]), "REJ TARGET:%llu UPLOAD:%llu DRAW:%llu",
             HUD_N(r[HUD_R_TARGET]), HUD_N(r[HUD_R_UPLOAD]), HUD_N(r[HUD_R_DRAW]));
    snprintf(filter, sizeof(filter), "SKIP PASS:%llu VIEW:%llu ROOT:%llu GROUP:%llu STATE:%llu IND:%llu",
             HUD_N(f[HUD_F_PASS]), HUD_N(f[HUD_F_VIEW]), HUD_N(f[HUD_F_ROOT]),
             HUD_N(f[HUD_F_GROUPS]), HUD_N(f[HUD_F_STATE]), HUD_N(f[HUD_F_INDIRECT]));
    uint64_t seen = 0, top[3] = {0};
    unsigned ids[3] = {0};
    for (unsigned i = 0; i < HUD_FORMAT_COUNT; ++i) {
        seen += sample->formats[i] - hud_previous.formats[i];
        uint64_t hits = sample->bad_formats[i] - hud_previous.bad_formats[i];
        for (unsigned j = 0; j < 3; ++j)
            if (hits > top[j]) {
                for (unsigned k = 2; k > j; --k) {
                    top[k] = top[k - 1];
                    ids[k] = ids[k - 1];
                }
                top[j] = hits;
                ids[j] = i;
                break;
            }
    }
    snprintf(format, sizeof(format), "POS HDR:%llu  0X42:%llu  0X63:%llu", HUD_N(seen),
             HUD_N(sample->formats[0x42] - hud_previous.formats[0x42]),
             HUD_N(sample->formats[0x63] - hud_previous.formats[0x63]));
    size_t used = (size_t)snprintf(bad, sizeof(bad), "TOP UNSUPPORTED FORMATS:");
    for (unsigned i = 0; i < 3 && top[i] && used < sizeof(bad); ++i)
        used += (size_t)snprintf(bad + used, sizeof(bad) - used, " %03X:%llu", ids[i], HUD_N(top[i]));
    if (!top[0])
        snprintf(bad, sizeof(bad), "TOP UNSUPPORTED FORMATS: NONE");
    const unsigned main_pass = hud_pass_index(6, true, 0), body_pass = hud_pass_index(5, false, 1);
    unsigned chosen[4] = {main_pass, body_pass, HUD_PASS_COUNT, HUD_PASS_COUNT};
    uint64_t best[2] = {0};
    for (unsigned i = 0; i < HUD_PASS_COUNT; ++i) {
        if (i == main_pass || i == body_pass)
            continue;
        uint64_t hits = sample->passes[0][i] - hud_previous.passes[0][i] +
                        sample->passes[1][i] - hud_previous.passes[1][i];
        if (hits > best[0]) {
            best[1] = best[0];
            chosen[3] = chosen[2];
            best[0] = hits;
            chosen[2] = i;
        } else if (hits > best[1]) {
            best[1] = hits;
            chosen[3] = i;
        }
    }
    static const char *const views[] = {"2560X1440", "2048X2048", "OTHER VIEW", "NO VIEW"};
    for (unsigned i = 0; i < 4; ++i) {
        unsigned k = chosen[i];
        if (k == HUD_PASS_COUNT) {
            snprintf(pass[i], sizeof(pass[i]), "OTHER PASS: NONE");
            continue;
        }
        snprintf(pass[i], sizeof(pass[i]), "PASS %uRT D%u %s: DIRECT %llu IND %llu", k / 8, (k / 4) % 2, views[k % 4],
                 HUD_N(sample->passes[0][k] - hud_previous.passes[0][k]),
                 HUD_N(sample->passes[1][k] - hud_previous.passes[1][k]));
    }
#undef HUD_N
    const char *lines[] = {title, rate, calls, matched, submitted, indirect, status, reject,
                           counts[0], counts[1], counts[2], counts[3], counts[4], filter, format, bad,
                           pass[0], pass[1], pass[2], pass[3]};
    uint32_t w = target->desc.width, h = target->desc.height;
    size_t n = debug_hud_build(NULL, 0, w, h, lines, sizeof(lines) / sizeof(lines[0]));
    if (!n || n > UINT32_MAX || n > SIZE_MAX / sizeof(struct debug_hud_vertex))
        return;
    struct vulkan_upload_slice vb = command_segment_upload(segment, n * sizeof(struct debug_hud_vertex));
    struct vulkan_upload_slice cb = command_segment_upload(segment, 16);
    if (!vb.va || !cb.va)
        return;
    if (debug_hud_build(vb.cpu, n, w, h, lines, sizeof(lines) / sizeof(lines[0])) != n)
        return;
    const float white[4] = {1, 1, 1, 1};
    memcpy(cb.cpu, white, sizeof(white));
    struct vulkan_draw_parameters draw = {
        .target = target, .vb = vb, .constants = cb, .mode = 1, .blend = 0, .topology = 4, .stride = sizeof(struct debug_hud_vertex), .cb_bytes = 16, .count = (unsigned)n, .instances = 1, .viewport = {0, 0, (float)w, (float)h, 0, 1}, .scissor = {0, 0, (int32_t)w, (int32_t)h}};
    /* Best effort only: an unavailable HUD never suppresses presentation. */
    (void)vulkan_record_draw(segment, &draw);
}

void hud_record_mesh_pass(const struct xbox_command_list *list, bool indirect)
{
    const struct discovery_graphics_state *g = &list->graphics;
    unsigned view = 3;
    if (g->viewport_count) {
        const struct discovery_viewport *v = &g->viewports[0];
        view = v->width == 2560.0f && v->height == 1440.0f ? 0 : v->width == 2048.0f && v->height == 2048.0f ? 1
                                                                                                             : 2;
    }
    unsigned i = hud_pass_index(g->render_target_count, g->depth_target != 0, view);
    atomic_fetch_add_explicit(&hud_passes[indirect ? 1 : 0][i], 1, memory_order_relaxed);
}

void hud_record_rejection(enum hud_reject_kind kind)
{
    const char *reason = hud_reject_names[kind];
    atomic_fetch_add_explicit(&hud_reasons[kind], 1, memory_order_relaxed);
    atomic_store_explicit(&hud_last_reject, reason, memory_order_relaxed);
    uint64_t n = atomic_fetch_add_explicit(&hud_rejected, 1, memory_order_relaxed) + 1;
    if (n <= 12 || !(n & (n - 1)))
        log_dbg("[geometry] skipped mesh: %s (%llu)", reason, (unsigned long long)n);
}

void hud_record_mesh_call(bool indirect)
{
    if (indirect)
        atomic_fetch_add_explicit(&hud_indirect_calls, 1, memory_order_relaxed);
    else
        atomic_fetch_add_explicit(&hud_mesh_calls, 1, memory_order_relaxed);
}

void hud_record_filter(enum hud_filter_kind filter)
{
    atomic_fetch_add_explicit(&hud_filters[filter], 1, memory_order_relaxed);
}

void hud_record_candidate(void)
{
    atomic_fetch_add_explicit(&hud_candidates, 1, memory_order_relaxed);
}

void hud_record_format(unsigned format, bool rejected)
{
    if (rejected)
        atomic_fetch_add_explicit(&hud_bad_formats[format], 1, memory_order_relaxed);
    else
        atomic_fetch_add_explicit(&hud_formats[format], 1, memory_order_relaxed);
}

void hud_record_indirect_draw(void)
{
    atomic_fetch_add_explicit(&hud_indirect_recorded, 1, memory_order_relaxed);
}

void hud_commit_sample(const struct hud_sample *sample)
{
    hud_previous = *sample;
}
