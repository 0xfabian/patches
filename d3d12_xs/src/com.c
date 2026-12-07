#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/com.h"
#include "internal/device.h"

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

bool iid_equal(const void *a, const void *b)
{
    return a != NULL && b != NULL && memcmp(a, b, 16) == 0;
}

void log_iid(const char *name, const uint8_t *iid)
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

/* Discovery fallback: opt-in for unknown ABI. Returns integer zero only;
 * no output parameters or floating/aggregate return values are synthesized. */
bool com_permissive(void)
{
    const char *v = getenv("LOADER_D3D12_PERMISSIVE");
    if (!v)
        v = getenv("LOADER_D3D12_LIST_PERMISSIVE");
    return v && strcmp(v, "1") == 0;
}

// clang-format off
#define COM_SLOT_LIST(X) \
    X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) \
    X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) \
    X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) \
    X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31) \
    X(32) X(33) X(34) X(35) X(36) X(37) X(38) X(39) \
    X(40) X(41) X(42) X(43) X(44) X(45) X(46) X(47) \
    X(48) X(49) X(50) X(51) X(52) X(53) X(54) X(55) \
    X(56) X(57) X(58) X(59) X(60) X(61) X(62) X(63) \
    X(64) X(65) X(66) X(67) X(68) X(69) X(70) X(71) \
    X(72) X(73) X(74) X(75) X(76) X(77) X(78) X(79) \
    X(80) X(81) X(82) X(83) X(84) X(85) X(86) X(87) \
    X(88) X(89) X(90) X(91) X(92) X(93) X(94) X(95) \
    X(96) X(97) X(98) X(99) X(100) X(101) X(102) X(103) \
    X(104) X(105) X(106) X(107) X(108) X(109) X(110) X(111) \
    X(112) X(113) X(114) X(115) X(116) X(117) X(118) X(119) \
    X(120) X(121) X(122) X(123) X(124) X(125) X(126) X(127) \
    X(128) X(129) X(130) X(131) X(132) X(133) X(134) X(135) \
    X(136) X(137) X(138) X(139) X(140) X(141) X(142) X(143) \
    X(144) X(145) X(146) X(147) X(148) X(149) X(150) X(151) \
    X(152) X(153) X(154) X(155) X(156) X(157) X(158) X(159) \
    X(160) X(161) X(162) X(163) X(164) X(165) X(166) X(167) \
    X(168) X(169) X(170) X(171) X(172) X(173) X(174) X(175) \
    X(176) X(177) X(178) X(179) X(180) X(181) X(182) X(183) \
    X(184) X(185) X(186) X(187) X(188) X(189) X(190) X(191) \
    X(192) X(193) X(194) X(195) X(196) X(197) X(198) X(199) \
    X(200) X(201) X(202) X(203) X(204) X(205) X(206) X(207) \
    X(208) X(209) X(210) X(211) X(212) X(213) X(214) X(215) \
    X(216) X(217) X(218) X(219) X(220) X(221) X(222) X(223) \
    X(224) X(225) X(226) X(227) X(228) X(229) X(230) X(231) \
    X(232) X(233) X(234) X(235) X(236) X(237) X(238) X(239) \
    X(240) X(241) X(242) X(243) X(244) X(245) X(246) X(247) \
    X(248) X(249) X(250) X(251) X(252) X(253) X(254) X(255) \
    X(256) X(257) X(258) X(259) X(260) X(261) X(262) X(263) \
    X(264) X(265) X(266) X(267) X(268) X(269) X(270) X(271) \
    X(272) X(273) X(274) X(275) X(276) X(277) X(278) X(279) \
    X(280) X(281) X(282) X(283) X(284) X(285) X(286) X(287) \
    X(288) X(289) X(290) X(291) X(292) X(293) X(294) X(295) \
    X(296) X(297) X(298) X(299) X(300) X(301) X(302) X(303) \
    X(304) X(305) X(306) X(307) X(308) X(309) X(310) X(311) \
    X(312) X(313) X(314) X(315) X(316) X(317) X(318) X(319) \
    X(320) X(321) X(322) X(323) X(324) X(325) X(326) X(327) \
    X(328) X(329) X(330) X(331) X(332) X(333) X(334) X(335) \
    X(336) X(337) X(338) X(339) X(340) X(341) X(342) X(343) \
    X(344) X(345) X(346) X(347) X(348) X(349) X(350) X(351) \
    X(352) X(353) X(354) X(355) X(356) X(357) X(358) X(359) \
    X(360) X(361) X(362) X(363) X(364) X(365) X(366) X(367) \
    X(368) X(369) X(370) X(371) X(372) X(373) X(374) X(375) \
    X(376) X(377) X(378) X(379) X(380) X(381) X(382) X(383) \
    X(384) X(385) X(386) X(387) X(388) X(389) X(390) X(391) \
    X(392) X(393) X(394) X(395) X(396) X(397) X(398) X(399) \
    X(400) X(401) X(402) X(403) X(404) X(405) X(406) X(407) \
    X(408) X(409) X(410) X(411) X(412) X(413) X(414) X(415) \
    X(416) X(417) X(418) X(419) X(420) X(421) X(422) X(423) \
    X(424) X(425) X(426) X(427) X(428) X(429) X(430) X(431) \
    X(432) X(433) X(434) X(435) X(436) X(437) X(438) X(439) \
    X(440) X(441) X(442) X(443) X(444) X(445) X(446) X(447) \
    X(448) X(449) X(450) X(451) X(452) X(453) X(454) X(455) \
    X(456) X(457) X(458) X(459) X(460) X(461) X(462) X(463) \
    X(464) X(465) X(466) X(467) X(468) X(469) X(470) X(471) \
    X(472) X(473) X(474) X(475) X(476) X(477) X(478) X(479) \
    X(480) X(481) X(482) X(483) X(484) X(485) X(486) X(487) \
    X(488) X(489) X(490) X(491) X(492) X(493) X(494) X(495) \
    X(496) X(497) X(498) X(499) X(500) X(501) X(502) X(503) \
    X(504) X(505) X(506) X(507) X(508) X(509) X(510) X(511)
// clang-format on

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

COM_SLOT_LIST(COM_STUB)
#undef COM_STUB

#define COM_SLOT_ADDRESS(n) [n] = (uintptr_t)com_stub_##n,
static const uintptr_t com_stubs[COM_SLOT_COUNT] = {
    COM_SLOT_LIST(COM_SLOT_ADDRESS)};
#undef COM_SLOT_ADDRESS
#undef COM_SLOT_LIST

uintptr_t com_fallback_method(unsigned slot)
{
    return com_stubs[slot];
}

uint32_t PE_MS_ABI com_add_ref(struct com_object *object)
{
    return atomic_fetch_add_explicit(&object->refs, 1, memory_order_relaxed) + 1;
}

uint32_t PE_MS_ABI com_release(struct com_object *object)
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

void com_set_method(struct com_object *object, size_t slot, iat_patch_target method)
{
    if (slot >= COM_SLOT_COUNT || method == NULL)
        PATCH_ABORT();
    object->methods[slot] = (uintptr_t)method;
}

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

struct com_object *com_create_internal(size_t size,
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

struct com_object *com_create(
    size_t size, const char *name, const uint8_t iid[16], struct com_object *parent, bool pageable)
{
    return com_create_internal(size, name, iid, parent, pageable, false);
}

void com_log_created(const struct com_object *object)
{
    log_info("D3D12 %s created: object=%p vtable=%p sentinels=%p stride=%d slots=%d",
             object->name,
             (const void *)object,
             (void *)object->methods,
             object->sentinels,
             SENTINEL_STRIDE,
             COM_SLOT_COUNT);
}
