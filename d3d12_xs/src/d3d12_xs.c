#define _GNU_SOURCE

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <sys/uio.h>
#include <pthread.h>
#include <math.h>
#include <vulkan/vulkan.h>
#include <limits.h>
#include <dlfcn.h>
#include "replacement_shaders.h"
#include "rage_mesh_debug.h"
#include "debug_hud.h"

/* All interfaces here are host ABI. Guest VAs are NEVER native GPU VAs. */
struct xbox_command_queue;
struct vulkan_command_segment;
struct vulkan_image_backing;
struct skin_action;
struct upload_page;
struct skin_page_ref {
    struct skin_page_ref *next;
    struct upload_page *page;
};
struct xbox_device;
static bool skin_prepare_segment(struct vulkan_command_segment *);
static void skin_release_segment(struct vulkan_command_segment *);
static void skin_forget_device(struct xbox_device *);
static void geo_clear_cache(void);
/* va is an opaque nonzero token for a mapped upload slice, not a GPU VA. */
struct vulkan_upload_slice {
    uint64_t va;
    uint32_t size;
    void *cpu;
};
struct vulkan_rect {
    int32_t left, top, right, bottom;
};
struct vulkan_viewport {
    float x, y, w, h, minz, maxz;
};
struct vulkan_image_desc {
    uint64_t address;
    uint32_t width, height, format, flags;
    uint16_t levels, layers;
    uint32_t samples;
    bool mutable_views;
};
typedef bool (*guest_memory_read_fn)(void *, uint64_t, void *, size_t);
/* Native instance is shared across queues. WSI extension list from SDL. */
static bool vulkan_initialize(void);
static void queue_destroy_vulkan_state(struct xbox_command_queue *);
static bool queue_wait_vulkan(struct xbox_command_queue *);
/* Each segment owns its VkCommandPool and VkCommandBuffer until its fence signals. */
static struct vulkan_command_segment *command_segment_create(unsigned type);
static void command_segment_retain(struct vulkan_command_segment *);
static void command_segment_release(struct vulkan_command_segment *);
static bool command_segment_close(struct vulkan_command_segment *);
static bool queue_submit_segment(struct xbox_command_queue *, struct vulkan_command_segment *);
static struct vulkan_upload_slice command_segment_upload(struct vulkan_command_segment *, size_t);
static struct vulkan_upload_slice command_segment_upload_guest(
    struct vulkan_command_segment *, void *, guest_memory_read_fn, uint64_t, size_t);
static bool command_segment_defer_read(
    struct vulkan_command_segment *, void *, guest_memory_read_fn, uint64_t, void *, size_t);
static struct vulkan_image_backing *image_backing_create(const struct vulkan_image_desc *);
static void image_backing_retain(struct vulkan_image_backing *);
static void image_backing_release(struct vulkan_image_backing *);
/* Returns persistent texture version; guest DXGI format maps to VkFormat (including BC). */
static struct vulkan_image_backing *command_segment_texture(struct vulkan_command_segment *,
                                                            const struct vulkan_image_desc *,
                                                            const void *,
                                                            size_t,
                                                            size_t);
static struct vulkan_image_backing *
command_segment_dynamic_texture(struct vulkan_command_segment *,
                                const struct vulkan_image_desc *,
                                void *,
                                guest_memory_read_fn,
                                uint64_t,
                                size_t);
/* Texture selector mapping in D3D12 encoding (0x1688 = identity). */
struct vulkan_sampled_image {
    struct vulkan_image_backing *image;
    unsigned mapping;
    unsigned view_format; /* DXGI; zero means use the backing format. */
    unsigned first_mip;
    unsigned mip_count; /* Zero retains the existing single-level UI view. */
};

/* Temporary draw bindings, consumed immediately by vkCmdDraw*. Never queued as frame data. */
struct vulkan_draw_parameters {
    struct vulkan_image_backing *target;
    struct vulkan_image_backing *depth;
    struct vulkan_sampled_image textures[3];
    struct vulkan_upload_slice vb, ib, constants, indirect;
    struct vulkan_viewport viewport;
    struct vulkan_rect scissor;
    unsigned mode, blend, topology, stride, cb_bytes;
    unsigned count, instances, first, first_instance, index_format;
    int32_t base;
    bool indexed, rect;
    bool video_linearize; /* encoded video -> linear scene; replacement mode 9 */
    float video_gamma;
    unsigned position_offset, position_stride, color_offset;
};
static bool vulkan_record_draw(struct vulkan_command_segment *,
                               const struct vulkan_draw_parameters *);
static bool command_segment_clear_color(struct vulkan_command_segment *,
                                        struct vulkan_image_backing *,
                                        const float[4],
                                        unsigned,
                                        const struct vulkan_rect *);
static bool command_segment_clear_depth(struct vulkan_command_segment *,
                                        struct vulkan_image_backing *,
                                        unsigned,
                                        float,
                                        uint8_t,
                                        unsigned,
                                        const struct vulkan_rect *);
static bool command_segment_copy_image(struct vulkan_command_segment *,
                                       struct vulkan_image_backing *,
                                       struct vulkan_image_backing *);
static bool queue_present_vulkan(struct xbox_command_queue *, struct vulkan_image_backing *);

#include <iat_patch.h>
#include "hresult.h"
#include <host.h>
#include <log.h>
#include "patch_diagnostics.h"

#define COM_SLOT_COUNT 512
#define SENTINEL_STRIDE 8
#define SENTINEL_SIZE (COM_SLOT_COUNT * SENTINEL_STRIDE)

_Static_assert(sizeof(uintptr_t) == SENTINEL_STRIDE, "x86-64 guest required");

/* GUIDs use the Windows in-memory byte order. */
static const uint8_t unknown_iid[16] = {[8] = 0xc0, [15] = 0x46};
static const uint8_t object_iid[16] = {
    0x8f,
    0xc2,
    0xfe,
    0xc4,
    0x66,
    0x79,
    0x95,
    0x4e,
    0x9f,
    0x94,
    0xf4,
    0x31,
    0xcb,
    0x56,
    0xc3,
    0xb8,
};
static const uint8_t child_iid[16] = {
    0x4b,
    0xb9,
    0x5d,
    0x90,
    0x0c,
    0xa0,
    0x40,
    0x41,
    0x9d,
    0xf5,
    0x2b,
    0x64,
    0xca,
    0x9e,
    0xa3,
    0x57,
};
static const uint8_t pageable_iid[16] = {
    0xfb,
    0x58,
    0xee,
    0x63,
    0x68,
    0x12,
    0x35,
    0x48,
    0x86,
    0xda,
    0xf0,
    0x08,
    0xce,
    0x62,
    0xf0,
    0xd6,
};
static const uint8_t device_base_iid[16] = {
    0xf1,
    0x19,
    0x98,
    0x18,
    0xb6,
    0x1d,
    0x57,
    0x4b,
    0xbe,
    0x54,
    0x18,
    0x21,
    0x33,
    0x9b,
    0x85,
    0xf7,
};
static const uint8_t device_iid[16] = {
    0x44,
    0xc3,
    0x05,
    0x54,
    0x57,
    0xd4,
    0x4e,
    0x44,
    0xb4,
    0xdd,
    0x23,
    0x66,
    0xe4,
    0x5a,
    0xee,
    0x39,
};
static const uint8_t queue_iid[16] = {
    0xa6,
    0x70,
    0xc8,
    0x0e,
    0x7e,
    0x5d,
    0x22,
    0x4c,
    0x8c,
    0xfc,
    0x5b,
    0xaa,
    0xe0,
    0x76,
    0x16,
    0xed,
};
static const uint8_t fence_iid[16] = {
    0xcf,
    0x3d,
    0x75,
    0x0a,
    0xd8,
    0xc4,
    0x91,
    0x4b,
    0xad,
    0xf6,
    0xbe,
    0x5a,
    0x60,
    0xd9,
    0x5a,
    0x76,
};
static const uint8_t allocator_iid[16] = {
    0xe4,
    0xde,
    0x02,
    0x61,
    0x59,
    0xaf,
    0x09,
    0x4b,
    0xb9,
    0x99,
    0xb4,
    0x4d,
    0x73,
    0xf0,
    0x9b,
    0x24,
};

static bool iid_equal(const void *a, const void *b)
{
    return a != NULL && b != NULL && memcmp(a, b, 16) == 0;
}

static void log_iid(const char *name, const uint8_t *iid)
{
    log_info("%s: IID="
             "%02x%02x%02x%02x-"
             "%02x%02x-%02x%02x-"
             "%02x%02x-"
             "%02x%02x%02x%02x%02x%02x",
             name,
             iid[3],
             iid[2],
             iid[1],
             iid[0],
             iid[5],
             iid[4],
             iid[7],
             iid[6],
             iid[8],
             iid[9],
             iid[10],
             iid[11],
             iid[12],
             iid[13],
             iid[14],
             iid[15]);
}

/* Common guest-facing COM prefix. All objects are allocated in the child. */
struct com_object {
    uintptr_t *methods;

    uint8_t guest_reserved[0x600 - sizeof(uintptr_t *)];

    atomic_uint refs;
    uint8_t iid[16];
    void *sentinels;
    size_t mapping_size;
    const char *name;
    struct com_object *parent;
    bool pageable;
    void (*destroy)(struct com_object *object);
    atomic_uint fallback_hits[COM_SLOT_COUNT];
    size_t debug_object_mapping_size; /* nonzero only for isolated diagnostic objects */
    uintptr_t *debug_expected_methods;
};

_Static_assert(offsetof(struct com_object, refs) == 0x600, "Host metadata overlaps guest object");

struct xbox_page_pool {
    uint64_t address;
    uint32_t page_count;
};

struct xbox_device {
    struct com_object base;
    struct xbox_page_pool page_pool;
    _Atomic uint32_t debug_flags;
    struct xbox_page_mapping *mappings;
    size_t mapping_count;
    size_t mapping_capacity;
    struct vulkan_device_context *vulkan;
    pthread_mutex_t resource_lock;
    struct xbox_resource *resources;
    pthread_mutex_t frame_lock;
    uint64_t frame_interval_ns;
    uint64_t next_frame_origin_ns;
    uint64_t frame_wait_count;
};

_Static_assert(offsetof(struct com_object, methods) == 0, "COM vtable offset");
_Static_assert(offsetof(struct xbox_device, base) == 0, "COM base offset");

/* Discovery fallback: opt-in for unknown ABI. Returns integer zero only;
 * no output parameters or floating/aggregate return values are synthesized. */
static bool com_permissive(void)
{
    const char *v = getenv("LOADER_D3D12_PERMISSIVE");
    if (!v)
        v = getenv("LOADER_D3D12_LIST_PERMISSIVE");
    return v && strcmp(v, "1") == 0;
}

#define COM_STUB(n)                                                                            \
    static uintptr_t PE_MS_ABI com_stub_##n(struct com_object *object)                         \
    {                                                                                          \
        unsigned count =                                                                       \
            atomic_fetch_add_explicit(&object->fallback_hits[n], 1, memory_order_relaxed) + 1; \
        if (count <= 4 || (count && !(count & (count - 1))))                                   \
            log_warn("D3D12 unsupported COM: interface=%s slot=%u offset=0x%x caller=%p "      \
                     "object=%p hits=%u; skipped",                                             \
                     object->name,                                                             \
                     (unsigned)n,                                                              \
                     (unsigned)(n * SENTINEL_STRIDE),                                          \
                     __builtin_return_address(0),                                              \
                     (void *)object,                                                           \
                     count);                                                                   \
        return 0;                                                                              \
    }
COM_STUB(0)
COM_STUB(1)
COM_STUB(2)
COM_STUB(3)
COM_STUB(4) COM_STUB(5) COM_STUB(6) COM_STUB(7) COM_STUB(8) COM_STUB(
    9) COM_STUB(10) COM_STUB(11) COM_STUB(12) COM_STUB(13) COM_STUB(14) COM_STUB(15) COM_STUB(16)
    COM_STUB(17) COM_STUB(18) COM_STUB(19) COM_STUB(20) COM_STUB(21) COM_STUB(22) COM_STUB(
        23) COM_STUB(24) COM_STUB(25) COM_STUB(26) COM_STUB(27) COM_STUB(28) COM_STUB(29)
        COM_STUB(30) COM_STUB(31) COM_STUB(32) COM_STUB(33) COM_STUB(34) COM_STUB(35) COM_STUB(
            36) COM_STUB(37) COM_STUB(38) COM_STUB(39) COM_STUB(40) COM_STUB(41) COM_STUB(42)
            COM_STUB(43) COM_STUB(44) COM_STUB(45) COM_STUB(46) COM_STUB(47) COM_STUB(48) COM_STUB(
                49) COM_STUB(50) COM_STUB(51) COM_STUB(52) COM_STUB(53)
                COM_STUB(54) COM_STUB(55) COM_STUB(56) COM_STUB(
                    57) COM_STUB(58) COM_STUB(59) COM_STUB(60) COM_STUB(61)
                    COM_STUB(62) COM_STUB(63) COM_STUB(64) COM_STUB(
                        65) COM_STUB(66) COM_STUB(67) COM_STUB(68) COM_STUB(69)
                        COM_STUB(70) COM_STUB(71) COM_STUB(72) COM_STUB(
                            73) COM_STUB(74) COM_STUB(75) COM_STUB(76) COM_STUB(77)
                            COM_STUB(78) COM_STUB(79) COM_STUB(80) COM_STUB(
                                81) COM_STUB(82) COM_STUB(83) COM_STUB(84) COM_STUB(85)
                                COM_STUB(86) COM_STUB(87) COM_STUB(88) COM_STUB(
                                    89) COM_STUB(90) COM_STUB(91) COM_STUB(92) COM_STUB(93)
                                    COM_STUB(94) COM_STUB(95) COM_STUB(96) COM_STUB(
                                        97) COM_STUB(98) COM_STUB(99) COM_STUB(100) COM_STUB(101)
                                        COM_STUB(102) COM_STUB(
                                            103) COM_STUB(104) COM_STUB(105)
                                            COM_STUB(106) COM_STUB(
                                                107) COM_STUB(108) COM_STUB(109)
                                                COM_STUB(110) COM_STUB(
                                                    111) COM_STUB(112) COM_STUB(113)
                                                    COM_STUB(114) COM_STUB(
                                                        115) COM_STUB(116) COM_STUB(117)
                                                        COM_STUB(118) COM_STUB(
                                                            119) COM_STUB(120) COM_STUB(121)
                                                            COM_STUB(122) COM_STUB(
                                                                123) COM_STUB(124) COM_STUB(125)
                                                                COM_STUB(126) COM_STUB(
                                                                    127) COM_STUB(128) COM_STUB(129)
                                                                    COM_STUB(130) COM_STUB(131) COM_STUB(
                                                                        132) COM_STUB(133) COM_STUB(134)
                                                                        COM_STUB(135) COM_STUB(136) COM_STUB(137) COM_STUB(
                                                                            138) COM_STUB(139) COM_STUB(140)
                                                                            COM_STUB(141) COM_STUB(
                                                                                142) COM_STUB(143) COM_STUB(144)
                                                                                COM_STUB(145) COM_STUB(
                                                                                    146) COM_STUB(147) COM_STUB(148)
                                                                                    COM_STUB(149) COM_STUB(
                                                                                        150) COM_STUB(151) COM_STUB(152)
                                                                                        COM_STUB(153) COM_STUB(
                                                                                            154) COM_STUB(155) COM_STUB(156)
                                                                                            COM_STUB(157) COM_STUB(
                                                                                                158) COM_STUB(159)
                                                                                                COM_STUB(160) COM_STUB(
                                                                                                    161) COM_STUB(162)
                                                                                                    COM_STUB(163) COM_STUB(
                                                                                                        164) COM_STUB(165)
                                                                                                        COM_STUB(166) COM_STUB(
                                                                                                            167)
                                                                                                            COM_STUB(
                                                                                                                168)
                                                                                                                COM_STUB(
                                                                                                                    169)
                                                                                                                    COM_STUB(
                                                                                                                        170)
                                                                                                                        COM_STUB(
                                                                                                                            171)
                                                                                                                            COM_STUB(172) COM_STUB(173) COM_STUB(174) COM_STUB(175) COM_STUB(176) COM_STUB(177) COM_STUB(178) COM_STUB(179) COM_STUB(180) COM_STUB(181) COM_STUB(182) COM_STUB(183) COM_STUB(184) COM_STUB(185) COM_STUB(186) COM_STUB(187) COM_STUB(188) COM_STUB(189) COM_STUB(190) COM_STUB(191) COM_STUB(192) COM_STUB(193) COM_STUB(194) COM_STUB(195) COM_STUB(196) COM_STUB(197) COM_STUB(198) COM_STUB(199) COM_STUB(200) COM_STUB(201) COM_STUB(202) COM_STUB(203) COM_STUB(204) COM_STUB(205) COM_STUB(206) COM_STUB(207) COM_STUB(208) COM_STUB(209) COM_STUB(210) COM_STUB(211) COM_STUB(
                                                                                                                                212) COM_STUB(213) COM_STUB(214) COM_STUB(215) COM_STUB(216) COM_STUB(217) COM_STUB(218) COM_STUB(219) COM_STUB(220) COM_STUB(221) COM_STUB(222) COM_STUB(223) COM_STUB(224)
                                                                                                                                COM_STUB(225) COM_STUB(
                                                                                                                                    226) COM_STUB(227) COM_STUB(228) COM_STUB(229) COM_STUB(230) COM_STUB(231) COM_STUB(232) COM_STUB(233) COM_STUB(234)
                                                                                                                                    COM_STUB(235) COM_STUB(236) COM_STUB(
                                                                                                                                        237) COM_STUB(238)
                                                                                                                                        COM_STUB(239) COM_STUB(240) COM_STUB(241) COM_STUB(242) COM_STUB(243) COM_STUB(244) COM_STUB(245) COM_STUB(246) COM_STUB(247) COM_STUB(248) COM_STUB(249) COM_STUB(250) COM_STUB(251) COM_STUB(252) COM_STUB(253) COM_STUB(254) COM_STUB(255) COM_STUB(256) COM_STUB(257) COM_STUB(258) COM_STUB(259) COM_STUB(260) COM_STUB(261) COM_STUB(262) COM_STUB(263) COM_STUB(264) COM_STUB(265) COM_STUB(266) COM_STUB(267) COM_STUB(268) COM_STUB(269) COM_STUB(270) COM_STUB(271) COM_STUB(272) COM_STUB(273) COM_STUB(274) COM_STUB(275) COM_STUB(276) COM_STUB(277) COM_STUB(278) COM_STUB(279) COM_STUB(280) COM_STUB(281) COM_STUB(282) COM_STUB(283) COM_STUB(284) COM_STUB(285) COM_STUB(286) COM_STUB(287) COM_STUB(288) COM_STUB(289) COM_STUB(290) COM_STUB(291) COM_STUB(292) COM_STUB(293) COM_STUB(294) COM_STUB(295) COM_STUB(296) COM_STUB(297) COM_STUB(298) COM_STUB(299) COM_STUB(300) COM_STUB(301) COM_STUB(
                                                                                                                                            302) COM_STUB(303) COM_STUB(304) COM_STUB(305) COM_STUB(306) COM_STUB(307) COM_STUB(308) COM_STUB(309) COM_STUB(310) COM_STUB(311) COM_STUB(312)
                                                                                                                                            COM_STUB(313) COM_STUB(
                                                                                                                                                314) COM_STUB(315)
                                                                                                                                                COM_STUB(316) COM_STUB(
                                                                                                                                                    317)
                                                                                                                                                    COM_STUB(
                                                                                                                                                        318)
                                                                                                                                                        COM_STUB(
                                                                                                                                                            319) COM_STUB(320) COM_STUB(321) COM_STUB(322) COM_STUB(323) COM_STUB(324) COM_STUB(325) COM_STUB(326) COM_STUB(327) COM_STUB(328) COM_STUB(329) COM_STUB(330) COM_STUB(331) COM_STUB(332) COM_STUB(333) COM_STUB(334) COM_STUB(335) COM_STUB(336) COM_STUB(337) COM_STUB(338)
                                                                                                                                                            COM_STUB(
                                                                                                                                                                339)
                                                                                                                                                                COM_STUB(
                                                                                                                                                                    340)
                                                                                                                                                                    COM_STUB(
                                                                                                                                                                        341)
                                                                                                                                                                        COM_STUB(
                                                                                                                                                                            342)
                                                                                                                                                                            COM_STUB(343) COM_STUB(
                                                                                                                                                                                344)
                                                                                                                                                                                COM_STUB(
                                                                                                                                                                                    345) COM_STUB(346) COM_STUB(347) COM_STUB(348) COM_STUB(349) COM_STUB(350) COM_STUB(351)
                                                                                                                                                                                    COM_STUB(352) COM_STUB(
                                                                                                                                                                                        353)
                                                                                                                                                                                        COM_STUB(
                                                                                                                                                                                            354)
                                                                                                                                                                                            COM_STUB(355) COM_STUB(356) COM_STUB(357) COM_STUB(358) COM_STUB(
                                                                                                                                                                                                359)
                                                                                                                                                                                                COM_STUB(
                                                                                                                                                                                                    360)
                                                                                                                                                                                                    COM_STUB(
                                                                                                                                                                                                        361)
                                                                                                                                                                                                        COM_STUB(
                                                                                                                                                                                                            362)
                                                                                                                                                                                                            COM_STUB(
                                                                                                                                                                                                                363)
                                                                                                                                                                                                                COM_STUB(364) COM_STUB(365) COM_STUB(366) COM_STUB(367) COM_STUB(368)
                                                                                                                                                                                                                    COM_STUB(369) COM_STUB(370) COM_STUB(371) COM_STUB(372) COM_STUB(373) COM_STUB(374) COM_STUB(375)
                                                                                                                                                                                                                        COM_STUB(376) COM_STUB(377) COM_STUB(378) COM_STUB(379) COM_STUB(380) COM_STUB(381) COM_STUB(382) COM_STUB(383) COM_STUB(384) COM_STUB(385) COM_STUB(386) COM_STUB(
                                                                                                                                                                                                                            387)
                                                                                                                                                                                                                            COM_STUB(388) COM_STUB(389) COM_STUB(390) COM_STUB(391) COM_STUB(392) COM_STUB(393) COM_STUB(394) COM_STUB(395) COM_STUB(396) COM_STUB(
                                                                                                                                                                                                                                397) COM_STUB(398)
                                                                                                                                                                                                                                COM_STUB(
                                                                                                                                                                                                                                    399) COM_STUB(400) COM_STUB(401) COM_STUB(402) COM_STUB(403) COM_STUB(404)
                                                                                                                                                                                                                                    COM_STUB(405) COM_STUB(
                                                                                                                                                                                                                                        406)
                                                                                                                                                                                                                                        COM_STUB(
                                                                                                                                                                                                                                            407) COM_STUB(408) COM_STUB(409) COM_STUB(410)
                                                                                                                                                                                                                                            COM_STUB(411) COM_STUB(412) COM_STUB(413) COM_STUB(414) COM_STUB(415) COM_STUB(416)
                                                                                                                                                                                                                                                COM_STUB(
                                                                                                                                                                                                                                                    417)
                                                                                                                                                                                                                                                    COM_STUB(
                                                                                                                                                                                                                                                        418)
                                                                                                                                                                                                                                                        COM_STUB(419) COM_STUB(420) COM_STUB(421) COM_STUB(422) COM_STUB(
                                                                                                                                                                                                                                                            423) COM_STUB(424)
                                                                                                                                                                                                                                                            COM_STUB(
                                                                                                                                                                                                                                                                425) COM_STUB(426) COM_STUB(427) COM_STUB(428)
                                                                                                                                                                                                                                                                COM_STUB(
                                                                                                                                                                                                                                                                    429)
                                                                                                                                                                                                                                                                    COM_STUB(
                                                                                                                                                                                                                                                                        430) COM_STUB(431) COM_STUB(432) COM_STUB(433) COM_STUB(434) COM_STUB(435) COM_STUB(436) COM_STUB(437) COM_STUB(438) COM_STUB(439) COM_STUB(440) COM_STUB(441) COM_STUB(442) COM_STUB(443) COM_STUB(444) COM_STUB(445)
                                                                                                                                                                                                                                                                        COM_STUB(
                                                                                                                                                                                                                                                                            446) COM_STUB(447) COM_STUB(448) COM_STUB(449) COM_STUB(450) COM_STUB(451) COM_STUB(452) COM_STUB(453) COM_STUB(454) COM_STUB(455) COM_STUB(456) COM_STUB(457) COM_STUB(458) COM_STUB(459) COM_STUB(460) COM_STUB(461) COM_STUB(462) COM_STUB(463) COM_STUB(464) COM_STUB(465) COM_STUB(466) COM_STUB(467) COM_STUB(468)
                                                                                                                                                                                                                                                                            COM_STUB(469) COM_STUB(
                                                                                                                                                                                                                                                                                470)
                                                                                                                                                                                                                                                                                COM_STUB(471) COM_STUB(472) COM_STUB(473)
                                                                                                                                                                                                                                                                                    COM_STUB(474) COM_STUB(475) COM_STUB(476) COM_STUB(477) COM_STUB(478)
                                                                                                                                                                                                                                                                                        COM_STUB(
                                                                                                                                                                                                                                                                                            479)
                                                                                                                                                                                                                                                                                            COM_STUB(
                                                                                                                                                                                                                                                                                                480)
                                                                                                                                                                                                                                                                                                COM_STUB(481) COM_STUB(482) COM_STUB(483) COM_STUB(
                                                                                                                                                                                                                                                                                                    484) COM_STUB(485) COM_STUB(486) COM_STUB(487) COM_STUB(488)
                                                                                                                                                                                                                                                                                                    COM_STUB(489) COM_STUB(
                                                                                                                                                                                                                                                                                                        490)
                                                                                                                                                                                                                                                                                                        COM_STUB(491) COM_STUB(492) COM_STUB(493) COM_STUB(494) COM_STUB(495) COM_STUB(496) COM_STUB(497) COM_STUB(
                                                                                                                                                                                                                                                                                                            498) COM_STUB(499) COM_STUB(500) COM_STUB(501) COM_STUB(502) COM_STUB(503)
                                                                                                                                                                                                                                                                                                            COM_STUB(504) COM_STUB(505) COM_STUB(506)
                                                                                                                                                                                                                                                                                                                COM_STUB(507) COM_STUB(508) COM_STUB(509) COM_STUB(510) COM_STUB(
                                                                                                                                                                                                                                                                                                                    511)
#undef COM_STUB
                                                                                                                                                                                                                                                                                                                    static const
    uintptr_t com_stubs[COM_SLOT_COUNT] = {
        (uintptr_t)com_stub_0,
        (uintptr_t)com_stub_1,
        (uintptr_t)com_stub_2,
        (uintptr_t)com_stub_3,
        (uintptr_t)com_stub_4,
        (uintptr_t)com_stub_5,
        (uintptr_t)com_stub_6,
        (uintptr_t)com_stub_7,
        (uintptr_t)com_stub_8,
        (uintptr_t)com_stub_9,
        (uintptr_t)com_stub_10,
        (uintptr_t)com_stub_11,
        (uintptr_t)com_stub_12,
        (uintptr_t)com_stub_13,
        (uintptr_t)com_stub_14,
        (uintptr_t)com_stub_15,
        (uintptr_t)com_stub_16,
        (uintptr_t)com_stub_17,
        (uintptr_t)com_stub_18,
        (uintptr_t)com_stub_19,
        (uintptr_t)com_stub_20,
        (uintptr_t)com_stub_21,
        (uintptr_t)com_stub_22,
        (uintptr_t)com_stub_23,
        (uintptr_t)com_stub_24,
        (uintptr_t)com_stub_25,
        (uintptr_t)com_stub_26,
        (uintptr_t)com_stub_27,
        (uintptr_t)com_stub_28,
        (uintptr_t)com_stub_29,
        (uintptr_t)com_stub_30,
        (uintptr_t)com_stub_31,
        (uintptr_t)com_stub_32,
        (uintptr_t)com_stub_33,
        (uintptr_t)com_stub_34,
        (uintptr_t)com_stub_35,
        (uintptr_t)com_stub_36,
        (uintptr_t)com_stub_37,
        (uintptr_t)com_stub_38,
        (uintptr_t)com_stub_39,
        (uintptr_t)com_stub_40,
        (uintptr_t)com_stub_41,
        (uintptr_t)com_stub_42,
        (uintptr_t)com_stub_43,
        (uintptr_t)com_stub_44,
        (uintptr_t)com_stub_45,
        (uintptr_t)com_stub_46,
        (uintptr_t)com_stub_47,
        (uintptr_t)com_stub_48,
        (uintptr_t)com_stub_49,
        (uintptr_t)com_stub_50,
        (uintptr_t)com_stub_51,
        (uintptr_t)com_stub_52,
        (uintptr_t)com_stub_53,
        (uintptr_t)com_stub_54,
        (uintptr_t)com_stub_55,
        (uintptr_t)com_stub_56,
        (uintptr_t)com_stub_57,
        (uintptr_t)com_stub_58,
        (uintptr_t)com_stub_59,
        (uintptr_t)com_stub_60,
        (uintptr_t)com_stub_61,
        (uintptr_t)com_stub_62,
        (uintptr_t)com_stub_63,
        (uintptr_t)com_stub_64,
        (uintptr_t)com_stub_65,
        (uintptr_t)com_stub_66,
        (uintptr_t)com_stub_67,
        (uintptr_t)com_stub_68,
        (uintptr_t)com_stub_69,
        (uintptr_t)com_stub_70,
        (uintptr_t)com_stub_71,
        (uintptr_t)com_stub_72,
        (uintptr_t)com_stub_73,
        (uintptr_t)com_stub_74,
        (uintptr_t)com_stub_75,
        (uintptr_t)com_stub_76,
        (uintptr_t)com_stub_77,
        (uintptr_t)com_stub_78,
        (uintptr_t)com_stub_79,
        (uintptr_t)com_stub_80,
        (uintptr_t)com_stub_81,
        (uintptr_t)com_stub_82,
        (uintptr_t)com_stub_83,
        (uintptr_t)com_stub_84,
        (uintptr_t)com_stub_85,
        (uintptr_t)com_stub_86,
        (uintptr_t)com_stub_87,
        (uintptr_t)com_stub_88,
        (uintptr_t)com_stub_89,
        (uintptr_t)com_stub_90,
        (uintptr_t)com_stub_91,
        (uintptr_t)com_stub_92,
        (uintptr_t)com_stub_93,
        (uintptr_t)com_stub_94,
        (uintptr_t)com_stub_95,
        (uintptr_t)com_stub_96,
        (uintptr_t)com_stub_97,
        (uintptr_t)com_stub_98,
        (uintptr_t)com_stub_99,
        (uintptr_t)com_stub_100,
        (uintptr_t)com_stub_101,
        (uintptr_t)com_stub_102,
        (uintptr_t)com_stub_103,
        (uintptr_t)com_stub_104,
        (uintptr_t)com_stub_105,
        (uintptr_t)com_stub_106,
        (uintptr_t)com_stub_107,
        (uintptr_t)com_stub_108,
        (uintptr_t)com_stub_109,
        (uintptr_t)com_stub_110,
        (uintptr_t)com_stub_111,
        (uintptr_t)com_stub_112,
        (uintptr_t)com_stub_113,
        (uintptr_t)com_stub_114,
        (uintptr_t)com_stub_115,
        (uintptr_t)com_stub_116,
        (uintptr_t)com_stub_117,
        (uintptr_t)com_stub_118,
        (uintptr_t)com_stub_119,
        (uintptr_t)com_stub_120,
        (uintptr_t)com_stub_121,
        (uintptr_t)com_stub_122,
        (uintptr_t)com_stub_123,
        (uintptr_t)com_stub_124,
        (uintptr_t)com_stub_125,
        (uintptr_t)com_stub_126,
        (uintptr_t)com_stub_127,
        (uintptr_t)com_stub_128,
        (uintptr_t)com_stub_129,
        (uintptr_t)com_stub_130,
        (uintptr_t)com_stub_131,
        (uintptr_t)com_stub_132,
        (uintptr_t)com_stub_133,
        (uintptr_t)com_stub_134,
        (uintptr_t)com_stub_135,
        (uintptr_t)com_stub_136,
        (uintptr_t)com_stub_137,
        (uintptr_t)com_stub_138,
        (uintptr_t)com_stub_139,
        (uintptr_t)com_stub_140,
        (uintptr_t)com_stub_141,
        (uintptr_t)com_stub_142,
        (uintptr_t)com_stub_143,
        (uintptr_t)com_stub_144,
        (uintptr_t)com_stub_145,
        (uintptr_t)com_stub_146,
        (uintptr_t)com_stub_147,
        (uintptr_t)com_stub_148,
        (uintptr_t)com_stub_149,
        (uintptr_t)com_stub_150,
        (uintptr_t)com_stub_151,
        (uintptr_t)com_stub_152,
        (uintptr_t)com_stub_153,
        (uintptr_t)com_stub_154,
        (uintptr_t)com_stub_155,
        (uintptr_t)com_stub_156,
        (uintptr_t)com_stub_157,
        (uintptr_t)com_stub_158,
        (uintptr_t)com_stub_159,
        (uintptr_t)com_stub_160,
        (uintptr_t)com_stub_161,
        (uintptr_t)com_stub_162,
        (uintptr_t)com_stub_163,
        (uintptr_t)com_stub_164,
        (uintptr_t)com_stub_165,
        (uintptr_t)com_stub_166,
        (uintptr_t)com_stub_167,
        (uintptr_t)com_stub_168,
        (uintptr_t)com_stub_169,
        (uintptr_t)com_stub_170,
        (uintptr_t)com_stub_171,
        (uintptr_t)com_stub_172,
        (uintptr_t)com_stub_173,
        (uintptr_t)com_stub_174,
        (uintptr_t)com_stub_175,
        (uintptr_t)com_stub_176,
        (uintptr_t)com_stub_177,
        (uintptr_t)com_stub_178,
        (uintptr_t)com_stub_179,
        (uintptr_t)com_stub_180,
        (uintptr_t)com_stub_181,
        (uintptr_t)com_stub_182,
        (uintptr_t)com_stub_183,
        (uintptr_t)com_stub_184,
        (uintptr_t)com_stub_185,
        (uintptr_t)com_stub_186,
        (uintptr_t)com_stub_187,
        (uintptr_t)com_stub_188,
        (uintptr_t)com_stub_189,
        (uintptr_t)com_stub_190,
        (uintptr_t)com_stub_191,
        (uintptr_t)com_stub_192,
        (uintptr_t)com_stub_193,
        (uintptr_t)com_stub_194,
        (uintptr_t)com_stub_195,
        (uintptr_t)com_stub_196,
        (uintptr_t)com_stub_197,
        (uintptr_t)com_stub_198,
        (uintptr_t)com_stub_199,
        (uintptr_t)com_stub_200,
        (uintptr_t)com_stub_201,
        (uintptr_t)com_stub_202,
        (uintptr_t)com_stub_203,
        (uintptr_t)com_stub_204,
        (uintptr_t)com_stub_205,
        (uintptr_t)com_stub_206,
        (uintptr_t)com_stub_207,
        (uintptr_t)com_stub_208,
        (uintptr_t)com_stub_209,
        (uintptr_t)com_stub_210,
        (uintptr_t)com_stub_211,
        (uintptr_t)com_stub_212,
        (uintptr_t)com_stub_213,
        (uintptr_t)com_stub_214,
        (uintptr_t)com_stub_215,
        (uintptr_t)com_stub_216,
        (uintptr_t)com_stub_217,
        (uintptr_t)com_stub_218,
        (uintptr_t)com_stub_219,
        (uintptr_t)com_stub_220,
        (uintptr_t)com_stub_221,
        (uintptr_t)com_stub_222,
        (uintptr_t)com_stub_223,
        (uintptr_t)com_stub_224,
        (uintptr_t)com_stub_225,
        (uintptr_t)com_stub_226,
        (uintptr_t)com_stub_227,
        (uintptr_t)com_stub_228,
        (uintptr_t)com_stub_229,
        (uintptr_t)com_stub_230,
        (uintptr_t)com_stub_231,
        (uintptr_t)com_stub_232,
        (uintptr_t)com_stub_233,
        (uintptr_t)com_stub_234,
        (uintptr_t)com_stub_235,
        (uintptr_t)com_stub_236,
        (uintptr_t)com_stub_237,
        (uintptr_t)com_stub_238,
        (uintptr_t)com_stub_239,
        (uintptr_t)com_stub_240,
        (uintptr_t)com_stub_241,
        (uintptr_t)com_stub_242,
        (uintptr_t)com_stub_243,
        (uintptr_t)com_stub_244,
        (uintptr_t)com_stub_245,
        (uintptr_t)com_stub_246,
        (uintptr_t)com_stub_247,
        (uintptr_t)com_stub_248,
        (uintptr_t)com_stub_249,
        (uintptr_t)com_stub_250,
        (uintptr_t)com_stub_251,
        (uintptr_t)com_stub_252,
        (uintptr_t)com_stub_253,
        (uintptr_t)com_stub_254,
        (uintptr_t)com_stub_255,
        (uintptr_t)com_stub_256,
        (uintptr_t)com_stub_257,
        (uintptr_t)com_stub_258,
        (uintptr_t)com_stub_259,
        (uintptr_t)com_stub_260,
        (uintptr_t)com_stub_261,
        (uintptr_t)com_stub_262,
        (uintptr_t)com_stub_263,
        (uintptr_t)com_stub_264,
        (uintptr_t)com_stub_265,
        (uintptr_t)com_stub_266,
        (uintptr_t)com_stub_267,
        (uintptr_t)com_stub_268,
        (uintptr_t)com_stub_269,
        (uintptr_t)com_stub_270,
        (uintptr_t)com_stub_271,
        (uintptr_t)com_stub_272,
        (uintptr_t)com_stub_273,
        (uintptr_t)com_stub_274,
        (uintptr_t)com_stub_275,
        (uintptr_t)com_stub_276,
        (uintptr_t)com_stub_277,
        (uintptr_t)com_stub_278,
        (uintptr_t)com_stub_279,
        (uintptr_t)com_stub_280,
        (uintptr_t)com_stub_281,
        (uintptr_t)com_stub_282,
        (uintptr_t)com_stub_283,
        (uintptr_t)com_stub_284,
        (uintptr_t)com_stub_285,
        (uintptr_t)com_stub_286,
        (uintptr_t)com_stub_287,
        (uintptr_t)com_stub_288,
        (uintptr_t)com_stub_289,
        (uintptr_t)com_stub_290,
        (uintptr_t)com_stub_291,
        (uintptr_t)com_stub_292,
        (uintptr_t)com_stub_293,
        (uintptr_t)com_stub_294,
        (uintptr_t)com_stub_295,
        (uintptr_t)com_stub_296,
        (uintptr_t)com_stub_297,
        (uintptr_t)com_stub_298,
        (uintptr_t)com_stub_299,
        (uintptr_t)com_stub_300,
        (uintptr_t)com_stub_301,
        (uintptr_t)com_stub_302,
        (uintptr_t)com_stub_303,
        (uintptr_t)com_stub_304,
        (uintptr_t)com_stub_305,
        (uintptr_t)com_stub_306,
        (uintptr_t)com_stub_307,
        (uintptr_t)com_stub_308,
        (uintptr_t)com_stub_309,
        (uintptr_t)com_stub_310,
        (uintptr_t)com_stub_311,
        (uintptr_t)com_stub_312,
        (uintptr_t)com_stub_313,
        (uintptr_t)com_stub_314,
        (uintptr_t)com_stub_315,
        (uintptr_t)com_stub_316,
        (uintptr_t)com_stub_317,
        (uintptr_t)com_stub_318,
        (uintptr_t)com_stub_319,
        (uintptr_t)com_stub_320,
        (uintptr_t)com_stub_321,
        (uintptr_t)com_stub_322,
        (uintptr_t)com_stub_323,
        (uintptr_t)com_stub_324,
        (uintptr_t)com_stub_325,
        (uintptr_t)com_stub_326,
        (uintptr_t)com_stub_327,
        (uintptr_t)com_stub_328,
        (uintptr_t)com_stub_329,
        (uintptr_t)com_stub_330,
        (uintptr_t)com_stub_331,
        (uintptr_t)com_stub_332,
        (uintptr_t)com_stub_333,
        (uintptr_t)com_stub_334,
        (uintptr_t)com_stub_335,
        (uintptr_t)com_stub_336,
        (uintptr_t)com_stub_337,
        (uintptr_t)com_stub_338,
        (uintptr_t)com_stub_339,
        (uintptr_t)com_stub_340,
        (uintptr_t)com_stub_341,
        (uintptr_t)com_stub_342,
        (uintptr_t)com_stub_343,
        (uintptr_t)com_stub_344,
        (uintptr_t)com_stub_345,
        (uintptr_t)com_stub_346,
        (uintptr_t)com_stub_347,
        (uintptr_t)com_stub_348,
        (uintptr_t)com_stub_349,
        (uintptr_t)com_stub_350,
        (uintptr_t)com_stub_351,
        (uintptr_t)com_stub_352,
        (uintptr_t)com_stub_353,
        (uintptr_t)com_stub_354,
        (uintptr_t)com_stub_355,
        (uintptr_t)com_stub_356,
        (uintptr_t)com_stub_357,
        (uintptr_t)com_stub_358,
        (uintptr_t)com_stub_359,
        (uintptr_t)com_stub_360,
        (uintptr_t)com_stub_361,
        (uintptr_t)com_stub_362,
        (uintptr_t)com_stub_363,
        (uintptr_t)com_stub_364,
        (uintptr_t)com_stub_365,
        (uintptr_t)com_stub_366,
        (uintptr_t)com_stub_367,
        (uintptr_t)com_stub_368,
        (uintptr_t)com_stub_369,
        (uintptr_t)com_stub_370,
        (uintptr_t)com_stub_371,
        (uintptr_t)com_stub_372,
        (uintptr_t)com_stub_373,
        (uintptr_t)com_stub_374,
        (uintptr_t)com_stub_375,
        (uintptr_t)com_stub_376,
        (uintptr_t)com_stub_377,
        (uintptr_t)com_stub_378,
        (uintptr_t)com_stub_379,
        (uintptr_t)com_stub_380,
        (uintptr_t)com_stub_381,
        (uintptr_t)com_stub_382,
        (uintptr_t)com_stub_383,
        (uintptr_t)com_stub_384,
        (uintptr_t)com_stub_385,
        (uintptr_t)com_stub_386,
        (uintptr_t)com_stub_387,
        (uintptr_t)com_stub_388,
        (uintptr_t)com_stub_389,
        (uintptr_t)com_stub_390,
        (uintptr_t)com_stub_391,
        (uintptr_t)com_stub_392,
        (uintptr_t)com_stub_393,
        (uintptr_t)com_stub_394,
        (uintptr_t)com_stub_395,
        (uintptr_t)com_stub_396,
        (uintptr_t)com_stub_397,
        (uintptr_t)com_stub_398,
        (uintptr_t)com_stub_399,
        (uintptr_t)com_stub_400,
        (uintptr_t)com_stub_401,
        (uintptr_t)com_stub_402,
        (uintptr_t)com_stub_403,
        (uintptr_t)com_stub_404,
        (uintptr_t)com_stub_405,
        (uintptr_t)com_stub_406,
        (uintptr_t)com_stub_407,
        (uintptr_t)com_stub_408,
        (uintptr_t)com_stub_409,
        (uintptr_t)com_stub_410,
        (uintptr_t)com_stub_411,
        (uintptr_t)com_stub_412,
        (uintptr_t)com_stub_413,
        (uintptr_t)com_stub_414,
        (uintptr_t)com_stub_415,
        (uintptr_t)com_stub_416,
        (uintptr_t)com_stub_417,
        (uintptr_t)com_stub_418,
        (uintptr_t)com_stub_419,
        (uintptr_t)com_stub_420,
        (uintptr_t)com_stub_421,
        (uintptr_t)com_stub_422,
        (uintptr_t)com_stub_423,
        (uintptr_t)com_stub_424,
        (uintptr_t)com_stub_425,
        (uintptr_t)com_stub_426,
        (uintptr_t)com_stub_427,
        (uintptr_t)com_stub_428,
        (uintptr_t)com_stub_429,
        (uintptr_t)com_stub_430,
        (uintptr_t)com_stub_431,
        (uintptr_t)com_stub_432,
        (uintptr_t)com_stub_433,
        (uintptr_t)com_stub_434,
        (uintptr_t)com_stub_435,
        (uintptr_t)com_stub_436,
        (uintptr_t)com_stub_437,
        (uintptr_t)com_stub_438,
        (uintptr_t)com_stub_439,
        (uintptr_t)com_stub_440,
        (uintptr_t)com_stub_441,
        (uintptr_t)com_stub_442,
        (uintptr_t)com_stub_443,
        (uintptr_t)com_stub_444,
        (uintptr_t)com_stub_445,
        (uintptr_t)com_stub_446,
        (uintptr_t)com_stub_447,
        (uintptr_t)com_stub_448,
        (uintptr_t)com_stub_449,
        (uintptr_t)com_stub_450,
        (uintptr_t)com_stub_451,
        (uintptr_t)com_stub_452,
        (uintptr_t)com_stub_453,
        (uintptr_t)com_stub_454,
        (uintptr_t)com_stub_455,
        (uintptr_t)com_stub_456,
        (uintptr_t)com_stub_457,
        (uintptr_t)com_stub_458,
        (uintptr_t)com_stub_459,
        (uintptr_t)com_stub_460,
        (uintptr_t)com_stub_461,
        (uintptr_t)com_stub_462,
        (uintptr_t)com_stub_463,
        (uintptr_t)com_stub_464,
        (uintptr_t)com_stub_465,
        (uintptr_t)com_stub_466,
        (uintptr_t)com_stub_467,
        (uintptr_t)com_stub_468,
        (uintptr_t)com_stub_469,
        (uintptr_t)com_stub_470,
        (uintptr_t)com_stub_471,
        (uintptr_t)com_stub_472,
        (uintptr_t)com_stub_473,
        (uintptr_t)com_stub_474,
        (uintptr_t)com_stub_475,
        (uintptr_t)com_stub_476,
        (uintptr_t)com_stub_477,
        (uintptr_t)com_stub_478,
        (uintptr_t)com_stub_479,
        (uintptr_t)com_stub_480,
        (uintptr_t)com_stub_481,
        (uintptr_t)com_stub_482,
        (uintptr_t)com_stub_483,
        (uintptr_t)com_stub_484,
        (uintptr_t)com_stub_485,
        (uintptr_t)com_stub_486,
        (uintptr_t)com_stub_487,
        (uintptr_t)com_stub_488,
        (uintptr_t)com_stub_489,
        (uintptr_t)com_stub_490,
        (uintptr_t)com_stub_491,
        (uintptr_t)com_stub_492,
        (uintptr_t)com_stub_493,
        (uintptr_t)com_stub_494,
        (uintptr_t)com_stub_495,
        (uintptr_t)com_stub_496,
        (uintptr_t)com_stub_497,
        (uintptr_t)com_stub_498,
        (uintptr_t)com_stub_499,
        (uintptr_t)com_stub_500,
        (uintptr_t)com_stub_501,
        (uintptr_t)com_stub_502,
        (uintptr_t)com_stub_503,
        (uintptr_t)com_stub_504,
        (uintptr_t)com_stub_505,
        (uintptr_t)com_stub_506,
        (uintptr_t)com_stub_507,
        (uintptr_t)com_stub_508,
        (uintptr_t)com_stub_509,
        (uintptr_t)com_stub_510,
        (uintptr_t)com_stub_511,
};

static uint32_t PE_MS_ABI com_add_ref(struct com_object *object)
{
    return atomic_fetch_add_explicit(&object->refs, 1, memory_order_relaxed) + 1;
}

static uint32_t PE_MS_ABI com_release(struct com_object *object)
{
    unsigned refs = atomic_fetch_sub_explicit(&object->refs, 1, memory_order_acq_rel) - 1;
    if (refs == 0) {
        struct com_object *parent = object->parent;
        log_dbg("D3D12 %s destroyed: object=%p", object->name, (void *)object);
        if (object->destroy != NULL)
            object->destroy(object);
        munmap(object->sentinels, object->mapping_size);
        free(object->methods);
        if (object->debug_object_mapping_size)
            munmap(object, object->debug_object_mapping_size);
        else
            free(object);
        if (parent != NULL)
            com_release(parent);
    }
    return refs;
}

static int32_t PE_MS_ABI com_query(struct com_object *object, const void *iid, void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!iid_equal(iid, object->iid) && !iid_equal(iid, unknown_iid) &&
        !iid_equal(iid, object_iid) && !(object->parent != NULL && iid_equal(iid, child_iid)) &&
        !(object->pageable && iid_equal(iid, pageable_iid)) &&
        !(object->parent == NULL && iid_equal(iid, device_base_iid))) {
        if (iid != NULL)
            log_iid("QueryInterface unsupported", iid);
        PATCH_RETURN_WARN(E_NOINTERFACE);
    }
    com_add_ref(object);
    *out = object;
    return S_OK;
}

static int32_t PE_MS_ABI com_get_device(struct com_object *object, const void *iid, void **out)
{
    return com_query(object->parent, iid, out);
}

static void com_set_method(struct com_object *object, size_t slot, iat_patch_target method)
{
    if (slot >= COM_SLOT_COUNT || method == NULL)
        PATCH_ABORT();
    object->methods[slot] = (uintptr_t)method;
}

#define COM_METHOD(object, slot, function) \
    com_set_method((object), (slot), (iat_patch_target)(function))

/*
 * Use a named, anonymous memfd for the PROT_NONE mapping. Its name is
 * visible in /proc/<pid>/maps even after closing the file descriptor.
 * Fall back to an ordinary anonymous sentinel if memfd is unavailable.
 */
static void *com_map_sentinels(struct com_object *object)
{
    char name[80];
    int n = snprintf(name,
                     sizeof(name),
                     "com:%s:%lx:%lx",
                     object->name,
                     (unsigned long)(uintptr_t)object,
                     (unsigned long)(uintptr_t)object->methods);
    if (n > 0 && (size_t)n < sizeof(name)) {
        int fd = memfd_create(name, MFD_CLOEXEC);
        if (fd >= 0) {
            void *mapping = MAP_FAILED;
            if (ftruncate(fd, (off_t)object->mapping_size) == 0)
                mapping = mmap(NULL, object->mapping_size, PROT_NONE, MAP_PRIVATE, fd, 0);
            close(fd);
            if (mapping != MAP_FAILED)
                return mapping;
        }
    }
    log_err("D3D12 %s: named sentinel mapping unavailable", object->name);
    return mmap(NULL, object->mapping_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

static struct com_object *com_create_internal(size_t size,
                                              const char *name,
                                              const uint8_t iid[16],
                                              struct com_object *parent,
                                              bool pageable,
                                              bool isolate)
{
    struct com_object *object;
    if (isolate) {
        long page_size = sysconf(_SC_PAGESIZE);
        if (page_size <= 0 || size > SIZE_MAX - (size_t)page_size + 1)
            return NULL;
        size_t length = ((size + (size_t)page_size - 1) / (size_t)page_size) * (size_t)page_size;
        object = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (object == MAP_FAILED)
            return NULL;
        object->debug_object_mapping_size = length;
    } else {
        object = calloc(1, size);
        if (object == NULL)
            return NULL;
    }

    object->methods = calloc(COM_SLOT_COUNT, sizeof(*object->methods));
    if (object->methods == NULL)
        goto fail_object;
    if (isolate)
        object->debug_expected_methods = object->methods;

    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0)
        goto fail_methods;
    size_t page = (size_t)page_size;
    object->mapping_size = ((SENTINEL_SIZE + page - 1) / page) * page;
    object->name = name;
    object->sentinels = com_map_sentinels(object);
    if (object->sentinels == MAP_FAILED)
        goto fail_methods;

    atomic_init(&object->refs, 1);
    memcpy(object->iid, iid, sizeof(object->iid));
    object->parent = parent;
    object->pageable = pageable;

    bool permissive = com_permissive();
    for (size_t i = 0; i < COM_SLOT_COUNT; ++i) {
        atomic_init(&object->fallback_hits[i], 0);
        object->methods[i] =
            permissive ? com_stubs[i] : (uintptr_t)object->sentinels + i * SENTINEL_STRIDE;
    }

    COM_METHOD(object, 0, com_query);
    COM_METHOD(object, 1, com_add_ref);
    COM_METHOD(object, 2, com_release);
    if (parent != NULL) {
        com_add_ref(parent);
        COM_METHOD(object, 7, com_get_device);
    }
    return object;

fail_methods:
    free(object->methods);
fail_object:
    if (object->debug_object_mapping_size)
        munmap(object, object->debug_object_mapping_size);
    else
        free(object);
    return NULL;
}

static struct com_object *com_create(
    size_t size, const char *name, const uint8_t iid[16], struct com_object *parent, bool pageable)
{
    return com_create_internal(size, name, iid, parent, pageable, false);
}

static void com_log_created(const struct com_object *object)
{
    log_info("D3D12 %s created: object=%p vtable=%p sentinels=%p stride=%d slots=%d",
             object->name,
             (const void *)object,
             (void *)object->methods,
             object->sentinels,
             SENTINEL_STRIDE,
             COM_SLOT_COUNT);
}

struct d3d12_heap_properties {
    uint32_t type;
    uint32_t cpu_page_property;
    uint32_t memory_pool_preference;
    uint32_t creation_node_mask;
    uint32_t visible_node_mask;
};

_Static_assert(sizeof(struct d3d12_heap_properties) == 20, "Invalid D3D12_HEAP_PROPERTIES layout");

static struct d3d12_heap_properties *PE_MS_ABI
device_get_custom_heap_properties(struct d3d12_heap_properties *out,
                                  struct xbox_device *device,
                                  uint32_t node_mask,
                                  uint32_t heap_type)
{
    log_info("D3D12Device::GetCustomHeapProperties: "
             "caller=%p device=%p node_mask=0x%x heap_type=%u",
             __builtin_return_address(0),
             (void *)device,
             node_mask,
             heap_type);

    *out = (struct d3d12_heap_properties){
        .type = 4,                   /* CUSTOM */
        .memory_pool_preference = 1, /* L0 */
        .creation_node_mask = node_mask ? node_mask : 1,
        .visible_node_mask = node_mask ? node_mask : 1,
    };

    switch (heap_type) {
    case 1:                         /* DEFAULT */
        out->cpu_page_property = 1; /* NOT_AVAILABLE */
        break;

    case 2:                         /* UPLOAD */
        out->cpu_page_property = 2; /* WRITE_COMBINE */
        break;

    case 3:                         /* READBACK */
        out->cpu_page_property = 3; /* WRITE_BACK */
        break;

    default:
        log_err("Unsupported D3D12 heap type: %u", heap_type);
        *out = (struct d3d12_heap_properties){0};
        break;
    }

    return out;
}

struct d3d12_command_queue_desc {
    uint32_t type;
    int32_t priority;
    uint32_t flags;
    uint32_t node_mask;
};

struct d3d12_command_queue_desc_x {
    struct d3d12_command_queue_desc base;
    uint32_t extended[4]; /* Raw Xbox fields, not interpreted yet. */
};

_Static_assert(sizeof(struct d3d12_command_queue_desc) == 16, "Queue descriptor layout");
_Static_assert(sizeof(struct d3d12_command_queue_desc_x) == 32, "Xbox queue descriptor layout");

/* Pending queue jobs retain native image backing until presentation. */
struct xbox_fence;
struct queue_submission_list;
enum queue_job_kind { QUEUE_JOB_EXECUTE,
                      QUEUE_JOB_SIGNAL,
                      QUEUE_JOB_PRESENT };
struct queue_job {
    enum queue_job_kind kind;
    struct queue_job *next;
    struct queue_submission_list *lists;
    uint32_t count;
    size_t bytes;
    uint64_t token, present_address, fence_value;
    struct xbox_fence *fence;
    bool has_plane;
    uint64_t capture_seq; /* host-only, zero outside capture */
    struct vulkan_image_backing *present_image;
};

struct xbox_command_queue {
    struct com_object base;
    struct d3d12_command_queue_desc_x desc;
    bool is_extended;
    VkQueue vulkan_queue;
    unsigned in_flight_count;
    struct in_flight *in_flight_head;
    struct in_flight *in_flight_tail;
    pthread_mutex_t work_lock;
    pthread_cond_t work_ready;
    pthread_t worker;
    struct queue_job *work_head, *work_tail;
    size_t work_count, work_bytes;
    bool work_stop;
};

/* Vulkan resource allocation, command recording and presentation. */
#define UPLOAD_CHUNK (2u * 1024u * 1024u)
#define MAX_IMAGE_BYTES (128u * 1024u * 1024u)
#define CACHE_SLOTS 96u
#define CACHE_BYTES (192u * 1024u * 1024u)
#define SETS 256u
static bool vulkan_check_result(VkResult r, const char *op)
{
    if (r != VK_SUCCESS) {
        log_err("[native] %s: VkResult=%d", op, (int)r);
        return false;
    }
    return true;
}
#define VK(x) vulkan_check_result((x), #x)
extern bool guest_window_vulkan_extensions(const char *const **, uint32_t *) __attribute__((weak));
extern bool guest_window_vulkan_surface(VkInstance, VkSurfaceKHR *, uint32_t *, uint32_t *)
    __attribute__((weak));
extern unsigned guest_window_geometry_debug_mode(void) __attribute__((weak));
extern bool guest_window_debug_hud_enabled(void) __attribute__((weak));
extern unsigned guest_window_geometry_axis_config(void) __attribute__((weak));
static unsigned (*window_axis_config)(void);
static unsigned geometry_axis_config(void)
{
    /* Default to the visually verified ZYX / YZX / XYZ configuration.
     * Window controls remain relative to their initial zero state. */
    return (window_axis_config ? (window_axis_config() & 7u) : 0u) ^ 4u;
}
static bool (*window_debug_hud)(void);
static bool debug_hud_initial = true;
static unsigned (*window_debug_mode)(void);
static unsigned geometry_debug_initial_mode;
static unsigned geometry_debug_mode(void)
{
    return window_debug_mode ? window_debug_mode() : geometry_debug_initial_mode;
}
static bool (*window_extensions)(const char *const **, uint32_t *);
static bool (*window_surface)(VkInstance, VkSurfaceKHR *, uint32_t *, uint32_t *);
/* One physical Vulkan device per loader process. Guest device wrappers share
 * this context; queue and command-list lifetime is tracked separately. */
struct vulkan_device_context {
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;
    VkQueue graphics_queue;
    uint32_t graphics_family;
    VkPhysicalDeviceMemoryProperties memory_properties;
    VkPhysicalDeviceProperties physical_properties;
    VkDescriptorSetLayout replacement_set_layout;
    VkPipelineLayout replacement_pipeline_layout;
    VkShaderModule replacement_vertex_module;
    VkShaderModule replacement_fragment_module;
    VkPipelineCache pipeline_cache;
    VkSampler linear_sampler;
    VkSampler nearest_sampler;
};
static struct vulkan_device_context vulkan;
static bool init_failed;
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER,
                       cache_lock = PTHREAD_MUTEX_INITIALIZER, pso_lock = PTHREAD_MUTEX_INITIALIZER,
                       present_lock = PTHREAD_MUTEX_INITIALIZER,
                       queue_lock = PTHREAD_MUTEX_INITIALIZER,
                       pool_lock = PTHREAD_MUTEX_INITIALIZER, view_lock = PTHREAD_MUTEX_INITIALIZER;
struct pso_entry {
    VkFormat rt, ds;
    unsigned blend, top, samples;
    bool alpha_target, reverse_z;
    VkPipeline pso;
    struct pso_entry *next;
};
static struct pso_entry *psos;
struct view_entry {
    unsigned mapping, first_mip, mip_count;
    VkFormat format;
    VkImageView view;
    struct view_entry *next;
};
struct vulkan_image_backing {
    atomic_uint refs;
    atomic_bool copy_recorded;
    atomic_bool present_seen;
    /* Under geometry_submit_lock; a resolved image has fresh scene contents
     * for the current host presentation interval. */
    uint64_t scene_epoch;
    struct vulkan_image_desc desc;
    VkImage image;
    VkDeviceMemory memory;
    VkImageView attachment;
    VkFormat format;
    VkImageAspectFlags aspect;
    bool swap, linear_filter, mutable_format;
    VkCommandPool init_pool;
    VkFence init_fence;
    struct view_entry *views;
};
struct upload_page {
    atomic_uint refs;
    unsigned skin_cache_refs;     /* protected by skin_jobs_lock */
    unsigned geometry_cache_refs; /* protected by geo_gpu_lock */
    bool geometry_dedicated;
    VkBuffer buffer;
    VkDeviceMemory memory;
    unsigned char *cpu;
    size_t used, size;
    struct upload_page *next;
};
static unsigned ui_tile_offset(unsigned mode, unsigned bytes, bool rbplus, unsigned x, unsigned y);

struct pending_read {
    void *ctx;
    guest_memory_read_fn read;
    uint64_t va;
    void *dest;
    size_t bytes, rows, source_pitch, dest_pitch;
    unsigned tile_mode, tile_width, tile_height, tile_bytes, tile_columns;
    unsigned element_bytes, source_x, source_y;
    size_t tiled_footprint;
    struct pending_read *next;
};
struct uploaded_range {
    void *ctx;
    guest_memory_read_fn read;
    uint64_t va;
    size_t bytes;
    struct vulkan_upload_slice buffer;
    struct uploaded_range *next;
};
struct descriptor_page {
    VkDescriptorPool pool;
    unsigned used;
    struct descriptor_page *next;
};
struct image_ref {
    struct vulkan_image_backing *image;
    struct image_ref *next;
};
struct tex_entry {
    struct vulkan_image_backing *image;
    unsigned char *raw;
    size_t bytes, pitch;
    uint64_t stamp;
    struct vulkan_command_segment *creator;
};
static struct tex_entry textures[CACHE_SLOTS];
static size_t texture_bytes;
static uint64_t cache_clock;
struct vulkan_command_segment {
    atomic_uint refs;
    struct skin_action *skin_head, *skin_tail;
    struct skin_page_ref *skin_page_refs;
    struct vulkan_command_segment *skin_preamble;
    struct upload_page *skin_uploads; /* independently retained native position outputs */
    bool skin_producer_only;
    unsigned type;
    bool closed, work, submitted, complete;
    unsigned debug_mesh_draws;
    uint64_t debug_mesh_triangles;
    /* A real guest draw to this target begins this segment. Retained in images.
     * Resolve is decided at submission, not while workers record lists. */
    struct vulkan_image_backing *scene_target;
    VkCommandPool pool;
    VkCommandBuffer command_buffer;
    struct vulkan_image_backing *active_target, *active_depth;
    struct upload_page *uploads;
    struct pending_read *reads;
    struct uploaded_range *ranges;
    struct descriptor_page *descriptors;
    struct image_ref *images;
};
struct in_flight {
    struct vulkan_command_segment *record;
    VkFence fence;
    struct in_flight *next;
};
static struct upload_page *upload_pool;
static struct descriptor_page *descriptor_pool;
static size_t pooled_bytes;
static unsigned pooled_descriptors;
static struct vulkan_image_backing *dummy_texture;
/* All guest queues use the same native graphics queue. Separate debug images
 * never alias a guest RTV/DSV. Keep them alive for the process lifetime. */
static pthread_mutex_t geometry_target_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t geometry_submit_lock = PTHREAD_MUTEX_INITIALIZER;
static struct vulkan_image_backing *geometry_color, *geometry_depth;
static uint64_t geometry_submitted_draws, geometry_submitted_triangles;
static uint64_t geometry_scene_epoch = 1;
/* Recording statistics are sampled across host presents, not guest frame IDs. */
static atomic_uint_fast64_t hud_mesh_calls, hud_indirect_calls, hud_candidates, hud_rejected;
static atomic_uint_fast64_t hud_indirect_recorded;
static _Atomic(const char *) hud_last_reject;
/* Atomic recording counters; one snapshot per successful host present. */
enum hud_reject_kind {
    HUD_R_LAYOUT,
    HUD_R_TOPOLOGY_HEADER,
    HUD_R_PARAMS,
    HUD_R_MODEL,
    HUD_R_CAMERA,
    HUD_R_TOPOLOGY_DATA,
    HUD_R_TOPOLOGY_ALLOC,
    HUD_R_HEADER_READ,
    HUD_R_FORMAT,
    HUD_R_AXIS,
    HUD_R_POSITION_LAYOUT,
    HUD_R_POSITION_READ,
    HUD_R_POSITION_DECODE,
    HUD_R_DEGENERATE,
    HUD_R_TARGET,
    HUD_R_UPLOAD,
    HUD_R_DRAW,
    HUD_R_COUNT
};
static const char *const hud_reject_names[HUD_R_COUNT] = {
    "descriptor layout", "topology header", "camera parameters", "model matrix",
    "camera/matrix validation", "topology read/decode", "topology allocation",
    "position header unreadable", "unsupported position format", "unsupported position axis",
    "position layout invalid", "position stream unreadable", "position decode/allocation",
    "no nondegenerate triangles", "debug target allocation", "command segment/upload allocation",
    "native debug draw"};
enum hud_filter_kind { HUD_F_PASS,
                       HUD_F_VIEW,
                       HUD_F_ROOT,
                       HUD_F_GROUPS,
                       HUD_F_STATE,
                       HUD_F_INDIRECT,
                       HUD_F_COUNT };
/* Pass buckets: 0..8 color targets, depth yes/no, viewport class:
 * 2560x1440, 2048x2048, other, or absent. Separate direct/indirect. */
#define HUD_PASS_COUNT (9u * 2u * 4u)
#define HUD_FORMAT_COUNT 1024u
static atomic_uint_fast64_t hud_reasons[HUD_R_COUNT], hud_filters[HUD_F_COUNT];
static atomic_uint_fast64_t hud_passes[2][HUD_PASS_COUNT];
static atomic_uint_fast64_t hud_formats[HUD_FORMAT_COUNT], hud_bad_formats[HUD_FORMAT_COUNT];
struct hud_sample {
    uint64_t mesh, indirect, candidates, rejected, indirect_recorded;
    uint64_t reasons[HUD_R_COUNT], filters[HUD_F_COUNT];
    uint64_t passes[2][HUD_PASS_COUNT];
    uint64_t formats[HUD_FORMAT_COUNT], bad_formats[HUD_FORMAT_COUNT];
};
static unsigned hud_pass_index(unsigned rt, bool depth, unsigned view)
{
    return ((rt > 8 ? 8 : rt) * 2u + (unsigned)depth) * 4u + view;
}
static struct hud_sample hud_previous;
/* All following presentation statistics are protected by present_lock. */
static uint64_t hud_rate_start, hud_rate_frames, hud_previous_present;
static double hud_fps, hud_ms;
static uint64_t hud_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}
static void hud_present_completed(uint64_t now)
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
static struct hud_sample hud_read_sample(void)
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
#define GEOMETRY_WIDTH 2560u
#define GEOMETRY_HEIGHT 1440u

static bool geometry_debug_targets(struct vulkan_image_backing **color,
                                   struct vulkan_image_backing **depth)
{
    static bool failed;
    pthread_mutex_lock(&geometry_target_lock);
    if (!geometry_color && !failed) {
        struct vulkan_image_desc desc = {.address = UINT64_MAX,
                                         .width = GEOMETRY_WIDTH,
                                         .height = GEOMETRY_HEIGHT,
                                         .format = 28,
                                         .flags = 1,
                                         .levels = 1,
                                         .layers = 1,
                                         .samples = 1};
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
static void command_segment_end_rendering(struct vulkan_command_segment *segment)
{
    if (segment->active_target) {
        vkCmdEndRendering(segment->command_buffer);
        segment->active_target = NULL;
        segment->active_depth = NULL;
    }
}
static bool queue_type_supported(unsigned t)
{
    return t == 0 || t == 2 || t == 3;
}
static void queue_destroy_presentation(struct xbox_command_queue *q);
static bool vulkan_begin_command_buffer(VkCommandPool *pool, VkCommandBuffer *cmd)
{
    VkCommandPoolCreateInfo p = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                 .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                 .queueFamilyIndex = vulkan.graphics_family};
    if (!VK(vkCreateCommandPool(vulkan.device, &p, NULL, pool)))
        return false;
    VkCommandBufferAllocateInfo a = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                     .commandPool = *pool,
                                     .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                     .commandBufferCount = 1};
    if (!VK(vkAllocateCommandBuffers(vulkan.device, &a, cmd)))
        return false;
    VkCommandBufferBeginInfo b = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                  .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    return VK(vkBeginCommandBuffer(*cmd, &b));
}
static bool vulkan_submit_command_buffers(VkQueue target_queue,
                                          uint32_t count,
                                          const VkCommandBuffer *cmds,
                                          VkFence fence,
                                          VkSemaphore signal)
{
    VkSubmitInfo s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                      .commandBufferCount = count,
                      .pCommandBuffers = cmds,
                      .signalSemaphoreCount = signal ? 1 : 0,
                      .pSignalSemaphores = signal ? &signal : NULL};
    pthread_mutex_lock(&queue_lock);
    bool ok = VK(vkQueueSubmit(target_queue, 1, &s, fence));
    pthread_mutex_unlock(&queue_lock);
    return ok;
}
static bool vulkan_submit_command_buffer(VkQueue target_queue, VkCommandBuffer cmd,
                                         VkFence fence, VkSemaphore signal)
{
    return vulkan_submit_command_buffers(target_queue, 1, &cmd, fence, signal);
}
static bool
vulkan_allocate_memory(VkMemoryRequirements req, VkMemoryPropertyFlags flags, VkDeviceMemory *out)
{
    for (unsigned i = 0; i < vulkan.memory_properties.memoryTypeCount; i++)
        if ((req.memoryTypeBits & (1u << i)) &&
            (vulkan.memory_properties.memoryTypes[i].propertyFlags & flags) == flags) {
            VkMemoryAllocateInfo a = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                      .allocationSize = req.size,
                                      .memoryTypeIndex = i};
            return VK(vkAllocateMemory(vulkan.device, &a, NULL, out));
        }
    return false;
}
static void upload_destroy(struct upload_page *p)
{
    if (p->cpu)
        vkUnmapMemory(vulkan.device, p->memory);
    if (p->buffer)
        vkDestroyBuffer(vulkan.device, p->buffer, NULL);
    if (p->memory)
        vkFreeMemory(vulkan.device, p->memory, NULL);
    free(p);
}
static struct upload_page *upload_new_kind(size_t n, bool geometry)
{
    struct upload_page *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    atomic_init(&p->refs, 1);
    p->size = n;
    p->geometry_dedicated = geometry;
    VkBufferCreateInfo b = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = n,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkMemoryRequirements req;
    if (!VK(vkCreateBuffer(vulkan.device, &b, NULL, &p->buffer)))
        goto fail;
    vkGetBufferMemoryRequirements(vulkan.device, p->buffer, &req);
    VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    bool allocated = false;
    if (geometry) {
        /* Prefer local memory only when the device exposes a coherent CPU
         * mapping. No extra copy or queue ownership transition is needed. */
        for (uint32_t i = 0; i < vulkan.memory_properties.memoryTypeCount; i++) {
            VkMemoryPropertyFlags flags = vulkan.memory_properties.memoryTypes[i].propertyFlags;
            if ((req.memoryTypeBits & (1u << i)) && (flags & (visible | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) == (visible | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = i};
                if (vkAllocateMemory(vulkan.device, &ai, NULL, &p->memory) == VK_SUCCESS) {
                    allocated = true;
                    break;
                }
                p->memory = VK_NULL_HANDLE;
            }
        }
    }
    if ((!allocated && !vulkan_allocate_memory(req, visible, &p->memory)) ||
        !VK(vkBindBufferMemory(vulkan.device, p->buffer, p->memory, 0)) ||
        !VK(vkMapMemory(vulkan.device, p->memory, 0, n, 0, (void **)&p->cpu)))
        goto fail;
    return p;
fail:
    upload_destroy(p);
    return NULL;
}
static void upload_retain(struct upload_page *p)
{
    atomic_fetch_add_explicit(&p->refs, 1, memory_order_relaxed);
}
static void upload_put(struct upload_page *p)
{
    if (!p || atomic_fetch_sub_explicit(&p->refs, 1, memory_order_acq_rel) != 1)
        return;
    pthread_mutex_lock(&pool_lock);
    if (!p->geometry_dedicated && p->size <= UPLOAD_CHUNK && pooled_bytes + p->size <= 64u * 1024u * 1024u) {
        p->used = 0;
        p->next = upload_pool;
        upload_pool = p;
        pooled_bytes += p->size;
        p = NULL;
    }
    pthread_mutex_unlock(&pool_lock);
    if (p)
        upload_destroy(p);
}
static struct upload_page *upload_get(size_t n)
{
    pthread_mutex_lock(&pool_lock);
    struct upload_page *p = NULL;
    if (n <= UPLOAD_CHUNK && upload_pool) {
        p = upload_pool;
        upload_pool = p->next;
        pooled_bytes -= p->size;
        p->next = NULL;
        atomic_store_explicit(&p->refs, 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&pool_lock);
    return p ? p : upload_new_kind(n > UPLOAD_CHUNK ? n : UPLOAD_CHUNK, false);
}
static void descriptor_put(struct descriptor_page *p)
{
    pthread_mutex_lock(&pool_lock);
    if (pooled_descriptors < 64 && vkResetDescriptorPool(vulkan.device, p->pool, 0) == VK_SUCCESS) {
        p->used = 0;
        p->next = descriptor_pool;
        descriptor_pool = p;
        pooled_descriptors++;
        p = NULL;
    }
    pthread_mutex_unlock(&pool_lock);
    if (p) {
        vkDestroyDescriptorPool(vulkan.device, p->pool, NULL);
        free(p);
    }
}
static struct descriptor_page *descriptor_get(void)
{
    pthread_mutex_lock(&pool_lock);
    struct descriptor_page *p = descriptor_pool;
    if (p) {
        descriptor_pool = p->next;
        p->next = NULL;
        pooled_descriptors--;
    }
    pthread_mutex_unlock(&pool_lock);
    if (p)
        return p;
    p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * SETS},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * SETS}};
    VkDescriptorPoolCreateInfo c = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                    .maxSets = SETS,
                                    .poolSizeCount = 2,
                                    .pPoolSizes = sizes};
    if (!VK(vkCreateDescriptorPool(vulkan.device, &c, NULL, &p->pool))) {
        free(p);
        return NULL;
    }
    return p;
}
static VkFormat vulkan_format_from_dxgi(unsigned f)
{
    switch (f) {
    case 2:
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 10:
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 11:
        return VK_FORMAT_R16G16B16A16_UNORM;
    case 16:
        return VK_FORMAT_R32G32_SFLOAT;
    case 24:
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 26:
        return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 28:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case 29:
        return VK_FORMAT_R8G8B8A8_SRGB;
    case 34:
        return VK_FORMAT_R16G16_SFLOAT;
    case 35:
        return VK_FORMAT_R16G16_UNORM;
    case 40:
        return VK_FORMAT_D32_SFLOAT;
    case 41:
        return VK_FORMAT_R32_SFLOAT;
    case 42:
        return VK_FORMAT_R32_UINT;
    case 45:
        return VK_FORMAT_D24_UNORM_S8_UINT;
    case 49:
        return VK_FORMAT_R8G8_UNORM;
    case 54:
        return VK_FORMAT_R16_SFLOAT;
    case 55:
        return VK_FORMAT_D16_UNORM;
    case 56:
        return VK_FORMAT_R16_UNORM;
    case 57:
        return VK_FORMAT_R16_UINT;
    case 58:
        return VK_FORMAT_R16_SNORM;
    case 61:
    case 65:
        return VK_FORMAT_R8_UNORM;
    case 71:
        return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case 72:
        return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case 74:
        return VK_FORMAT_BC2_UNORM_BLOCK;
    case 75:
        return VK_FORMAT_BC2_SRGB_BLOCK;
    case 77:
        return VK_FORMAT_BC3_UNORM_BLOCK;
    case 78:
        return VK_FORMAT_BC3_SRGB_BLOCK;
    case 80:
        return VK_FORMAT_BC4_UNORM_BLOCK;
    case 81:
        return VK_FORMAT_BC4_SNORM_BLOCK;
    case 83:
        return VK_FORMAT_BC5_UNORM_BLOCK;
    case 84:
        return VK_FORMAT_BC5_SNORM_BLOCK;
    case 87:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case 91:
        return VK_FORMAT_B8G8R8A8_SRGB;
    case 95:
        return VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case 96:
        return VK_FORMAT_BC6H_SFLOAT_BLOCK;
    case 98:
        return VK_FORMAT_BC7_UNORM_BLOCK;
    case 99:
        return VK_FORMAT_BC7_SRGB_BLOCK;
    case 3:
        return VK_FORMAT_R32G32B32A32_UINT;
    case 4:
        return VK_FORMAT_R32G32B32A32_SINT;
    case 12:
        return VK_FORMAT_R16G16B16A16_UINT;
    case 13:
        return VK_FORMAT_R16G16B16A16_SNORM;
    case 14:
        return VK_FORMAT_R16G16B16A16_SINT;
    case 17:
        return VK_FORMAT_R32G32_UINT;
    case 18:
        return VK_FORMAT_R32G32_SINT;
    case 25:
        return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case 30:
        return VK_FORMAT_R8G8B8A8_UINT;
    case 31:
        return VK_FORMAT_R8G8B8A8_SNORM;
    case 32:
        return VK_FORMAT_R8G8B8A8_SINT;
    case 36:
        return VK_FORMAT_R16G16_UINT;
    case 37:
        return VK_FORMAT_R16G16_SNORM;
    case 38:
        return VK_FORMAT_R16G16_SINT;
    case 43:
        return VK_FORMAT_R32_SINT;
    case 50:
        return VK_FORMAT_R8G8_UINT;
    case 51:
        return VK_FORMAT_R8G8_SNORM;
    case 52:
        return VK_FORMAT_R8G8_SINT;
    case 59:
        return VK_FORMAT_R16_SINT;
    case 62:
        return VK_FORMAT_R8_UINT;
    case 63:
        return VK_FORMAT_R8_SNORM;
    case 64:
        return VK_FORMAT_R8_SINT;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}
/* DXGI view compatibility families. Do not mix depth/stencil and color aspects. */
static unsigned dxgi_format_family(unsigned format)
{
    if (format >= 1 && format <= 4)
        return 1;
    if (format >= 9 && format <= 14)
        return 9;
    if (format >= 15 && format <= 18)
        return 15;
    if (format >= 23 && format <= 25)
        return 23;
    if (format >= 27 && format <= 32)
        return 27;
    if (format >= 33 && format <= 38)
        return 33;
    if (format == 39 || (format >= 41 && format <= 43))
        return 39;
    if (format >= 48 && format <= 52)
        return 48;
    if (format == 53 || (format >= 54 && format <= 59 && format != 55))
        return 53;
    if (format >= 60 && format <= 64)
        return 60;
    if (format >= 70 && format <= 72)
        return 70;
    if (format >= 73 && format <= 75)
        return 73;
    if (format >= 76 && format <= 78)
        return 76;
    if (format >= 79 && format <= 81)
        return 79;
    if (format >= 82 && format <= 84)
        return 82;
    if (format == 87 || format == 90 || format == 91)
        return 90;
    if (format >= 94 && format <= 96)
        return 94;
    if (format >= 97 && format <= 99)
        return 97;
    return 0;
}

static bool dxgi_views_compatible(unsigned resource_format, unsigned view_format)
{
    unsigned family = dxgi_format_family(resource_format);
    return resource_format == view_format ||
           (family != 0 && family == dxgi_format_family(view_format));
}

static bool vulkan_format_is_uint(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R32_UINT:
        return true;
    default:
        return false;
    }
}

static bool vulkan_format_is_sint(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R8_SINT:
        return true;
    default:
        return false;
    }
}

static bool vulkan_format_is_integer(VkFormat format)
{
    return vulkan_format_is_uint(format) || vulkan_format_is_sint(format);
}

static bool vulkan_format_is_srgb(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
    case VK_FORMAT_BC2_SRGB_BLOCK:
    case VK_FORMAT_BC3_SRGB_BLOCK:
    case VK_FORMAT_BC7_SRGB_BLOCK:
        return true;
    default:
        return false;
    }
}
static unsigned dxgi_format_block_bytes(unsigned f, bool *bc)
{
    *bc = false;
    switch (f) {
    case 71:
    case 72:
    case 80:
    case 81:
        *bc = true;
        return 8;
    case 74:
    case 75:
    case 77:
    case 78:
    case 83:
    case 84:
    case 95:
    case 96:
    case 98:
    case 99:
        *bc = true;
        return 16;
    case 62:
    case 63:
    case 64:
    case 61:
    case 65:
        return 1;
    case 50:
    case 51:
    case 52:
    case 59:
    case 49:
    case 55:
    case 54:
    case 56:
    case 57:
    case 58:
        return 2;
    case 3:
    case 4:
    case 2:
        return 16;
    case 12:
    case 13:
    case 14:
    case 17:
    case 18:
    case 10:
    case 11:
    case 16:
        return 8;
    case 24:
    case 25:
    case 30:
    case 31:
    case 32:
    case 36:
    case 37:
    case 38:
    case 43:
    case 26:
    case 28:
    case 29:
    case 34:
    case 35:
    case 40:
    case 41:
    case 42:
    case 45:
    case 87:
    case 91:
        return 4;
    default:
        return 0;
    }
}
static unsigned image_mip_extent(unsigned extent, unsigned mip)
{
    if (mip >= 32)
        return 1;
    extent >>= mip;
    return extent ? extent : 1;
}

static unsigned image_mip_count(const struct vulkan_image_desc *description)
{
    return description->levels ? description->levels : 1;
}

static bool image_mip_rows(const struct vulkan_image_desc *description, unsigned mip,
                           size_t *row_bytes, size_t *rows)
{
    bool compressed;
    unsigned bytes = dxgi_format_block_bytes(description->format, &compressed);
    if (!bytes || mip >= image_mip_count(description))
        return false;
    unsigned width = image_mip_extent(description->width, mip);
    unsigned height = image_mip_extent(description->height, mip);
    *row_bytes = (size_t)(compressed ? (width + 3u) / 4u : width) * bytes;
    *rows = compressed ? (height + 3u) / 4u : height;
    return *row_bytes && *rows <= MAX_IMAGE_BYTES / *row_bytes;
}

static VkImageSubresourceRange image_backing_subresource_range(const struct vulkan_image_backing *i)
{
    return (VkImageSubresourceRange){
        i->aspect, 0, i->desc.levels ? i->desc.levels : 1, 0, i->desc.layers ? i->desc.layers : 1};
}
static void vulkan_image_barrier(VkCommandBuffer c,
                                 struct vulkan_image_backing *i,
                                 VkImageLayout old,
                                 VkImageLayout new)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = old == VK_IMAGE_LAYOUT_UNDEFINED || old == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                             ? 0
                             : VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
        .dstAccessMask = new == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
                             ? 0
                             : VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
        .oldLayout = old,
        .newLayout = new,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = i->image,
        .subresourceRange = image_backing_subresource_range(i)};
    vkCmdPipelineBarrier(c,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0,
                         0,
                         NULL,
                         0,
                         NULL,
                         1,
                         &b);
}
static void vulkan_memory_barrier(VkCommandBuffer c)
{
    VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(c,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0,
                         1,
                         &b,
                         0,
                         NULL,
                         0,
                         NULL);
}
static VkImageView image_backing_create_view(struct vulkan_image_backing *i, VkComponentMapping m)
{
    VkImageView v = VK_NULL_HANDLE;
    VkImageViewCreateInfo c = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                               .image = i->image,
                               .viewType = VK_IMAGE_VIEW_TYPE_2D,
                               .format = i->format,
                               .components = m,
                               .subresourceRange = {i->aspect, 0, 1, 0, 1}};
    if (!VK(vkCreateImageView(vulkan.device, &c, NULL, &v)))
        return VK_NULL_HANDLE;
    return v;
}
static bool image_initialize(struct vulkan_image_backing *i, bool clear)
{
    VkCommandBuffer cmd;
    if (!vulkan_begin_command_buffer(&i->init_pool, &cmd))
        return false;
    vulkan_image_barrier(cmd, i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    if (clear) {
        VkImageSubresourceRange rr = image_backing_subresource_range(i);
        if (i->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
            VkClearDepthStencilValue d = {0.0f, 0}; /* reverse-Z debug depth */
            vkCmdClearDepthStencilImage(cmd, i->image, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &rr);
        } else {
            VkClearColorValue c = {{0, 0, 0, 0}};
            vkCmdClearColorImage(cmd, i->image, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &rr);
        }
    }
    if (!VK(vkEndCommandBuffer(cmd)))
        return false;
    VkFenceCreateInfo f = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    if (!VK(vkCreateFence(vulkan.device, &f, NULL, &fence)))
        return false;
    if (!vulkan_submit_command_buffer(vulkan.graphics_queue, cmd, fence, VK_NULL_HANDLE)) {
        vkDestroyFence(vulkan.device, fence, NULL);
        return false;
    }
    i->init_fence = fence;
    return true;
}
static struct vulkan_image_backing *
image_backing_create(const struct vulkan_image_desc *description)
{
    if (!vulkan.device || !description || !description->width || !description->height ||
        description->width > vulkan.physical_properties.limits.maxImageDimension2D ||
        description->height > vulkan.physical_properties.limits.maxImageDimension2D ||
        description->layers > 1)
        return NULL;
    VkFormat f = vulkan_format_from_dxgi(description->format);
    if (!f)
        return NULL;
    struct vulkan_image_backing *i = calloc(1, sizeof(*i));
    if (!i)
        return NULL;
    atomic_init(&i->refs, 1);
    atomic_init(&i->copy_recorded, false);
    atomic_init(&i->present_seen, false);
    i->desc = *description;
    i->desc.levels = image_mip_count(description);
    i->format = f;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vulkan.physical_device, f, &fp);
    i->linear_filter =
        (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    i->aspect = description->flags & 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    if (f == VK_FORMAT_D24_UNORM_S8_UINT)
        i->aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (description->flags & 2)
        use |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else {
        use |= VK_IMAGE_USAGE_SAMPLED_BIT;
        if (description->flags & 1)
            use |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if ((description->flags & 4) &&
            (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
            use |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    i->mutable_format = description->mutable_views &&
                        i->aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
                        dxgi_format_family(description->format) != 0;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                            .flags = i->mutable_format ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                            .imageType = VK_IMAGE_TYPE_2D,
                            .format = f,
                            .extent = {description->width, description->height, 1},
                            .mipLevels = description->levels ? description->levels : 1,
                            .arrayLayers = 1,
                            .samples =
                                description->samples ? description->samples : VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = use,
                            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImageFormatProperties ip;
    VkResult format_result = vkGetPhysicalDeviceImageFormatProperties(
        vulkan.physical_device, f, ci.imageType, ci.tiling, use, ci.flags, &ip);
    if (format_result == VK_ERROR_FORMAT_NOT_SUPPORTED && i->mutable_format) {
        ci.flags = 0;
        i->mutable_format = false;
        format_result = vkGetPhysicalDeviceImageFormatProperties(
            vulkan.physical_device, f, ci.imageType, ci.tiling, use, ci.flags, &ip);
    }
    if (format_result != VK_SUCCESS ||
        !(ip.sampleCounts & ci.samples) || ci.mipLevels > ip.maxMipLevels ||
        description->width > ip.maxExtent.width || description->height > ip.maxExtent.height)
        goto fail;
    VkMemoryRequirements req;
    if (!VK(vkCreateImage(vulkan.device, &ci, NULL, &i->image)))
        goto fail;
    vkGetImageMemoryRequirements(vulkan.device, i->image, &req);
    if (!vulkan_allocate_memory(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &i->memory) ||
        !VK(vkBindImageMemory(vulkan.device, i->image, i->memory, 0)))
        goto fail;
    if (description->flags & 3) {
        i->attachment = image_backing_create_view(i, (VkComponentMapping){0, 0, 0, 0});
        if (!i->attachment)
            goto fail;
    }
    if (!image_initialize(i, description->address == UINT64_MAX))
        goto fail;
    return i;
fail:
    image_backing_release(i);
    return NULL;
}
static void image_backing_retain(struct vulkan_image_backing *i)
{
    if (i)
        atomic_fetch_add_explicit(&i->refs, 1, memory_order_relaxed);
}
static void image_backing_release(struct vulkan_image_backing *i)
{
    if (!i || atomic_fetch_sub_explicit(&i->refs, 1, memory_order_acq_rel) != 1)
        return;
    if (i->init_fence) {
        vkWaitForFences(vulkan.device, 1, &i->init_fence, VK_TRUE, UINT64_MAX);
        vkDestroyFence(vulkan.device, i->init_fence, NULL);
    }
    if (i->init_pool)
        vkDestroyCommandPool(vulkan.device, i->init_pool, NULL);
    while (i->views) {
        struct view_entry *v = i->views;
        i->views = v->next;
        vkDestroyImageView(vulkan.device, v->view, NULL);
        free(v);
    }
    if (i->attachment)
        vkDestroyImageView(vulkan.device, i->attachment, NULL);
    if (i->image && !i->swap)
        vkDestroyImage(vulkan.device, i->image, NULL);
    if (i->memory)
        vkFreeMemory(vulkan.device, i->memory, NULL);
    free(i);
}
static VkFormat sampled_image_format(const struct vulkan_sampled_image *binding)
{
    if (!binding->image)
        return dummy_texture ? dummy_texture->format : VK_FORMAT_UNDEFINED;
    return binding->view_format ? vulkan_format_from_dxgi(binding->view_format)
                                : binding->image->format;
}

static VkImageView sample_view(const struct vulkan_sampled_image *binding)
{
    struct vulkan_image_backing *image = binding->image ? binding->image : dummy_texture;
    VkFormat format = sampled_image_format(binding);
    unsigned first = binding->first_mip;
    unsigned count = binding->mip_count ? binding->mip_count : 1;
    unsigned mapping = binding->mapping ? binding->mapping : 0x1688u;

    if (!image || image->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !format ||
        image->desc.samples > 1 || first >= image->desc.levels ||
        count > image->desc.levels - first ||
        (format != image->format &&
         (!image->mutable_format ||
          !dxgi_views_compatible(image->desc.format, binding->view_format))))
        return VK_NULL_HANDLE;

    pthread_mutex_lock(&view_lock);
    for (struct view_entry *entry = image->views; entry; entry = entry->next) {
        if (entry->mapping == mapping && entry->format == format &&
            entry->first_mip == first && entry->mip_count == count) {
            pthread_mutex_unlock(&view_lock);
            return entry->view;
        }
    }

    VkFormatProperties properties;
    vkGetPhysicalDeviceFormatProperties(vulkan.physical_device, format, &properties);
    if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        pthread_mutex_unlock(&view_lock);
        return VK_NULL_HANDLE;
    }

    static const VkComponentSwizzle swizzles[] = {
        VK_COMPONENT_SWIZZLE_R,
        VK_COMPONENT_SWIZZLE_G,
        VK_COMPONENT_SWIZZLE_B,
        VK_COMPONENT_SWIZZLE_A,
        VK_COMPONENT_SWIZZLE_ZERO,
        VK_COMPONENT_SWIZZLE_ONE,
    };
    VkComponentSwizzle selectors[4];
    for (unsigned index = 0; index < 4; ++index) {
        unsigned selector = (mapping >> (index * 3)) & 7u;
        selectors[index] = selector < 6 ? swizzles[selector] : VK_COMPONENT_SWIZZLE_ZERO;
        if (image->desc.format == 65) {
            if (selector < 3)
                selectors[index] = VK_COMPONENT_SWIZZLE_ZERO;
            else if (selector == 3)
                selectors[index] = VK_COMPONENT_SWIZZLE_R;
        }
    }

    /* A sampled sRGB view must not inherit storage-image usage. */
    VkImageViewUsageCreateInfo usage = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
    };
    VkImageViewCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = &usage,
        .image = image->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .components = {selectors[0], selectors[1], selectors[2], selectors[3]},
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, first, count, 0, 1},
    };
    struct view_entry *entry = calloc(1, sizeof(*entry));
    VkImageView view = VK_NULL_HANDLE;
    if (entry) {
        if (VK(vkCreateImageView(vulkan.device, &info, NULL, &view))) {
            entry->mapping = mapping;
            entry->format = format;
            entry->first_mip = first;
            entry->mip_count = count;
            entry->view = view;
            entry->next = image->views;
            image->views = entry;
        } else {
            free(entry);
            view = VK_NULL_HANDLE;
        }
    }
    pthread_mutex_unlock(&view_lock);
    return view;
}

static bool vulkan_create_replacement_layout(void)
{
    VkDescriptorSetLayoutBinding b[5] = {0};
    for (unsigned i = 0; i < 5; i++) {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].descriptorType =
            i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].stageFlags = i < 3 ? VK_SHADER_STAGE_FRAGMENT_BIT
                                : VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo sl = {.sType =
                                              VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .bindingCount = 5,
                                          .pBindings = b};
    if (!VK(vkCreateDescriptorSetLayout(vulkan.device, &sl, NULL, &vulkan.replacement_set_layout)))
        return false;
    VkPushConstantRange pc = {.stageFlags =
                                  VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                              .offset = 0,
                              .size = 48};
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .setLayoutCount = 1,
                                     .pSetLayouts = &vulkan.replacement_set_layout,
                                     .pushConstantRangeCount = 1,
                                     .pPushConstantRanges = &pc};
    if (!VK(vkCreatePipelineLayout(vulkan.device, &pl, NULL, &vulkan.replacement_pipeline_layout)))
        return false;
    VkShaderModuleCreateInfo sm = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                   .codeSize = sizeof(replacement_vs),
                                   .pCode = replacement_vs};
    /* Refuse an old embedded vertex shader: the packed geometry ABI has a
     * magic constant that must appear as an OpConstant in the SPIR-V. */
    bool packed_shader_abi = false;
    for (size_t i = 5; i < sizeof(replacement_vs) / sizeof(replacement_vs[0]);) {
        uint32_t instruction = replacement_vs[i];
        unsigned words = instruction >> 16;
        if (!words || words > sizeof(replacement_vs) / sizeof(replacement_vs[0]) - i)
            break;
        if ((instruction & 0xffffu) == 43u && words == 4u &&
            replacement_vs[i + 3] == 0x52414745u)
            packed_shader_abi = true;
        i += words;
    }
    if (!packed_shader_abi) {
        log_err("[native] stale replacement vertex shader; rebuild replacement_vs.spv");
        return false;
    }
    if (!VK(vkCreateShaderModule(vulkan.device, &sm, NULL, &vulkan.replacement_vertex_module)))
        return false;
    sm.codeSize = sizeof(replacement_ps);
    sm.pCode = replacement_ps;
    if (!VK(vkCreateShaderModule(vulkan.device, &sm, NULL, &vulkan.replacement_fragment_module)))
        return false;
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                              .magFilter = VK_FILTER_LINEAR,
                              .minFilter = VK_FILTER_LINEAR,
                              .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .maxLod = VK_LOD_CLAMP_NONE};
    VkPipelineCacheCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    if (!VK(vkCreateSampler(vulkan.device, &si, NULL, &vulkan.linear_sampler)))
        return false;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    return VK(vkCreateSampler(vulkan.device, &si, NULL, &vulkan.nearest_sampler)) &&
           VK(vkCreatePipelineCache(vulkan.device, &pi, NULL, &vulkan.pipeline_cache));
}
static bool vulkan_initialize(void)
{
    pthread_mutex_lock(&init_lock);
    if (vulkan.device || init_failed) {
        bool ok = vulkan.device && !init_failed;
        pthread_mutex_unlock(&init_lock);
        return ok;
    }
    window_debug_mode = guest_window_geometry_debug_mode;
    if (!window_debug_mode) {
        void *p = dlsym(RTLD_DEFAULT, "guest_window_geometry_debug_mode");
        memcpy(&window_debug_mode, &p, sizeof(p));
    }
    const char *debug_env = getenv("LOADER_D3D12_GEOMETRY_DEBUG");
    if (debug_env && debug_env[0] >= '1' && debug_env[0] <= '5' && !debug_env[1])
        geometry_debug_initial_mode = (unsigned)(debug_env[0] - '0');
    window_axis_config = guest_window_geometry_axis_config;
    if (!window_axis_config) {
        void *p = dlsym(RTLD_DEFAULT, "guest_window_geometry_axis_config");
        memcpy(&window_axis_config, &p, sizeof(p));
    }
    window_debug_hud = guest_window_debug_hud_enabled;
    if (!window_debug_hud) {
        void *p = dlsym(RTLD_DEFAULT, "guest_window_debug_hud_enabled");
        memcpy(&window_debug_hud, &p, sizeof(p));
    }
    const char *hud_env = getenv("LOADER_D3D12_HUD");
    debug_hud_initial = !(hud_env && strcmp(hud_env, "0") == 0);
    window_extensions = guest_window_vulkan_extensions;
    window_surface = guest_window_vulkan_surface;
    if (!window_extensions) {
        void *p = dlsym(RTLD_DEFAULT, "guest_window_vulkan_extensions");
        memcpy(&window_extensions, &p, sizeof(p));
    }
    if (!window_surface) {
        void *p = dlsym(RTLD_DEFAULT, "guest_window_vulkan_surface");
        memcpy(&window_surface, &p, sizeof(p));
    }
    const char *const *ext = NULL;
    uint32_t n = 0;
    if (!window_extensions || !window_extensions(&ext, &n))
        goto fail;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "loader",
                             .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                               .pApplicationInfo = &app,
                               .enabledExtensionCount = n,
                               .ppEnabledExtensionNames = ext};
    if (!VK(vkCreateInstance(&ci, NULL, &vulkan.instance)))
        goto fail;
    if (!VK(vkEnumeratePhysicalDevices(vulkan.instance, &n, NULL)) || !n)
        goto fail;
    VkPhysicalDevice *devices = calloc(n, sizeof(*devices));
    if (!devices)
        goto fail;
    if (!VK(vkEnumeratePhysicalDevices(vulkan.instance, &n, devices))) {
        free(devices);
        goto fail;
    }
    int best = -1;
    for (unsigned i = 0; i < n; i++) {
        VkPhysicalDeviceProperties pr;
        vkGetPhysicalDeviceProperties(devices[i], &pr);
        if (pr.apiVersion < VK_API_VERSION_1_3)
            continue;
        VkPhysicalDeviceVulkan13Features f13 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                       .pNext = &f13};
        vkGetPhysicalDeviceFeatures2(devices[i], &f);
        if (!f13.dynamicRendering)
            continue;
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &qn, NULL);
        VkQueueFamilyProperties *qp = calloc(qn, sizeof(*qp));
        if (!qp)
            continue;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &qn, qp);
        for (unsigned j = 0; j < qn; j++)
            if ((qp[j].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                int score = pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
                if (score > best) {
                    best = score;
                    vulkan.physical_device = devices[i];
                    vulkan.graphics_family = j;
                    vulkan.physical_properties = pr;
                }
                break;
            }
        free(qp);
    }
    free(devices);
    if (!vulkan.physical_device)
        goto fail;
    vkGetPhysicalDeviceMemoryProperties(vulkan.physical_device, &vulkan.memory_properties);
    VkPhysicalDeviceFeatures supported;
    vkGetPhysicalDeviceFeatures(vulkan.physical_device, &supported);
    VkPhysicalDeviceFeatures features = {.textureCompressionBC = supported.textureCompressionBC,
                                         .robustBufferAccess = supported.robustBufferAccess};
    float priority = 1;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                  .queueFamilyIndex = vulkan.graphics_family,
                                  .queueCount = 1,
                                  .pQueuePriorities = &priority};
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .dynamicRendering = VK_TRUE};
    const char *de[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                             .pNext = &f13,
                             .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qi,
                             .enabledExtensionCount = 1,
                             .ppEnabledExtensionNames = de,
                             .pEnabledFeatures = &features};
    if (!VK(vkCreateDevice(vulkan.physical_device, &dc, NULL, &vulkan.device)))
        goto fail;
    vkGetDeviceQueue(vulkan.device, vulkan.graphics_family, 0, &vulkan.graphics_queue);
    if (!vulkan_create_replacement_layout())
        goto fail;
    struct vulkan_image_desc dd = {.address = UINT64_MAX,
                                   .width = 1,
                                   .height = 1,
                                   .format = 28,
                                   .levels = 1,
                                   .layers = 1,
                                   .samples = 1};
    dummy_texture = image_backing_create(&dd);
    if (!dummy_texture)
        goto fail;
    log_info("[native] raw Vulkan device ready: %s (%s)",
             vulkan.physical_properties.deviceName,
             "WSI");
    pthread_mutex_unlock(&init_lock);
    return true;
fail:
    init_failed = true;
    log_err("[native] Vulkan initialization failed");
    pthread_mutex_unlock(&init_lock);
    return false;
}
static bool command_segment_retain_image(struct vulkan_command_segment *segment,
                                         struct vulkan_image_backing *i)
{
    if (!i)
        return true;
    for (struct image_ref *p = segment->images; p; p = p->next)
        if (p->image == i)
            return true;
    struct image_ref *p = malloc(sizeof(*p));
    if (!p)
        return false;
    image_backing_retain(i);
    p->image = i;
    p->next = segment->images;
    segment->images = p;
    return true;
}
static void cache_drop(unsigned i)
{
    struct tex_entry *e = &textures[i];
    if (!e->image)
        return;
    texture_bytes -= e->bytes;
    free(e->raw);
    image_backing_release(e->image);
    memset(e, 0, sizeof(*e));
}
static void cache_finish(struct vulkan_command_segment *segment, bool ok)
{
    pthread_mutex_lock(&cache_lock);
    for (unsigned i = 0; i < CACHE_SLOTS; i++)
        if (textures[i].creator == segment) {
            if (ok)
                textures[i].creator = NULL;
            else
                cache_drop(i);
        }
    pthread_mutex_unlock(&cache_lock);
}
static struct vulkan_command_segment *command_segment_create(unsigned type)
{
    if (!vulkan.device || !queue_type_supported(type))
        return NULL;
    struct vulkan_command_segment *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    atomic_init(&r->refs, 1);
    r->type = type;
    if (!vulkan_begin_command_buffer(&r->pool, &r->command_buffer)) {
        command_segment_release(r);
        return NULL;
    }
    return r;
}
static void command_segment_retain(struct vulkan_command_segment *segment)
{
    if (segment)
        atomic_fetch_add_explicit(&segment->refs, 1, memory_order_relaxed);
}
static void command_segment_release(struct vulkan_command_segment *segment)
{
    if (!segment || atomic_fetch_sub_explicit(&segment->refs, 1, memory_order_acq_rel) != 1)
        return;
    cache_finish(segment, segment->complete);
    skin_release_segment(segment);
    command_segment_release(segment->skin_preamble);
    while (segment->skin_uploads) {
        struct upload_page *p = segment->skin_uploads;
        segment->skin_uploads = p->next;
        upload_put(p);
    }
    if (segment->pool)
        vkDestroyCommandPool(vulkan.device, segment->pool, NULL);
    while (segment->uploads) {
        struct upload_page *p = segment->uploads;
        segment->uploads = p->next;
        upload_put(p);
    }
    while (segment->reads) {
        struct pending_read *p = segment->reads;
        segment->reads = p->next;
        free(p);
    }
    while (segment->ranges) {
        struct uploaded_range *p = segment->ranges;
        segment->ranges = p->next;
        free(p);
    }
    while (segment->descriptors) {
        struct descriptor_page *p = segment->descriptors;
        segment->descriptors = p->next;
        descriptor_put(p);
    }
    while (segment->images) {
        struct image_ref *p = segment->images;
        segment->images = p->next;
        image_backing_release(p->image);
        free(p);
    }
    free(segment);
}
static bool command_segment_close(struct vulkan_command_segment *segment)
{
    if (!segment)
        return true;
    if (!segment->closed) {
        command_segment_end_rendering(segment);
        segment->closed = VK(vkEndCommandBuffer(segment->command_buffer));
    }
    return segment->closed;
}
/* va is an opaque nonzero token: CPU address of this record's upload slice,
 * never a guest address or a Vulkan device address. Descriptor offsets are
 * resolved against the owning upload page. */
static struct vulkan_upload_slice command_segment_upload_from(struct vulkan_command_segment *segment,
                                                              struct upload_page **pages, size_t n)
{
    struct vulkan_upload_slice fail = {0};
    if (!segment || !n || n > MAX_IMAGE_BYTES || segment->closed ||
        n > vulkan.physical_properties.limits.maxStorageBufferRange)
        return fail;
    size_t a = vulkan.physical_properties.limits.minStorageBufferOffsetAlignment;
    if (a < 512)
        a = 512;
    size_t aligned = (n + a - 1) & ~(a - 1);
    struct upload_page *p = *pages;
    if (!p || aligned > p->size - p->used) {
        p = upload_get(aligned);
        if (!p)
            return fail;
        p->next = *pages;
        *pages = p;
    }
    struct vulkan_upload_slice b = {
        .va = (uintptr_t)(p->cpu + p->used), .size = (uint32_t)n, .cpu = p->cpu + p->used};
    memset(b.cpu, 0, aligned);
    p->used += aligned;
    return b;
}
static struct vulkan_upload_slice command_segment_upload(struct vulkan_command_segment *segment,
                                                         size_t n)
{
    return segment ? command_segment_upload_from(segment, &segment->uploads, n) : (struct vulkan_upload_slice){0};
}
static bool command_segment_defer_read(struct vulkan_command_segment *segment,
                                       void *ctx,
                                       guest_memory_read_fn read,
                                       uint64_t va,
                                       void *dest,
                                       size_t bytes)
{
    if (!segment || !read || !va || !dest || !bytes)
        return false;
    struct pending_read *p = malloc(sizeof(*p));
    if (!p)
        return false;
    *p = (struct pending_read){
        .ctx = ctx, .read = read, .va = va, .dest = dest, .bytes = bytes, .next = segment->reads};
    segment->reads = p;
    return true;
}
static struct vulkan_upload_slice
command_segment_upload_guest(struct vulkan_command_segment *segment,
                             void *ctx,
                             guest_memory_read_fn read,
                             uint64_t va,
                             size_t n)
{
    if (!segment || !va || !n)
        return (struct vulkan_upload_slice){0};
    for (struct uploaded_range *p = segment->ranges; p; p = p->next)
        if (p->ctx == ctx && p->va == va && p->bytes == n && p->read == read)
            return p->buffer;
    struct vulkan_upload_slice b = command_segment_upload(segment, n);
    if (!b.va || !command_segment_defer_read(segment, ctx, read, va, b.cpu, n))
        return (struct vulkan_upload_slice){0};
    struct uploaded_range *p = malloc(sizeof(*p));
    if (p) {
        *p = (struct uploaded_range){ctx, read, va, n, b, segment->ranges};
        segment->ranges = p;
    }
    return b;
}
static bool upload_rows_later(struct vulkan_command_segment *segment,
                              void *ctx,
                              guest_memory_read_fn read,
                              uint64_t va,
                              void *dst,
                              size_t bytes,
                              size_t rows,
                              size_t sp,
                              size_t dp)
{
    if (!command_segment_defer_read(segment, ctx, read, va, dst, bytes))
        return false;
    segment->reads->rows = rows;
    segment->reads->source_pitch = sp;
    segment->reads->dest_pitch = dp;
    return true;
}
static bool run_pending_read(struct pending_read *p)
{
    if (p->tile_mode) {
        if (!p->element_bytes || !p->tile_width || !p->tile_height || !p->tile_columns ||
            !p->tile_bytes || p->tiled_footprint < p->element_bytes ||
            p->tiled_footprint > MAX_IMAGE_BYTES || p->bytes % p->element_bytes)
            return false;
        unsigned char *raw = malloc(p->tiled_footprint);
        if (!raw)
            return false;
        bool ok = p->read(p->ctx, p->va, raw, p->tiled_footprint);
        unsigned elements = (unsigned)(p->bytes / p->element_bytes);
        for (size_t y = 0; y < p->rows && ok; ++y) {
            for (unsigned x = 0; x < elements; ++x) {
                unsigned sx = p->source_x + x;
                unsigned sy = p->source_y + (unsigned)y;
                size_t position = ((size_t)(sy / p->tile_height) * p->tile_columns +
                                   sx / p->tile_width) *
                                      p->tile_bytes +
                                  ui_tile_offset(p->tile_mode, p->element_bytes, true, sx, sy);
                if (position > p->tiled_footprint - p->element_bytes) {
                    ok = false;
                    break;
                }
                memcpy((char *)p->dest + y * p->dest_pitch + (size_t)x * p->element_bytes,
                       raw + position, p->element_bytes);
            }
        }
        free(raw);
        return ok;
    }
    if (!p->rows)
        return p->read(p->ctx, p->va, p->dest, p->bytes);
    if (p->source_pitch == p->dest_pitch && p->bytes == p->source_pitch)
        return p->read(p->ctx, p->va, p->dest, p->bytes * p->rows);
    size_t n = (p->rows - 1) * p->source_pitch + p->bytes;
    if (n > MAX_IMAGE_BYTES)
        return false;
    unsigned char *tmp = malloc(n);
    if (!tmp)
        return false;
    bool ok = p->read(p->ctx, p->va, tmp, n);
    if (ok)
        for (size_t y = 0; y < p->rows; y++)
            memcpy(
                (unsigned char *)p->dest + y * p->dest_pitch, tmp + y * p->source_pitch, p->bytes);
    free(tmp);
    return ok;
}
static struct upload_page *
upload_owner(struct vulkan_command_segment *segment, const void *ptr, size_t *off)
{
    uintptr_t a = (uintptr_t)ptr;
    struct upload_page *heads[] = {segment->uploads, segment->skin_uploads};
    for (unsigned i = 0; i < 2; ++i)
        for (struct upload_page *p = heads[i]; p; p = p->next) {
            uintptr_t b = (uintptr_t)p->cpu;
            if (a >= b && a - b < p->size) {
                *off = a - b;
                return p;
            }
        }
    for (struct skin_page_ref *r = segment->skin_page_refs; r; r = r->next) {
        uintptr_t b = (uintptr_t)r->page->cpu;
        if (a >= b && a - b < r->page->size) {
            *off = a - b;
            return r->page;
        }
    }
    return NULL;
}
static bool command_segment_upload_image_region(struct vulkan_command_segment *segment,
                                                struct vulkan_image_backing *image,
                                                unsigned mip, unsigned x, unsigned y,
                                                unsigned width, unsigned height,
                                                const void *raw, size_t source_pitch,
                                                void *context, guest_memory_read_fn read,
                                                uint64_t address)
{
    if (!segment || segment->closed || !image || image->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        image->desc.samples > 1 || mip >= image_mip_count(&image->desc) || !width || !height)
        return false;
    unsigned mip_width = image_mip_extent(image->desc.width, mip);
    unsigned mip_height = image_mip_extent(image->desc.height, mip);
    if (x > mip_width || width > mip_width - x || y > mip_height || height > mip_height - y)
        return false;
    bool compressed;
    unsigned bytes = dxgi_format_block_bytes(image->desc.format, &compressed);
    if (!bytes || (compressed && ((x & 3u) || (y & 3u) ||
                                  ((width & 3u) && x + width != mip_width) ||
                                  ((height & 3u) && y + height != mip_height))))
        return false;
    size_t row = (size_t)(compressed ? (width + 3u) / 4u : width) * bytes;
    size_t rows = compressed ? (height + 3u) / 4u : height;
    if (!row || source_pitch < row || rows > MAX_IMAGE_BYTES / row ||
        (rows - 1) > (MAX_IMAGE_BYTES - row) / source_pitch)
        return false;
    struct vulkan_upload_slice upload = command_segment_upload(segment, row * rows);
    if (!upload.va)
        return false;
    size_t offset;
    struct upload_page *page = upload_owner(segment, upload.cpu, &offset);
    if (!page || !command_segment_retain_image(segment, image))
        return false;
    if (raw) {
        for (size_t index = 0; index < rows; ++index)
            memcpy((char *)upload.cpu + index * row,
                   (const char *)raw + index * source_pitch, row);
    } else if (!upload_rows_later(segment, context, read, address, upload.cpu,
                                  row, rows, source_pitch, row)) {
        return false;
    }
    VkBufferImageCopy copy = {
        .bufferOffset = offset,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1},
        .imageOffset = {(int32_t)x, (int32_t)y, 0},
        .imageExtent = {width, height, 1},
    };
    command_segment_end_rendering(segment);
    vulkan_memory_barrier(segment->command_buffer);
    vkCmdCopyBufferToImage(segment->command_buffer, page->buffer, image->image,
                           VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    vulkan_memory_barrier(segment->command_buffer);
    atomic_store_explicit(&image->copy_recorded, true, memory_order_release);
    segment->work = true;
    return true;
}

static bool texture_copy(struct vulkan_command_segment *segment,
                         struct vulkan_image_backing *image,
                         const void *raw,
                         size_t pitch,
                         void *context,
                         guest_memory_read_fn read,
                         uint64_t address)
{
    if (image_mip_count(&image->desc) != 1)
        return false;
    return command_segment_upload_image_region(segment, image, 0, 0, 0,
                                               image->desc.width, image->desc.height,
                                               raw, pitch, context, read, address);
}

/* The multi-level cache payload contains tightly packed levels, largest first.
 * Single-level callers may still supply a padded source pitch. */
static bool texture_payload_valid(const struct vulkan_image_desc *description,
                                  size_t length, size_t pitch)
{
    size_t total = 0;
    unsigned levels = image_mip_count(description);
    if (levels > 16)
        return false;
    for (unsigned mip = 0; mip < levels; ++mip) {
        size_t row, rows;
        if (!image_mip_rows(description, mip, &row, &rows))
            return false;
        if (levels == 1)
            return pitch >= row && length >= row && (rows - 1) <= (length - row) / pitch;
        if ((!mip && pitch != row) || total > length || rows > (length - total) / row)
            return false;
        total += row * rows;
    }
    return total == length;
}

static bool texture_upload_payload(struct vulkan_command_segment *segment,
                                   struct vulkan_image_backing *image,
                                   const void *raw, size_t length, size_t pitch)
{
    if (!texture_payload_valid(&image->desc, length, pitch))
        return false;
    unsigned levels = image_mip_count(&image->desc);
    if (levels == 1)
        return texture_copy(segment, image, raw, pitch, NULL, NULL, 0);
    size_t offset = 0;
    for (unsigned mip = 0; mip < levels; ++mip) {
        size_t row, rows;
        if (!image_mip_rows(&image->desc, mip, &row, &rows) ||
            !command_segment_upload_image_region(segment, image, mip, 0, 0,
                                                 image_mip_extent(image->desc.width, mip), image_mip_extent(image->desc.height, mip),
                                                 (const char *)raw + offset, row, NULL, NULL, 0))
            return false;
        offset += row * rows;
    }
    return true;
}

static bool same_image(const struct vulkan_image_desc *a, const struct vulkan_image_desc *b)
{
    return a->address == b->address && a->width == b->width && a->height == b->height &&
           a->format == b->format && a->levels == b->levels && a->layers == b->layers &&
           a->samples == b->samples && a->flags == b->flags &&
           a->mutable_views == b->mutable_views;
}
static struct vulkan_image_backing *
command_segment_texture(struct vulkan_command_segment *segment,
                        const struct vulkan_image_desc *description,
                        const void *raw,
                        size_t n,
                        size_t pitch)
{
    if (!segment || !description || !raw || !n || n > MAX_IMAGE_BYTES)
        return NULL;
    if (!texture_payload_valid(description, n, pitch))
        return NULL;
    pthread_mutex_lock(&cache_lock);
    for (unsigned i = 0; i < CACHE_SLOTS; i++) {
        struct tex_entry *e = &textures[i];
        if (e->image && (!e->creator || e->creator == segment) &&
            same_image(&e->image->desc, description) && e->bytes == n && e->pitch == pitch &&
            !memcmp(e->raw, raw, n)) {
            e->stamp = ++cache_clock;
            image_backing_retain(e->image);
            struct vulkan_image_backing *im = e->image;
            pthread_mutex_unlock(&cache_lock);
            return im;
        }
    }
    pthread_mutex_unlock(&cache_lock);
    struct vulkan_image_backing *im = image_backing_create(description);
    if (!im || !texture_upload_payload(segment, im, raw, n, pitch)) {
        image_backing_release(im);
        return NULL;
    }
    unsigned char *copy = malloc(n);
    if (copy) {
        memcpy(copy, raw, n);
        pthread_mutex_lock(&cache_lock);
        while (texture_bytes + n > CACHE_BYTES) {
            unsigned k = CACHE_SLOTS;
            for (unsigned i = 0; i < CACHE_SLOTS; i++)
                if (textures[i].image &&
                    (k == CACHE_SLOTS || textures[i].stamp < textures[k].stamp))
                    k = i;
            if (k == CACHE_SLOTS)
                break;
            cache_drop(k);
        }
        unsigned k = 0;
        for (unsigned i = 0; i < CACHE_SLOTS; i++) {
            if (!textures[i].image) {
                k = i;
                break;
            }
            if (textures[i].stamp < textures[k].stamp)
                k = i;
        }
        cache_drop(k);
        textures[k] = (struct tex_entry){im, copy, n, pitch, ++cache_clock, segment};
        image_backing_retain(im);
        texture_bytes += n;
        pthread_mutex_unlock(&cache_lock);
    }
    return im;
}
static struct vulkan_image_backing *
command_segment_dynamic_texture(struct vulkan_command_segment *segment,
                                const struct vulkan_image_desc *description,
                                void *ctx,
                                guest_memory_read_fn read,
                                uint64_t va,
                                size_t pitch)
{
    struct vulkan_image_backing *im = image_backing_create(description);
    if (!im || !texture_copy(segment, im, NULL, pitch, ctx, read, va)) {
        image_backing_release(im);
        return NULL;
    }
    return im;
}
static VkPipeline vulkan_get_replacement_pipeline(
    VkFormat rt, VkFormat ds, unsigned blend, unsigned topology, unsigned samples,
    bool alpha_target, bool reverse_z)
{
    pthread_mutex_lock(&pso_lock);
    for (struct pso_entry *e = psos; e; e = e->next)
        if (e->rt == rt && e->ds == ds && e->blend == blend && e->top == topology &&
            e->samples == samples && e->alpha_target == alpha_target && e->reverse_z == reverse_z) {
            pthread_mutex_unlock(&pso_lock);
            return e->pso;
        }
    struct pso_entry *e = calloc(1, sizeof(*e));
    if (!e) {
        pthread_mutex_unlock(&pso_lock);
        return VK_NULL_HANDLE;
    }
    static const VkPrimitiveTopology tops[] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
                                               VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
                                               VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                               VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
                                               VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                               VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkPipelineShaderStageCreateInfo stages[] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vulkan.replacement_vertex_module,
         .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vulkan.replacement_fragment_module,
         .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = tops[topology]};
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = samples};
    VkPipelineDepthStencilStateCreateInfo depth = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ds != VK_FORMAT_UNDEFINED,
        .depthWriteEnable = ds != VK_FORMAT_UNDEFINED,
        .depthCompareOp = reverse_z ? VK_COMPARE_OP_GREATER_OR_EQUAL : VK_COMPARE_OP_LESS_OR_EQUAL};
    VkPipelineColorBlendAttachmentState ba = {
        .blendEnable = blend != 2,
        .srcColorBlendFactor = blend == 1 ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = blend == 3 ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = 15};
    /* DXGI A8 is backed by Vulkan R8. Its stored red component represents
     * guest alpha, so use the guest alpha blend equation for that component.
     * Keep the fragment's alpha intact for SRC_ALPHA blend factors. */
    if (alpha_target) {
        ba.srcColorBlendFactor = ba.srcAlphaBlendFactor;
        ba.dstColorBlendFactor = ba.dstAlphaBlendFactor;
        ba.colorBlendOp = ba.alphaBlendOp;
        ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &ba};
    VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = states};
    VkPipelineRenderingCreateInfo render = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &rt,
        .depthAttachmentFormat = ds,
        .stencilAttachmentFormat = ds == VK_FORMAT_D24_UNORM_S8_UINT ? ds : VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                       .pNext = &render,
                                       .stageCount = 2,
                                       .pStages = stages,
                                       .pVertexInputState = &vi,
                                       .pInputAssemblyState = &ia,
                                       .pViewportState = &vp,
                                       .pRasterizationState = &rs,
                                       .pMultisampleState = &ms,
                                       .pDepthStencilState = &depth,
                                       .pColorBlendState = &cb,
                                       .pDynamicState = &dyn,
                                       .layout = vulkan.replacement_pipeline_layout};
    if (!VK(vkCreateGraphicsPipelines(
            vulkan.device, vulkan.pipeline_cache, 1, &pc, NULL, &e->pso))) {
        free(e);
        pthread_mutex_unlock(&pso_lock);
        return VK_NULL_HANDLE;
    }
    e->rt = rt;
    e->ds = ds;
    e->blend = blend;
    e->top = topology;
    e->samples = samples;
    e->alpha_target = alpha_target;
    e->reverse_z = reverse_z;
    e->next = psos;
    psos = e;
    pthread_mutex_unlock(&pso_lock);
    return e->pso;
}
static bool buffer_info(struct vulkan_command_segment *segment,
                        struct vulkan_upload_slice b,
                        VkDescriptorBufferInfo *info)
{
    size_t off;
    struct upload_page *p = upload_owner(segment, b.cpu, &off);
    if (!p || !b.size || b.size > p->size - off)
        return false;
    *info = (VkDescriptorBufferInfo){p->buffer, off, (b.size + 3u) & ~3u};
    return true;
}
static VkDescriptorSet command_segment_bind_descriptors(struct vulkan_command_segment *segment,
                                                        const struct vulkan_draw_parameters *draw)
{
    VkDescriptorImageInfo im[3];
    VkDescriptorBufferInfo buf[2];
    if (!buffer_info(segment, draw->vb, buf) || !buffer_info(segment, draw->constants, buf + 1))
        return VK_NULL_HANDLE;
    for (unsigned i = 0; i < 3; i++) {
        const struct vulkan_sampled_image *binding = &draw->textures[i];
        VkFormat format = sampled_image_format(binding);
        /* The current replacement shaders declare sampler2D, not usampler2D
         * or isampler2D. Never bind an incompatible numeric image type. */
        if (!format || vulkan_format_is_integer(format))
            return VK_NULL_HANDLE;
        VkImageView view = sample_view(binding);
        if (!view)
            return VK_NULL_HANDLE;
        struct vulkan_image_backing *image = binding->image ? binding->image : dummy_texture;
        bool linear = image->linear_filter;
        if (format != image->format) {
            VkFormatProperties properties;
            vkGetPhysicalDeviceFormatProperties(vulkan.physical_device, format, &properties);
            linear = (properties.optimalTilingFeatures &
                      VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        }
        im[i] = (VkDescriptorImageInfo){linear ? vulkan.linear_sampler : vulkan.nearest_sampler,
                                        view, VK_IMAGE_LAYOUT_GENERAL};
    }
    struct descriptor_page *p = segment->descriptors;
    if (!p || p->used >= SETS) {
        p = descriptor_get();
        if (!p)
            return VK_NULL_HANDLE;
        p->next = segment->descriptors;
        segment->descriptors = p;
    }
    VkDescriptorSetAllocateInfo a = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                     .descriptorPool = p->pool,
                                     .descriptorSetCount = 1,
                                     .pSetLayouts = &vulkan.replacement_set_layout};
    VkDescriptorSet set;
    if (!VK(vkAllocateDescriptorSets(vulkan.device, &a, &set)))
        return VK_NULL_HANDLE;
    p->used++;
    VkWriteDescriptorSet w[5] = {0};
    for (unsigned i = 0; i < 5; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType =
            i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        if (i < 3)
            w[i].pImageInfo = &im[i];
        else
            w[i].pBufferInfo = &buf[i - 3];
    }
    vkUpdateDescriptorSets(vulkan.device, 5, w, 0, NULL);
    return set;
}
static VkRect2D vulkan_clamp_rect(const struct vulkan_rect *rectangle, unsigned w, unsigned h)
{
    int64_t x = rectangle ? rectangle->left : 0, y = rectangle ? rectangle->top : 0,
            x1 = rectangle ? rectangle->right : (int64_t)w, y1 = rectangle ? rectangle->bottom : (int64_t)h;
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (x > w)
        x = w;
    if (y > h)
        y = h;
    if (x1 > (int64_t)w)
        x1 = w;
    if (y1 > (int64_t)h)
        y1 = h;
    if (x1 < x)
        x1 = x;
    if (y1 < y)
        y1 = y;
    return (VkRect2D){{(int32_t)x, (int32_t)y}, {(uint32_t)(x1 - x), (uint32_t)(y1 - y)}};
}
static VkRenderingAttachmentInfo image_backing_attachment(struct vulkan_image_backing *image)
{
    return (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                       .imageView = image->attachment,
                                       .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                       .loadOp = image->swap ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                                                             : VK_ATTACHMENT_LOAD_OP_LOAD,
                                       .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
}
static bool vulkan_record_draw(struct vulkan_command_segment *segment,
                               const struct vulkan_draw_parameters *draw)
{
    if (!segment || segment->closed || segment->type != 0 || !draw || !draw->target ||
        vulkan_format_is_integer(draw->target->format) ||
        !(draw->target->desc.flags & 1) || !draw->target->attachment || !draw->count ||
        !draw->instances || draw->topology < 1 || draw->topology > 5 ||
        (draw->depth && (!(draw->depth->desc.flags & 2) ||
                         draw->depth->desc.samples != draw->target->desc.samples ||
                         draw->depth->desc.width < draw->target->desc.width ||
                         draw->depth->desc.height < draw->target->desc.height)))
        return false;
    for (unsigned i = 0; i < 3; i++)
        if (draw->textures[i].image &&
            (draw->textures[i].image == draw->target || draw->textures[i].image->desc.samples > 1 ||
             !command_segment_retain_image(segment, draw->textures[i].image)))
            return false;
    if (!command_segment_retain_image(segment, draw->target) ||
        !command_segment_retain_image(segment, draw->depth))
        return false;
    size_t index_off = 0;
    struct upload_page *index_page = NULL;
    if (draw->indexed) {
        if (draw->index_format != 57 && draw->index_format != 42)
            return false;
        index_page = upload_owner(segment, draw->ib.cpu, &index_off);
        if (!index_page)
            return false;
    }
    size_t indirect_off = 0;
    struct upload_page *indirect_page = NULL;
    if (draw->indirect.va) {
        if (!draw->indexed || draw->indirect.size != sizeof(VkDrawIndexedIndirectCommand) ||
            draw->first_instance != 0)
            return false;
        indirect_page = upload_owner(segment, draw->indirect.cpu, &indirect_off);
        if (!indirect_page || indirect_off % 4u ||
            draw->indirect.size > indirect_page->size - indirect_off)
            return false;
    }
    bool alpha_target = draw->target->desc.format == 65;
    VkPipeline p = vulkan_get_replacement_pipeline(
        draw->target->format,
        draw->depth ? draw->depth->format : VK_FORMAT_UNDEFINED,
        draw->blend,
        draw->topology,
        draw->target->desc.samples ? draw->target->desc.samples : 1,
        alpha_target, draw->mode >= 20 && draw->mode <= 27);
    if (!p)
        return false;
    VkDescriptorSet set = command_segment_bind_descriptors(segment, draw);
    if (!set)
        return false;
    VkRect2D sc =
        vulkan_clamp_rect(&draw->scissor, draw->target->desc.width, draw->target->desc.height);
    if (!sc.extent.width || !sc.extent.height)
        return true;
    VkRenderingAttachmentInfo color = image_backing_attachment(draw->target), depth = {0};
    if (draw->depth)
        depth = image_backing_attachment(draw->depth);
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {draw->target->desc.width, draw->target->desc.height}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color,
        .pDepthAttachment = draw->depth ? &depth : NULL,
        .pStencilAttachment =
            draw->depth && (draw->depth->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? &depth : NULL};
    if (segment->active_target != draw->target || segment->active_depth != draw->depth) {
        command_segment_end_rendering(segment);
        vulkan_memory_barrier(segment->command_buffer);
        vkCmdBeginRendering(segment->command_buffer, &ri);
        segment->active_target = draw->target;
        segment->active_depth = draw->depth;
    }
    vkCmdBindPipeline(segment->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(segment->command_buffer,
                            VK_PIPELINE_BIND_POINT_GRAPHICS,
                            vulkan.replacement_pipeline_layout,
                            0,
                            1,
                            &set,
                            0,
                            NULL);
    /* The guest uses D3D clip-space Y. A negative viewport performs the one
     * required Y flip without rewriting original vertex streams. */
    VkViewport vp = {draw->viewport.x,
                     draw->viewport.y + draw->viewport.h,
                     draw->viewport.w,
                     -draw->viewport.h,
                     draw->viewport.minz,
                     draw->viewport.maxz};
    vkCmdSetViewport(segment->command_buffer, 0, 1, &vp);
    vkCmdSetScissor(segment->command_buffer, 0, 1, &sc);
    uint32_t args[12] = {
        draw->mode,
        draw->stride,
        draw->cb_bytes,
        draw->rect,
        draw->first,
        draw->position_offset,
        draw->position_stride,
        draw->color_offset,
        draw->blend,
        (draw->video_linearize ? 1u : 0u) |
            (vulkan_format_is_srgb(draw->target->format) ? 2u : 0u) |
            (draw->textures[0].image && vulkan_format_is_srgb(sampled_image_format(&draw->textures[0]))
                 ? 4u
                 : 0u) |
            (alpha_target ? 8u : 0u) |
            (draw->mode == 12 && draw->textures[1].image ? 16u : 0u) |
            (draw->mode == 12 && draw->textures[1].image &&
                     vulkan_format_is_srgb(sampled_image_format(&draw->textures[1]))
                 ? 32u
                 : 0u)};
    float gamma_exponent = draw->video_gamma > 0.0f ? draw->video_gamma : 1.0f;
    memcpy(&args[10], &gamma_exponent, sizeof(gamma_exponent));
    vkCmdPushConstants(segment->command_buffer,
                       vulkan.replacement_pipeline_layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0,
                       sizeof(args),
                       args);
    if (draw->indexed) {
        vkCmdBindIndexBuffer(segment->command_buffer,
                             index_page->buffer,
                             index_off,
                             draw->index_format == 57 ? VK_INDEX_TYPE_UINT16
                                                      : VK_INDEX_TYPE_UINT32);
        if (indirect_page)
            vkCmdDrawIndexedIndirect(segment->command_buffer, indirect_page->buffer,
                                     indirect_off, 1, sizeof(VkDrawIndexedIndirectCommand));
        else
            vkCmdDrawIndexed(segment->command_buffer,
                             draw->count,
                             draw->instances,
                             draw->first,
                             draw->base,
                             draw->first_instance);
    } else
        vkCmdDraw(segment->command_buffer,
                  draw->rect ? 4 : draw->count,
                  draw->instances,
                  draw->rect ? 0 : draw->first,
                  draw->first_instance);
    segment->work = true;
    return true;
}
static bool clear_attachment(struct vulkan_command_segment *segment,
                             struct vulkan_image_backing *image,
                             VkImageAspectFlags aspect,
                             VkClearValue value,
                             unsigned n,
                             const struct vulkan_rect *rects)
{
    if (!segment || segment->closed || segment->type != 0 || !image || !image->attachment ||
        !aspect || (n && !rects) || !command_segment_retain_image(segment, image))
        return false;
    VkRenderingAttachmentInfo a = image_backing_attachment(image);
    bool color = aspect & VK_IMAGE_ASPECT_COLOR_BIT;
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {{0, 0}, {image->desc.width, image->desc.height}},
        .layerCount = 1,
        .colorAttachmentCount = color ? 1 : 0,
        .pColorAttachments = color ? &a : NULL,
        .pDepthAttachment = !color && (image->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? &a : NULL,
        .pStencilAttachment = !color && (image->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? &a : NULL};
    command_segment_end_rendering(segment);
    vulkan_memory_barrier(segment->command_buffer);
    vkCmdBeginRendering(segment->command_buffer, &ri);
    VkClearAttachment ca = {.aspectMask = aspect, .colorAttachment = 0, .clearValue = value};
    for (unsigned i = 0; i < (n ? n : 1); i++) {
        VkClearRect cr = {
            .rect = vulkan_clamp_rect(n ? rects + i : NULL, image->desc.width, image->desc.height),
            .layerCount = 1};
        if (cr.rect.extent.width && cr.rect.extent.height)
            vkCmdClearAttachments(segment->command_buffer, 1, &ca, 1, &cr);
    }
    vkCmdEndRendering(segment->command_buffer);
    segment->work = true;
    return true;
}
static bool command_segment_clear_color(struct vulkan_command_segment *segment,
                                        struct vulkan_image_backing *image,
                                        const float c[4],
                                        unsigned n,
                                        const struct vulkan_rect *rects)
{
    if (!image || !(image->desc.flags & 1))
        return false;
    VkClearValue v;
    if (vulkan_format_is_uint(image->format)) {
        for (unsigned i = 0; i < 4; i++)
            v.color.uint32[i] = isnan(c[i]) || c[i] <= 0    ? 0
                                : c[i] >= (float)UINT32_MAX ? UINT32_MAX
                                                            : (uint32_t)c[i];
    } else if (vulkan_format_is_sint(image->format)) {
        for (unsigned i = 0; i < 4; ++i)
            v.color.int32[i] = isnan(c[i]) ? 0 : c[i] <= (float)INT32_MIN ? INT32_MIN
                                             : c[i] >= (float)INT32_MAX   ? INT32_MAX
                                                                          : (int32_t)c[i];
    } else {
        memcpy(v.color.float32, c, 16);
        if (image->desc.format == 65)
            v.color.float32[0] = c[3];
    }
    return clear_attachment(segment, image, VK_IMAGE_ASPECT_COLOR_BIT, v, n, rects);
}
static bool command_segment_clear_depth(struct vulkan_command_segment *segment,
                                        struct vulkan_image_backing *image,
                                        unsigned flags,
                                        float depth,
                                        uint8_t stencil,
                                        unsigned n,
                                        const struct vulkan_rect *rects)
{
    if (!image || !(image->desc.flags & 2))
        return false;
    VkImageAspectFlags a =
        (flags & 1 ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (flags & 2 ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    if (!(a & image->aspect))
        return true;
    return clear_attachment(segment,
                            image,
                            a & image->aspect,
                            (VkClearValue){.depthStencil = {depth, stencil}},
                            n,
                            rects);
}
static bool image_copy_region_valid(const struct vulkan_image_backing *image,
                                    unsigned mip, unsigned x, unsigned y,
                                    unsigned width, unsigned height)
{
    if (!image || image->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        mip >= image_mip_count(&image->desc) || !width || !height)
        return false;
    unsigned mip_width = image_mip_extent(image->desc.width, mip);
    unsigned mip_height = image_mip_extent(image->desc.height, mip);
    if (x > mip_width || width > mip_width - x || y > mip_height || height > mip_height - y)
        return false;
    bool compressed;
    if (!dxgi_format_block_bytes(image->desc.format, &compressed))
        return false;
    if (compressed && ((x & 3u) || (y & 3u) ||
                       ((width & 3u) && x + width != mip_width) ||
                       ((height & 3u) && y + height != mip_height)))
        return false;
    if (image->desc.samples > 1 && (x || y || width != mip_width || height != mip_height))
        return false;
    return true;
}

static bool command_segment_copy_image_region(struct vulkan_command_segment *segment,
                                              struct vulkan_image_backing *destination,
                                              unsigned destination_mip, unsigned dx, unsigned dy,
                                              struct vulkan_image_backing *source,
                                              unsigned source_mip, unsigned sx, unsigned sy,
                                              unsigned width, unsigned height)
{
    if (!segment || segment->closed || !destination || !source || destination == source ||
        !dxgi_views_compatible(destination->desc.format, source->desc.format) ||
        destination->desc.samples != source->desc.samples ||
        !image_copy_region_valid(destination, destination_mip, dx, dy, width, height) ||
        !image_copy_region_valid(source, source_mip, sx, sy, width, height) ||
        !command_segment_retain_image(segment, destination) ||
        !command_segment_retain_image(segment, source))
        return false;
    VkImageCopy copy = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, source_mip, 0, 1},
        .srcOffset = {(int32_t)sx, (int32_t)sy, 0},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, destination_mip, 0, 1},
        .dstOffset = {(int32_t)dx, (int32_t)dy, 0},
        .extent = {width, height, 1},
    };
    command_segment_end_rendering(segment);
    vulkan_memory_barrier(segment->command_buffer);
    vkCmdCopyImage(segment->command_buffer, source->image, VK_IMAGE_LAYOUT_GENERAL,
                   destination->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    vulkan_memory_barrier(segment->command_buffer);
    atomic_store_explicit(&destination->copy_recorded, true, memory_order_release);
    segment->work = true;
    return true;
}

static bool command_segment_copy_image(struct vulkan_command_segment *segment,
                                       struct vulkan_image_backing *destination,
                                       struct vulkan_image_backing *source)
{
    if (!destination || !source || destination->desc.width != source->desc.width ||
        destination->desc.height != source->desc.height ||
        image_mip_count(&destination->desc) != image_mip_count(&source->desc))
        return false;
    for (unsigned mip = 0; mip < image_mip_count(&source->desc); ++mip) {
        if (!command_segment_copy_image_region(segment, destination, mip, 0, 0, source, mip, 0, 0,
                                               image_mip_extent(source->desc.width, mip), image_mip_extent(source->desc.height, mip)))
            return false;
    }
    return true;
}

static void queue_retire_completed_segments(struct xbox_command_queue *command_queue)
{
    while (command_queue->in_flight_head &&
           vkGetFenceStatus(vulkan.device, command_queue->in_flight_head->fence) == VK_SUCCESS) {
        struct in_flight *p = command_queue->in_flight_head;
        command_queue->in_flight_head = p->next;
        if (!command_queue->in_flight_head)
            command_queue->in_flight_tail = NULL;
        command_queue->in_flight_count--;
        vkDestroyFence(vulkan.device, p->fence, NULL);
        p->record->complete = true;
        cache_finish(p->record, true);
        command_segment_release(p->record);
        free(p);
    }
}
static bool queue_wait_vulkan(struct xbox_command_queue *command_queue)
{
    if (!command_queue || !command_queue->in_flight_tail)
        return true;
    if (!VK(vkWaitForFences(
            vulkan.device, 1, &command_queue->in_flight_tail->fence, VK_TRUE, UINT64_MAX)))
        return false;
    queue_retire_completed_segments(command_queue);
    return true;
}
static void queue_destroy_vulkan_state(struct xbox_command_queue *command_queue)
{
    if (!command_queue)
        return;
    queue_destroy_presentation(command_queue);
    if (!queue_wait_vulkan(command_queue))
        log_err("[native] Vulkan queue wait failed");
    while (command_queue->in_flight_head) {
        struct in_flight *p = command_queue->in_flight_head;
        command_queue->in_flight_head = p->next;
        vkDestroyFence(vulkan.device, p->fence, NULL);
        command_segment_release(p->record);
        free(p);
    }
    command_queue->in_flight_tail = NULL;
    command_queue->in_flight_count = 0;
}
static bool queue_submit_segment_with_signal(struct xbox_command_queue *command_queue,
                                             struct vulkan_command_segment *segment,
                                             VkSemaphore signal)
{
    if (!segment || !segment->work)
        return true;
    if (!command_queue || command_queue->desc.base.type != segment->type || !segment->closed ||
        segment->submitted)
        return false;
    queue_retire_completed_segments(command_queue);
    if (command_queue->in_flight_count >= 128 && !queue_wait_vulkan(command_queue))
        return false;
    for (struct pending_read *p = segment->reads; p; p = p->next)
        if (!run_pending_read(p)) {
            log_err("[native] guest upload failed va=%#llx bytes=%zu",
                    (unsigned long long)p->va,
                    p->bytes);
            return false;
        }
    /* Resolve animation actions in native queue order, after preceding guest
     * writes/waits, and before any command buffer using their outputs is submitted. */
    if (!skin_prepare_segment(segment))
        return false;
    struct in_flight *p = calloc(1, sizeof(*p));
    if (!p)
        return false;
    VkFenceCreateInfo f = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!VK(vkCreateFence(vulkan.device, &f, NULL, &p->fence))) {
        free(p);
        return false;
    }
    /* The ordered wrapper and PresentX hold geometry_submit_lock. */
    VkCommandBuffer cmds[2];
    uint32_t cmd_count = 0;
    if (segment->skin_preamble)
        cmds[cmd_count++] = segment->skin_preamble->command_buffer;
    cmds[cmd_count++] = segment->command_buffer;
    bool submitted = vulkan_submit_command_buffers(
        command_queue->vulkan_queue, cmd_count, cmds, p->fence, signal);
    if (submitted && segment->debug_mesh_draws) {
        geometry_submitted_draws += segment->debug_mesh_draws;
        geometry_submitted_triangles += segment->debug_mesh_triangles;
    }
    if (!submitted) {
        vkDestroyFence(vulkan.device, p->fence, NULL);
        free(p);
        return false;
    }
    command_segment_retain(segment);
    p->record = segment;
    if (command_queue->in_flight_tail)
        command_queue->in_flight_tail->next = p;
    else
        command_queue->in_flight_head = p;
    command_queue->in_flight_tail = p;
    command_queue->in_flight_count++;
    segment->submitted = true;
    return true;
}
/* Start the guest's color frame with the reconstructed scene, before the
 * first real UI draw on an observed presentation backing. This is a fallback
 * for the unimplemented deferred lighting/resolve pass, not an alpha-key
 * overlay. Both the scene and all subsequent guest draws use the same queue. */
static bool queue_resolve_geometry_locked(struct xbox_command_queue *queue,
                                          struct vulkan_image_backing *target)
{
    struct vulkan_image_backing *source;
    pthread_mutex_lock(&geometry_target_lock);
    source = geometry_color;
    pthread_mutex_unlock(&geometry_target_lock);
    if (!source || !target || source == target || target->swap ||
        target->desc.samples > 1 || target->aspect != VK_IMAGE_ASPECT_COLOR_BIT ||
        !(target->desc.flags & 1u) || !target->attachment)
        return false;
    struct vulkan_command_segment *r = command_segment_create(0);
    if (!r)
        return false;
    struct vulkan_upload_slice b = command_segment_upload(r, 256);
    const float black[4] = {0, 0, 0, 0};
    struct vulkan_draw_parameters d = {
        .target = target, .textures = {{source, 0}}, .vb = b, .constants = b, .mode = 12, .blend = 2, .topology = 4, .count = 3, .instances = 1, .viewport = {0, 0, (float)target->desc.width, (float)target->desc.height, 0, 1}, .scissor = {0, 0, (int32_t)target->desc.width, (int32_t)target->desc.height}};
    /* Prepare and submit clear + resolve together. A failed recording cannot
     * clear the guest image without the matching scene draw. */
    bool ok = b.va && command_segment_clear_color(r, target, black, 0, NULL) &&
              vulkan_record_draw(r, &d) && command_segment_close(r) &&
              queue_submit_segment_with_signal(queue, r, VK_NULL_HANDLE);
    command_segment_release(r);
    if (ok)
        target->scene_epoch = geometry_scene_epoch;
    return ok;
}
static bool queue_submit_segment(struct xbox_command_queue *command_queue,
                                 struct vulkan_command_segment *segment)
{
    pthread_mutex_lock(&geometry_submit_lock);
    struct vulkan_image_backing *target = segment ? segment->scene_target : NULL;
    if (segment && segment->work && target && geometry_debug_mode() &&
        geometry_submitted_draws && target->scene_epoch != geometry_scene_epoch &&
        atomic_load_explicit(&target->present_seen, memory_order_acquire)) {
        /* Best effort: a missing resolve must not suppress the guest UI. */
        (void)queue_resolve_geometry_locked(command_queue, target);
    }
    bool ok = queue_submit_segment_with_signal(command_queue, segment, VK_NULL_HANDLE);
    pthread_mutex_unlock(&geometry_submit_lock);
    return ok;
}
/* WSI shares the native graphics queue. Acquire waits are local to the
 * presentation worker; the GPU signals the present semaphore directly. */
static struct {
    VkSurfaceKHR surface;
    VkSwapchainKHR swap;
    VkExtent2D extent;
    VkFormat format;
    struct vulkan_image_backing **images;
    VkSemaphore *ready;
    uint32_t count;
    VkFence acquire;
    uint32_t window_w, window_h;
    struct xbox_command_queue *owner;
} wsi;
static void queue_destroy_swapchain(struct xbox_command_queue *command_queue)
{
    if (!vulkan.device)
        return;
    if (command_queue) {
        queue_wait_vulkan(command_queue);
        pthread_mutex_lock(&queue_lock);
        vkQueueWaitIdle(command_queue->vulkan_queue);
        pthread_mutex_unlock(&queue_lock);
    }
    for (unsigned i = 0; i < wsi.count; i++) {
        if (wsi.images)
            image_backing_release(wsi.images[i]);
        if (wsi.ready && wsi.ready[i])
            vkDestroySemaphore(vulkan.device, wsi.ready[i], NULL);
    }
    free(wsi.images);
    free(wsi.ready);
    wsi.images = NULL;
    wsi.ready = NULL;
    wsi.count = 0;
    if (wsi.swap)
        vkDestroySwapchainKHR(vulkan.device, wsi.swap, NULL);
    wsi.swap = VK_NULL_HANDLE;
    if (wsi.acquire)
        vkDestroyFence(vulkan.device, wsi.acquire, NULL);
    wsi.acquire = VK_NULL_HANDLE;
}
static void queue_destroy_presentation(struct xbox_command_queue *command_queue)
{
    pthread_mutex_lock(&present_lock);
    if (wsi.owner == command_queue) {
        queue_destroy_swapchain(command_queue);
        if (wsi.surface)
            vkDestroySurfaceKHR(vulkan.instance, wsi.surface, NULL);
        memset(&wsi, 0, sizeof(wsi));
    }
    pthread_mutex_unlock(&present_lock);
}
static bool queue_create_swapchain(struct xbox_command_queue *command_queue)
{
    if (wsi.owner && wsi.owner != command_queue)
        return false;
    wsi.owner = command_queue;
    if (!window_surface)
        return false;
    uint32_t w = 0, h = 0;
    if (!window_surface(vulkan.instance, &wsi.surface, &w, &h) || !w || !h)
        return false;
    if (wsi.swap && wsi.window_w == w && wsi.window_h == h)
        return true;
    queue_destroy_swapchain(command_queue);
    wsi.window_w = w;
    wsi.window_h = h;
    VkBool32 supports = 0;
    if (!VK(vkGetPhysicalDeviceSurfaceSupportKHR(
            vulkan.physical_device, vulkan.graphics_family, wsi.surface, &supports)) ||
        !supports) {
        log_err("[native] graphics family cannot present to SDL surface");
        return false;
    }
    VkSurfaceCapabilitiesKHR caps;
    if (!VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
            vulkan.physical_device, wsi.surface, &caps)) ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        return false;
    uint32_t n = 0;
    if (!VK(vkGetPhysicalDeviceSurfaceFormatsKHR(vulkan.physical_device, wsi.surface, &n, NULL)) ||
        !n)
        return false;
    VkSurfaceFormatKHR *formats = calloc(n, sizeof(*formats));
    if (!formats)
        return false;
    if (!VK(vkGetPhysicalDeviceSurfaceFormatsKHR(
            vulkan.physical_device, wsi.surface, &n, formats))) {
        free(formats);
        return false;
    }
    VkSurfaceFormatKHR f = formats[0];
    for (unsigned i = 0; i < n; i++)
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
            formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            f = formats[i];
            break;
        }
    free(formats);
    if (f.format == VK_FORMAT_UNDEFINED)
        f.format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D e = caps.currentExtent;
    if (e.width == UINT32_MAX) {
        e.width = w;
        e.height = h;
        if (e.width < caps.minImageExtent.width)
            e.width = caps.minImageExtent.width;
        if (e.width > caps.maxImageExtent.width)
            e.width = caps.maxImageExtent.width;
        if (e.height < caps.minImageExtent.height)
            e.height = caps.minImageExtent.height;
        if (e.height > caps.maxImageExtent.height)
            e.height = caps.maxImageExtent.height;
    }
    if (!e.width || !e.height)
        return false;
    n = caps.minImageCount + 1;
    if (caps.maxImageCount && n > caps.maxImageCount)
        n = caps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & alpha))
        alpha = (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha &
                                              (~caps.supportedCompositeAlpha + 1));
    VkSwapchainCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
                                   .surface = wsi.surface,
                                   .minImageCount = n,
                                   .imageFormat = f.format,
                                   .imageColorSpace = f.colorSpace,
                                   .imageExtent = e,
                                   .imageArrayLayers = 1,
                                   .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                   .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                   .preTransform = caps.currentTransform,
                                   .compositeAlpha = alpha,
                                   .presentMode = VK_PRESENT_MODE_FIFO_KHR,
                                   .clipped = VK_TRUE};
    if (!VK(vkCreateSwapchainKHR(vulkan.device, &ci, NULL, &wsi.swap)))
        goto fail;
    wsi.extent = e;
    wsi.format = f.format;
    if (!VK(vkGetSwapchainImagesKHR(vulkan.device, wsi.swap, &n, NULL)) || !n)
        goto fail;
    VkImage *images = calloc(n, sizeof(*images));
    wsi.images = calloc(n, sizeof(*wsi.images));
    wsi.ready = calloc(n, sizeof(*wsi.ready));
    if (!images || !wsi.images || !wsi.ready) {
        free(images);
        goto fail;
    }
    if (!VK(vkGetSwapchainImagesKHR(vulkan.device, wsi.swap, &n, images))) {
        free(images);
        goto fail;
    }
    wsi.count = n;
    for (unsigned i = 0; i < n; i++) {
        struct vulkan_image_backing *im = calloc(1, sizeof(*im));
        if (!im) {
            free(images);
            goto fail;
        }
        atomic_init(&im->refs, 1);
        atomic_init(&im->copy_recorded, false);
        atomic_init(&im->present_seen, false);
        im->desc =
            (struct vulkan_image_desc){.width = e.width,
                                       .height = e.height,
                                       .format = f.format == VK_FORMAT_B8G8R8A8_UNORM ? 87 : 28,
                                       .flags = 1,
                                       .levels = 1,
                                       .layers = 1,
                                       .samples = 1};
        im->format = f.format;
        im->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        im->image = images[i];
        im->swap = true;
        wsi.images[i] = im;
        im->attachment = image_backing_create_view(im, (VkComponentMapping){0, 0, 0, 0});
        VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (!im->attachment || !VK(vkCreateSemaphore(vulkan.device, &si, NULL, &wsi.ready[i]))) {
            free(images);
            goto fail;
        }
    }
    free(images);
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!VK(vkCreateFence(vulkan.device, &fi, NULL, &wsi.acquire)))
        goto fail;
    log_info("[native] Vulkan swapchain %ux%u images=%u", e.width, e.height, n);
    return true;
fail:
    queue_destroy_swapchain(command_queue);
    return false;
}
/* Draw in the existing swapchain rendering scope after the fullscreen blit.
 * Mode 1 reads float3/rgba8/float2 vertices and multiplies color by cb(0).
 * It already exists in the shipped replacement shaders. */
static void debug_hud_record(struct vulkan_command_segment *segment,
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
static bool queue_present_vulkan(struct xbox_command_queue *command_queue,
                                 struct vulkan_image_backing *image)
{
    if (!command_queue || command_queue->desc.base.type != 0 || !image || image->desc.samples > 1)
        return false;
    pthread_mutex_lock(&present_lock);
    bool ok = false, geometry_locked = false;
    struct hud_sample sample = {0};
    if (!queue_create_swapchain(command_queue))
        goto out;
    uint32_t index;
    VkResult vr = vkAcquireNextImageKHR(
        vulkan.device, wsi.swap, UINT64_MAX, VK_NULL_HANDLE, wsi.acquire, &index);
    if (vr == VK_ERROR_OUT_OF_DATE_KHR) {
        queue_destroy_swapchain(command_queue);
        goto out;
    }
    if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR)
        goto out;
    if (!VK(vkWaitForFences(vulkan.device, 1, &wsi.acquire, VK_TRUE, UINT64_MAX)) ||
        !VK(vkResetFences(vulkan.device, 1, &wsi.acquire)))
        goto reset;
    struct vulkan_command_segment *r = command_segment_create(0);
    if (!r)
        goto reset;
    pthread_mutex_lock(&geometry_submit_lock);
    geometry_locked = true;
    struct vulkan_image_backing *debug_color = NULL, *debug_depth = NULL;
    uint64_t debug_draws = geometry_submitted_draws;
    if (debug_draws) {
        pthread_mutex_lock(&geometry_target_lock);
        debug_color = geometry_color;
        debug_depth = geometry_depth;
        pthread_mutex_unlock(&geometry_target_lock);
    }
    unsigned mode = geometry_debug_mode();
    bool debug_shown = mode && debug_color;
    bool integrated = debug_shown && image->scene_epoch == geometry_scene_epoch;
    struct vulkan_image_backing *source = debug_shown && !integrated ? debug_color : image;
    sample = hud_read_sample();
    struct vulkan_upload_slice b = command_segment_upload(r, 256);
    struct vulkan_draw_parameters d = {
        .target = wsi.images[index],
        .textures = {{source, 0}},
        .vb = b,
        .constants = b,
        .mode = 12,
        .blend = 2,
        .topology = 4,
        .count = 3,
        .instances = 1,
        .viewport = {0, 0, (float)wsi.extent.width, (float)wsi.extent.height, 0, 1},
        .scissor = {0, 0, (int32_t)wsi.extent.width, (int32_t)wsi.extent.height}};
    /* No black-key overlay: use the game framebuffer once it has received
     * the ordered scene resolve. If its UI target is still unknown, keep
     * the geometry-only preview rather than guessing its alpha. */
    vulkan_image_barrier(
        r->command_buffer, d.target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    ok = vulkan_record_draw(r, &d);
    if (ok) {
        debug_hud_record(r, d.target, mode, debug_shown, integrated, debug_draws,
                         geometry_submitted_triangles, &sample);
        command_segment_end_rendering(r);
        vulkan_image_barrier(
            r->command_buffer, d.target, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        /* Present first, then clear the debug images in the SAME command
         * buffer. No debug submission can slip between sampling and clearing. */
        if (debug_color && debug_depth &&
            command_segment_retain_image(r, debug_color) &&
            command_segment_retain_image(r, debug_depth)) {
            VkClearColorValue black = {{0, 0, 0, 0}};
            VkClearDepthStencilValue far_depth = {0.0f, 0};
            VkImageSubresourceRange cr = image_backing_subresource_range(debug_color);
            VkImageSubresourceRange dr = image_backing_subresource_range(debug_depth);
            vulkan_memory_barrier(r->command_buffer);
            vkCmdClearColorImage(r->command_buffer, debug_color->image,
                                 VK_IMAGE_LAYOUT_GENERAL, &black, 1, &cr);
            vkCmdClearDepthStencilImage(r->command_buffer, debug_depth->image,
                                        VK_IMAGE_LAYOUT_GENERAL, &far_depth, 1, &dr);
            /* The guest color target is cleared at the NEXT ordered scene
             * resolve, before its UI draws. Do not clear a presented image
             * here: the guest may still sample it for history or copies. */
        } else if (debug_draws) {
            /* Keep this frame's debug count if we cannot safely clear. */
            debug_draws = 0;
        }
        ok = command_segment_close(r) &&
             queue_submit_segment_with_signal(command_queue, r, wsi.ready[index]);
        if (ok)
            ++geometry_scene_epoch;
        if (ok && debug_draws) {
            geometry_submitted_draws = 0;
            geometry_submitted_triangles = 0;
            static unsigned debug_frames;
            unsigned frame = ++debug_frames;
            if (frame <= 8 || !(frame & (frame - 1)))
                log_dbg("[geometry] present frame=%u draws=%llu mode=%u",
                        frame, (unsigned long long)debug_draws, geometry_debug_mode());
        }
    }
    pthread_mutex_unlock(&geometry_submit_lock);
    geometry_locked = false;
    command_segment_release(r);
    if (!ok)
        goto reset;
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                           .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &wsi.ready[index],
                           .swapchainCount = 1,
                           .pSwapchains = &wsi.swap,
                           .pImageIndices = &index};
    pthread_mutex_lock(&queue_lock);
    vr = vkQueuePresentKHR(command_queue->vulkan_queue, &pi);
    pthread_mutex_unlock(&queue_lock);
    if (vr == VK_ERROR_OUT_OF_DATE_KHR || vr == VK_SUBOPTIMAL_KHR) {
        queue_destroy_swapchain(command_queue);
        ok = vr == VK_SUBOPTIMAL_KHR;
    } else
        ok = vr == VK_SUCCESS;
    goto out;
reset:
    queue_destroy_swapchain(command_queue);
    ok = false;
out:
    if (geometry_locked)
        pthread_mutex_unlock(&geometry_submit_lock);
    if (ok) {
        hud_previous = sample;
        hud_present_completed(hud_now_ns());
    }
    pthread_mutex_unlock(&present_lock);
    return ok;
}

static void *queue_worker_main(void *arg);
static void queue_job_free(struct queue_job *job);
static void queue_publish_present(struct xbox_command_queue *, struct vulkan_image_backing *);

static void fc_enqueue(struct xbox_command_queue *, struct queue_job *);
static void fc_worker(struct xbox_command_queue *, const struct queue_job *, bool);
static bool queue_enqueue(struct xbox_command_queue *queue, struct queue_job *job)
{
    pthread_mutex_lock(&queue->work_lock);
    if (queue->work_stop || queue->work_count >= 4096 ||
        job->bytes > 512u * 1024u * 1024u - queue->work_bytes) {
        pthread_mutex_unlock(&queue->work_lock);
        return false;
    }
    fc_enqueue(queue, job);
    if (queue->work_tail)
        queue->work_tail->next = job;
    else
        queue->work_head = job;
    queue->work_tail = job;
    queue->work_count++;
    queue->work_bytes += job->bytes;
    pthread_cond_signal(&queue->work_ready);
    pthread_mutex_unlock(&queue->work_lock);
    return true;
}

static void native_queue_destroy(struct com_object *object)
{
    struct xbox_command_queue *queue = (struct xbox_command_queue *)object;
    pthread_mutex_lock(&queue->work_lock);
    queue->work_stop = true;
    pthread_cond_signal(&queue->work_ready);
    pthread_mutex_unlock(&queue->work_lock);
    pthread_join(queue->worker, NULL);
    pthread_cond_destroy(&queue->work_ready);
    pthread_mutex_destroy(&queue->work_lock);
    queue_destroy_vulkan_state(queue);
}

struct xbox_fence {
    struct com_object base;
    _Atomic uint64_t value;
    uint32_t flags;
};

struct xbox_upload_block {
    struct xbox_upload_block *next;
    void *memory;
};

struct xbox_command_allocator {
    struct com_object base;
    uint32_t type;
    struct xbox_upload_block *uploads;
};

_Static_assert(offsetof(struct xbox_command_queue, base) == 0, "COM base offset");
_Static_assert(offsetof(struct xbox_fence, base) == 0, "COM base offset");
_Static_assert(offsetof(struct xbox_command_allocator, base) == 0, "COM base offset");

#define GPU_TIMESTAMP_FREQUENCY UINT64_C(1000000000)

static int32_t PE_MS_ABI queue_get_timestamp_frequency(struct xbox_command_queue *queue,
                                                       uint64_t *frequency)
{
    if (!frequency)
        PATCH_RETURN_ERROR(E_POINTER);

    *frequency = GPU_TIMESTAMP_FREQUENCY;

    log_info("D3D12CommandQueue::GetTimestampFrequency: "
             "caller=%p queue=%p frequency=%llu",
             __builtin_return_address(0),
             (void *)queue,
             (unsigned long long)*frequency);

    return S_OK;
}

struct xbox_command_list;

static void PE_MS_ABI queue_execute_command_lists_x(struct xbox_command_queue *queue,
                                                    uint32_t count,
                                                    struct xbox_command_list *const *lists,
                                                    uint64_t frame_token,
                                                    uint32_t flags);

static int32_t PE_MS_ABI fence_signal(struct xbox_fence *fence, uint64_t value);

static int32_t PE_MS_ABI queue_signal(struct xbox_command_queue *queue,
                                      struct xbox_fence *fence,
                                      uint64_t value)
{
    if (!fence)
        PATCH_RETURN_ERROR(E_POINTER);

    log_info("D3D12CommandQueue::Signal: "
             "caller=%p queue=%p fence=%p value=%llu",
             __builtin_return_address(0),
             (void *)queue,
             (void *)fence,
             (unsigned long long)value);

    struct queue_job *job = calloc(1, sizeof(*job));
    if (!job)
        return E_OUTOFMEMORY;
    job->kind = QUEUE_JOB_SIGNAL;
    job->bytes = sizeof(*job);
    job->fence = fence;
    job->fence_value = value;
    com_add_ref(&fence->base);
    if (!queue_enqueue(queue, job)) {
        queue_job_free(job);
        return E_FAIL;
    }
    return S_OK;
}

struct xbox_resource;

struct xbox_present_plane {
    uint64_t token;
    uint32_t resource_count;
    uint32_t padding;

    struct xbox_resource *const *resources;
    const struct d3d12_rect *source_rects;
    const float *destination_placement;

    int32_t color_space;
    int32_t scale_filter;

    uint32_t extended_desc_count;
    uint32_t padding2;
    const void *extended_descs;

    uint32_t flags;
    uint32_t padding3;
};

_Static_assert(sizeof(struct xbox_present_plane) == 0x48, "Invalid presentation plane layout");

static int32_t PE_MS_ABI queue_present_x(struct xbox_command_queue *queue,
                                         uint32_t plane_count,
                                         const struct xbox_present_plane *planes,
                                         const void *parameters);

/* Queue #31: software GPU page mappings, independent of the registered
 * page-pool handle. The ABI supplies the pool base and page count directly. */
#define XBOX_GPU_PAGE_SIZE UINT64_C(0x10000)
#define XBOX_MAPPING_LIMIT (1u << 20)

struct xbox_page_mapping_range {
    uint32_t kind;
    uint32_t start;
    uint32_t count;
};

struct xbox_page_mapping_batch {
    uint64_t destination;
    uint32_t range_count;
    uint32_t padding;
    const struct xbox_page_mapping_range *ranges;
};

_Static_assert(sizeof(struct xbox_page_mapping_range) == 12, "Mapping range ABI");
_Static_assert(sizeof(struct xbox_page_mapping_batch) == 24, "Mapping batch ABI");
_Static_assert(offsetof(struct xbox_page_mapping_batch, ranges) == 16, "Mapping batch ABI");

/* destination == 0 is an empty hash slot; source == 0 is an explicit unmap. */
struct xbox_page_mapping {
    uint64_t destination;
    uint64_t source;
};

static pthread_rwlock_t page_mapping_lock = PTHREAD_RWLOCK_INITIALIZER;
/* Only D3D12-owned mmap ranges participate. Guest supplied memory and XMem
 * allocations still use fault-checked I/O: a GPU mapping is not a lifetime pin. */
struct owned_host_range {
    uintptr_t base;
    size_t size;
};
static pthread_rwlock_t owned_host_lock = PTHREAD_RWLOCK_INITIALIZER;
static struct owned_host_range *owned_host_ranges;
static size_t owned_host_count, owned_host_capacity;
static size_t owned_host_lower(uintptr_t base)
{
    size_t lo = 0, hi = owned_host_count;
    while (lo < hi) {
        size_t m = lo + (hi - lo) / 2;
        if (owned_host_ranges[m].base < base)
            lo = m + 1;
        else
            hi = m;
    }
    return lo;
}
static void owned_host_register(void *ptr, size_t size)
{
    uintptr_t base = (uintptr_t)ptr;
    if (!base || !size || size > UINTPTR_MAX - base)
        return;
    pthread_rwlock_wrlock(&owned_host_lock);
    size_t i = owned_host_lower(base);
    if (owned_host_count == owned_host_capacity) {
        size_t cap = owned_host_capacity ? owned_host_capacity * 2 : 64;
        if (cap < owned_host_capacity || cap > SIZE_MAX / sizeof(*owned_host_ranges))
            goto done;
        void *p = realloc(owned_host_ranges, cap * sizeof(*owned_host_ranges));
        if (!p)
            goto done;
        owned_host_ranges = p;
        owned_host_capacity = cap;
    }
    if ((i && owned_host_ranges[i - 1].size > base - owned_host_ranges[i - 1].base) ||
        (i < owned_host_count && size > owned_host_ranges[i].base - base))
        goto done;
    memmove(owned_host_ranges + i + 1, owned_host_ranges + i, (owned_host_count - i) * sizeof(*owned_host_ranges));
    owned_host_ranges[i] = (struct owned_host_range){base, size};
    ++owned_host_count;
done:
    pthread_rwlock_unlock(&owned_host_lock);
}
static void owned_host_unmap(void *ptr, size_t size)
{
    pthread_rwlock_wrlock(&owned_host_lock);
    size_t i = owned_host_lower((uintptr_t)ptr);
    if (i < owned_host_count && owned_host_ranges[i].base == (uintptr_t)ptr) {
        --owned_host_count;
        memmove(owned_host_ranges + i, owned_host_ranges + i + 1, (owned_host_count - i) * sizeof(*owned_host_ranges));
    }
    munmap(ptr, size);
    pthread_rwlock_unlock(&owned_host_lock);
}
static bool owned_host_read(uint64_t address, void *buffer, size_t size)
{
    if (!address || size > UINTPTR_MAX - address)
        return false;
    pthread_rwlock_rdlock(&owned_host_lock);
    size_t i = owned_host_lower((uintptr_t)address);
    if (i == owned_host_count || owned_host_ranges[i].base != address) {
        if (!i)
            goto miss;
        --i;
    }
    const struct owned_host_range *r = &owned_host_ranges[i];
    size_t off = (size_t)(address - r->base);
    if (off > r->size || size > r->size - off)
        goto miss;
    memcpy(buffer, (const void *)(uintptr_t)address, size);
    pthread_rwlock_unlock(&owned_host_lock);
    return true;
miss:
    pthread_rwlock_unlock(&owned_host_lock);
    return false;
}

static size_t
page_mapping_slot(struct xbox_page_mapping *table, size_t capacity, uint64_t destination)
{
    uint64_t hash = destination >> 16;
    hash ^= hash >> 30;
    hash *= UINT64_C(0xbf58476d1ce4e5b9);
    hash ^= hash >> 27;
    hash *= UINT64_C(0x94d049bb133111eb);
    hash ^= hash >> 31;

    size_t slot = (size_t)hash & (capacity - 1);
    while (table[slot].destination && table[slot].destination != destination)
        slot = (slot + 1) & (capacity - 1);
    return slot;
}

static bool page_mapping_reserve(struct xbox_device *device, size_t extra)
{
    if (extra > SIZE_MAX - device->mapping_count)
        return false;

    size_t needed = device->mapping_count + extra;
    size_t capacity = device->mapping_capacity ? device->mapping_capacity : 256;

    while (needed > capacity / 2) {
        if (capacity > SIZE_MAX / 2 / sizeof(struct xbox_page_mapping))
            return false;
        capacity *= 2;
    }

    if (capacity == device->mapping_capacity)
        return true;

    struct xbox_page_mapping *table = calloc(capacity, sizeof(*table));
    if (!table)
        return false;

    for (size_t i = 0; i < device->mapping_capacity; ++i) {
        struct xbox_page_mapping entry = device->mappings[i];
        if (entry.destination)
            table[page_mapping_slot(table, capacity, entry.destination)] = entry;
    }

    free(device->mappings);
    device->mappings = table;
    device->mapping_capacity = capacity;
    return true;
}

static bool page_mapping_read(void *out, uint64_t address, size_t size)
{
    if (!address || size > UINT64_MAX - address)
        return false;

    if (owned_host_read(address, out, size))
        return true;
    struct iovec local = {out, size};
    struct iovec remote = {(void *)(uintptr_t)address, size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
}

static void device_destroy(struct com_object *object)
{
    struct xbox_device *device = (struct xbox_device *)object;
    skin_forget_device(device);
    geo_clear_cache();
    free(device->mappings);
    pthread_mutex_destroy(&device->frame_lock);
    pthread_mutex_destroy(&device->resource_lock);
}

static void fc_mapping(struct xbox_command_queue *, const struct xbox_page_mapping *, size_t);
static void PE_MS_ABI
queue_copy_page_mappings_batch_x(struct xbox_command_queue *queue,
                                 uint32_t batch_count,
                                 const struct xbox_page_mapping_batch *batches,
                                 uint64_t pool,
                                 uint32_t pool_pages,
                                 uint32_t flags)
{
    struct xbox_device *device = (struct xbox_device *)queue->base.parent;
    struct xbox_page_mapping *updates = NULL;
    size_t used = 0, capacity = 0, pages = 0, ranges = 0;
    const char *failure = "invalid batch";

    log_info("D3D12CommandQueue::CopyPageMappingsBatchX: "
             "caller=%p queue=%p batches=%u descriptors=%p "
             "pool=0x%llx pool_pages=%u flags=0x%x",
             __builtin_return_address(0),
             (void *)queue,
             batch_count,
             (const void *)batches,
             (unsigned long long)pool,
             pool_pages,
             flags);

    if (!batch_count)
        return;

    if (!device || !batches || batch_count > XBOX_MAPPING_LIMIT ||
        (pool & (XBOX_GPU_PAGE_SIZE - 1)) ||
        (uint64_t)pool_pages * XBOX_GPU_PAGE_SIZE > UINT64_MAX - pool)
        goto fail;

    /* Snapshot and validate every range before changing the device map.
     * The guest can release the descriptor arrays as soon as we return. */
    for (uint32_t i = 0; i < batch_count; ++i) {
        struct xbox_page_mapping_batch batch;
        uint64_t address = (uintptr_t)batches;
        uint64_t offset = (uint64_t)i * sizeof(batch);

        if (offset > UINT64_MAX - address ||
            !page_mapping_read(&batch, address + offset, sizeof(batch)))
            goto fail;

        uint64_t dst = batch.destination;
        if (!dst || (dst & (XBOX_GPU_PAGE_SIZE - 1)) ||
            batch.range_count > XBOX_MAPPING_LIMIT - ranges)
            goto fail;

        ranges += batch.range_count;

        for (uint32_t j = 0; j < batch.range_count; ++j) {
            struct xbox_page_mapping_range range;
            address = (uintptr_t)batch.ranges;
            offset = (uint64_t)j * sizeof(range);

            if (!address || offset > UINT64_MAX - address ||
                !page_mapping_read(&range, address + offset, sizeof(range)))
                goto fail;

            uint64_t bytes = (uint64_t)range.count * XBOX_GPU_PAGE_SIZE;
            if (range.kind > 3 || range.count > XBOX_MAPPING_LIMIT - pages ||
                bytes > UINT64_MAX - dst)
                goto fail;

            pages += range.count;

            log_dbg("CopyPageMappingsBatchX: batch=%u range=%u "
                    "dst=0x%llx kind=%u start=%u count=%u",
                    i,
                    j,
                    (unsigned long long)dst,
                    range.kind,
                    range.start,
                    range.count);

            if (!range.count || range.kind == 3) {
                dst += bytes;
                continue;
            }

            if (range.kind <= 1 && (!pool || range.start >= pool_pages ||
                                    (range.kind == 0 && range.count > pool_pages - range.start))) {
                failure = "pool range out of bounds";
                goto fail;
            }

            size_t needed = used + range.count;
            if (needed > capacity) {
                size_t next = capacity ? capacity : 256;
                while (next < needed)
                    next *= 2;

                void *memory = realloc(updates, next * sizeof(*updates));
                if (!memory) {
                    failure = "out of memory";
                    goto fail;
                }
                updates = memory;
                capacity = next;
            }

            for (uint32_t k = 0; k < range.count; ++k) {
                uint64_t source = 0;
                if (range.kind <= 1)
                    source = pool + ((uint64_t)range.start + (range.kind == 0 ? k : 0)) *
                                        XBOX_GPU_PAGE_SIZE;

                updates[used++] = (struct xbox_page_mapping){dst, source};
                dst += XBOX_GPU_PAGE_SIZE;
            }
        }
    }

    pthread_rwlock_wrlock(&page_mapping_lock);

    if (used && !page_mapping_reserve(device, used)) {
        pthread_rwlock_unlock(&page_mapping_lock);
        failure = "out of memory growing device map";
        goto fail;
    }

    size_t mapped = 0, unmapped = 0;
    for (size_t i = 0; i < used; ++i) {
        struct xbox_page_mapping entry = updates[i];
        size_t slot =
            page_mapping_slot(device->mappings, device->mapping_capacity, entry.destination);
        if (!device->mappings[slot].destination)
            ++device->mapping_count;

        device->mappings[slot] = entry;
        if (entry.source)
            ++mapped;
        else
            ++unmapped;
    }

    size_t total = device->mapping_count;
    pthread_rwlock_unlock(&page_mapping_lock);
    fc_mapping(queue, updates, used);
    free(updates);

    log_info("CopyPageMappingsBatchX: mapped=%zu unmapped=%zu "
             "preserved=%zu tracked=%zu (software map only)",
             mapped,
             unmapped,
             pages - used,
             total);
    return;

fail:
    free(updates);
    log_err("CopyPageMappingsBatchX: %s; no mappings applied", failure);
    PATCH_ABORT();
}

static int32_t create_queue(struct xbox_device *device,
                            const struct d3d12_command_queue_desc_x *desc,
                            bool is_extended,
                            const uint8_t *iid,
                            void **out)
{
    log_iid("CreateCommandQueue", iid);
    if (!iid_equal(iid, queue_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_command_queue *queue = (struct xbox_command_queue *)com_create(
        sizeof(*queue), "CommandQueue", queue_iid, &device->base, true);
    if (queue == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    queue->desc = *desc;
    queue->is_extended = is_extended;
    queue->vulkan_queue =
        queue_type_supported(desc->base.type) ? device->vulkan->graphics_queue : VK_NULL_HANDLE;
    if (!queue->vulkan_queue) {
        com_release(&queue->base);
        return E_FAIL;
    }
    if (pthread_mutex_init(&queue->work_lock, NULL) != 0) {
        queue_destroy_vulkan_state(queue);
        com_release(&queue->base);
        return E_FAIL;
    }
    if (pthread_cond_init(&queue->work_ready, NULL) != 0) {
        pthread_mutex_destroy(&queue->work_lock);
        queue_destroy_vulkan_state(queue);
        com_release(&queue->base);
        return E_FAIL;
    }
    if (pthread_create(&queue->worker, NULL, queue_worker_main, queue) != 0) {
        pthread_cond_destroy(&queue->work_ready);
        pthread_mutex_destroy(&queue->work_lock);
        queue_destroy_vulkan_state(queue);
        com_release(&queue->base);
        return E_FAIL;
    }
    queue->base.destroy = native_queue_destroy;

    COM_METHOD(&queue->base, 16, queue_signal);
    COM_METHOD(&queue->base, 18, queue_get_timestamp_frequency);
    COM_METHOD(&queue->base, 31, queue_copy_page_mappings_batch_x);
    COM_METHOD(&queue->base, 32, queue_present_x);
    COM_METHOD(&queue->base, 35, queue_execute_command_lists_x);

    *out = queue;
    com_log_created(&queue->base);
    return S_OK;
}

static int32_t PE_MS_ABI device_create_command_queue(struct xbox_device *device,
                                                     const struct d3d12_command_queue_desc *desc,
                                                     const uint8_t *iid,
                                                     void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_info(
        "D3D12Device::CreateCommandQueue: caller=%p type=%u priority=%d flags=0x%x node_mask=0x%x",
        __builtin_return_address(0),
        desc->type,
        desc->priority,
        desc->flags,
        desc->node_mask);

    struct d3d12_command_queue_desc_x full = {.base = *desc};
    return create_queue(device, &full, false, iid, out);
}

static int32_t PE_MS_ABI
device_create_command_queue_x(struct xbox_device *device,
                              const struct d3d12_command_queue_desc_x *desc,
                              const uint8_t *iid,
                              void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_info(
        "D3D12Device::CreateCommandQueueX: caller=%p type=%u priority=%d flags=0x%x node_mask=0x%x "
        "extended=[0x%x, 0x%x, 0x%x, 0x%x]",
        __builtin_return_address(0),
        desc->base.type,
        desc->base.priority,
        desc->base.flags,
        desc->base.node_mask,
        desc->extended[0],
        desc->extended[1],
        desc->extended[2],
        desc->extended[3]);
    return create_queue(device, desc, true, iid, out);
}

static uint64_t PE_MS_ABI fence_get_completed_value(struct xbox_fence *fence)
{
    return atomic_load(&fence->value);
}

static int32_t PE_MS_ABI fence_signal(struct xbox_fence *fence, uint64_t value)
{
    atomic_store(&fence->value, value);
    log_dbg("D3D12Fence::Signal: fence=%p value=%llu", (void *)fence, (unsigned long long)value);
    return S_OK;
}

static void *PE_MS_ABI fence_get_completed_value_address_x(struct xbox_fence *fence,
                                                           uint64_t target,
                                                           const void *descriptor,
                                                           uint32_t flags)
{
    log_info("D3D12Fence::GetCompletedValueAddressX: "
             "caller=%p fence=%p target=%llu "
             "completed=%llu address=%p "
             "descriptor=%p flags=0x%x",
             __builtin_return_address(0),
             (void *)fence,
             (unsigned long long)target,
             (unsigned long long)atomic_load(&fence->value),
             (void *)&fence->value,
             descriptor,
             flags);

    return &fence->value;
}

static int32_t PE_MS_ABI device_create_fence(struct xbox_device *device,
                                             uint64_t initial_value,
                                             uint32_t flags,
                                             const uint8_t *iid,
                                             void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreateFence", iid);
    log_info("D3D12Device::CreateFence: caller=%p initial_value=%llu flags=0x%x",
             __builtin_return_address(0),
             (unsigned long long)initial_value,
             flags);
    if (!iid_equal(iid, fence_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_fence *fence =
        (struct xbox_fence *)com_create(sizeof(*fence), "Fence", fence_iid, &device->base, true);
    if (fence == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    atomic_init(&fence->value, initial_value);
    fence->flags = flags;
    COM_METHOD(&fence->base, 8, fence_get_completed_value);
    COM_METHOD(&fence->base, 10, fence_signal);
    COM_METHOD(&fence->base, 12, fence_get_completed_value_address_x);
    /* Slot 9 (SetEventOnCompletion) remains an intentional sentinel. */
    *out = fence;
    com_log_created(&fence->base);
    return S_OK;
}

/* Standalone Win64 root-signature serialization for the guest metadata API.
 * No PC graphics runtime is involved. DXBC wrapper + RTS0 v1.0/1.1 payload.
 * The rendering backend uses its own VkPipelineLayout for replacement shaders.
 */
struct rs_guest_desc {
    uint32_t version, pad, count, pad2;
    const void *params;
    uint32_t samplers, pad3;
    const uint32_t *static_samplers;
    uint32_t flags, pad4;
};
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
_Static_assert(sizeof(struct rs_guest_desc) == 48, "versioned root desc ABI");
struct rs_blob;
struct rs_blob_vtable {
    int32_t(PE_MS_ABI *query)(struct rs_blob *, const void *, void **);
    uint32_t(PE_MS_ABI *add)(struct rs_blob *);
    uint32_t(PE_MS_ABI *release)(struct rs_blob *);
    void *(PE_MS_ABI *pointer)(struct rs_blob *);
    size_t(PE_MS_ABI *size)(struct rs_blob *);
};
struct rs_blob {
    const struct rs_blob_vtable *vtable;
    atomic_uint refs;
    size_t length;
    uint32_t data[];
};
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
static int32_t PE_MS_ABI serialize_versioned_root_signature(const struct rs_guest_desc *d, struct rs_blob **out, struct rs_blob **diagnostic)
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

/* The caller releases the serializer blob after creation. Retain our own copy
 * of the root-signature chunk for pipeline creation and future translation. */
struct xbox_root_signature {
    struct com_object base;
    size_t size;
    uint8_t bytes[];
};

static uint32_t blob_word(const uint8_t *bytes)
{
    uint32_t value;
    memcpy(&value, bytes, sizeof(value));
    return value;
}

static int32_t PE_MS_ABI device_create_root_signature(struct xbox_device *device,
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

struct indirect_argument_desc {
    uint32_t type;
    uint32_t parameters[3];
};

struct command_signature_desc {
    uint32_t byte_stride;
    uint32_t argument_count;
    const struct indirect_argument_desc *arguments;
    uint32_t node_mask;
};

struct xbox_command_signature {
    struct com_object base;
    uint32_t byte_stride;
    struct indirect_argument_desc argument;
};

/* These single-operation signatures need no root parameters. Their descriptors
 * live on the guest stack, so retain the semantic fields in the COM object. */
static int32_t PE_MS_ABI device_create_command_signature(struct xbox_device *device,
                                                         const struct command_signature_desc *desc,
                                                         void *root_signature,
                                                         const uint8_t *iid,
                                                         void **out)
{
    static const uint8_t signature_iid[] = {
        0x7c,
        0x79,
        0x6a,
        0xc3,
        0x80,
        0xec,
        0x0a,
        0x4f,
        0x89,
        0x85,
        0xa7,
        0xb2,
        0x47,
        0x50,
        0x82,
        0xd1,
    };

    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (iid == NULL || desc == NULL || desc->arguments == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, signature_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if (desc->argument_count != 1 || root_signature != NULL || desc->node_mask > 1)
        PATCH_RETURN_ERROR(E_NOTIMPL);

    uint32_t type = desc->arguments[0].type;

    uint32_t minimum;
    switch (type) {
    case 0:
        minimum = 16;
        break; /* Draw */
    case 1:
        minimum = 20;
        break; /* DrawIndexed */
    case 2:
    case 10:
        minimum = 12;
        break; /* Dispatch or DispatchMesh */
    case 105:
        /* Observed console descriptor. Preserve the opaque union for a
         * future ExecuteIndirect backend; only its 12-byte form is known. */
        minimum = desc->byte_stride == 12 ? 12 : 0;
        break;
    default:
        minimum = 0;
        break;
    }

    if (minimum == 0 || desc->byte_stride < minimum || (desc->byte_stride & 3) != 0) {
        log_err("Unsupported indirect command: type %u, stride %u", type, desc->byte_stride);
        return E_NOTIMPL;
    }

    struct xbox_command_signature *signature = (struct xbox_command_signature *)com_create(
        sizeof(*signature), "CommandSignature", iid, &device->base, true);

    if (signature == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    signature->byte_stride = desc->byte_stride;
    signature->argument = desc->arguments[0];
    *out = signature;
    log_info("CreateCommandSignature: argument type %u, stride %u", type, desc->byte_stride);
    return S_OK;
}

struct query_heap_desc {
    uint32_t type;
    uint32_t count;
    uint32_t node_mask;
};

struct xbox_query_heap {
    struct com_object base;
    struct query_heap_desc desc;
};

static int32_t PE_MS_ABI device_create_query_heap(struct xbox_device *device,
                                                  const struct query_heap_desc *desc,
                                                  const uint8_t *iid,
                                                  void **out)
{
    static const uint8_t query_heap_iid[16] = {
        0xae,
        0x58,
        0x96,
        0x0d,
        0x45,
        0xed,
        0x9e,
        0x46,
        0xa6,
        0x1d,
        0x97,
        0x0e,
        0xc5,
        0x83,
        0xca,
        0xb4,
    };

    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, query_heap_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if ((desc->type != 0 && desc->type != 2) || desc->count == 0 || desc->node_mask > 1) {
        log_err("Unsupported query heap: type %u, count %u, node mask %#x",
                desc->type,
                desc->count,
                desc->node_mask);
        return E_INVALIDARG;
    }

    struct xbox_query_heap *heap = (struct xbox_query_heap *)com_create(
        sizeof(*heap), "QueryHeap", query_heap_iid, &device->base, true);

    if (heap == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    /* Query recording and GPU result resolution belong to the command list. */
    heap->desc = *desc;
    *out = heap;
    log_info("CreateQueryHeap: %u occlusion queries, node mask %#x", desc->count, desc->node_mask);
    return S_OK;
}

static void allocator_free_uploads(struct xbox_command_allocator *allocator)
{
    while (allocator->uploads) {
        struct xbox_upload_block *block = allocator->uploads;
        allocator->uploads = block->next;
        free(block->memory);
        free(block);
    }
}

static void allocator_destroy(struct com_object *object)
{
    allocator_free_uploads((struct xbox_command_allocator *)object);
}

static int32_t PE_MS_ABI allocator_reset(struct xbox_command_allocator *allocator)
{
    allocator_free_uploads(allocator);
    log_dbg("D3D12CommandAllocator::Reset: object=%p", (void *)allocator);
    return S_OK;
}

static int32_t PE_MS_ABI allocator_set_allocation_callback_x(
    struct xbox_command_allocator *allocator, uintptr_t callback, void *context)
{
    log_dbg("D3D12CommandAllocator::SetAllocationCallbackX: "
            "caller=%p object=%p callback=0x%llx context=%p",
            __builtin_return_address(0),
            (void *)allocator,
            (unsigned long long)callback,
            context);

    return S_OK;
}

static int32_t PE_MS_ABI device_create_command_allocator(struct xbox_device *device,
                                                         uint32_t type,
                                                         const uint8_t *iid,
                                                         void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreateCommandAllocator", iid);
    log_info("D3D12Device::CreateCommandAllocator: caller=%p type=%u",
             __builtin_return_address(0),
             type);
    if (!iid_equal(iid, allocator_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_command_allocator *allocator = (struct xbox_command_allocator *)com_create(
        sizeof(*allocator), "CommandAllocator", allocator_iid, &device->base, true);
    if (allocator == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    allocator->type = type;
    allocator->base.destroy = allocator_destroy;
    COM_METHOD(&allocator->base, 8, allocator_reset);
    COM_METHOD(&allocator->base, 9, allocator_set_allocation_callback_x);
    *out = allocator;
    com_log_created(&allocator->base);
    return S_OK;
}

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

struct d3d12_command_list_desc_x {
    uint32_t type;
    uint32_t reserved[3];
};

_Static_assert(sizeof(struct d3d12_command_list_desc_x) == 16,
               "Xbox command list descriptor layout");

struct deferred_gpu_write {
    uint64_t address;
    uint64_t value;
    uint32_t flush;
    uint32_t flags;
    uint32_t width;
    bool is_wait;
    uint32_t comparison;
    uint64_t mask;
    uint64_t size, source;
    uint8_t pattern[16];
    unsigned bulk_kind; /* 1 copy, 2 fill */
};

struct d3d12_rect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

/* Standard D3D12 argument layouts for the mapped console slots below. */
struct discovery_viewport {
    float x, y, width, height, min_depth, max_depth;
};

struct discovery_buffer_view {
    uint64_t address;
    uint32_t size;
    uint32_t stride_or_format;
};

_Static_assert(sizeof(struct discovery_viewport) == 24, "Viewport ABI");
_Static_assert(sizeof(struct d3d12_rect) == 16, "Rect ABI");
_Static_assert(sizeof(struct discovery_buffer_view) == 16, "Buffer view ABI");

#define DISCOVERY_ROOT_SLOTS 64u
#define DISCOVERY_VIEWPORTS 16u
#define DISCOVERY_VERTEX_SLOTS 32u
#define DISCOVERY_RENDER_TARGETS 8u

enum discovery_root_kind {
    DISCOVERY_ROOT_NONE,
    DISCOVERY_ROOT_TABLE,
    DISCOVERY_ROOT_CONSTANTS,
    DISCOVERY_ROOT_CBV,
    DISCOVERY_ROOT_SRV,
    DISCOVERY_ROOT_UAV
};

struct discovery_root_binding {
    enum discovery_root_kind kind;
    uint64_t address;
    uint64_t constant_mask;
    uint32_t constants[64];
};

/* Current recording state, not a replayable command stream. No GPU effects. */
struct discovery_graphics_state {
    struct discovery_root_binding graphics[DISCOVERY_ROOT_SLOTS];
    struct discovery_root_binding compute[DISCOVERY_ROOT_SLOTS];
    struct xbox_root_signature *compute_root_signature;
    struct discovery_viewport viewports[DISCOVERY_VIEWPORTS];
    struct d3d12_rect scissors[DISCOVERY_VIEWPORTS];
    uint32_t viewport_count, scissor_count;
    float blend_factor[4];
    uint32_t stencil_ref;
    float min_depth_bounds, max_depth_bounds;
    float depth_bias, depth_bias_clamp, slope_scaled_depth_bias;
    struct discovery_buffer_view index_buffer;
    struct discovery_buffer_view vertex_buffers[DISCOVERY_VERTEX_SLOTS];
    bool has_index_buffer;
    uintptr_t render_targets[DISCOVERY_RENDER_TARGETS];
    uintptr_t depth_target;
    uint32_t render_target_count;
    uint64_t draw_count, dispatch_count, indirect_count;
    uint64_t mesh_dispatch_count;
    struct xbox_resource *shading_rate_image;
    struct xbox_resource *predicate_buffer;
    uint64_t predicate_offset;
    uint32_t predicate_operation;
};

/* Command buffers are split at emulated Xbox memory operations. A submitted
 * segment retains its Vulkan pool, buffers, descriptors and images until its fence signals. */
struct native_segment {
    size_t before;
    struct vulkan_command_segment *record;
};
struct xbox_command_list {
    struct com_object base;

    struct d3d12_command_list_desc_x desc;
    struct xbox_command_allocator *allocator;

    void *pipeline_state;
    bool closed;

    uint32_t descriptor_heap_count;
    void *descriptor_heaps[2];

    struct deferred_gpu_write *writes;
    size_t write_count;
    size_t write_capacity;

    uint32_t primitive_topology;

    uint32_t shading_rate;
    uint32_t shading_rate_combiners[2];

    struct xbox_root_signature *graphics_root_signature;
    struct discovery_graphics_state graphics;

    bool slot_75_enabled;

    uint64_t compute_unit_mask;
    struct native_segment *segments;
    size_t segment_count, segment_capacity;
    bool native_error;
    uint64_t capture_id, capture_events;
};

static void fc_list_begin(struct xbox_command_list *);
static void fc_snapshot_list(struct queue_submission_list *, const struct xbox_command_list *);
static void fc_draw(struct xbox_command_list *, const void *, const char *, uint32_t, uint32_t, uint32_t,
                    int32_t, uint32_t, const struct xbox_command_signature *, struct xbox_resource *,
                    uint64_t, struct xbox_resource *, uint64_t);
static void fc_aux(struct xbox_command_list *, const char *, const void *, size_t, uint64_t, uint64_t, uint64_t);
static void command_list_record_guest_draw(
    struct xbox_command_list *, bool, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
static void command_list_record_debug_mesh(struct xbox_command_list *, uint32_t, uint32_t, uint32_t, bool);
static bool command_list_record_skin_compute(struct xbox_command_list *, uint32_t, uint32_t, uint32_t);
static void command_list_record_guest_clear_color(
    struct xbox_command_list *, uintptr_t, const float *, uint32_t, const struct d3d12_rect *);
static void command_list_record_guest_clear_depth(struct xbox_command_list *,
                                                  uintptr_t,
                                                  uint32_t,
                                                  float,
                                                  uint8_t,
                                                  uint32_t,
                                                  const struct d3d12_rect *);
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
static struct vulkan_command_segment *command_list_get_vulkan_segment(struct xbox_command_list *l)
{
    return command_list_get_vulkan_segment_impl(l, false);
}
static struct vulkan_command_segment *command_list_get_ui_segment(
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

struct d3d12_barrier_group {
    uint32_t type;
    uint32_t count;
    const void *barriers;
};

_Static_assert(sizeof(struct d3d12_barrier_group) == 16, "Invalid barrier group layout");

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
            command_segment_end_rendering(last->record);
            vulkan_memory_barrier(last->record->command_buffer);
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

static uint64_t gpu_timestamp_now(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        PATCH_ABORT();

    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

/* Resolve the device's GPU VA map before touching host memory.
 * Caller holds page_mapping_lock for the entire deferred operation. A missing
 * entry means a direct host address; an explicit unmap must not fall back. */
static bool gpu_memory_transfer_locked(
    struct xbox_device *device, uint64_t address, void *buffer, size_t size, bool write)
{
    if (!device || !address || size > UINT64_MAX - address)
        return false;

    unsigned char *bytes = buffer;
    while (size) {
        uint64_t page = address & ~(XBOX_GPU_PAGE_SIZE - 1);
        uint64_t offset = address - page;
        size_t chunk = (size_t)(XBOX_GPU_PAGE_SIZE - offset);
        if (chunk > size)
            chunk = size;

        uint64_t host = address;
        if (device->mapping_capacity) {
            size_t slot = page_mapping_slot(device->mappings, device->mapping_capacity, page);
            const struct xbox_page_mapping *entry = &device->mappings[slot];
            if (entry->destination == page) {
                if (!entry->source || entry->source > UINT64_MAX - offset) {
                    log_err("GPU VA unmapped: address=0x%llx", (unsigned long long)address);
                    return false;
                }
                host = entry->source + offset;
            }
        }
        /* Combine adjacent pages if their resolved host addresses are
         * contiguous. This avoids one process_vm_* syscall per GPU page. */
        while (chunk < size && chunk < 16u * 1024u * 1024u && chunk <= UINT64_MAX - host) {
            uint64_t next = address + chunk, nhost = next;
            if (next & (XBOX_GPU_PAGE_SIZE - 1))
                break;
            if (device->mapping_capacity) {
                size_t slot = page_mapping_slot(device->mappings, device->mapping_capacity, next);
                const struct xbox_page_mapping *entry = &device->mappings[slot];
                if (entry->destination == next) {
                    if (!entry->source)
                        break;
                    nhost = entry->source;
                }
            }
            if (nhost != host + chunk)
                break;
            size_t extra = size - chunk;
            if (extra > XBOX_GPU_PAGE_SIZE)
                extra = XBOX_GPU_PAGE_SIZE;
            chunk += extra;
        }
        if (chunk > UINT64_MAX - host)
            return false;

        struct iovec local = {bytes, chunk};
        struct iovec remote = {(void *)(uintptr_t)host, chunk};
        ssize_t result = (!write && owned_host_read(host, bytes, chunk)) ? (ssize_t)chunk : (write ? process_vm_writev(getpid(), &local, 1, &remote, 1, 0) : process_vm_readv(getpid(), &local, 1, &remote, 1, 0));
        if (result != (ssize_t)chunk) {
            log_err("GPU VA %s failed: guest=0x%llx host=0x%llx size=%zu result=%zd",
                    write ? "write" : "read",
                    (unsigned long long)address,
                    (unsigned long long)host,
                    chunk,
                    result);
            return false;
        }
        address += chunk;
        bytes += chunk;
        size -= chunk;
    }
    return true;
}

/* A wait can depend on another queue or a guest CPU thread. Never hold
 * page_mapping_lock while waiting for the producer to make progress. */
#define GPU_WAIT_TIMEOUT_NS UINT64_C(5000000000)
#define GPU_WAIT_POLL_NS 1000000L

static bool execute_gpu_wait(struct xbox_device *device, const struct deferred_gpu_write *op)
{
    if (op->width != 4 && op->width != 8) {
        log_warn("GPU wait: invalid width=%u", op->width);
        return false;
    }
    if (op->comparison < 1 || op->comparison > 8) {
        log_warn("GPU wait: unknown comparison=%u", op->comparison);
        return false;
    }

    const uint64_t reference = op->value & op->mask;
    const uint64_t start = gpu_timestamp_now();
    const struct timespec delay = {.tv_sec = 0, .tv_nsec = GPU_WAIT_POLL_NS};

    for (;;) {
        uint64_t value = 0;
        pthread_rwlock_rdlock(&page_mapping_lock);
        bool readable = gpu_memory_transfer_locked(device, op->address, &value, op->width, false);
        pthread_rwlock_unlock(&page_mapping_lock);

        if (!readable) {
            log_warn("GPU wait: inaccessible address=0x%llx", (unsigned long long)op->address);
            return false;
        }

        value &= op->mask;
        bool satisfied;
        switch (op->comparison) {
        case 1:
            satisfied = false;
            break;
        case 2:
            satisfied = value < reference;
            break;
        case 3:
            satisfied = value == reference;
            break;
        case 4:
            satisfied = value <= reference;
            break;
        case 5:
            satisfied = value > reference;
            break;
        case 6:
            satisfied = value != reference;
            break;
        case 7:
            satisfied = value >= reference;
            break;
        case 8:
            satisfied = true;
            break;
        default:
            return false;
        }

        if (satisfied) {
            log_info("GPU wait: address=0x%llx current=0x%llx "
                     "reference=0x%llx comparison=%u satisfied=1",
                     (unsigned long long)op->address,
                     (unsigned long long)value,
                     (unsigned long long)reference,
                     op->comparison);
            return true;
        }

        if (op->comparison == 1 || gpu_timestamp_now() - start >= GPU_WAIT_TIMEOUT_NS) {
            log_err("GPU wait %s: address=0x%llx current=0x%llx "
                    "reference=0x%llx comparison=%u mask=0x%llx",
                    op->comparison == 1 ? "never satisfied" : "timed out",
                    (unsigned long long)op->address,
                    (unsigned long long)value,
                    (unsigned long long)reference,
                    op->comparison,
                    (unsigned long long)op->mask);
            return false;
        }

        if (nanosleep(&delay, NULL) != 0 && errno != EINTR) {
            log_err("GPU wait: nanosleep failed: %s", strerror(errno));
            return false;
        }
    }
}

static bool execute_gpu_bulk(struct xbox_device *device, const struct deferred_gpu_write *op)
{
    unsigned char buf[4096];
    if ((op->bulk_kind != 1 && op->bulk_kind != 2) || !op->size ||
        op->size > UINT64_MAX - op->address ||
        (op->bulk_kind == 1 && op->size > UINT64_MAX - op->source))
        return false;
    bool backward =
        op->bulk_kind == 1 && op->address > op->source && op->address - op->source < op->size;
    if (op->bulk_kind == 2)
        for (size_t i = 0; i < sizeof(buf); ++i)
            buf[i] = op->pattern[i % 16];
    for (uint64_t done = 0; done < op->size;) {
        size_t n = op->size - done > sizeof(buf) ? sizeof(buf) : (size_t)(op->size - done);
        uint64_t off = backward ? op->size - done - n : done;
        if (op->bulk_kind == 1 &&
            !gpu_memory_transfer_locked(device, op->source + off, buf, n, false))
            return false;
        if (!gpu_memory_transfer_locked(device, op->address + off, buf, n, true))
            return false;
        done += n;
    }
    return true;
}

static bool execute_gpu_write_locked(struct xbox_device *device,
                                     const struct deferred_gpu_write *write)
{
    if (write->bulk_kind)
        return execute_gpu_bulk(device, write);

    uint64_t value = write->value;

    if (write->width != 4 && write->width != 8)
        return false;

    if ((write->flags & 3) && write->width == 8)
        value = gpu_timestamp_now();
    else if (write->flags != 0)
        return false;

    if (!gpu_memory_transfer_locked(device, write->address, &value, write->width, true)) {
        log_err("GPU write failed: address=0x%llx width=%u",
                (unsigned long long)write->address,
                write->width);

        return false;
    }

    log_info("GPU write executed: address=0x%llx "
             "value=0x%llx width=%u",
             (unsigned long long)write->address,
             (unsigned long long)value,
             write->width);

    return true;
}

static bool execute_gpu_write(struct xbox_device *device, const struct deferred_gpu_write *write)
{
    if (!write->bulk_kind && write->is_wait)
        return execute_gpu_wait(device, write);

    pthread_rwlock_wrlock(&page_mapping_lock);
    bool result = execute_gpu_write_locked(device, write);
    pthread_rwlock_unlock(&page_mapping_lock);
    return result;
}

/* Queue submissions own independent snapshots. The title may immediately
 * recycle a command list after ExecuteCommandListsX returns. Never retain
 * pointers to its mutable recording arrays. */
struct queue_submission_list {
    void *origin;
    uint32_t type;
    bool closed;
    uint64_t capture_id, capture_events;
    uint64_t draw_count, dispatch_count, indirect_count;
    struct xbox_command_allocator *allocator;
    struct deferred_gpu_write *writes;
    size_t write_count;
    struct native_segment *segments;
    size_t segment_count;
};

static void queue_job_free(struct queue_job *job)
{
    if (!job)
        return;
    if (job->lists) {
        for (uint32_t i = 0; i < job->count; i++) {
            struct queue_submission_list *l = job->lists + i;
            free(l->writes);
            for (size_t j = 0; j < l->segment_count; j++)
                command_segment_release(l->segments[j].record);
            free(l->segments);
            if (l->allocator)
                com_release(&l->allocator->base);
        }
        free(job->lists);
    }
    if (job->fence)
        com_release(&job->fence->base);
    image_backing_release(job->present_image);
    free(job);
}

static void queue_execute_submission(struct xbox_command_queue *queue,
                                     uint32_t count,
                                     struct queue_submission_list *lists,
                                     uint64_t frame_token)
{
    (void)frame_token;
    for (uint32_t i = 0; i < count; i++) {
        struct queue_submission_list *list = &lists[i];
        size_t segment = 0;
        for (size_t j = 0; j <= list->write_count; j++) {
            while (segment < list->segment_count && list->segments[segment].before == j) {
                if (!queue_submit_segment(queue, list->segments[segment++].record)) {
                    log_err("[native] command submission failed list=%p", list->origin);
                    PATCH_ABORT();
                }
            }
            if (j == list->write_count)
                break;
            /* Host writes, waits, and CPU-backed bulk copies are ordered after preceding real GPU
             * work. */
            if (!queue_wait_vulkan(queue))
                PATCH_ABORT();
            if (!execute_gpu_write((struct xbox_device *)queue->base.parent, &list->writes[j])) {
                const char *v = getenv("LOADER_D3D12_SKIP_FAILED_OPS");
                const struct deferred_gpu_write *op = &list->writes[j];
                log_err("[queue] deferred %s failed: list=%p op=%zu address=%#llx value=%#llx "
                        "comparison=%u",
                        op->is_wait ? "wait" : "write",
                        list->origin,
                        j,
                        (unsigned long long)op->address,
                        (unsigned long long)op->value,
                        op->comparison);
                if (!v || strcmp(v, "1"))
                    PATCH_ABORT();
            }
        }
    }
}

static void *queue_worker_main(void *arg)
{
    struct xbox_command_queue *queue = arg;
    for (;;) {
        pthread_mutex_lock(&queue->work_lock);
        while (!queue->work_head && !queue->work_stop)
            pthread_cond_wait(&queue->work_ready, &queue->work_lock);
        struct queue_job *job = queue->work_head;
        if (!job) {
            pthread_mutex_unlock(&queue->work_lock);
            return NULL;
        }
        queue->work_head = job->next;
        if (!queue->work_head)
            queue->work_tail = NULL;
        queue->work_count--;
        queue->work_bytes -= job->bytes;
        pthread_mutex_unlock(&queue->work_lock);
        fc_worker(queue, job, false);
        switch (job->kind) {
        case QUEUE_JOB_EXECUTE:
            queue_execute_submission(queue, job->count, job->lists, job->token);
            break;
        case QUEUE_JOB_SIGNAL:
            if (!queue_wait_vulkan(queue))
                PATCH_ABORT();
            fence_signal(job->fence, job->fence_value);
            break;
        case QUEUE_JOB_PRESENT:
            queue_publish_present(queue, job->present_image);
            break;
        }
        fc_worker(queue, job, true);
        queue_job_free(job);
    }
}

static void PE_MS_ABI queue_execute_command_lists_x(struct xbox_command_queue *queue,
                                                    uint32_t count,
                                                    struct xbox_command_list *const *lists,
                                                    uint64_t frame_token,
                                                    uint32_t flags)
{
    (void)flags;
    if (count && !lists)
        PATCH_ABORT();
    if (!count)
        return;
    struct queue_job *job = calloc(1, sizeof(*job));
    if (!job)
        PATCH_ABORT();
    job->kind = QUEUE_JOB_EXECUTE;
    job->count = count;
    job->token = frame_token;
    if (count > 4096)
        goto fail;
    job->bytes = sizeof(*job) + (size_t)count * sizeof(*job->lists);
    job->lists = calloc(count, sizeof(*job->lists));
    if (!job->lists)
        goto fail;
    for (uint32_t i = 0; i < count; i++) {
        struct xbox_command_list *src = lists[i];
        struct queue_submission_list *dst = job->lists + i;
        if (!src)
            goto fail;
        dst->origin = src;
        fc_snapshot_list(dst, src);
        dst->type = src->desc.type;
        dst->closed = src->closed;
        dst->draw_count = src->graphics.draw_count;
        dst->dispatch_count = src->graphics.dispatch_count;
        dst->indirect_count = src->graphics.indirect_count;
        dst->allocator = src->allocator;
        if (dst->allocator)
            com_add_ref(&dst->allocator->base);
        if (src->write_count) {
            if (src->write_count > SIZE_MAX / sizeof(*dst->writes))
                goto fail;
            size_t bytes = src->write_count * sizeof(*dst->writes);
            if (bytes > 512u * 1024u * 1024u - job->bytes)
                goto fail;
            dst->writes = malloc(bytes);
            if (!dst->writes)
                goto fail;
            job->bytes += bytes;
            memcpy(dst->writes, src->writes, src->write_count * sizeof(*dst->writes));
            dst->write_count = src->write_count;
        }
        if (src->segment_count) {
            if (!src->closed || src->native_error)
                goto fail;
            dst->segments = calloc(src->segment_count, sizeof(*dst->segments));
            if (!dst->segments)
                goto fail;
            for (size_t j = 0; j < src->segment_count; j++) {
                dst->segments[j] = src->segments[j];
                command_segment_retain(dst->segments[j].record);
                dst->segment_count++;
            }
        }
    }
    if (!queue_enqueue(queue, job))
        goto fail;
    return;
fail:
    queue_job_free(job);
    log_err("D3D12 queue submission snapshot/enqueue failed");
    PATCH_ABORT();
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

/* Console slot mapping: 0-27 match PC; 32-55 correspond to PC 28-51.
 * See XCL HANDOFF.md (real::console_remap). These discovery handlers retain
 * state or log arguments only; they do not execute graphics/compute work. */
static void shader_dump_draw(const struct xbox_command_list *list,
                             const void *caller,
                             const char *kind,
                             uint32_t count,
                             uint32_t instances,
                             uint32_t first,
                             int32_t base,
                             uint32_t first_instance);
static void shader_dump_mesh_dispatch(const struct xbox_command_list *list,
                                      const void *caller,
                                      uint32_t x,
                                      uint32_t y,
                                      uint32_t z);
static void shader_dump_pipeline_state(FILE *meta,
                                       const char *dir,
                                       const void *pipeline,
                                       size_t *remaining);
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

/* Prototype: signature of the confirmed vector UI pipeline, not a general
 * shader interpreter. The batched shader uses an 8-bit transform selector. */
enum ui_cpu_shader_id {
    UI_CPU_UNKNOWN,
    UI_CPU_TINT,
    UI_CPU_VECTOR_BATCHED,
    UI_CPU_VECTOR_SINGLE,
    UI_CPU_TEXTURE_RGBA,
    UI_CPU_TEXTURE_ALPHA,
    UI_CPU_TEXTURE_DITHER,
    UI_CPU_TEXTURE_MODULATE,
    UI_CPU_TEXTURE_SRGB,
    UI_CPU_BINK,
    UI_CPU_STREAM_CLEAR,
    UI_CPU_STREAM_CALIBRATION,
    /* Mode 12 is reserved for the native PresentX blit. */
    UI_CPU_TEXTURE_MASKED = 13,
    UI_CPU_VECTOR_MASKED_BATCHED = 14,
    UI_CPU_RGBA_MASKED = 15,
    UI_CPU_RGBA_MASKED_BATCHED = 16,
    UI_CPU_VECTOR_MASKED_SINGLE = 17,
    UI_CPU_ALPHA_MASKED_BATCHED = 18,
    UI_CPU_ALPHA_BATCHED = 19,
    UI_CPU_SHADER_COUNT
};
static enum ui_cpu_shader_id ui_cpu_identify(const void *p);
static unsigned ui_tile_offset(unsigned mode, unsigned bytes, bool rbplus, unsigned x, unsigned y)
{
    static const int8_t display[5][8] = {{1, 2, 3, -2, -1, -3, 4, -4},
                                         {0, 1, 2, 3, -1, -2, -3, 4},
                                         {0, 0, 1, 2, -1, -2, -3, 3},
                                         {0, 0, 0, 1, -1, 2, 3, -2},
                                         {0, 0, 0, 0, 1, -1, 2, -2}};
    static const int8_t standard[5][12] = {{1, 2, 3, 4, -1, -2, -3, -4, -5, 5, -6, 6},
                                           {0, 1, 2, 3, -1, -2, -3, 4, -4, 5, -5, 6},
                                           {0, 0, 1, 2, -1, -2, -3, 3, -4, 4, -5, 5},
                                           {0, 0, 0, 1, -1, -2, 2, 3, -3, 4, -4, 5},
                                           {0, 0, 0, 0, -1, -2, 1, 2, -3, 3, -4, 4}};
    /* SW_64KB_D, 16-byte BC blocks: verified against a live 0x10a BC7
     * texture. The 64x64 block tile is row-major at the macro level.
     * Each address bit below is a single coordinate bit, no XOR. */
    if (mode == 10) {
        static const int8_t display64[12] = {1, -1, 2, -2, -3, 3, -4, 4, -5, 5, -6, 6};
        unsigned offset = 0;
        for (unsigned i = 0; i < 12; ++i) {
            int bit = display64[i];
            unsigned value = bit > 0 ? x >> (bit - 1) : y >> (-bit - 1);
            offset |= (value & 1u) << (i + 4);
        }
        return offset;
    }
    unsigned b = (unsigned)__builtin_ctz(bytes), n = mode == 2 ? 8 : 12, off = 0;
    const int8_t *pat = mode == 2 ? display[b] : standard[b];
    for (unsigned i = 0; i < n; ++i) {
        int bit = pat[i];
        if (mode == 2 && bytes == 4 && rbplus && i >= 6)
            bit = pat[13 - i];
        if (bit > 0)
            off |= ((x >> (bit - 1)) & 1u) << i;
        else if (bit < 0)
            off |= ((y >> (-bit - 1)) & 1u) << i;
    }
    return off;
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

static void hud_record_mesh_pass(const struct xbox_command_list *list, bool indirect)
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
    atomic_fetch_add_explicit(&hud_indirect_calls, 1, memory_order_relaxed);
    /* Diagnostic only: a single DISPATCH_MESH packet with no count buffer.
     * Ignore its generated dimensions and decode the full resident mesh.
     * Do not change guest memory or pretend to execute GPU culling. */
    if (signature && signature->argument.type == 10) {
        hud_record_mesh_pass(list, true);
        if (geometry_debug_mode()) {
            if (max_count == 1 && arguments && !count_buffer)
                command_list_record_debug_mesh(list, 0, 1, 1, true);
            else
                atomic_fetch_add_explicit(&hud_filters[HUD_F_INDIRECT], 1, memory_order_relaxed);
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
    atomic_fetch_add_explicit(&hud_mesh_calls, 1, memory_order_relaxed);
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
static void PE_MS_ABI list_copy_buffer(struct xbox_command_list *,
                                       struct xbox_resource *,
                                       uint64_t,
                                       struct xbox_resource *,
                                       uint64_t,
                                       uint64_t);
static void PE_MS_ABI list_copy_resource(struct xbox_command_list *,
                                         struct xbox_resource *,
                                         struct xbox_resource *);
struct xbox_texture_copy_location;
struct xbox_texture_copy_box;
static void PE_MS_ABI list_copy_texture_region(struct xbox_command_list *,
                                               const struct xbox_texture_copy_location *, uint32_t, uint32_t, uint32_t,
                                               const struct xbox_texture_copy_location *, const struct xbox_texture_copy_box *);
static bool list_copy_texture_resource(struct xbox_command_list *, struct xbox_resource *,
                                       struct xbox_resource *);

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
        list->base.methods[skipped[i]] = com_stubs[skipped[i]];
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

static int32_t PE_MS_ABI device_create_command_list_x(struct xbox_device *device,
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

static int32_t PE_MS_ABI device_set_frame_interval_x(
    struct xbox_device *device, void *output, uint32_t interval_us, uint32_t period, uint32_t flags)
{
    if (interval_us != 0) {
        pthread_mutex_lock(&device->frame_lock);
        device->frame_interval_ns = (uint64_t)interval_us * 1000;
        pthread_mutex_unlock(&device->frame_lock);
    }

    log_info("D3D12Device::SetFrameIntervalX: "
             "caller=%p device=%p output=%p "
             "interval_us=%u period=%u flags=0x%x",
             __builtin_return_address(0),
             (void *)device,
             output,
             interval_us,
             period,
             flags);

    return S_OK;
}

static int32_t PE_MS_ABI device_schedule_frame_event_x(struct xbox_device *device,
                                                       uint32_t type,
                                                       uint32_t offset_us,
                                                       const void *ancillary,
                                                       uint32_t flags)
{
    log_info("D3D12Device::ScheduleFrameEventX: "
             "caller=%p device=%p type=%u "
             "offset_us=%u ancillary=%p flags=0x%x",
             __builtin_return_address(0),
             (void *)device,
             type,
             offset_us,
             ancillary,
             flags);

    return S_OK;
}

static _Atomic uint64_t next_frame_token = 1;

static uint64_t monotonic_time_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;

    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static void wait_until_monotonic_ns(uint64_t deadline_ns)
{
    struct timespec deadline = {
        .tv_sec = (time_t)(deadline_ns / UINT64_C(1000000000)),
        .tv_nsec = (long)(deadline_ns % UINT64_C(1000000000)),
    };

    int result;

    do {
        result = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL);
    } while (result == EINTR);
}

/* Xbox frame-origin waits pace the game loop; returning immediately here
 * makes the guest spin through frames and grow its transient GPU workload. */
static uint64_t device_next_frame_origin(struct xbox_device *device)
{
    const uint64_t default_interval_ns = UINT64_C(16666667);
    uint64_t now = monotonic_time_ns();
    uint64_t interval_ns;
    uint64_t deadline_ns;

    pthread_mutex_lock(&device->frame_lock);

    interval_ns = device->frame_interval_ns != 0 ? device->frame_interval_ns : default_interval_ns;
    deadline_ns = device->next_frame_origin_ns;

    if (deadline_ns == 0 || deadline_ns <= now) {
        deadline_ns = now;
        device->next_frame_origin_ns = now + interval_ns;
    } else
        device->next_frame_origin_ns = deadline_ns + interval_ns;

    ++device->frame_wait_count;

    pthread_mutex_unlock(&device->frame_lock);

    return deadline_ns;
}

static int32_t PE_MS_ABI device_wait_frame_event_x(struct xbox_device *device,
                                                   uint32_t event_type,
                                                   uint32_t timeout_ms,
                                                   void *ancillary,
                                                   uint32_t flags,
                                                   uint64_t *token)
{
    if (!token)
        PATCH_RETURN_ERROR(E_POINTER);

    uint64_t deadline_ns = 0;

    if (event_type == 2) {
        deadline_ns = device_next_frame_origin(device);

        uint64_t now_ns = monotonic_time_ns();
        if (timeout_ms != UINT32_MAX && deadline_ns > now_ns &&
            deadline_ns - now_ns > (uint64_t)timeout_ms * UINT64_C(1000000)) {
            wait_until_monotonic_ns(now_ns + (uint64_t)timeout_ms * UINT64_C(1000000));
            *token = 0;
            return 1;
        }

        wait_until_monotonic_ns(deadline_ns);
    }

    *token = atomic_fetch_add_explicit(&next_frame_token, 1, memory_order_relaxed);

    if (*token <= 8 || ((*token & (*token - 1)) == 0))
        log_info("D3D12Device::WaitFrameEventX: "
                 "type=%u timeout=%u ancillary=%p "
                 "flags=0x%x token=%llu%s",
                 event_type,
                 timeout_ms,
                 ancillary,
                 flags,
                 (unsigned long long)*token,
                 event_type == 2 ? " (paced)" : "");

    return S_OK;
}

static uint32_t descriptor_increment_size(uint32_t type)
{
    switch (type) {
    case 0: /* CBV_SRV_UAV */
    case 4: /* XBOX_EXTRA_CBV_SRV_UAV */
        return 32;

    case 1: /* SAMPLER */
        return 16;

    case 2: /* RTV */
        return 32;

    case 3: /* DSV */
        return 32;

    default:
        log_warn("Unknown descriptor heap type: %u", type);
        return 0;
    }
}

static uint32_t PE_MS_ABI device_get_descriptor_handle_increment_size(struct xbox_device *device,
                                                                      uint32_t type)
{
    uint32_t size = descriptor_increment_size(type);

    log_info("D3D12Device::GetDescriptorHandleIncrementSize: "
             "caller=%p device=%p type=%u size=%u",
             __builtin_return_address(0),
             (void *)device,
             type,
             size);

    return size;
}

static const uint8_t resource_iid[16] = {
    0xbe,
    0x42,
    0x64,
    0x69,
    0x2e,
    0xa7,
    0x59,
    0x40,
    0xbc,
    0x79,
    0x5b,
    0x5c,
    0x98,
    0x04,
    0x0f,
    0xad,
};

struct d3d12_resource_desc {
    uint32_t dimension;
    uint32_t padding;

    uint64_t alignment;
    uint64_t width;

    uint32_t height;
    uint16_t depth_or_array_size;
    uint16_t mip_levels;

    uint32_t format;
    uint32_t sample_count;
    uint32_t sample_quality;
    uint32_t layout;
    uint32_t flags;
    uint32_t reserved;
};

_Static_assert(sizeof(struct d3d12_resource_desc) == 56, "Invalid resource descriptor layout");

_Static_assert(offsetof(struct d3d12_resource_desc, width) == 16,
               "Invalid resource descriptor width offset");

_Static_assert(offsetof(struct d3d12_resource_desc, flags) == 48,
               "Invalid resource descriptor flags offset");

/* Only the first two entries of the exported hook table are used here. */
struct xmem_allocation_hooks {
    void *(PE_MS_ABI *allocate)(size_t size, uint64_t attributes);
    void(PE_MS_ABI *release)(void *address, uint64_t attributes);
};

/*
 * The title dispatches display allocations through allocator 128. Its pool
 * hook handles page class 2 and rounds individual requests to 64 KiB.
 * Other attribute fields have not been established for this resource path.
 */
#define DISPLAY_XMEM_ATTRIBUTES ((UINT64_C(128) << 16) | (UINT64_C(2) << 14))

struct xbox_resource {
    struct com_object base;

    uint64_t gpu_address;
    void *owned_mapping;
    size_t owned_length;
    uint64_t owned_size; /* usable bytes from gpu_address */
    void(PE_MS_ABI *release_display_memory)(void *, uint64_t);
    struct d3d12_resource_desc desc;
    uint32_t initial_state;
    /* Shared backing survives guest resource destruction until the GPU retires. */
    struct vulkan_image_backing *vulkan_image;
    struct xbox_resource *resource_next;
};

static struct vulkan_image_backing *resource_get_vulkan_image(struct xbox_resource *, bool);
static bool native_guest_read(void *, uint64_t, void *, size_t);
static struct vulkan_image_backing *device_get_vulkan_image(struct xbox_device *, uint64_t);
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

static void resource_register_vulkan_backing(struct xbox_resource *);
static void resource_unregister_vulkan_backing(struct xbox_resource *);
static void placed_resource_destroy(struct com_object *object)
{
    resource_unregister_vulkan_backing((struct xbox_resource *)object);
}

static int32_t PE_MS_ABI queue_present_x(struct xbox_command_queue *queue,
                                         uint32_t plane_count,
                                         const struct xbox_present_plane *planes,
                                         const void *parameters)
{
    log_info("D3D12CommandQueue::PresentX: "
             "caller=%p queue=%p planes=%u parameters=%p",
             __builtin_return_address(0),
             (void *)queue,
             plane_count,
             (const void *)parameters);

    if (plane_count && !planes)
        PATCH_RETURN_ERROR(E_POINTER);

    for (uint32_t i = 0; i < plane_count; ++i) {
        const struct xbox_present_plane *plane = &planes[i];

        log_info("Present plane[%u]: token=%llu resources=%u "
                 "color_space=%d scale_filter=%d flags=0x%x",
                 i,
                 (unsigned long long)plane->token,
                 plane->resource_count,
                 plane->color_space,
                 plane->scale_filter,
                 plane->flags);

        if (plane->resource_count && !plane->resources)
            PATCH_RETURN_ERROR(E_POINTER);

        for (uint32_t j = 0; j < plane->resource_count; ++j) {
            struct xbox_resource *resource = plane->resources[j];

            if (!resource)
                PATCH_RETURN_ERROR(E_POINTER);

            log_info("Present resource[%u]: object=%p "
                     "address=0x%llx size=%llux%u format=%u",
                     j,
                     (void *)resource,
                     (unsigned long long)resource->gpu_address,
                     (unsigned long long)resource->desc.width,
                     resource->desc.height,
                     resource->desc.format);
        }

        if (plane->source_rects) {
            const struct d3d12_rect *rect = plane->source_rects;

            log_info("Present source rectangle: [%d,%d,%d,%d]",
                     rect->left,
                     rect->top,
                     rect->right,
                     rect->bottom);
        }
    }

    struct queue_job *job = calloc(1, sizeof(*job));
    if (!job)
        return E_OUTOFMEMORY;
    job->kind = QUEUE_JOB_PRESENT;
    job->bytes = sizeof(*job);
    job->has_plane = plane_count != 0;
    if (plane_count) {
        job->token = planes[0].token;
        if (planes[0].resource_count) {
            job->present_address = planes[0].resources[0]->gpu_address;
            job->present_image = resource_get_vulkan_image(planes[0].resources[0], true);
            if (job->present_image)
                atomic_store_explicit(&job->present_image->present_seen, true, memory_order_release);
        }
    }
    if (!queue_enqueue(queue, job)) {
        queue_job_free(job);
        return E_FAIL;
    }
    return S_OK;
}

static void queue_publish_present(struct xbox_command_queue *queue,
                                  struct vulkan_image_backing *image)
{
    if (!image)
        return;
    if (!queue_present_vulkan(queue, image)) {
        static atomic_uint misses;
        unsigned n = atomic_fetch_add(&misses, 1) + 1;
        if (n <= 8 || !(n & (n - 1)))
            log_err("[native] PresentX failed (%u)", n);
    }
}

static uint64_t PE_MS_ABI resource_get_gpu_virtual_address(struct xbox_resource *resource)
{
    log_dbg("D3D12Resource::GetGPUVirtualAddress: "
            "object=%p address=0x%llx",
            (void *)resource,
            (unsigned long long)resource->gpu_address);

    if (resource->base.debug_object_mapping_size) {
        long page_size = sysconf(_SC_PAGESIZE);
        log_info("Resource vtable watch: object=%p actual=%p expected=%p caller=%p",
                 (void *)resource,
                 (void *)resource->base.methods,
                 (void *)resource->base.debug_expected_methods,
                 __builtin_return_address(0));
        if (resource->base.methods != resource->base.debug_expected_methods) {
            log_err(
                "Resource vtable watch: already corrupted before GetGPUVirtualAddress returned");
            PATCH_ABORT();
        }
        if (page_size <= 0 || mprotect(resource, (size_t)page_size, PROT_READ) != 0) {
            log_err("Resource vtable watch: mprotect failed");
            PATCH_ABORT();
        }
        log_info(
            "Resource vtable watch: armed read-only page object=%p bytes=%ld (first write traps)",
            (void *)resource,
            page_size);
    }
    return resource->gpu_address;
}

struct d3d12_range {
    size_t begin;
    size_t end;
};

static int32_t PE_MS_ABI resource_map(struct xbox_resource *resource,
                                      uint32_t subresource,
                                      const struct d3d12_range *range,
                                      void **out)
{
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    log_info("D3D12Resource::Map: caller=%p object=%p "
             "subresource=%u address=0x%llx "
             "range=[0x%zx, 0x%zx] has_range=%d",
             __builtin_return_address(0),
             (void *)resource,
             subresource,
             (unsigned long long)resource->gpu_address,
             range ? range->begin : 0,
             range ? range->end : 0,
             range != NULL);

    if (subresource != 0)
        PATCH_RETURN_ERROR(E_NOTIMPL);

    if (!resource->gpu_address)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    if (range && range->end < range->begin)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    if (range && resource->owned_size && range->end > resource->owned_size)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    *out = (void *)(uintptr_t)resource->gpu_address;

    return S_OK;
}

#include <stdio.h>

static void PE_MS_ABI resource_unmap(struct xbox_resource *resource,
                                     uint32_t subresource,
                                     const struct d3d12_range *range)
{
    log_info("D3D12Resource::Unmap: caller=%p object=%p "
             "subresource=%u range=[0x%zx, 0x%zx] "
             "has_range=%d",
             __builtin_return_address(0),
             (void *)resource,
             subresource,
             range ? range->begin : 0,
             range ? range->end : 0,
             range != NULL);
}

/* Microsoft C++ instance-method ABI: RCX=this, RDX=hidden result
 * storage. Return the caller's result pointer in RAX. This is not the
 * free-function aggregate-return ABI. The reverse argument order wrote
 * a 56-byte descriptor over the COM object, including its vtable. */
static struct d3d12_resource_desc *PE_MS_ABI resource_get_desc(struct xbox_resource *resource,
                                                               struct d3d12_resource_desc *out)
{
    log_dbg("D3D12Resource::GetDesc: caller=%p object=%p out=%p",
            __builtin_return_address(0),
            (void *)resource,
            (void *)out);

    *out = resource->desc;

    return out;
}

/* Narrow diagnostic for the exact resource profile implicated in the log.
 * Protect only a dedicated mmap allocation, never a malloc arena page.
 * This is a first-write trap, not a fix: legitimate writes to other fields
 * on the same page can also stop execution. */
static bool resource_watch_profile(const struct d3d12_resource_desc *desc)
{
    const char *enabled = getenv("LOADER_D3D12_WATCH_RESOURCE");
    return enabled && strcmp(enabled, "1") == 0 && desc->dimension == 3 && desc->width == 2048 &&
           desc->height == 456 && desc->depth_or_array_size == 1 && desc->mip_levels == 4 &&
           desc->format == 42 && desc->layout == 0x102;
}

static int32_t create_resource(struct xbox_device *device,
                               uint64_t address,
                               const struct d3d12_resource_desc *desc,
                               uint32_t initial_state,
                               const uint8_t *iid,
                               void **out)
{
    if (!iid_equal(iid, resource_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_resource *resource =
        (struct xbox_resource *)com_create_internal(sizeof(*resource),
                                                    "Resource",
                                                    resource_iid,
                                                    &device->base,
                                                    true,
                                                    resource_watch_profile(desc));

    if (resource == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    resource->gpu_address = address;
    resource->desc = *desc;
    resource->initial_state = initial_state;
    resource->base.destroy = placed_resource_destroy;
    resource_register_vulkan_backing(resource);

    COM_METHOD(&resource->base, 8, resource_map);
    COM_METHOD(&resource->base, 9, resource_unmap);
    COM_METHOD(&resource->base, 10, resource_get_desc);
    COM_METHOD(&resource->base, 11, resource_get_gpu_virtual_address);

    *out = resource;

    com_log_created(&resource->base);

    return S_OK;
}

static int32_t PE_MS_ABI device_create_placed_resource_x(struct xbox_device *device,
                                                         uint64_t address,
                                                         const struct d3d12_resource_desc *desc,
                                                         uint32_t initial_state,
                                                         const void *clear_value,
                                                         const uint8_t *iid,
                                                         void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreatePlacedResourceX", iid);

    log_info("D3D12Device::CreatePlacedResourceX: "
             "caller=%p address=0x%llx state=0x%x clear=%p",
             __builtin_return_address(0),
             (unsigned long long)address,
             initial_state,
             clear_value);

    log_info("ResourceDesc: dimension=%u alignment=0x%llx "
             "width=0x%llx height=%u depth=%u mips=%u "
             "format=%u samples=%u quality=%u "
             "layout=0x%x flags=0x%x reserved=0x%x",
             desc->dimension,
             (unsigned long long)desc->alignment,
             (unsigned long long)desc->width,
             desc->height,
             (unsigned int)desc->depth_or_array_size,
             (unsigned int)desc->mip_levels,
             desc->format,
             desc->sample_count,
             desc->sample_quality,
             desc->layout,
             desc->flags,
             desc->reserved);

    return create_resource(device, address, desc, initial_state, iid, out);
}

static const uint8_t descriptor_heap_iid[16] = {
    0x1d,
    0x47,
    0xfb,
    0x8e,
    0x6c,
    0x61,
    0x49,
    0x4f,
    0x90,
    0xf7,
    0x12,
    0x7b,
    0xb7,
    0x63,
    0xfa,
    0x51,
};

struct d3d12_descriptor_heap_desc {
    uint32_t type;
    uint32_t num_descriptors;
    uint32_t flags;
    uint32_t node_mask;

    void *backing_address;
    uint64_t backing_size;
};

_Static_assert(sizeof(struct d3d12_descriptor_heap_desc) == 32,
               "Invalid Xbox descriptor heap descriptor layout");

_Static_assert(offsetof(struct d3d12_descriptor_heap_desc, backing_address) == 0x10,
               "Invalid descriptor backing address offset");

struct xbox_descriptor_heap {
    struct com_object base;

    struct d3d12_descriptor_heap_desc desc;

    uint32_t increment_size;

    void *memory;
    size_t memory_size;
    bool owns_memory;
};

static void descriptor_heap_destroy(struct com_object *object)
{
    struct xbox_descriptor_heap *heap = (struct xbox_descriptor_heap *)object;

    if (heap->owns_memory && heap->memory != NULL)
        owned_host_unmap(heap->memory, heap->memory_size);
}

static uint64_t PE_MS_ABI descriptor_heap_get_cpu_start(struct xbox_descriptor_heap *heap)
{
    log_dbg("DescriptorHeap::GetCPUDescriptorHandleForHeapStart: "
            "object=%p address=%p",
            (void *)heap,
            heap->memory);

    return (uintptr_t)heap->memory;
}

static uint64_t PE_MS_ABI descriptor_heap_get_gpu_start(struct xbox_descriptor_heap *heap)
{
    uint64_t address = 0;

    if (heap->desc.flags & 1)
        address = (uintptr_t)heap->memory;

    log_dbg("DescriptorHeap::GetGPUDescriptorHandleForHeapStart: "
            "object=%p address=0x%llx",
            (void *)heap,
            (unsigned long long)address);

    return address;
}

static int32_t PE_MS_ABI
device_create_descriptor_heap(struct xbox_device *device,
                              const struct d3d12_descriptor_heap_desc *desc,
                              const uint8_t *iid,
                              void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreateDescriptorHeap", iid);

    log_info("D3D12Device::CreateDescriptorHeap: "
             "caller=%p type=%u count=%u "
             "flags=0x%x node_mask=0x%x",
             __builtin_return_address(0),
             desc->type,
             desc->num_descriptors,
             desc->flags,
             desc->node_mask);

    if (!iid_equal(iid, descriptor_heap_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    uint32_t increment = descriptor_increment_size(desc->type);

    if (!increment || !desc->num_descriptors || desc->num_descriptors > SIZE_MAX / increment)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    struct xbox_descriptor_heap *heap = (struct xbox_descriptor_heap *)com_create(
        sizeof(*heap), "DescriptorHeap", descriptor_heap_iid, &device->base, true);

    if (heap == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    heap->desc = *desc;
    heap->increment_size = increment;
    heap->memory_size = (size_t)desc->num_descriptors * increment;

    log_info("DescriptorHeap backing validation: "
             "flags=0x%x address=%p "
             "provided_size=0x%llx required_size=0x%zx",
             desc->flags,
             desc->backing_address,
             (unsigned long long)desc->backing_size,
             heap->memory_size);

    if (desc->backing_address != NULL && desc->backing_size != 0) {
        if (desc->backing_size < heap->memory_size) {
            com_release(&heap->base);
            PATCH_RETURN_ERROR(E_INVALIDARG);
        }

        heap->memory = desc->backing_address;
        heap->owns_memory = false;
    } else {
        heap->desc.backing_address = NULL;
        heap->desc.backing_size = 0;

        heap->memory = mmap(NULL,
                            heap->memory_size,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                            -1,
                            0);

        if (heap->memory == MAP_FAILED) {
            heap->memory = NULL;
            com_release(&heap->base);
            PATCH_RETURN_ERROR(E_OUTOFMEMORY);
        }

        heap->owns_memory = true;
        owned_host_register(heap->memory, heap->memory_size);
    }

    heap->base.destroy = descriptor_heap_destroy;

    COM_METHOD(&heap->base, 9, descriptor_heap_get_cpu_start);
    COM_METHOD(&heap->base, 10, descriptor_heap_get_gpu_start);

    *out = heap;

    log_info("DescriptorHeap backing: address=%p "
             "size=0x%zx requested=%p requested_size=0x%llx "
             "owns_memory=%d",
             heap->memory,
             heap->memory_size,
             desc->backing_address,
             (unsigned long long)desc->backing_size,
             heap->owns_memory);

    com_log_created(&heap->base);

    return S_OK;
}

/* Discovery-only GFX10 buffer descriptors (V#), using the public AMD
 * SQ_BUF_RSRC fields and LLVM GFX10 format numbers. The GPU address is
 * currently a guest/host VA, NOT a Vulkan buffer device address. Do not
 * submit these directly to a real GPU. Image T# encoding is separate. */
static bool gfx10_buffer_views_enabled(void)
{
    /* Enabled by default; explicit 0 retains the discovery-only path. */
    const char *v = getenv("LOADER_GFX10_BUFFER_VIEWS");
    return !v || strcmp(v, "0") != 0;
}

static bool gfx10_buffer_format(uint32_t dxgi, uint32_t *bytes, uint32_t *code)
{
    switch (dxgi) {
    case 2:
        *bytes = 16;
        *code = 77;
        return true; /* RGBA32_FLOAT */
    case 3:
        *bytes = 16;
        *code = 75;
        return true;
    case 4:
        *bytes = 16;
        *code = 76;
        return true;
    case 10:
        *bytes = 8;
        *code = 71;
        return true; /* RGBA16_FLOAT */
    case 12:
        *bytes = 8;
        *code = 69;
        return true; /* RGBA16_UINT */
    case 57:
        *bytes = 2;
        *code = 11;
        return true; /* R16_UINT */
    case 16:
        *bytes = 8;
        *code = 64;
        return true;
    case 17:
        *bytes = 8;
        *code = 62;
        return true;
    case 18:
        *bytes = 8;
        *code = 63;
        return true;
    case 36:
        *bytes = 4;
        *code = 27;
        return true; /* RG16_UINT */
    case 41:
        *bytes = 4;
        *code = 22;
        return true;
    case 42:
        *bytes = 4;
        *code = 20;
        return true;
    case 43:
        *bytes = 4;
        *code = 21;
        return true;
    default:
        return false;
    }
}

static bool gfx10_build_buffer_view(const struct xbox_resource *resource,
                                    uint32_t format,
                                    uint32_t mapping,
                                    uint64_t first,
                                    uint32_t count,
                                    uint32_t structure_stride,
                                    uint32_t flags,
                                    uint32_t words[8])
{
    if (!resource || resource->desc.dimension != 1 || !resource->gpu_address || !count ||
        !(mapping & 0x1000) || (mapping & ~0x1fffu))
        return false;

    uint32_t bytes, code, stride, records, oob;
    if (flags == 1 && format == 39 && structure_stride == 0) {
        /* Raw R32_TYPELESS: API elements are DWORDs; V# bounds are bytes. */
        if (count > UINT32_MAX / 4u)
            return false;
        bytes = 4;
        code = 22;
        stride = 0;
        records = count * 4u;
        oob = 3;
    } else if (flags == 0 && format == 0 && structure_stride && structure_stride <= 0x3fff &&
               !(structure_stride & 3u)) {
        /* Structured views use unformatted buffer operations. */
        bytes = structure_stride;
        code = 22;
        stride = bytes;
        records = count;
        oob = 0;
    } else if (flags == 0 && structure_stride == 0 && gfx10_buffer_format(format, &bytes, &code)) {
        stride = bytes;
        records = count;
        oob = 0;
    } else {
        return false;
    }

    uint64_t width = resource->desc.width;
    if (first > width / bytes)
        return false;
    uint64_t offset = first * bytes;
    uint64_t span = (uint64_t)count * bytes;
    if (span > width - offset || offset > UINT64_MAX - resource->gpu_address)
        return false;
    uint64_t va = resource->gpu_address + offset;
    if (va >= (UINT64_C(1) << 48) || span > (UINT64_C(1) << 48) - va)
        return false;

    uint32_t selectors = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t component = (mapping >> (3 * i)) & 7u;
        if (component > 5)
            return false;
        uint32_t selector = component < 4 ? component + 4 : component - 4;
        selectors |= selector << (3 * i);
    }

    memset(words, 0, 8 * sizeof(*words));
    words[0] = (uint32_t)va;
    words[1] = (uint32_t)(va >> 32) | (stride << 16);
    words[2] = records;
    words[3] = selectors | (code << 12) | (1u << 24) | (oob << 28);
    return true;
}

/* Experimental GFX10.3 T# descriptors for explicit, non-XOR
 * color surfaces (including 256-byte microtiled mip chains). References: Mesa gfx10-rsrc.json
 * (SQ_IMG_RSRC) and ac_descriptors.c (GFX10 texture descriptors and linear pitch). Guest VA is not
 * a Vulkan device address. Never submit these to a GPU. Layout 0, depth/stencil, MSAA and
 * macrotiled mip chains require additional surface metadata; do not guess their addressing or
 * compression. */
static bool gfx10_image_views_enabled(void)
{
    /* Enabled by default; explicit 0 retains the discovery-only path. */
    const char *v = getenv("LOADER_GFX10_IMAGE_VIEWS");
    return !v || strcmp(v, "0") != 0;
}

static bool gfx10_image_format(uint32_t dxgi, uint32_t *bytes, uint32_t *code, uint32_t *channels)
{
    switch (dxgi) {
    case 2:
        *bytes = 16;
        *code = 77;
        *channels = 4;
        return true;
    case 10:
        *bytes = 8;
        *code = 71;
        *channels = 4;
        return true;
    case 16:
        *bytes = 8;
        *code = 64;
        *channels = 2;
        return true;
    case 26:
        *bytes = 4;
        *code = 43;
        *channels = 3;
        return true;
    case 28:
        *bytes = 4;
        *code = 56;
        *channels = 4;
        return true;
    case 29:
        *bytes = 4;
        *code = 130;
        *channels = 4;
        return true;
    case 49:
        *bytes = 2;
        *code = 14;
        *channels = 2;
        return true; /* RG8 UNORM */
    case 56:
        *bytes = 2;
        *code = 7;
        *channels = 1;
        return true; /* R16 UNORM */
    case 58:
        *bytes = 2;
        *code = 8;
        *channels = 1;
        return true; /* R16 SNORM */
    case 54:
        *bytes = 2;
        *code = 13;
        *channels = 1;
        return true; /* R16 FLOAT */
    case 35:
        *bytes = 4;
        *code = 23;
        *channels = 2;
        return true; /* RG16 UNORM */
    case 71:
        *bytes = 8;
        *code = 169;
        *channels = 4;
        return true;
    case 72:
        *bytes = 8;
        *code = 170;
        *channels = 4;
        return true;
    case 74:
        *bytes = 16;
        *code = 171;
        *channels = 4;
        return true;
    case 75:
        *bytes = 16;
        *code = 172;
        *channels = 4;
        return true;
    case 77:
        *bytes = 16;
        *code = 173;
        *channels = 4;
        return true;
    case 78:
        *bytes = 16;
        *code = 174;
        *channels = 4;
        return true;
    case 80:
        *bytes = 8;
        *code = 175;
        *channels = 1;
        return true;
    case 81:
        *bytes = 8;
        *code = 176;
        *channels = 1;
        return true;
    case 83:
        *bytes = 16;
        *code = 177;
        *channels = 2;
        return true;
    case 84:
        *bytes = 16;
        *code = 178;
        *channels = 2;
        return true;
    case 95:
        *bytes = 16;
        *code = 179;
        *channels = 3;
        return true;
    case 96:
        *bytes = 16;
        *code = 180;
        *channels = 3;
        return true;
    case 98:
        *bytes = 16;
        *code = 181;
        *channels = 4;
        return true;
    case 99:
        *bytes = 16;
        *code = 182;
        *channels = 4;
        return true;
    case 34:
        *bytes = 4;
        *code = 29;
        *channels = 2;
        return true;
    case 41:
        *bytes = 4;
        *code = 22;
        *channels = 1;
        return true;
    case 42:
        *bytes = 4;
        *code = 20;
        *channels = 1;
        return true;
    case 57:
        *bytes = 2;
        *code = 11;
        *channels = 1;
        return true;
    case 61:
    case 65:
        *bytes = 1;
        *code = 1;
        *channels = 1;
        return true;
    case 62:
        *bytes = 1;
        *code = 5;
        *channels = 1;
        return true;
    case 3:
        *bytes = 16;
        *code = 75;
        *channels = 4;
        return true;
    case 4:
        *bytes = 16;
        *code = 76;
        *channels = 4;
        return true;
    case 11:
        *bytes = 8;
        *code = 65;
        *channels = 4;
        return true;
    case 12:
        *bytes = 8;
        *code = 69;
        *channels = 4;
        return true;
    case 13:
        *bytes = 8;
        *code = 66;
        *channels = 4;
        return true;
    case 14:
        *bytes = 8;
        *code = 70;
        *channels = 4;
        return true;
    case 17:
        *bytes = 8;
        *code = 62;
        *channels = 2;
        return true;
    case 18:
        *bytes = 8;
        *code = 63;
        *channels = 2;
        return true;
    case 24:
        *bytes = 4;
        *code = 44;
        *channels = 4;
        return true;
    case 25:
        *bytes = 4;
        *code = 48;
        *channels = 4;
        return true;
    case 30:
        *bytes = 4;
        *code = 60;
        *channels = 4;
        return true;
    case 31:
        *bytes = 4;
        *code = 57;
        *channels = 4;
        return true;
    case 32:
        *bytes = 4;
        *code = 61;
        *channels = 4;
        return true;
    case 36:
        *bytes = 4;
        *code = 27;
        *channels = 2;
        return true;
    case 37:
        *bytes = 4;
        *code = 24;
        *channels = 2;
        return true;
    case 38:
        *bytes = 4;
        *code = 28;
        *channels = 2;
        return true;
    case 43:
        *bytes = 4;
        *code = 21;
        *channels = 1;
        return true;
    case 50:
        *bytes = 2;
        *code = 18;
        *channels = 2;
        return true;
    case 51:
        *bytes = 2;
        *code = 15;
        *channels = 2;
        return true;
    case 52:
        *bytes = 2;
        *code = 19;
        *channels = 2;
        return true;
    case 59:
        *bytes = 2;
        *code = 12;
        *channels = 1;
        return true;
    case 63:
        *bytes = 1;
        *code = 2;
        *channels = 1;
        return true;
    case 64:
        *bytes = 1;
        *code = 6;
        *channels = 1;
        return true;
    default:
        return false;
    }
}

/* GFX10 AddrLib ComputeSurfaceInfoMicroTiled: no packed mip tail;
 * each level is padded to a 256-byte microtile, smallest level first.
 * ShiftCeil dimensions are used for storage, not logical view dimensions.
 * Restricted here to uncompressed 2D color surfaces. */
static bool gfx10_micro_mip_size(
    uint64_t width, uint32_t height, uint32_t bytes, uint32_t levels, uint64_t *out)
{
    static const uint8_t tw[] = {16, 16, 8, 8, 4};
    static const uint8_t th[] = {16, 8, 8, 4, 4};
    if (!width || width > 16384 || !height || height > 16384 || !bytes || bytes > 16 ||
        (bytes & (bytes - 1)) || !levels)
        return false;
    uint32_t extent = width > height ? (uint32_t)width : height;
    uint32_t max_levels = 1;
    while (extent > 1) {
        extent >>= 1;
        ++max_levels;
    }
    if (levels > max_levels)
        return false;
    unsigned b = (unsigned)__builtin_ctz(bytes);
    uint64_t total = 0, w = width, h = height;
    for (uint32_t i = 0; i < levels; ++i) {
        total += ((w + tw[b] - 1) / tw[b]) * ((h + th[b] - 1) / th[b]) * 256u;
        w = (w + 1) / 2;
        h = (h + 1) / 2;
    }
    *out = total;
    return true;
}

/* AddrLib Gfx10Lib::Block4K_Log2_3d: thick non-XOR 4 KiB blocks.
 * Single mip, uncompressed storage, bounded to D3D12 3D extents.
 * This describes allocation geometry, not a CPU swizzle implementation. */
static bool
gfx10_volume_4k_size(uint64_t width, uint32_t height, uint32_t depth, uint32_t bytes, uint64_t *out)
{
    static const uint8_t log2_block[5][3] = {{4, 4, 4}, {3, 4, 4}, {3, 4, 3}, {3, 3, 3}, {2, 3, 3}};
    if (!width || width > 2048 || !height || height > 2048 || !depth || depth > 2048 || !bytes ||
        bytes > 16 || (bytes & (bytes - 1)))
        return false;
    unsigned b = (unsigned)__builtin_ctz(bytes);
    uint32_t x = 1u << log2_block[b][0];
    uint32_t y = 1u << log2_block[b][1];
    uint32_t z = 1u << log2_block[b][2];
    *out = ((width + x - 1) / x) * ((height + y - 1) / y) * ((depth + z - 1) / z) * UINT64_C(4096);
    return true;
}

static uint32_t gfx10_view_dword(const void *data, unsigned index)
{
    uint32_t value;
    memcpy(&value, (const uint8_t *)data + 4u * index, sizeof(value));
    return value;
}

/* Return a reason on failure, NULL on success. The union is decoded by
 * view dimension: in particular, unused UAV union words are not inputs. */
static const char *gfx10_build_image_view(const struct xbox_resource *r,
                                          uint32_t format,
                                          uint32_t dim,
                                          uint32_t mapping,
                                          const void *data,
                                          bool uav,
                                          uint32_t words[8])
{
    if (!gfx10_image_views_enabled())
        return "image encoder disabled";
    if (!r || !data)
        return "missing image resource or view";
    const struct d3d12_resource_desc *d = &r->desc;
    if (d->layout == 0)
        return "opaque image layout";
    if (d->flags & 2u)
        return "depth stencil image";
    if (d->sample_count != 1 || dim == 6 || dim == 7)
        return "multisample image";
    bool volume = d->dimension == 4;
    if (volume && (dim != 8 || d->layout != 0x105 || d->mip_levels != 1 || (d->flags & 3u)))
        return "volume image layout";
    if (!d->mip_levels || d->mip_levels > 15 ||
        (d->mip_levels != 1 && (d->layout != 0x102 || (d->flags & 3u))))
        return "image mip chain layout";
    if (!volume &&
        (d->depth_or_array_size != 1 ||
         !((dim == 2 && d->dimension == 2 && d->height == 1) || (dim == 4 && d->dimension == 3))))
        return "image view dimension";

    uint32_t mode;
    if (d->layout == 0x100 || d->layout == 1)
        mode = 0;
    else if (d->layout == 0x102 && dim == 4)
        mode = 2;
    else if (d->layout == 0x105 && (dim == 4 || volume))
        mode = 5;
    else if (d->layout == 0x10a && dim == 4 && !volume)
        mode = 10;
    else
        return "unsupported image swizzle";

    uint32_t bytes, code, channels;
    if (format != d->format || !gfx10_image_format(format, &bytes, &code, &channels))
        return "unsupported image format";
    bool bc = code >= 169 && code <= 182;
    if (bc && (uav || volume || !mode))
        return "BC image layout unsupported";
    if (mode == 10 && (!bc || bytes != 16 || d->mip_levels != 1 || uav || (d->flags & 3u)))
        return "unverified 64K image layout";
    if (uav && (!(d->flags & 4u) || format == 29))
        return "unsupported image UAV format or flags";

    uint32_t mip = gfx10_view_dword(data, 0);
    if (mip >= d->mip_levels)
        return "image mip out of range";
    uint32_t last_mip = mip;
    uint32_t first_slice = 0, last_slice = 0;
    if (volume) {
        uint32_t depth = d->depth_or_array_size;
        if (!depth || depth > 2048)
            return "volume depth unsupported";
        last_slice = depth - 1;
        if (uav) {
            first_slice = gfx10_view_dword(data, 1);
            uint32_t count = gfx10_view_dword(data, 2);
            if (first_slice >= depth)
                return "volume first slice out of range";
            if (count == UINT32_MAX)
                count = depth - first_slice;
            if (!count || count > depth - first_slice)
                return "volume slice count out of range";
            last_slice = first_slice + count - 1;
        }
    }
    if (uav) {
        if (dim == 4 && gfx10_view_dword(data, 1))
            return "image plane unsupported";
    } else {
        uint32_t levels = gfx10_view_dword(data, 1);
        if (levels == UINT32_MAX)
            levels = d->mip_levels - mip;
        if (!levels || levels > d->mip_levels - mip)
            return "image mip range unsupported";
        last_mip = mip + levels - 1;
        if (dim == 4 && gfx10_view_dword(data, 2))
            return "image plane unsupported";
        uint32_t lod = gfx10_view_dword(data, dim == 4 ? 3 : 2);
        if (lod & 0x7fffffffu)
            return "image minimum LOD unsupported";
    }
    if (!(mapping & 0x1000u) || (mapping & ~0x1fffu))
        return "invalid image component mapping";

    uint32_t selectors = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t c = (mapping >> (3 * i)) & 7u, sel;
        if (c > 5)
            return "invalid image component selector";
        if (c >= 4)
            sel = c - 4; /* constant 0 / 1 */
        else if (format == 65)
            sel = c == 3 ? 4 : 0; /* A8 stored in R */
        else if (c < channels)
            sel = c + 4;
        else
            sel = c == 3 ? 1 : 0;
        selectors |= sel << (3 * i);
    }

    uint64_t va = r->gpu_address;
    uint64_t alignment = mode == 10 ? 65536 : mode == 5 ? 4096
                                                        : 256;
    if (!va || (va & (alignment - 1)) || va >= (UINT64_C(1) << 48))
        return "image address unsupported";
    if (!d->width || d->width > 16384 || !d->height || d->height > 16384)
        return "image extent unsupported";

    uint32_t width = (uint32_t)d->width;
    uint32_t height = d->height;
    uint32_t pitch = 0;
    uint64_t footprint;
    if (volume) {
        if (!gfx10_volume_4k_size(width, height, d->depth_or_array_size, bytes, &footprint))
            return "volume footprint unsupported";
    } else if (!mode) {
        pitch = ((width * bytes + 255u) & ~255u) / bytes;
        /* Restrict to low pitch bits; no GFX10.3 PITCH_MSB needed. */
        if (pitch > 8192)
            return "linear image pitch unsupported";
        footprint = (uint64_t)pitch * bytes * height;
    } else if (mode == 2) {
        if (bc) {
            unsigned b = (unsigned)__builtin_ctz(bytes);
            static const unsigned tw[] = {16, 16, 8, 8, 4}, th[] = {16, 8, 8, 4, 4};
            footprint = 0;
            unsigned w = width, h = height;
            for (unsigned m = 0; m < d->mip_levels; ++m) {
                unsigned ew = (w + 3) / 4, eh = (h + 3) / 4;
                footprint +=
                    (uint64_t)((ew + tw[b] - 1) / tw[b]) * ((eh + th[b] - 1) / th[b]) * 256;
                w = (w + 1) / 2;
                h = (h + 1) / 2;
            }
        } else if (!gfx10_micro_mip_size(width, height, bytes, d->mip_levels, &footprint))
            return "image mip footprint unsupported";
    } else if (mode == 10) {
        /* A 64 KiB tile holds 64x64 sixteen-byte BC blocks (256x256 texels). */
        footprint = (uint64_t)((width + 255u) / 256u) * ((height + 255u) / 256u) * 65536u;
    } else {
        static const uint8_t tw[2][5] = {{16, 16, 8, 8, 4}, {64, 64, 32, 32, 16}};
        static const uint8_t th[2][5] = {{16, 8, 8, 4, 4}, {64, 32, 32, 16, 16}};
        unsigned m = mode == 5, b = (unsigned)__builtin_ctz(bytes);
        unsigned ew = bc ? (width + 3) / 4 : width, eh = bc ? (height + 3) / 4 : height;
        footprint = (uint64_t)((ew + tw[m][b] - 1) / tw[m][b]) * ((eh + th[m][b] - 1) / th[m][b]) *
                    alignment;
    }
    if (footprint > (UINT64_C(1) << 48) - va || (r->owned_size && footprint > r->owned_size))
        return "image footprint out of bounds";

    uint32_t w = width - 1, h = height - 1;
    memset(words, 0, 8 * sizeof(*words));
    words[0] = (uint32_t)(va >> 8);
    words[1] = (uint32_t)(va >> 40) | (code << 20) | ((w & 3u) << 30);
    words[2] = (w >> 2) | (h << 14) | (1u << 31);
    /* Base VA and dimensions describe the entire surface, not the selected mip. */
    words[3] = selectors | (mip << 12) | (last_mip << 16) | (mode << 20) |
               ((volume     ? 10u
                 : dim == 2 ? 8u
                            : 9u)
                << 28);
    words[4] = volume ? (last_slice | (first_slice << 16)) : (mode ? 0 : pitch - 1);
    /* GFX10 ARRAY_PITCH bit 0 selects UAV slice semantics for 3D. */
    words[5] = (4u << 20) | ((d->mip_levels - 1u) << 4) | (volume && uav ? 1u : 0u);
    return NULL;
}

static void gfx10_store_image_view(const char *kind, uint64_t destination, const uint32_t words[8])
{
    memcpy((void *)(uintptr_t)destination, words, 32);
    log_dbg("GFX10 image %s: dst=%#llx words=%08x %08x %08x %08x "
            "%08x %08x %08x %08x (experimental)",
            kind,
            (unsigned long long)destination,
            words[0],
            words[1],
            words[2],
            words[3],
            words[4],
            words[5],
            words[6],
            words[7]);
}

static void gfx10_log_view(const char *kind,
                           const struct xbox_resource *r,
                           uint32_t format,
                           uint32_t dimension,
                           uint64_t destination,
                           const char *reason)
{
    const char *dbg = getenv("LOADER_UI_SHADER_DEBUG");
    if (dbg && !strcmp(dbg, "1") && r) {
        static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        static uint64_t keys[64];
        static unsigned used;
        uint64_t key = ((uint64_t)format << 32) | ((uint64_t)dimension << 24) | r->desc.layout;
        pthread_mutex_lock(&lock);
        unsigned i;
        for (i = 0; i < used; ++i)
            if (keys[i] == key)
                break;
        if (i == used && used < 64) {
            keys[used++] = key;
            log_dbg("UI shader image view rejected: %s format=%u dim=%u layout=%#x mips=%u "
                    "size=%llux%u",
                    reason,
                    format,
                    dimension,
                    r->desc.layout,
                    r->desc.mip_levels,
                    (unsigned long long)r->desc.width,
                    r->desc.height);
        }
        pthread_mutex_unlock(&lock);
    }
    log_err("Non-null %s encoding not implemented: reason=%s format=%u view_dim=%u "
            "resource_dim=%u resource_format=%u width=%llu height=%u depth=%u "
            "mips=%u layout=%#x resource_flags=%#x va=%#llx destination=%#llx",
            kind,
            reason,
            format,
            dimension,
            r ? r->desc.dimension : 0,
            r ? r->desc.format : 0,
            (unsigned long long)(r ? r->desc.width : 0),
            r ? r->desc.height : 0,
            r ? r->desc.depth_or_array_size : 0,
            r ? r->desc.mip_levels : 0,
            r ? r->desc.layout : 0,
            r ? r->desc.flags : 0,
            (unsigned long long)(r ? r->gpu_address : 0),
            (unsigned long long)destination);
}

struct d3d12_srv_desc {
    uint32_t format;
    uint32_t dimension;
    uint32_t component_mapping;
    uint32_t padding;

    uint64_t data[3];
};

_Static_assert(sizeof(struct d3d12_srv_desc) == 40, "Invalid SRV descriptor layout");

/* Private image-reference descriptor for the native compatibility backend.
 * It travels through the same guest descriptor copies as a T# but is never
 * submitted as an AMD hardware descriptor. Opaque RT memory is owned by
 * Vulkan, so no Xbox tiling or pitch is needed to sample its native image. */
#define NATIVE_RT_SRV_TAG UINT32_C(0x4e525456)
static bool native_image_srv_reference(const struct xbox_resource *resource,
                                       const struct d3d12_srv_desc *view,
                                       uint32_t words[8])
{
    const struct d3d12_resource_desc *description = &resource->desc;
    uint64_t address = resource->gpu_address;
    unsigned first = gfx10_view_dword(view->data, 0);
    unsigned count = gfx10_view_dword(view->data, 1);
    unsigned plane = gfx10_view_dword(view->data, 2);
    unsigned lod = gfx10_view_dword(view->data, 3);

    if (description->dimension != 3 || description->depth_or_array_size != 1 ||
        !description->width || description->width > 16384 || !description->height ||
        description->height > 16384 || !address || (address & 255u) ||
        address >= (UINT64_C(1) << 48) || view->dimension != 4 ||
        !description->mip_levels || description->mip_levels > 16 ||
        first >= description->mip_levels || plane > UINT16_MAX || view->format > UINT16_MAX ||
        !(view->component_mapping & 0x1000u) || (view->component_mapping & ~0x1fffu))
        return false;
    if (count == UINT32_MAX)
        count = description->mip_levels - first;
    if (!count || count > description->mip_levels - first)
        return false;

    uint32_t selectors = 0;
    for (unsigned index = 0; index < 4; ++index) {
        unsigned selector = (view->component_mapping >> (3 * index)) & 7u;
        if (selector > 5)
            return false;
        selectors |= (selector < 4 ? selector + 4 : selector - 4) << (3 * index);
    }
    uint32_t bytes = 0, code = 0, channels = 0;
    unsigned encoded_format = view->format == 87 ? 28 : view->format == 91 ? 29
                                                                           : view->format;
    (void)gfx10_image_format(encoded_format, &bytes, &code, &channels);
    uint32_t width = (uint32_t)description->width - 1;
    uint32_t height = description->height - 1;
    memset(words, 0, 32);
    words[0] = (uint32_t)(address >> 8);
    words[1] = (uint32_t)(address >> 40) | (code << 20) | ((width & 3u) << 30);
    words[2] = (width >> 2) | (height << 14) | (1u << 31);
    words[3] = selectors | (first << 12) | ((first + count - 1) << 16) |
               (31u << 20) | (9u << 28);
    words[4] = view->format | (plane << 16);
    words[5] = lod;
    words[6] = view->component_mapping;
    words[7] = NATIVE_RT_SRV_TAG;
    return true;
}

static void PE_MS_ABI device_create_shader_resource_view(struct xbox_device *device,
                                                         struct xbox_resource *resource,
                                                         const struct d3d12_srv_desc *desc,
                                                         uint64_t destination)
{
    log_info("D3D12Device::CreateShaderResourceView: "
             "caller=%p device=%p resource=%p destination=0x%llx",
             __builtin_return_address(0),
             (void *)device,
             (void *)resource,
             (unsigned long long)destination);

    if (desc != NULL) {
        if (desc->dimension == 1) {
            log_info("SRVDesc: format=%u dimension=1 mapping=%#x first=%#llx count=%u stride=%u "
                     "flags=%#x",
                     desc->format,
                     desc->component_mapping,
                     (unsigned long long)desc->data[0],
                     gfx10_view_dword(desc->data, 2),
                     gfx10_view_dword(desc->data, 3),
                     gfx10_view_dword(desc->data, 4));
        } else if (desc->dimension == 2 || desc->dimension == 4 || desc->dimension == 8) {
            log_info("SRVDesc: format=%u dimension=%u mapping=%#x first_mip=%u mip_count=%u "
                     "plane=%u min_lod_bits=%#x",
                     desc->format,
                     desc->dimension,
                     desc->component_mapping,
                     gfx10_view_dword(desc->data, 0),
                     gfx10_view_dword(desc->data, 1),
                     desc->dimension == 4 ? gfx10_view_dword(desc->data, 2) : 0,
                     gfx10_view_dword(desc->data, desc->dimension == 4 ? 3 : 2));
        } else {
            log_info("SRVDesc: format=%u dimension=%u mapping=%#x",
                     desc->format,
                     desc->dimension,
                     desc->component_mapping);
        }
    }

    if (!destination)
        return;

    if (resource == NULL) {
        /* Provisional null descriptor representation. */
        memset((void *)(uintptr_t)destination, 0, 32);
        return;
    }

    struct d3d12_srv_desc default_view = {0};
    if (!desc && resource && resource->desc.dimension == 3 &&
        resource->desc.depth_or_array_size == 1 && resource->desc.sample_count == 1) {
        default_view.format = resource->desc.format;
        default_view.dimension = 4;
        default_view.component_mapping = 0x1688u;
        default_view.data[0] = (uint64_t)UINT32_MAX << 32;
        desc = &default_view;
    }

    uint32_t words[8];
    if (gfx10_buffer_views_enabled() && resource && desc && desc->dimension == 1 &&
        gfx10_build_buffer_view(resource,
                                desc->format,
                                desc->component_mapping,
                                desc->data[0],
                                (uint32_t)desc->data[1],
                                (uint32_t)(desc->data[1] >> 32),
                                gfx10_view_dword(desc->data, 4),
                                words)) {
        memcpy((void *)(uintptr_t)destination, words, sizeof(words));
        log_dbg("GFX10 buffer SRV: dst=%#llx words=%08x %08x %08x %08x (experimental)",
                (unsigned long long)destination,
                words[0],
                words[1],
                words[2],
                words[3]);
        return;
    }
    if (resource && desc && desc->dimension != 1) {
        const char *reason = gfx10_build_image_view(resource,
                                                    desc->format,
                                                    desc->dimension,
                                                    desc->component_mapping,
                                                    desc->data,
                                                    false,
                                                    words);
        if (!reason)
            gfx10_store_image_view("SRV", destination, words);
        else if (native_image_srv_reference(resource, desc, words)) {
            memcpy((void *)(uintptr_t)destination, words, sizeof(words));
            log_dbg("Deferred image SRV: va=%#llx dst=%#llx format=%u reason=%s",
                    (unsigned long long)resource->gpu_address,
                    (unsigned long long)destination, desc->format, reason);
        } else {
            memset((void *)(uintptr_t)destination, 0, sizeof(words));
            gfx10_log_view("SRV", resource, desc->format, desc->dimension, destination, reason);
        }
        return;
    }
    gfx10_log_view("SRV",
                   resource,
                   desc ? desc->format : 0,
                   desc ? desc->dimension : 0,
                   destination,
                   !desc                           ? "default view unimplemented"
                   : desc->dimension != 1          ? "image view"
                   : !gfx10_buffer_views_enabled() ? "buffer encoder disabled"
                                                   : "unsupported buffer profile");
}

/*
 * The observed Texture2D RTV has two 32-bit selectors at offset 8.
 * Keep a software descriptor for the discovery backend. Its contents are
 * private to this backend and cannot be submitted as a Scarlett descriptor.
 */
struct software_rtv {
    uint64_t resource_address;
    uint32_t format;
    uint32_t dimension;
    uint32_t mip;
    uint32_t plane;
    uint32_t first_w_slice;
    uint32_t w_size;
};

_Static_assert(sizeof(struct software_rtv) == 32, "RTV must fit the type-2 descriptor increment");

static void PE_MS_ABI device_create_render_target_view(struct xbox_device *device,
                                                       struct xbox_resource *resource,
                                                       const uint32_t *desc,
                                                       uintptr_t destination)
{
    (void)device;

    if (!destination || !desc || !resource) {
        log_err("CreateRenderTargetView: invalid arguments "
                "resource=%p desc=%p destination=%p",
                (void *)resource,
                (const void *)desc,
                (void *)destination);
        return;
    }

    struct software_rtv view = {
        .resource_address = resource->gpu_address,
        .format = desc[0],
        .dimension = desc[1],
    };

    switch (view.dimension) {
    case 4: /* Texture2D */
        view.mip = desc[2];
        view.plane = desc[3];
        break;

    case 6: /* Texture2DMS */
        view.mip = 0;
        view.plane = 0;
        break;

    case 8: { /* Texture3D: MipSlice, FirstWSlice, WSize */
        view.mip = desc[2];
        view.first_w_slice = desc[3];
        if (resource->desc.dimension != 4 || view.mip >= resource->desc.mip_levels ||
            view.mip >= 16) {
            log_err("CreateRenderTargetView: invalid 3D resource/mip=%u", view.mip);
            return;
        }
        uint32_t depth = resource->desc.depth_or_array_size >> view.mip;
        if (!depth)
            depth = 1;
        if (view.first_w_slice >= depth) {
            log_err("CreateRenderTargetView: invalid first W slice=%u depth=%u",
                    view.first_w_slice,
                    depth);
            return;
        }
        uint32_t remaining = depth - view.first_w_slice;
        view.w_size = desc[4] == UINT32_MAX ? remaining : desc[4];
        if (!view.w_size || view.w_size > remaining) {
            log_err(
                "CreateRenderTargetView: invalid WSize=%u remaining=%u", view.w_size, remaining);
            return;
        }
        break;
    }

    default:
        log_err("CreateRenderTargetView: unsupported dimension=%u "
                "format=%u destination=%p",
                view.dimension,
                view.format,
                (void *)destination);
        return;
    }

    memcpy((void *)destination, &view, sizeof(view));

    log_dbg("CreateRenderTargetView: format=%u dimension=%u "
            "mip=%u plane=%u first_w_slice=%u w_size=%u destination=%p (software)",
            view.format,
            view.dimension,
            view.mip,
            view.plane,
            view.first_w_slice,
            view.w_size,
            (void *)destination);
}

struct d3d12_dsv_desc {
    uint32_t format;
    uint32_t dimension;
    uint32_t flags;
    uint32_t data[3];
};

_Static_assert(sizeof(struct d3d12_dsv_desc) == 24, "Invalid DSV descriptor layout");

struct software_dsv {
    uint64_t resource_address;
    uint32_t format;
    uint32_t dimension;
    uint32_t flags;
    uint32_t data[3];
};

_Static_assert(sizeof(struct software_dsv) == 32, "Invalid software DSV size");

static void PE_MS_ABI device_create_depth_stencil_view(struct xbox_device *device,
                                                       struct xbox_resource *resource,
                                                       const struct d3d12_dsv_desc *desc,
                                                       uintptr_t destination)
{
    (void)device;

    if (!destination || !resource || !desc) {
        log_err("CreateDepthStencilView: unsupported arguments");
        return;
    }

    struct software_dsv view = {
        .resource_address = resource->gpu_address,
        .format = desc->format,
        .dimension = desc->dimension,
        .flags = desc->flags,
    };

    switch (desc->dimension) {
    case 1: /* Texture1D */
    case 3: /* Texture2D */
        view.data[0] = desc->data[0];
        break;

    case 2: /* Texture1DArray */
    case 4: /* Texture2DArray */
        memcpy(view.data, desc->data, sizeof(view.data));
        break;

    case 5: /* Texture2DMS */
        break;

    case 6: /* Texture2DMSArray */
        view.data[0] = desc->data[0];
        view.data[1] = desc->data[1];
        break;

    default:
        log_err("CreateDepthStencilView: unsupported dimension=%u", desc->dimension);
        return;
    }

    memcpy((void *)destination, &view, sizeof(view));

    log_info("D3D12Device::CreateDepthStencilView: "
             "caller=%p resource=%p address=0x%llx "
             "format=%u dimension=%u flags=0x%x "
             "destination=%p (software)",
             __builtin_return_address(0),
             (void *)resource,
             (unsigned long long)view.resource_address,
             view.format,
             view.dimension,
             view.flags,
             (void *)destination);
}

struct d3d12_uav_desc {
    uint32_t format;
    uint32_t dimension;

    uint64_t data[4];
};

_Static_assert(sizeof(struct d3d12_uav_desc) == 40, "Invalid UAV descriptor layout");

static void PE_MS_ABI device_create_unordered_access_view(struct xbox_device *device,
                                                          struct xbox_resource *resource,
                                                          struct xbox_resource *counter_resource,
                                                          const struct d3d12_uav_desc *desc,
                                                          uint64_t destination)
{
    log_info("D3D12Device::CreateUnorderedAccessView: "
             "caller=%p device=%p resource=%p "
             "counter=%p destination=0x%llx",
             __builtin_return_address(0),
             (void *)device,
             (void *)resource,
             (void *)counter_resource,
             (unsigned long long)destination);

    if (desc != NULL) {
        if (desc->dimension == 1) {
            log_info("UAVDesc: format=%u dimension=1 first=%#llx count=%u stride=%u "
                     "counter_offset=%#llx flags=%#x",
                     desc->format,
                     (unsigned long long)desc->data[0],
                     gfx10_view_dword(desc->data, 2),
                     gfx10_view_dword(desc->data, 3),
                     (unsigned long long)desc->data[2],
                     gfx10_view_dword(desc->data, 6));
        } else if (desc->dimension == 2 || desc->dimension == 4) {
            log_info("UAVDesc: format=%u dimension=%u mip=%u plane=%u",
                     desc->format,
                     desc->dimension,
                     gfx10_view_dword(desc->data, 0),
                     desc->dimension == 4 ? gfx10_view_dword(desc->data, 1) : 0);
        } else if (desc->dimension == 8) {
            log_info("UAVDesc: format=%u dimension=8 mip=%u first_w_slice=%u w_size=%u",
                     desc->format,
                     gfx10_view_dword(desc->data, 0),
                     gfx10_view_dword(desc->data, 1),
                     gfx10_view_dword(desc->data, 2));
        } else {
            log_info("UAVDesc: format=%u dimension=%u", desc->format, desc->dimension);
        }
    }

    if (!destination)
        return;

    if (resource == NULL && counter_resource == NULL && desc != NULL) {
        /* Provisional null UAV representation. */
        memset((void *)(uintptr_t)destination, 0, 32);
        return;
    }

    uint32_t words[8];
    if (gfx10_buffer_views_enabled() && resource && desc && desc->dimension == 1 &&
        !counter_resource && desc->data[2] == 0 &&
        gfx10_build_buffer_view(resource,
                                desc->format,
                                0x1688,
                                desc->data[0],
                                (uint32_t)desc->data[1],
                                (uint32_t)(desc->data[1] >> 32),
                                gfx10_view_dword(desc->data, 6),
                                words)) {
        memcpy((void *)(uintptr_t)destination, words, sizeof(words));
        log_dbg("GFX10 buffer UAV: dst=%#llx words=%08x %08x %08x %08x (experimental)",
                (unsigned long long)destination,
                words[0],
                words[1],
                words[2],
                words[3]);
        return;
    }
    if (resource && desc && desc->dimension != 1 && !counter_resource) {
        const char *reason = gfx10_build_image_view(
            resource, desc->format, desc->dimension, 0x1688u, desc->data, true, words);
        if (!reason)
            gfx10_store_image_view("UAV", destination, words);
        else
            gfx10_log_view("UAV", resource, desc->format, desc->dimension, destination, reason);
        return;
    }
    gfx10_log_view("UAV",
                   resource,
                   desc ? desc->format : 0,
                   desc ? desc->dimension : 0,
                   destination,
                   counter_resource                ? "counter resource"
                   : !desc                         ? "default view unimplemented"
                   : desc->dimension != 1          ? "image view"
                   : !gfx10_buffer_views_enabled() ? "buffer encoder disabled"
                                                   : "unsupported buffer profile");
}

/* Observed CreateRawSRVX Buffer and Texture2D ABI: the ordinary 40-byte SRV
 * description is followed by the GPU virtual address of the allocation.
 * Unlike CreateShaderResourceView, this call has no COM resource argument.
 */
struct d3d12_raw_srv_desc_x {
    struct d3d12_srv_desc view;
    uint64_t gpu_address;
};

_Static_assert(offsetof(struct d3d12_raw_srv_desc_x, gpu_address) == 0x28,
               "Invalid raw SRV GPU address offset");
_Static_assert(sizeof(struct d3d12_raw_srv_desc_x) == 0x30,
               "Invalid raw SRV descriptor layout");

static const char *gfx10_build_raw_srv_x(const struct d3d12_resource_desc *description,
                                         const struct d3d12_raw_srv_desc_x *raw_view,
                                         uint32_t words[8])
{
    const struct d3d12_srv_desc *view = &raw_view->view;

    /* The encoder only needs resource metadata, not a COM object. Do not
     * register this temporary snapshot as an owned resource or allocate a
     * Vulkan image here: streaming may populate the guest VA later. */
    struct xbox_resource resource = {
        .gpu_address = raw_view->gpu_address,
        .desc = *description,
    };

    /* Buffer ABI verified at CreateRawSRVX for the 174 MiB raw arena:
     * FirstElement at +0x10, NumElements at +0x18, stride at +0x1c,
     * flags at +0x20, GPU VA at +0x28. Ignore union padding at +0x24.
     * Use the same validation and V# encoding as ordinary buffer SRVs. */
    if (description->dimension == 1 && view->dimension == 1) {
        if (!gfx10_buffer_views_enabled())
            return "buffer encoder disabled";
        if (!gfx10_build_buffer_view(&resource,
                                     view->format,
                                     view->component_mapping,
                                     view->data[0],
                                     (uint32_t)view->data[1],
                                     (uint32_t)(view->data[1] >> 32),
                                     gfx10_view_dword(view->data, 4),
                                     words))
            return "unsupported raw buffer profile";
        return NULL;
    }

    if (description->dimension != 3 || view->dimension != 4)
        return "unverified raw SRV dimension";

    /* Preserve the real T# address fields, not a private reference tag.
     * The guest can copy or update those fields after creation. Reads at
     * draw time resolve the current GPU VA through the device page map. */
    return gfx10_build_image_view(&resource,
                                  view->format,
                                  view->dimension,
                                  view->component_mapping,
                                  view->data,
                                  false,
                                  words);
}

static void PE_MS_ABI device_create_raw_srv_x(struct xbox_device *device,
                                              const void *resource_desc,
                                              const void *view_desc,
                                              uint64_t destination)
{
    if (!destination)
        return;

    struct d3d12_resource_desc description = {0};
    struct d3d12_raw_srv_desc_x raw_view = {0};
    uint32_t words[8] = {0};
    const char *reason = "missing raw resource or view description";

    struct iovec local[2] = {{&description, sizeof(description)}, {&raw_view, sizeof(raw_view)}};
    struct iovec remote[2] = {{(void *)resource_desc, sizeof(description)}, {(void *)view_desc, sizeof(raw_view)}};
    if (!resource_desc || !view_desc ||
        (uintptr_t)resource_desc > UINTPTR_MAX - sizeof(description) ||
        (uintptr_t)view_desc > UINTPTR_MAX - sizeof(raw_view) ||
        process_vm_readv(getpid(), local, 2, remote, 2, 0) != (ssize_t)(sizeof(description) + sizeof(raw_view)))
        goto rejected;

    if (!((description.dimension == 1 && raw_view.view.dimension == 1) ||
          (description.dimension == 3 && raw_view.view.dimension == 4))) {
        reason = "unverified raw SRV dimension";
        goto rejected;
    }

    reason = gfx10_build_raw_srv_x(&description, &raw_view, words);
    if (!reason) {
        if (description.dimension == 1) {
            memcpy((void *)(uintptr_t)destination, words, sizeof(words));
            log_dbg("GFX10 buffer RawSRVX: dst=%#llx words=%08x %08x %08x %08x "
                    "(experimental)",
                    (unsigned long long)destination,
                    words[0], words[1], words[2], words[3]);
            return;
        }
        gfx10_store_image_view("RawSRVX", destination, words);
        log_dbg("RawSRVX image: device=%p va=%#llx dst=%#llx size=%llux%u "
                "format=%u layout=%#x mips=%u",
                (void *)device,
                (unsigned long long)raw_view.gpu_address,
                (unsigned long long)destination,
                (unsigned long long)description.width,
                description.height,
                raw_view.view.format,
                description.layout,
                description.mip_levels);
        return;
    }

rejected:
    /* Keep the previous null-descriptor behavior for unverified profiles.
     * Never treat an unknown layout as linear or an unknown pointer as a VA. */
    memset((void *)(uintptr_t)destination, 0, sizeof(words));
    log_dbg("RawSRVX rejected: %s resource_dim=%u view_dim=%u format=%u "
            "layout=%#x size=%llux%u va=%#llx dst=%#llx",
            reason,
            description.dimension,
            raw_view.view.dimension,
            raw_view.view.format,
            description.layout,
            (unsigned long long)description.width,
            description.height,
            (unsigned long long)raw_view.gpu_address,
            (unsigned long long)destination);
}

struct d3d12_resource_allocation_info {
    uint64_t size;
    uint64_t alignment;
};

_Static_assert(sizeof(struct d3d12_resource_allocation_info) == 16, "Invalid allocation info ABI");

struct d3d12_format_block {
    uint32_t width;
    uint32_t height;
    uint32_t bytes;
};

static bool format_block_info(uint32_t format, struct d3d12_format_block *block)
{
    if (format >= 1 && format <= 4)
        *block = (struct d3d12_format_block){1, 1, 16};
    else if (format >= 5 && format <= 8)
        *block = (struct d3d12_format_block){1, 1, 12};
    else if (format >= 9 && format <= 22)
        *block = (struct d3d12_format_block){1, 1, 8};
    else if ((format >= 23 && format <= 47) || format == 67 || (format >= 87 && format <= 93) ||
             format == 100 || format == 101)
        *block = (struct d3d12_format_block){1, 1, 4};
    else if ((format >= 48 && format <= 52) || (format >= 53 && format <= 59) || format == 85 ||
             format == 86 || (format >= 114 && format <= 115))
        *block = (struct d3d12_format_block){1, 1, 2};
    else if ((format >= 60 && format <= 65) || (format >= 111 && format <= 113))
        *block = (struct d3d12_format_block){1, 1, 1};
    else if (format == 66)
        *block = (struct d3d12_format_block){8, 1, 1};
    else if (format == 68 || format == 69 || format == 107)
        *block = (struct d3d12_format_block){2, 1, 4};
    else if (format == 102)
        *block = (struct d3d12_format_block){1, 1, 8};
    else if (format == 108 || format == 109)
        *block = (struct d3d12_format_block){2, 1, 8};
    else if ((format >= 70 && format <= 72) || (format >= 79 && format <= 81))
        *block = (struct d3d12_format_block){4, 4, 8};
    else if ((format >= 73 && format <= 78) || (format >= 82 && format <= 84) ||
             (format >= 94 && format <= 99))
        *block = (struct d3d12_format_block){4, 4, 16};
    else
        return false;

    return true;
}

static bool multiply_u64(uint64_t *value, uint64_t factor)
{
    if (factor != 0 && *value > UINT64_MAX / factor)
        return false;

    *value *= factor;
    return true;
}

static bool add_u64(uint64_t *value, uint64_t amount)
{
    if (*value > UINT64_MAX - amount)
        return false;

    *value += amount;
    return true;
}

static bool align_up_u64(uint64_t value, uint64_t alignment, uint64_t *result)
{
    uint64_t remainder = value % alignment;

    if (remainder != 0 && value > UINT64_MAX - (alignment - remainder))
        return false;

    *result = remainder == 0 ? value : value + alignment - remainder;
    return true;
}

/* Xbox-specific DXGI formats. These are guest formats, not host Vulkan
 * formats; do not substitute the desktop resource format here. */
static bool resource_xbox_depth_format(uint32_t format)
{
    return format >= 118 && format <= 120;
}

/* Discovery allocation model for the D16S8 family. The two texel planes
 * have different element sizes. Use a conservative 64 KiB tile per mip
 * region and per array slice, with no mip-tail packing. HTILE is estimated
 * separately. This is NOT a verified Scarlett swizzle/metadata layout.
 * Keep it separate from the linear copy-footprint format table. */
static bool resource_xbox_depth_size(const struct d3d12_resource_desc *desc, uint64_t *size)
{
    if (desc->dimension != 3 || !desc->width || !desc->height || !desc->depth_or_array_size ||
        !desc->sample_count || desc->width > 16384 || desc->height > 16384)
        return false;

    uint64_t w = desc->width, h = desc->height;
    uint32_t full_mips = 1;
    for (uint64_t n = w > h ? w : h; n > 1; n >>= 1)
        ++full_mips;
    uint32_t mips = desc->mip_levels ? desc->mip_levels : full_mips;
    if (mips > full_mips)
        return false;

    const bool depth_target = (desc->flags & 2u) != 0 && mips == 1;
    const bool depth_plane = desc->format != 120 || depth_target;
    const bool stencil_plane = desc->format != 119 || (depth_target && !(desc->flags & 1u));
    uint64_t total = 0;

    if (depth_target) {
        uint64_t metadata_w, metadata_h;
        if (!align_up_u64(w, 1024, &metadata_w) || !align_up_u64(h, 1024, &metadata_h) ||
            !multiply_u64(&metadata_w, metadata_h))
            return false;
        uint64_t metadata = metadata_w / 16;
        if (!multiply_u64(&metadata, desc->depth_or_array_size) ||
            !multiply_u64(&metadata, desc->sample_count) ||
            !align_up_u64(metadata, 0x10000, &total))
            return false;
    }

    for (uint32_t mip = 0; mip < mips; ++mip) {
        /* 64 KiB 2D tiles: 256x128 (16-bit) or 256x256 (8-bit).
         * Scaling by the sample count is an estimate for MSAA. */
        for (unsigned plane = 0; plane < 2; ++plane) {
            if ((plane == 0 && !depth_plane) || (plane == 1 && !stencil_plane))
                continue;
            uint64_t tile_height = plane == 0 ? 128 : 256;
            uint64_t bytes = 1 + (w - 1) / 256;
            if (!multiply_u64(&bytes, 1 + (h - 1) / tile_height) ||
                !multiply_u64(&bytes, 0x10000) ||
                !multiply_u64(&bytes, desc->depth_or_array_size) ||
                !multiply_u64(&bytes, desc->sample_count) || !add_u64(&total, bytes))
                return false;
        }
        if (w > 1)
            w >>= 1;
        if (h > 1)
            h >>= 1;
    }

    *size = total;
    return total != 0;
}

static bool resource_allocation_alignment(const struct d3d12_resource_desc *desc,
                                          uint64_t *alignment)
{
    if (desc->alignment == 0) {
        *alignment = desc->sample_count > 1 ? 0x400000 : 0x10000;
        return true;
    }

    if (desc->alignment != 0x1000 && desc->alignment != 0x10000 && desc->alignment != 0x400000)
        return false;

    *alignment = desc->alignment;
    /* The special depth-plane estimator uses 64 KiB tiles. A 4 KiB
     * request must not advertise an alignment smaller than this model. */
    if (desc->dimension == 3 &&
        (resource_xbox_depth_format(desc->format) || desc->layout == 0x109) && *alignment < 0x10000)
        *alignment = 0x10000;
    return true;
}

/* Keep the software allocation footprint at least as large as the XG
 * copy layout for explicit linear / supported non-XOR surfaces. This is
 * the same block geometry and padding as xg_xs.c, not a copyable footprint. */
static bool resource_xg_copy_size(const struct d3d12_resource_desc *desc,
                                  const struct d3d12_format_block *block,
                                  uint64_t *size)
{
    uint64_t w = 1 + (desc->width - 1) / block->width;
    uint64_t h = 1 + ((uint64_t)desc->height - 1) / block->height;
    uint64_t total = 0;
    if (desc->layout == 0x100 || desc->layout == 1) {
        for (uint32_t mip = 0; mip < desc->mip_levels; ++mip) {
            uint64_t pitch = w;
            if (!multiply_u64(&pitch, block->bytes) || !align_up_u64(pitch, 256, &pitch) ||
                !multiply_u64(&pitch, h) || !add_u64(&total, pitch))
                return false;
            w = w / 2 + w % 2;
            h = h / 2 + h % 2;
        }
    } else if (desc->layout == 0x102 && desc->mip_levels > 1) {
        if (block->width != 1 || block->height != 1 ||
            !gfx10_micro_mip_size(
                desc->width, desc->height, block->bytes, desc->mip_levels, &total))
            return false;
    } else {
        /* GFX10.3 SW_4KB_S / SW_256B_D / SW_64KB_S, in storage elements. */
        static const uint16_t tile_w[3][5] = {
            {64, 64, 32, 32, 16}, {16, 16, 8, 8, 4}, {256, 256, 128, 128, 64}};
        static const uint16_t tile_h[3][5] = {
            {64, 32, 32, 16, 16}, {16, 8, 8, 4, 4}, {256, 128, 128, 64, 64}};
        static const uint32_t tile_bytes[3] = {4096, 256, 65536};
        if (!block->bytes || block->bytes > 16 || (block->bytes & (block->bytes - 1)))
            return false;
        unsigned mode = desc->layout == 0x109 ? 2 : desc->layout == 0x102;
        unsigned b = (unsigned)__builtin_ctz(block->bytes);
        total = 1 + (w - 1) / tile_w[mode][b];
        if (!multiply_u64(&total, 1 + (h - 1) / tile_h[mode][b]) ||
            !multiply_u64(&total, tile_bytes[mode]))
            return false;
    }
    if (!multiply_u64(&total, desc->depth_or_array_size))
        return false;
    *size = total;
    return total != 0;
}

/* Match the streamed 0x10a BC layout in xg_compute_texture_layout:
 * standard mips occupy whole 64 KiB tiles; the packed tail uses a
 * half-width/full-height boundary, 256-byte mip alignment and a
 * 64 KiB-aligned footprint per array slice. This is not hardware swizzling. */
static bool resource_xg_bc_streaming_size(const struct d3d12_resource_desc *desc,
                                          const struct d3d12_format_block *block,
                                          uint32_t mip_levels,
                                          uint64_t *size)
{
    const uint64_t tile_width = block->bytes == 8 ? 512 : 256;
    const uint64_t tile_height = 256;
    uint64_t width = desc->width, height = desc->height;
    uint64_t standard_size = 0, tail_size = 0;
    bool packed = false;

    for (uint32_t mip = 0; mip < mip_levels; ++mip) {
        if (mip_levels > 1 && (packed || (width <= tile_width / 2 && height <= tile_height &&
                                          mip_levels - mip <= 12))) {
            packed = true;
            uint64_t bytes = 1 + (width - 1) / 4;
            if (!multiply_u64(&bytes, 1 + (height - 1) / 4) ||
                !multiply_u64(&bytes, block->bytes) || !align_up_u64(tail_size, 256, &tail_size) ||
                !add_u64(&tail_size, bytes))
                return false;
        } else {
            uint64_t bytes = 1 + (width - 1) / tile_width;
            if (!multiply_u64(&bytes, 1 + (height - 1) / tile_height) ||
                !multiply_u64(&bytes, 0x10000) || !add_u64(&standard_size, bytes))
                return false;
        }
        if (width > 1)
            width >>= 1;
        if (height > 1)
            height >>= 1;
    }

    if (!align_up_u64(tail_size, 0x10000, &tail_size) || !add_u64(&standard_size, tail_size) ||
        !multiply_u64(&standard_size, desc->depth_or_array_size))
        return false;
    *size = standard_size;
    return true;
}

/* Match XG's thin non-XOR 4 KiB BC macro-tile model for both explicit
 * 0x105 and the observed implicit small-alignment allocation queries.
 * Eight packed levels fit in one shared 4 KiB tile. Scarlett hardware
 * correspondence is inferred, not independently validated. */
static bool resource_xg_bc_small_tile_size(const struct d3d12_resource_desc *desc,
                                           const struct d3d12_format_block *block,
                                           uint32_t mip_levels,
                                           uint64_t *size)
{
    const uint64_t tile_w = block->bytes == 8 ? 32 : 16;
    const uint64_t tile_h = 16;
    uint64_t w = desc->width, h = desc->height;
    uint64_t total = 0;
    for (uint32_t mip = 0; mip < mip_levels; ++mip) {
        uint64_t bx = 1 + (w - 1) / 4;
        uint64_t by = 1 + (h - 1) / 4;
        if (mip_levels > 1 && bx <= tile_w / 2 && by <= tile_h && mip_levels - mip <= 8) {
            if (!add_u64(&total, 4096))
                return false;
            break;
        }
        uint64_t bytes = 1 + (bx - 1) / tile_w;
        if (!multiply_u64(&bytes, 1 + (by - 1) / tile_h) || !multiply_u64(&bytes, 4096) ||
            !add_u64(&total, bytes))
            return false;
        if (w > 1)
            w >>= 1;
        if (h > 1)
            h >>= 1;
    }
    if (!multiply_u64(&total, desc->depth_or_array_size))
        return false;
    *size = total;
    return true;
}

static bool resource_estimated_size(const struct d3d12_resource_desc *desc, uint64_t *size)
{
    if (desc->dimension == 1) {
        *size = desc->width;
        return desc->width != 0;
    }

    if (desc->dimension < 2 || desc->dimension > 4 || desc->width == 0 || desc->height == 0 ||
        desc->depth_or_array_size == 0 || desc->sample_count == 0)
        return false;

    if (resource_xbox_depth_format(desc->format))
        return resource_xbox_depth_size(desc, size);

    struct d3d12_format_block block;

    /* Xbox R10G10B10_7E3_A2_FLOAT and R10G10B10_6E4_A2_FLOAT
     * occupy four bytes per guest texel, regardless of host remapping. */
    if (desc->format == 116 || desc->format == 117)
        block = (struct d3d12_format_block){1, 1, 4};
    else if (!format_block_info(desc->format, &block))
        return false;

    uint64_t width = desc->width;
    uint64_t height = desc->dimension == 2 ? 1 : desc->height;
    uint64_t depth = desc->dimension == 4 ? desc->depth_or_array_size : 1;
    uint64_t array_size = desc->dimension == 4 ? 1 : desc->depth_or_array_size;
    uint32_t mip_levels = desc->mip_levels;

    if (mip_levels == 0) {
        uint64_t max_dimension = width;

        if (height > max_dimension)
            max_dimension = height;

        if (depth > max_dimension)
            max_dimension = depth;

        mip_levels = 1;

        while (max_dimension > 1) {
            max_dimension >>= 1;
            ++mip_levels;
        }
    }

    uint64_t total = 0;

    for (uint32_t mip = 0; mip < mip_levels; ++mip) {
        uint64_t blocks_x = 1 + (width - 1) / block.width;
        uint64_t blocks_y = 1 + (height - 1) / block.height;
        uint64_t level_size = blocks_x;

        if (!multiply_u64(&level_size, blocks_y) || !multiply_u64(&level_size, depth) ||
            !multiply_u64(&level_size, array_size) || !multiply_u64(&level_size, block.bytes) ||
            !multiply_u64(&level_size, desc->sample_count) || !add_u64(&total, level_size))
            return false;

        if (width > 1)
            width >>= 1;

        if (height > 1)
            height >>= 1;

        if (depth > 1)
            depth >>= 1;
    }

    /* Streaming descriptors must reserve the same whole-tile footprint
     * as XG, including the standalone mip immediately preceding the tail. */
    if (desc->layout == 0x10a && desc->dimension == 3 && desc->sample_count == 1 &&
        !(desc->flags & 2u) && block.width == 4 && block.height == 4 &&
        (block.bytes == 8 || block.bytes == 16)) {
        uint64_t footprint;
        if (!resource_xg_bc_streaming_size(desc, &block, mip_levels, &footprint))
            return false;
        if (footprint > total)
            total = footprint;
    }

    /* The engine also queries non-streamed BC mip chains with an
     * implicit layout and 4 KiB alignment. Rounding only the sum of
     * tight BC bytes loses per-mip tile padding (observed 0x3000 vs
     * 0x4000). Do not change the explicit 0x10a streaming path. */
    if ((desc->layout == 0x105 || (desc->layout == 0 && desc->alignment == 0x1000)) &&
        desc->dimension == 3 && desc->sample_count == 1 && desc->sample_quality == 0 &&
        !(desc->flags & 3u) && mip_levels <= 15 && block.width == 4 && block.height == 4 &&
        (block.bytes == 8 || block.bytes == 16)) {
        uint64_t footprint;
        if (!resource_xg_bc_small_tile_size(desc, &block, mip_levels, &footprint))
            return false;
        if (footprint > total)
            total = footprint;
    }

    /* XG accepts a subset of these profiles. Never shrink the existing
     * estimate and do not alter depth/stencil or MSAA sizing here. */
    /* The guest allocation query deliberately drops the explicit swizzle
     * for some resources (layout == 0). For ordinary single-mip 2D color
     * surfaces requesting 4 KiB alignment, use the same 4 KiB tile geometry
     * as the existing XG 0x105 model rather than just rounding tight bytes.
     * Observed 128x4 RGBA16_UNORM: four 32x16 tiles, 16 KiB total.
     * This is an inferred default, not a verified general Scarlett policy.
     * Leave explicit layouts, MSAA, BC/packed formats and depth aliases
     * to their separate sizing paths. */
    struct d3d12_resource_desc implicit_desc;
    if (desc->layout == 0 && desc->alignment == 0x1000 && desc->dimension == 3 &&
        desc->mip_levels == 1 && desc->sample_count == 1 && !(desc->flags & 3u) &&
        block.width == 1 && block.height == 1 && block.bytes <= 16 &&
        !(block.bytes & (block.bytes - 1)) && !(desc->format >= 19 && desc->format <= 22) &&
        !(desc->format >= 39 && desc->format <= 40) &&
        !(desc->format >= 44 && desc->format <= 47) && desc->format != 53 && desc->format != 55) {
        implicit_desc = *desc;
        implicit_desc.layout = 0x105;
        desc = &implicit_desc;
    }
    bool linear = desc->layout == 0x100 || desc->layout == 1;
    bool small_tile = desc->layout == 0x109 || desc->layout == 0x105 || desc->layout == 0x102;
    if (desc->sample_count == 1 && !(desc->flags & 3u) && desc->mip_levels &&
        desc->mip_levels <= 15 &&
        ((linear && (desc->dimension == 3 || (desc->dimension == 2 && desc->height == 1) ||
                     (desc->dimension == 4 && desc->mip_levels == 1))) ||
         (small_tile && desc->dimension == 3 &&
          (desc->mip_levels == 1 ||
           (desc->layout == 0x102 && block.width == 1 && block.height == 1)) &&
          block.bytes <= 16 && !(block.bytes & (block.bytes - 1))))) {
        uint64_t footprint;
        if (!resource_xg_copy_size(desc, &block, &footprint))
            return false;
        if (footprint > total)
            total = footprint;
    }
    /* Thick 3D tiles must pad depth as well as width and height.
     * Keep the previous estimate for unsupported profiles. This is the
     * same footprint used by the explicit 3D image descriptor encoder. */
    if (desc->dimension == 4 && desc->layout == 0x105 && desc->sample_count == 1 &&
        desc->mip_levels == 1 && !(desc->flags & 2u) && block.width == 1 && block.height == 1 &&
        block.bytes <= 16 && !(block.bytes & (block.bytes - 1))) {
        uint64_t footprint;
        if (!gfx10_volume_4k_size(
                desc->width, desc->height, desc->depth_or_array_size, block.bytes, &footprint))
            return false;
        if (footprint > total)
            total = footprint;
    }
    *size = total;
    return total != 0;
}

/* Keep UINT64_MAX for truly unsupported/invalid descriptors, but log
 * enough information to diagnose the reason without another debugger run. */
static void allocation_log_failure(void *caller,
                                   uint32_t index,
                                   const struct d3d12_resource_desc *desc,
                                   const char *reason)
{
    PATCH_LOG(err,
              "GetResourceAllocationInfo: caller=%p index=%u reason=%s "
              "dimension=%u width=%llu height=%u array/depth=%u mips=%u "
              "format=%u samples=%u quality=%u alignment=%#llx "
              "layout=%#x flags=%#x reserved=%#x",
              caller,
              index,
              reason,
              desc->dimension,
              (unsigned long long)desc->width,
              desc->height,
              (unsigned)desc->depth_or_array_size,
              (unsigned)desc->mip_levels,
              desc->format,
              desc->sample_count,
              desc->sample_quality,
              (unsigned long long)desc->alignment,
              desc->layout,
              desc->flags,
              desc->reserved);
}

/* Discovery-only estimates; this does not implement real GPU addressing. */
static struct d3d12_resource_allocation_info *PE_MS_ABI
device_get_resource_allocation_info(struct d3d12_resource_allocation_info *out,
                                    struct xbox_device *device,
                                    uint32_t visible_mask,
                                    uint32_t count,
                                    const struct d3d12_resource_desc *descs)
{
    (void)device;
    void *caller = __builtin_return_address(0);

    if (out == NULL) {
        PATCH_LOG(err, "GetResourceAllocationInfo: caller=%p NULL output", caller);
        return NULL;
    }

    out->size = UINT64_MAX;
    out->alignment = 0;

    if (count == 0 || descs == NULL) {
        PATCH_LOG(err,
                  "GetResourceAllocationInfo: caller=%p count=%u descs=%p mask=%#x",
                  caller,
                  count,
                  (const void *)descs,
                  visible_mask);
        return out;
    }

    uint64_t total_size = 0;
    uint64_t max_alignment = 0;

    for (uint32_t index = 0; index < count; ++index) {
        const struct d3d12_resource_desc *desc = &descs[index];
        uint64_t allocation_size, alignment, aligned_total;
        const char *failure = NULL;

        if (!resource_allocation_alignment(desc, &alignment))
            failure = "unsupported alignment";
        else if (!resource_estimated_size(desc, &allocation_size))
            failure = "unsupported format/geometry or size overflow";
        else if (!align_up_u64(total_size, alignment, &aligned_total) ||
                 !align_up_u64(allocation_size, alignment, &allocation_size) ||
                 !add_u64(&aligned_total, allocation_size))
            failure = "allocation alignment/size overflow";

        if (failure) {
            allocation_log_failure(caller, index, desc, failure);
            return out;
        }

        if (desc->dimension != 1 &&
            (desc->layout == 0x100 || desc->layout == 0x105 || desc->layout == 0x102 ||
             desc->layout == 0x109 || desc->layout == 1))
            log_dbg(
                "XG allocation: caller=%p dimension=%u format=%u layout=%#x "
                "width=%llu height=%u array/depth=%u mips=%u flags=%#x size=%#llx alignment=%#llx",
                caller,
                desc->dimension,
                desc->format,
                desc->layout,
                (unsigned long long)desc->width,
                desc->height,
                (unsigned)desc->depth_or_array_size,
                (unsigned)desc->mip_levels,
                desc->flags,
                (unsigned long long)allocation_size,
                (unsigned long long)alignment);

        if (desc->dimension != 1 && desc->format >= 116 && desc->format <= 120)
            log_dbg("GetResourceAllocationInfo: caller=%p Xbox format=%u "
                    "width=%llu height=%u array=%u mips=%u samples=%u "
                    "layout=%#x flags=%#x size=%#llx alignment=%#llx estimated",
                    caller,
                    desc->format,
                    (unsigned long long)desc->width,
                    desc->height,
                    (unsigned)desc->depth_or_array_size,
                    (unsigned)desc->mip_levels,
                    desc->sample_count,
                    desc->layout,
                    desc->flags,
                    (unsigned long long)allocation_size,
                    (unsigned long long)alignment);

        total_size = aligned_total;
        if (alignment > max_alignment)
            max_alignment = alignment;
    }

    uint64_t final_size;
    if (!align_up_u64(total_size, max_alignment, &final_size)) {
        PATCH_LOG(err,
                  "GetResourceAllocationInfo: caller=%p final size overflow count=%u",
                  caller,
                  count);
        return out;
    }
    out->size = final_size;
    out->alignment = max_alignment;

    log_dbg("D3D12Device::GetResourceAllocationInfo: caller=%p "
            "count=%u size=0x%llx alignment=0x%llx estimated",
            caller,
            count,
            (unsigned long long)out->size,
            (unsigned long long)out->alignment);

    return out;
}

struct d3d12_resource_allocation_info1 {
    uint64_t offset;
    uint64_t alignment;
    uint64_t size;
};

_Static_assert(sizeof(struct d3d12_resource_allocation_info1) == 24,
               "Invalid allocation details layout");

static struct d3d12_resource_allocation_info *PE_MS_ABI
device_get_resource_allocation_info_2(struct d3d12_resource_allocation_info *out,
                                      struct xbox_device *device,
                                      uint32_t visible_mask,
                                      uint32_t count,
                                      const struct d3d12_resource_desc *descs,
                                      struct d3d12_resource_allocation_info1 *details)
{
    if (!out)
        return NULL;

    /*
     * Only the single-resource descriptor layout
     * has been verified so far.
     */
    if (count != 1 || !descs) {
        out->size = UINT64_MAX;
        out->alignment = 0;

        PATCH_LOG(warn,
                  "GetResourceAllocationInfo2: caller=%p unsupported count=%u descs=%p",
                  __builtin_return_address(0),
                  count,
                  (const void *)descs);

        return out;
    }

    device_get_resource_allocation_info(out, device, visible_mask, count, descs);

    if (details && out->size != UINT64_MAX) {
        details[0].offset = 0;
        details[0].alignment = out->alignment;
        details[0].size = out->size;
    }

    log_dbg("D3D12Device::GetResourceAllocationInfo2: "
            "caller=%p count=%u size=0x%llx "
            "alignment=0x%llx estimated",
            __builtin_return_address(0),
            count,
            (unsigned long long)out->size,
            (unsigned long long)out->alignment);

    return out;
}

static void committed_resource_destroy(struct com_object *object)
{
    struct xbox_resource *resource = (struct xbox_resource *)object;
    resource_unregister_vulkan_backing(resource);

    if (resource->release_display_memory != NULL)
        resource->release_display_memory(resource->owned_mapping, DISPLAY_XMEM_ATTRIBUTES);
    else
        owned_host_unmap(resource->owned_mapping, resource->owned_length);
}

static int32_t create_committed_storage(struct xbox_device *device,
                                        const struct d3d12_resource_desc *desc,
                                        uint32_t state,
                                        const uint8_t *iid,
                                        void **out,
                                        bool display)
{
    struct d3d12_resource_allocation_info info;

    device_get_resource_allocation_info(&info, device, 1, 1, desc);
    if (info.size == UINT64_MAX || info.size > SIZE_MAX - info.alignment)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    const struct xmem_allocation_hooks *hooks =
        display ? host_guest_export("__XMemAllocationHooks__", sizeof(*hooks)) : NULL;
    void *mapping;
    uintptr_t address;
    size_t length = 0;

    if (hooks != NULL) {
        if (hooks->allocate == NULL || hooks->release == NULL || info.alignment > 65536)
            PATCH_RETURN_ERROR(E_NOTIMPL);

        mapping = hooks->allocate(info.size, DISPLAY_XMEM_ATTRIBUTES);
        if (mapping == NULL)
            PATCH_RETURN_ERROR(E_OUTOFMEMORY);

        address = (uintptr_t)mapping;
    } else {
        length = info.size + info.alignment - 1;
        mapping = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED)
            PATCH_RETURN_ERROR(E_OUTOFMEMORY);

        address = ((uintptr_t)mapping + info.alignment - 1) & ~(info.alignment - 1);
    }

    int32_t result = (address % info.alignment == 0)
                         ? create_resource(device, address, desc, state, iid, out)
                         : E_OUTOFMEMORY;

    if (result != S_OK) {
        if (hooks != NULL)
            hooks->release(mapping, DISPLAY_XMEM_ATTRIBUTES);
        else
            munmap(mapping, length);

        PATCH_LOG(err,
                  "create_committed_resource: caller=%p HRESULT=%#x",
                  __builtin_return_address(0),
                  (unsigned)result);
        return result;
    }

    struct xbox_resource *resource = *out;

    resource->owned_mapping = mapping;
    resource->owned_length = length;
    resource->owned_size = info.size;
    resource->release_display_memory = hooks != NULL ? hooks->release : NULL;
    resource->base.destroy = committed_resource_destroy;
    if (!hooks)
        owned_host_register(mapping, length);
    log_info("D3D12 committed resource %p, format %u, %llu estimated bytes, backing %p (%s)",
             *out,
             desc->format,
             (unsigned long long)info.size,
             (void *)address,
             hooks != NULL ? "title hook" : "host mapping");
    return S_OK;
}

/* Standard device slot 27 is used for the CPU-readable query result buffer. */
static int32_t PE_MS_ABI device_create_committed_resource(struct xbox_device *device,
                                                          const struct d3d12_heap_properties *heap,
                                                          uint32_t flags,
                                                          const struct d3d12_resource_desc *desc,
                                                          uint32_t state,
                                                          const void *clear_value,
                                                          const uint8_t *iid,
                                                          void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (heap == NULL || desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, resource_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if (heap->type != 3 || flags != 0 || desc->dimension != 1 || desc->height != 1 ||
        desc->depth_or_array_size != 1 || desc->mip_levels != 1 || desc->layout != 1 ||
        desc->format != 0 || desc->sample_count != 1 || desc->sample_quality != 0 ||
        desc->flags != 0 || state != 0x400 || clear_value != NULL) {
        log_err("Unsupported committed resource: heap %u flags %#x dimension %u state %#x",
                heap->type,
                flags,
                desc->dimension,
                state);
        return E_NOTIMPL;
    }

    return create_committed_storage(device, desc, state, iid, out, false);
}

/*
 * Slot 127 supplies three extension arguments between the optimized clear
 * value and the IID. Only their zero forms have been observed. The clear
 * value is an optimization hint. Creating a resource does not clear it.
 */
static int32_t PE_MS_ABI
device_create_committed_resource_x(struct xbox_device *device,
                                   const struct d3d12_heap_properties *heap,
                                   uint32_t heap_flags,
                                   const struct d3d12_resource_desc *desc,
                                   uint32_t state,
                                   const void *clear_value,
                                   uintptr_t ext1,
                                   uint32_t ext2,
                                   uintptr_t ext3,
                                   const uint8_t *iid,
                                   void **out)
{
    (void)clear_value;
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (heap == NULL || desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, resource_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    /* Existing display path: preserve the title allocation hooks. */
    bool display = heap->type == 1 && heap_flags == 8;
    /* CPU-visible host storage for observed staging buffers and textures.
     * The Xbox state 0xffffffff is preserved, not interpreted as a PC state. */
    bool staging_buffer = desc->dimension == 1 && desc->layout == 1 && desc->format == 0 &&
                          desc->height == 1 && desc->flags == 0;
    bool staging_texture = desc->dimension == 3 && desc->layout == 0x100 && !(desc->flags & 7u);
    bool staging = (heap->type == 2 || heap->type == 3) && heap_flags == 0 &&
                   (staging_buffer || staging_texture) && desc->width != 0 && desc->height != 0 &&
                   desc->depth_or_array_size == 1 && desc->mip_levels == 1 &&
                   desc->sample_count == 1 && desc->sample_quality == 0 && !(desc->flags & 7u) &&
                   clear_value == NULL;

    if ((!display && !staging) || ext1 != 0 || ext2 != 0 || ext3 != 0) {
        PATCH_LOG(err,
                  "Device slot 127: caller=%p heap=%u heap_flags=%#x "
                  "dimension=%u width=%llu height=%u format=%u layout=%#x "
                  "resource_flags=%#x state=%#x clear=%p ext=[%#llx,%#x,%#llx] "
                  "unsupported profile",
                  __builtin_return_address(0),
                  heap->type,
                  heap_flags,
                  desc->dimension,
                  (unsigned long long)desc->width,
                  desc->height,
                  desc->format,
                  desc->layout,
                  desc->flags,
                  state,
                  clear_value,
                  (unsigned long long)ext1,
                  ext2,
                  (unsigned long long)ext3);
        return E_NOTIMPL;
    }

    if (staging)
        log_info("D3D12 slot 127: CPU-visible %s %s format=%u width=%llu "
                 "height=%u state=%#x (software backing only)",
                 heap->type == 2 ? "UPLOAD" : "READBACK",
                 staging_buffer ? "buffer" : "texture",
                 desc->format,
                 (unsigned long long)desc->width,
                 desc->height,
                 state);

    return create_committed_storage(device, desc, state, iid, out, display);
}

static void PE_MS_ABI device_create_sampler_x(struct xbox_device *device,
                                              const void *desc,
                                              uintptr_t destination)
{
    log_info("D3D12Device::CreateSamplerX: "
             "caller=%p device=%p desc=%p destination=%p",
             __builtin_return_address(0),
             (void *)device,
             desc,
             (void *)destination);

    if (desc == NULL || destination == 0)
        return;

    uint32_t words[21];
    memcpy(words, desc, sizeof(words));

    log_dbg("SamplerX filters: mag=%u min=%u z=%u mip=%u", words[1], words[2], words[3], words[4]);

    log_dbg("SamplerX fields: [%u, %u, %u]", words[6], words[7], words[8]);

    log_dbg(
        "SamplerX border: [%08x, %08x, %08x, %08x]", words[17], words[18], words[19], words[20]);

    /*
     * Discovery-only placeholder.
     * Not a valid Scarlett hardware sampler descriptor.
     */
    memset((void *)destination, 0, 16);
}

static void PE_MS_ABI device_copy_descriptors_simple(struct xbox_device *device,
                                                     uint32_t count,
                                                     uintptr_t destination,
                                                     uintptr_t source,
                                                     uint32_t type)
{
    uint32_t increment = descriptor_increment_size(type);

    log_dbg("D3D12Device::CopyDescriptorsSimple: "
            "caller=%p device=%p count=%u "
            "destination=%p source=%p type=%u stride=%u",
            __builtin_return_address(0),
            (void *)device,
            count,
            (void *)destination,
            (void *)source,
            type,
            increment);

    if (!count || !increment || !destination || !source)
        return;

    if (count > SIZE_MAX / increment)
        return;

    memmove((void *)destination, (const void *)source, (size_t)count * increment);
}

static int32_t PE_MS_ABI device_register_page_pool_x(struct xbox_device *device,
                                                     uint64_t address,
                                                     uint32_t page_count,
                                                     void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (!address || !page_count || (address & 0xffff))
        PATCH_RETURN_ERROR(E_INVALIDARG);

    struct xbox_page_pool *pool = &device->page_pool;

    if (pool->page_count != 0 && (pool->address != address || pool->page_count != page_count)) {
        log_err("RegisterPagePoolX: multiple pools not supported");
        return E_NOTIMPL;
    }

    pool->address = address;
    pool->page_count = page_count;

    *out = pool;

    log_info("D3D12Device::RegisterPagePoolX: "
             "caller=%p device=%p address=0x%llx "
             "pages=%u size=0x%llx handle=%p",
             __builtin_return_address(0),
             (void *)device,
             (unsigned long long)address,
             page_count,
             (unsigned long long)page_count * 0x10000ull,
             *out);

    return S_OK;
}

struct pipeline_state_stream_desc {
    size_t size;
    const void *stream;
};

struct xbox_pipeline_state {
    struct com_object base;
    size_t stream_size;
};
struct ui_stream_pipeline {
    struct xbox_pipeline_state pipeline;
    enum ui_cpu_shader_id shader_id;
};

struct derived_pipeline_record {
    uint32_t type;
    uint8_t data[0x148];
};

_Static_assert(sizeof(struct derived_pipeline_record) == 0x14c,
               "Invalid derived pipeline record layout");

struct xbox_derived_pipeline_state {
    struct xbox_pipeline_state pipeline;
    struct xbox_pipeline_state *original;
    uint32_t record_count;
    struct derived_pipeline_record records[];
};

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
static pthread_once_t shader_dump_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t shader_dump_lock = PTHREAD_MUTEX_INITIALIZER;
static char shader_dump_dir[128];
static bool shader_dump_enabled, shader_dump_draws;
static uint64_t shader_dump_serial;
static FILE *shader_dump_trace;
static unsigned shader_dump_trace_count;
static unsigned shader_dump_mesh_count;

static uint64_t shader_blob_hash(const void *data, size_t size)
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

static bool shader_dump_active(void)
{
    pthread_once(&shader_dump_once, shader_dump_init);
    return shader_dump_enabled;
}

/* All callers pass an immutable, host-owned copy except the raw stream path. */
static void
shader_dump_blob(FILE *meta, const char *dir, const char *name, const void *data, size_t size)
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

static FILE *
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

static void shader_dump_root(FILE *meta, const char *dir, const struct xbox_root_signature *root)
{
    fprintf(meta, "root=%p\n", (const void *)root);
    if (root)
        shader_dump_blob(meta, dir, "root_signature", root->bytes, root->size);
}

/* CreatePipelineStateX has an unknown Xbox-specific stream layout. Save the
 * exact stream and conservatively probe aligned {type,padding,pointer,size}
 * candidates for PC-compatible shader subobjects. These are NOT verified
 * subobject boundaries; the metadata explicitly labels them candidates. */
static void
shader_dump_stream(const void *object, const void *caller, const void *stream, size_t size)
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
static void shader_dump_draw(const struct xbox_command_list *list,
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

struct shader_dump_buffer_view {
    uint64_t base;
    uint64_t span;
    uint32_t count;
    uint32_t stride;
    uint32_t format;
    const char *profile;
};

struct shader_dump_mesh_scan {
    uint64_t captured_bases[SHADER_DUMP_MESH_INPUT_VIEW_LIMIT];
    unsigned captured_count;
    unsigned descriptor_slots_scanned;
    size_t input_remaining;
};

static bool shader_dump_gfx10_buffer_view(const uint8_t *data,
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
static bool shader_dump_mesh_root_table_span(const struct xbox_root_signature *signature,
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

static void shader_dump_mesh_dispatch(const struct xbox_command_list *list,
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

static int32_t PE_MS_ABI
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

struct compute_pipeline_part {
    const void *data;
    size_t size;
};

struct compute_pipeline_desc_x {
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[4];
};

_Static_assert(sizeof(struct compute_pipeline_desc_x) == 72,
               "Invalid compute pipeline descriptor size");

_Static_assert(offsetof(struct compute_pipeline_desc_x, parts[2]) == 0x28,
               "Invalid compute program offset");

struct xbox_compute_pipeline_state {
    struct xbox_pipeline_state pipeline;
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[4];
    uint8_t bytes[];
};

static void compute_pipeline_destroy(struct com_object *object)
{
    struct xbox_compute_pipeline_state *pipeline = (struct xbox_compute_pipeline_state *)object;

    if (pipeline->root_signature)
        com_release(&pipeline->root_signature->base);
}

static int32_t PE_MS_ABI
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

static int32_t PE_MS_ABI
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

struct graphics_pipeline_desc_x {
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[6];
};

_Static_assert(sizeof(struct graphics_pipeline_desc_x) == 104,
               "Invalid graphics pipeline descriptor size");

_Static_assert(offsetof(struct graphics_pipeline_desc_x, parts[5]) == 0x58,
               "Invalid graphics pipeline descriptor layout");

struct xbox_graphics_pipeline_state {
    struct xbox_pipeline_state pipeline;
    struct xbox_root_signature *root_signature;
    struct compute_pipeline_part parts[6];
    enum ui_cpu_shader_id shader_id;
    uint8_t bytes[];
};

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

static const struct xbox_graphics_pipeline_state *ui_cpu_original_graphics(const void *p)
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
static enum ui_cpu_shader_id ui_cpu_identify(const void *p)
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
static uint8_t ui_pipeline_blend(const void *p)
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

static int32_t PE_MS_ABI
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

/* Device ABI coverage: XCL console_slots(Device), independently implemented
 * for the CPU-only discovery backend. Known HRESULT methods fail explicitly
 * rather than letting the generic permissive stub report false success. */
static int32_t PE_MS_ABI device_get_frame_statistics_x(
    struct xbox_device *device, uint64_t token, uint32_t type, uint32_t *count, void *statistics)
{
    log_dbg("GetFrameStatisticsX: device=%p token=%llu type=%#x (no actual flip)",
            (void *)device,
            (unsigned long long)token,
            type);
    if (!count || !statistics)
        PATCH_RETURN_ERROR(E_INVALIDARG);
    *count = 0;
    PATCH_RETURN_WARN((int32_t)UINT32_C(0x80004005)); /* E_FAIL: frame not flipped */
}

static uint32_t PE_MS_ABI device_get_node_count(struct xbox_device *device)
{
    (void)device;
    return 1;
}

static int32_t PE_MS_ABI device_set_debug_flags_x(struct xbox_device *device, uint32_t flags)
{
    atomic_store_explicit(&device->debug_flags, flags, memory_order_relaxed);
    log_dbg("SetDebugFlagsX: flags=%#x (stored only)", flags);
    return S_OK;
}

static int32_t PE_MS_ABI device_serialize_pso_x(struct xbox_device *device, void *pipeline)
{
    log_err("SerializePipelineStateX: device=%p pipeline=%p unavailable", (void *)device, pipeline);
    PATCH_RETURN_ERROR((int32_t)UINT32_C(0x80070005)); /* E_ACCESSDENIED */
}

static int32_t PE_MS_ABI device_unregister_page_pool_x(struct xbox_device *device, uint64_t handle)
{
    /* Existing loader #74 returns a pointer; XCL documents a zero-based index.
     * Keep the observed registration path and accept either representation. */
    if (!device->page_pool.page_count || (handle != 0 && handle != (uintptr_t)&device->page_pool))
        PATCH_RETURN_ERROR(E_INVALIDARG);
    device->page_pool = (struct xbox_page_pool){0};
    log_info("UnregisterPagePoolX: handle=%#llx", (unsigned long long)handle);
    return S_OK;
}

static int32_t PE_MS_ABI device_create_command_list_pc(struct xbox_device *device,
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

struct software_cbv {
    uint64_t address;
    uint32_t size;
    uint32_t reserved[5];
};
_Static_assert(sizeof(struct software_cbv) == 32, "software CBV stride");

static void PE_MS_ABI device_create_cbv(struct xbox_device *device,
                                        const void *desc,
                                        uintptr_t destination)
{
    (void)device;
    struct software_cbv cbv = {0};
    if (desc) {
        memcpy(&cbv.address, desc, 8);
        memcpy(&cbv.size, (const uint8_t *)desc + 8, 4);
    }
    if (destination)
        memcpy((void *)destination, &cbv, sizeof(cbv));
    log_dbg("CreateConstantBufferView: va=%#llx size=%u dst=%p (software descriptor)",
            (unsigned long long)cbv.address,
            cbv.size,
            (void *)destination);
}

static void PE_MS_ABI device_create_sampler_pc(struct xbox_device *device,
                                               const void *desc,
                                               uintptr_t destination)
{
    (void)device;
    /* Standard sampler has a different layout from #61; do not read it as X. */
    if (destination && desc)
        memset((void *)destination, 0, 16);
    log_dbg("CreateSampler: desc=%p dst=%p (placeholder)", desc, (void *)destination);
}

static void PE_MS_ABI device_create_raw_uav_x(struct xbox_device *device,
                                              const void *resource_desc,
                                              const void *view_desc,
                                              uint64_t destination)
{
    (void)device;
    uint64_t address = 0, counter = 0;
    if (view_desc) {
        memcpy(&address, (const uint8_t *)view_desc + 0x28, 8);
        memcpy(&counter, (const uint8_t *)view_desc + 0x30, 8);
    }
    if (destination)
        memset((void *)(uintptr_t)destination, 0, 32);
    log_dbg("CreateRawUAVX: resource=%p view=%p va=%#llx counter=%#llx dst=%#llx (placeholder)",
            resource_desc,
            view_desc,
            (unsigned long long)address,
            (unsigned long long)counter,
            (unsigned long long)destination);
}

static void PE_MS_ABI device_copy_descriptors(struct xbox_device *device,
                                              uint32_t nd,
                                              const uintptr_t *dsts,
                                              const uint32_t *dsizes,
                                              uint32_t ns,
                                              const uintptr_t *srcs,
                                              const uint32_t *ssizes,
                                              uint32_t type)
{
    uint32_t stride = descriptor_increment_size(type);
    if (!stride || (nd && !dsts) || (ns && !srcs))
        return;
    uint64_t dn = 0, sn = 0;
    for (uint32_t i = 0; i < nd; ++i)
        dn += dsizes ? dsizes[i] : 1;
    for (uint32_t i = 0; i < ns; ++i)
        sn += ssizes ? ssizes[i] : 1;
    if (dn != sn || dn > SIZE_MAX / stride) {
        log_warn("CopyDescriptors: unequal or oversized ranges");
        return;
    }
    uint32_t d = 0, t = 0, di = 0, si = 0;
    while (d < nd && t < ns) {
        uint32_t dc = dsizes ? dsizes[d] : 1, sc = ssizes ? ssizes[t] : 1;
        if (di == dc) {
            ++d;
            di = 0;
            continue;
        }
        if (si == sc) {
            ++t;
            si = 0;
            continue;
        }
        uint32_t n = dc - di < sc - si ? dc - di : sc - si;
        uint64_t doff = (uint64_t)di * stride, soff = (uint64_t)si * stride;
        uint64_t bytes = (uint64_t)n * stride;
        if (!dsts[d] || !srcs[t] || doff > UINTPTR_MAX - dsts[d] || soff > UINTPTR_MAX - srcs[t] ||
            bytes > UINTPTR_MAX - dsts[d] - doff || bytes > UINTPTR_MAX - srcs[t] - soff) {
            log_err("CopyDescriptors: invalid address range");
            return;
        }
        device_copy_descriptors_simple(device, n, dsts[d] + doff, srcs[t] + soff, type);
        di += n;
        si += n;
    }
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
static int32_t PE_MS_ABI device_create_graphics_pso_pc(struct xbox_device *d,
                                                       const void *desc,
                                                       const uint8_t *iid,
                                                       void **out)
{
    return create_discovery_pso(d, desc, iid, out, "GraphicsPipelineState");
}
static int32_t PE_MS_ABI device_create_compute_pso_pc(struct xbox_device *d,
                                                      const void *desc,
                                                      const uint8_t *iid,
                                                      void **out)
{
    return create_discovery_pso(d, desc, iid, out, "ComputePipelineState");
}
static int32_t PE_MS_ABI device_create_graphics_pso_x(struct xbox_device *d,
                                                      const void *desc,
                                                      uint32_t count,
                                                      const void *extensions,
                                                      const uint8_t *iid,
                                                      void **out)
{
    log_dbg("CreateGraphicsPipelineStateX: extensions=%u ptr=%p (ignored)", count, extensions);
    return device_create_graphics_pso_pc(d, desc, iid, out);
}
static int32_t PE_MS_ABI device_create_compute_pso_x(struct xbox_device *d,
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

static int32_t PE_MS_ABI device_create_placed_resource_pc(struct xbox_device *d,
                                                          void *heap,
                                                          uint64_t offset,
                                                          const struct d3d12_resource_desc *desc,
                                                          uint32_t state,
                                                          const void *clear,
                                                          const uint8_t *iid,
                                                          void **out)
{
    (void)d;
    (void)desc;
    (void)state;
    (void)clear;
    (void)iid;
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    log_err("CreatePlacedResource: heap=%p offset=%#llx (heap backing not implemented)",
            heap,
            (unsigned long long)offset);
    return E_NOTIMPL;
}

static int32_t PE_MS_ABI
device_create_committed_resource_76(struct xbox_device *d,
                                    const struct d3d12_heap_properties *heap,
                                    uint32_t flags,
                                    const struct d3d12_resource_desc *desc,
                                    uint32_t state,
                                    const void *clear,
                                    const uint8_t *iid,
                                    void **out)
{
    (void)clear;
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!heap || !desc || !iid)
        PATCH_RETURN_ERROR(E_POINTER);
    if (!iid_equal(iid, resource_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);
    if (heap->type < 1 || heap->type > 3)
        PATCH_RETURN_ERROR(E_NOTIMPL);
    log_dbg("CreateCommittedResourceX #76: heap=%u flags=%#x (CPU storage)", heap->type, flags);
    return create_committed_storage(d, desc, state, iid, out, false);
}

/* D3D12's linear copy footprint is not the Scarlett tiled allocation.
 * Support buffers and ordinary single-plane uncompressed/BC textures. */
struct software_footprint {
    uint64_t offset;
    uint32_t format, width, height, depth, row_pitch;
};
_Static_assert(sizeof(struct software_footprint) == 32, "placed footprint ABI");
static void PE_MS_ABI device_get_copyable_footprints(struct xbox_device *d,
                                                     const struct d3d12_resource_desc *desc,
                                                     uint32_t first,
                                                     uint32_t num,
                                                     uint64_t base,
                                                     struct software_footprint *layouts,
                                                     uint32_t *rows,
                                                     uint64_t *row_sizes,
                                                     uint64_t *total)
{
    (void)d;
    if (total)
        *total = UINT64_MAX;
    if (!desc || !desc->width || desc->sample_count != 1)
        return;
    if (!num) {
        if (total)
            *total = 0;
        return;
    }
    struct d3d12_format_block block = {1, 1, 1};
    if (desc->dimension != 1) {
        if (desc->dimension < 2 || desc->dimension > 4 || !desc->height ||
            !desc->depth_or_array_size || !desc->mip_levels ||
            !format_block_info(desc->format, &block))
            return;
        /* Do not guess multi-plane/packed/depth format layouts. */
        if ((desc->format >= 19 && desc->format <= 22) ||
            (desc->format >= 39 && desc->format <= 47) || desc->format == 55 ||
            desc->format == 66 || desc->format == 68 || desc->format == 69 || desc->format >= 100)
            return;
    }
    uint32_t mips = desc->dimension == 1 ? 1 : desc->mip_levels;
    uint32_t arrays = desc->dimension == 1 || desc->dimension == 4 ? 1 : desc->depth_or_array_size;
    if ((uint64_t)first + num > (uint64_t)mips * arrays)
        return;
    uint64_t cursor = base, initial = 0;
    for (uint32_t i = 0; i < num; ++i) {
        uint32_t mip = (first + i) % mips;
        uint64_t w = desc->width, h = desc->dimension <= 2 ? 1 : desc->height;
        uint64_t z = desc->dimension == 4 ? desc->depth_or_array_size : 1;
        for (uint32_t j = 0; j < mip; ++j) {
            if (w > 1)
                w >>= 1;
            if (h > 1)
                h >>= 1;
            if (z > 1)
                z >>= 1;
        }
        if (w > UINT32_MAX || h > UINT32_MAX || z > UINT32_MAX)
            return;
        uint64_t row = 1 + (w - 1) / block.width, nrows = 1 + (h - 1) / block.height;
        uint64_t pitch, offset, bytes, slice;
        if (!multiply_u64(&row, block.bytes) || !align_up_u64(row, 256, &pitch) ||
            pitch > UINT32_MAX || !align_up_u64(cursor, 512, &offset))
            return;
        if (!i)
            initial = offset;
        slice = pitch;
        if (!multiply_u64(&slice, nrows))
            return;
        bytes = slice;
        if (!multiply_u64(&bytes, z))
            return;
        bytes -= pitch - row;
        cursor = offset;
        if (!add_u64(&cursor, bytes))
            return;
        if (layouts)
            layouts[i] = (struct software_footprint){
                offset, desc->format, (uint32_t)w, (uint32_t)h, (uint32_t)z, (uint32_t)pitch};
        if (rows)
            rows[i] = (uint32_t)nrows;
        if (row_sizes)
            row_sizes[i] = row;
    }
    if (total)
        *total = cursor - initial;
}

/* Translate guest descriptors and known Xbox shader bindings to Vulkan. */
static void resource_register_vulkan_backing(struct xbox_resource *resource)
{
    struct xbox_device *device = (struct xbox_device *)resource->base.parent;

    pthread_mutex_lock(&device->resource_lock);
    resource->resource_next = device->resources;
    device->resources = resource;
    pthread_mutex_unlock(&device->resource_lock);
}

static void resource_unregister_vulkan_backing(struct xbox_resource *resource)
{
    struct xbox_device *device = (struct xbox_device *)resource->base.parent;

    pthread_mutex_lock(&device->resource_lock);
    struct xbox_resource **entry = &device->resources;
    while (*entry && *entry != resource)
        entry = &(*entry)->resource_next;
    if (*entry)
        *entry = resource->resource_next;

    struct vulkan_image_backing *image = resource->vulkan_image;
    resource->vulkan_image = NULL;
    pthread_mutex_unlock(&device->resource_lock);

    image_backing_release(image);
}

/* resource_lock protects publication and lookup of persistent native images.
 * Do not create a blank VkImage merely because a CPU texture is sampled. */
static struct vulkan_image_backing *resource_image_locked(struct xbox_resource *resource,
                                                          bool create)
{
    const struct d3d12_resource_desc *description = &resource->desc;
    if (description->dimension != 3 || description->depth_or_array_size != 1 ||
        !description->width || description->width > 16384 || !description->height)
        return NULL;
    if (!resource->vulkan_image && create) {
        struct vulkan_image_desc image_description = {
            .address = resource->gpu_address,
            .width = (uint32_t)description->width,
            .height = description->height,
            .format = description->format,
            .flags = description->flags & 7u,
            .levels = description->mip_levels ? description->mip_levels : 1,
            .layers = 1,
            .samples = description->sample_count,
            .mutable_views = true,
        };
        if (image_description.flags & 2u) {
            if (description->format == 39)
                image_description.format = 40;
            if (description->format == 44)
                image_description.format = 45;
            if (description->format == 53)
                image_description.format = 55;
        } else {
            switch (description->format) {
            case 1:
                image_description.format = 2;
                break;
            case 9:
                image_description.format = 10;
                break;
            case 15:
                image_description.format = 16;
                break;
            case 23:
                image_description.format = 24;
                break;
            case 27:
                image_description.format = 28;
                break;
            case 33:
                image_description.format = 35;
                break;
            case 39:
                image_description.format = 41;
                break;
            case 48:
                image_description.format = 49;
                break;
            case 53:
                image_description.format = 56;
                break;
            case 60:
                image_description.format = 61;
                break;
            case 70:
                image_description.format = 71;
                break;
            case 73:
                image_description.format = 74;
                break;
            case 76:
                image_description.format = 77;
                break;
            case 79:
                image_description.format = 80;
                break;
            case 82:
                image_description.format = 83;
                break;
            case 90:
                image_description.format = 87;
                break;
            case 94:
                image_description.format = 95;
                break;
            case 97:
                image_description.format = 98;
                break;
            }
        }
        resource->vulkan_image = image_backing_create(&image_description);
    }
    image_backing_retain(resource->vulkan_image);
    return resource->vulkan_image;
}

static struct vulkan_image_backing *resource_get_vulkan_image(struct xbox_resource *resource,
                                                              bool create)
{
    if (!resource)
        return NULL;
    struct xbox_device *device = (void *)resource->base.parent;
    pthread_mutex_lock(&device->resource_lock);
    struct vulkan_image_backing *image = resource_image_locked(resource, create);
    pthread_mutex_unlock(&device->resource_lock);
    return image;
}

static struct vulkan_image_backing *device_get_vulkan_image(struct xbox_device *device,
                                                            uint64_t address)
{
    if (!address)
        return NULL;
    struct vulkan_image_backing *image = NULL;
    pthread_mutex_lock(&device->resource_lock);
    for (struct xbox_resource *resource = device->resources; resource;
         resource = resource->resource_next) {
        if (resource->gpu_address != address || resource->desc.dimension != 3 ||
            !(resource->desc.flags & 3u))
            continue;
        image = resource_image_locked(resource, true);
        if (image)
            break;
    }
    pthread_mutex_unlock(&device->resource_lock);
    return image;
}

/* Select by address, extent and format family to avoid resolving unrelated
 * aliased resources. Copy only the metadata needed to reconstruct a CPU view. */
static bool find_texture_resource(struct xbox_device *device, uint64_t address,
                                  unsigned width, unsigned height, unsigned format,
                                  struct xbox_resource *snapshot,
                                  struct vulkan_image_backing **image)
{
    bool found = false;
    pthread_mutex_lock(&device->resource_lock);
    struct xbox_resource *selected = NULL;
    for (struct xbox_resource *resource = device->resources; resource;
         resource = resource->resource_next) {
        if (resource->gpu_address != address || resource->desc.dimension != 3 ||
            resource->desc.depth_or_array_size != 1 || resource->desc.width != width ||
            resource->desc.height != height ||
            !dxgi_views_compatible(resource->desc.format, format))
            continue;
        if (!selected || (resource->desc.format == format && selected->desc.format != format))
            selected = resource;
        if (resource->desc.format == format && resource->vulkan_image) {
            selected = resource;
            break;
        }
    }
    if (selected) {
        snapshot->gpu_address = selected->gpu_address;
        snapshot->owned_size = selected->owned_size;
        snapshot->desc = selected->desc;
        /* RTs/depth had persistent native backing before this change. A plain
         * opaque texture needs an actual translated producer or upload. */
        *image = resource_image_locked(selected, (selected->desc.flags & 1u) != 0 &&
                                                     selected->desc.layout == 0);
        if (*image && !(selected->desc.flags & 1u) &&
            !atomic_load_explicit(&(*image)->copy_recorded, memory_order_acquire)) {
            image_backing_release(*image);
            *image = NULL;
        }
        found = true;
    }
    pthread_mutex_unlock(&device->resource_lock);
    return found;
}

static bool native_guest_read(void *ctx, uint64_t va, void *dst, size_t n)
{
    pthread_rwlock_rdlock(&page_mapping_lock);
    bool ok = gpu_memory_transfer_locked(ctx, va, dst, n, false);
    pthread_rwlock_unlock(&page_mapping_lock);
    return ok;
}
static void native_skip(unsigned shader, const char *why)
{
    static atomic_uint counts[UI_CPU_SHADER_COUNT];
    if (shader >= UI_CPU_SHADER_COUNT)
        shader = 0;
    unsigned n = atomic_fetch_add_explicit(&counts[shader], 1, memory_order_relaxed) + 1;
    if (n <= 4 || !(n & (n - 1)))
        log_dbg("[native] unsupported draw shader=%u: %s (%u)", shader, why, n);
}
static bool
native_cb_desc(struct xbox_device *dev, uint64_t table, unsigned offset, uint64_t *va, size_t *size)
{
    uint32_t d[4];
    if (!table || table > UINT64_MAX - offset ||
        (!page_mapping_read(d, table + offset, sizeof(d)) &&
         !native_guest_read(dev, table + offset, d, sizeof(d))))
        return false;
    *va = (uint64_t)d[0] | ((uint64_t)(d[1] & 0xffffu) << 32);
    unsigned stride = (d[1] >> 16) & 0x3fff;
    *size = (size_t)d[2] * (stride ? stride : 1);
    return *va != 0;
}
static bool native_cb_part(struct vulkan_command_segment *r,
                           struct xbox_device *dev,
                           uint64_t table,
                           unsigned offset,
                           size_t src_offset,
                           void *dst,
                           size_t n,
                           bool identity)
{
    uint64_t va;
    size_t bytes;
    if (!native_cb_desc(dev, table, offset, &va, &bytes)) {
        if (!identity || n != 64)
            return false;
        float m[16] = {0};
        for (unsigned i = 0; i < 4; i++)
            m[i * 5] = 1;
        memcpy(dst, m, 64);
        return true;
    }
    /* The native buffer descriptor is sometimes a formatted view, so use
     * the known shader accesses rather than guessing an unverified range. */
    if (va > UINT64_MAX - src_offset)
        return false;
    return command_segment_defer_read(r, dev, native_guest_read, va + src_offset, dst, n);
}
static bool native_format(unsigned code, unsigned *dx, unsigned *b, unsigned *channels, bool *bc)
{
    *bc = false;
    switch (code) {
    case 1:
        *dx = 61;
        *b = 1;
        *channels = 1;
        return true;
    case 7:
        *dx = 56;
        *b = 2;
        *channels = 1;
        return true;
    case 8:
        *dx = 58;
        *b = 2;
        *channels = 1;
        return true;
    case 13:
        *dx = 54;
        *b = 2;
        *channels = 1;
        return true;
    case 23:
        *dx = 35;
        *b = 4;
        *channels = 2;
        return true;
    case 14:
        *dx = 49;
        *b = 2;
        *channels = 2;
        return true;
    case 22:
        *dx = 41;
        *b = 4;
        *channels = 1;
        return true;
    case 29:
        *dx = 34;
        *b = 4;
        *channels = 2;
        return true;
    case 56:
        *dx = 28;
        *b = 4;
        *channels = 4;
        return true;
    case 64:
        *dx = 16;
        *b = 8;
        *channels = 2;
        return true;
    case 71:
        *dx = 10;
        *b = 8;
        *channels = 4;
        return true;
    case 77:
        *dx = 2;
        *b = 16;
        *channels = 4;
        return true;
    case 130:
        *dx = 29;
        *b = 4;
        *channels = 4;
        return true;
    case 169:
    case 170:
    case 171:
    case 172:
    case 173:
    case 174:
        *dx = 71 + 3 * ((code - 169) / 2) + ((code - 169) % 2);
        *b = code <= 170 ? 8 : 16;
        *channels = 4;
        *bc = true;
        return true;
    case 175:
        *dx = 80;
        *b = 8;
        *channels = 1;
        *bc = true;
        return true;
    case 176:
        *dx = 81;
        *b = 8;
        *channels = 1;
        *bc = true;
        return true;
    case 177:
        *dx = 83;
        *b = 16;
        *channels = 2;
        *bc = true;
        return true;
    case 178:
        *dx = 84;
        *b = 16;
        *channels = 2;
        *bc = true;
        return true;
    case 179:
    case 180:
        *dx = 95 + code - 179;
        *b = 16;
        *channels = 3;
        *bc = true;
        return true;
    case 181:
    case 182:
        *dx = 98 + code - 181;
        *b = 16;
        *channels = 4;
        *bc = true;
        return true;
    case 75:
        *dx = 3;
        *b = 16;
        *channels = 4;
        return true;
    case 76:
        *dx = 4;
        *b = 16;
        *channels = 4;
        return true;
    case 65:
        *dx = 11;
        *b = 8;
        *channels = 4;
        return true;
    case 69:
        *dx = 12;
        *b = 8;
        *channels = 4;
        return true;
    case 66:
        *dx = 13;
        *b = 8;
        *channels = 4;
        return true;
    case 70:
        *dx = 14;
        *b = 8;
        *channels = 4;
        return true;
    case 62:
        *dx = 17;
        *b = 8;
        *channels = 2;
        return true;
    case 63:
        *dx = 18;
        *b = 8;
        *channels = 2;
        return true;
    case 44:
        *dx = 24;
        *b = 4;
        *channels = 4;
        return true;
    case 48:
        *dx = 25;
        *b = 4;
        *channels = 4;
        return true;
    case 60:
        *dx = 30;
        *b = 4;
        *channels = 4;
        return true;
    case 57:
        *dx = 31;
        *b = 4;
        *channels = 4;
        return true;
    case 61:
        *dx = 32;
        *b = 4;
        *channels = 4;
        return true;
    case 27:
        *dx = 36;
        *b = 4;
        *channels = 2;
        return true;
    case 24:
        *dx = 37;
        *b = 4;
        *channels = 2;
        return true;
    case 28:
        *dx = 38;
        *b = 4;
        *channels = 2;
        return true;
    case 21:
        *dx = 43;
        *b = 4;
        *channels = 1;
        return true;
    case 18:
        *dx = 50;
        *b = 2;
        *channels = 2;
        return true;
    case 15:
        *dx = 51;
        *b = 2;
        *channels = 2;
        return true;
    case 19:
        *dx = 52;
        *b = 2;
        *channels = 2;
        return true;
    case 12:
        *dx = 59;
        *b = 2;
        *channels = 1;
        return true;
    case 5:
        *dx = 62;
        *b = 1;
        *channels = 1;
        return true;
    case 2:
        *dx = 63;
        *b = 1;
        *channels = 1;
        return true;
    case 6:
        *dx = 64;
        *b = 1;
        *channels = 1;
        return true;
    case 43:
        *dx = 26;
        *b = 4;
        *channels = 3;
        return true;
    case 20:
        *dx = 42;
        *b = 4;
        *channels = 1;
        return true;
    case 11:
        *dx = 57;
        *b = 2;
        *channels = 1;
        return true;
    default:
        return false;
    }
}
struct guest_texture_level {
    uint64_t offset;
    size_t footprint, row_pitch;
    unsigned width, height;
    unsigned tile_width, tile_height, tile_bytes, tile_columns;
};

/* Verified Xbox layouts 0x100/0x102/0x105, plus single-mip 16-byte BC
 * 0x10a (64 KiB display tiling). Opaque layout is never
 * interpreted as linear RAM. Width/height used for tile allocation are ceil
 * shifted; logical dimensions used by Vulkan are floor shifted. */
static bool guest_texture_level_layout(unsigned width, unsigned height, unsigned levels,
                                       unsigned mip, unsigned mode, unsigned bytes,
                                       bool compressed, unsigned linear_pitch,
                                       struct guest_texture_level *level)
{
    if (!width || !height || width > 16384 || height > 16384 || !levels || levels > 16 ||
        mip >= levels || !bytes || bytes > 16 || (bytes & (bytes - 1)) ||
        (mode != 0 && mode != 2 && mode != 5 && mode != 10))
        return false;
    if (mode == 10 && (!compressed || bytes != 16 || levels != 1))
        return false;
    memset(level, 0, sizeof(*level));
    level->width = image_mip_extent(width, mip);
    level->height = image_mip_extent(height, mip);
    if (!mode) {
        if (compressed || levels != 1 || mip || linear_pitch < width)
            return false;
        level->row_pitch = (size_t)linear_pitch * bytes;
        if (height > MAX_IMAGE_BYTES / level->row_pitch)
            return false;
        level->footprint = level->row_pitch * height;
        return true;
    }
    if (mode == 5 && levels != 1)
        return false;
    static const unsigned tile_widths[2][5] = {{16, 16, 8, 8, 4}, {64, 64, 32, 32, 16}};
    static const unsigned tile_heights[2][5] = {{16, 8, 8, 4, 4}, {64, 32, 32, 16, 16}};
    unsigned index = (unsigned)__builtin_ctz(bytes);
    if (mode == 10) {
        level->tile_width = 64;
        level->tile_height = 64;
        level->tile_bytes = 65536;
    } else {
        level->tile_width = tile_widths[mode == 5][index];
        level->tile_height = tile_heights[mode == 5][index];
        level->tile_bytes = mode == 5 ? 4096 : 256;
    }
    unsigned storage_width = width, storage_height = height;
    for (unsigned current = 0; current < levels; ++current) {
        unsigned elements_x = compressed ? (storage_width + 3u) / 4u : storage_width;
        unsigned elements_y = compressed ? (storage_height + 3u) / 4u : storage_height;
        unsigned columns = (elements_x + level->tile_width - 1u) / level->tile_width;
        unsigned rows = (elements_y + level->tile_height - 1u) / level->tile_height;
        uint64_t size = (uint64_t)columns * rows * level->tile_bytes;
        if (current == mip) {
            if (!size || size > MAX_IMAGE_BYTES)
                return false;
            level->footprint = (size_t)size;
            level->tile_columns = columns;
        } else if (current > mip) {
            level->offset += size;
        }
        storage_width = (storage_width + 1u) / 2u;
        storage_height = (storage_height + 1u) / 2u;
    }
    return level->footprint != 0;
}

static bool detile_guest_level(struct xbox_device *device, uint64_t base,
                               const struct guest_texture_level *level, unsigned mode,
                               unsigned bytes, bool compressed, void *linear)
{
    if (!level->footprint || level->offset > UINT64_MAX - base ||
        level->footprint > UINT64_MAX - base - level->offset)
        return false;
    unsigned char *raw = malloc(level->footprint);
    if (!raw)
        return false;
    bool ok = native_guest_read(device, base + level->offset, raw, level->footprint);
    unsigned width = compressed ? (level->width + 3u) / 4u : level->width;
    unsigned height = compressed ? (level->height + 3u) / 4u : level->height;
    size_t row = (size_t)width * bytes;
    if (ok) {
        for (unsigned y = 0; y < height && ok; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                size_t position = ((size_t)(y / level->tile_height) * level->tile_columns +
                                   x / level->tile_width) *
                                      level->tile_bytes +
                                  ui_tile_offset(mode, bytes, true, x, y);
                if (position > level->footprint - bytes) {
                    ok = false;
                    break;
                }
                memcpy((char *)linear + (size_t)y * row + (size_t)x * bytes,
                       raw + position, bytes);
            }
        }
    }
    free(raw);
    return ok;
}

struct xbox_texture_copy_location {
    struct xbox_resource *resource;
    uint32_t type;
    uint32_t padding;
    union {
        struct {
            uint64_t offset;
            uint32_t format, width, height, depth, row_pitch;
        } placed;
        uint32_t subresource;
    } data;
};

struct xbox_texture_copy_box {
    uint32_t left, top, front, right, bottom, back;
};

_Static_assert(sizeof(struct xbox_texture_copy_location) == 48, "texture copy location ABI");
_Static_assert(offsetof(struct xbox_texture_copy_location, data) == 16, "texture copy union ABI");
_Static_assert(sizeof(struct xbox_texture_copy_box) == 24, "texture copy box ABI");

static bool copy_texture_from_guest(struct vulkan_command_segment *segment,
                                    struct xbox_device *device,
                                    struct vulkan_image_backing *destination,
                                    unsigned destination_mip, unsigned dx, unsigned dy,
                                    const struct xbox_texture_copy_location *source,
                                    unsigned sx, unsigned sy, unsigned width, unsigned height)
{
    struct xbox_resource *resource = source->resource;
    if (!resource || !resource->gpu_address || destination->desc.samples > 1 ||
        !image_copy_region_valid(destination, destination_mip, dx, dy, width, height))
        return false;
    unsigned format = destination->desc.format;
    bool compressed;
    unsigned bytes = dxgi_format_block_bytes(format, &compressed);
    if (!bytes)
        return false;
    unsigned unit = compressed ? 4u : 1u;
    size_t row_bytes = (size_t)((width + unit - 1u) / unit) * bytes;
    unsigned rows = (height + unit - 1u) / unit;
    if ((sx % unit) || (sy % unit) || !row_bytes || rows > MAX_IMAGE_BYTES / row_bytes)
        return false;
    uint64_t address = resource->gpu_address;
    uint64_t limit = resource->owned_size;
    size_t pitch = 0;
    unsigned source_width, source_height;
    struct guest_texture_level layout = {0};
    unsigned mode = 0;
    if (source->type == 1) {
        if (resource->desc.dimension != 1 || source->data.placed.depth != 1 ||
            !dxgi_views_compatible(format, source->data.placed.format))
            return false;
        source_width = source->data.placed.width;
        source_height = source->data.placed.height;
        pitch = source->data.placed.row_pitch;
        uint64_t offset = source->data.placed.offset;
        limit = resource->desc.width;
        if (resource->owned_size && resource->owned_size < limit)
            limit = resource->owned_size;
        if (offset > limit || offset > UINT64_MAX - address)
            return false;
        address += offset;
        limit -= offset;
        if (!limit)
            return false;
    } else if (source->type == 0) {
        const struct d3d12_resource_desc *description = &resource->desc;
        if (description->dimension != 3 || description->depth_or_array_size != 1 ||
            description->sample_count != 1 || description->width > 16384 ||
            !dxgi_views_compatible(format, description->format))
            return false;
        if (description->layout == 0x100 || description->layout == 1)
            mode = 0;
        else if (description->layout == 0x102)
            mode = 2;
        else if (description->layout == 0x105)
            mode = 5;
        else if (description->layout == 0x10a)
            mode = 10;
        else
            return false;
        unsigned padded_pitch = (((unsigned)description->width * bytes + 255u) & ~255u) / bytes;
        if (!guest_texture_level_layout((unsigned)description->width, description->height,
                                        description->mip_levels, source->data.subresource, mode, bytes, compressed,
                                        padded_pitch, &layout) ||
            (limit && (layout.offset > limit ||
                       layout.footprint > limit - layout.offset)))
            return false;
        source_width = layout.width;
        source_height = layout.height;
        pitch = layout.row_pitch;
    } else {
        return false;
    }
    if (!source_width || !source_height || source_width > 16384 || source_height > 16384 ||
        sx > source_width || width > source_width - sx || sy > source_height ||
        height > source_height - sy ||
        (compressed && (((width & 3u) && sx + width != source_width) ||
                        ((height & 3u) && sy + height != source_height))))
        return false;
    if (mode) {
        if (layout.offset > UINT64_MAX - address ||
            layout.footprint > UINT64_MAX - address - layout.offset)
            return false;
        if (!command_segment_upload_image_region(segment, destination, destination_mip,
                                                 dx, dy, width, height, NULL, row_bytes, device, native_guest_read,
                                                 address + layout.offset))
            return false;
        struct pending_read *read = segment->reads;
        read->tile_mode = mode;
        read->tile_width = layout.tile_width;
        read->tile_height = layout.tile_height;
        read->tile_bytes = layout.tile_bytes;
        read->tile_columns = layout.tile_columns;
        read->element_bytes = bytes;
        read->source_x = sx / unit;
        read->source_y = sy / unit;
        read->tiled_footprint = layout.footprint;
        return true;
    }
    size_t full_row = (size_t)((source_width + unit - 1u) / unit) * bytes;
    if (pitch < full_row || pitch > MAX_IMAGE_BYTES || rows > MAX_IMAGE_BYTES / row_bytes)
        return false;
    uint64_t offset = (uint64_t)(sy / unit) * pitch + (uint64_t)(sx / unit) * bytes;
    uint64_t span = (uint64_t)(rows - 1u) * pitch + row_bytes;
    if (offset > UINT64_MAX - address || span > UINT64_MAX - address - offset ||
        (limit && (offset > limit || span > limit - offset)))
        return false;
    return command_segment_upload_image_region(segment, destination, destination_mip,
                                               dx, dy, width, height, NULL, pitch, device, native_guest_read, address + offset);
}

static struct vulkan_image_backing *resource_get_copy_source(struct xbox_resource *resource)
{
    struct vulkan_image_backing *image = resource_get_vulkan_image(resource, false);
    if (image && !(resource->desc.flags & 1u) &&
        !atomic_load_explicit(&image->copy_recorded, memory_order_acquire)) {
        image_backing_release(image);
        image = NULL;
    }
    return image;
}

static bool list_copy_texture_resource(struct xbox_command_list *list,
                                       struct xbox_resource *destination,
                                       struct xbox_resource *source)
{
    if (!destination || !source || destination == source ||
        destination->desc.dimension != 3 || source->desc.dimension != 3 ||
        destination->desc.depth_or_array_size != 1 || source->desc.depth_or_array_size != 1 ||
        destination->desc.width != source->desc.width || destination->desc.height != source->desc.height ||
        destination->desc.mip_levels != source->desc.mip_levels ||
        destination->desc.sample_count != source->desc.sample_count ||
        !dxgi_views_compatible(destination->desc.format, source->desc.format) ||
        (destination->desc.flags & 2u) || (source->desc.flags & 2u))
        return false;
    struct vulkan_image_backing *src = resource_get_copy_source(source);
    if (!src && !source->desc.layout)
        return false;
    struct vulkan_command_segment *segment = command_list_get_vulkan_segment(list);
    struct vulkan_image_backing *dst = segment ? resource_get_vulkan_image(destination, true) : NULL;
    bool ok = dst != NULL;
    if (ok && src) {
        ok = command_segment_copy_image(segment, dst, src);
    } else if (ok) {
        struct xbox_device *device = (void *)list->base.parent;
        for (unsigned mip = 0; mip < destination->desc.mip_levels && ok; ++mip) {
            struct xbox_texture_copy_location location = {
                .resource = source,
                .type = 0,
                .data.subresource = mip,
            };
            ok = copy_texture_from_guest(segment, device, dst, mip, 0, 0, &location, 0, 0,
                                         image_mip_extent(dst->desc.width, mip), image_mip_extent(dst->desc.height, mip));
        }
    }
    image_backing_release(dst);
    image_backing_release(src);
    return ok;
}

static struct xbox_resource *device_acquire_copy_resource(struct xbox_device *device,
                                                          struct xbox_resource *pointer)
{
    struct xbox_resource *result = NULL;
    pthread_mutex_lock(&device->resource_lock);
    for (struct xbox_resource *resource = device->resources; resource;
         resource = resource->resource_next) {
        if (resource != pointer)
            continue;
        unsigned refs = atomic_load_explicit(&resource->base.refs, memory_order_relaxed);
        while (refs && refs != UINT_MAX) {
            if (atomic_compare_exchange_weak_explicit(&resource->base.refs, &refs, refs + 1,
                                                      memory_order_acquire, memory_order_relaxed)) {
                result = resource;
                break;
            }
        }
        break;
    }
    pthread_mutex_unlock(&device->resource_lock);
    return result;
}

static void PE_MS_ABI list_copy_texture_region(struct xbox_command_list *list,
                                               const struct xbox_texture_copy_location *destination, uint32_t dx, uint32_t dy, uint32_t dz,
                                               const struct xbox_texture_copy_location *source, const struct xbox_texture_copy_box *box)
{
    /* Slots 0..27 follow the standard D3D12 layout. Validate guest copy
     * location pointers before using this newly implemented slot. */
    struct xbox_device *device = (void *)list->base.parent;
    struct xbox_texture_copy_location destination_copy, source_copy;
    struct xbox_texture_copy_box box_copy;
    struct xbox_resource *destination_reference = NULL, *source_reference = NULL;
    if (!page_mapping_read(&destination_copy, (uintptr_t)destination, sizeof(destination_copy)) ||
        !page_mapping_read(&source_copy, (uintptr_t)source, sizeof(source_copy)) ||
        (box && !page_mapping_read(&box_copy, (uintptr_t)box, sizeof(box_copy))))
        goto unsupported;
    destination = &destination_copy;
    source = &source_copy;
    if (box)
        box = &box_copy;
    fc_aux(list, "copy-texture-destination", destination, sizeof(*destination), dx, dy, dz);
    fc_aux(list, "copy-texture-source", source, sizeof(*source), 0, 0, 0);
    if (box)
        fc_aux(list, "copy-texture-box", box, sizeof(*box), 0, 0, 0);
    destination_reference = device_acquire_copy_resource(device, destination->resource);
    source_reference = device_acquire_copy_resource(device, source->resource);
    if (!destination_reference || !source_reference || dz ||
        destination->type != 0 || source->type > 1 ||
        destination->resource->desc.dimension != 3 ||
        destination->resource->desc.depth_or_array_size != 1 ||
        destination->data.subresource >= destination->resource->desc.mip_levels ||
        (destination->resource->desc.flags & 2u))
        goto unsupported;
    struct xbox_resource *source_resource = source->resource;
    unsigned source_width, source_height;
    if (source->type == 0) {
        if (source_resource->desc.dimension != 3 || source_resource->desc.depth_or_array_size != 1 ||
            source_resource->desc.width > 16384 ||
            source->data.subresource >= source_resource->desc.mip_levels ||
            (source_resource->desc.flags & 2u))
            goto unsupported;
        source_width = image_mip_extent((unsigned)source_resource->desc.width, source->data.subresource);
        source_height = image_mip_extent(source_resource->desc.height, source->data.subresource);
    } else {
        if (source_resource->desc.dimension != 1 || source->data.placed.depth != 1)
            goto unsupported;
        source_width = source->data.placed.width;
        source_height = source->data.placed.height;
    }
    unsigned sx = box ? box->left : 0;
    unsigned sy = box ? box->top : 0;
    unsigned right = box ? box->right : source_width;
    unsigned bottom = box ? box->bottom : source_height;
    if ((box && (box->front != 0 || box->back != 1)) || right <= sx || bottom <= sy ||
        right > source_width || bottom > source_height)
        goto unsupported;
    unsigned width = right - sx, height = bottom - sy;
    struct vulkan_image_backing *src = source->type == 0 ? resource_get_copy_source(source_resource) : NULL;
    if (!src && source->type == 0 && !source_resource->desc.layout)
        goto unsupported;
    struct vulkan_command_segment *segment = command_list_get_vulkan_segment(list);
    struct vulkan_image_backing *dst = segment ? resource_get_vulkan_image(destination->resource, true) : NULL;
    bool ok = false;
    if (dst && src) {
        ok = command_segment_copy_image_region(segment, dst, destination->data.subresource,
                                               dx, dy, src, source->data.subresource, sx, sy, width, height);
    } else if (dst) {
        ok = copy_texture_from_guest(segment, (void *)list->base.parent, dst,
                                     destination->data.subresource, dx, dy, source, sx, sy, width, height);
    }
    image_backing_release(dst);
    image_backing_release(src);
    if (ok) {
        com_release(&source_reference->base);
        com_release(&destination_reference->base);
        return;
    }
unsupported:
    if (source_reference)
        com_release(&source_reference->base);
    if (destination_reference)
        com_release(&destination_reference->base);
    log_warn("CopyTextureRegion: unsupported location, layout or region");
}

static void native_texture_rejected(unsigned offset, const uint32_t d[8], const char *why)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static struct {
        uint32_t a, b, c;
        unsigned offset;
        const char *why;
    } seen[128];
    static unsigned used;
    uint32_t a = d[7] == NATIVE_RT_SRV_TAG ? d[4] : d[1] & 0xfff00000u;
    uint32_t b = d[2], c = d[3];
    pthread_mutex_lock(&lock);
    unsigned i;
    for (i = 0; i < used; i++)
        if (seen[i].a == a && seen[i].b == b && seen[i].c == c && seen[i].offset == offset &&
            !strcmp(seen[i].why, why))
            break;
    if (i == used && used < 128) {
        seen[used].a = a;
        seen[used].b = b;
        seen[used].c = c;
        seen[used].offset = offset;
        seen[used++].why = why;
        log_dbg("[native-texture] table+%#x %s format=%u%s layout=%u mip=%u..%u size=%ux%u words: %08x %08x %08x %08x %08x %08x %08x %08x",
                offset,
                why,
                d[7] == NATIVE_RT_SRV_TAG ? d[4] & 0xffffu : (d[1] >> 20) & 511u,
                d[7] == NATIVE_RT_SRV_TAG ? " (DXGI)" : " (GFX10)",
                (d[3] >> 20) & 31,
                (d[3] >> 12) & 15,
                (d[3] >> 16) & 15,
                (((d[2] & 0x3fff) << 2) | (d[1] >> 30)) + 1,
                ((d[2] >> 14) & 0x3fff) + 1,
                d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
    }
    pthread_mutex_unlock(&lock);
}
static struct vulkan_sampled_image native_texture(struct vulkan_command_segment *r,
                                                  struct xbox_device *dev,
                                                  uint64_t table,
                                                  unsigned offset,
                                                  bool dynamic)
{
    struct vulkan_sampled_image out = {0};
    uint32_t d[8] = {0};
    const char *why = "descriptor read";
    if (!table || table > UINT64_MAX - offset ||
        (!page_mapping_read(d, table + offset, sizeof(d)) &&
         !native_guest_read(dev, table + offset, d, sizeof(d))))
        goto rejected;
    uint64_t va = ((uint64_t)(d[1] & 255) << 40) | ((uint64_t)d[0] << 8);
    if (!va || (d[3] >> 28) != 9) {
        why = "null or non-2D descriptor";
        goto rejected;
    }
    unsigned first = (d[3] >> 12) & 15u;
    unsigned last = (d[3] >> 16) & 15u;
    unsigned mode_tag = (d[3] >> 20) & 31u;
    unsigned width = (((d[2] & 0x3fff) << 2) | (d[1] >> 30)) + 1;
    unsigned height = ((d[2] >> 14) & 0x3fff) + 1;
    unsigned map = 0x1000;
    bool valid_map = true;
    for (unsigned index = 0; index < 4; ++index) {
        unsigned selector = (d[3] >> (3 * index)) & 7u;
        if (selector == 2 || selector == 3) {
            valid_map = false;
            break;
        }
        map |= (selector < 2 ? selector + 4 : selector - 4) << (3 * index);
    }
    unsigned dx = 0, b = 0, ch = 0;
    bool bc = false;
    unsigned private_format = 0;
    bool deferred = mode_tag == 31 && d[7] == NATIVE_RT_SRV_TAG;
    if (deferred) {
        private_format = d[4] & 0xffffu;
        if ((d[4] >> 16) || (d[5] & 0x7fffffffu) || !private_format || last < first) {
            why = "deferred image view plane, LOD or format unsupported";
            goto rejected;
        }
        map = d[6];
        struct xbox_resource snapshot = {0};
        if (!find_texture_resource(dev, va, width, height, private_format, &snapshot, &out.image)) {
            why = "deferred image resource not found";
            goto rejected;
        }
        if (out.image) {
            if (!vulkan_format_from_dxgi(private_format) ||
                vulkan_format_is_integer(vulkan_format_from_dxgi(private_format))) {
                image_backing_release(out.image);
                out.image = NULL;
                why = "replacement shader requires a floating-point sampler";
                goto rejected;
            }
            out.mapping = map;
            out.view_format = private_format;
            out.first_mip = first;
            out.mip_count = last - first + 1;
            return out;
        }
        if (!snapshot.desc.layout) {
            why = "opaque image has no translated producer";
            goto rejected;
        }
        /* Reconstruct the verified CPU layout using the typed view format.
         * BGRA has the same storage geometry as RGBA, but keeps its own
         * VkFormat and original component mapping at upload time. */
        unsigned storage_format = private_format == 87 ? 28 : private_format == 91 ? 29
                                                                                   : private_format;
        struct d3d12_srv_desc view = {
            .format = storage_format,
            .dimension = 4,
            .component_mapping = map,
            .data = {(uint64_t)first | ((uint64_t)(last - first + 1) << 32)},
        };
        snapshot.desc.format = storage_format;
        const char *reason = gfx10_build_image_view(&snapshot, view.format, view.dimension,
                                                    view.component_mapping, view.data, false, d);
        if (reason) {
            why = reason;
            goto rejected;
        }
        valid_map = true;
    } else if (mode_tag == 31 || d[7] == NATIVE_RT_SRV_TAG ||
               !(d[2] & 0x80000000u) || !valid_map || last < first) {
        why = "invalid image descriptor";
        goto rejected;
    }
    if (!native_format((d[1] >> 20) & 511, &dx, &b, &ch, &bc)) {
        why = "unsupported format";
        goto rejected;
    }
    if (private_format)
        dx = private_format;
    else {
        struct xbox_resource snapshot = {0};
        (void)find_texture_resource(dev, va, width, height, dx, &snapshot, &out.image);
        if (out.image) {
            if (!vulkan_format_from_dxgi(dx) ||
                vulkan_format_is_integer(vulkan_format_from_dxgi(dx))) {
                image_backing_release(out.image);
                out.image = NULL;
                why = "replacement shader requires a floating-point sampler";
                goto rejected;
            }
            out.mapping = map;
            out.view_format = dx;
            out.first_mip = first;
            out.mip_count = last - first + 1;
            return out;
        }
    }
    if (!vulkan_format_from_dxgi(dx) || vulkan_format_is_integer(vulkan_format_from_dxgi(dx))) {
        why = "replacement shader requires a floating-point sampler";
        goto rejected;
    }
    out.mapping = map;
    unsigned pitch = (d[4] & 0x1fffu) + 1u;
    unsigned mode = (d[3] >> 20) & 31u;
    unsigned levels = ((d[5] >> 4) & 15u) + 1u;
    if (width > 8192 || height > 8192 || first >= levels || last >= levels ||
        last < first || !b || (mode != 0 && mode != 2 && mode != 5 && mode != 10)) {
        why = "unsupported size, mip chain or tiling";
        goto rejected;
    }
    if (mode == 10 && (va & 65535u)) {
        why = "unaligned 64K image base";
        goto rejected;
    }
    struct guest_texture_level layout;
    if (!guest_texture_level_layout(width, height, levels, first, mode, b, bc, pitch, &layout) ||
        layout.offset > UINT64_MAX - va) {
        why = "unsupported guest texture footprint";
        goto rejected;
    }
    struct vulkan_image_desc desc = {
        .address = va + layout.offset,
        .width = layout.width,
        .height = layout.height,
        .format = dx,
        .levels = last - first + 1,
        .layers = 1,
        .samples = 1,
    };
    if (!mode) {
        if ((d[4] & ~0x1fffu) || layout.footprint > UINT64_MAX - va) {
            why = "unsupported linear pitch";
            goto rejected;
        }
        if (dynamic) {
            out.image = command_segment_dynamic_texture(r, &desc, dev, native_guest_read,
                                                        va, layout.row_pitch);
        } else {
            unsigned char *raw = malloc(layout.footprint);
            if (raw && native_guest_read(dev, va, raw, layout.footprint))
                out.image = command_segment_texture(r, &desc, raw, layout.footprint,
                                                    layout.row_pitch);
            free(raw);
        }
        if (!out.image) {
            why = "linear read/upload";
            goto rejected;
        }
        return out;
    }

    /* Detile each requested mip into a tight native compressed or color image.
     * This preserves compression blocks and does not perform CPU shading. */
    size_t total = 0, first_pitch = 0;
    for (unsigned mip = 0; mip < desc.levels; ++mip) {
        size_t row, rows;
        if (!image_mip_rows(&desc, mip, &row, &rows) || rows > (MAX_IMAGE_BYTES - total) / row) {
            why = "mip upload size overflow";
            goto rejected;
        }
        if (!mip)
            first_pitch = row;
        total += row * rows;
    }
    unsigned char *linear = malloc(total);
    if (!linear) {
        why = "mip upload allocation";
        goto rejected;
    }
    size_t destination = 0;
    bool ok = true;
    for (unsigned mip = 0; mip < desc.levels; ++mip) {
        size_t row, rows;
        if (!image_mip_rows(&desc, mip, &row, &rows) ||
            !guest_texture_level_layout(width, height, levels, first + mip, mode, b, bc, pitch,
                                        &layout) ||
            !detile_guest_level(dev, va, &layout, mode, b, bc, linear + destination)) {
            ok = false;
            break;
        }
        destination += row * rows;
    }
    if (ok)
        out.image = command_segment_texture(r, &desc, linear, total, first_pitch);
    free(linear);
    if (!out.image) {
        why = "tiled read/detile/upload";
        goto rejected;
    }
    out.mip_count = desc.levels;
    return out;
rejected:
    native_texture_rejected(offset, d, why);
    return out;
}
static struct vulkan_image_backing *
native_view_image(struct xbox_device *dev, uintptr_t handle, bool depth)
{
    if (!handle)
        return NULL;
    if (depth) {
        struct software_dsv d;
        if (!native_guest_read(dev, handle, &d, sizeof(d)) || d.dimension != 3 || d.data[0])
            return NULL;
        return device_get_vulkan_image(dev, d.resource_address);
    }
    struct software_rtv v;
    if (!native_guest_read(dev, handle, &v, sizeof(v)) || v.dimension != 4 || v.mip || v.plane)
        return NULL;
    return device_get_vulkan_image(dev, v.resource_address);
}
static void command_list_record_guest_clear_color(struct xbox_command_list *l,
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
static void command_list_record_guest_clear_depth(struct xbox_command_list *l,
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

static void command_list_record_guest_draw(struct xbox_command_list *list,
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

/* Experimental live geometry preview. Direct and unculled indirect meshlets. The
 * original G-buffer is untouched; use the existing native upload and draw path. */
struct geometry_debug_binding {
    uint64_t va;
    size_t bytes;
    uint32_t encoding, stride, count;
};

struct native_read_range {
    uint64_t va;
    void *dst;
    size_t bytes;
};
/* Read only requested ranges. One shared map lock and a bounded gather syscall
 * per group, including noncontiguous palettes. No reads into Vulkan mappings. */
static bool native_guest_gather(struct xbox_device *dev, const struct native_read_range *ranges, size_t count)
{
    enum { BATCH = 256 };
    struct iovec local[BATCH], remote[BATCH];
    unsigned n = 0;
    size_t total = 0;
    bool ok = false;
    if (!dev)
        return false;
    pthread_rwlock_rdlock(&page_mapping_lock);
    for (size_t i = 0; i < count; i++) {
        uint64_t va = ranges[i].va;
        unsigned char *dst = ranges[i].dst;
        size_t left = ranges[i].bytes;
        if (!va || left > UINT64_MAX - va)
            goto done;
        while (left) {
            uint64_t page = va & ~(XBOX_GPU_PAGE_SIZE - 1), off = va - page, host = va;
            size_t chunk = (size_t)(XBOX_GPU_PAGE_SIZE - off);
            if (chunk > left)
                chunk = left;
            if (dev->mapping_capacity) {
                size_t slot = page_mapping_slot(dev->mappings, dev->mapping_capacity, page);
                const struct xbox_page_mapping *e = &dev->mappings[slot];
                if (e->destination == page) {
                    if (!e->source || e->source > UINT64_MAX - off)
                        goto done;
                    host = e->source + off;
                }
            }
            if (chunk > UINT64_MAX - host)
                goto done;
            if (!owned_host_read(host, dst, chunk)) {
                if (n && (uintptr_t)local[n - 1].iov_base + local[n - 1].iov_len == (uintptr_t)dst &&
                    (uintptr_t)remote[n - 1].iov_base + remote[n - 1].iov_len == host) {
                    local[n - 1].iov_len += chunk;
                    remote[n - 1].iov_len += chunk;
                } else {
                    local[n] = (struct iovec){dst, chunk};
                    remote[n] = (struct iovec){(void *)(uintptr_t)host, chunk};
                    ++n;
                }
                total += chunk;
                if (n == BATCH) {
                    if (process_vm_readv(getpid(), local, n, remote, n, 0) != (ssize_t)total)
                        goto done;
                    n = 0;
                    total = 0;
                }
            }
            va += chunk;
            dst += chunk;
            left -= chunk;
        }
    }
    ok = !n || process_vm_readv(getpid(), local, n, remote, n, 0) == (ssize_t)total;
done:
    pthread_rwlock_unlock(&page_mapping_lock);
    return ok;
}
static void geometry_debug_decode_binding(const uint32_t words[8], struct geometry_debug_binding *out)
{
    out->va = words[0] | ((uint64_t)(words[1] & 0xffffu) << 32);
    unsigned stride = (words[1] >> 16) & 0x3fffu;
    out->bytes = (size_t)words[2] * (stride ? stride : 1u);
    out->encoding = words[3];
    out->stride = stride;
    out->count = words[2];
}
static bool geometry_debug_read_binding(struct xbox_device *dev, uint64_t table,
                                        unsigned slot, struct geometry_debug_binding *out)
{
    uint32_t words[8];
    uint64_t offset = (uint64_t)slot * 32u;
    if (!table || table > UINT64_MAX - offset ||
        (!page_mapping_read(words, table + offset, sizeof(words)) &&
         !native_guest_read(dev, table + offset, words, sizeof(words))))
        return false;
    geometry_debug_decode_binding(words, out);
    return true;
}

static bool geometry_debug_matrices_valid(const float m[16], const float camera[120])
{
    for (unsigned i = 0; i < 16; ++i)
        if (!isfinite(m[i]))
            return false;
    for (unsigned i = 0; i < 16; ++i)
        if (!isfinite(camera[i]) || !isfinite(camera[16 + i]) || !isfinite(camera[88 + i]))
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
                value += v[i * 4 + k] * p[k * 4 + j];
            if (fabsf(value - vp[i * 4 + j]) > 0.002f * (1.0f + fabsf(value)))
                return false;
        }
    }
    return true;
}

/* Observed instance records: three rows of float4 (rotation and absolute
 * world translation), followed by four metadata words. Convert to the
 * row-vector convention and camera-relative space of the preview shader.
 * Do not interpret the trailing metadata as floats. */
#define GEOMETRY_DEBUG_MAX_INSTANCES 128u
static bool geometry_debug_instance_matrix(const float record[16],
                                           const float camera[120], float model[16])
{
    for (unsigned i = 0; i < 12; ++i)
        if (!isfinite(record[i]))
            return false;
    float length_sq[3];
    for (unsigned i = 0; i < 3; ++i) {
        if (!isfinite(camera[48 + i]))
            return false;
        length_sq[i] = 0;
        for (unsigned k = 0; k < 3; ++k)
            length_sq[i] += record[i * 4 + k] * record[i * 4 + k];
        if (!(length_sq[i] > 0.0001f && length_sq[i] < 10000.0f))
            return false;
    }
    /* Observed records have orthonormal rotations. Permit bounded scale,
     * but reject degenerate or substantially nonorthogonal data. */
    for (unsigned i = 0; i < 3; ++i) {
        for (unsigned j = i + 1; j < 3; ++j) {
            float dot = 0;
            for (unsigned k = 0; k < 3; ++k)
                dot += record[i * 4 + k] * record[j * 4 + k];
            if (!isfinite(dot) || fabsf(dot) > 0.02f * sqrtf(length_sq[i] * length_sq[j]))
                return false;
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        for (unsigned j = 0; j < 3; ++j)
            model[i * 4 + j] = record[j * 4 + i];
        model[i * 4 + 3] = 0;
        model[12 + i] = record[i * 4 + 3] + camera[48 + i];
        if (!isfinite(model[12 + i]))
            return false;
    }
    model[15] = 1;
    return true;
}

/* Require the duplicated 64-byte structured SRV observed before topology in
 * both captures. A lone 64-byte-stride SRV might be an unrelated palette. */
static const struct geometry_debug_binding *geometry_debug_instance_binding(
    const struct geometry_debug_binding *d, unsigned j)
{
    if (j < 3)
        return NULL;
    const struct geometry_debug_binding *r = &d[j - 1];
    if (r->encoding != 0x01016facu || r->stride != 64 || !r->va ||
        !r->count || r->count > GEOMETRY_DEBUG_MAX_INSTANCES)
        return NULL;
    for (unsigned i = 0; i + 1 < j; ++i)
        if (d[i].encoding == r->encoding && d[i].va == r->va &&
            d[i].stride == r->stride && d[i].count == r->count)
            return r;
    return NULL;
}

static float *geometry_debug_instance_models(struct xbox_device *dev,
                                             const struct geometry_debug_binding *r, const float camera[120])
{
    float *models = malloc(r->bytes);
    if (!models)
        return NULL;
    if (!native_guest_read(dev, r->va, models, r->bytes)) {
        free(models);
        return NULL;
    }
    for (unsigned i = 0; i < r->count; ++i) {
        float m[16];
        if (!geometry_debug_instance_matrix(models + i * 16, camera, m)) {
            free(models);
            return NULL;
        }
        memcpy(models + i * 16, m, sizeof(m));
    }
    return models;
}

static void geometry_debug_skip(enum hud_reject_kind kind)
{
    const char *reason = hud_reject_names[kind];
    atomic_fetch_add_explicit(&hud_reasons[kind], 1, memory_order_relaxed);
    atomic_store_explicit(&hud_last_reject, reason, memory_order_relaxed);
    uint64_t n = atomic_fetch_add_explicit(&hud_rejected, 1, memory_order_relaxed) + 1;
    if (n <= 12 || !(n & (n - 1)))
        log_dbg("[geometry] skipped mesh: %s (%llu)", reason, (unsigned long long)n);
}

/* The captured Xbox compact tables may contain more entries than the RTS0
 * table declares. For the diagnostic fallback, bound a short scan by the
 * backing heap and any subsequent bound root table. This is a heuristic,
 * not a general Xbox root-signature parser. */
#define GEOMETRY_DEBUG_SCAN_SLOTS 16u
static void geometry_debug_read_table(struct xbox_device *dev, uint64_t table, unsigned slots,
                                      struct geometry_debug_binding *out, bool *valid)
{
    uint32_t words[GEOMETRY_DEBUG_SCAN_SLOTS][8];
    if (slots > GEOMETRY_DEBUG_SCAN_SLOTS)
        slots = GEOMETRY_DEBUG_SCAN_SLOTS;
    if (!slots)
        return;
    size_t bytes = slots * sizeof(words[0]);
    if (table && page_mapping_read(words, table, bytes)) {
        for (unsigned i = 0; i < slots; i++) {
            geometry_debug_decode_binding(words[i], out + i);
            valid[i] = true;
        }
    } else
        for (unsigned i = 0; i < slots; i++)
            valid[i] = geometry_debug_read_binding(dev, table, i, out + i);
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
        unsigned slots = available < GEOMETRY_DEBUG_SCAN_SLOTS ? (unsigned)available : GEOMETRY_DEBUG_SCAN_SLOTS;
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
    for (unsigned i = j + 1; i < slots; ++i) {
        if (d[i].encoding == 0x0002403cu && d[i].bytes == 480) {
            *camera = i;
            return true;
        }
        if (d[i].encoding != 0x31016facu)
            continue;
        /* The observed 68-byte metadata begins the next mesh's group. */
        if (d[i].bytes == 68)
            return false;
        if (d[i].bytes == 288) {
            if (*params != slots)
                return false;
            *params = i;
        }
    }
    return false;
}

/* Native position-only skinning for the geometry preview. The known direct
 * Family A bindings are captured at recording; producer execution, palette
 * staging and exact consumer resolution happen in guest queue submission order.
 * Each producer runs once and its native position buffer is retained until its
 * consumers retire. Family B uses a separate captured batched position ABI.
 * Neither path reproduces the original guest orientation UAV. */
#define SKIN_FAMILY_B_HASH UINT64_C(0x40e0db31b37693c8)
#define SKIN_MAX_VERTICES 65536u
#define SKIN_CACHE_SIZE 8192u
struct skin_job {
    struct xbox_device *dev;
    uint64_t hash, vertex, remap, matrices;
    uint32_t allocation, palette[2], remap_base, count, input_bytes;
    uint32_t matrix_count, remap_count, stream[7], influences;
    uint32_t bone_bias; /* Family B: float-to-uint job word at 0x74 */
};
struct skin_result {
    struct skin_job job;
    struct upload_page *page;
    VkDeviceSize offset, bytes;
    uint64_t generation;
};
struct skin_draw_key {
    uint64_t descriptor;
    uint32_t allocation, palette[2], remap[2];
};
struct skin_action {
    struct skin_action *next;
    bool producer;
    struct skin_job job;
    uint64_t model_va;
    unsigned key_count;
    struct skin_draw_key keys[GEOMETRY_DEBUG_SCAN_SLOTS];
    struct vulkan_upload_slice output, indirect;
    VkDrawIndexedIndirectCommand draw;
    uint64_t triangles;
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
static atomic_uint skin_recorded, skin_matched, skin_rejected, skin_inferred, skin_missing;

static bool skin_enabled(void)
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
    if (n <= 8 || !(n & (n - 1)))
        log_dbg("[skinning] %s shader=%016llx vertices=%u total=%u",
                what, (unsigned long long)hash, nvert, n);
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
static void skin_forget_device(struct xbox_device *dev)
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
static void skin_append_action(struct vulkan_command_segment *segment, struct skin_action *a)
{
    if (segment->skin_tail)
        segment->skin_tail->next = a;
    else
        segment->skin_head = a;
    segment->skin_tail = a;
    segment->work = true;
}
static void skin_release_segment(struct vulkan_command_segment *segment)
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
    case UINT64_C(0xaa20b54d7712cd51):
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
    if (hash == UINT64_C(0xaa20b54d7712cd51)) {
        /* The observed four-weight branch is selected by bit zero being clear.
         * The other branch has unverified auxiliary/deformation semantics. */
        if (v[23] & 1u)
            goto reject;
        influences = 4;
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
    return true;
reject:
    if (known)
        skin_notice(&skin_rejected, "unsupported bindings", hash, 0);
    return false;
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
        if (!isfinite(b) || !isfinite(scale) || scale < 0.0f)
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
    size_t raw_words = raw_bytes / 4u, prefix = 20u;
    struct vulkan_upload_slice input = command_segment_upload(segment, (prefix + raw_words + matrix_words) * 4u);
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
    for (unsigned s = 0; s < j->influences / 4; s++) {
        h[4 + 2 * s] = prefix + off[4 + 2 * s] / 4u;
        h[5 + 2 * s] = prefix + off[3 + 2 * s] / 4u;
        h[9] |= ((j->stream[3 + 2 * s] & 255u) / 4u) << (8u * s);
    }
    h[8] = (uint32_t)(prefix + raw_words);
    h[10] = position_stride == 8 ? header[27] : 2u;
    if (position_stride == 8) {
        memcpy(h + 12, header + 24, 12);
        memcpy(h + 15, header + 28, 12);
    }
    memcpy(h + prefix, src, raw_bytes);
    memcpy(h + h[8], palette, matrix_words * 4u);
    VkDescriptorBufferInfo bi[2];
    if (!buffer_info(segment, input, bi) || !buffer_info(segment, output, bi + 1))
        goto out;
    struct descriptor_page *page = segment->descriptors;
    if (!page || page->used >= SETS) {
        page = descriptor_get();
        if (!page)
            goto out;
        page->next = segment->descriptors;
        segment->descriptors = page;
    }
    VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                      .descriptorPool = page->pool,
                                      .descriptorSetCount = 1,
                                      .pSetLayouts = &skin_set_layout};
    VkDescriptorSet set;
    if (!VK(vkAllocateDescriptorSets(vulkan.device, &ai, &set)))
        goto out;
    page->used++;
    VkWriteDescriptorSet wr[2] = {0};
    for (unsigned i = 0; i < 2; i++)
        wr[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                       .dstSet = set,
                                       .dstBinding = i,
                                       .descriptorCount = 1,
                                       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                       .pBufferInfo = bi + i};
    vkUpdateDescriptorSets(vulkan.device, 2, wr, 0, NULL);
    command_segment_end_rendering(segment);
    vkCmdBindPipeline(segment->command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, skin_pipeline);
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
    free(src);
    free(palette);
    skin_notice(&skin_recorded, "native compute", j->hash, n);
    return output;
out:
    free(src);
    free(palette);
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
            segment = command_list_get_vulkan_segment_impl(list, true);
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
static bool command_list_record_skin_compute(struct xbox_command_list *list, uint32_t x, uint32_t y, uint32_t z)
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
static bool skin_weighted_mesh(const unsigned char header[128])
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
        log_dbg("[skinning] %s vertex=%#llx model=%#llx metadata=%#llx "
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
static struct skin_action *skin_mesh_consumer(struct xbox_command_list *list,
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
static bool skin_hold_page(struct vulkan_command_segment *segment, struct upload_page *page)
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
static bool skin_prepare_segment(struct vulkan_command_segment *segment)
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

/* The preview has no immutable-resource contract. Always read original bytes;
 * cached topology is reused only after an exact content comparison. */
#define GEO_TOPO_SLOTS 1024u
#define GEO_TOPO_BUDGET (32u * 1024u * 1024u)
struct geo_topo_entry {
    uint64_t va, stamp;
    size_t bytes;
    uint32_t groups, vertex_count, index_count;
    unsigned char *raw;
    uint32_t *indices;
};
static struct geo_topo_entry geo_topo[GEO_TOPO_SLOTS];
static size_t geo_topo_bytes;
static uint64_t geo_topo_clock;
static pthread_mutex_t geo_topo_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned geo_cache_slot(uint64_t va, size_t bytes, unsigned kind, unsigned mask)
{
    uint64_t h = va ^ ((uint64_t)bytes << 17) ^ ((uint64_t)kind << 39);
    h ^= h >> 33;
    h *= UINT64_C(0xff51afd7ed558ccd);
    h ^= h >> 33;
    return (unsigned)h & mask;
}
static void geo_topo_drop(struct geo_topo_entry *e)
{
    if (!e->raw)
        return;
    geo_topo_bytes -= e->bytes + (size_t)e->index_count * 4u;
    free(e->raw);
    free(e->indices);
    memset(e, 0, sizeof(*e));
}
static bool geo_topology(uint64_t va, const unsigned char *raw, size_t bytes, uint32_t groups, struct rage_debug_mesh *mesh)
{
    unsigned slot = geo_cache_slot(va, bytes, groups, GEO_TOPO_SLOTS - 1u), victim = slot;
    pthread_mutex_lock(&geo_topo_lock);
    for (unsigned i = 0; i < 4; i++) {
        unsigned k = (slot + i) & (GEO_TOPO_SLOTS - 1u);
        struct geo_topo_entry *e = &geo_topo[k];
        if (e->raw && e->va == va && e->bytes == bytes && e->groups == groups && !memcmp(e->raw, raw, bytes)) {
            uint32_t *indices = malloc((size_t)e->index_count * 4u);
            if (indices) {
                memcpy(indices, e->indices, (size_t)e->index_count * 4u);
                mesh->indices = indices;
                mesh->index_count = e->index_count;
                mesh->vertex_count = e->vertex_count;
                e->stamp = ++geo_topo_clock;
                pthread_mutex_unlock(&geo_topo_lock);
                return true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&geo_topo_lock);
    if (!rage_debug_topology(raw, bytes, groups, mesh))
        return false;
    size_t ib = (size_t)mesh->index_count * 4u, cost = bytes + ib;
    if (cost > GEO_TOPO_BUDGET)
        return true;
    unsigned char *copy = malloc(bytes);
    uint32_t *indices = malloc(ib);
    if (!copy || !indices) {
        free(copy);
        free(indices);
        return true;
    }
    memcpy(copy, raw, bytes);
    memcpy(indices, mesh->indices, ib);
    pthread_mutex_lock(&geo_topo_lock);
    for (unsigned i = 0; i < 4; i++) {
        unsigned k = (slot + i) & (GEO_TOPO_SLOTS - 1u);
        if (!geo_topo[k].raw || geo_topo[k].stamp < geo_topo[victim].stamp)
            victim = k;
        if (!geo_topo[k].raw)
            break;
    }
    geo_topo_drop(&geo_topo[victim]);
    while (cost > GEO_TOPO_BUDGET - geo_topo_bytes) {
        unsigned oldest = GEO_TOPO_SLOTS;
        for (unsigned i = 0; i < GEO_TOPO_SLOTS; i++)
            if (geo_topo[i].raw &&
                (oldest == GEO_TOPO_SLOTS || geo_topo[i].stamp < geo_topo[oldest].stamp))
                oldest = i;
        if (oldest == GEO_TOPO_SLOTS)
            break;
        geo_topo_drop(&geo_topo[oldest]);
    }
    geo_topo[victim] = (struct geo_topo_entry){va, ++geo_topo_clock, bytes, groups, mesh->vertex_count, mesh->index_count, copy, indices};
    geo_topo_bytes += cost;
    pthread_mutex_unlock(&geo_topo_lock);
    return true;
}
/* Content-validated reusable Vulkan buffers. Cache references and segment
 * references are separate; eviction never overwrites an in-flight slice. */
#define GEO_GPU_SLOTS 4096u
#define GEO_GPU_BUDGET (64u * 1024u * 1024u)
#define GEO_GPU_HOST_BUDGET (32u * 1024u * 1024u)
struct geo_gpu_entry {
    uint64_t key, stamp;
    unsigned kind;
    size_t bytes;
    unsigned char *copy;
    struct upload_page *page;
    size_t offset;
};
static struct geo_gpu_entry geo_gpu[GEO_GPU_SLOTS];
static pthread_mutex_t geo_gpu_lock = PTHREAD_MUTEX_INITIALIZER;
static struct upload_page *geo_gpu_arena;
static size_t geo_gpu_bytes, geo_gpu_host_bytes;
static uint64_t geo_gpu_clock;
static void geo_gpu_ref(struct upload_page *p)
{
    if (!p->geometry_cache_refs++)
        geo_gpu_bytes += p->size;
    upload_retain(p);
}
static void geo_gpu_unref(struct upload_page *p)
{
    if (!--p->geometry_cache_refs)
        geo_gpu_bytes -= p->size;
    upload_put(p);
}
static void geo_gpu_drop(struct geo_gpu_entry *e)
{
    if (!e->page)
        return;
    geo_gpu_host_bytes -= e->bytes;
    free(e->copy);
    geo_gpu_unref(e->page);
    memset(e, 0, sizeof(*e));
}
static bool geo_gpu_evict(void)
{
    unsigned oldest = GEO_GPU_SLOTS;
    for (unsigned i = 0; i < GEO_GPU_SLOTS; i++)
        if (geo_gpu[i].page &&
            (oldest == GEO_GPU_SLOTS || geo_gpu[i].stamp < geo_gpu[oldest].stamp))
            oldest = i;
    if (oldest == GEO_GPU_SLOTS)
        return false;
    geo_gpu_drop(&geo_gpu[oldest]);
    return true;
}
static struct vulkan_upload_slice geo_cached_upload(struct vulkan_command_segment *segment,
                                                    uint64_t key, unsigned kind, const void *data, size_t bytes)
{
    struct vulkan_upload_slice result = {0};
    if (!segment || segment->closed || !bytes || bytes > MAX_IMAGE_BYTES ||
        bytes > vulkan.physical_properties.limits.maxStorageBufferRange)
        return result;
    size_t a = vulkan.physical_properties.limits.minStorageBufferOffsetAlignment;
    if (a < 512)
        a = 512;
    size_t aligned = (bytes + a - 1) & ~(a - 1);
    unsigned slot = geo_cache_slot(key, bytes, kind, GEO_GPU_SLOTS - 1u), victim = slot;
    pthread_mutex_lock(&geo_gpu_lock);
    for (unsigned i = 0; i < 8; i++) {
        unsigned k = (slot + i) & (GEO_GPU_SLOTS - 1u);
        struct geo_gpu_entry *e = &geo_gpu[k];
        if (e->page && e->key == key && e->kind == kind && e->bytes == bytes && !memcmp(e->copy, data, bytes)) {
            upload_retain(e->page);
            if (skin_hold_page(segment, e->page)) {
                result = (struct vulkan_upload_slice){(uintptr_t)(e->page->cpu + e->offset), (uint32_t)bytes, e->page->cpu + e->offset};
                e->stamp = ++geo_gpu_clock;
            }
            goto done;
        }
        if (!e->page || (geo_gpu[victim].page && e->stamp < geo_gpu[victim].stamp))
            victim = k;
    }
    if (bytes > GEO_GPU_HOST_BUDGET || aligned > GEO_GPU_BUDGET)
        goto done;
    geo_gpu_drop(&geo_gpu[victim]);
    while (bytes > GEO_GPU_HOST_BUDGET - geo_gpu_host_bytes)
        if (!geo_gpu_evict())
            goto done;
    if (!geo_gpu_arena || aligned > geo_gpu_arena->size - geo_gpu_arena->used) {
        if (geo_gpu_arena) {
            geo_gpu_unref(geo_gpu_arena);
            geo_gpu_arena = NULL;
        }
        size_t page_bytes = aligned > UPLOAD_CHUNK ? aligned : UPLOAD_CHUNK;
        while (page_bytes > GEO_GPU_BUDGET - geo_gpu_bytes)
            if (!geo_gpu_evict())
                goto done;
        struct upload_page *p = upload_new_kind(page_bytes, true);
        if (!p)
            goto done;
        geo_gpu_ref(p);
        upload_put(p);
        geo_gpu_arena = p;
    }
    unsigned char *copy = malloc(bytes);
    if (!copy)
        goto done;
    memcpy(copy, data, bytes);
    struct upload_page *p = geo_gpu_arena;
    size_t off = p->used;
    memcpy(p->cpu + off, data, bytes);
    memset(p->cpu + off + bytes, 0, aligned - bytes);
    p->used += aligned;
    geo_gpu_ref(p);
    geo_gpu[victim] = (struct geo_gpu_entry){key, ++geo_gpu_clock, kind, bytes, copy, p, off};
    geo_gpu_host_bytes += bytes;
    upload_retain(p);
    if (skin_hold_page(segment, p))
        result = (struct vulkan_upload_slice){(uintptr_t)(p->cpu + off), (uint32_t)bytes, p->cpu + off};
done:
    pthread_mutex_unlock(&geo_gpu_lock);
    /* A cache allocation failure is not a new rendering path: use the same
     * transient allocation the preview used before this optimization. */
    if (!result.va) {
        result = command_segment_upload(segment, bytes);
        if (result.va)
            memcpy(result.cpu, data, bytes);
    }
    return result;
}
/* Entries are content-keyed rather than tied to a device address-space.
 * Drop the shared cache on guest-device teardown; in-flight segment refs
 * still own their native pages. */
static void geo_clear_cache(void)
{
    pthread_mutex_lock(&geo_topo_lock);
    for (unsigned i = 0; i < GEO_TOPO_SLOTS; i++)
        geo_topo_drop(&geo_topo[i]);
    pthread_mutex_unlock(&geo_topo_lock);
    pthread_mutex_lock(&geo_gpu_lock);
    for (unsigned i = 0; i < GEO_GPU_SLOTS; i++)
        geo_gpu_drop(&geo_gpu[i]);
    if (geo_gpu_arena) {
        geo_gpu_unref(geo_gpu_arena);
        geo_gpu_arena = NULL;
    }
    pthread_mutex_unlock(&geo_gpu_lock);
}
static void command_list_record_debug_mesh(struct xbox_command_list *list,
                                           uint32_t x, uint32_t y, uint32_t z, bool indirect)
{
    unsigned mode = geometry_debug_mode();
    const struct discovery_graphics_state *g = &list->graphics;
    if (!mode || mode > 5)
        return;
    enum hud_filter_kind filter = HUD_F_COUNT;
    const struct discovery_viewport *viewport = &g->viewports[0];
    if ((!indirect && (!x || x > RAGE_DEBUG_MAX_MESHLETS)) || y != 1 || z != 1)
        filter = HUD_F_GROUPS;
    else if (list->closed || list->desc.type != 0)
        filter = HUD_F_STATE;
    else if (g->render_target_count != 6 || !g->depth_target)
        filter = HUD_F_PASS;
    else if (!g->viewport_count || viewport->width != (float)GEOMETRY_WIDTH ||
             viewport->height != (float)GEOMETRY_HEIGHT || viewport->x != 0 || viewport->y != 0)
        filter = HUD_F_VIEW;
    else if (g->graphics[1].kind != DISCOVERY_ROOT_TABLE ||
             g->graphics[3].kind != DISCOVERY_ROOT_SRV || !g->graphics[3].address)
        filter = HUD_F_ROOT;
    if (filter != HUD_F_COUNT) {
        atomic_fetch_add_explicit(&hud_filters[filter], 1, memory_order_relaxed);
        return;
    }
    atomic_fetch_add_explicit(&hud_candidates, 1, memory_order_relaxed);
    struct xbox_device *dev = (void *)list->base.parent;
    struct rage_debug_mesh mesh = {0};
    float model[16], camera[120];
    uint64_t model_va = 0, topology_va = 0;
    struct skin_action *skin_consumer = NULL;
    float *instance_models = NULL;
    unsigned instance_count = 1;
    unsigned char *topology = NULL, *raw = NULL, *raw_storage = NULL;
    uint32_t *line_indices = NULL;
    enum hud_reject_kind reason = HUD_R_LAYOUT;
    bool bindings = false;
    uint64_t table = g->graphics[1].address, vertex = g->graphics[3].address;

    unsigned slots = geometry_debug_table_slots(list, table);
    struct geometry_debug_binding d[GEOMETRY_DEBUG_SCAN_SLOTS] = {0};
    bool valid[GEOMETRY_DEBUG_SCAN_SLOTS] = {0};
    geometry_debug_read_table(dev, table, slots, d, valid);
    /* Preserve the already working compact direct layout as a fast path. */
    for (unsigned j = 1; !indirect && j <= 2; ++j) {
        struct geometry_debug_binding t, params, model_desc, camera_desc;
        /* The compact direct path historically reads these four slots even
         * when the relaxed scan bound is smaller. Preserve that behavior. */
        bool direct_ok = true;
        for (unsigned k = j; k <= j + 3; k++)
            if (!valid[k])
                valid[k] = geometry_debug_read_binding(dev, table, k, d + k);
        for (unsigned k = j; k <= j + 3; k++)
            if (!valid[k])
                direct_ok = false;
        t = d[j];
        params = d[j + 1];
        model_desc = d[j + 2];
        camera_desc = d[j + 3];
        if (!direct_ok ||
            !t.va || t.bytes < 12 || t.bytes > RAGE_DEBUG_MAX_TOPOLOGY ||
            t.encoding != 0x31016facu || params.encoding != 0x31016facu ||
            params.bytes != 288 || !params.va || model_desc.encoding != 0x31016facu ||
            model_desc.bytes != 128 || !model_desc.va ||
            camera_desc.encoding != 0x0002403cu || camera_desc.bytes != 480 || !camera_desc.va)
            continue;
        uint32_t header[3];
        if (!native_guest_read(dev, t.va, header, sizeof(header)) ||
            !(header[0] & 0x80000000u) || (header[0] & 0x7fffu) != x)
            continue;
        const struct native_read_range matrices[] = {{model_desc.va, model, sizeof(model)}, {camera_desc.va, camera, sizeof(camera)}};
        if (!native_guest_gather(dev, matrices, 2) ||
            !geometry_debug_matrices_valid(model, camera))
            continue;
        float dimensions[2];
        if (params.va > UINT64_MAX - 0x44 ||
            !native_guest_read(dev, params.va + 0x44, dimensions, sizeof(dimensions)) ||
            dimensions[0] != viewport->width || dimensions[1] != viewport->height)
            continue;
        topology = malloc(t.bytes);
        if (!topology) {
            reason = HUD_R_TOPOLOGY_ALLOC;
            goto out;
        }
        if (!native_guest_read(dev, t.va, topology, t.bytes) ||
            !geo_topology(t.va, topology, t.bytes, x, &mesh)) {
            free(topology);
            topology = NULL;
            continue;
        }
        model_va = model_desc.va;
        topology_va = t.va;
        bindings = true;
        break;
    }
    /* Prefer the existing strict scanner to preserve working matches. Only
     * retry rejected submissions with the bounded relaxed layout rules. */
    if (!bindings) {
        for (unsigned relaxed = 0; relaxed < 2 && !bindings; ++relaxed) {
            for (unsigned j = 0; j + 1 < slots && !bindings; ++j) {
                const struct geometry_debug_binding *t = &d[j];
                if (t->encoding != 0x31016facu || !t->va || t->bytes < 12 ||
                    t->bytes > RAGE_DEBUG_MAX_TOPOLOGY)
                    continue;
                unsigned p = j + 1, c = slots;
                if (relaxed) {
                    if (!geometry_debug_relaxed_layout(d, slots, j, &p, &c))
                        continue;
                } else {
                    for (; p < slots && d[p].encoding == 0x01016facu; ++p) {
                    }
                    if (p >= slots || d[p].encoding != 0x31016facu || d[p].bytes != 288)
                        continue;
                }
                const struct geometry_debug_binding *params = p < slots ? &d[p] : NULL;
                if (params && (!params->va || params->va > UINT64_MAX - 0x44))
                    continue;
                if (reason < HUD_R_TOPOLOGY_HEADER)
                    reason = HUD_R_TOPOLOGY_HEADER;
                uint32_t header[3];
                if (!native_guest_read(dev, t->va, header, sizeof(header)))
                    continue;
                uint32_t groups = header[0] & 0x7fffu;
                if (!(header[0] & 0x80000000u) || !groups || groups > RAGE_DEBUG_MAX_MESHLETS ||
                    (!indirect && groups != x) || !header[1] || !header[2] ||
                    header[1] > groups * 128u || header[2] > groups * 128u ||
                    12u + 16u * groups + 4u * header[1] + 2u * header[2] > t->bytes)
                    continue;
                if (reason < HUD_R_PARAMS)
                    reason = HUD_R_PARAMS;
                float dimensions[2];
                if (params &&
                    (!native_guest_read(dev, params->va + 0x44, dimensions, sizeof(dimensions)) ||
                     dimensions[0] != viewport->width || dimensions[1] != viewport->height))
                    continue;
                if (reason < HUD_R_MODEL)
                    reason = HUD_R_MODEL;
                const struct geometry_debug_binding *instances =
                    geometry_debug_instance_binding(d, j);
                static const float identity[16] = {
                    1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                /* Locate the first camera CBV following parameters. Stop at a
                 * plausible next table's metadata/parameters instead of borrowing
                 * unrelated transforms from later descriptor records. */
                unsigned first_model = params ? p + 1 : j + 1;
                bool model_candidate = false;
                if (!relaxed) {
                    c = first_model;
                    for (; c < slots; ++c) {
                        if (d[c].encoding == 0x0002403cu && d[c].bytes == 480)
                            break;
                        if (d[c].encoding == 0x31016facu) {
                            if (d[c].bytes != 128) {
                                c = slots;
                                break;
                            }
                            if (d[c].va)
                                model_candidate = true;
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
                uint64_t candidate_va = 0;
                /* Preserve the selected model transform; skin metadata is
                 * resolved separately against exact submitted producer keys. */
                for (unsigned k = c; k > first_model;) {
                    --k;
                    if (d[k].encoding == 0x31016facu && d[k].bytes == 128 && d[k].va &&
                        native_guest_read(dev, d[k].va, model, sizeof(model)) &&
                        geometry_debug_matrices_valid(model, camera)) {
                        matrices = true;
                        candidate_va = d[k].va;
                        break;
                    }
                }
                float *candidate_models = NULL;
                if (instances) {
                    bool offset_only = !matrices;
                    if (matrices) {
                        offset_only = true;
                        for (unsigned i = 0; i < 12; ++i)
                            if (fabsf(model[i] - identity[i]) > 0.001f)
                                offset_only = false;
                        for (unsigned i = 0; i < 3; ++i)
                            if (!isfinite(camera[48 + i]) ||
                                fabsf(model[12 + i] - camera[48 + i]) > 0.05f)
                                offset_only = false;
                    }
                    if (offset_only)
                        candidate_models = geometry_debug_instance_models(dev, instances, camera);
                }
                if (!matrices && !candidate_models)
                    continue;
                if (reason < HUD_R_TOPOLOGY_DATA)
                    reason = HUD_R_TOPOLOGY_DATA;
                topology = malloc(t->bytes);
                if (!topology) {
                    free(candidate_models);
                    reason = HUD_R_TOPOLOGY_ALLOC;
                    goto out;
                }
                if (!native_guest_read(dev, t->va, topology, t->bytes) ||
                    !geo_topology(t->va, topology, t->bytes, groups, &mesh)) {
                    free(topology);
                    free(candidate_models);
                    topology = NULL;
                    continue;
                }
                instance_models = candidate_models;
                if (candidate_models)
                    instance_count = instances->count;
                if (matrices && !candidate_models)
                    model_va = candidate_va;
                x = groups;
                topology_va = t->va;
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
    unsigned format = rage_debug_u32(vertex_header) & 0x3ffu;
    atomic_fetch_add_explicit(&hud_formats[format], 1, memory_order_relaxed);
    if (format != 0x42u && format != 0x63u) {
        atomic_fetch_add_explicit(&hud_bad_formats[format], 1, memory_order_relaxed);
        reason = HUD_R_FORMAT;
        goto out;
    }
    size_t header_size = 96;
    if (format == 0x42u) {
        if (!native_guest_read(dev, vertex, vertex_header, sizeof(vertex_header)))
            goto out;
        header_size = sizeof(vertex_header);
    }
    reason = HUD_R_POSITION_LAYOUT;
    if (!rage_debug_position_layout(vertex_header, header_size, mesh.vertex_count, &pos) ||
        vertex > UINT64_MAX - pos.offset) {
        if (format == 0x42u && header_size == 128 && rage_debug_u32(vertex_header + 0x6c) > 2u)
            reason = HUD_R_AXIS;
        goto out;
    }
    size_t raw_bytes = (size_t)mesh.vertex_count * pos.stride;
    reason = HUD_R_POSITION_DECODE;
    raw_storage = malloc(raw_bytes + 32u);
    if (!raw_storage)
        goto out;
    raw = raw_storage + 32u;
    reason = HUD_R_POSITION_READ;
    if (!native_guest_read(dev, vertex + pos.offset, raw, raw_bytes))
        goto out;

    /* Read guest memory into normal host memory, as in the working renderer.
     * Do not pass Vulkan mapped memory to process_vm_readv. */
    pos.permutation_config = geometry_axis_config();
    unsigned permutation = 0u | (1u << 2) | (2u << 4);
    if (pos.format == 0x42u) {
        const unsigned char *p = rage_debug_axis_permutation(pos.axis, pos.permutation_config);
        if (!p) {
            reason = HUD_R_AXIS;
            goto out;
        }
        permutation = p[0] | ((unsigned)p[1] << 2) | ((unsigned)p[2] << 4);
    }
    /* Optional diagnostic switch; default is GPU decoding. Both paths use
     * the same native instancing and descriptor scanner. */
    const char *cpu_decode = getenv("LOADER_GEOMETRY_CPU_DECODE");
    bool packed = pos.format == 0x42u && !(cpu_decode && cpu_decode[0] == '1');
    const void *vertex_data = raw;
    unsigned vertex_stride = pos.stride;
    if (!packed) {
        reason = HUD_R_POSITION_DECODE;
        if (!rage_debug_positions(raw, raw_bytes, &pos, &mesh))
            goto out;
        rage_debug_remove_degenerate(&mesh);
        vertex_data = mesh.positions;
        vertex_stride = 12;
    } else {
        uint32_t count = 0;
        for (uint32_t i = 0; i < mesh.index_count; i += 3) {
            uint32_t a = mesh.indices[i], b = mesh.indices[i + 1], c = mesh.indices[i + 2];
            if (a == b || a == c || b == c)
                continue;
            mesh.indices[count++] = a;
            mesh.indices[count++] = b;
            mesh.indices[count++] = c;
        }
        mesh.index_count = count;
    }
    reason = HUD_R_DEGENERATE;
    if (!mesh.index_count)
        goto out;

    /* Preserve the original shader ABI for the first instance:
     * model0 at 0, VP at 64; extend with bias/scale at 128/144,
     * and additional model matrices at 160 + (instance-1)*64.
     * The legacy float3 path can use exactly the old first 128 bytes. */
    struct vulkan_draw_parameters draw = {
        .mode = mode == 5 ? (pos.format == 0x42u ? 24u + pos.axis : 27u) : 19u + mode,
        .blend = 2,
        .topology = mode == 2 ? 2 : 4,
        .stride = vertex_stride,
        .indexed = true,
        .index_format = 42,
        .instances = instance_count,
        .position_offset = permutation,
        .count = mode == 2 ? mesh.index_count * 2u : mesh.index_count,
        .cb_bytes = 160u + 64u * (instance_count - 1u),
        .viewport = {0, 0, (float)GEOMETRY_WIDTH, (float)GEOMETRY_HEIGHT, 0, 1},
        .scissor = {0, 0, GEOMETRY_WIDTH, GEOMETRY_HEIGHT}};
    reason = HUD_R_TARGET;
    if (!geometry_debug_targets(&draw.target, &draw.depth))
        goto out;
    reason = HUD_R_UPLOAD;
    struct vulkan_command_segment *segment = command_list_get_vulkan_segment(list);
    if (segment && segment->scene_target)
        segment = command_list_get_vulkan_segment_impl(list, true);
    if (!segment)
        goto out;
    size_t vertex_bytes = (size_t)mesh.vertex_count * vertex_stride;
    /* The packed stream is self-contained: 32-byte header, then 8-byte
     * vertices. Keep decode metadata out of the matrix SSBO and push
     * constants; the float3 path retains its original layout. */
    size_t packed_header_bytes = packed ? 32u : 0u;
    bool weighted = skin_enabled() && skin_weighted_mesh(vertex_header);
    if (weighted) {
        skin_consumer = skin_mesh_consumer(list, segment, vertex, model_va, d, valid, slots,
                                           mesh.vertex_count, &draw);
        if (!skin_consumer)
            goto out;
    } else {
        const void *payload = vertex_data;
        if (packed) {
            const uint32_t magic = 0x52414745u;
            memcpy(raw_storage, pos.bias, 12);
            memcpy(raw_storage + 12, &permutation, 4);
            memcpy(raw_storage + 16, pos.scale, 12);
            memcpy(raw_storage + 28, &magic, 4);
            payload = raw_storage;
        }
        draw.vb = geo_cached_upload(segment, vertex, packed ? 1u : 2u, payload, packed_header_bytes + vertex_bytes);
    }
    const uint32_t *index_payload = mesh.indices;
    if (mode == 2) {
        line_indices = malloc((size_t)draw.count * 4u);
        if (!line_indices)
            goto out;
        uint32_t *dst = line_indices;
        for (uint32_t i = 0; i < mesh.index_count; i += 3) {
            uint32_t a = mesh.indices[i], b = mesh.indices[i + 1], c = mesh.indices[i + 2];
            *dst++ = a;
            *dst++ = b;
            *dst++ = b;
            *dst++ = c;
            *dst++ = c;
            *dst++ = a;
        }
        index_payload = line_indices;
    }
    draw.ib = geo_cached_upload(segment, topology_va, mode == 2 ? 4u : 3u, index_payload, (size_t)draw.count * 4u);
    draw.constants = command_segment_upload(segment, draw.cb_bytes);
    if (!draw.vb.va || !draw.ib.va || !draw.constants.va)
        goto out;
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
    if (!vulkan_record_draw(segment, &draw))
        goto out;
    if (skin_consumer) {
        skin_append_action(segment, skin_consumer);
        skin_consumer = NULL;
    }
    if (!weighted) {
        ++segment->debug_mesh_draws;
        segment->debug_mesh_triangles += (uint64_t)(mesh.index_count / 3u) * instance_count;
    }
    if (indirect)
        atomic_fetch_add_explicit(&hud_indirect_recorded, 1, memory_order_relaxed);
    reason = HUD_R_COUNT;
    static atomic_uint recorded;
    unsigned n = atomic_fetch_add_explicit(&recorded, 1, memory_order_relaxed) + 1;
    if (n <= 12 || !(n & (n - 1)))
        log_dbg("[geometry] draw=%u meshlets=%u vertices=%u triangles=%u format=%#x axis=%u mode=%u",
                n, x, mesh.vertex_count, mesh.index_count / 3, pos.format, pos.axis, mode);
out:
    if (reason != HUD_R_COUNT)
        geometry_debug_skip(reason);
    free(skin_consumer);
    free(topology);
    free(raw_storage);
    free(line_indices);
    free(instance_models);
    rage_debug_mesh_free(&mesh);
}

static struct xbox_device *host_create_device(void)
{
    if (!vulkan_initialize())
        return NULL;
    struct xbox_device *device =
        (struct xbox_device *)com_create(sizeof(*device), "Device", device_iid, NULL, false);
    if (device == NULL)
        return NULL;

    if (pthread_mutex_init(&device->resource_lock, NULL) != 0) {
        com_release(&device->base);
        return NULL;
    }

    if (pthread_mutex_init(&device->frame_lock, NULL) != 0) {
        pthread_mutex_destroy(&device->resource_lock);
        com_release(&device->base);
        return NULL;
    }

    device->vulkan = &vulkan;
    device->base.destroy = device_destroy;
    atomic_init(&device->debug_flags, 0);
    COM_METHOD(&device->base, 7, device_get_node_count);
    COM_METHOD(&device->base, 10, device_create_graphics_pso_pc);
    COM_METHOD(&device->base, 11, device_create_compute_pso_pc);
    COM_METHOD(&device->base, 12, device_create_command_list_pc);
    COM_METHOD(&device->base, 17, device_create_cbv);
    COM_METHOD(&device->base, 22, device_create_sampler_pc);
    COM_METHOD(&device->base, 23, device_copy_descriptors);
    COM_METHOD(&device->base, 29, device_create_placed_resource_pc);
    COM_METHOD(&device->base, 38, device_get_copyable_footprints);
    COM_METHOD(&device->base, 44, device_create_placed_resource_x);
    COM_METHOD(&device->base, 52, device_set_debug_flags_x);
    COM_METHOD(&device->base, 56, device_serialize_pso_x);
    COM_METHOD(&device->base, 60, device_create_graphics_pso_x);
    COM_METHOD(&device->base, 62, device_create_compute_pso_x);
    COM_METHOD(&device->base, 66, device_serialize_pso_x);
    COM_METHOD(&device->base, 71, device_create_raw_uav_x);
    COM_METHOD(&device->base, 75, device_unregister_page_pool_x);
    COM_METHOD(&device->base, 76, device_create_committed_resource_76);
    COM_METHOD(&device->base, 81, device_get_frame_statistics_x);
    COM_METHOD(&device->base, 8, device_create_command_queue);
    COM_METHOD(&device->base, 9, device_create_command_allocator);
    COM_METHOD(&device->base, 14, device_create_descriptor_heap);
    COM_METHOD(&device->base, 15, device_get_descriptor_handle_increment_size);
    COM_METHOD(&device->base, 16, device_create_root_signature);
    COM_METHOD(&device->base, 18, device_create_shader_resource_view);
    COM_METHOD(&device->base, 19, device_create_unordered_access_view);
    COM_METHOD(&device->base, 20, device_create_render_target_view);
    COM_METHOD(&device->base, 21, device_create_depth_stencil_view);
    COM_METHOD(&device->base, 24, device_copy_descriptors_simple);
    COM_METHOD(&device->base, 25, device_get_resource_allocation_info);
    COM_METHOD(&device->base, 26, device_get_custom_heap_properties);
    COM_METHOD(&device->base, 27, device_create_committed_resource);
    COM_METHOD(&device->base, 36, device_create_fence);
    COM_METHOD(&device->base, 39, device_create_query_heap);
    COM_METHOD(&device->base, 41, device_create_command_signature);
    COM_METHOD(&device->base, 48, device_create_command_queue_x);
    COM_METHOD(&device->base, 55, device_create_derived_pipeline_state_x);
    COM_METHOD(&device->base, 57, device_deserialize_graphics_pipeline_state_x);
    COM_METHOD(&device->base, 61, device_create_sampler_x);
    COM_METHOD(&device->base, 67, device_deserialize_compute_pipeline_state_x);
    COM_METHOD(&device->base, 70, device_create_raw_srv_x);
    COM_METHOD(&device->base, 73, device_create_command_list_x);
    COM_METHOD(&device->base, 74, device_register_page_pool_x);
    COM_METHOD(&device->base, 78, device_set_frame_interval_x);
    COM_METHOD(&device->base, 79, device_schedule_frame_event_x);
    COM_METHOD(&device->base, 80, device_wait_frame_event_x);
    COM_METHOD(&device->base, 86, device_create_pipeline_state_x);
    COM_METHOD(&device->base, 108, device_get_resource_allocation_info_2);
    COM_METHOD(&device->base, 127, device_create_committed_resource_x);
    COM_METHOD(&device->base, 133, device_create_placed_resource_x);

    log_info("D3D12 COM mode: %s (all interfaces)", com_permissive() ? "permissive" : "strict");
    com_log_created(&device->base);
    return device;
}

/*
 * This Xbox virtual-memory configuration has no host-side
 * D3D equivalent yet.
 */
static int32_t PE_MS_ABI D3D12ConfigureVirtualMemoryX(void *configuration)
{
    log_dbg("D3D12ConfigureVirtualMemoryX: caller=%p configuration=%p",
            __builtin_return_address(0),
            configuration);

    return S_OK;
}

/*
 * Instrumented discovery device.
 *
 * Currently provides COM object identity, reference counting,
 * and identifiable sentinels for unimplemented virtual methods.
 *
 * Supported graphics calls record Vulkan commands on the host device.
 */
static int32_t PE_MS_ABI D3D12XboxCreateDevice(void *adapter,
                                               const void *parameters,
                                               const uint8_t *iid,
                                               void **out)
{
    log_info("D3D12XboxCreateDevice: caller=%p "
             "adapter=%p parameters=%p iid=%p out=%p",
             __builtin_return_address(0),
             adapter,
             (const void *)parameters,
             (const void *)iid,
             (void *)out);

    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (iid == NULL)
        PATCH_RETURN_WARN(E_NOINTERFACE);

    log_iid("D3D12XboxCreateDevice", iid);

    if (!iid_equal(iid, device_iid) && !iid_equal(iid, device_base_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_device *device = host_create_device();

    if (device == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    *out = device;

    return S_OK;
}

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
static pthread_mutex_t fc_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool fc_active;
static bool fc_started, fc_finished;
static FILE *fc_events, *fc_refs, *fc_blobs, *fc_index;
static struct xbox_command_queue *fc_present_queue;
static unsigned fc_phase;
static uint64_t fc_serial, fc_list_serial, fc_bytes, fc_pending, fc_skips;
static char fc_dir[256];
struct fc_cache_entry {
    uint64_t a, b, c, id;
};
static struct fc_cache_entry *fc_blob_cache, *fc_range_cache, *fc_object_cache;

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
static void fc_descriptor(uint64_t event, const struct xbox_command_list *l,
                          uint64_t handle, const uint32_t w[8], bool follow);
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
static void fc_list_begin(struct xbox_command_list *l)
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
static void fc_draw(struct xbox_command_list *l, const void *caller, const char *kind,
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
static void fc_aux(struct xbox_command_list *l, const char *kind, const void *data, size_t size,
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
static void fc_snapshot_list(struct queue_submission_list *dst, const struct xbox_command_list *src)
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
static void fc_enqueue(struct xbox_command_queue *q, struct queue_job *job)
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
static void fc_worker(struct xbox_command_queue *q, const struct queue_job *job, bool done)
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

static void fc_mapping(struct xbox_command_queue *q, const struct xbox_page_mapping *p, size_t n)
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

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("d3d12_xs.dll",
                     "D3D12ConfigureVirtualMemoryX",
                     D3D12ConfigureVirtualMemoryX,
                     IAT_PATCH_STUB),
    IAT_PATCH_EXPORT(
        "d3d12_xs.dll", "D3D12XboxCreateDevice", D3D12XboxCreateDevice, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("d3d12_xs.dll",
                     "D3D12SerializeVersionedRootSignature",
                     serialize_versioned_root_signature,
                     IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
