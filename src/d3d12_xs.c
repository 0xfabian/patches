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
#include "ui_debug_frame.h"

#include <vkd3d.h>
#include <vkd3d_utils.h>

#include <iat_patch.h>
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
    0x8f, 0xc2, 0xfe, 0xc4, 0x66, 0x79, 0x95, 0x4e,
    0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8,
};
static const uint8_t child_iid[16] = {
    0x4b, 0xb9, 0x5d, 0x90, 0x0c, 0xa0, 0x40, 0x41,
    0x9d, 0xf5, 0x2b, 0x64, 0xca, 0x9e, 0xa3, 0x57,
};
static const uint8_t pageable_iid[16] = {
    0xfb, 0x58, 0xee, 0x63, 0x68, 0x12, 0x35, 0x48,
    0x86, 0xda, 0xf0, 0x08, 0xce, 0x62, 0xf0, 0xd6,
};
static const uint8_t device_base_iid[16] = {
    0xf1, 0x19, 0x98, 0x18, 0xb6, 0x1d, 0x57, 0x4b,
    0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7,
};
static const uint8_t device_iid[16] = {
    0x44, 0xc3, 0x05, 0x54, 0x57, 0xd4, 0x4e, 0x44,
    0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39,
};
static const uint8_t queue_iid[16] = {
    0xa6, 0x70, 0xc8, 0x0e, 0x7e, 0x5d, 0x22, 0x4c,
    0x8c, 0xfc, 0x5b, 0xaa, 0xe0, 0x76, 0x16, 0xed,
};
static const uint8_t fence_iid[16] = {
    0xcf, 0x3d, 0x75, 0x0a, 0xd8, 0xc4, 0x91, 0x4b,
    0xad, 0xf6, 0xbe, 0x5a, 0x60, 0xd9, 0x5a, 0x76,
};
static const uint8_t allocator_iid[16] = {
    0xe4, 0xde, 0x02, 0x61, 0x59, 0xaf, 0x09, 0x4b,
    0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24,
};

static bool iid_equal(const void *a, const void *b)
{
    return a != NULL && b != NULL && memcmp(a, b, 16) == 0;
}

static void log_iid(const char *name, const uint8_t *iid)
{
    log_info(
        "%s: IID="
        "%02x%02x%02x%02x-"
        "%02x%02x-%02x%02x-"
        "%02x%02x-"
        "%02x%02x%02x%02x%02x%02x",
        name,
        iid[3], iid[2], iid[1], iid[0],
        iid[5], iid[4],
        iid[7], iid[6],
        iid[8], iid[9],
        iid[10], iid[11], iid[12],
        iid[13], iid[14], iid[15]
    );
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

_Static_assert(offsetof(struct com_object, refs) == 0x600,
               "Host metadata overlaps guest object");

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
};

_Static_assert(offsetof(struct com_object, methods) == 0, "COM vtable offset");
_Static_assert(offsetof(struct xbox_device, base) == 0, "COM base offset");

/* Discovery fallback: opt-in for unknown ABI. Returns integer zero only;
 * no output parameters or floating/aggregate return values are synthesized. */
static bool com_permissive(void)
{
    const char *v = getenv("LOADER_D3D12_PERMISSIVE");
    if (!v) v = getenv("LOADER_D3D12_LIST_PERMISSIVE");
    return v && strcmp(v, "1") == 0;
}

#define COM_STUB(n) \
static uintptr_t PE_MS_ABI com_stub_##n(struct com_object *object) \
{ \
    unsigned count = atomic_fetch_add_explicit(&object->fallback_hits[n], 1, memory_order_relaxed) + 1; \
    if (count <= 4 || (count && !(count & (count - 1)))) \
        log_warn("D3D12 unsupported COM: interface=%s slot=%u offset=0x%x caller=%p object=%p hits=%u; skipped", \
                 object->name, (unsigned)n, (unsigned)(n * SENTINEL_STRIDE), __builtin_return_address(0), (void *)object, count); \
    return 0; \
}
COM_STUB(0) COM_STUB(1) COM_STUB(2) COM_STUB(3) COM_STUB(4) COM_STUB(5) COM_STUB(6) COM_STUB(7)
COM_STUB(8) COM_STUB(9) COM_STUB(10) COM_STUB(11) COM_STUB(12) COM_STUB(13) COM_STUB(14) COM_STUB(15)
COM_STUB(16) COM_STUB(17) COM_STUB(18) COM_STUB(19) COM_STUB(20) COM_STUB(21) COM_STUB(22) COM_STUB(23)
COM_STUB(24) COM_STUB(25) COM_STUB(26) COM_STUB(27) COM_STUB(28) COM_STUB(29) COM_STUB(30) COM_STUB(31)
COM_STUB(32) COM_STUB(33) COM_STUB(34) COM_STUB(35) COM_STUB(36) COM_STUB(37) COM_STUB(38) COM_STUB(39)
COM_STUB(40) COM_STUB(41) COM_STUB(42) COM_STUB(43) COM_STUB(44) COM_STUB(45) COM_STUB(46) COM_STUB(47)
COM_STUB(48) COM_STUB(49) COM_STUB(50) COM_STUB(51) COM_STUB(52) COM_STUB(53) COM_STUB(54) COM_STUB(55)
COM_STUB(56) COM_STUB(57) COM_STUB(58) COM_STUB(59) COM_STUB(60) COM_STUB(61) COM_STUB(62) COM_STUB(63)
COM_STUB(64) COM_STUB(65) COM_STUB(66) COM_STUB(67) COM_STUB(68) COM_STUB(69) COM_STUB(70) COM_STUB(71)
COM_STUB(72) COM_STUB(73) COM_STUB(74) COM_STUB(75) COM_STUB(76) COM_STUB(77) COM_STUB(78) COM_STUB(79)
COM_STUB(80) COM_STUB(81) COM_STUB(82) COM_STUB(83) COM_STUB(84) COM_STUB(85) COM_STUB(86) COM_STUB(87)
COM_STUB(88) COM_STUB(89) COM_STUB(90) COM_STUB(91) COM_STUB(92) COM_STUB(93) COM_STUB(94) COM_STUB(95)
COM_STUB(96) COM_STUB(97) COM_STUB(98) COM_STUB(99) COM_STUB(100) COM_STUB(101) COM_STUB(102) COM_STUB(103)
COM_STUB(104) COM_STUB(105) COM_STUB(106) COM_STUB(107) COM_STUB(108) COM_STUB(109) COM_STUB(110) COM_STUB(111)
COM_STUB(112) COM_STUB(113) COM_STUB(114) COM_STUB(115) COM_STUB(116) COM_STUB(117) COM_STUB(118) COM_STUB(119)
COM_STUB(120) COM_STUB(121) COM_STUB(122) COM_STUB(123) COM_STUB(124) COM_STUB(125) COM_STUB(126) COM_STUB(127)
COM_STUB(128) COM_STUB(129) COM_STUB(130) COM_STUB(131) COM_STUB(132) COM_STUB(133) COM_STUB(134) COM_STUB(135)
COM_STUB(136) COM_STUB(137) COM_STUB(138) COM_STUB(139) COM_STUB(140) COM_STUB(141) COM_STUB(142) COM_STUB(143)
COM_STUB(144) COM_STUB(145) COM_STUB(146) COM_STUB(147) COM_STUB(148) COM_STUB(149) COM_STUB(150) COM_STUB(151)
COM_STUB(152) COM_STUB(153) COM_STUB(154) COM_STUB(155) COM_STUB(156) COM_STUB(157) COM_STUB(158) COM_STUB(159)
COM_STUB(160) COM_STUB(161) COM_STUB(162) COM_STUB(163) COM_STUB(164) COM_STUB(165) COM_STUB(166) COM_STUB(167)
COM_STUB(168) COM_STUB(169) COM_STUB(170) COM_STUB(171) COM_STUB(172) COM_STUB(173) COM_STUB(174) COM_STUB(175)
COM_STUB(176) COM_STUB(177) COM_STUB(178) COM_STUB(179) COM_STUB(180) COM_STUB(181) COM_STUB(182) COM_STUB(183)
COM_STUB(184) COM_STUB(185) COM_STUB(186) COM_STUB(187) COM_STUB(188) COM_STUB(189) COM_STUB(190) COM_STUB(191)
COM_STUB(192) COM_STUB(193) COM_STUB(194) COM_STUB(195) COM_STUB(196) COM_STUB(197) COM_STUB(198) COM_STUB(199)
COM_STUB(200) COM_STUB(201) COM_STUB(202) COM_STUB(203) COM_STUB(204) COM_STUB(205) COM_STUB(206) COM_STUB(207)
COM_STUB(208) COM_STUB(209) COM_STUB(210) COM_STUB(211) COM_STUB(212) COM_STUB(213) COM_STUB(214) COM_STUB(215)
COM_STUB(216) COM_STUB(217) COM_STUB(218) COM_STUB(219) COM_STUB(220) COM_STUB(221) COM_STUB(222) COM_STUB(223)
COM_STUB(224) COM_STUB(225) COM_STUB(226) COM_STUB(227) COM_STUB(228) COM_STUB(229) COM_STUB(230) COM_STUB(231)
COM_STUB(232) COM_STUB(233) COM_STUB(234) COM_STUB(235) COM_STUB(236) COM_STUB(237) COM_STUB(238) COM_STUB(239)
COM_STUB(240) COM_STUB(241) COM_STUB(242) COM_STUB(243) COM_STUB(244) COM_STUB(245) COM_STUB(246) COM_STUB(247)
COM_STUB(248) COM_STUB(249) COM_STUB(250) COM_STUB(251) COM_STUB(252) COM_STUB(253) COM_STUB(254) COM_STUB(255)
COM_STUB(256) COM_STUB(257) COM_STUB(258) COM_STUB(259) COM_STUB(260) COM_STUB(261) COM_STUB(262) COM_STUB(263)
COM_STUB(264) COM_STUB(265) COM_STUB(266) COM_STUB(267) COM_STUB(268) COM_STUB(269) COM_STUB(270) COM_STUB(271)
COM_STUB(272) COM_STUB(273) COM_STUB(274) COM_STUB(275) COM_STUB(276) COM_STUB(277) COM_STUB(278) COM_STUB(279)
COM_STUB(280) COM_STUB(281) COM_STUB(282) COM_STUB(283) COM_STUB(284) COM_STUB(285) COM_STUB(286) COM_STUB(287)
COM_STUB(288) COM_STUB(289) COM_STUB(290) COM_STUB(291) COM_STUB(292) COM_STUB(293) COM_STUB(294) COM_STUB(295)
COM_STUB(296) COM_STUB(297) COM_STUB(298) COM_STUB(299) COM_STUB(300) COM_STUB(301) COM_STUB(302) COM_STUB(303)
COM_STUB(304) COM_STUB(305) COM_STUB(306) COM_STUB(307) COM_STUB(308) COM_STUB(309) COM_STUB(310) COM_STUB(311)
COM_STUB(312) COM_STUB(313) COM_STUB(314) COM_STUB(315) COM_STUB(316) COM_STUB(317) COM_STUB(318) COM_STUB(319)
COM_STUB(320) COM_STUB(321) COM_STUB(322) COM_STUB(323) COM_STUB(324) COM_STUB(325) COM_STUB(326) COM_STUB(327)
COM_STUB(328) COM_STUB(329) COM_STUB(330) COM_STUB(331) COM_STUB(332) COM_STUB(333) COM_STUB(334) COM_STUB(335)
COM_STUB(336) COM_STUB(337) COM_STUB(338) COM_STUB(339) COM_STUB(340) COM_STUB(341) COM_STUB(342) COM_STUB(343)
COM_STUB(344) COM_STUB(345) COM_STUB(346) COM_STUB(347) COM_STUB(348) COM_STUB(349) COM_STUB(350) COM_STUB(351)
COM_STUB(352) COM_STUB(353) COM_STUB(354) COM_STUB(355) COM_STUB(356) COM_STUB(357) COM_STUB(358) COM_STUB(359)
COM_STUB(360) COM_STUB(361) COM_STUB(362) COM_STUB(363) COM_STUB(364) COM_STUB(365) COM_STUB(366) COM_STUB(367)
COM_STUB(368) COM_STUB(369) COM_STUB(370) COM_STUB(371) COM_STUB(372) COM_STUB(373) COM_STUB(374) COM_STUB(375)
COM_STUB(376) COM_STUB(377) COM_STUB(378) COM_STUB(379) COM_STUB(380) COM_STUB(381) COM_STUB(382) COM_STUB(383)
COM_STUB(384) COM_STUB(385) COM_STUB(386) COM_STUB(387) COM_STUB(388) COM_STUB(389) COM_STUB(390) COM_STUB(391)
COM_STUB(392) COM_STUB(393) COM_STUB(394) COM_STUB(395) COM_STUB(396) COM_STUB(397) COM_STUB(398) COM_STUB(399)
COM_STUB(400) COM_STUB(401) COM_STUB(402) COM_STUB(403) COM_STUB(404) COM_STUB(405) COM_STUB(406) COM_STUB(407)
COM_STUB(408) COM_STUB(409) COM_STUB(410) COM_STUB(411) COM_STUB(412) COM_STUB(413) COM_STUB(414) COM_STUB(415)
COM_STUB(416) COM_STUB(417) COM_STUB(418) COM_STUB(419) COM_STUB(420) COM_STUB(421) COM_STUB(422) COM_STUB(423)
COM_STUB(424) COM_STUB(425) COM_STUB(426) COM_STUB(427) COM_STUB(428) COM_STUB(429) COM_STUB(430) COM_STUB(431)
COM_STUB(432) COM_STUB(433) COM_STUB(434) COM_STUB(435) COM_STUB(436) COM_STUB(437) COM_STUB(438) COM_STUB(439)
COM_STUB(440) COM_STUB(441) COM_STUB(442) COM_STUB(443) COM_STUB(444) COM_STUB(445) COM_STUB(446) COM_STUB(447)
COM_STUB(448) COM_STUB(449) COM_STUB(450) COM_STUB(451) COM_STUB(452) COM_STUB(453) COM_STUB(454) COM_STUB(455)
COM_STUB(456) COM_STUB(457) COM_STUB(458) COM_STUB(459) COM_STUB(460) COM_STUB(461) COM_STUB(462) COM_STUB(463)
COM_STUB(464) COM_STUB(465) COM_STUB(466) COM_STUB(467) COM_STUB(468) COM_STUB(469) COM_STUB(470) COM_STUB(471)
COM_STUB(472) COM_STUB(473) COM_STUB(474) COM_STUB(475) COM_STUB(476) COM_STUB(477) COM_STUB(478) COM_STUB(479)
COM_STUB(480) COM_STUB(481) COM_STUB(482) COM_STUB(483) COM_STUB(484) COM_STUB(485) COM_STUB(486) COM_STUB(487)
COM_STUB(488) COM_STUB(489) COM_STUB(490) COM_STUB(491) COM_STUB(492) COM_STUB(493) COM_STUB(494) COM_STUB(495)
COM_STUB(496) COM_STUB(497) COM_STUB(498) COM_STUB(499) COM_STUB(500) COM_STUB(501) COM_STUB(502) COM_STUB(503)
COM_STUB(504) COM_STUB(505) COM_STUB(506) COM_STUB(507) COM_STUB(508) COM_STUB(509) COM_STUB(510) COM_STUB(511)
#undef COM_STUB
static const uintptr_t com_stubs[COM_SLOT_COUNT] = {
    (uintptr_t)com_stub_0, (uintptr_t)com_stub_1, (uintptr_t)com_stub_2, (uintptr_t)com_stub_3, (uintptr_t)com_stub_4, (uintptr_t)com_stub_5, (uintptr_t)com_stub_6, (uintptr_t)com_stub_7,
    (uintptr_t)com_stub_8, (uintptr_t)com_stub_9, (uintptr_t)com_stub_10, (uintptr_t)com_stub_11, (uintptr_t)com_stub_12, (uintptr_t)com_stub_13, (uintptr_t)com_stub_14, (uintptr_t)com_stub_15,
    (uintptr_t)com_stub_16, (uintptr_t)com_stub_17, (uintptr_t)com_stub_18, (uintptr_t)com_stub_19, (uintptr_t)com_stub_20, (uintptr_t)com_stub_21, (uintptr_t)com_stub_22, (uintptr_t)com_stub_23,
    (uintptr_t)com_stub_24, (uintptr_t)com_stub_25, (uintptr_t)com_stub_26, (uintptr_t)com_stub_27, (uintptr_t)com_stub_28, (uintptr_t)com_stub_29, (uintptr_t)com_stub_30, (uintptr_t)com_stub_31,
    (uintptr_t)com_stub_32, (uintptr_t)com_stub_33, (uintptr_t)com_stub_34, (uintptr_t)com_stub_35, (uintptr_t)com_stub_36, (uintptr_t)com_stub_37, (uintptr_t)com_stub_38, (uintptr_t)com_stub_39,
    (uintptr_t)com_stub_40, (uintptr_t)com_stub_41, (uintptr_t)com_stub_42, (uintptr_t)com_stub_43, (uintptr_t)com_stub_44, (uintptr_t)com_stub_45, (uintptr_t)com_stub_46, (uintptr_t)com_stub_47,
    (uintptr_t)com_stub_48, (uintptr_t)com_stub_49, (uintptr_t)com_stub_50, (uintptr_t)com_stub_51, (uintptr_t)com_stub_52, (uintptr_t)com_stub_53, (uintptr_t)com_stub_54, (uintptr_t)com_stub_55,
    (uintptr_t)com_stub_56, (uintptr_t)com_stub_57, (uintptr_t)com_stub_58, (uintptr_t)com_stub_59, (uintptr_t)com_stub_60, (uintptr_t)com_stub_61, (uintptr_t)com_stub_62, (uintptr_t)com_stub_63,
    (uintptr_t)com_stub_64, (uintptr_t)com_stub_65, (uintptr_t)com_stub_66, (uintptr_t)com_stub_67, (uintptr_t)com_stub_68, (uintptr_t)com_stub_69, (uintptr_t)com_stub_70, (uintptr_t)com_stub_71,
    (uintptr_t)com_stub_72, (uintptr_t)com_stub_73, (uintptr_t)com_stub_74, (uintptr_t)com_stub_75, (uintptr_t)com_stub_76, (uintptr_t)com_stub_77, (uintptr_t)com_stub_78, (uintptr_t)com_stub_79,
    (uintptr_t)com_stub_80, (uintptr_t)com_stub_81, (uintptr_t)com_stub_82, (uintptr_t)com_stub_83, (uintptr_t)com_stub_84, (uintptr_t)com_stub_85, (uintptr_t)com_stub_86, (uintptr_t)com_stub_87,
    (uintptr_t)com_stub_88, (uintptr_t)com_stub_89, (uintptr_t)com_stub_90, (uintptr_t)com_stub_91, (uintptr_t)com_stub_92, (uintptr_t)com_stub_93, (uintptr_t)com_stub_94, (uintptr_t)com_stub_95,
    (uintptr_t)com_stub_96, (uintptr_t)com_stub_97, (uintptr_t)com_stub_98, (uintptr_t)com_stub_99, (uintptr_t)com_stub_100, (uintptr_t)com_stub_101, (uintptr_t)com_stub_102, (uintptr_t)com_stub_103,
    (uintptr_t)com_stub_104, (uintptr_t)com_stub_105, (uintptr_t)com_stub_106, (uintptr_t)com_stub_107, (uintptr_t)com_stub_108, (uintptr_t)com_stub_109, (uintptr_t)com_stub_110, (uintptr_t)com_stub_111,
    (uintptr_t)com_stub_112, (uintptr_t)com_stub_113, (uintptr_t)com_stub_114, (uintptr_t)com_stub_115, (uintptr_t)com_stub_116, (uintptr_t)com_stub_117, (uintptr_t)com_stub_118, (uintptr_t)com_stub_119,
    (uintptr_t)com_stub_120, (uintptr_t)com_stub_121, (uintptr_t)com_stub_122, (uintptr_t)com_stub_123, (uintptr_t)com_stub_124, (uintptr_t)com_stub_125, (uintptr_t)com_stub_126, (uintptr_t)com_stub_127,
    (uintptr_t)com_stub_128, (uintptr_t)com_stub_129, (uintptr_t)com_stub_130, (uintptr_t)com_stub_131, (uintptr_t)com_stub_132, (uintptr_t)com_stub_133, (uintptr_t)com_stub_134, (uintptr_t)com_stub_135,
    (uintptr_t)com_stub_136, (uintptr_t)com_stub_137, (uintptr_t)com_stub_138, (uintptr_t)com_stub_139, (uintptr_t)com_stub_140, (uintptr_t)com_stub_141, (uintptr_t)com_stub_142, (uintptr_t)com_stub_143,
    (uintptr_t)com_stub_144, (uintptr_t)com_stub_145, (uintptr_t)com_stub_146, (uintptr_t)com_stub_147, (uintptr_t)com_stub_148, (uintptr_t)com_stub_149, (uintptr_t)com_stub_150, (uintptr_t)com_stub_151,
    (uintptr_t)com_stub_152, (uintptr_t)com_stub_153, (uintptr_t)com_stub_154, (uintptr_t)com_stub_155, (uintptr_t)com_stub_156, (uintptr_t)com_stub_157, (uintptr_t)com_stub_158, (uintptr_t)com_stub_159,
    (uintptr_t)com_stub_160, (uintptr_t)com_stub_161, (uintptr_t)com_stub_162, (uintptr_t)com_stub_163, (uintptr_t)com_stub_164, (uintptr_t)com_stub_165, (uintptr_t)com_stub_166, (uintptr_t)com_stub_167,
    (uintptr_t)com_stub_168, (uintptr_t)com_stub_169, (uintptr_t)com_stub_170, (uintptr_t)com_stub_171, (uintptr_t)com_stub_172, (uintptr_t)com_stub_173, (uintptr_t)com_stub_174, (uintptr_t)com_stub_175,
    (uintptr_t)com_stub_176, (uintptr_t)com_stub_177, (uintptr_t)com_stub_178, (uintptr_t)com_stub_179, (uintptr_t)com_stub_180, (uintptr_t)com_stub_181, (uintptr_t)com_stub_182, (uintptr_t)com_stub_183,
    (uintptr_t)com_stub_184, (uintptr_t)com_stub_185, (uintptr_t)com_stub_186, (uintptr_t)com_stub_187, (uintptr_t)com_stub_188, (uintptr_t)com_stub_189, (uintptr_t)com_stub_190, (uintptr_t)com_stub_191,
    (uintptr_t)com_stub_192, (uintptr_t)com_stub_193, (uintptr_t)com_stub_194, (uintptr_t)com_stub_195, (uintptr_t)com_stub_196, (uintptr_t)com_stub_197, (uintptr_t)com_stub_198, (uintptr_t)com_stub_199,
    (uintptr_t)com_stub_200, (uintptr_t)com_stub_201, (uintptr_t)com_stub_202, (uintptr_t)com_stub_203, (uintptr_t)com_stub_204, (uintptr_t)com_stub_205, (uintptr_t)com_stub_206, (uintptr_t)com_stub_207,
    (uintptr_t)com_stub_208, (uintptr_t)com_stub_209, (uintptr_t)com_stub_210, (uintptr_t)com_stub_211, (uintptr_t)com_stub_212, (uintptr_t)com_stub_213, (uintptr_t)com_stub_214, (uintptr_t)com_stub_215,
    (uintptr_t)com_stub_216, (uintptr_t)com_stub_217, (uintptr_t)com_stub_218, (uintptr_t)com_stub_219, (uintptr_t)com_stub_220, (uintptr_t)com_stub_221, (uintptr_t)com_stub_222, (uintptr_t)com_stub_223,
    (uintptr_t)com_stub_224, (uintptr_t)com_stub_225, (uintptr_t)com_stub_226, (uintptr_t)com_stub_227, (uintptr_t)com_stub_228, (uintptr_t)com_stub_229, (uintptr_t)com_stub_230, (uintptr_t)com_stub_231,
    (uintptr_t)com_stub_232, (uintptr_t)com_stub_233, (uintptr_t)com_stub_234, (uintptr_t)com_stub_235, (uintptr_t)com_stub_236, (uintptr_t)com_stub_237, (uintptr_t)com_stub_238, (uintptr_t)com_stub_239,
    (uintptr_t)com_stub_240, (uintptr_t)com_stub_241, (uintptr_t)com_stub_242, (uintptr_t)com_stub_243, (uintptr_t)com_stub_244, (uintptr_t)com_stub_245, (uintptr_t)com_stub_246, (uintptr_t)com_stub_247,
    (uintptr_t)com_stub_248, (uintptr_t)com_stub_249, (uintptr_t)com_stub_250, (uintptr_t)com_stub_251, (uintptr_t)com_stub_252, (uintptr_t)com_stub_253, (uintptr_t)com_stub_254, (uintptr_t)com_stub_255,
    (uintptr_t)com_stub_256, (uintptr_t)com_stub_257, (uintptr_t)com_stub_258, (uintptr_t)com_stub_259, (uintptr_t)com_stub_260, (uintptr_t)com_stub_261, (uintptr_t)com_stub_262, (uintptr_t)com_stub_263,
    (uintptr_t)com_stub_264, (uintptr_t)com_stub_265, (uintptr_t)com_stub_266, (uintptr_t)com_stub_267, (uintptr_t)com_stub_268, (uintptr_t)com_stub_269, (uintptr_t)com_stub_270, (uintptr_t)com_stub_271,
    (uintptr_t)com_stub_272, (uintptr_t)com_stub_273, (uintptr_t)com_stub_274, (uintptr_t)com_stub_275, (uintptr_t)com_stub_276, (uintptr_t)com_stub_277, (uintptr_t)com_stub_278, (uintptr_t)com_stub_279,
    (uintptr_t)com_stub_280, (uintptr_t)com_stub_281, (uintptr_t)com_stub_282, (uintptr_t)com_stub_283, (uintptr_t)com_stub_284, (uintptr_t)com_stub_285, (uintptr_t)com_stub_286, (uintptr_t)com_stub_287,
    (uintptr_t)com_stub_288, (uintptr_t)com_stub_289, (uintptr_t)com_stub_290, (uintptr_t)com_stub_291, (uintptr_t)com_stub_292, (uintptr_t)com_stub_293, (uintptr_t)com_stub_294, (uintptr_t)com_stub_295,
    (uintptr_t)com_stub_296, (uintptr_t)com_stub_297, (uintptr_t)com_stub_298, (uintptr_t)com_stub_299, (uintptr_t)com_stub_300, (uintptr_t)com_stub_301, (uintptr_t)com_stub_302, (uintptr_t)com_stub_303,
    (uintptr_t)com_stub_304, (uintptr_t)com_stub_305, (uintptr_t)com_stub_306, (uintptr_t)com_stub_307, (uintptr_t)com_stub_308, (uintptr_t)com_stub_309, (uintptr_t)com_stub_310, (uintptr_t)com_stub_311,
    (uintptr_t)com_stub_312, (uintptr_t)com_stub_313, (uintptr_t)com_stub_314, (uintptr_t)com_stub_315, (uintptr_t)com_stub_316, (uintptr_t)com_stub_317, (uintptr_t)com_stub_318, (uintptr_t)com_stub_319,
    (uintptr_t)com_stub_320, (uintptr_t)com_stub_321, (uintptr_t)com_stub_322, (uintptr_t)com_stub_323, (uintptr_t)com_stub_324, (uintptr_t)com_stub_325, (uintptr_t)com_stub_326, (uintptr_t)com_stub_327,
    (uintptr_t)com_stub_328, (uintptr_t)com_stub_329, (uintptr_t)com_stub_330, (uintptr_t)com_stub_331, (uintptr_t)com_stub_332, (uintptr_t)com_stub_333, (uintptr_t)com_stub_334, (uintptr_t)com_stub_335,
    (uintptr_t)com_stub_336, (uintptr_t)com_stub_337, (uintptr_t)com_stub_338, (uintptr_t)com_stub_339, (uintptr_t)com_stub_340, (uintptr_t)com_stub_341, (uintptr_t)com_stub_342, (uintptr_t)com_stub_343,
    (uintptr_t)com_stub_344, (uintptr_t)com_stub_345, (uintptr_t)com_stub_346, (uintptr_t)com_stub_347, (uintptr_t)com_stub_348, (uintptr_t)com_stub_349, (uintptr_t)com_stub_350, (uintptr_t)com_stub_351,
    (uintptr_t)com_stub_352, (uintptr_t)com_stub_353, (uintptr_t)com_stub_354, (uintptr_t)com_stub_355, (uintptr_t)com_stub_356, (uintptr_t)com_stub_357, (uintptr_t)com_stub_358, (uintptr_t)com_stub_359,
    (uintptr_t)com_stub_360, (uintptr_t)com_stub_361, (uintptr_t)com_stub_362, (uintptr_t)com_stub_363, (uintptr_t)com_stub_364, (uintptr_t)com_stub_365, (uintptr_t)com_stub_366, (uintptr_t)com_stub_367,
    (uintptr_t)com_stub_368, (uintptr_t)com_stub_369, (uintptr_t)com_stub_370, (uintptr_t)com_stub_371, (uintptr_t)com_stub_372, (uintptr_t)com_stub_373, (uintptr_t)com_stub_374, (uintptr_t)com_stub_375,
    (uintptr_t)com_stub_376, (uintptr_t)com_stub_377, (uintptr_t)com_stub_378, (uintptr_t)com_stub_379, (uintptr_t)com_stub_380, (uintptr_t)com_stub_381, (uintptr_t)com_stub_382, (uintptr_t)com_stub_383,
    (uintptr_t)com_stub_384, (uintptr_t)com_stub_385, (uintptr_t)com_stub_386, (uintptr_t)com_stub_387, (uintptr_t)com_stub_388, (uintptr_t)com_stub_389, (uintptr_t)com_stub_390, (uintptr_t)com_stub_391,
    (uintptr_t)com_stub_392, (uintptr_t)com_stub_393, (uintptr_t)com_stub_394, (uintptr_t)com_stub_395, (uintptr_t)com_stub_396, (uintptr_t)com_stub_397, (uintptr_t)com_stub_398, (uintptr_t)com_stub_399,
    (uintptr_t)com_stub_400, (uintptr_t)com_stub_401, (uintptr_t)com_stub_402, (uintptr_t)com_stub_403, (uintptr_t)com_stub_404, (uintptr_t)com_stub_405, (uintptr_t)com_stub_406, (uintptr_t)com_stub_407,
    (uintptr_t)com_stub_408, (uintptr_t)com_stub_409, (uintptr_t)com_stub_410, (uintptr_t)com_stub_411, (uintptr_t)com_stub_412, (uintptr_t)com_stub_413, (uintptr_t)com_stub_414, (uintptr_t)com_stub_415,
    (uintptr_t)com_stub_416, (uintptr_t)com_stub_417, (uintptr_t)com_stub_418, (uintptr_t)com_stub_419, (uintptr_t)com_stub_420, (uintptr_t)com_stub_421, (uintptr_t)com_stub_422, (uintptr_t)com_stub_423,
    (uintptr_t)com_stub_424, (uintptr_t)com_stub_425, (uintptr_t)com_stub_426, (uintptr_t)com_stub_427, (uintptr_t)com_stub_428, (uintptr_t)com_stub_429, (uintptr_t)com_stub_430, (uintptr_t)com_stub_431,
    (uintptr_t)com_stub_432, (uintptr_t)com_stub_433, (uintptr_t)com_stub_434, (uintptr_t)com_stub_435, (uintptr_t)com_stub_436, (uintptr_t)com_stub_437, (uintptr_t)com_stub_438, (uintptr_t)com_stub_439,
    (uintptr_t)com_stub_440, (uintptr_t)com_stub_441, (uintptr_t)com_stub_442, (uintptr_t)com_stub_443, (uintptr_t)com_stub_444, (uintptr_t)com_stub_445, (uintptr_t)com_stub_446, (uintptr_t)com_stub_447,
    (uintptr_t)com_stub_448, (uintptr_t)com_stub_449, (uintptr_t)com_stub_450, (uintptr_t)com_stub_451, (uintptr_t)com_stub_452, (uintptr_t)com_stub_453, (uintptr_t)com_stub_454, (uintptr_t)com_stub_455,
    (uintptr_t)com_stub_456, (uintptr_t)com_stub_457, (uintptr_t)com_stub_458, (uintptr_t)com_stub_459, (uintptr_t)com_stub_460, (uintptr_t)com_stub_461, (uintptr_t)com_stub_462, (uintptr_t)com_stub_463,
    (uintptr_t)com_stub_464, (uintptr_t)com_stub_465, (uintptr_t)com_stub_466, (uintptr_t)com_stub_467, (uintptr_t)com_stub_468, (uintptr_t)com_stub_469, (uintptr_t)com_stub_470, (uintptr_t)com_stub_471,
    (uintptr_t)com_stub_472, (uintptr_t)com_stub_473, (uintptr_t)com_stub_474, (uintptr_t)com_stub_475, (uintptr_t)com_stub_476, (uintptr_t)com_stub_477, (uintptr_t)com_stub_478, (uintptr_t)com_stub_479,
    (uintptr_t)com_stub_480, (uintptr_t)com_stub_481, (uintptr_t)com_stub_482, (uintptr_t)com_stub_483, (uintptr_t)com_stub_484, (uintptr_t)com_stub_485, (uintptr_t)com_stub_486, (uintptr_t)com_stub_487,
    (uintptr_t)com_stub_488, (uintptr_t)com_stub_489, (uintptr_t)com_stub_490, (uintptr_t)com_stub_491, (uintptr_t)com_stub_492, (uintptr_t)com_stub_493, (uintptr_t)com_stub_494, (uintptr_t)com_stub_495,
    (uintptr_t)com_stub_496, (uintptr_t)com_stub_497, (uintptr_t)com_stub_498, (uintptr_t)com_stub_499, (uintptr_t)com_stub_500, (uintptr_t)com_stub_501, (uintptr_t)com_stub_502, (uintptr_t)com_stub_503,
    (uintptr_t)com_stub_504, (uintptr_t)com_stub_505, (uintptr_t)com_stub_506, (uintptr_t)com_stub_507, (uintptr_t)com_stub_508, (uintptr_t)com_stub_509, (uintptr_t)com_stub_510, (uintptr_t)com_stub_511,
};


static uint32_t PE_MS_ABI com_add_ref(struct com_object *object)
{
    return atomic_fetch_add_explicit(&object->refs, 1, memory_order_relaxed) + 1;
}

static uint32_t PE_MS_ABI com_release(struct com_object *object)
{
    unsigned refs = atomic_fetch_sub_explicit(&object->refs, 1,
                                              memory_order_acq_rel) - 1;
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

static int32_t PE_MS_ABI com_query(struct com_object *object,
                                   const void *iid, void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!iid_equal(iid, object->iid) &&
        !iid_equal(iid, unknown_iid) &&
        !iid_equal(iid, object_iid) &&
        !(object->parent != NULL && iid_equal(iid, child_iid)) &&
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

static int32_t PE_MS_ABI com_get_device(struct com_object *object,
                                        const void *iid, void **out)
{
    return com_query(object->parent, iid, out);
}

static void com_set_method(struct com_object *object, size_t slot,
                           iat_patch_target method)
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
    int n = snprintf(name, sizeof(name), "com:%s:%lx:%lx", object->name,
                     (unsigned long)(uintptr_t)object,
                     (unsigned long)(uintptr_t)object->methods);
    if (n > 0 && (size_t)n < sizeof(name)) {
        int fd = memfd_create(name, MFD_CLOEXEC);
        if (fd >= 0) {
            void *mapping = MAP_FAILED;
            if (ftruncate(fd, (off_t)object->mapping_size) == 0)
                mapping = mmap(NULL, object->mapping_size, PROT_NONE,
                               MAP_PRIVATE, fd, 0);
            close(fd);
            if (mapping != MAP_FAILED)
                return mapping;
        }
    }
    log_err("D3D12 %s: named sentinel mapping unavailable", object->name);
    return mmap(NULL, object->mapping_size, PROT_NONE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

static struct com_object *com_create_internal(size_t size, const char *name,
                                     const uint8_t iid[16],
                                     struct com_object *parent, bool pageable,
                                     bool isolate)
{
    struct com_object *object;
    if (isolate) {
        long page_size = sysconf(_SC_PAGESIZE);
        if (page_size <= 0 || size > SIZE_MAX - (size_t)page_size + 1)
            return NULL;
        size_t length = ((size + (size_t)page_size - 1) / (size_t)page_size) * (size_t)page_size;
        object = mmap(NULL, length, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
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
        object->methods[i] = permissive ? com_stubs[i] :
            (uintptr_t)object->sentinels + i * SENTINEL_STRIDE;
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

static struct com_object *com_create(size_t size, const char *name,
                                     const uint8_t iid[16],
                                     struct com_object *parent, bool pageable)
{
    return com_create_internal(size, name, iid, parent, pageable, false);
}

static void com_log_created(const struct com_object *object)
{
    log_info("D3D12 %s created: object=%p vtable=%p sentinels=%p stride=%d slots=%d",
             object->name, (const void *)object, (void *)object->methods,
             object->sentinels, SENTINEL_STRIDE, COM_SLOT_COUNT);
}

struct d3d12_heap_properties {
    uint32_t type;
    uint32_t cpu_page_property;
    uint32_t memory_pool_preference;
    uint32_t creation_node_mask;
    uint32_t visible_node_mask;
};

_Static_assert(sizeof(struct d3d12_heap_properties) == 20,
               "Invalid D3D12_HEAP_PROPERTIES layout");

static struct d3d12_heap_properties *PE_MS_ABI
device_get_custom_heap_properties(
    struct d3d12_heap_properties *out,
    struct xbox_device *device,
    uint32_t node_mask,
    uint32_t heap_type)
{
    log_info(
        "D3D12Device::GetCustomHeapProperties: "
        "caller=%p device=%p node_mask=0x%x heap_type=%u",
        __builtin_return_address(0),
        (void *)device,
        node_mask,
        heap_type
    );

    *out = (struct d3d12_heap_properties){
        .type = 4,                    /* CUSTOM */
        .memory_pool_preference = 1,  /* L0 */
        .creation_node_mask = node_mask ? node_mask : 1,
        .visible_node_mask = node_mask ? node_mask : 1,
    };

    switch (heap_type) {
    case 1: /* DEFAULT */
        out->cpu_page_property = 1; /* NOT_AVAILABLE */
        break;

    case 2: /* UPLOAD */
        out->cpu_page_property = 2; /* WRITE_COMBINE */
        break;

    case 3: /* READBACK */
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

/* Host-side preview data; never exposed as a guest resource. */
#define UI_DEBUG_MAX_VERTICES (1u << 20)
struct ui_debug_buffer {
    struct ui_debug_vertex *vertices;
    size_t count, capacity, image_bytes;
    uint64_t present_address;
    struct ui_debug_yuv_draw video[UI_DEBUG_MAX_VIDEO_DRAWS];
    size_t video_count;
};

static void ui_debug_buffer_clear(struct ui_debug_buffer *b)
{
    for (size_t i = 0; i < b->video_count; ++i)
        ui_debug_yuv_free(&b->video[i]);
    b->video_count = 0;
    ui_debug_vertices_release(b->vertices,b->count);
    b->count = 0; b->image_bytes=0;
}

static void ui_debug_buffer_destroy(struct ui_debug_buffer *b)
{
    ui_debug_buffer_clear(b);
    free(b->vertices);
    *b = (struct ui_debug_buffer){0};
}

static pthread_mutex_t ui_debug_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ui_debug_buffer ui_debug_ready;
static bool ui_debug_ready_valid;

static bool ui_debug_reserve(struct ui_debug_buffer *b, size_t extra)
{
    if (extra > UI_DEBUG_MAX_VERTICES - b->count) return false;
    size_t needed = b->count + extra;
    if (needed <= b->capacity) return true;
    size_t cap = b->capacity ? b->capacity : 1024;
    while (cap < needed) cap *= 2;
    void *p = realloc(b->vertices, cap * sizeof(*b->vertices));
    if (!p) return false;
    b->vertices = p;
    b->capacity = cap;
    return true;
}

/* Called on the host SDL thread; transfers ownership to the caller. */
bool guest_window_take_debug_frame(struct ui_debug_frame *frame)
{
    if (!frame) return false;
    *frame = (struct ui_debug_frame){0};
    pthread_mutex_lock(&ui_debug_lock);
    bool ready = ui_debug_ready_valid;
    if (ready) {
        frame->vertices = ui_debug_ready.vertices;
        frame->count = ui_debug_ready.count;
        frame->present_address = ui_debug_ready.present_address;
        frame->video_count = ui_debug_ready.video_count;
        memcpy(frame->video, ui_debug_ready.video,
               frame->video_count * sizeof(frame->video[0]));
        ui_debug_ready = (struct ui_debug_buffer){0};
        ui_debug_ready_valid = false;
    }
    pthread_mutex_unlock(&ui_debug_lock);
    return ready;
}

/* Compatibility for consumers that only want the old UI geometry. */
bool guest_window_take_ui_frame(struct ui_debug_vertex **vertices, size_t *count)
{
    if (!vertices || !count) return false;
    struct ui_debug_frame frame;
    bool ready = guest_window_take_debug_frame(&frame);
    *vertices = frame.vertices;
    *count = frame.count;
    /* Legacy consumer cannot own image snapshots. Return solid geometry only. */
    ui_debug_vertices_release(frame.vertices,frame.count);
    for (size_t i=0;i<frame.count;++i) {
        frame.vertices[i].image=NULL; frame.vertices[i].image2=NULL; frame.vertices[i].image_owner=false;
        if (frame.vertices[i].mode >= UI_DEBUG_SHADER_RGBA) frame.vertices[i].a=0;
        else if(frame.vertices[i].mode==UI_DEBUG_SHADER_VECTOR) {
            struct ui_debug_vertex *v=&frame.vertices[i];
            v->r=fminf(1,fmaxf(0,fmaf(v->r,v->mul[0],v->add[0])));
            v->g=fminf(1,fmaxf(0,fmaf(v->g,v->mul[1],v->add[1])));
            v->b=fminf(1,fmaxf(0,fmaf(v->b,v->mul[2],v->add[2])));
            v->a=fminf(1,fmaxf(0,fmaf(v->a,v->mul[3],v->add[3])))*v->coverage;
        }
        frame.vertices[i].mode=UI_DEBUG_SOLID;
    }
    frame.vertices = NULL; frame.count=0;
    ui_debug_frame_free(&frame);
    return ready;
}

struct xbox_fence;
struct queue_submission_list;
enum queue_job_kind { QUEUE_JOB_EXECUTE, QUEUE_JOB_SIGNAL, QUEUE_JOB_PRESENT };
struct queue_job {
    enum queue_job_kind kind;
    struct queue_job *next;
    struct queue_submission_list *lists;
    uint32_t count;
    size_t bytes;
    uint64_t token, present_address, fence_value;
    struct xbox_fence *fence;
    bool has_plane;
};

struct xbox_command_queue {
    struct com_object base;
    struct d3d12_command_queue_desc_x desc;
    bool is_extended;
    struct ui_debug_buffer ui_pending;
    uint64_t ui_token;
    bool ui_has_token;
    pthread_mutex_t work_lock;
    pthread_cond_t work_ready;
    pthread_t worker;
    struct queue_job *work_head,*work_tail;
    size_t work_count,work_bytes;
    bool work_stop;
};

static void *queue_worker_main(void *arg);
static void queue_job_free(struct queue_job *job);
static void queue_publish_present(struct xbox_command_queue *,bool,uint64_t,uint64_t);

static bool queue_enqueue(struct xbox_command_queue *queue,struct queue_job *job)
{
    pthread_mutex_lock(&queue->work_lock);
    if(queue->work_stop||queue->work_count>=4096||job->bytes>512u*1024u*1024u-queue->work_bytes){pthread_mutex_unlock(&queue->work_lock);return false;}
    if(queue->work_tail)queue->work_tail->next=job;else queue->work_head=job;
    queue->work_tail=job;queue->work_count++;queue->work_bytes+=job->bytes;
    pthread_cond_signal(&queue->work_ready);
    pthread_mutex_unlock(&queue->work_lock);
    return true;
}

static void ui_debug_queue_destroy(struct com_object *object)
{
    struct xbox_command_queue *queue = (struct xbox_command_queue *)object;
    pthread_mutex_lock(&queue->work_lock);queue->work_stop=true;
    pthread_cond_signal(&queue->work_ready);pthread_mutex_unlock(&queue->work_lock);
    pthread_join(queue->worker,NULL);
    pthread_cond_destroy(&queue->work_ready);pthread_mutex_destroy(&queue->work_lock);
    ui_debug_buffer_destroy(&queue->ui_pending);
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

static int32_t PE_MS_ABI queue_get_timestamp_frequency(
    struct xbox_command_queue *queue,
    uint64_t *frequency)
{
    if (!frequency)
        PATCH_RETURN_ERROR(E_POINTER);

    *frequency = GPU_TIMESTAMP_FREQUENCY;

    log_info(
        "D3D12CommandQueue::GetTimestampFrequency: "
        "caller=%p queue=%p frequency=%llu",
        __builtin_return_address(0),
        (void *)queue,
        (unsigned long long)*frequency
    );

    return S_OK;
}

struct xbox_command_list;

static void PE_MS_ABI queue_execute_command_lists_x(
    struct xbox_command_queue *queue,
    uint32_t count,
    struct xbox_command_list *const *lists,
    uint64_t frame_token,
    uint32_t flags);

static int32_t PE_MS_ABI fence_signal(
    struct xbox_fence *fence,
    uint64_t value);

static int32_t PE_MS_ABI queue_signal(
    struct xbox_command_queue *queue,
    struct xbox_fence *fence,
    uint64_t value)
{
    if (!fence)
        PATCH_RETURN_ERROR(E_POINTER);

    log_info(
        "D3D12CommandQueue::Signal: "
        "caller=%p queue=%p fence=%p value=%llu",
        __builtin_return_address(0),
        (void *)queue,
        (void *)fence,
        (unsigned long long)value
    );

    struct queue_job *job=calloc(1,sizeof(*job));
    if(!job)return E_OUTOFMEMORY;
    job->kind=QUEUE_JOB_SIGNAL;job->bytes=sizeof(*job);job->fence=fence;job->fence_value=value;
    com_add_ref(&fence->base);
    if(!queue_enqueue(queue,job)){queue_job_free(job);return E_FAIL;}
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

_Static_assert(sizeof(struct xbox_present_plane) == 0x48,
               "Invalid presentation plane layout");

static int32_t PE_MS_ABI queue_present_x(
    struct xbox_command_queue *queue,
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

static pthread_mutex_t page_mapping_lock = PTHREAD_MUTEX_INITIALIZER;

static size_t page_mapping_slot(struct xbox_page_mapping *table, size_t capacity,
                                uint64_t destination)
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

    struct iovec local = {out, size};
    struct iovec remote = {(void *)(uintptr_t)address, size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
}

static void device_destroy_page_mappings(struct com_object *object)
{
    struct xbox_device *device = (struct xbox_device *)object;
    free(device->mappings);
}

static void PE_MS_ABI queue_copy_page_mappings_batch_x(
    struct xbox_command_queue *queue,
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
             __builtin_return_address(0), (void *)queue, batch_count,
             (const void *)batches, (unsigned long long)pool, pool_pages, flags);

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
                    i, j, (unsigned long long)dst,
                    range.kind, range.start, range.count);

            if (!range.count || range.kind == 3) {
                dst += bytes;
                continue;
            }

            if (range.kind <= 1 &&
                (!pool || range.start >= pool_pages ||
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
                    source = pool + ((uint64_t)range.start +
                              (range.kind == 0 ? k : 0)) * XBOX_GPU_PAGE_SIZE;

                updates[used++] = (struct xbox_page_mapping){dst, source};
                dst += XBOX_GPU_PAGE_SIZE;
            }
        }
    }

    pthread_mutex_lock(&page_mapping_lock);

    if (used && !page_mapping_reserve(device, used)) {
        pthread_mutex_unlock(&page_mapping_lock);
        failure = "out of memory growing device map";
        goto fail;
    }

    size_t mapped = 0, unmapped = 0;
    for (size_t i = 0; i < used; ++i) {
        struct xbox_page_mapping entry = updates[i];
        size_t slot = page_mapping_slot(device->mappings,
                                       device->mapping_capacity,
                                       entry.destination);
        if (!device->mappings[slot].destination)
            ++device->mapping_count;

        device->mappings[slot] = entry;
        if (entry.source)
            ++mapped;
        else
            ++unmapped;
    }

    size_t total = device->mapping_count;
    pthread_mutex_unlock(&page_mapping_lock);
    free(updates);

    log_info("CopyPageMappingsBatchX: mapped=%zu unmapped=%zu "
             "preserved=%zu tracked=%zu (software map only)",
             mapped, unmapped, pages - used, total);
    return;

fail:
    free(updates);
    log_err("CopyPageMappingsBatchX: %s; no mappings applied", failure);
    PATCH_ABORT();
}

static int32_t create_queue(struct xbox_device *device,
                            const struct d3d12_command_queue_desc_x *desc,
                            bool is_extended, const uint8_t *iid, void **out)
{
    log_iid("CreateCommandQueue", iid);
    if (!iid_equal(iid, queue_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_command_queue *queue = (struct xbox_command_queue *)
        com_create(sizeof(*queue), "CommandQueue", queue_iid, &device->base, true);
    if (queue == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    queue->desc = *desc;
    queue->is_extended = is_extended;
    if(pthread_mutex_init(&queue->work_lock,NULL)!=0){com_release(&queue->base);return E_FAIL;}
    if(pthread_cond_init(&queue->work_ready,NULL)!=0){pthread_mutex_destroy(&queue->work_lock);com_release(&queue->base);return E_FAIL;}
    if(pthread_create(&queue->worker,NULL,queue_worker_main,queue)!=0){pthread_cond_destroy(&queue->work_ready);pthread_mutex_destroy(&queue->work_lock);com_release(&queue->base);return E_FAIL;}
    queue->base.destroy = ui_debug_queue_destroy;

    COM_METHOD(&queue->base, 16, queue_signal);
    COM_METHOD(&queue->base, 18, queue_get_timestamp_frequency);
    COM_METHOD(&queue->base, 31, queue_copy_page_mappings_batch_x);
    COM_METHOD(&queue->base, 32, queue_present_x);
    COM_METHOD(&queue->base, 35, queue_execute_command_lists_x);

    *out = queue;
    com_log_created(&queue->base);
    return S_OK;
}

static int32_t PE_MS_ABI device_create_command_queue(
    struct xbox_device *device, const struct d3d12_command_queue_desc *desc,
    const uint8_t *iid, void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_info("D3D12Device::CreateCommandQueue: caller=%p type=%u priority=%d flags=0x%x node_mask=0x%x",
             __builtin_return_address(0), desc->type, desc->priority,
             desc->flags, desc->node_mask);

    struct d3d12_command_queue_desc_x full = {.base = *desc};
    return create_queue(device, &full, false, iid, out);
}

static int32_t PE_MS_ABI device_create_command_queue_x(
    struct xbox_device *device, const struct d3d12_command_queue_desc_x *desc,
    const uint8_t *iid, void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_info("D3D12Device::CreateCommandQueueX: caller=%p type=%u priority=%d flags=0x%x node_mask=0x%x "
             "extended=[0x%x, 0x%x, 0x%x, 0x%x]",
             __builtin_return_address(0), desc->base.type, desc->base.priority,
             desc->base.flags, desc->base.node_mask, desc->extended[0],
             desc->extended[1], desc->extended[2], desc->extended[3]);
    return create_queue(device, desc, true, iid, out);
}

static uint64_t PE_MS_ABI fence_get_completed_value(struct xbox_fence *fence)
{
    return atomic_load(&fence->value);
}

static int32_t PE_MS_ABI fence_signal(struct xbox_fence *fence, uint64_t value)
{
    atomic_store(&fence->value, value);
    log_dbg("D3D12Fence::Signal: fence=%p value=%llu", (void *)fence,
            (unsigned long long)value);
    return S_OK;
}

static void *PE_MS_ABI fence_get_completed_value_address_x(
    struct xbox_fence *fence,
    uint64_t target,
    const void *descriptor,
    uint32_t flags)
{
    log_info(
        "D3D12Fence::GetCompletedValueAddressX: "
        "caller=%p fence=%p target=%llu "
        "completed=%llu address=%p "
        "descriptor=%p flags=0x%x",
        __builtin_return_address(0),
        (void *)fence,
        (unsigned long long)target,
        (unsigned long long)atomic_load(&fence->value),
        (void *)&fence->value,
        descriptor,
        flags
    );

    return &fence->value;
}

static int32_t PE_MS_ABI device_create_fence(
    struct xbox_device *device, uint64_t initial_value, uint32_t flags,
    const uint8_t *iid, void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreateFence", iid);
    log_info("D3D12Device::CreateFence: caller=%p initial_value=%llu flags=0x%x",
             __builtin_return_address(0), (unsigned long long)initial_value, flags);
    if (!iid_equal(iid, fence_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_fence *fence = (struct xbox_fence *)
        com_create(sizeof(*fence), "Fence", fence_iid, &device->base, true);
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

/*
 * Delegate standard root-signature serialization to vkd3d-utils.
 * Its Windows ABI also applies to the returned ID3DBlob interfaces.
 * The patch module keeps the linked library loaded while guest code runs.
 */
static int32_t PE_MS_ABI serialize_versioned_root_signature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc,
    ID3DBlob **blob,
    ID3DBlob **diagnostic)
{
    if (diagnostic != NULL)
        *diagnostic = NULL;

    if (blob == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *blob = NULL;
    if (desc == NULL)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    HRESULT result = D3D12SerializeVersionedRootSignature(desc, blob, diagnostic);

    if (result < 0)
        PATCH_LOG(err, "D3D12SerializeVersionedRootSignature: caller=%p HRESULT %#x, blob %p",
                  __builtin_return_address(0), (unsigned)result, (void *)*blob);
    else
        log_dbg("D3D12SerializeVersionedRootSignature: HRESULT %#x, blob %p",
                (unsigned)result, (void *)*blob);

    return result;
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

static int32_t PE_MS_ABI device_create_root_signature(struct xbox_device *device, uint32_t mask, const uint8_t *bytes, size_t size, const uint8_t *iid, void **out)
{
    static const uint8_t signature_iid[] = {
        0x66, 0x6b, 0x4a, 0xc5, 0xdf, 0x72, 0xe8, 0x4e,
        0x8b, 0xe5, 0xa9, 0x46, 0xa1, 0x42, 0x92, 0x14,
    };

    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (iid == NULL || bytes == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, signature_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if (mask > 1 || size < 36 || size > SIZE_MAX - sizeof(struct xbox_root_signature) ||
        memcmp(bytes, "DXBC", 4) != 0 || blob_word(bytes + 24) != size || blob_word(bytes + 28) != 1)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    size_t chunk = blob_word(bytes + 32);

    if (chunk < 36 || chunk > size - 8 || memcmp(bytes + chunk, "RTS0", 4) != 0 ||
        blob_word(bytes + chunk + 4) != size - chunk - 8 || size - chunk - 8 < 24)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    struct xbox_root_signature *signature = (struct xbox_root_signature *)com_create(sizeof(*signature) + size, "RootSignature", iid, &device->base, false);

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
static int32_t PE_MS_ABI device_create_command_signature(struct xbox_device *device, const struct command_signature_desc *desc, void *root_signature, const uint8_t *iid, void **out)
{
    static const uint8_t signature_iid[] = {
        0x7c, 0x79, 0x6a, 0xc3, 0x80, 0xec, 0x0a, 0x4f,
        0x89, 0x85, 0xa7, 0xb2, 0x47, 0x50, 0x82, 0xd1,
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
    case 0: minimum = 16; break; /* Draw */
    case 1: minimum = 20; break; /* DrawIndexed */
    case 2: case 10: minimum = 12; break; /* Dispatch or DispatchMesh */
    case 105:
        /* Observed console descriptor. Preserve the opaque union for a
         * future ExecuteIndirect backend; only its 12-byte form is known. */
        minimum = desc->byte_stride == 12 ? 12 : 0;
        break;
    default: minimum = 0; break;
    }

    if (minimum == 0 || desc->byte_stride < minimum || (desc->byte_stride & 3) != 0) {
        log_err("Unsupported indirect command: type %u, stride %u", type, desc->byte_stride);
        return E_NOTIMPL;
    }

    struct xbox_command_signature *signature = (struct xbox_command_signature *)com_create(sizeof(*signature), "CommandSignature", iid, &device->base, true);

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

static int32_t PE_MS_ABI device_create_query_heap(struct xbox_device *device, const struct query_heap_desc *desc, const uint8_t *iid, void **out)
{
    static const uint8_t query_heap_iid[16] = {
        0xae, 0x58, 0x96, 0x0d, 0x45, 0xed, 0x9e, 0x46,
        0xa6, 0x1d, 0x97, 0x0e, 0xc5, 0x83, 0xca, 0xb4,
    };

    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, query_heap_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if ((desc->type != 0 && desc->type != 2) || desc->count == 0 || desc->node_mask > 1) {
        log_err("Unsupported query heap: type %u, count %u, node mask %#x", desc->type, desc->count, desc->node_mask);
        return E_INVALIDARG;
    }

    struct xbox_query_heap *heap = (struct xbox_query_heap *)com_create(sizeof(*heap), "QueryHeap", query_heap_iid, &device->base, true);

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
    struct xbox_command_allocator *allocator,
    uintptr_t callback,
    void *context)
{
    log_dbg(
        "D3D12CommandAllocator::SetAllocationCallbackX: "
        "caller=%p object=%p callback=0x%llx context=%p",
        __builtin_return_address(0),
        (void *)allocator,
        (unsigned long long)callback,
        context
    );

    return S_OK;
}

static int32_t PE_MS_ABI device_create_command_allocator(
    struct xbox_device *device, uint32_t type, const uint8_t *iid, void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    log_iid("CreateCommandAllocator", iid);
    log_info("D3D12Device::CreateCommandAllocator: caller=%p type=%u",
             __builtin_return_address(0), type);
    if (!iid_equal(iid, allocator_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_command_allocator *allocator = (struct xbox_command_allocator *)
        com_create(sizeof(*allocator), "CommandAllocator", allocator_iid,
                   &device->base, true);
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
    0x90, 0x78, 0x82, 0xc3, 0x24, 0x40, 0x4c, 0x47,
    0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74,
};

static const uint8_t graphics_command_list_iid[16] = {
    0x0f, 0x0d, 0x16, 0x5b, 0x1b, 0xac, 0x85, 0x41,
    0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55,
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
    DISCOVERY_ROOT_NONE, DISCOVERY_ROOT_TABLE, DISCOVERY_ROOT_CONSTANTS,
    DISCOVERY_ROOT_CBV, DISCOVERY_ROOT_SRV, DISCOVERY_ROOT_UAV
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

/* A draw records addresses and ordering, not a CPU copy of video memory.
 * The textures and CBs are read on submission after preceding GPU writes. */
struct yuv_debug_record {
    uint64_t tables[DISCOVERY_ROOT_SLOTS];
    size_t table_count, write_before, ui_before;
    struct discovery_buffer_view vb;
    uint32_t first_vertex;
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
    struct ui_debug_buffer ui_recorded;
    struct yuv_debug_record video_recorded[UI_DEBUG_MAX_VIDEO_DRAWS];
    size_t video_recorded_count;
};

/* Host preview registry of the resource VAs written through RTVs. */
static pthread_mutex_t ui_target_lock=PTHREAD_MUTEX_INITIALIZER;
static struct {uint64_t va;unsigned w,h;} ui_target_registry[256];
static unsigned ui_target_cursor;
static bool ui_target_lookup(uint64_t va,unsigned *w,unsigned *h)
{
    if(!va)return false;
    bool found=false;pthread_mutex_lock(&ui_target_lock);
    for(unsigned i=0;i<256;++i)if(ui_target_registry[i].va==va){if(w)*w=ui_target_registry[i].w;if(h)*h=ui_target_registry[i].h;found=true;break;}
    pthread_mutex_unlock(&ui_target_lock);return found;
}
static void ui_target_register(uint64_t va,unsigned w,unsigned h)
{
    if(!va||!w||!h||w>8192||h>8192)return;
    pthread_mutex_lock(&ui_target_lock);unsigned i;
    for(i=0;i<256;++i)if(ui_target_registry[i].va==va)break;
    if(i==256)i=ui_target_cursor++%256;
    ui_target_registry[i].va=va;ui_target_registry[i].w=w;ui_target_registry[i].h=h;
    pthread_mutex_unlock(&ui_target_lock);
}
static void ui_target_unregister(uint64_t va)
{
    pthread_mutex_lock(&ui_target_lock);
    for(unsigned i=0;i<256;++i)if(ui_target_registry[i].va==va)ui_target_registry[i].va=0;
    pthread_mutex_unlock(&ui_target_lock);
}

/* Snapshot the first RTV's guest VA, not its transient descriptor handle. */
static uint8_t ui_pipeline_blend(const void *p);
static void ui_mark_draw(struct xbox_command_list *list, size_t first)
{
    struct ui_debug_buffer *b=&list->ui_recorded;
    const struct discovery_graphics_state *g=&list->graphics;
    if(first>=b->count) return;
    uint64_t target=0;
    if(g->render_target_count) page_mapping_read(&target,g->render_targets[0],sizeof(target));
    const struct discovery_viewport *vp=&g->viewports[0];
    bool valid_vp=g->viewport_count && isfinite(vp->x)&&isfinite(vp->y)&&isfinite(vp->width)&&isfinite(vp->height)&&vp->width>=1&&vp->height>=1&&vp->width<=8192&&vp->height<=8192;
    unsigned width=0,height=0;
    bool registered=ui_target_lookup(target,&width,&height);
    if(!registered && valid_vp){width=(unsigned)ceilf(vp->width);height=(unsigned)ceilf(vp->height);}
    /* Unknown target AND viewport: retain the captured normalized coordinates,
     * but do not invent a 4K target or divide by zero. */
    float vw=valid_vp?vp->width:(float)width,vh=valid_vp?vp->height:(float)height;
    uint8_t blend=ui_pipeline_blend(list->pipeline_state);
    b->vertices[first].draw_start=true;
    for(size_t i=first;i<b->count;++i) {
        struct ui_debug_vertex *v=&b->vertices[i];
        v->target=target;v->target_width=width;v->target_height=height;v->blend=v->mode==UI_DEBUG_CLEAR?2:blend;
        if(v->image) v->source=v->image->address;
        if(v->image2) v->source2=v->image2->address;
        v->gpu_viewport[0]=v->gpu_viewport[1]=0;
        v->gpu_viewport[2]=v->gpu_viewport[3]=1;
        if(valid_vp && width && height) {
            v->x=(vp->x+v->x*vw)/width;v->y=(vp->y+v->y*vh)/height;
            v->gpu_viewport[0]=vp->x/width;v->gpu_viewport[1]=vp->y/height;
            v->gpu_viewport[2]=vw/width;v->gpu_viewport[3]=vh/height;
        }
        if(g->scissor_count && width && height) {
            const struct d3d12_rect *r=&g->scissors[0];
            v->has_clip=true;v->clip[0]=(float)r->left/width;v->clip[1]=(float)r->top/height;
            v->clip[2]=(float)r->right/width;v->clip[3]=(float)r->bottom/height;
        }
    }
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
    struct xbox_command_list *list =
        (struct xbox_command_list *)object;

    if (list->writes)
        free(list->writes);
    ui_debug_buffer_destroy(&list->ui_recorded);

    if (list->allocator != NULL)
        com_release(&list->allocator->base);
}

static int32_t PE_MS_ABI command_list_close(
    struct xbox_command_list *list)
{
    log_dbg(
        "D3D12CommandList::Close: object=%p type=%u",
        (void *)list,
        list->desc.type
    );

    list->closed = true;

    return S_OK;
}

static int32_t PE_MS_ABI command_list_reset_x(
    struct xbox_command_list *list,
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
    ui_debug_buffer_clear(&list->ui_recorded);
    list->video_recorded_count = 0;
    list->primitive_topology = 0;
    list->shading_rate = 0;
    list->shading_rate_combiners[0] = 0;
    list->shading_rate_combiners[1] = 0;
    list->graphics_root_signature = NULL;
    command_list_reset_discovery_state(list);
    list->slot_75_enabled = false;
    list->compute_unit_mask = 0;

    log_info(
        "D3D12CommandList::ResetX: "
        "list=%p allocator=%p pipeline=%p flags=0x%x",
        (void *)list,
        (void *)allocator,
        pipeline_state,
        flags
    );

    return S_OK;
}

static void PE_MS_ABI command_list_set_descriptor_heaps(
    struct xbox_command_list *list,
    uint32_t count,
    void *const *heaps)
{
    if (count > 2 || (count && !heaps)) {
        log_err("SetDescriptorHeaps: invalid count=%u", count);
        return;
    }

    list->descriptor_heap_count = count;

    memset(list->descriptor_heaps, 0,
           sizeof(list->descriptor_heaps));

    for (uint32_t i = 0; i < count; ++i)
        list->descriptor_heaps[i] = heaps[i];

    log_info(
        "D3D12CommandList::SetDescriptorHeaps: "
        "list=%p count=%u heaps=[%p, %p]",
        (void *)list,
        count,
        list->descriptor_heaps[0],
        list->descriptor_heaps[1]
    );
}

static void command_list_record_memory_op(
    struct xbox_command_list *list,
    struct deferred_gpu_write op)
{
    if (list->write_count == list->write_capacity) {
        size_t capacity = list->write_capacity
            ? list->write_capacity * 2
            : 64;

        if (capacity < list->write_capacity ||
            capacity > SIZE_MAX / sizeof(*list->writes))
            PATCH_ABORT();

        void *memory = realloc(
            list->writes,
            capacity * sizeof(*list->writes)
        );

        if (!memory)
            PATCH_ABORT();

        list->writes = memory;
        list->write_capacity = capacity;
    }

    list->writes[list->write_count++] = op;

    log_info(
        "D3D12CommandList::%s%uBitValueX: "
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
        list->write_count
    );
}

static void PE_MS_ABI command_list_write32_bottom_of_pipe_x(
    struct xbox_command_list *list,
    uint64_t address,
    uint32_t value,
    uint32_t flush,
    uint32_t flags)
{
    command_list_record_memory_op(list,
        (struct deferred_gpu_write) {
            .address = address,
            .value = value,
            .flush = flush,
            .flags = flags,
            .width = 4,
        });
}

static void PE_MS_ABI command_list_write64_bottom_of_pipe_x(
    struct xbox_command_list *list,
    uint64_t address,
    uint64_t value,
    uint32_t flush,
    uint32_t flags)
{
    command_list_record_memory_op(list,
        (struct deferred_gpu_write) {
            .address = address,
            .value = value,
            .flush = flush,
            .flags = flags,
            .width = 8,
        });
}

static void PE_MS_ABI command_list_wait64_x(
    struct xbox_command_list *list,
    uint64_t address,
    uint32_t comparison,
    uint64_t reference,
    uint32_t flags)
{
    command_list_record_memory_op(list,
        (struct deferred_gpu_write) {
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

_Static_assert(sizeof(struct d3d12_barrier_group) == 16,
               "Invalid barrier group layout");

static void PE_MS_ABI command_list_barrier(
    struct xbox_command_list *list,
    uint32_t count,
    const struct d3d12_barrier_group *groups)
{
    log_info(
        "D3D12CommandList::Barrier: "
        "caller=%p list=%p groups=%u",
        __builtin_return_address(0),
        (void *)list,
        count
    );

    if (count && !groups)
        PATCH_ABORT();

    for (uint32_t i = 0; i < count; ++i) {
        log_info(
            "Barrier group[%u]: "
            "type=%u count=%u barriers=%p",
            i,
            groups[i].type,
            groups[i].count,
            groups[i].barriers
        );
    }
}


static void PE_MS_ABI command_list_clear_render_target_view(
    struct xbox_command_list *list,
    uintptr_t destination,
    const float *color,
    uint32_t rect_count,
    const struct d3d12_rect *rects)
{
    if (!destination || !color)
        PATCH_ABORT();

    uint64_t target=0;
    if (!list->closed && page_mapping_read(&target,destination,sizeof(target)) && target &&
        (!rect_count || rects) && rect_count<=128) {
        unsigned width=0,height=0;
        const struct discovery_viewport *vp=&list->graphics.viewports[0];
        if(list->graphics.viewport_count&&isfinite(vp->width)&&isfinite(vp->height)&&vp->width>=1&&vp->height>=1&&vp->width<=8192&&vp->height<=8192) {width=(unsigned)ceilf(vp->width);height=(unsigned)ceilf(vp->height);}
        ui_target_lookup(target,&width,&height);
        unsigned n=rect_count?rect_count:1;
        if(width&&height&&isfinite(color[0])&&isfinite(color[1])&&isfinite(color[2])&&isfinite(color[3])&&ui_debug_reserve(&list->ui_recorded,6u*n)) {
            for(unsigned j=0;j<n;++j) {
                float x0=0,y0=0,x1=1,y1=1;
                if(rect_count){x0=(float)rects[j].left/width;y0=(float)rects[j].top/height;x1=(float)rects[j].right/width;y1=(float)rects[j].bottom/height;}
                const float xy[6][2]={{x0,y0},{x0,y1},{x1,y1},{x0,y0},{x1,y1},{x1,y0}};
                for(unsigned k=0;k<6;++k) list->ui_recorded.vertices[list->ui_recorded.count++]=(struct ui_debug_vertex){.x=xy[k][0],.y=xy[k][1],.r=color[0],.g=color[1],.b=color[2],.a=color[3],.target=target,.target_width=width,.target_height=height,.mode=UI_DEBUG_CLEAR,.blend=2,.draw_start=k==0};
            }
        }
    }

    log_info(
        "D3D12CommandList::ClearRenderTargetView: "
        "caller=%p list=%p rtv=%p "
        "rgba=[%.4f, %.4f, %.4f, %.4f] "
        "rect_count=%u rects=%p (discovery only)",
        __builtin_return_address(0),
        (void *)list,
        (void *)destination,
        color[0],
        color[1],
        color[2],
        color[3],
        rect_count,
        (const void *)rects
    );
}

static uint64_t gpu_timestamp_now(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        PATCH_ABORT();

    return (uint64_t)ts.tv_sec * UINT64_C(1000000000)
         + (uint64_t)ts.tv_nsec;
}

/* Resolve the device's GPU VA map before touching host memory.
 * Caller holds page_mapping_lock for the entire deferred operation. A missing
 * entry means a direct host address; an explicit unmap must not fall back. */
static bool gpu_memory_transfer_locked(struct xbox_device *device,
                                       uint64_t address, void *buffer,
                                       size_t size, bool write)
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
            size_t slot = page_mapping_slot(device->mappings,
                                            device->mapping_capacity, page);
            const struct xbox_page_mapping *entry = &device->mappings[slot];
            if (entry->destination == page) {
                if (!entry->source || entry->source > UINT64_MAX - offset) {
                    log_err("GPU VA unmapped: address=0x%llx",
                            (unsigned long long)address);
                    return false;
                }
                host = entry->source + offset;
            }
        }
        if (chunk > UINT64_MAX - host)
            return false;

        struct iovec local = {bytes, chunk};
        struct iovec remote = {(void *)(uintptr_t)host, chunk};
        ssize_t result = write
            ? process_vm_writev(getpid(), &local, 1, &remote, 1, 0)
            : process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
        if (result != (ssize_t)chunk) {
            log_err("GPU VA %s failed: guest=0x%llx host=0x%llx size=%zu result=%zd",
                    write ? "write" : "read", (unsigned long long)address,
                    (unsigned long long)host, chunk, result);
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

static bool execute_gpu_wait(struct xbox_device *device,
    const struct deferred_gpu_write *op)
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
    const struct timespec delay = { .tv_sec = 0, .tv_nsec = GPU_WAIT_POLL_NS };

    for (;;) {
        uint64_t value = 0;
        pthread_mutex_lock(&page_mapping_lock);
        bool readable = gpu_memory_transfer_locked(device, op->address,
                                                  &value, op->width, false);
        pthread_mutex_unlock(&page_mapping_lock);

        if (!readable) {
            log_warn("GPU wait: inaccessible address=0x%llx",
                     (unsigned long long)op->address);
            return false;
        }

        value &= op->mask;
        bool satisfied;
        switch (op->comparison) {
        case 1: satisfied = false; break;
        case 2: satisfied = value < reference; break;
        case 3: satisfied = value == reference; break;
        case 4: satisfied = value <= reference; break;
        case 5: satisfied = value > reference; break;
        case 6: satisfied = value != reference; break;
        case 7: satisfied = value >= reference; break;
        case 8: satisfied = true; break;
        default: return false;
        }

        if (satisfied) {
            log_info("GPU wait: address=0x%llx current=0x%llx "
                     "reference=0x%llx comparison=%u satisfied=1",
                     (unsigned long long)op->address,
                     (unsigned long long)value,
                     (unsigned long long)reference, op->comparison);
            return true;
        }

        if (op->comparison == 1 || gpu_timestamp_now() - start >= GPU_WAIT_TIMEOUT_NS) {
            log_err("GPU wait %s: address=0x%llx current=0x%llx "
                    "reference=0x%llx comparison=%u mask=0x%llx",
                    op->comparison == 1 ? "never satisfied" : "timed out",
                    (unsigned long long)op->address,
                    (unsigned long long)value,
                    (unsigned long long)reference, op->comparison,
                    (unsigned long long)op->mask);
            return false;
        }

        if (nanosleep(&delay, NULL) != 0 && errno != EINTR) {
            log_err("GPU wait: nanosleep failed: %s", strerror(errno));
            return false;
        }
    }
}

static bool execute_gpu_bulk(struct xbox_device *device,
                             const struct deferred_gpu_write *op)
{
    unsigned char buf[4096];
    if ((op->bulk_kind != 1 && op->bulk_kind != 2) ||
        !op->size || op->size > UINT64_MAX - op->address ||
        (op->bulk_kind == 1 && op->size > UINT64_MAX - op->source))
        return false;
    bool backward = op->bulk_kind == 1 && op->address > op->source &&
                    op->address - op->source < op->size;
    if (op->bulk_kind == 2)
        for (size_t i = 0; i < sizeof(buf); ++i) buf[i] = op->pattern[i % 16];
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

    if (!gpu_memory_transfer_locked(device, write->address, &value,
                                    write->width, true)) {
        log_err(
            "GPU write failed: address=0x%llx width=%u",
            (unsigned long long)write->address,
            write->width
        );

        return false;
    }

    log_info(
        "GPU write executed: address=0x%llx "
        "value=0x%llx width=%u",
        (unsigned long long)write->address,
        (unsigned long long)value,
        write->width
    );

    return true;
}

static bool execute_gpu_write(struct xbox_device *device,
                              const struct deferred_gpu_write *write)
{
    if (!write->bulk_kind && write->is_wait)
        return execute_gpu_wait(device, write);

    pthread_mutex_lock(&page_mapping_lock);
    bool result = execute_gpu_write_locked(device, write);
    pthread_mutex_unlock(&page_mapping_lock);
    return result;
}

/* Only the linear R8_UNORM mip-0 image descriptors generated by
 * gfx10_build_image_view are accepted here. No tiled-memory guesses. */
static bool yuv_debug_image(const uint32_t d[8], struct ui_debug_atlas *image,
                            uint64_t *address)
{
    if (((d[1] >> 20) & 0x1ffu) != 1 || (d[3] >> 28) != 9 ||
        (d[3] & 0x0ffff000u) || (d[3] & 7u) != 4 ||
        !(d[2] & 0x80000000u) || (d[4] & ~0x1fffu)) return false;
    uint32_t w = (((d[2] & 0x3fffu) << 2) | (d[1] >> 30)) + 1;
    uint32_t h = ((d[2] >> 14) & 0x3fffu) + 1;
    uint32_t pitch = (d[4] & 0x1fffu) + 1;
    uint64_t va = ((uint64_t)(d[1] & 0xffu) << 40) | ((uint64_t)d[0] << 8);
    if (!va || w > 8192 || h > 8192 || pitch < w ||
        (uint64_t)pitch * h > UI_DEBUG_MAX_PLANE_BYTES) return false;
    *address = va;
    *image = (struct ui_debug_atlas){.width=(int)w, .height=(int)h, .pitch=(int)pitch};
    return true;
}

static bool yuv_debug_cb_read(struct xbox_device *device, const uint32_t d[4],
                              size_t offset, void *out, size_t size)
{
    uint64_t va = (uint64_t)d[0] | ((uint64_t)(d[1] & 0xffffu) << 32);
    /* Native buffer descriptor or the software CBV emitted by device_create_cbv.
     * Range is bounded by the shader's fixed accesses and mapped memory reads. */
    if (!va || va > UINT64_MAX - offset) return false;
    if (!d[3] && !(d[1] >> 16) && d[2] &&
        (offset > d[2] || size > d[2] - offset)) return false;
    return gpu_memory_transfer_locked(device, va + offset, out, size, false);
}

struct yuv_guest_vertex { float x,y,z; uint32_t color; float u,v; };
_Static_assert(sizeof(struct yuv_guest_vertex) == 24, "video vertex ABI");

static bool yuv_debug_capture_locked(struct xbox_device *device,
    const struct yuv_debug_record *record, struct ui_debug_yuv_draw *out,
    const char **failure)
{
    /* PS: t+0x20,0x40,0x60 = Cr,Y,Cb; t+0xc0 = conversion CB.
     * VS: t+0 = object transform; t+0xa0 = view transform at CB+0x160. */
    uint32_t table[52]; /* through 0xcf */
    struct ui_debug_yuv_draw draw = {0};
    uint64_t addresses[3];
    bool found = false;
    for (size_t i = 0; i < record->table_count; ++i) {
        if (!gpu_memory_transfer_locked(device, record->tables[i], table, sizeof(table), false))
            continue;
        if (yuv_debug_image(table+16, &draw.planes[0], &addresses[0]) &&
            yuv_debug_image(table+24, &draw.planes[1], &addresses[1]) &&
            yuv_debug_image(table+8, &draw.planes[2], &addresses[2]) &&
            draw.planes[1].width == draw.planes[2].width &&
            draw.planes[1].height == draw.planes[2].height &&
            draw.planes[0].width == 2*draw.planes[1].width &&
            draw.planes[0].height == 2*draw.planes[1].height) {
            found = true; break;
        }
    }
    if (!found) { *failure="linear R8 4:2:0 descriptor table"; return false; }
    *failure="constant buffer read";
    float object[16], view[16];
    uint32_t lut;
    /* The recognized video pipeline can bind an all-zero object descriptor.
     * The guest emits normalized quad positions; identity is the tested preview
     * fallback. Never mask a failed read from a nonempty object descriptor. */
    bool object_absent = true;
    for (unsigned i = 0; i < 8; ++i)
        if (table[i]) { object_absent = false; break; }
    if (object_absent) {
        memset(object, 0, sizeof(object));
        object[0] = object[5] = object[10] = object[15] = 1.0f;
    } else if (!yuv_debug_cb_read(device, table, 0, object, sizeof(object))) {
        return false;
    }
    if (!yuv_debug_cb_read(device, table+40, 0x160, view, sizeof(view)) ||
        !yuv_debug_cb_read(device, table+48, 0, draw.coeff, sizeof(draw.coeff)) ||
        !yuv_debug_cb_read(device, table+48, 0x60, draw.uv_scale, sizeof(draw.uv_scale)) ||
        !yuv_debug_cb_read(device, table+48, 0x70, &lut, sizeof(lut)) ||
        !yuv_debug_cb_read(device, table+48, 0x80, &draw.min_y, sizeof(draw.min_y))) return false;
    *failure="non-finite or unsupported shader constants";
    for (unsigned i=0;i<16;++i)
        if (!isfinite(object[i]) || !isfinite(view[i]) || !isfinite(draw.coeff[i/4][i%4])) return false;
    for (unsigned i=0;i<4;++i)
        if (!isfinite(draw.uv_scale[i]) || fabsf(draw.uv_scale[i])>16) return false;
    if (!isfinite(draw.min_y)) return false;
    draw.lut_omitted = lut != 0; /* 3D tiled LUT is not implemented in this preview. */
    *failure="vertex buffer read";
    struct yuv_guest_vertex vertices[4];
    uint64_t offset = (uint64_t)record->first_vertex * sizeof(vertices[0]);
    if (record->vb.address > UINT64_MAX-offset ||
        !gpu_memory_transfer_locked(device, record->vb.address+offset, vertices, sizeof(vertices), false)) return false;
    *failure="invalid vertex transform or clip W";
    for (unsigned i=0;i<4;++i) {
        const struct yuv_guest_vertex *v = vertices+i;
        float p[3], clip[4];
        for (unsigned j=0;j<3;++j)
            p[j] = v->x*object[j]+v->y*object[4+j]+v->z*object[8+j]+object[12+j];
        for (unsigned j=0;j<4;++j)
            clip[j] = p[0]*view[j]+p[1]*view[4+j]+p[2]*view[8+j]+view[12+j];
        if (!isfinite(clip[3]) || clip[3] <= 1e-6f ||
            !isfinite(clip[0]) || !isfinite(clip[1]) || !isfinite(clip[2]) ||
            !isfinite(v->u) || !isfinite(v->v) || fabsf(v->u)>16 || fabsf(v->v)>16) return false;
        struct ui_debug_yuv_vertex *o = &draw.vertices[i];
        o->x = 0.5f*(clip[0]/clip[3]+1); o->y = 0.5f*(1-clip[1]/clip[3]);
        o->inv_w = 1/clip[3]; o->u=v->u; o->v=v->v;
        if (!isfinite(o->x) || !isfinite(o->y) || fabsf(o->x)>16 || fabsf(o->y)>16) return false;
        for (unsigned j=0;j<4;++j) o->color[j]=((v->color>>(8*j))&255)/255.0f;
    }
    *failure="plane allocation or GPU memory read";
    for (unsigned i=0;i<3;++i) {
        struct ui_debug_atlas *plane = &draw.planes[i];
        size_t n = (size_t)plane->pitch*plane->height;
        plane->pixels = malloc(n);
        if (!plane->pixels || !gpu_memory_transfer_locked(device, addresses[i], plane->pixels, n, false)) {
            ui_debug_yuv_free(&draw); return false;
        }
    }
    *out = draw;
    return true;
}

static void yuv_debug_execute(struct xbox_device *device,
    const struct yuv_debug_record *record, struct ui_debug_buffer *pending,
    size_t ui_base)
{
    if (pending->video_count >= UI_DEBUG_MAX_VIDEO_DRAWS) return;
    struct ui_debug_yuv_draw draw;
    pthread_mutex_lock(&page_mapping_lock);
    const char *failure="unknown";
    bool ok = yuv_debug_capture_locked(device, record, &draw, &failure);
    pthread_mutex_unlock(&page_mapping_lock);
    static atomic_uint hits, failures;
    if (!ok) {
        unsigned n=atomic_fetch_add_explicit(&failures,1,memory_order_relaxed)+1;
        if (n<=8 || !(n&(n-1))) log_warn("YUV preview rejected: %s (hits=%u)",failure,n);
        return;
    }
    size_t bytes=0;
    for (size_t j=0;j<pending->video_count;++j)
        for (unsigned k=0;k<3;++k) bytes+=(size_t)pending->video[j].planes[k].pitch*pending->video[j].planes[k].height;
    for (unsigned k=0;k<3;++k) bytes+=(size_t)draw.planes[k].pitch*draw.planes[k].height;
    if (bytes>UI_DEBUG_MAX_FRAME_VIDEO_BYTES) { ui_debug_yuv_free(&draw); return; }
    draw.ui_before = ui_base + record->ui_before;
    pending->video[pending->video_count++] = draw;
    unsigned n=atomic_fetch_add_explicit(&hits,1,memory_order_relaxed)+1;
    if (n<=8 || !(n&(n-1)))
        log_info("YUV preview: captured %dx%d pitch=%d chroma=%dx%d pitch=%d scale=%g,%g,%g,%g min_y=%g lut_omitted=%d hits=%u",
            draw.planes[0].width,draw.planes[0].height,draw.planes[0].pitch,
            draw.planes[1].width,draw.planes[1].height,draw.planes[1].pitch,
            draw.uv_scale[0],draw.uv_scale[1],draw.uv_scale[2],draw.uv_scale[3],draw.min_y,draw.lut_omitted,n);
}

/* Queue submissions own independent snapshots. The title may immediately
 * recycle a command list after ExecuteCommandListsX returns. Never retain
 * pointers to its mutable recording arrays. */
struct queue_submission_list {
    void *origin;
    uint32_t type;
    bool closed;
    uint64_t draw_count,dispatch_count,indirect_count;
    struct xbox_command_allocator *allocator;
    struct deferred_gpu_write *writes;
    size_t write_count;
    struct ui_debug_buffer ui_recorded;
    struct yuv_debug_record video_recorded[UI_DEBUG_MAX_VIDEO_DRAWS];
    size_t video_recorded_count;
};

static void queue_job_free(struct queue_job *job)
{
    if(!job)return;
    if(job->lists){for(uint32_t i=0;i<job->count;i++){
        struct queue_submission_list *l=job->lists+i;
        free(l->writes);ui_debug_buffer_destroy(&l->ui_recorded);
        if(l->allocator)com_release(&l->allocator->base);
    }free(job->lists);}
    if(job->fence)com_release(&job->fence->base);
    free(job);
}

static void queue_execute_submission(struct xbox_command_queue *queue,
    uint32_t count,struct queue_submission_list *lists,uint64_t frame_token)
{
    struct ui_debug_buffer submitted = {0};
    for (uint32_t i = 0; i < count; ++i) {
        struct queue_submission_list *list = &lists[i];

        log_info(
            "Executing command list: "
            "object=%p type=%u closed=%d writes=%zu",
            list->origin,
            list->type,
            list->closed,
            list->write_count
        );

        log_info("Command list discovery counts: list=%p draws=%llu dispatches=%llu indirect=%llu (untranslated draws/dispatches remain discovery-only)",
                 list->origin, (unsigned long long)list->draw_count,
                 (unsigned long long)list->dispatch_count,
                 (unsigned long long)list->indirect_count);

        if (!list->closed)
            log_warn("Submitting an open command list");

        const struct ui_debug_buffer *b = &list->ui_recorded;
        size_t ui_base = submitted.count;
        bool ui_ok = b->image_bytes <= UI_DEBUG_MAX_FRAME_VIDEO_BYTES-submitted.image_bytes && ui_debug_reserve(&submitted, b->count);
        if (ui_ok && b->count) {
            memcpy(submitted.vertices+submitted.count,b->vertices,b->count*sizeof(*b->vertices));
            ui_debug_vertices_retain(b->vertices,b->count);
            submitted.image_bytes+=b->image_bytes;
            submitted.count += b->count;
        }
        size_t video_index=0;
        for (size_t j = 0; j <= list->write_count; ++j) {
            while (video_index < list->video_recorded_count &&
                   list->video_recorded[video_index].write_before == j) {
                if (ui_ok) yuv_debug_execute((struct xbox_device *)queue->base.parent,
                    &list->video_recorded[video_index], &submitted, ui_base);
                ++video_index;
            }
            if (j == list->write_count) break;
            if (!execute_gpu_write((struct xbox_device *)queue->base.parent,
                                   &list->writes[j])) {
                const char *v = getenv("LOADER_D3D12_SKIP_FAILED_OPS");
                log_err("Deferred GPU operation failed: list=%p index=%zu", list->origin, j);
                if (!v || strcmp(v, "1") != 0) {
                    const struct deferred_gpu_write *op=&list->writes[j];
                    fprintf(stderr,"[queue] deferred %s failed: queue=%p type=%u list=%p op=%zu address=%#llx value=%#llx comparison=%u\n",op->is_wait?"wait":"write",(void *)queue,list->type,list->origin,j,(unsigned long long)op->address,(unsigned long long)op->value,op->comparison);
                    PATCH_ABORT();
                }
            }
        }
    }

    /* Preserve submitted list order and keep recording independent of SDL. */
    {
        pthread_mutex_lock(&ui_debug_lock);
        if (!queue->ui_has_token || queue->ui_token != frame_token) {
            ui_debug_buffer_clear(&queue->ui_pending);
            queue->ui_token = frame_token;
            queue->ui_has_token = true;
        }
        if (submitted.image_bytes <= UI_DEBUG_MAX_FRAME_VIDEO_BYTES-queue->ui_pending.image_bytes && ui_debug_reserve(&queue->ui_pending, submitted.count)) {
            size_t base=queue->ui_pending.count;
            if (submitted.count)
                memcpy(queue->ui_pending.vertices+base,submitted.vertices,submitted.count*sizeof(*submitted.vertices));
            ui_debug_vertices_retain(submitted.vertices,submitted.count);
            queue->ui_pending.image_bytes+=submitted.image_bytes;
            queue->ui_pending.count += submitted.count;
            size_t bytes=0;
            for (size_t j=0;j<queue->ui_pending.video_count;++j)
                for (unsigned k=0;k<3;++k) bytes+=(size_t)queue->ui_pending.video[j].planes[k].pitch*queue->ui_pending.video[j].planes[k].height;
            for (size_t j=0;j<submitted.video_count && queue->ui_pending.video_count<UI_DEBUG_MAX_VIDEO_DRAWS;++j) {
                struct ui_debug_yuv_draw *d=&submitted.video[j];
                size_t n=0;
                for (unsigned k=0;k<3;++k) n+=(size_t)d->planes[k].pitch*d->planes[k].height;
                if (n>UI_DEBUG_MAX_FRAME_VIDEO_BYTES-bytes) break;
                bytes+=n;
                d->ui_before+=base;
                queue->ui_pending.video[queue->ui_pending.video_count++]=*d;
                *d=(struct ui_debug_yuv_draw){0};
            }
        }
        static atomic_uint ui_submits;
        unsigned hit = atomic_fetch_add_explicit(&ui_submits, 1, memory_order_relaxed) + 1;
        if (hit <= 16 || (hit && !(hit & (hit - 1))))
            log_info("UI preview submit: token=%llu vertices=%zu", (unsigned long long)frame_token, queue->ui_pending.count);
        pthread_mutex_unlock(&ui_debug_lock);
    }
    ui_debug_buffer_destroy(&submitted);

    log_info(
        "D3D12CommandQueue::ExecuteCommandListsX: "
        "deferred host memory operations complete"
    );
}

static void *queue_worker_main(void *arg)
{
    struct xbox_command_queue *queue=arg;
    for(;;){
        pthread_mutex_lock(&queue->work_lock);
        while(!queue->work_head&&!queue->work_stop)pthread_cond_wait(&queue->work_ready,&queue->work_lock);
        struct queue_job *job=queue->work_head;
        if(!job){pthread_mutex_unlock(&queue->work_lock);return NULL;}
        queue->work_head=job->next;if(!queue->work_head)queue->work_tail=NULL;queue->work_count--;queue->work_bytes-=job->bytes;
        pthread_mutex_unlock(&queue->work_lock);
        switch(job->kind){
        case QUEUE_JOB_EXECUTE: queue_execute_submission(queue,job->count,job->lists,job->token);break;
        case QUEUE_JOB_SIGNAL: fence_signal(job->fence,job->fence_value);break;
        case QUEUE_JOB_PRESENT: queue_publish_present(queue,job->has_plane,job->token,job->present_address);break;
        }
        queue_job_free(job);
    }
}

static void PE_MS_ABI queue_execute_command_lists_x(
    struct xbox_command_queue *queue,uint32_t count,
    struct xbox_command_list *const *lists,uint64_t frame_token,uint32_t flags)
{
    (void)flags;
    if(count&&!lists)PATCH_ABORT();
    if(!count)return;
    struct queue_job *job=calloc(1,sizeof(*job));
    if(!job)PATCH_ABORT();
    job->kind=QUEUE_JOB_EXECUTE;job->count=count;job->token=frame_token;
    if(count>4096)goto fail;
    job->bytes=sizeof(*job)+(size_t)count*sizeof(*job->lists);
    job->lists=calloc(count,sizeof(*job->lists));
    if(!job->lists)goto fail;
    for(uint32_t i=0;i<count;i++){
        struct xbox_command_list *src=lists[i];
        struct queue_submission_list *dst=job->lists+i;
        if(!src)goto fail;
        dst->origin=src;dst->type=src->desc.type;dst->closed=src->closed;
        dst->draw_count=src->graphics.draw_count;dst->dispatch_count=src->graphics.dispatch_count;dst->indirect_count=src->graphics.indirect_count;
        dst->allocator=src->allocator;if(dst->allocator)com_add_ref(&dst->allocator->base);
        if(src->write_count){
            if(src->write_count>SIZE_MAX/sizeof(*dst->writes))goto fail;
            size_t bytes=src->write_count*sizeof(*dst->writes);
            if(bytes>512u*1024u*1024u-job->bytes)goto fail;
            dst->writes=malloc(bytes);if(!dst->writes)goto fail;job->bytes+=bytes;
            memcpy(dst->writes,src->writes,src->write_count*sizeof(*dst->writes));dst->write_count=src->write_count;
        }
        const struct ui_debug_buffer *b=&src->ui_recorded;
        if(b->count){
            size_t bytes=b->count*sizeof(*b->vertices);
            if(bytes>512u*1024u*1024u-job->bytes||b->image_bytes>512u*1024u*1024u-job->bytes-bytes)goto fail;
            dst->ui_recorded.vertices=malloc(bytes);if(!dst->ui_recorded.vertices)goto fail;
            dst->ui_recorded.capacity=b->count;job->bytes+=bytes+b->image_bytes;
            memcpy(dst->ui_recorded.vertices,b->vertices,bytes);
            ui_debug_vertices_retain(b->vertices,b->count);dst->ui_recorded.count=b->count;dst->ui_recorded.image_bytes=b->image_bytes;
        }
        if(src->video_recorded_count>UI_DEBUG_MAX_VIDEO_DRAWS)goto fail;
        dst->video_recorded_count=src->video_recorded_count;
        memcpy(dst->video_recorded,src->video_recorded,src->video_recorded_count*sizeof(*src->video_recorded));
    }
    if(!queue_enqueue(queue,job))goto fail;
    return;
fail:
    queue_job_free(job);fprintf(stderr,"D3D12 queue submission snapshot/enqueue failed\n");PATCH_ABORT();
}

static uint32_t PE_MS_ABI command_list_get_type(
    struct xbox_command_list *list)
{
    return list->desc.type;
}

static void PE_MS_ABI command_list_ia_set_primitive_topology(
    struct xbox_command_list *list,
    uint32_t topology)
{
    list->primitive_topology = topology;

    log_info(
        "D3D12CommandList::IASetPrimitiveTopology: "
        "caller=%p list=%p topology=%u",
        __builtin_return_address(0),
        (void *)list,
        topology
    );
}

static void PE_MS_ABI command_list_rs_set_shading_rate(
    struct xbox_command_list *list,
    uint32_t rate,
    const uint32_t *combiners)
{
    list->shading_rate = rate;

    list->shading_rate_combiners[0] =
        combiners ? combiners[0] : 0;

    list->shading_rate_combiners[1] =
        combiners ? combiners[1] : 0;

    log_info(
        "D3D12CommandList::RSSetShadingRate: "
        "caller=%p list=%p rate=0x%x "
        "combiners=[%u, %u]",
        __builtin_return_address(0),
        (void *)list,
        rate,
        list->shading_rate_combiners[0],
        list->shading_rate_combiners[1]
    );
}

static void PE_MS_ABI command_list_set_pipeline_state(
    struct xbox_command_list *list,
    void *pipeline_state)
{
    list->pipeline_state = pipeline_state;

    log_info(
        "D3D12CommandList::SetPipelineState: "
        "caller=%p list=%p pipeline=%p",
        __builtin_return_address(0),
        (void *)list,
        pipeline_state
    );
}

static void PE_MS_ABI command_list_set_graphics_root_signature(
    struct xbox_command_list *list,
    struct xbox_root_signature *signature)
{
    if (list->graphics_root_signature != signature)
        memset(list->graphics.graphics, 0, sizeof(list->graphics.graphics));
    list->graphics_root_signature = signature;

    log_info(
        "D3D12CommandList::SetGraphicsRootSignature: "
        "caller=%p list=%p signature=%p",
        __builtin_return_address(0),
        (void *)list,
        (void *)signature
    );
}


/* Console slot mapping: 0-27 match PC; 32-55 correspond to PC 28-51.
 * See XCL HANDOFF.md (real::console_remap). These discovery handlers retain
 * state or log arguments only; they do not execute graphics/compute work. */
static void ui_snapshot_draw(const struct xbox_command_list *list,
    uint32_t kind, uint32_t count, uint32_t first,
    const void *indices, size_t index_bytes,
    const void *vertices, size_t vertex_bytes);

static void shader_dump_draw(const struct xbox_command_list *list, const void *caller,
                             const char *kind, uint32_t count, uint32_t instances,
                             uint32_t first, int32_t base, uint32_t first_instance);
static void ui_debug_capture_stream(struct xbox_command_list *,uint32_t,uint32_t,uint32_t,uint32_t);
static void ui_debug_capture_tint(struct xbox_command_list *list, uint32_t count,
                                  uint32_t instances, uint32_t first, uint32_t first_instance);

static bool yuv_debug_pipeline_supported(const void *pipeline);
static void ui_debug_capture_blit(struct xbox_command_list *list,uint32_t count,
    uint32_t instances,uint32_t first,uint32_t first_instance);

static void yuv_debug_record_draw(struct xbox_command_list *list, uint32_t vertices,
    uint32_t instances, uint32_t first_vertex, uint32_t first_instance)
{
    const char *enabled = getenv("LOADER_D3D12_YUV_PREVIEW");
    if (enabled && !strcmp(enabled,"0")) return;
    if (!yuv_debug_pipeline_supported(list->pipeline_state)) return;
    const struct discovery_buffer_view *vb=&list->graphics.vertex_buffers[0];
    if (list->closed || vertices!=4 || instances!=1 || first_instance ||
        list->primitive_topology!=5 || list->video_recorded_count>=UI_DEBUG_MAX_VIDEO_DRAWS ||
        vb->stride_or_format!=24 || !vb->address || (uint64_t)first_vertex+4>vb->size/24u) {
        static atomic_uint rejected;
        unsigned n=atomic_fetch_add_explicit(&rejected,1,memory_order_relaxed)+1;
        if (n<=8 || !(n&(n-1))) log_warn("YUV preview draw rejected: vertices=%u instances=%u topology=%u stride=%u hits=%u",vertices,instances,list->primitive_topology,vb->stride_or_format,n);
        return;
    }
    struct yuv_debug_record r={.vb=*vb,.first_vertex=first_vertex,
        .write_before=list->write_count,.ui_before=list->ui_recorded.count};
    for (unsigned i=0;i<DISCOVERY_ROOT_SLOTS;++i) {
        const struct discovery_root_binding *b=&list->graphics.graphics[i];
        if (b->kind==DISCOVERY_ROOT_TABLE && b->address) r.tables[r.table_count++]=b->address;
    }
    if (!r.table_count) {
        static atomic_uint missing;
        unsigned n=atomic_fetch_add_explicit(&missing,1,memory_order_relaxed)+1;
        if (n<=8 || !(n&(n-1))) log_warn("YUV preview draw rejected: no root descriptor table (hits=%u)",n);
        return;
    }
    list->video_recorded[list->video_recorded_count++]=r;
}

static void PE_MS_ABI command_list_draw_instanced(
    struct xbox_command_list *list, uint32_t vertices, uint32_t instances,
    uint32_t first_vertex, uint32_t first_instance)
{
    ++list->graphics.draw_count;
    shader_dump_draw(list, __builtin_return_address(0), "draw", vertices, instances, first_vertex, 0, first_instance);
    size_t ui_first=list->ui_recorded.count;
    ui_debug_capture_tint(list, vertices, instances, first_vertex, first_instance);
    ui_debug_capture_blit(list,vertices,instances,first_vertex,first_instance);
    ui_debug_capture_stream(list,vertices,instances,first_vertex,first_instance);
    ui_mark_draw(list,ui_first);
    yuv_debug_record_draw(list, vertices, instances, first_vertex, first_instance);
    log_info("D3D12CommandList::DrawInstanced: caller=%p list=%p vertices=%u instances=%u first_vertex=%u first_instance=%u topology=%u pipeline=%p (discovery only)",
             __builtin_return_address(0), (void *)list, vertices, instances,
             first_vertex, first_instance, list->primitive_topology, list->pipeline_state);
    if (vertices == 3 && instances == 1 && first_instance == 0 &&
        (uintptr_t)__builtin_return_address(0) == UINT64_C(0x1400bff06))
        ui_snapshot_draw(list, 0, vertices, first_vertex, NULL, 0, NULL, 0);
}

/* Prototype: signature of the confirmed vector UI pipeline, not a general
 * shader interpreter. The batched shader uses an 8-bit transform selector. */
enum ui_cpu_shader_id { UI_CPU_UNKNOWN, UI_CPU_TINT, UI_CPU_VECTOR_BATCHED,
    UI_CPU_VECTOR_SINGLE, UI_CPU_TEXTURE_RGBA, UI_CPU_TEXTURE_ALPHA,
    UI_CPU_TEXTURE_DITHER, UI_CPU_TEXTURE_MODULATE, UI_CPU_TEXTURE_SRGB, UI_CPU_BINK, UI_CPU_STREAM_CLEAR, UI_CPU_STREAM_CALIBRATION };
static enum ui_cpu_shader_id ui_cpu_identify(const void *p);
static void ui_debug_capture_textured(struct xbox_command_list *list, uint32_t count,
    uint32_t instances,uint32_t first,int32_t base,uint32_t first_instance,
    enum ui_cpu_shader_id shader);

struct ui_debug_guest_vertex {
    uint32_t color, attributes;
    float x, y;
};
_Static_assert(sizeof(struct ui_debug_guest_vertex) == 16, "UI vertex ABI");

/* Log early and then at powers of two to avoid flooding the render loop. */
static void ui_debug_rejected(const char *reason, uint32_t count)
{
    static atomic_uint failures;
    unsigned n = atomic_fetch_add_explicit(&failures, 1, memory_order_relaxed) + 1;
    if (n <= 16 || (n && !(n & (n - 1)))) {
        log_warn("UI preview rejected: %s indices=%u hits=%u", reason, count, n);
        const char *debug=getenv("LOADER_UI_SHADER_DEBUG");
        if(debug&&!strcmp(debug,"1"))fprintf(stderr,"UI shader capture rejected: %s indices=%u hits=%u\n",reason,count,n);
    }
}

/* Decoded from the captured native GFX10 VS/PS pair (parts 4 and 2).
 * VS: COLOR0 = RGBA8_UNORM at +0; coverage = UNORM8 at +7;
 * +6 selects a 64-byte record. Its first two float4s are additive
 * and multiplicative RGBA transforms, followed by two position rows.
 * PS: rgb = saturate(C.rgb * mul.rgb + add.rgb);
 *     a   = saturate(C.a * mul.a + add.a) * coverage.
 * There is no image_sample in this indexed shader. The native backend
 * executes the position transform and interpolated pixel shader on the GPU.
 * Blend modes are selected from the observed guest pipeline state.
 */
static float ui_shader_saturate(float v)
{
    return fminf(1.0f, fmaxf(0.0f, v));
}

static bool ui_shader_vertex(const struct ui_debug_guest_vertex *v,
                             const float m[16], struct ui_debug_vertex *out)
{
    for (unsigned i = 0; i < 16; ++i)
        if (!isfinite(m[i])) return false;
    if (!isfinite(v->x) || !isfinite(v->y)) return false;
    float x = fmaf(v->y, m[9], v->x * m[8]) + m[11];
    float y = fmaf(v->y, m[13], v->x * m[12]) + m[15];
    if (!isfinite(x) || !isfinite(y) || x < -16 || x > 16 || y < -16 || y > 16)
        return false;
    float c[4];
    for (unsigned i = 0; i < 4; ++i) {
        float component = ((v->color >> (i * 8)) & 255u) / 255.0f;
        c[i] = component;
    }
    float coverage = (v->attributes >> 24) / 255.0f;
    *out = (struct ui_debug_vertex){
        .x = (x + 1.0f) * 0.5f, .y = (1.0f - y) * 0.5f,
        .r = c[0], .g = c[1], .b = c[2], .a = c[3],
        .coverage=coverage,.opacity=1,.mode=UI_DEBUG_SHADER_VECTOR,
        .gpu_indexed=true,.gpu_transform=true,.guest_xy={v->x,v->y},
    };
    memcpy(out->position_rows,m+8,8*sizeof(float));
    memcpy(out->add,m,4*sizeof(float)); memcpy(out->mul,m+4,4*sizeof(float));
    return true;
}

/* Capture only supported linear mip-0 image views. Never treat tiled or
 * compressed memory as linear. Expand the hardware destination selectors. */
/* Content-checked cache: guest memory may be rewritten directly, so a VA
 * alone is never sufficient. Keep the raw bytes and compare before decoding.
 * Cache owns one reference; frames/SDL own independent references. */
#define UI_IMAGE_CACHE_SLOTS 32u
#define UI_IMAGE_CACHE_BYTES (128u*1024u*1024u)
static pthread_mutex_t ui_image_cache_lock=PTHREAD_MUTEX_INITIALIZER;
static struct ui_image_cache_entry {
    struct xbox_device *device; uint32_t descriptor[8]; bool rbplus;
    uint8_t *raw; size_t raw_size, bytes; uint64_t stamp;
    struct ui_debug_image *image;
} ui_image_cache[UI_IMAGE_CACHE_SLOTS];
static size_t ui_image_cache_bytes;
static uint64_t ui_image_cache_clock;
static void ui_image_cache_evict(unsigned i)
{
    struct ui_image_cache_entry *e=&ui_image_cache[i];
    if(!e->image)return;
    ui_image_cache_bytes-=e->bytes;free(e->raw);ui_debug_image_release(e->image);
    *e=(struct ui_image_cache_entry){0};
}
static struct ui_debug_image *ui_image_cache_get(struct xbox_device *device,const uint32_t d[8],bool rbplus,const uint8_t *raw,size_t n)
{
    struct ui_debug_image *im=NULL;
    pthread_mutex_lock(&ui_image_cache_lock);
    for(unsigned i=0;i<UI_IMAGE_CACHE_SLOTS;++i){struct ui_image_cache_entry *e=&ui_image_cache[i];
        if(e->image&&e->device==device&&e->rbplus==rbplus&&e->raw_size==n&&!memcmp(e->descriptor,d,32)&&!memcmp(e->raw,raw,n)){
            e->stamp=++ui_image_cache_clock;im=e->image;atomic_fetch_add_explicit(&im->refs,1,memory_order_relaxed);break;
        }
    }
    pthread_mutex_unlock(&ui_image_cache_lock);return im;
}
static void ui_image_cache_put(struct xbox_device *device,const uint32_t d[8],bool rbplus,uint8_t *raw,size_t n,struct ui_debug_image *im)
{
    size_t bytes=n+sizeof(*im)+(size_t)im->width*im->height*4;
    if(bytes>UI_IMAGE_CACHE_BYTES){free(raw);return;}
    pthread_mutex_lock(&ui_image_cache_lock);
    unsigned slot;
    for(;;){
        unsigned empty=UI_IMAGE_CACHE_SLOTS,oldest=0;uint64_t stamp=UINT64_MAX;
        for(unsigned i=0;i<UI_IMAGE_CACHE_SLOTS;++i){struct ui_image_cache_entry *e=&ui_image_cache[i];
            if(!e->image){empty=i;continue;}
            if(e->device==device&&e->rbplus==rbplus&&!memcmp(e->descriptor,d,32)){ui_image_cache_evict(i);empty=i;continue;}
            if(e->stamp<stamp){stamp=e->stamp;oldest=i;}
        }
        if(empty<UI_IMAGE_CACHE_SLOTS&&bytes<=UI_IMAGE_CACHE_BYTES-ui_image_cache_bytes){slot=empty;break;}
        ui_image_cache_evict(oldest);
    }
    struct ui_image_cache_entry *e=&ui_image_cache[slot];
    *e=(struct ui_image_cache_entry){.device=device,.rbplus=rbplus,.raw=raw,.raw_size=n,.bytes=bytes,.stamp=++ui_image_cache_clock,.image=im};
    memcpy(e->descriptor,d,32);atomic_fetch_add_explicit(&im->refs,1,memory_order_relaxed);ui_image_cache_bytes+=bytes;
    pthread_mutex_unlock(&ui_image_cache_lock);
}
static struct ui_debug_image *ui_image_reference(uint64_t va)
{
    struct ui_debug_image *im=calloc(1,sizeof(*im));if(im){atomic_init(&im->refs,1);im->address=va;}return im;
}
/* Non-XOR 2D address patterns from AMD AddrLib's GFX10 tables.
 * Positive entries select X bits, negative entries Y bits, zero is a byte
 * within the element. Mode 2 is 256B_D, mode 5 is 4KB_S. Preserve the
 * previous experimental 4-byte RB+ display variant (legacy opt-out).
 * A block-compressed texel block is an element, not a pixel. */
static unsigned ui_tile_offset(unsigned mode,unsigned bytes,bool rbplus,unsigned x,unsigned y)
{
    static const int8_t display[5][8]={
        {1,2,3,-2,-1,-3,4,-4}, {0,1,2,3,-1,-2,-3,4},
        {0,0,1,2,-1,-2,-3,3}, {0,0,0,1,-1,2,3,-2}, {0,0,0,0,1,-1,2,-2}};
    static const int8_t standard[5][12]={
        {1,2,3,4,-1,-2,-3,-4,-5,5,-6,6}, {0,1,2,3,-1,-2,-3,4,-4,5,-5,6},
        {0,0,1,2,-1,-2,-3,3,-4,4,-5,5}, {0,0,0,1,-1,-2,2,3,-3,4,-4,5},
        {0,0,0,0,-1,-2,1,2,-3,3,-4,4}};
    unsigned b=(unsigned)__builtin_ctz(bytes),n=mode==2?8:12,off=0;
    const int8_t *pat=mode==2?display[b]:standard[b];
    for(unsigned i=0;i<n;++i){int bit=pat[i];if(mode==2&&bytes==4&&rbplus&&i>=6)bit=pat[13-i];
        if(bit>0)off|=((x>>(bit-1))&1u)<<i;else if(bit<0)off|=((y>>(-bit-1))&1u)<<i;}
    return off;
}
static bool ui_bc_format(unsigned fmt,unsigned *bytes,unsigned *channels)
{
    if(fmt>=169&&fmt<=174){*bytes=fmt<=170?8:16;*channels=4;return true;}
    if(fmt==175||fmt==177){*bytes=fmt==175?8:16;*channels=fmt==175?1:2;return true;}
    return false;
}
static void ui_bc_alpha(const uint8_t *b,uint8_t out[16])
{
    unsigned t[8]={b[0],b[1]};
    if(t[0]>t[1])for(unsigned i=1;i<=6;++i)t[i+1]=((7-i)*t[0]+i*t[1])/7;
    else {for(unsigned i=1;i<=4;++i)t[i+1]=((5-i)*t[0]+i*t[1])/5;t[6]=0;t[7]=255;}
    uint64_t bits=0;for(unsigned i=0;i<6;++i)bits|=(uint64_t)b[i+2]<<(8*i);
    for(unsigned i=0;i<16;++i)out[i]=(uint8_t)t[(bits>>(3*i))&7];
}
static void ui_bc_color(const uint8_t *b,bool bc1,uint8_t out[16][4])
{
    unsigned c0=b[0]|b[1]<<8,c1=b[2]|b[3]<<8;uint8_t c[4][4]={{0}};
    unsigned q[2]={c0,c1};for(unsigned i=0;i<2;++i){unsigned r=q[i]>>11,g=(q[i]>>5)&63,bl=q[i]&31;c[i][0]=(r<<3)|(r>>2);c[i][1]=(g<<2)|(g>>4);c[i][2]=(bl<<3)|(bl>>2);c[i][3]=255;}
    bool four=!bc1||c0>c1;
    for(unsigned j=0;j<3;++j){c[2][j]=four?(2*c[0][j]+c[1][j])/3:(c[0][j]+c[1][j])/2;c[3][j]=four?(c[0][j]+2*c[1][j])/3:0;}c[2][3]=255;c[3][3]=four?255:0;
    uint32_t bits;memcpy(&bits,b+4,4);for(unsigned i=0;i<16;++i)memcpy(out[i],c[(bits>>(2*i))&3],4);
}
static void ui_bc_decode(unsigned fmt,const uint8_t *b,uint8_t out[16][4])
{
    if(fmt<=170){ui_bc_color(b,true,out);return;}
    if(fmt<=174){ui_bc_color(b+8,false,out);uint8_t alpha[16];
        if(fmt<=172)for(unsigned i=0;i<16;++i)alpha[i]=((b[i/2]>>(4*(i&1)))&15)*17;else ui_bc_alpha(b,alpha);
        for(unsigned i=0;i<16;++i)out[i][3]=alpha[i];
        return;}
    uint8_t r[16],g[16]={0};ui_bc_alpha(b,r);if(fmt==177)ui_bc_alpha(b+8,g);
    for(unsigned i=0;i<16;++i){out[i][0]=r[i];out[i][1]=g[i];out[i][2]=0;out[i][3]=255;}
}
static struct ui_debug_image *ui_capture_image(struct xbox_device *device,const uint32_t d[8])
{
    uint64_t va=((uint64_t)(d[1]&255)<<40)|((uint64_t)d[0]<<8);
    /* Render-target references are useful even when their CPU format is unsupported. */
    if((d[3]>>28)==9 && ui_target_lookup(va,NULL,NULL))return ui_image_reference(va);
    unsigned fmt=(d[1]>>20)&0x1ffu,channels=0,bytes=0,component=0;
    bool bc=ui_bc_format(fmt,&bytes,&channels);
    if(!bc)switch(fmt) {
    case 1: channels=1;bytes=1;component=1;break;
    case 8:case 11:channels=1;bytes=2;component=2;break;
    case 14:channels=2;bytes=2;component=1;break;
    case 56:case 130:channels=4;bytes=4;component=1;break;
    case 22:channels=1;bytes=4;component=4;break;
    case 64:channels=2;bytes=8;component=4;break;
    case 77:channels=4;bytes=16;component=4;break;
    case 29:channels=2;bytes=4;component=3;break;
    case 71:channels=4;bytes=8;component=3;break;
    default:return NULL;
    }
    unsigned width=(((d[2]&0x3fffu)<<2)|(d[1]>>30))+1,height=((d[2]>>14)&0x3fffu)+1;
    unsigned pitch=(d[4]&0x1fffu)+1;
    unsigned mode=(d[3]>>20)&31,first_mip=(d[3]>>12)&15;
    if((d[3]>>28)!=9 || !(d[2]&0x80000000u)||!va||width>8192||height>8192) return NULL;
    for(unsigned i=0;i<4;++i){unsigned sel=(d[3]>>(3*i))&7;if(sel>=2&&(sel<4||sel>=4+channels))return NULL;}
    const char *tile_opt=getenv("LOADER_UI_MICROTILE");
    bool rbplus=!tile_opt||strcmp(tile_opt,"legacy");
    bool tiled=(mode==2||mode==5)&&(!tile_opt||strcmp(tile_opt,"0"));
    static const unsigned tw[2][5]={{16,16,8,8,4},{64,64,32,32,16}},th[2][5]={{16,8,8,4,4},{64,32,32,16,16}};
    unsigned levels=((d[5]>>4)&15)+1;
    if(first_mip>=levels||levels>15||(mode&&!tiled)||(mode==5&&levels!=1)||(!tiled&&(levels!=1||first_mip||bc)))return ui_image_reference(va);
    unsigned b=(unsigned)__builtin_ctz(bytes),tile_w=tw[mode==5][b],tile_h=th[mode==5][b],tile_bytes=mode==5?4096:256;
    uint64_t offset=0;unsigned w=width,h=height,storage_w=width,storage_h=height;
    if(tiled){
        /* Encoder uses a smallest-level-first, independently padded chain. */
        for(unsigned m=0;m<levels;++m){
            unsigned ew=bc?(w+3)/4:w,eh=bc?(h+3)/4:h;
            if(m==first_mip){storage_w=w;storage_h=h;}
            if(m>first_mip)offset+=(uint64_t)((ew+tile_w-1)/tile_w)*((eh+tile_h-1)/tile_h)*tile_bytes;
            w=(w+1)/2;h=(h+1)/2;
        }
        /* Storage rounds odd mip dimensions up; logical dimensions down. */
        width=width>>first_mip;height=height>>first_mip;if(!width)width=1;if(!height)height=1;
    }
    unsigned ew=bc?(width+3)/4:width,eh=bc?(height+3)/4:height;
    unsigned sw=bc?(storage_w+3)/4:storage_w,sh=bc?(storage_h+3)/4:storage_h;
    size_t tile_columns=(sw+tile_w-1)/tile_w;
    uint64_t raw_bytes=tiled?(uint64_t)tile_columns*((sh+tile_h-1)/tile_h)*tile_bytes:(uint64_t)pitch*height*bytes;
    if((uint64_t)width*height*4>UI_DEBUG_MAX_PLANE_BYTES||(!tiled&&(pitch<width||(d[4]&~0x1fffu)))||raw_bytes>UI_DEBUG_MAX_PLANE_BYTES||offset>UINT64_MAX-va)return ui_image_reference(va);
    size_t n=(size_t)raw_bytes;
    uint8_t *raw=malloc(n);
    if(!raw)return NULL;
    pthread_mutex_lock(&page_mapping_lock);
    bool ok=gpu_memory_transfer_locked(device,va+offset,raw,n,false);
    pthread_mutex_unlock(&page_mapping_lock);
    if(!ok){free(raw);return ui_image_reference(va);}
    struct ui_debug_image *im=ui_image_cache_get(device,d,rbplus,raw,n);
    if(im){free(raw);return im;}
    im=malloc(sizeof(*im)+(size_t)width*height*4);
    if(!im){free(raw);return NULL;}
    atomic_init(&im->refs,1);im->address=va;im->width=width;im->height=height;
    /* Common RGBA8 identity view: use row copies, not float conversion. */
    if(!tiled&&fmt==56&&(d[3]&0xfff)==0xfac){
        for(unsigned y=0;y<height;++y)memcpy(im->pixels+(size_t)y*width*4,raw+(size_t)y*pitch*4,(size_t)width*4);
        ui_image_cache_put(device,d,rbplus,raw,n,im);return im;
    }
    if(bc){
        for(unsigned by=0;by<eh;++by)for(unsigned bx=0;bx<ew;++bx){
            size_t pos=((size_t)(by/tile_h)*tile_columns+bx/tile_w)*tile_bytes+ui_tile_offset(mode,bytes,rbplus,bx,by);
            uint8_t block[16][4];ui_bc_decode(fmt,raw+pos,block);
            for(unsigned y=0;y<4&&by*4+y<height;++y)for(unsigned x=0;x<4&&bx*4+x<width;++x)for(unsigned c=0;c<4;++c){
                unsigned sel=(d[3]>>(3*c))&7;unsigned z=sel==1?255:sel>=4?block[y*4+x][sel-4]:0;
                if((fmt==170||fmt==172||fmt==174)&&sel>=4&&sel<=6){float f=z/255.f;z=(unsigned)((f<=0.04045f?f/12.92f:powf((f+0.055f)/1.055f,2.4f))*255.f+0.5f);}
                im->pixels[((size_t)(by*4+y)*width+bx*4+x)*4+c]=(uint8_t)z;
            }
        }
    }else for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x){
        size_t pos=tiled?((size_t)(y/tile_h)*tile_columns+x/tile_w)*tile_bytes+ui_tile_offset(mode,bytes,rbplus,x,y):((size_t)y*pitch+x)*bytes;
        for(unsigned c=0;c<4;++c){unsigned sel=(d[3]>>(3*c))&7;float v=0;
            if(sel==1)v=1;
            else if(sel>=4){const uint8_t *src=raw+pos+(sel-4)*(component==3?2:component);
                if(component==1){if(fmt!=130||sel==7){im->pixels[((size_t)y*width+x)*4+c]=*src;continue;}v=*src/255.f;}
                else if(component==2){uint16_t z;memcpy(&z,src,2);v=z/65535.f;}
                else if(component==3){uint16_t z;memcpy(&z,src,2);unsigned e=(z>>10)&31,m=z&1023;v=e==31?0:ldexpf(e?1.f+m/1024.f:m/1024.f,e?(int)e-15:-14);if(z&0x8000)v=-v;}
                else memcpy(&v,src,4);
                if(fmt==130&&sel<=6)v=v<=0.04045f?v/12.92f:powf((v+0.055f)/1.055f,2.4f);
            }
            im->pixels[((size_t)y*width+x)*4+c]=(uint8_t)(ui_shader_saturate(v)*255.f+0.5f);
        }
    }
    ui_image_cache_put(device,d,rbplus,raw,n,im);return im;
}

/* Share byte-identical snapshots within the recording, not just identical
 * guest addresses: dynamic atlas updates must remain visible. */
static size_t ui_share_snapshot(struct ui_debug_buffer *buf,struct ui_debug_image **image)
{
    struct ui_debug_image *im=*image;if(!im)return 0;
    size_t bytes=(size_t)im->width*im->height*4;
    unsigned owners=0;
    for(size_t i=buf->count;i>0&&owners<64;){
        const struct ui_debug_vertex *v=buf->vertices+--i;if(!v->image_owner)continue;++owners;
        struct ui_debug_image *candidates[2]={v->image,v->image2};
        for(unsigned k=0;k<2;++k){struct ui_debug_image *old=candidates[k];
            if(old&&old->address==im->address&&old->width==im->width&&old->height==im->height&&(old==im||!bytes||!memcmp(old->pixels,im->pixels,bytes))){
                atomic_fetch_add_explicit(&old->refs,1,memory_order_relaxed);ui_debug_image_release(im);*image=old;return 0;
            }
        }
    }
    return bytes;
}

static bool ui_capture_constants(struct xbox_device *device,uint64_t table,unsigned offset,float *out,unsigned count)
{
    uint32_t d[4];
    if(!table||table>UINT64_MAX-offset||!page_mapping_read(d,table+offset,sizeof(d))) return false;
    pthread_mutex_lock(&page_mapping_lock);
    bool ok=yuv_debug_cb_read(device,d,0,out,count*sizeof(float));
    pthread_mutex_unlock(&page_mapping_lock);
    if(!ok) return false;
    for(unsigned i=0;i<count;++i) if(!isfinite(out[i])) return false;
    return true;
}

/* Shader-specific indexed UI layouts derived from the native VS/PS pairs.
 * The dither shader uses a separate array-noise resource; until that layout
 * is decoded the base RGBA equation is rendered without the noise term. */
static void ui_debug_capture_textured(struct xbox_command_list *list,uint32_t count,
    uint32_t instances,uint32_t first,int32_t base,uint32_t first_instance,enum ui_cpu_shader_id shader)
{
    const struct discovery_graphics_state *g=&list->graphics;
    const struct discovery_buffer_view *ib=&g->index_buffer,*vb=&g->vertex_buffers[0];
    const struct discovery_root_binding *root=&g->graphics[0];
    bool alpha=shader==UI_CPU_TEXTURE_ALPHA,dither=shader==UI_CPU_TEXTURE_DITHER;
    unsigned stride=alpha?20:12, image_offset=dither?32:0, cb_offset=dither?64:32;
    if(list->closed||!count||count%3||count>UI_DEBUG_MAX_VERTICES||instances!=1||first_instance||list->primitive_topology!=4||!g->has_index_buffer||ib->stride_or_format!=57||vb->stride_or_format!=stride||root->kind!=DISCOVERY_ROOT_TABLE||!root->address||!g->viewport_count||(uint64_t)first+count>ib->size/2||ib->address>UINT64_MAX-(uint64_t)first*2) { ui_debug_rejected("textured UI bindings",count);return; }
    struct xbox_device *device=(struct xbox_device *)list->base.parent;
    float m[24]; uint32_t desc[8];
    if(!ui_capture_constants(device,root->address,cb_offset,m,alpha?16:24)||!page_mapping_read(desc,root->address+image_offset,sizeof(desc))) { ui_debug_rejected("textured UI constants/descriptor",count);return; }
    uint16_t *ids=malloc((size_t)count*2); uint8_t *raw=NULL; struct ui_debug_vertex *decoded=NULL; struct ui_debug_image *im=NULL;
    const char *failure="textured UI indices";
    if(!ids||!page_mapping_read(ids,ib->address+(uint64_t)first*2,(size_t)count*2)) goto done;
    uint32_t min=UINT32_MAX,max=0;
    for(uint32_t i=0;i<count;++i) { int64_t id=(int64_t)ids[i]+base; if(id<0||(uint64_t)id>=vb->size/stride) goto done; if((uint32_t)id<min) min=(uint32_t)id; if((uint32_t)id>max) max=(uint32_t)id; }
    size_t n=(size_t)max-min+1;
    failure="textured UI vertex read";
    if(vb->address>UINT64_MAX-(uint64_t)min*stride) goto done;
    raw=malloc(n*stride); decoded=calloc(count,sizeof(*decoded));
    if(!raw||!decoded||!page_mapping_read(raw,vb->address+(uint64_t)min*stride,n*stride)) goto done;
    for(uint32_t i=0;i<count;++i) {
        const uint8_t *p=raw+((size_t)((int64_t)ids[i]+base-min))*stride;
        float x,y,u,v; memcpy(&x,p+(alpha?12:4),4); memcpy(&y,p+(alpha?16:8),4);
        struct ui_debug_vertex *q=&decoded[i];
        q->gpu_indexed=true;q->gpu_transform=true;q->gpu_index=ids[i];
        q->guest_xy[0]=x;q->guest_xy[1]=y;memcpy(q->position_rows,m+8,sizeof(q->position_rows));
        q->x=(fmaf(y,m[9],x*m[8])+m[11]+1)*0.5f;
        q->y=(1-(fmaf(y,m[13],x*m[12])+m[15]))*0.5f;
        q->opacity=1; q->coverage=1;
        if(alpha) {
            memcpy(&u,p+4,4); memcpy(&v,p+8,4);
            q->r=fmaf(p[0]/255.f,m[4],m[0]);q->g=fmaf(p[1]/255.f,m[5],m[1]);q->b=fmaf(p[2]/255.f,m[6],m[2]);q->a=fmaf(p[3]/255.f,m[7],m[3]);
            q->mode=UI_DEBUG_SHADER_ALPHA;
        } else {
            u=fmaf(y,m[17],x*m[16])+m[19]; v=fmaf(y,m[21],x*m[20])+m[23];
            q->coverage=p[3]/255.f; q->r=q->g=q->b=q->a=1;
            memcpy(q->add,m,4*sizeof(float));memcpy(q->mul,m+4,4*sizeof(float));
            q->mode=dither?UI_DEBUG_SHADER_DITHER:UI_DEBUG_SHADER_RGBA;
        }
        q->u=u;q->v=v;
        failure="textured UI invalid vertices";
        if(!isfinite(q->x)||!isfinite(q->y)||!isfinite(u)||!isfinite(v)||fabsf(q->x)>16||fabsf(q->y)>16) goto done;
    }
    const char *snapshot=getenv("LOADER_UI_SHADER_DEBUG");
    if(snapshot&&!strcmp(snapshot,"1"))ui_snapshot_draw(list,3,count,first,ids,(size_t)count*2,raw,n*stride);
    failure="textured UI image (linear R8/RGBA8 mip0 only)";
    im=ui_capture_image(device,desc);
    if(!im || !im->width) {
        static pthread_mutex_t reject_lock=PTHREAD_MUTEX_INITIALIZER;
        static uint64_t keys[32];static unsigned used;
        uint64_t key=((uint64_t)shader<<32)|((uint64_t)((desc[1]>>20)&511)<<16)|(desc[3]>>12);
        const char *debug=getenv("LOADER_UI_SHADER_DEBUG");
        if(debug&&!strcmp(debug,"1")){pthread_mutex_lock(&reject_lock);unsigned i;for(i=0;i<used;++i)if(keys[i]==key)break;
            if(i==used&&used<32){keys[used++]=key;fprintf(stderr,"UI shader %u unsupported image descriptor:", (unsigned)shader);for(unsigned j=0;j<8;++j)fprintf(stderr," %08x",desc[j]);fputc('\n',stderr);}pthread_mutex_unlock(&reject_lock);}
        if(!im)goto done;
    }
    failure="textured UI capacity";
    size_t image_bytes=ui_share_snapshot(&list->ui_recorded,&im);
    if(image_bytes>UI_DEBUG_MAX_FRAME_VIDEO_BYTES-list->ui_recorded.image_bytes||!ui_debug_reserve(&list->ui_recorded,count)) goto done;
    list->ui_recorded.image_bytes+=image_bytes;
    for(uint32_t i=0;i<count;++i) decoded[i].image=im;
    decoded[0].image_owner=true;
    memcpy(list->ui_recorded.vertices+list->ui_recorded.count,decoded,(size_t)count*sizeof(*decoded));
    list->ui_recorded.count+=count; im=NULL; failure=NULL;
 done:
    if(failure) ui_debug_rejected(failure,count);
    ui_debug_image_release(im);free(decoded);free(raw);free(ids);
}

static void ui_debug_capture(struct xbox_command_list *list, uint32_t count,
                             uint32_t instances, uint32_t first,
                             int32_t base, uint32_t first_instance)
{
    const struct discovery_graphics_state *g = &list->graphics;
    const struct discovery_buffer_view *ib = &g->index_buffer;
    const struct discovery_buffer_view *vb = &g->vertex_buffers[0];
    const struct discovery_root_binding *root = &g->graphics[0];
    enum ui_cpu_shader_id shader=ui_cpu_identify(list->pipeline_state);
    const char *debug=getenv("LOADER_UI_SHADER_DEBUG");
    if(debug&&!strcmp(debug,"1")) {
        static atomic_uint seen;
        unsigned mask=1u<<(unsigned)shader;
        if(!(atomic_fetch_or_explicit(&seen,mask,memory_order_relaxed)&mask))
            fprintf(stderr,"UI shader dispatched: id=%u pso=%p stride=%u\n",(unsigned)shader,list->pipeline_state,vb->stride_or_format);
    }
    if(shader==UI_CPU_TEXTURE_RGBA || shader==UI_CPU_TEXTURE_ALPHA || shader==UI_CPU_TEXTURE_DITHER) {
        ui_debug_capture_textured(list,count,instances,first,base,first_instance,shader); return;
    }
    if (list->closed || !count || count % 3 ||
        instances != 1 || first_instance != 0 ||
        list->primitive_topology != 4 || !g->has_index_buffer ||
        ib->stride_or_format != 57 || vb->stride_or_format != 16 ||
        root->kind != DISCOVERY_ROOT_TABLE || !root->address ||
        !g->viewport_count || (shader!=UI_CPU_VECTOR_BATCHED && shader!=UI_CPU_VECTOR_SINGLE)) {
        ui_debug_rejected("pipeline or binding state", count);
        return;
    }
    if ((uint64_t)first + count > ib->size / 2u || count > UI_DEBUG_MAX_VERTICES ||
        ib->address > UINT64_MAX - (uint64_t)first * 2u ||
        root->address > UINT64_MAX - 16u) {
        ui_debug_rejected("buffer bounds", count);
        return;
    }

    /* Read the buffer descriptor, not a fixed offset from the table. */
    uint64_t header;
    if (!page_mapping_read(&header, root->address, sizeof(header)) ||
        !(header & UINT64_C(0xffffffffffff))) {
        ui_debug_rejected("descriptor header", count);
        return;
    }

    const char *failure = "index read/allocation";
    uint16_t *ids = malloc((size_t)count * sizeof(*ids));
    struct ui_debug_guest_vertex *raw = NULL;
    struct ui_debug_vertex *decoded = NULL;
    if (!ids || !page_mapping_read(ids, ib->address + (uint64_t)first * 2u,
                                  (size_t)count * sizeof(*ids))) goto out;
    uint32_t min_id=UINT32_MAX,max_id=0;
    for(uint32_t j=0;j<count;++j){int64_t id=(int64_t)ids[j]+base;if(id<0||(uint64_t)id>=vb->size/sizeof(*raw))goto out;
        if((uint32_t)id<min_id)min_id=(uint32_t)id;if((uint32_t)id>max_id)max_id=(uint32_t)id;}
    size_t n=(size_t)max_id-min_id+1;
    failure="vertex read/allocation";
    if(vb->address>UINT64_MAX-(uint64_t)min_id*sizeof(*raw))goto out;
    raw=malloc(n*sizeof(*raw));decoded=calloc(n,sizeof(*decoded));
    if(!raw||!decoded||!page_mapping_read(raw,vb->address+(uint64_t)min_id*sizeof(*raw),n*sizeof(*raw)))goto out;
    for(uint32_t j=0;j<count;++j)ids[j]=(uint16_t)((int64_t)ids[j]+base-min_id);
    uint32_t cb_desc[4];
    if(!page_mapping_read(cb_desc,root->address,sizeof(cb_desc)))goto out;
    struct xbox_device *device=(struct xbox_device *)list->base.parent;
    float transforms[256][16];bool loaded[256]={0};
    unsigned cb_stride=(cb_desc[1]>>16)&0x3fffu;
    uint64_t cb_bytes=(uint64_t)cb_desc[2]*(cb_stride?cb_stride:1);
    for(uint32_t j=0;j<count;++j){
        uint16_t id=ids[j];if(decoded[id].opacity==1)continue;
        const struct ui_debug_guest_vertex *v=&raw[id];
        unsigned k=shader==UI_CPU_VECTOR_SINGLE?0:(v->attributes>>16)&255u;
        failure="transform read";
        if(!loaded[k]){
            if((uint64_t)(k+1)*64>cb_bytes)goto out;
            pthread_mutex_lock(&page_mapping_lock);
            bool ok=yuv_debug_cb_read(device,cb_desc,k*64u,transforms[k],64);
            pthread_mutex_unlock(&page_mapping_lock);
            if(!ok)goto out;loaded[k]=true;
        }
        failure="invalid UI shader inputs";
        if(!ui_shader_vertex(v,transforms[k],&decoded[id]))goto out;
    }
    const char *capture=getenv("LOADER_UI_SHADER_DEBUG");
    if(capture&&!strcmp(capture,"1"))ui_snapshot_draw(list,count>=100?2u:1u,count,first,ids,(size_t)count*sizeof(*ids),raw,n*sizeof(*raw));
    failure = "recording capacity";
    if (!ui_debug_reserve(&list->ui_recorded, count)) goto out;
    failure = NULL;
    for (uint32_t j = 0; j < count; j+=3) {
        struct ui_debug_vertex tri[3]={decoded[ids[j]],decoded[ids[j+1]],decoded[ids[j+2]]};
        for(unsigned k=0;k<3;k++)tri[k].gpu_index=ids[j+k];
        if (shader==UI_CPU_VECTOR_SINGLE) {
            /* Constant transforms: PS uses flat attributes for add/mul. */
            for(unsigned i=1;i<3;++i) { memcpy(tri[i].add,tri[0].add,sizeof(tri[i].add)); memcpy(tri[i].mul,tri[0].mul,sizeof(tri[i].mul)); }
        }
        memcpy(list->ui_recorded.vertices+list->ui_recorded.count,tri,sizeof(tri));
        list->ui_recorded.count+=3;
    }
    static atomic_uint successful_captures;
    unsigned hit = atomic_fetch_add_explicit(&successful_captures, 1, memory_order_relaxed) + 1;
    if (hit <= 8 || (hit && !(hit & (hit - 1))))
        log_info("UI preview capture: indices=%u total_vertices=%zu hits=%u",
                 count, list->ui_recorded.count, hit);
out:
    if (failure) ui_debug_rejected(failure, count);
    free(decoded);
    free(raw);
    free(ids);
}

static void PE_MS_ABI command_list_draw_indexed_instanced(
    struct xbox_command_list *list, uint32_t indices, uint32_t instances,
    uint32_t first_index, int32_t base_vertex, uint32_t first_instance)
{
    ++list->graphics.draw_count;
    shader_dump_draw(list, __builtin_return_address(0), "indexed", indices, instances, first_index, base_vertex, first_instance);
    log_info("D3D12CommandList::DrawIndexedInstanced: caller=%p list=%p indices=%u instances=%u first_index=%u base_vertex=%d first_instance=%u topology=%u pipeline=%p (discovery only)",
             __builtin_return_address(0), (void *)list, indices, instances,
             first_index, base_vertex, first_instance, list->primitive_topology, list->pipeline_state);
    /* Hash-based identification, independent of guest code addresses. */
    enum ui_cpu_shader_id shader=ui_cpu_identify(list->pipeline_state);
    size_t ui_first=list->ui_recorded.count;
    if(shader==UI_CPU_VECTOR_BATCHED||shader==UI_CPU_VECTOR_SINGLE||shader==UI_CPU_TEXTURE_RGBA||shader==UI_CPU_TEXTURE_ALPHA||shader==UI_CPU_TEXTURE_DITHER)
        ui_debug_capture(list, indices, instances, first_index, base_vertex, first_instance);
    ui_mark_draw(list,ui_first);
}

static void PE_MS_ABI command_list_dispatch(
    struct xbox_command_list *list, uint32_t x, uint32_t y, uint32_t z)
{
    ++list->graphics.dispatch_count;
    shader_dump_draw(list, __builtin_return_address(0), "dispatch_xyz", x, y, z, 0, 0);
    log_info("D3D12CommandList::Dispatch: caller=%p list=%p groups=[%u,%u,%u] pipeline=%p (discovery only)",
             __builtin_return_address(0), (void *)list, x, y, z, list->pipeline_state);
}

static void PE_MS_ABI command_list_rs_set_viewports(
    struct xbox_command_list *list, uint32_t count, const struct discovery_viewport *views)
{
    log_info("D3D12CommandList::RSSetViewports: caller=%p list=%p count=%u views=%p",
             __builtin_return_address(0), (void *)list, count, (const void *)views);
    if (count > DISCOVERY_VIEWPORTS || (count && !views))
        PATCH_ABORT();
    list->graphics.viewport_count = count;
    memset(list->graphics.viewports, 0, sizeof(list->graphics.viewports));
    if (count)
        memcpy(list->graphics.viewports, views, count * sizeof(*views));
    for (uint32_t i = 0; i < count; ++i)
        log_info("Viewport[%u]: xy=[%f,%f] size=[%f,%f] depth=[%f,%f]", i,
                 views[i].x, views[i].y, views[i].width, views[i].height,
                 views[i].min_depth, views[i].max_depth);
}

static void PE_MS_ABI command_list_rs_set_scissor_rects(
    struct xbox_command_list *list, uint32_t count, const struct d3d12_rect *rects)
{
    log_info("D3D12CommandList::RSSetScissorRects: caller=%p list=%p count=%u rects=%p",
             __builtin_return_address(0), (void *)list, count, (const void *)rects);
    if (count > DISCOVERY_VIEWPORTS || (count && !rects))
        PATCH_ABORT();
    list->graphics.scissor_count = count;
    memset(list->graphics.scissors, 0, sizeof(list->graphics.scissors));
    if (count)
        memcpy(list->graphics.scissors, rects, count * sizeof(*rects));
    for (uint32_t i = 0; i < count; ++i)
        log_info("Scissor[%u]: [%d,%d,%d,%d]", i, rects[i].left, rects[i].top,
                 rects[i].right, rects[i].bottom);
}

static void PE_MS_ABI command_list_om_set_blend_factor(
    struct xbox_command_list *list, const float *factor)
{
    for (unsigned i = 0; i < 4; ++i)
        list->graphics.blend_factor[i] = factor ? factor[i] : 1.0f;
    const float *f = list->graphics.blend_factor;
    log_info("D3D12CommandList::OMSetBlendFactor: caller=%p list=%p factor=[%f,%f,%f,%f]",
             __builtin_return_address(0), (void *)list, f[0], f[1], f[2], f[3]);
}

/* Newer Scarlett layout: slot 70 (older layout: slot 68). */
static void PE_MS_ABI command_list_om_set_depth_bounds_x(
    struct xbox_command_list *list, float min_depth, float max_depth)
{
    list->graphics.min_depth_bounds = min_depth;
    list->graphics.max_depth_bounds = max_depth;
    log_info("D3D12CommandList::OMSetDepthBoundsX: caller=%p list=%p min=%f max=%f (discovery only)",
             __builtin_return_address(0), (void *)list, min_depth, max_depth);
}

static void PE_MS_ABI command_list_om_set_stencil_ref(
    struct xbox_command_list *list, uint32_t ref)
{
    list->graphics.stencil_ref = ref;
    log_info("D3D12CommandList::OMSetStencilRef: caller=%p list=%p ref=%u",
             __builtin_return_address(0), (void *)list, ref);
}

static void PE_MS_ABI command_list_set_compute_root_signature(
    struct xbox_command_list *list, struct xbox_root_signature *signature)
{
    if (list->graphics.compute_root_signature != signature)
        memset(list->graphics.compute, 0, sizeof(list->graphics.compute));
    list->graphics.compute_root_signature = signature;
    log_info("D3D12CommandList::SetComputeRootSignature: caller=%p list=%p signature=%p",
             __builtin_return_address(0), (void *)list, (void *)signature);
}

static struct discovery_root_binding *command_list_root_binding(
    struct xbox_command_list *list, bool compute, uint32_t index,
    enum discovery_root_kind kind)
{
    if (index >= DISCOVERY_ROOT_SLOTS) {
        log_warn("Root parameter index out of bounds: %u", index);
        abort();
    }
    struct discovery_root_binding *binding = compute ?
        &list->graphics.compute[index] : &list->graphics.graphics[index];
    if (binding->kind != kind) {
        memset(binding, 0, sizeof(*binding));
        binding->kind = kind;
    }
    return binding;
}

static void command_list_root_address(struct xbox_command_list *list,
    bool compute, uint32_t index, uint64_t address, enum discovery_root_kind kind)
{
    command_list_root_binding(list, compute, index, kind)->address = address;
}

static void command_list_root_constants(struct xbox_command_list *list,
    bool compute, uint32_t index, uint32_t count, const void *values,
    uint32_t offset)
{
    if (offset > 64 || count > 64 - offset || (count && !values)) {
        log_err("Root constants: invalid index=%u offset=%u count=%u", index, offset, count);
        abort();
    }
    struct discovery_root_binding *binding = command_list_root_binding(
        list, compute, index, DISCOVERY_ROOT_CONSTANTS);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t value;
        memcpy(&value, (const uint8_t *)values + i * sizeof(value), sizeof(value));
        binding->constants[offset + i] = value;
        binding->constant_mask |= UINT64_C(1) << (offset + i);
        log_info("Root constant: %s parameter=%u offset=%u value=0x%x",
                 compute ? "compute" : "graphics", index, offset + i, value);
    }
}

static void PE_MS_ABI command_list_set_compute_root_descriptor_table(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetComputeRootDescriptorTable: caller=%p list=%p index=%u address=0x%llx",
             __builtin_return_address(0), (void *)list, index, (unsigned long long)address);
    command_list_root_address(list, true, index, address, DISCOVERY_ROOT_TABLE);
}

static void PE_MS_ABI command_list_set_compute_root_constant_buffer_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetComputeRootConstantBufferView: caller=%p list=%p index=%u address=0x%llx",
             __builtin_return_address(0), (void *)list, index, (unsigned long long)address);
    command_list_root_address(list, true, index, address, DISCOVERY_ROOT_CBV);
}

static void PE_MS_ABI command_list_set_compute_root_shader_resource_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetComputeRootShaderResourceView: caller=%p list=%p index=%u address=0x%llx",
             __builtin_return_address(0), (void *)list, index, (unsigned long long)address);
    command_list_root_address(list, true, index, address, DISCOVERY_ROOT_SRV);
}

static void PE_MS_ABI command_list_set_compute_root_unordered_access_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetComputeRootUnorderedAccessView: caller=%p list=%p index=%u address=0x%llx",
             __builtin_return_address(0), (void *)list, index, (unsigned long long)address);
    command_list_root_address(list, true, index, address, DISCOVERY_ROOT_UAV);
}

static void PE_MS_ABI command_list_set_compute_root_32bit_constant(
    struct xbox_command_list *list, uint32_t index, uint32_t value, uint32_t offset)
{
    log_info("D3D12CommandList::SetComputeRoot32BitConstant: caller=%p list=%p index=%u offset=%u",
             __builtin_return_address(0), (void *)list, index, offset);
    command_list_root_constants(list, true, index, 1, &value, offset);
}

static void PE_MS_ABI command_list_set_compute_root_32bit_constants(
    struct xbox_command_list *list, uint32_t index, uint32_t count, const void *values, uint32_t offset)
{
    log_info("D3D12CommandList::SetComputeRoot32BitConstants: caller=%p list=%p index=%u offset=%u",
             __builtin_return_address(0), (void *)list, index, offset);
    command_list_root_constants(list, true, index, count, values, offset);
}

static void PE_MS_ABI command_list_set_graphics_root_descriptor_table(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetGraphicsRootDescriptorTable: caller=%p list=%p index=%u address=0x%llx",
             __builtin_return_address(0), (void *)list, index, (unsigned long long)address);
    command_list_root_address(list, false, index, address, DISCOVERY_ROOT_TABLE);
}

static void PE_MS_ABI command_list_set_graphics_root_constant_buffer_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetGraphicsRootConstantBufferView: caller=%p list=%p index=%u address=0x%llx",
             __builtin_return_address(0), (void *)list, index, (unsigned long long)address);
    command_list_root_address(list, false, index, address, DISCOVERY_ROOT_CBV);
}

static void PE_MS_ABI command_list_set_graphics_root_shader_resource_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetGraphicsRootShaderResourceView: caller=%p list=%p index=%u address=0x%llx",
             __builtin_return_address(0), (void *)list, index, (unsigned long long)address);
    command_list_root_address(list, false, index, address, DISCOVERY_ROOT_SRV);
}

static void PE_MS_ABI command_list_set_graphics_root_unordered_access_view(
    struct xbox_command_list *list, uint32_t index, uint64_t address)
{
    log_info("D3D12CommandList::SetGraphicsRootUnorderedAccessView: caller=%p list=%p index=%u address=0x%llx",
             __builtin_return_address(0), (void *)list, index, (unsigned long long)address);
    command_list_root_address(list, false, index, address, DISCOVERY_ROOT_UAV);
}

static void PE_MS_ABI command_list_set_graphics_root_32bit_constant(
    struct xbox_command_list *list, uint32_t index, uint32_t value, uint32_t offset)
{
    log_info("D3D12CommandList::SetGraphicsRoot32BitConstant: caller=%p list=%p index=%u offset=%u",
             __builtin_return_address(0), (void *)list, index, offset);
    command_list_root_constants(list, false, index, 1, &value, offset);
}

static void PE_MS_ABI command_list_set_graphics_root_32bit_constants(
    struct xbox_command_list *list, uint32_t index, uint32_t count, const void *values, uint32_t offset)
{
    log_info("D3D12CommandList::SetGraphicsRoot32BitConstants: caller=%p list=%p index=%u offset=%u",
             __builtin_return_address(0), (void *)list, index, offset);
    command_list_root_constants(list, false, index, count, values, offset);
}

static void PE_MS_ABI command_list_ia_set_index_buffer(
    struct xbox_command_list *list, const struct discovery_buffer_view *view)
{
    list->graphics.has_index_buffer = view != NULL;
    list->graphics.index_buffer = view ? *view : (struct discovery_buffer_view){0};
    const struct discovery_buffer_view *v = &list->graphics.index_buffer;
    log_info("D3D12CommandList::IASetIndexBuffer: caller=%p list=%p address=0x%llx size=%u format=%u bound=%d",
             __builtin_return_address(0), (void *)list, (unsigned long long)v->address,
             v->size, v->stride_or_format, list->graphics.has_index_buffer);
}

static void PE_MS_ABI command_list_ia_set_vertex_buffers(
    struct xbox_command_list *list, uint32_t start, uint32_t count,
    const struct discovery_buffer_view *views)
{
    log_info("D3D12CommandList::IASetVertexBuffers: caller=%p list=%p start=%u count=%u views=%p",
             __builtin_return_address(0), (void *)list, start, count, (const void *)views);
    if (start > DISCOVERY_VERTEX_SLOTS || count > DISCOVERY_VERTEX_SLOTS - start ||
        (count && !views))
        PATCH_ABORT();
    for (uint32_t i = 0; i < count; ++i) {
        list->graphics.vertex_buffers[start + i] = views[i];
        log_info("VertexBuffer[%u]: address=0x%llx size=%u stride=%u", start + i,
                 (unsigned long long)views[i].address, views[i].size, views[i].stride_or_format);
    }
}

static void PE_MS_ABI command_list_om_set_render_targets(
    struct xbox_command_list *list, uint32_t count, const uintptr_t *targets,
    int32_t contiguous, const uintptr_t *depth)
{
    log_info("D3D12CommandList::OMSetRenderTargets: caller=%p list=%p count=%u targets=%p contiguous=%d depth=%p",
             __builtin_return_address(0), (void *)list, count, (const void *)targets,
             contiguous, (const void *)depth);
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

static void PE_MS_ABI command_list_clear_depth_stencil_view(
    struct xbox_command_list *list, uintptr_t target, uint32_t flags,
    float depth, uint8_t stencil, uint32_t count, const struct d3d12_rect *rects)
{
    log_info("D3D12CommandList::ClearDepthStencilView: caller=%p list=%p target=0x%llx flags=0x%x depth=%f stencil=%u rect_count=%u rects=%p (discovery only)",
             __builtin_return_address(0), (void *)list, (unsigned long long)target,
             flags, depth, (unsigned)stencil, count, (const void *)rects);
    if (!target || (count && !rects))
        PATCH_ABORT();
}

static void PE_MS_ABI command_list_set_marker(
    struct xbox_command_list *list, uint32_t metadata, const void *data, uint32_t size)
{
    log_info("D3D12CommandList::SetMarker: caller=%p list=%p metadata=%u data=%p size=%u",
             __builtin_return_address(0), (void *)list, metadata, data, size);
}

static void PE_MS_ABI command_list_begin_event(
    struct xbox_command_list *list, uint32_t metadata, const void *data, uint32_t size)
{
    log_info("D3D12CommandList::BeginEvent: caller=%p list=%p metadata=%u data=%p size=%u",
             __builtin_return_address(0), (void *)list, metadata, data, size);
}

static void PE_MS_ABI command_list_end_event(struct xbox_command_list *list)
{
    log_info("D3D12CommandList::EndEvent: caller=%p list=%p",
             __builtin_return_address(0), (void *)list);
}

static void PE_MS_ABI command_list_execute_indirect(
    struct xbox_command_list *list, struct xbox_command_signature *signature,
    uint32_t max_count, struct xbox_resource *arguments, uint64_t argument_offset,
    struct xbox_resource *count_buffer, uint64_t count_offset)
{
    ++list->graphics.indirect_count;
    log_info("D3D12CommandList::ExecuteIndirect: caller=%p list=%p signature=%p max_count=%u arguments=%p argument_offset=0x%llx count_buffer=%p count_offset=0x%llx (discovery only)",
             __builtin_return_address(0), (void *)list, (void *)signature, max_count,
             (void *)arguments, (unsigned long long)argument_offset,
             (void *)count_buffer, (unsigned long long)count_offset);
}

static void PE_MS_ABI command_list_slot_75(
    struct xbox_command_list *list,
    uint32_t enabled)
{
    list->slot_75_enabled = enabled != 0;

    log_info(
        "D3D12CommandListX::Slot75: "
        "caller=%p list=%p enabled=%u",
        __builtin_return_address(0),
        (void *)list,
        enabled
    );
}

static void PE_MS_ABI command_list_slot_142(
    struct xbox_command_list *list,
    uint64_t mask)
{
    list->compute_unit_mask = mask;

    log_info(
        "D3D12CommandListX::Slot142: "
        "caller=%p list=%p mask=0x%016llx",
        __builtin_return_address(0),
        (void *)list,
        (unsigned long long)mask
    );
}

/* XCL newer Scarlett layout: 127 shading-rate image, 129 mesh dispatch,
 * 148 upload memory. Slots 10 and 31 retain standard D3D12 semantics.
 * These are independent software/discovery implementations, not a GPU backend. */
static int32_t PE_MS_ABI command_list_reset(
    struct xbox_command_list *list, struct xbox_command_allocator *allocator,
    void *pipeline_state)
{
    return command_list_reset_x(list, allocator, pipeline_state, 0);
}

static void PE_MS_ABI command_list_rs_set_shading_rate_image(
    struct xbox_command_list *list, struct xbox_resource *resource)
{
    list->graphics.shading_rate_image = resource;
    log_info("RSSetShadingRateImage: list=%p resource=%p",
             (void *)list, (void *)resource);
}

static void PE_MS_ABI command_list_dispatch_mesh(
    struct xbox_command_list *list, uint32_t x, uint32_t y, uint32_t z)
{
    ++list->graphics.mesh_dispatch_count;
    log_info("DispatchMesh: list=%p groups=[%u,%u,%u] (discovery only)",
             (void *)list, x, y, z);
}

static void PE_MS_ABI command_list_set_predication(
    struct xbox_command_list *list, struct xbox_resource *buffer,
    uint64_t offset, uint32_t operation)
{
    list->graphics.predicate_buffer = buffer;
    list->graphics.predicate_offset = offset;
    list->graphics.predicate_operation = operation;
    log_info("SetPredication: list=%p buffer=%p offset=%llu op=%u (discovery only)",
             (void *)list, (void *)buffer, (unsigned long long)offset, operation);
}

static void *PE_MS_ABI command_list_allocate_upload_memory(
    struct xbox_command_list *list, uint64_t size, uint64_t alignment)
{
    if (!list->allocator || !size || !alignment ||
        (alignment & (alignment - 1)) || size > SIZE_MAX || alignment > SIZE_MAX)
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
             (void *)list, (unsigned long long)size,
             (unsigned long long)alignment, block->memory);
    return block->memory;
}


static void PE_MS_ABI list_clear_state(struct xbox_command_list *list, void *pipeline)
{
    uint64_t draws=list->graphics.draw_count, dispatches=list->graphics.dispatch_count;
    uint64_t indirect=list->graphics.indirect_count, mesh=list->graphics.mesh_dispatch_count;
    command_list_reset_discovery_state(list);
    list->graphics.draw_count=draws; list->graphics.dispatch_count=dispatches;
    list->graphics.indirect_count=indirect; list->graphics.mesh_dispatch_count=mesh;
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

static void PE_MS_ABI list_copy_memory(struct xbox_command_list *list, uint64_t dst,
                                     uint64_t src, uint64_t size, uint32_t flags)
{
    if (flags || !size || (size & 3)) {
        log_err("CopyMemoryToMemoryX: unsupported size/flags");
        return;
    }
    command_list_record_memory_op(list, (struct deferred_gpu_write){
        .address=dst, .source=src, .size=size, .bulk_kind=1});
}
static void list_fill(struct xbox_command_list *list, uint64_t dst, uint64_t size,
                      const void *pattern, unsigned width)
{
    if (!pattern || !size || size % width || size > (UINT64_C(256) << 20)) {
        log_err("FillMemoryX: invalid size/pattern"); return;
    }
    struct deferred_gpu_write op = {.address=dst, .size=size, .bulk_kind=2};
    for (unsigned i=0; i<16; i+=width) memcpy(op.pattern+i, pattern, width);
    command_list_record_memory_op(list, op);
}
static void PE_MS_ABI list_fill32(struct xbox_command_list *l, uint64_t a, uint64_t n, uint32_t v)
{ list_fill(l,a,n,&v,4); }
static void PE_MS_ABI list_fill64(struct xbox_command_list *l, uint64_t a, uint64_t n, uint64_t v)
{ list_fill(l,a,n,&v,8); }
static void PE_MS_ABI list_fill128(struct xbox_command_list *l, uint64_t a, uint64_t n, const void *v)
{ list_fill(l,a,n,v,16); }
static void PE_MS_ABI list_wait32(struct xbox_command_list *l, uint64_t a, uint32_t cmp,
                                uint32_t v, uint32_t mask, uint32_t flags)
{
    command_list_record_memory_op(l,(struct deferred_gpu_write){.address=a,.value=v,
        .width=4,.is_wait=true,.comparison=cmp,.mask=mask,.flags=flags});
}
static void PE_MS_ABI list_dispatch_x(struct xbox_command_list *l, uint32_t x,
                                    uint32_t y, uint32_t z, uint32_t flags)
{
    log_dbg("DispatchX flags=%#x", flags);
    command_list_dispatch(l,x,y,z);
}
static void PE_MS_ABI list_write32_top(struct xbox_command_list *l, uint64_t a, uint32_t v, uint32_t flags)
{ command_list_write32_bottom_of_pipe_x(l,a,v,0,0); (void)flags; }
static void PE_MS_ABI list_write64_top(struct xbox_command_list *l, uint64_t a, uint64_t v, uint32_t flags)
{ command_list_write64_bottom_of_pipe_x(l,a,v,0,(flags & 0xC) ? 1 : 0); }
static void PE_MS_ABI list_write32_shader(struct xbox_command_list *l, uint64_t a, uint32_t v, uint32_t stage)
{ command_list_write32_bottom_of_pipe_x(l,a,v,0,0); (void)stage; }
static void PE_MS_ABI list_copy_buffer(struct xbox_command_list *, struct xbox_resource *, uint64_t,
                                     struct xbox_resource *, uint64_t, uint64_t);
static void PE_MS_ABI list_copy_resource(struct xbox_command_list *, struct xbox_resource *, struct xbox_resource *);

static void PE_MS_ABI list_depth_bias(struct xbox_command_list *l, float b, float clamp, float slope)
{
    l->graphics.depth_bias=b; l->graphics.depth_bias_clamp=clamp;
    l->graphics.slope_scaled_depth_bias=slope;
    log_dbg("RSSetDepthBiasX: %f %f %f", b, clamp, slope);
}
static void PE_MS_ABI list_flush_pipeline(struct xbox_command_list *l, uint32_t flags,
                                         uint64_t address, uint64_t bytes)
{
    log_dbg("FlushPipelineX: list=%p flags=%#x address=%llx bytes=%llu (software ordering)",
            (void *)l, flags, (unsigned long long)address, (unsigned long long)bytes);
}
static void PE_MS_ABI list_flush_cache(struct xbox_command_list *l, uint32_t flags,
                                      uint32_t wait, uint64_t address, uint64_t bytes)
{
    log_dbg("FlushCacheRangeX: wait=%#x", wait);
    list_flush_pipeline(l, flags, address, bytes);
}
static void PE_MS_ABI list_copy_resource_flags(struct xbox_command_list *l,
    struct xbox_resource *dst, struct xbox_resource *src, uint32_t flags)
{
    if (flags) log_warn("CopyResourceX: flags %#x not emulated", flags);
    if (dst != src) list_copy_resource(l,dst,src);
}
/* HRESULT-returning metadata methods must not pretend to succeed. */
static int32_t PE_MS_ABI list_metadata_unsupported(struct xbox_command_list *l)
{
    log_err("D3D12 list metadata unsupported: list=%p caller=%p", (void *)l, __builtin_return_address(0));
    return E_NOTIMPL;
}

/* Known void methods without a working GPU backend. Their arguments are not
 * interpreted; their side effects are intentionally absent. */
static void list_install_extra(struct xbox_command_list *list)
{
    static const unsigned skipped[] = {16,18,19,26,27,28,29,30,49,53,54,55,
        59,60,68,78,81,83,84,85,87,88,89,93,94,128};
    for (size_t i=0;i<sizeof(skipped)/sizeof(skipped[0]);++i)
        list->base.methods[skipped[i]]=com_stubs[skipped[i]];
    for (unsigned i=3;i<=6;++i) COM_METHOD(&list->base,i,list_metadata_unsupported);
    COM_METHOD(&list->base,69,list_flush_pipeline);
    COM_METHOD(&list->base,86,list_copy_resource_flags);
    COM_METHOD(&list->base,96,list_depth_bias);
    COM_METHOD(&list->base,131,list_flush_cache);
    COM_METHOD(&list->base,132,list_flush_cache);
    COM_METHOD(&list->base,11,list_clear_state);
    COM_METHOD(&list->base,15,list_copy_buffer);
    COM_METHOD(&list->base,17,list_copy_resource);
    COM_METHOD(&list->base,61,command_list_execute_indirect);
    COM_METHOD(&list->base,62,list_copy_memory);
    COM_METHOD(&list->base,63,list_fill32);
    COM_METHOD(&list->base,64,list_fill64);
    COM_METHOD(&list->base,65,list_fill128);
    COM_METHOD(&list->base,73,list_wait32);
    COM_METHOD(&list->base,80,list_dispatch_x);
    COM_METHOD(&list->base,90,list_write32_top);
    COM_METHOD(&list->base,91,list_write64_top);
    COM_METHOD(&list->base,92,list_write32_shader);

}

static void PE_MS_ABI command_list_driver_hint_x(
    struct xbox_command_list *list,
    uint32_t feature,
    uint32_t value)
{
    log_info("D3D12CommandList::DriverHintX: "
             "list=%p feature=%u value=%u",
             (void *)list, feature, value);
}

static int32_t PE_MS_ABI device_create_command_list_x(
    struct xbox_device *device,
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

    log_info(
        "D3D12Device::CreateCommandListX: "
        "caller=%p type=%u "
        "reserved=[0x%x, 0x%x, 0x%x] "
        "allocator=%p pipeline=%p",
        __builtin_return_address(0),
        desc->type,
        desc->reserved[0],
        desc->reserved[1],
        desc->reserved[2],
        (void *)allocator,
        pipeline_state
    );

    bool is_extended = iid_equal(iid, command_list_x_iid);

    if (!is_extended &&
        !iid_equal(iid, graphics_command_list_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_command_list *list =
        (struct xbox_command_list *)
        com_create(
            sizeof(*list),
            is_extended ? "CommandListX" : "GraphicsCommandList",
            iid,
            &device->base,
            false
        );

    if (list == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    list->desc = *desc;
    list->allocator = allocator;
    list->pipeline_state = pipeline_state;
    list->closed = false;

    command_list_reset_discovery_state(list);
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
    struct xbox_device *device,
    void *output,
    uint32_t interval_us,
    uint32_t period,
    uint32_t flags)
{
    log_info(
        "D3D12Device::SetFrameIntervalX: "
        "caller=%p device=%p output=%p "
        "interval_us=%u period=%u flags=0x%x",
        __builtin_return_address(0),
        (void *)device,
        output,
        interval_us,
        period,
        flags
    );

    return S_OK;
}

static int32_t PE_MS_ABI device_schedule_frame_event_x(
    struct xbox_device *device,
    uint32_t type,
    uint32_t offset_us,
    const void *ancillary,
    uint32_t flags)
{
    log_info(
        "D3D12Device::ScheduleFrameEventX: "
        "caller=%p device=%p type=%u "
        "offset_us=%u ancillary=%p flags=0x%x",
        __builtin_return_address(0),
        (void *)device,
        type,
        offset_us,
        ancillary,
        flags
    );

    return S_OK;
}

static _Atomic uint64_t next_frame_token = 1;

static int32_t PE_MS_ABI device_wait_frame_event_x(
    struct xbox_device *device,
    uint32_t event_type,
    uint32_t timeout_ms,
    void *ancillary,
    uint32_t flags,
    uint64_t *token)
{
    (void)device;

    if (!token)
        PATCH_RETURN_ERROR(E_POINTER);

    *token = atomic_fetch_add_explicit(
        &next_frame_token, 1, memory_order_relaxed
    );

    log_info(
        "D3D12Device::WaitFrameEventX: "
        "type=%u timeout=%u ancillary=%p "
        "flags=0x%x token=%llu (synthetic)",
        event_type,
        timeout_ms,
        ancillary,
        flags,
        (unsigned long long)*token
    );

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

static uint32_t PE_MS_ABI
device_get_descriptor_handle_increment_size(
    struct xbox_device *device,
    uint32_t type)
{
    uint32_t size = descriptor_increment_size(type);

    log_info(
        "D3D12Device::GetDescriptorHandleIncrementSize: "
        "caller=%p device=%p type=%u size=%u",
        __builtin_return_address(0),
        (void *)device,
        type,
        size
    );

    return size;
}

static const uint8_t resource_iid[16] = {
    0xbe, 0x42, 0x64, 0x69, 0x2e, 0xa7, 0x59, 0x40,
    0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad,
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

_Static_assert(sizeof(struct d3d12_resource_desc) == 56,
               "Invalid resource descriptor layout");

_Static_assert(offsetof(struct d3d12_resource_desc, width) == 16,
               "Invalid resource descriptor width offset");

_Static_assert(offsetof(struct d3d12_resource_desc, flags) == 48,
               "Invalid resource descriptor flags offset");

/* Only the first two entries of the exported hook table are used here. */
struct xmem_allocation_hooks {
    void *(PE_MS_ABI *allocate)(size_t size, uint64_t attributes);
    void (PE_MS_ABI *release)(void *address, uint64_t attributes);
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
    void (PE_MS_ABI *release_display_memory)(void *, uint64_t);
    struct d3d12_resource_desc desc;
    uint32_t initial_state;
};

static void PE_MS_ABI list_copy_buffer(struct xbox_command_list *list,
    struct xbox_resource *dst, uint64_t doff, struct xbox_resource *src,
    uint64_t soff, uint64_t size)
{
    if (!dst || !src || dst->desc.dimension != 1 || src->desc.dimension != 1 ||
        doff > dst->desc.width || size > dst->desc.width-doff ||
        soff > src->desc.width || size > src->desc.width-soff ||
        doff > UINT64_MAX-dst->gpu_address || soff > UINT64_MAX-src->gpu_address) {
        log_err("CopyBufferRegion: unsupported or out of bounds"); return;
    }
    if (size) command_list_record_memory_op(list,(struct deferred_gpu_write){
        .address=dst->gpu_address+doff,.source=src->gpu_address+soff,.size=size,.bulk_kind=1});
}
static void PE_MS_ABI list_copy_resource(struct xbox_command_list *list,
    struct xbox_resource *dst, struct xbox_resource *src)
{
    if (!dst || !src || dst->desc.width != src->desc.width ||
        dst->desc.dimension != 1 || src->desc.dimension != 1) {
        log_warn("CopyResource: only equal-sized buffers supported"); return;
    }
    list_copy_buffer(list,dst,0,src,0,src->desc.width);
}

extern void guest_window_present_debug(void);

static int32_t PE_MS_ABI queue_present_x(
    struct xbox_command_queue *queue,
    uint32_t plane_count,
    const struct xbox_present_plane *planes,
    const void *parameters)
{
    log_info(
        "D3D12CommandQueue::PresentX: "
        "caller=%p queue=%p planes=%u parameters=%p",
        __builtin_return_address(0),
        (void *)queue,
        plane_count,
        (const void *)parameters
    );

    if (plane_count && !planes)
        PATCH_RETURN_ERROR(E_POINTER);

    for (uint32_t i = 0; i < plane_count; ++i) {
        const struct xbox_present_plane *plane = &planes[i];

        log_info(
            "Present plane[%u]: token=%llu resources=%u "
            "color_space=%d scale_filter=%d flags=0x%x",
            i,
            (unsigned long long)plane->token,
            plane->resource_count,
            plane->color_space,
            plane->scale_filter,
            plane->flags
        );

        if (plane->resource_count && !plane->resources)
            PATCH_RETURN_ERROR(E_POINTER);

        for (uint32_t j = 0; j < plane->resource_count; ++j) {
            struct xbox_resource *resource = plane->resources[j];

            if (!resource)
                PATCH_RETURN_ERROR(E_POINTER);

            log_info(
                "Present resource[%u]: object=%p "
                "address=0x%llx size=%llux%u format=%u",
                j,
                (void *)resource,
                (unsigned long long)resource->gpu_address,
                (unsigned long long)resource->desc.width,
                resource->desc.height,
                resource->desc.format
            );
        }

        if (plane->source_rects) {
            const struct d3d12_rect *rect = plane->source_rects;

            log_info(
                "Present source rectangle: [%d,%d,%d,%d]",
                rect->left,
                rect->top,
                rect->right,
                rect->bottom
            );
        }
    }

    struct queue_job *job=calloc(1,sizeof(*job));
    if(!job)return E_OUTOFMEMORY;
    job->kind=QUEUE_JOB_PRESENT;job->bytes=sizeof(*job);job->has_plane=plane_count!=0;
    if(plane_count){job->token=planes[0].token;if(planes[0].resource_count)job->present_address=planes[0].resources[0]->gpu_address;}
    if(!queue_enqueue(queue,job)){queue_job_free(job);return E_FAIL;}
    return S_OK;
}

static void queue_publish_present(struct xbox_command_queue *queue,bool has_plane,uint64_t token,uint64_t address)
{
    {
        pthread_mutex_lock(&ui_debug_lock);
        ui_debug_buffer_destroy(&ui_debug_ready);
        if (has_plane && queue->ui_has_token && queue->ui_token == token) {
            ui_debug_ready = queue->ui_pending;
            ui_debug_ready.present_address=address;
            queue->ui_pending = (struct ui_debug_buffer){0};
        }
        ui_debug_ready_valid = true;
        static atomic_uint ui_presents;
        unsigned hit = atomic_fetch_add_explicit(&ui_presents, 1, memory_order_relaxed) + 1;
        if (hit <= 16 || (hit && !(hit & (hit - 1))))
            log_info("UI preview publish: token=%llu pending_token=%llu vertices=%zu",
                     (unsigned long long)token,
                     (unsigned long long)queue->ui_token, ui_debug_ready.count);
        ui_debug_buffer_clear(&queue->ui_pending);
        queue->ui_has_token = false;
        pthread_mutex_unlock(&ui_debug_lock);
    }
    guest_window_present_debug();

}

static uint64_t PE_MS_ABI resource_get_gpu_virtual_address(
    struct xbox_resource *resource)
{
    log_dbg(
        "D3D12Resource::GetGPUVirtualAddress: "
        "object=%p address=0x%llx",
        (void *)resource,
        (unsigned long long)resource->gpu_address
    );

    if (resource->base.debug_object_mapping_size) {
        long page_size = sysconf(_SC_PAGESIZE);
        log_info("Resource vtable watch: object=%p actual=%p expected=%p caller=%p",
                 (void *)resource, (void *)resource->base.methods,
                 (void *)resource->base.debug_expected_methods,
                 __builtin_return_address(0));
        if (resource->base.methods != resource->base.debug_expected_methods) {
            log_err("Resource vtable watch: already corrupted before GetGPUVirtualAddress returned");
            PATCH_ABORT();
        }
        if (page_size <= 0 || mprotect(resource, (size_t)page_size, PROT_READ) != 0) {
            log_err("Resource vtable watch: mprotect failed");
            PATCH_ABORT();
        }
        log_info("Resource vtable watch: armed read-only page object=%p bytes=%ld (first write traps)",
                 (void *)resource, page_size);
    }
    return resource->gpu_address;
}

struct d3d12_range {
    size_t begin;
    size_t end;
};

static int32_t PE_MS_ABI resource_map(
    struct xbox_resource *resource,
    uint32_t subresource,
    const struct d3d12_range *range,
    void **out)
{
    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    log_info(
        "D3D12Resource::Map: caller=%p object=%p "
        "subresource=%u address=0x%llx "
        "range=[0x%zx, 0x%zx] has_range=%d",
        __builtin_return_address(0),
        (void *)resource,
        subresource,
        (unsigned long long)resource->gpu_address,
        range ? range->begin : 0,
        range ? range->end : 0,
        range != NULL
    );

    if (subresource != 0)
        PATCH_RETURN_ERROR(E_NOTIMPL);

    if (!resource->gpu_address)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    if (range && range->end < range->begin)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    if (range && resource->owned_size &&
        range->end > resource->owned_size)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    *out = (void *)(uintptr_t)resource->gpu_address;

    return S_OK;
}

#include <stdio.h>

static void PE_MS_ABI resource_unmap(
    struct xbox_resource *resource,
    uint32_t subresource,
    const struct d3d12_range *range)
{
    log_info(
        "D3D12Resource::Unmap: caller=%p object=%p "
        "subresource=%u range=[0x%zx, 0x%zx] "
        "has_range=%d",
        __builtin_return_address(0),
        (void *)resource,
        subresource,
        range ? range->begin : 0,
        range ? range->end : 0,
        range != NULL
    );
}

/* Microsoft C++ instance-method ABI: RCX=this, RDX=hidden result
 * storage. Return the caller's result pointer in RAX. This is not the
 * free-function aggregate-return ABI. The reverse argument order wrote
 * a 56-byte descriptor over the COM object, including its vtable. */
static struct d3d12_resource_desc *PE_MS_ABI resource_get_desc(
    struct xbox_resource *resource,
    struct d3d12_resource_desc *out)
{
    log_dbg("D3D12Resource::GetDesc: caller=%p object=%p out=%p",
            __builtin_return_address(0), (void *)resource, (void *)out);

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
    return enabled && strcmp(enabled, "1") == 0 &&
           desc->dimension == 3 && desc->width == 2048 &&
           desc->height == 456 && desc->depth_or_array_size == 1 &&
           desc->mip_levels == 4 && desc->format == 42 &&
           desc->layout == 0x102;
}

static int32_t create_resource(struct xbox_device *device, uint64_t address, const struct d3d12_resource_desc *desc, uint32_t initial_state, const uint8_t *iid, void **out)
{
    if (!iid_equal(iid, resource_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    struct xbox_resource *resource =
        (struct xbox_resource *)
        com_create_internal(
            sizeof(*resource),
            "Resource",
            resource_iid,
            &device->base,
            true,
            resource_watch_profile(desc)
        );

    if (resource == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    resource->gpu_address = address;
    resource->desc = *desc;
    resource->initial_state = initial_state;

    COM_METHOD(&resource->base, 8, resource_map);
    COM_METHOD(&resource->base, 9, resource_unmap);
    COM_METHOD(&resource->base, 10, resource_get_desc);
    COM_METHOD(&resource->base, 11, resource_get_gpu_virtual_address);

    *out = resource;

    com_log_created(&resource->base);

    return S_OK;
}

static int32_t PE_MS_ABI device_create_placed_resource_x(
    struct xbox_device *device,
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

    log_info(
        "D3D12Device::CreatePlacedResourceX: "
        "caller=%p address=0x%llx state=0x%x clear=%p",
        __builtin_return_address(0),
        (unsigned long long)address,
        initial_state,
        clear_value
    );

    log_info(
        "ResourceDesc: dimension=%u alignment=0x%llx "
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
        desc->reserved
    );

    return create_resource(device, address, desc, initial_state, iid, out);
}

static const uint8_t descriptor_heap_iid[16] = {
    0x1d, 0x47, 0xfb, 0x8e, 0x6c, 0x61, 0x49, 0x4f,
    0x90, 0xf7, 0x12, 0x7b, 0xb7, 0x63, 0xfa, 0x51,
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

_Static_assert(offsetof(struct d3d12_descriptor_heap_desc,
                       backing_address) == 0x10,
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
    struct xbox_descriptor_heap *heap =
        (struct xbox_descriptor_heap *)object;

    if (heap->owns_memory && heap->memory != NULL)
        munmap(heap->memory, heap->memory_size);
}

static uint64_t PE_MS_ABI
descriptor_heap_get_cpu_start(
    struct xbox_descriptor_heap *heap)
{
    log_dbg(
        "DescriptorHeap::GetCPUDescriptorHandleForHeapStart: "
        "object=%p address=%p",
        (void *)heap,
        heap->memory
    );

    return (uintptr_t)heap->memory;
}

static uint64_t PE_MS_ABI
descriptor_heap_get_gpu_start(
    struct xbox_descriptor_heap *heap)
{
    uint64_t address = 0;

    if (heap->desc.flags & 1)
        address = (uintptr_t)heap->memory;

    log_dbg(
        "DescriptorHeap::GetGPUDescriptorHandleForHeapStart: "
        "object=%p address=0x%llx",
        (void *)heap,
        (unsigned long long)address
    );

    return address;
}

static int32_t PE_MS_ABI device_create_descriptor_heap(
    struct xbox_device *device,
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

    log_info(
        "D3D12Device::CreateDescriptorHeap: "
        "caller=%p type=%u count=%u "
        "flags=0x%x node_mask=0x%x",
        __builtin_return_address(0),
        desc->type,
        desc->num_descriptors,
        desc->flags,
        desc->node_mask
    );

    if (!iid_equal(iid, descriptor_heap_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    uint32_t increment =
        descriptor_increment_size(desc->type);

    if (!increment || !desc->num_descriptors ||
        desc->num_descriptors > SIZE_MAX / increment)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    struct xbox_descriptor_heap *heap =
        (struct xbox_descriptor_heap *)
        com_create(
            sizeof(*heap),
            "DescriptorHeap",
            descriptor_heap_iid,
            &device->base,
            true
        );

    if (heap == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    heap->desc = *desc;
    heap->increment_size = increment;
    heap->memory_size =
        (size_t)desc->num_descriptors * increment;

    log_info(
        "DescriptorHeap backing validation: "
        "flags=0x%x address=%p "
        "provided_size=0x%llx required_size=0x%zx",
        desc->flags,
        desc->backing_address,
        (unsigned long long)desc->backing_size,
        heap->memory_size
    );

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

        heap->memory = mmap(
            NULL,
            heap->memory_size,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
            -1,
            0
        );

        if (heap->memory == MAP_FAILED) {
            heap->memory = NULL;
            com_release(&heap->base);
            PATCH_RETURN_ERROR(E_OUTOFMEMORY);
        }

        heap->owns_memory = true;
    }

    heap->base.destroy = descriptor_heap_destroy;

    COM_METHOD(&heap->base, 9, descriptor_heap_get_cpu_start);
    COM_METHOD(&heap->base, 10, descriptor_heap_get_gpu_start);

    *out = heap;

    log_info(
        "DescriptorHeap backing: address=%p "
        "size=0x%zx requested=%p requested_size=0x%llx "
        "owns_memory=%d",
        heap->memory,
        heap->memory_size,
        desc->backing_address,
        (unsigned long long)desc->backing_size,
        heap->owns_memory
    );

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
    case 2:  *bytes = 16; *code = 77; return true; /* RGBA32_FLOAT */
    case 3:  *bytes = 16; *code = 75; return true;
    case 4:  *bytes = 16; *code = 76; return true;
    case 10: *bytes = 8;  *code = 71; return true; /* RGBA16_FLOAT */
    case 12: *bytes = 8;  *code = 69; return true; /* RGBA16_UINT */
    case 57: *bytes = 2;  *code = 11; return true; /* R16_UINT */
    case 16: *bytes = 8;  *code = 64; return true;
    case 17: *bytes = 8;  *code = 62; return true;
    case 18: *bytes = 8;  *code = 63; return true;
    case 36: *bytes = 4;  *code = 27; return true; /* RG16_UINT */
    case 41: *bytes = 4;  *code = 22; return true;
    case 42: *bytes = 4;  *code = 20; return true;
    case 43: *bytes = 4;  *code = 21; return true;
    default: return false;
    }
}

static bool gfx10_build_buffer_view(const struct xbox_resource *resource,
    uint32_t format, uint32_t mapping, uint64_t first, uint32_t count,
    uint32_t structure_stride, uint32_t flags, uint32_t words[8])
{
    if (!resource || resource->desc.dimension != 1 || !resource->gpu_address ||
        !count || !(mapping & 0x1000) || (mapping & ~0x1fffu))
        return false;

    uint32_t bytes, code, stride, records, oob;
    if (flags == 1 && format == 39 && structure_stride == 0) {
        /* Raw R32_TYPELESS: API elements are DWORDs; V# bounds are bytes. */
        if (count > UINT32_MAX / 4u) return false;
        bytes = 4; code = 22; stride = 0; records = count * 4u; oob = 3;
    } else if (flags == 0 && format == 0 && structure_stride &&
               structure_stride <= 0x3fff && !(structure_stride & 3u)) {
        /* Structured views use unformatted buffer operations. */
        bytes = structure_stride; code = 22; stride = bytes;
        records = count; oob = 0;
    } else if (flags == 0 && structure_stride == 0 &&
               gfx10_buffer_format(format, &bytes, &code)) {
        stride = bytes; records = count; oob = 0;
    } else {
        return false;
    }

    uint64_t width = resource->desc.width;
    if (first > width / bytes) return false;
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
        if (component > 5) return false;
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
 * color surfaces (including 256-byte microtiled mip chains). References: Mesa gfx10-rsrc.json (SQ_IMG_RSRC)
 * and ac_descriptors.c (GFX10 texture descriptors and linear pitch).
 * Guest VA is not a Vulkan device address. Never submit these to a GPU.
 * Layout 0, depth/stencil, MSAA and macrotiled mip chains require additional
 * surface metadata; do not guess their addressing or compression. */
static bool gfx10_image_views_enabled(void)
{
    /* Enabled by default; explicit 0 retains the discovery-only path. */
    const char *v = getenv("LOADER_GFX10_IMAGE_VIEWS");
    return !v || strcmp(v, "0") != 0;
}

static bool gfx10_image_format(uint32_t dxgi, uint32_t *bytes,
                              uint32_t *code, uint32_t *channels)
{
    switch (dxgi) {
    case 2:  *bytes=16; *code=77; *channels=4; return true;
    case 10: *bytes=8;  *code=71; *channels=4; return true;
    case 16: *bytes=8;  *code=64; *channels=2; return true;
    case 26: *bytes=4;  *code=43; *channels=3; return true;
    case 28: *bytes=4;  *code=56; *channels=4; return true;
    case 29: *bytes=4;  *code=130; *channels=4; return true;
    case 49: *bytes=2; *code=14; *channels=2; return true; /* RG8 UNORM */
    case 56: *bytes=2; *code=8; *channels=1; return true; /* R16 UNORM */
    case 71: *bytes=8; *code=169; *channels=4; return true;
    case 72: *bytes=8; *code=170; *channels=4; return true;
    case 74: *bytes=16; *code=171; *channels=4; return true;
    case 75: *bytes=16; *code=172; *channels=4; return true;
    case 77: *bytes=16; *code=173; *channels=4; return true;
    case 78: *bytes=16; *code=174; *channels=4; return true;
    case 80: *bytes=8; *code=175; *channels=1; return true;
    case 83: *bytes=16; *code=177; *channels=2; return true;
    case 34: *bytes=4;  *code=29; *channels=2; return true;
    case 41: *bytes=4;  *code=22; *channels=1; return true;
    case 42: *bytes=4;  *code=20; *channels=1; return true;
    case 57: *bytes=2;  *code=11; *channels=1; return true;
    case 61: case 65:
        *bytes=1; *code=1; *channels=1; return true;
    case 62: *bytes=1;  *code=5; *channels=1; return true;
    default: return false;
    }
}

/* GFX10 AddrLib ComputeSurfaceInfoMicroTiled: no packed mip tail;
 * each level is padded to a 256-byte microtile, smallest level first.
 * ShiftCeil dimensions are used for storage, not logical view dimensions.
 * Restricted here to uncompressed 2D color surfaces. */
static bool gfx10_micro_mip_size(uint64_t width, uint32_t height,
    uint32_t bytes, uint32_t levels, uint64_t *out)
{
    static const uint8_t tw[] = {16,16,8,8,4};
    static const uint8_t th[] = {16,8,8,4,4};
    if (!width || width > 16384 || !height || height > 16384 ||
        !bytes || bytes > 16 || (bytes & (bytes - 1)) || !levels)
        return false;
    uint32_t extent = width > height ? (uint32_t)width : height;
    uint32_t max_levels = 1;
    while (extent > 1) { extent >>= 1; ++max_levels; }
    if (levels > max_levels) return false;
    unsigned b = (unsigned)__builtin_ctz(bytes);
    uint64_t total = 0, w = width, h = height;
    for (uint32_t i = 0; i < levels; ++i) {
        total += ((w + tw[b] - 1) / tw[b]) *
                 ((h + th[b] - 1) / th[b]) * 256u;
        w = (w + 1) / 2;
        h = (h + 1) / 2;
    }
    *out = total;
    return true;
}

/* AddrLib Gfx10Lib::Block4K_Log2_3d: thick non-XOR 4 KiB blocks.
 * Single mip, uncompressed storage, bounded to D3D12 3D extents.
 * This describes allocation geometry, not a CPU swizzle implementation. */
static bool gfx10_volume_4k_size(uint64_t width, uint32_t height,
    uint32_t depth, uint32_t bytes, uint64_t *out)
{
    static const uint8_t log2_block[5][3] = {
        {4,4,4}, {3,4,4}, {3,4,3}, {3,3,3}, {2,3,3}
    };
    if (!width || width > 2048 || !height || height > 2048 ||
        !depth || depth > 2048 || !bytes || bytes > 16 ||
        (bytes & (bytes - 1)))
        return false;
    unsigned b = (unsigned)__builtin_ctz(bytes);
    uint32_t x = 1u << log2_block[b][0];
    uint32_t y = 1u << log2_block[b][1];
    uint32_t z = 1u << log2_block[b][2];
    *out = ((width + x - 1) / x) * ((height + y - 1) / y) *
           ((depth + z - 1) / z) * UINT64_C(4096);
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
    uint32_t format, uint32_t dim, uint32_t mapping, const void *data,
    bool uav, uint32_t words[8])
{
    if (!gfx10_image_views_enabled()) return "image encoder disabled";
    if (!r || !data) return "missing image resource or view";
    const struct d3d12_resource_desc *d = &r->desc;
    if (d->layout == 0) return "opaque image layout";
    if (d->flags & 2u) return "depth stencil image";
    if (d->sample_count != 1 || dim == 6 || dim == 7)
        return "multisample image";
    bool volume = d->dimension == 4;
    if (volume && (dim != 8 || d->layout != 0x105 || d->mip_levels != 1 ||
                   (d->flags & 3u)))
        return "volume image layout";
    if (!d->mip_levels || d->mip_levels > 15 ||
        (d->mip_levels != 1 && (d->layout != 0x102 || (d->flags & 3u))))
        return "image mip chain layout";
    if (!volume && (d->depth_or_array_size != 1 ||
        !((dim == 2 && d->dimension == 2 && d->height == 1) ||
          (dim == 4 && d->dimension == 3))))
        return "image view dimension";

    uint32_t mode;
    if (d->layout == 0x100 || d->layout == 1) mode = 0;
    else if (d->layout == 0x102 && dim == 4) mode = 2;
    else if (d->layout == 0x105 && (dim == 4 || volume)) mode = 5;
    else return "unsupported image swizzle";

    uint32_t bytes, code, channels;
    if (format != d->format ||
        !gfx10_image_format(format, &bytes, &code, &channels))
        return "unsupported image format";
    bool bc=code>=169&&code<=177;
    if(bc&&(uav||volume||!mode))return "BC image layout unsupported";
    if (uav && (!(d->flags & 4u) || format == 29))
        return "unsupported image UAV format or flags";

    uint32_t mip = gfx10_view_dword(data, 0);
    if (mip >= d->mip_levels) return "image mip out of range";
    uint32_t last_mip = mip;
    uint32_t first_slice = 0, last_slice = 0;
    if (volume) {
        uint32_t depth = d->depth_or_array_size;
        if (!depth || depth > 2048) return "volume depth unsupported";
        last_slice = depth - 1;
        if (uav) {
            first_slice = gfx10_view_dword(data, 1);
            uint32_t count = gfx10_view_dword(data, 2);
            if (first_slice >= depth) return "volume first slice out of range";
            if (count == UINT32_MAX) count = depth - first_slice;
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
        if (levels == UINT32_MAX) levels = d->mip_levels - mip;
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
        if (c > 5) return "invalid image component selector";
        if (c >= 4) sel = c - 4; /* constant 0 / 1 */
        else if (format == 65) sel = c == 3 ? 4 : 0; /* A8 stored in R */
        else if (c < channels) sel = c + 4;
        else sel = c == 3 ? 1 : 0;
        selectors |= sel << (3 * i);
    }

    uint64_t va = r->gpu_address;
    uint64_t alignment = mode == 5 ? 4096 : 256;
    if (!va || (va & (alignment - 1)) || va >= (UINT64_C(1) << 48))
        return "image address unsupported";
    if (!d->width || d->width > 16384 || !d->height || d->height > 16384)
        return "image extent unsupported";

    uint32_t width = (uint32_t)d->width;
    uint32_t height = d->height;
    uint32_t pitch = 0;
    uint64_t footprint;
    if (volume) {
        if (!gfx10_volume_4k_size(width, height, d->depth_or_array_size,
                                  bytes, &footprint))
            return "volume footprint unsupported";
    } else if (!mode) {
        pitch = ((width * bytes + 255u) & ~255u) / bytes;
        /* Restrict to low pitch bits; no GFX10.3 PITCH_MSB needed. */
        if (pitch > 8192) return "linear image pitch unsupported";
        footprint = (uint64_t)pitch * bytes * height;
    } else if (mode == 2) {
        if(bc){
            unsigned b=(unsigned)__builtin_ctz(bytes);static const unsigned tw[]={16,16,8,8,4},th[]={16,8,8,4,4};
            footprint=0;unsigned w=width,h=height;
            for(unsigned m=0;m<d->mip_levels;++m){unsigned ew=(w+3)/4,eh=(h+3)/4;footprint+=(uint64_t)((ew+tw[b]-1)/tw[b])*((eh+th[b]-1)/th[b])*256;w=(w+1)/2;h=(h+1)/2;}
        }else if (!gfx10_micro_mip_size(width, height, bytes, d->mip_levels, &footprint))
            return "image mip footprint unsupported";
    } else {
        static const uint8_t tw[2][5] = {{16,16,8,8,4},{64,64,32,32,16}};
        static const uint8_t th[2][5] = {{16,8,8,4,4},{64,32,32,16,16}};
        unsigned m = mode == 5, b = (unsigned)__builtin_ctz(bytes);
        unsigned ew=bc?(width+3)/4:width,eh=bc?(height+3)/4:height;
        footprint = (uint64_t)((ew + tw[m][b]-1)/tw[m][b]) *
                    ((eh + th[m][b]-1)/th[m][b]) * alignment;
    }
    if (footprint > (UINT64_C(1) << 48) - va ||
        (r->owned_size && footprint > r->owned_size))
        return "image footprint out of bounds";

    uint32_t w = width - 1, h = height - 1;
    memset(words, 0, 8 * sizeof(*words));
    words[0] = (uint32_t)(va >> 8);
    words[1] = (uint32_t)(va >> 40) | (code << 20) | ((w & 3u) << 30);
    words[2] = (w >> 2) | (h << 14) | (1u << 31);
    /* Base VA and dimensions describe the entire surface, not the selected mip. */
    words[3] = selectors | (mip << 12) | (last_mip << 16) |
               (mode << 20) | ((volume ? 10u : dim == 2 ? 8u : 9u) << 28);
    words[4] = volume ? (last_slice | (first_slice << 16)) :
                         (mode ? 0 : pitch - 1);
    /* GFX10 ARRAY_PITCH bit 0 selects UAV slice semantics for 3D. */
    words[5] = (4u << 20) | ((d->mip_levels - 1u) << 4) |
               (volume && uav ? 1u : 0u);
    return NULL;
}

static void gfx10_store_image_view(const char *kind, uint64_t destination,
    const uint32_t words[8])
{
    memcpy((void *)(uintptr_t)destination, words, 32);
    log_dbg("GFX10 image %s: dst=%#llx words=%08x %08x %08x %08x "
            "%08x %08x %08x %08x (experimental)",
            kind, (unsigned long long)destination,
            words[0], words[1], words[2], words[3],
            words[4], words[5], words[6], words[7]);
}

static void gfx10_log_view(const char *kind, const struct xbox_resource *r,
    uint32_t format, uint32_t dimension, uint64_t destination, const char *reason)
{
    const char *dbg=getenv("LOADER_UI_SHADER_DEBUG");
    if(dbg&&!strcmp(dbg,"1")&&r){static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;static uint64_t keys[64];static unsigned used;
        uint64_t key=((uint64_t)format<<32)|((uint64_t)dimension<<24)|r->desc.layout;
        pthread_mutex_lock(&lock);unsigned i;for(i=0;i<used;++i)if(keys[i]==key)break;
        if(i==used&&used<64){keys[used++]=key;fprintf(stderr,"UI shader image view rejected: %s format=%u dim=%u layout=%#x mips=%u size=%llux%u\n",reason,format,dimension,r->desc.layout,r->desc.mip_levels,(unsigned long long)r->desc.width,r->desc.height);}pthread_mutex_unlock(&lock);
    }
    log_err("Non-null %s encoding not implemented: reason=%s format=%u view_dim=%u "
            "resource_dim=%u resource_format=%u width=%llu height=%u depth=%u "
            "mips=%u layout=%#x resource_flags=%#x va=%#llx destination=%#llx",
            kind, reason, format, dimension, r ? r->desc.dimension : 0,
            r ? r->desc.format : 0, (unsigned long long)(r ? r->desc.width : 0),
            r ? r->desc.height : 0, r ? r->desc.depth_or_array_size : 0,
            r ? r->desc.mip_levels : 0, r ? r->desc.layout : 0,
            r ? r->desc.flags : 0, (unsigned long long)(r ? r->gpu_address : 0),
            (unsigned long long)destination);
}

struct d3d12_srv_desc {
    uint32_t format;
    uint32_t dimension;
    uint32_t component_mapping;
    uint32_t padding;

    uint64_t data[3];
};

_Static_assert(sizeof(struct d3d12_srv_desc) == 40,
               "Invalid SRV descriptor layout");

static void PE_MS_ABI device_create_shader_resource_view(
    struct xbox_device *device,
    struct xbox_resource *resource,
    const struct d3d12_srv_desc *desc,
    uint64_t destination)
{
    log_info(
        "D3D12Device::CreateShaderResourceView: "
        "caller=%p device=%p resource=%p destination=0x%llx",
        __builtin_return_address(0),
        (void *)device,
        (void *)resource,
        (unsigned long long)destination
    );

    if (desc != NULL) {
        if (desc->dimension == 1) {
            log_info("SRVDesc: format=%u dimension=1 mapping=%#x first=%#llx count=%u stride=%u flags=%#x",
                desc->format, desc->component_mapping, (unsigned long long)desc->data[0],
                gfx10_view_dword(desc->data, 2), gfx10_view_dword(desc->data, 3),
                gfx10_view_dword(desc->data, 4));
        } else if (desc->dimension == 2 || desc->dimension == 4 || desc->dimension == 8) {
            log_info("SRVDesc: format=%u dimension=%u mapping=%#x first_mip=%u mip_count=%u plane=%u min_lod_bits=%#x",
                desc->format, desc->dimension, desc->component_mapping,
                gfx10_view_dword(desc->data, 0), gfx10_view_dword(desc->data, 1),
                desc->dimension == 4 ? gfx10_view_dword(desc->data, 2) : 0,
                gfx10_view_dword(desc->data, desc->dimension == 4 ? 3 : 2));
        } else {
            log_info("SRVDesc: format=%u dimension=%u mapping=%#x",
                desc->format, desc->dimension, desc->component_mapping);
        }
    }

    if (!destination)
        return;

    if (resource == NULL && desc != NULL) {
        /* Provisional null descriptor representation. */
        memset((void *)(uintptr_t)destination, 0, 32);
        return;
    }

    uint32_t words[8];
    if (gfx10_buffer_views_enabled() && resource && desc && desc->dimension == 1 &&
        gfx10_build_buffer_view(resource, desc->format, desc->component_mapping,
            desc->data[0], (uint32_t)desc->data[1], (uint32_t)(desc->data[1] >> 32),
            gfx10_view_dword(desc->data, 4), words)) {
        memcpy((void *)(uintptr_t)destination, words, sizeof(words));
        log_dbg("GFX10 buffer SRV: dst=%#llx words=%08x %08x %08x %08x (experimental)",
                (unsigned long long)destination, words[0], words[1], words[2], words[3]);
        return;
    }
    if (resource && desc && desc->dimension != 1) {
        const char *reason = gfx10_build_image_view(resource, desc->format,
            desc->dimension, desc->component_mapping, desc->data, false, words);
        if (!reason)
            gfx10_store_image_view("SRV", destination, words);
        else
            gfx10_log_view("SRV", resource, desc->format, desc->dimension,
                           destination, reason);
        return;
    }
    gfx10_log_view("SRV", resource, desc ? desc->format : 0,
                   desc ? desc->dimension : 0, destination,
                   !desc ? "default view unimplemented" : desc->dimension != 1 ? "image view" :
                   !gfx10_buffer_views_enabled() ? "buffer encoder disabled" : "unsupported buffer profile");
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

static void PE_MS_ABI device_create_render_target_view(
    struct xbox_device *device,
    struct xbox_resource *resource,
    const uint32_t *desc,
    uintptr_t destination)
{
    (void)device;

    if (!destination || !desc || !resource) {
        log_err(
            "CreateRenderTargetView: invalid arguments "
            "resource=%p desc=%p destination=%p",
            (void *)resource,
            (const void *)desc,
            (void *)destination
        );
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
        if (!depth) depth = 1;
        if (view.first_w_slice >= depth) {
            log_err("CreateRenderTargetView: invalid first W slice=%u depth=%u",
                view.first_w_slice, depth);
            return;
        }
        uint32_t remaining = depth - view.first_w_slice;
        view.w_size = desc[4] == UINT32_MAX ? remaining : desc[4];
        if (!view.w_size || view.w_size > remaining) {
            log_err("CreateRenderTargetView: invalid WSize=%u remaining=%u",
                view.w_size, remaining);
            return;
        }
        break;
    }

    default:
        log_err(
            "CreateRenderTargetView: unsupported dimension=%u "
            "format=%u destination=%p",
            view.dimension,
            view.format,
            (void *)destination
        );
        return;
    }

    memcpy((void *)destination, &view, sizeof(view));
    if(view.dimension==4 && view.mip==0)ui_target_register(resource->gpu_address,(unsigned)resource->desc.width,resource->desc.height);

    log_dbg(
        "CreateRenderTargetView: format=%u dimension=%u "
        "mip=%u plane=%u first_w_slice=%u w_size=%u destination=%p (software)",
        view.format,
        view.dimension,
        view.mip,
        view.plane,
        view.first_w_slice,
        view.w_size,
        (void *)destination
    );
}

struct d3d12_dsv_desc {
    uint32_t format;
    uint32_t dimension;
    uint32_t flags;
    uint32_t data[3];
};

_Static_assert(sizeof(struct d3d12_dsv_desc) == 24,
               "Invalid DSV descriptor layout");

struct software_dsv {
    uint64_t resource_address;
    uint32_t format;
    uint32_t dimension;
    uint32_t flags;
    uint32_t data[3];
};

_Static_assert(sizeof(struct software_dsv) == 32,
               "Invalid software DSV size");

static void PE_MS_ABI device_create_depth_stencil_view(
    struct xbox_device *device,
    struct xbox_resource *resource,
    const struct d3d12_dsv_desc *desc,
    uintptr_t destination)
{
    (void)device;

    if (!destination || !resource || !desc) {
        log_err(
            "CreateDepthStencilView: unsupported arguments"
        );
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
        log_err(
            "CreateDepthStencilView: unsupported dimension=%u",
            desc->dimension
        );
        return;
    }

    memcpy((void *)destination, &view, sizeof(view));

    log_info(
        "D3D12Device::CreateDepthStencilView: "
        "caller=%p resource=%p address=0x%llx "
        "format=%u dimension=%u flags=0x%x "
        "destination=%p (software)",
        __builtin_return_address(0),
        (void *)resource,
        (unsigned long long)view.resource_address,
        view.format,
        view.dimension,
        view.flags,
        (void *)destination
    );
}

struct d3d12_uav_desc {
    uint32_t format;
    uint32_t dimension;

    uint64_t data[4];
};

_Static_assert(sizeof(struct d3d12_uav_desc) == 40,
               "Invalid UAV descriptor layout");

static void PE_MS_ABI device_create_unordered_access_view(
    struct xbox_device *device,
    struct xbox_resource *resource,
    struct xbox_resource *counter_resource,
    const struct d3d12_uav_desc *desc,
    uint64_t destination)
{
    log_info(
        "D3D12Device::CreateUnorderedAccessView: "
        "caller=%p device=%p resource=%p "
        "counter=%p destination=0x%llx",
        __builtin_return_address(0),
        (void *)device,
        (void *)resource,
        (void *)counter_resource,
        (unsigned long long)destination
    );

    if (desc != NULL) {
        if (desc->dimension == 1) {
            log_info("UAVDesc: format=%u dimension=1 first=%#llx count=%u stride=%u counter_offset=%#llx flags=%#x",
                desc->format, (unsigned long long)desc->data[0],
                gfx10_view_dword(desc->data, 2), gfx10_view_dword(desc->data, 3),
                (unsigned long long)desc->data[2], gfx10_view_dword(desc->data, 6));
        } else if (desc->dimension == 2 || desc->dimension == 4) {
            log_info("UAVDesc: format=%u dimension=%u mip=%u plane=%u",
                desc->format, desc->dimension, gfx10_view_dword(desc->data, 0),
                desc->dimension == 4 ? gfx10_view_dword(desc->data, 1) : 0);
        } else if (desc->dimension == 8) {
            log_info("UAVDesc: format=%u dimension=8 mip=%u first_w_slice=%u w_size=%u",
                desc->format, gfx10_view_dword(desc->data, 0),
                gfx10_view_dword(desc->data, 1), gfx10_view_dword(desc->data, 2));
        } else {
            log_info("UAVDesc: format=%u dimension=%u", desc->format, desc->dimension);
        }
    }

    if (!destination)
        return;

    if (resource == NULL &&
        counter_resource == NULL &&
        desc != NULL) {
        /* Provisional null UAV representation. */
        memset((void *)(uintptr_t)destination, 0, 32);
        return;
    }

    uint32_t words[8];
    if (gfx10_buffer_views_enabled() && resource && desc && desc->dimension == 1 &&
        !counter_resource && desc->data[2] == 0 &&
        gfx10_build_buffer_view(resource, desc->format, 0x1688,
            desc->data[0], (uint32_t)desc->data[1], (uint32_t)(desc->data[1] >> 32),
            gfx10_view_dword(desc->data, 6), words)) {
        memcpy((void *)(uintptr_t)destination, words, sizeof(words));
        log_dbg("GFX10 buffer UAV: dst=%#llx words=%08x %08x %08x %08x (experimental)",
                (unsigned long long)destination, words[0], words[1], words[2], words[3]);
        return;
    }
    if (resource && desc && desc->dimension != 1 && !counter_resource) {
        const char *reason = gfx10_build_image_view(resource, desc->format,
            desc->dimension, 0x1688u, desc->data, true, words);
        if (!reason)
            gfx10_store_image_view("UAV", destination, words);
        else
            gfx10_log_view("UAV", resource, desc->format, desc->dimension,
                           destination, reason);
        return;
    }
    gfx10_log_view("UAV", resource, desc ? desc->format : 0,
                   desc ? desc->dimension : 0, destination,
                   counter_resource ? "counter resource" : !desc ? "default view unimplemented" :
                   desc->dimension != 1 ? "image view" : !gfx10_buffer_views_enabled() ?
                   "buffer encoder disabled" : "unsupported buffer profile");
}

static void PE_MS_ABI device_create_raw_srv_x(
    struct xbox_device *device,
    const void *resource_desc,
    const void *view_desc,
    uint64_t destination)
{
    log_info(
        "D3D12Device::CreateRawSRVX: "
        "caller=%p device=%p resource_desc=%p "
        "view_desc=%p destination=0x%llx",
        __builtin_return_address(0),
        (void *)device,
        resource_desc,
        view_desc,
        (unsigned long long)destination
    );

    if (resource_desc != NULL) {
        uint32_t words[4];
        memcpy(words, resource_desc, sizeof(words));

        log_info(
            "RawSRVX resource: "
            "%08x %08x %08x %08x",
            words[0], words[1],
            words[2], words[3]
        );
    }

    if (view_desc != NULL) {
        uint32_t words[4];
        memcpy(words, view_desc, sizeof(words));

        log_info(
            "RawSRVX view: "
            "%08x %08x %08x %08x",
            words[0], words[1],
            words[2], words[3]
        );
    }

    if (destination != 0)
        memset((void *)(uintptr_t)destination, 0, 32);
}

struct d3d12_resource_allocation_info {
    uint64_t size;
    uint64_t alignment;
};

_Static_assert(sizeof(struct d3d12_resource_allocation_info) == 16,
               "Invalid allocation info ABI");

struct d3d12_format_block {
    uint32_t width;
    uint32_t height;
    uint32_t bytes;
};

static bool format_block_info(uint32_t format,
                              struct d3d12_format_block *block)
{
    if (format >= 1 && format <= 4)
        *block = (struct d3d12_format_block){1, 1, 16};
    else if (format >= 5 && format <= 8)
        *block = (struct d3d12_format_block){1, 1, 12};
    else if (format >= 9 && format <= 22)
        *block = (struct d3d12_format_block){1, 1, 8};
    else if ((format >= 23 && format <= 47) || format == 67 ||
             (format >= 87 && format <= 93) || format == 100 || format == 101)
        *block = (struct d3d12_format_block){1, 1, 4};
    else if ((format >= 48 && format <= 52) ||
             (format >= 53 && format <= 59) ||
             format == 85 || format == 86 ||
             (format >= 114 && format <= 115))
        *block = (struct d3d12_format_block){1, 1, 2};
    else if ((format >= 60 && format <= 65) ||
             (format >= 111 && format <= 113))
        *block = (struct d3d12_format_block){1, 1, 1};
    else if (format == 66)
        *block = (struct d3d12_format_block){8, 1, 1};
    else if (format == 68 || format == 69 || format == 107)
        *block = (struct d3d12_format_block){2, 1, 4};
    else if (format == 102)
        *block = (struct d3d12_format_block){1, 1, 8};
    else if (format == 108 || format == 109)
        *block = (struct d3d12_format_block){2, 1, 8};
    else if ((format >= 70 && format <= 72) ||
             (format >= 79 && format <= 81))
        *block = (struct d3d12_format_block){4, 4, 8};
    else if ((format >= 73 && format <= 78) ||
             (format >= 82 && format <= 84) || (format >= 94 && format <= 99))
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

static bool align_up_u64(uint64_t value, uint64_t alignment,
                         uint64_t *result)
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
static bool resource_xbox_depth_size(const struct d3d12_resource_desc *desc,
                                     uint64_t *size)
{
    if (desc->dimension != 3 || !desc->width || !desc->height ||
        !desc->depth_or_array_size || !desc->sample_count ||
        desc->width > 16384 || desc->height > 16384)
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
    const bool stencil_plane = desc->format != 119 ||
        (depth_target && !(desc->flags & 1u));
    uint64_t total = 0;

    if (depth_target) {
        uint64_t metadata_w, metadata_h;
        if (!align_up_u64(w, 1024, &metadata_w) ||
            !align_up_u64(h, 1024, &metadata_h) ||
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
            if ((plane == 0 && !depth_plane) ||
                (plane == 1 && !stencil_plane))
                continue;
            uint64_t tile_height = plane == 0 ? 128 : 256;
            uint64_t bytes = 1 + (w - 1) / 256;
            if (!multiply_u64(&bytes, 1 + (h - 1) / tile_height) ||
                !multiply_u64(&bytes, 0x10000) ||
                !multiply_u64(&bytes, desc->depth_or_array_size) ||
                !multiply_u64(&bytes, desc->sample_count) ||
                !add_u64(&total, bytes))
                return false;
        }
        if (w > 1) w >>= 1;
        if (h > 1) h >>= 1;
    }

    *size = total;
    return total != 0;
}

static bool resource_allocation_alignment(
    const struct d3d12_resource_desc *desc,
    uint64_t *alignment)
{
    if (desc->alignment == 0) {
        *alignment = desc->sample_count > 1 ? 0x400000 : 0x10000;
        return true;
    }

    if (desc->alignment != 0x1000 && desc->alignment != 0x10000 &&
        desc->alignment != 0x400000)
        return false;

    *alignment = desc->alignment;
    /* The special depth-plane estimator uses 64 KiB tiles. A 4 KiB
     * request must not advertise an alignment smaller than this model. */
    if (desc->dimension == 3 && (resource_xbox_depth_format(desc->format) || desc->layout == 0x109) &&
        *alignment < 0x10000)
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
            if (!multiply_u64(&pitch, block->bytes) ||
                !align_up_u64(pitch, 256, &pitch) ||
                !multiply_u64(&pitch, h) || !add_u64(&total, pitch))
                return false;
            w = w / 2 + w % 2;
            h = h / 2 + h % 2;
        }
    } else if (desc->layout == 0x102 && desc->mip_levels > 1) {
        if (block->width != 1 || block->height != 1 ||
            !gfx10_micro_mip_size(desc->width, desc->height, block->bytes,
                                  desc->mip_levels, &total))
            return false;
    } else {
        /* GFX10.3 SW_4KB_S / SW_256B_D / SW_64KB_S, in storage elements. */
        static const uint16_t tile_w[3][5] = {{64,64,32,32,16},{16,16,8,8,4},{256,256,128,128,64}};
        static const uint16_t tile_h[3][5] = {{64,32,32,16,16},{16,8,8,4,4},{256,128,128,64,64}};
        static const uint32_t tile_bytes[3] = {4096,256,65536};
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
                                          uint32_t mip_levels, uint64_t *size)
{
    const uint64_t tile_width = block->bytes == 8 ? 512 : 256;
    const uint64_t tile_height = 256;
    uint64_t width = desc->width, height = desc->height;
    uint64_t standard_size = 0, tail_size = 0;
    bool packed = false;

    for (uint32_t mip = 0; mip < mip_levels; ++mip) {
        if (mip_levels > 1 && (packed ||
            (width <= tile_width / 2 && height <= tile_height &&
             mip_levels - mip <= 12))) {
            packed = true;
            uint64_t bytes = 1 + (width - 1) / 4;
            if (!multiply_u64(&bytes, 1 + (height - 1) / 4) ||
                !multiply_u64(&bytes, block->bytes) ||
                !align_up_u64(tail_size, 256, &tail_size) ||
                !add_u64(&tail_size, bytes))
                return false;
        } else {
            uint64_t bytes = 1 + (width - 1) / tile_width;
            if (!multiply_u64(&bytes, 1 + (height - 1) / tile_height) ||
                !multiply_u64(&bytes, 0x10000) ||
                !add_u64(&standard_size, bytes))
                return false;
        }
        if (width > 1) width >>= 1;
        if (height > 1) height >>= 1;
    }

    if (!align_up_u64(tail_size, 0x10000, &tail_size) ||
        !add_u64(&standard_size, tail_size) ||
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
                                           uint32_t mip_levels, uint64_t *size)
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
        if (!multiply_u64(&bytes, 1 + (by - 1) / tile_h) ||
            !multiply_u64(&bytes, 4096) || !add_u64(&total, bytes))
            return false;
        if (w > 1) w >>= 1;
        if (h > 1) h >>= 1;
    }
    if (!multiply_u64(&total, desc->depth_or_array_size))
        return false;
    *size = total;
    return true;
}

static bool resource_estimated_size(const struct d3d12_resource_desc *desc,
                                    uint64_t *size)
{
    if (desc->dimension == 1) {
        *size = desc->width;
        return desc->width != 0;
    }

    if (desc->dimension < 2 || desc->dimension > 4 || desc->width == 0 ||
        desc->height == 0 || desc->depth_or_array_size == 0 ||
        desc->sample_count == 0)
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

        if (!multiply_u64(&level_size, blocks_y) ||
            !multiply_u64(&level_size, depth) ||
            !multiply_u64(&level_size, array_size) ||
            !multiply_u64(&level_size, block.bytes) ||
            !multiply_u64(&level_size, desc->sample_count) ||
            !add_u64(&total, level_size))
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
    if (desc->layout == 0x10a && desc->dimension == 3 &&
        desc->sample_count == 1 && !(desc->flags & 2u) &&
        block.width == 4 && block.height == 4 &&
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
        desc->dimension == 3 && desc->sample_count == 1 &&
        desc->sample_quality == 0 && !(desc->flags & 3u) &&
        mip_levels <= 15 && block.width == 4 && block.height == 4 &&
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
    if (desc->layout == 0 && desc->alignment == 0x1000 &&
        desc->dimension == 3 && desc->mip_levels == 1 &&
        desc->sample_count == 1 && !(desc->flags & 3u) &&
        block.width == 1 && block.height == 1 &&
        block.bytes <= 16 && !(block.bytes & (block.bytes - 1)) &&
        !(desc->format >= 19 && desc->format <= 22) &&
        !(desc->format >= 39 && desc->format <= 40) &&
        !(desc->format >= 44 && desc->format <= 47) &&
        desc->format != 53 && desc->format != 55) {
        implicit_desc = *desc;
        implicit_desc.layout = 0x105;
        desc = &implicit_desc;
    }
    bool linear = desc->layout == 0x100 || desc->layout == 1;
    bool small_tile = desc->layout == 0x109 || desc->layout == 0x105 || desc->layout == 0x102;
    if (desc->sample_count == 1 && !(desc->flags & 3u) &&
        desc->mip_levels && desc->mip_levels <= 15 &&
        ((linear && (desc->dimension == 3 ||
                     (desc->dimension == 2 && desc->height == 1) ||
                     (desc->dimension == 4 && desc->mip_levels == 1))) ||
         (small_tile && desc->dimension == 3 &&
          (desc->mip_levels == 1 || (desc->layout == 0x102 &&
           block.width == 1 && block.height == 1)) &&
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
    if (desc->dimension == 4 && desc->layout == 0x105 &&
        desc->sample_count == 1 && desc->mip_levels == 1 &&
        !(desc->flags & 2u) && block.width == 1 && block.height == 1 &&
        block.bytes <= 16 && !(block.bytes & (block.bytes - 1))) {
        uint64_t footprint;
        if (!gfx10_volume_4k_size(desc->width, desc->height,
                                 desc->depth_or_array_size, block.bytes,
                                 &footprint))
            return false;
        if (footprint > total) total = footprint;
    }
    *size = total;
    return total != 0;
}

/* Keep UINT64_MAX for truly unsupported/invalid descriptors, but log
 * enough information to diagnose the reason without another debugger run. */
static void allocation_log_failure(void *caller, uint32_t index,
                                   const struct d3d12_resource_desc *desc,
                                   const char *reason)
{
    PATCH_LOG(err, "GetResourceAllocationInfo: caller=%p index=%u reason=%s "
              "dimension=%u width=%llu height=%u array/depth=%u mips=%u "
              "format=%u samples=%u quality=%u alignment=%#llx "
              "layout=%#x flags=%#x reserved=%#x",
              caller, index, reason, desc->dimension,
              (unsigned long long)desc->width, desc->height,
              (unsigned)desc->depth_or_array_size, (unsigned)desc->mip_levels,
              desc->format, desc->sample_count, desc->sample_quality,
              (unsigned long long)desc->alignment, desc->layout,
              desc->flags, desc->reserved);
}

/* Discovery-only estimates; this does not implement real GPU addressing. */
static struct d3d12_resource_allocation_info *PE_MS_ABI
device_get_resource_allocation_info(
    struct d3d12_resource_allocation_info *out,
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
        PATCH_LOG(err, "GetResourceAllocationInfo: caller=%p count=%u descs=%p mask=%#x",
                  caller, count, (const void *)descs, visible_mask);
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

        if (desc->dimension != 1 && (desc->layout == 0x100 || desc->layout == 0x105 ||
                                     desc->layout == 0x102 || desc->layout == 0x109 || desc->layout == 1))
            log_dbg("XG allocation: caller=%p dimension=%u format=%u layout=%#x "
                    "width=%llu height=%u array/depth=%u mips=%u flags=%#x size=%#llx alignment=%#llx",
                    caller, desc->dimension, desc->format, desc->layout,
                    (unsigned long long)desc->width, desc->height,
                    (unsigned)desc->depth_or_array_size, (unsigned)desc->mip_levels, desc->flags,
                    (unsigned long long)allocation_size, (unsigned long long)alignment);

        if (desc->dimension != 1 && desc->format >= 116 && desc->format <= 120)
            log_dbg("GetResourceAllocationInfo: caller=%p Xbox format=%u "
                    "width=%llu height=%u array=%u mips=%u samples=%u "
                    "layout=%#x flags=%#x size=%#llx alignment=%#llx estimated",
                    caller, desc->format, (unsigned long long)desc->width,
                    desc->height, (unsigned)desc->depth_or_array_size,
                    (unsigned)desc->mip_levels, desc->sample_count,
                    desc->layout, desc->flags, (unsigned long long)allocation_size,
                    (unsigned long long)alignment);

        total_size = aligned_total;
        if (alignment > max_alignment)
            max_alignment = alignment;
    }

    uint64_t final_size;
    if (!align_up_u64(total_size, max_alignment, &final_size)) {
        PATCH_LOG(err, "GetResourceAllocationInfo: caller=%p final size overflow count=%u", caller, count);
        return out;
    }
    out->size = final_size;
    out->alignment = max_alignment;

    log_dbg("D3D12Device::GetResourceAllocationInfo: caller=%p "
            "count=%u size=0x%llx alignment=0x%llx estimated",
            caller, count, (unsigned long long)out->size,
            (unsigned long long)out->alignment);

    return out;
}

struct d3d12_resource_allocation_info1 {
    uint64_t offset;
    uint64_t alignment;
    uint64_t size;
};

_Static_assert(
    sizeof(struct d3d12_resource_allocation_info1) == 24,
    "Invalid allocation details layout"
);

static struct d3d12_resource_allocation_info *PE_MS_ABI
device_get_resource_allocation_info_2(
    struct d3d12_resource_allocation_info *out,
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

        PATCH_LOG(warn, "GetResourceAllocationInfo2: caller=%p unsupported count=%u descs=%p",
                  __builtin_return_address(0), count, (const void *)descs);

        return out;
    }

    device_get_resource_allocation_info(
        out, device, visible_mask, count, descs
    );

    if (details && out->size != UINT64_MAX) {
        details[0].offset = 0;
        details[0].alignment = out->alignment;
        details[0].size = out->size;
    }

    log_dbg(
        "D3D12Device::GetResourceAllocationInfo2: "
        "caller=%p count=%u size=0x%llx "
        "alignment=0x%llx estimated",
        __builtin_return_address(0),
        count,
        (unsigned long long)out->size,
        (unsigned long long)out->alignment
    );

    return out;
}

static void committed_resource_destroy(struct com_object *object)
{
    struct xbox_resource *resource = (struct xbox_resource *)object;
    ui_target_unregister(resource->gpu_address);

    if (resource->release_display_memory != NULL)
        resource->release_display_memory(resource->owned_mapping, DISPLAY_XMEM_ATTRIBUTES);
    else
        munmap(resource->owned_mapping, resource->owned_length);
}

static int32_t create_committed_storage(struct xbox_device *device, const struct d3d12_resource_desc *desc, uint32_t state, const uint8_t *iid, void **out, bool display)
{
    struct d3d12_resource_allocation_info info;

    device_get_resource_allocation_info(&info, device, 1, 1, desc);
    if (info.size == UINT64_MAX || info.size > SIZE_MAX - info.alignment)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    const struct xmem_allocation_hooks *hooks = display ? host_guest_export("__XMemAllocationHooks__", sizeof(*hooks)) : NULL;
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

    int32_t result = (address % info.alignment == 0) ? create_resource(device, address, desc, state, iid, out) : E_OUTOFMEMORY;

    if (result != S_OK) {
        if (hooks != NULL)
            hooks->release(mapping, DISPLAY_XMEM_ATTRIBUTES);
        else
            munmap(mapping, length);

        PATCH_LOG(err, "create_committed_resource: caller=%p HRESULT=%#x",
                  __builtin_return_address(0), (unsigned)result);
        return result;
    }

    struct xbox_resource *resource = *out;

    resource->owned_mapping = mapping;
    resource->owned_length = length;
    resource->owned_size = info.size;
    resource->release_display_memory = hooks != NULL ? hooks->release : NULL;
    resource->base.destroy = committed_resource_destroy;
    log_info("D3D12 committed resource %p, format %u, %llu estimated bytes, backing %p (%s)", *out, desc->format, (unsigned long long)info.size, (void *)address, hooks != NULL ? "title hook" : "host mapping");
    return S_OK;
}

/* Standard device slot 27 is used for the CPU-readable query result buffer. */
static int32_t PE_MS_ABI device_create_committed_resource(struct xbox_device *device, const struct d3d12_heap_properties *heap, uint32_t flags, const struct d3d12_resource_desc *desc, uint32_t state, const void *clear_value, const uint8_t *iid, void **out)
{
    if (out == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;
    if (heap == NULL || desc == NULL || iid == NULL)
        PATCH_RETURN_ERROR(E_POINTER);

    if (!iid_equal(iid, resource_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    if (heap->type != 3 || flags != 0 || desc->dimension != 1 || desc->height != 1 || desc->depth_or_array_size != 1 || desc->mip_levels != 1 ||
        desc->layout != 1 || desc->format != 0 || desc->sample_count != 1 || desc->sample_quality != 0 || desc->flags != 0 || state != 0x400 || clear_value != NULL) {
        log_err("Unsupported committed resource: heap %u flags %#x dimension %u state %#x", heap->type, flags, desc->dimension, state);
        return E_NOTIMPL;
    }

    return create_committed_storage(device, desc, state, iid, out, false);
}

/*
 * Slot 127 supplies three extension arguments between the optimized clear
 * value and the IID. Only their zero forms have been observed. The clear
 * value is an optimization hint. Creating a resource does not clear it.
 */
static int32_t PE_MS_ABI device_create_committed_resource_x(struct xbox_device *device, const struct d3d12_heap_properties *heap, uint32_t heap_flags, const struct d3d12_resource_desc *desc, uint32_t state, const void *clear_value, uintptr_t ext1, uint32_t ext2, uintptr_t ext3, const uint8_t *iid, void **out)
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
    bool staging_buffer = desc->dimension == 1 && desc->layout == 1 &&
        desc->format == 0 && desc->height == 1 && desc->flags == 0;
    bool staging_texture = desc->dimension == 3 && desc->layout == 0x100 &&
        !(desc->flags & 7u);
    bool staging = (heap->type == 2 || heap->type == 3) && heap_flags == 0 &&
        (staging_buffer || staging_texture) &&
        desc->width != 0 && desc->height != 0 &&
        desc->depth_or_array_size == 1 && desc->mip_levels == 1 &&
        desc->sample_count == 1 && desc->sample_quality == 0 &&
        !(desc->flags & 7u) && clear_value == NULL;

    if ((!display && !staging) || ext1 != 0 || ext2 != 0 || ext3 != 0) {
        PATCH_LOG(err, "Device slot 127: caller=%p heap=%u heap_flags=%#x "
                  "dimension=%u width=%llu height=%u format=%u layout=%#x "
                  "resource_flags=%#x state=%#x clear=%p ext=[%#llx,%#x,%#llx] "
                  "unsupported profile",
                  __builtin_return_address(0), heap->type, heap_flags,
                  desc->dimension, (unsigned long long)desc->width, desc->height,
                  desc->format, desc->layout, desc->flags, state, clear_value,
                  (unsigned long long)ext1, ext2, (unsigned long long)ext3);
        return E_NOTIMPL;
    }

    if (staging)
        log_info("D3D12 slot 127: CPU-visible %s %s format=%u width=%llu "
                 "height=%u state=%#x (software backing only)",
                 heap->type == 2 ? "UPLOAD" : "READBACK",
                 staging_buffer ? "buffer" : "texture", desc->format,
                 (unsigned long long)desc->width, desc->height, state);

    return create_committed_storage(device, desc, state, iid, out, display);
}

static void PE_MS_ABI device_create_sampler_x(
    struct xbox_device *device,
    const void *desc,
    uintptr_t destination)
{
    log_info(
        "D3D12Device::CreateSamplerX: "
        "caller=%p device=%p desc=%p destination=%p",
        __builtin_return_address(0),
        (void *)device,
        desc,
        (void *)destination
    );

    if (desc == NULL || destination == 0)
        return;

    uint32_t words[21];
    memcpy(words, desc, sizeof(words));

    log_dbg(
        "SamplerX filters: mag=%u min=%u z=%u mip=%u",
        words[1], words[2], words[3], words[4]
    );

    log_dbg(
        "SamplerX fields: [%u, %u, %u]",
        words[6], words[7], words[8]
    );

    log_dbg(
        "SamplerX border: [%08x, %08x, %08x, %08x]",
        words[17], words[18], words[19], words[20]
    );

    /*
     * Discovery-only placeholder.
     * Not a valid Scarlett hardware sampler descriptor.
     */
    memset((void *)destination, 0, 16);
}

static void PE_MS_ABI device_copy_descriptors_simple(
    struct xbox_device *device,
    uint32_t count,
    uintptr_t destination,
    uintptr_t source,
    uint32_t type)
{
    uint32_t increment = descriptor_increment_size(type);

    log_dbg(
        "D3D12Device::CopyDescriptorsSimple: "
        "caller=%p device=%p count=%u "
        "destination=%p source=%p type=%u stride=%u",
        __builtin_return_address(0),
        (void *)device,
        count,
        (void *)destination,
        (void *)source,
        type,
        increment
    );

    if (!count || !increment || !destination || !source)
        return;

    if (count > SIZE_MAX / increment)
        return;

    memmove(
        (void *)destination,
        (const void *)source,
        (size_t)count * increment
    );
}

static int32_t PE_MS_ABI device_register_page_pool_x(
    struct xbox_device *device,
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

    if (pool->page_count != 0 &&
        (pool->address != address ||
         pool->page_count != page_count)) {
        log_err("RegisterPagePoolX: multiple pools not supported");
        return E_NOTIMPL;
    }

    pool->address = address;
    pool->page_count = page_count;

    *out = pool;

    log_info(
        "D3D12Device::RegisterPagePoolX: "
        "caller=%p device=%p address=0x%llx "
        "pages=%u size=0x%llx handle=%p",
        __builtin_return_address(0),
        (void *)device,
        (unsigned long long)address,
        page_count,
        (unsigned long long)page_count * 0x10000ull,
        *out
    );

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
struct ui_stream_pipeline { struct xbox_pipeline_state pipeline; enum ui_cpu_shader_id shader_id; };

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
static pthread_once_t shader_dump_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t shader_dump_lock = PTHREAD_MUTEX_INITIALIZER;
static char shader_dump_dir[128];
static bool shader_dump_enabled, shader_dump_draws;
static uint64_t shader_dump_serial;
static FILE *shader_dump_trace;
static unsigned shader_dump_trace_count;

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
    if (!value || strcmp(value, "1")) return;
    if (mkdir("shader_dump", 0700) && errno != EEXIST) {
        log_err("shader dump: cannot create shader_dump: %s", strerror(errno));
        return;
    }
    snprintf(shader_dump_dir, sizeof(shader_dump_dir), "shader_dump/run-%ld-XXXXXX", (long)getpid());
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
            fputs("kind\tlist\tpso\tcaller\tcount\tinstances\tfirst\tbase\tfirst_instance\ttopology\tvb0\tvb_size\tstride\tib\tib_size\tib_format\troot0_kind\troot0_address\trtv0\tdepth\n", shader_dump_trace);
            fflush(shader_dump_trace);
        } else log_err("shader dump: cannot create draw trace: %s", strerror(errno));
    }
    log_info("shader dump: %s", shader_dump_dir);
}

static bool shader_dump_active(void)
{
    pthread_once(&shader_dump_once, shader_dump_init);
    return shader_dump_enabled;
}

/* All callers pass an immutable, host-owned copy except the raw stream path. */
static void shader_dump_blob(FILE *meta, const char *dir, const char *name,
                             const void *data, size_t size)
{
    if (!size) { fprintf(meta, "%s size=0\n", name); return; }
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
        if (fclose(f)) ok = false;
        if (!ok) unlink(path);
    }
    fprintf(meta, "%s size=%zu fnv1a64=%016llx %s\n", name, size,
            (unsigned long long)shader_blob_hash(data, size), ok ? "saved" : "write-failed");
    if (!ok) log_err("shader dump: failed writing %s", path);
}

static FILE *shader_dump_begin(char dir[256], const char *kind, const void *object,
                               const void *caller)
{
    if (!shader_dump_active()) return NULL;
    pthread_mutex_lock(&shader_dump_lock);
    uint64_t serial = ++shader_dump_serial;
    pthread_mutex_unlock(&shader_dump_lock);
    snprintf(dir, 256, "%s/%08llu-%s-%p", shader_dump_dir,
             (unsigned long long)serial, kind, object);
    if (mkdir(dir, 0700)) {
        log_err("shader dump: mkdir failed: %s", strerror(errno));
        return NULL;
    }
    char path[320];
    snprintf(path, sizeof(path), "%s/meta.txt", dir);
    FILE *meta = fopen(path, "w");
    if (!meta) { log_err("shader dump: metadata open failed: %s", strerror(errno)); return NULL; }
    fprintf(meta, "kind=%s\nobject=%p\ncaller=%p\n", kind, object, caller);
    return meta;
}

static void shader_dump_root(FILE *meta, const char *dir, const struct xbox_root_signature *root)
{
    fprintf(meta, "root=%p\n", (const void *)root);
    if (root) shader_dump_blob(meta, dir, "root_signature", root->bytes, root->size);
}

/* CreatePipelineStateX has an unknown Xbox-specific stream layout. Save the
 * exact stream and conservatively probe aligned {type,padding,pointer,size}
 * candidates for PC-compatible shader subobjects. These are NOT verified
 * subobject boundaries; the metadata explicitly labels them candidates. */
static void shader_dump_stream(const void *object, const void *caller,
                               const void *stream, size_t size)
{
    char dir[256];
    FILE *meta = shader_dump_begin(dir, "stream", object, caller);
    if (!meta) return;
    fprintf(meta, "stream_address=%p\nstream_size=%zu\n", stream, size);
    uint8_t *copy = size && size <= SHADER_DUMP_MAX_BLOB ? malloc(size) : NULL;
    if (!copy || !page_mapping_read(copy, (uintptr_t)stream, size)) {
        fputs("stream unavailable or over size limit\n", meta);
        free(copy); fclose(meta); return;
    }
    shader_dump_blob(meta, dir, "stream", copy, size);
    size_t budget = SHADER_DUMP_MAX_BLOB;
    unsigned found = 0;
    for (size_t i = 0; i + 24 <= size && found < 32; i += 8) {
        uint32_t tag;
        uint64_t address, length;
        memcpy(&tag, copy+i, 4);
        memcpy(&address, copy+i+8, 8);
        memcpy(&length, copy+i+16, 8);
        if (!((tag >= 1 && tag <= 6) || tag == 24 || tag == 25) ||
            address < 4096 || length < 4 || length > budget ||
            length > SHADER_DUMP_MAX_BLOB || address > UINT64_MAX-length) continue;
        uint8_t *payload = malloc((size_t)length);
        if (!payload) break;
        if (page_mapping_read(payload, address, (size_t)length)) {
            char label[64];
            snprintf(label, sizeof(label), "candidate_tag%u_off%zx", tag, i);
            fprintf(meta, "candidate offset=%#zx tag=%u address=%#llx (unverified)\n", i, tag, (unsigned long long)address);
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
static void shader_dump_draw(const struct xbox_command_list *list, const void *caller,
                             const char *kind, uint32_t count, uint32_t instances,
                             uint32_t first, int32_t base, uint32_t first_instance)
{
    if (!shader_dump_active() || !shader_dump_draws || !shader_dump_trace) return;
    pthread_mutex_lock(&shader_dump_lock);
    if (shader_dump_trace_count < SHADER_DUMP_MAX_TRACE) {
        const struct discovery_graphics_state *g = &list->graphics;
        const struct discovery_buffer_view *vb = &g->vertex_buffers[0], *ib = &g->index_buffer;
        const struct discovery_root_binding *root = !strcmp(kind, "dispatch_xyz") ? &g->compute[0] : &g->graphics[0];
        fprintf(shader_dump_trace, "%s\t%p\t%p\t%p\t%u\t%u\t%u\t%d\t%u\t%u\t%#llx\t%u\t%u\t%#llx\t%u\t%u\t%u\t%#llx\t%#llx\t%#llx\n",
                kind, (const void *)list, list->pipeline_state, caller, count, instances, first, base, first_instance, list->primitive_topology,
                (unsigned long long)vb->address, vb->size, vb->stride_or_format,
                (unsigned long long)ib->address, ib->size, ib->stride_or_format,
                (unsigned)root->kind, (unsigned long long)root->address,
                (unsigned long long)g->render_targets[0], (unsigned long long)g->depth_target);
        ++shader_dump_trace_count;
        if (!(shader_dump_trace_count & 63u) || shader_dump_trace_count == SHADER_DUMP_MAX_TRACE)
            fflush(shader_dump_trace);
        if (shader_dump_trace_count == SHADER_DUMP_MAX_TRACE)
            log_info("shader dump: draw trace reached %u records", SHADER_DUMP_MAX_TRACE);
    }
    pthread_mutex_unlock(&shader_dump_lock);
}

/* The captured DXBC/XDAT payloads decompress to native PS_Clear and
 * PS_BlitCalibration. Identify the exact compressed shader pair, not size. */
static enum ui_cpu_shader_id ui_identify_stream(const void *stream,size_t size)
{
    uint8_t sub[48];
    if(size<64||!page_mapping_read(sub,(uintptr_t)stream+16,sizeof(sub)))return UI_CPU_UNKNOWN;
    uint32_t tag1,tag2;uint64_t a,b,na,nb;
    memcpy(&tag1,sub,4);memcpy(&a,sub+8,8);memcpy(&na,sub+16,8);
    memcpy(&tag2,sub+24,4);memcpy(&b,sub+32,8);memcpy(&nb,sub+40,8);
    if(tag1!=1||tag2!=2||na>2048||nb>2048||!na||!nb)return UI_CPU_UNKNOWN;
    uint8_t raw[2048];if(!page_mapping_read(raw,a,na))return UI_CPU_UNKNOWN;
    uint64_t va=shader_blob_hash(raw,na);if(!page_mapping_read(raw,b,nb))return UI_CPU_UNKNOWN;
    uint64_t pa=shader_blob_hash(raw,nb);
    if(va==UINT64_C(0xe5fcb71cbca948c4)&&pa==UINT64_C(0x7ba0e3e2345b876d))return UI_CPU_STREAM_CLEAR;
    if(va==UINT64_C(0xac2db5ab29dcc4e1)&&pa==UINT64_C(0x47ee3e08b61101df))return UI_CPU_STREAM_CALIBRATION;
    return UI_CPU_UNKNOWN;
}

static int32_t PE_MS_ABI device_create_pipeline_state_x(
    struct xbox_device *device,
    const struct pipeline_state_stream_desc *desc,
    const uint8_t *iid,
    void **out)
{
    static const uint8_t pipeline_iid[16] = {
        0xf3, 0x30, 0x5a, 0x76, 0x24, 0xf6, 0x6f, 0x4c,
        0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45,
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

    struct xbox_pipeline_state *pipeline =
        (struct xbox_pipeline_state *)
        com_create(
            sizeof(struct ui_stream_pipeline),
            "PipelineState",
            pipeline_iid,
            &device->base,
            true
        );

    if (pipeline == NULL)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    pipeline->stream_size = desc->size;
    ((struct ui_stream_pipeline *)pipeline)->shader_id=ui_identify_stream(desc->stream,desc->size);
    shader_dump_stream(pipeline, __builtin_return_address(0), desc->stream, desc->size);

    *out = pipeline;

    log_info(
        "CreatePipelineStateX: caller=%p "
        "stream=%p size=0x%zx (discovery only)",
        __builtin_return_address(0),
        desc->stream,
        desc->size
    );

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
    struct xbox_compute_pipeline_state *pipeline =
        (struct xbox_compute_pipeline_state *)object;

    if (pipeline->root_signature)
        com_release(&pipeline->root_signature->base);
}

static int32_t PE_MS_ABI device_deserialize_compute_pipeline_state_x(
    struct xbox_device *device,
    const struct compute_pipeline_desc_x *desc,
    const uint8_t *iid,
    void **out)
{
    static const uint8_t expected_iid[16] = {
        0xf3, 0x30, 0x5a, 0x76,
        0x24, 0xf6, 0x6f, 0x4c,
        0xa8, 0x28, 0xac, 0xe9,
        0x48, 0x62, 0x24, 0x45,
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

    struct xbox_compute_pipeline_state *pipeline =
        (struct xbox_compute_pipeline_state *)
        com_create(
            size,
            "ComputePipelineStateX",
            expected_iid,
            &device->base,
            true
        );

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
                shader_dump_blob(meta, dir, label, pipeline->parts[i].data, pipeline->parts[i].size);
            }
            fclose(meta);
        }
    }

    log_info(
        "D3D12Device::DeserializeComputePipelineStateX: "
        "caller=%p object=%p root=%p "
        "kind0=%zu kind1=%zu kind6=%zu kind7=%zu "
        "(discovery only)",
        __builtin_return_address(0),
        (void *)pipeline,
        (void *)pipeline->root_signature,
        pipeline->parts[0].size,
        pipeline->parts[1].size,
        pipeline->parts[2].size,
        pipeline->parts[3].size
    );

    com_log_created(&pipeline->pipeline.base);

    *out = pipeline;

    return S_OK;
}

static void derived_pipeline_destroy(struct com_object *object)
{
    struct xbox_derived_pipeline_state *pipeline =
        (struct xbox_derived_pipeline_state *)object;

    if (pipeline->original)
        com_release(&pipeline->original->base);
}

static int32_t PE_MS_ABI device_create_derived_pipeline_state_x(
    struct xbox_device *device,
    struct xbox_pipeline_state *original,
    uint32_t count,
    const struct derived_pipeline_record *records,
    const uint8_t *iid,
    void **out)
{
    static const uint8_t expected_iid[16] = {
        0xf3, 0x30, 0x5a, 0x76,
        0x24, 0xf6, 0x6f, 0x4c,
        0xa8, 0x28, 0xac, 0xe9,
        0x48, 0x62, 0x24, 0x45,
    };

    if (!out)
        PATCH_RETURN_ERROR(E_POINTER);

    *out = NULL;

    if (!original || (count && !records))
        PATCH_RETURN_ERROR(E_INVALIDARG);

    if (!iid || !iid_equal(iid, expected_iid))
        PATCH_RETURN_WARN(E_NOINTERFACE);

    size_t records_size;

    if (__builtin_mul_overflow(
            (size_t)count,
            sizeof(*records),
            &records_size))
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    size_t size;

    if (__builtin_add_overflow(
            sizeof(struct xbox_derived_pipeline_state),
            records_size,
            &size))
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    struct xbox_derived_pipeline_state *pipeline =
        (struct xbox_derived_pipeline_state *)com_create(
            size,
            "DerivedPipelineStateX",
            expected_iid,
            &device->base,
            true
        );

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
            fprintf(meta, "original=%p\nrecord_count=%u\nrecord_stride=%zu\n", (void *)original, count, sizeof(*records));
            shader_dump_blob(meta, dir, "records", pipeline->records, records_size);
            for (uint32_t i = 0; i < count; ++i)
                fprintf(meta, "record[%u].type=%u\n", i, pipeline->records[i].type);
            fclose(meta);
        }
    }

    log_info(
        "D3D12Device::CreateDerivedPipelineStateX: "
        "caller=%p object=%p original=%p "
        "records=%u bytes=%zu (discovery only)",
        __builtin_return_address(0),
        (void *)pipeline,
        (void *)original,
        count,
        records_size
    );

    for (uint32_t i = 0; i < count; ++i) {
        log_info(
            "Derived pipeline record[%u]: type=%u",
            i,
            pipeline->records[i].type
        );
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

/* A bounded, one-shot data capture for each observed startup UI PSO.
 * No environment flag and no change to guest resources or normal rendering.
 * Text hex records preserve exact bytes for offline shader/descriptor decoding. */
static pthread_mutex_t ui_snapshot_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *ui_snapshot_file;
static bool ui_snapshot_open_attempted;
static struct { const void *pipeline; uint32_t kind; } ui_snapshot_seen[16];
static size_t ui_snapshot_count;

static void ui_snapshot_bytes(FILE *f, const char *name, const void *data, size_t n)
{
    if (!data || n > 2u * 1024u * 1024u) return;
    const uint8_t *p = data;
    fprintf(f, "%s bytes=%zu\n", name, n);
    for (size_t i = 0; i < n; ++i) {
        fprintf(f, "%02x", (unsigned)p[i]);
        if ((i & 31u) == 31u || i + 1 == n) fputc('\n', f);
    }
}

static void ui_snapshot_memory(FILE *f, const char *name, uint64_t addr, size_t n)
{
    if (!addr || !n || n > 65536u) return;
    uint8_t *p = malloc(n);
    if (!p) return;
    if (page_mapping_read(p, addr, n)) ui_snapshot_bytes(f, name, p, n);
    else fprintf(f, "%s unreadable address=%#llx bytes=%zu\n", name,
                 (unsigned long long)addr, n);
    free(p);
}

static const struct xbox_graphics_pipeline_state *ui_cpu_original_graphics(const void *p);

static void ui_snapshot_draw(const struct xbox_command_list *list,
    uint32_t kind, uint32_t count, uint32_t first,
    const void *indices, size_t index_bytes,
    const void *vertices, size_t vertex_bytes)
{
    if (!list->pipeline_state) return;
    const struct xbox_graphics_pipeline_state *p=ui_cpu_original_graphics(list->pipeline_state);
    if (!p) return;
    pthread_mutex_lock(&ui_snapshot_lock);
    for (size_t i = 0; i < ui_snapshot_count; ++i)
        if (ui_snapshot_seen[i].pipeline == list->pipeline_state &&
            ui_snapshot_seen[i].kind == kind) goto out;
    if (ui_snapshot_count == sizeof(ui_snapshot_seen)/sizeof(ui_snapshot_seen[0])) goto out;
    if (!ui_snapshot_open_attempted) {
        ui_snapshot_open_attempted = true;
        char path[] = "/tmp/loader-ui-data-XXXXXX";
        int fd = mkstemp(path);
        if (fd >= 0) {
            ui_snapshot_file = fdopen(fd, "w");
            if (!ui_snapshot_file) { close(fd); unlink(path); }
            else log_info("UI data snapshot: %s", path);
        }
    }
    FILE *f = ui_snapshot_file;
    if (!f) goto out;
    ui_snapshot_seen[ui_snapshot_count].pipeline = list->pipeline_state;
    ui_snapshot_seen[ui_snapshot_count++].kind = kind;
    const struct discovery_graphics_state *g = &list->graphics;
    fprintf(f, "\nDRAW kind=%u count=%u first=%u topology=%u pso=%p\n", kind,
            count, first, list->primitive_topology, list->pipeline_state);
    for (unsigned i = 0; i < 6; ++i) {
        char label[32]; snprintf(label, sizeof(label), "pso_part_%u", i);
        ui_snapshot_bytes(f, label, p->parts[i].data, p->parts[i].size);
    }
    if (list->graphics_root_signature)
        ui_snapshot_bytes(f, "root_signature", list->graphics_root_signature->bytes,
                          list->graphics_root_signature->size);
    for (unsigned i = 0; i < DISCOVERY_ROOT_SLOTS; ++i) {
        const struct discovery_root_binding *b = &g->graphics[i];
        if (b->kind == DISCOVERY_ROOT_NONE) continue;
        fprintf(f, "binding=%u kind=%u address=%#llx mask=%#llx\n", i,
                (unsigned)b->kind, (unsigned long long)b->address,
                (unsigned long long)b->constant_mask);
        char label[32]; snprintf(label, sizeof(label), "binding_%u", i);
        if (b->kind == DISCOVERY_ROOT_CONSTANTS)
            ui_snapshot_bytes(f, label, b->constants, sizeof(b->constants));
        else if (b->kind == DISCOVERY_ROOT_TABLE || b->kind == DISCOVERY_ROOT_SRV ||
                 b->kind == DISCOVERY_ROOT_CBV)
            ui_snapshot_memory(f, label, b->address,
                kind && i == 0 && b->kind == DISCOVERY_ROOT_TABLE ? 32u+24u*64u : 128u);
    }
    const struct discovery_buffer_view *vb = &g->vertex_buffers[0];
    fprintf(f, "vb_address=%#llx vb_size=%u stride=%u\n",
            (unsigned long long)vb->address, vb->size, vb->stride_or_format);
    if (kind) {
        ui_snapshot_bytes(f, "indices_u16", indices, index_bytes);
        ui_snapshot_bytes(f, "vertices", vertices, vertex_bytes);
    } else if (vb->stride_or_format && vb->stride_or_format <= 256u &&
               first <= vb->size/vb->stride_or_format &&
               count <= vb->size/vb->stride_or_format-first &&
               vb->address <= UINT64_MAX-(uint64_t)first*vb->stride_or_format) {
        ui_snapshot_memory(f, "vertices", vb->address+(uint64_t)first*vb->stride_or_format,
                           (size_t)count*vb->stride_or_format);
    }
    fputs("END_DRAW\n", f);
    fflush(f);
out:
    pthread_mutex_unlock(&ui_snapshot_lock);
}

/* Resolve only the known host object types, never infer the type from size. */
static const struct xbox_graphics_pipeline_state *ui_cpu_original_graphics(const void *p)
{
    for (unsigned depth = 0; p && depth < 16; ++depth) {
        const struct com_object *object = p;
        if (!object->name) return NULL;
        if (!strcmp(object->name, "GraphicsPipelineStateX")) return p;
        if (strcmp(object->name, "DerivedPipelineStateX")) return NULL;
        p = ((const struct xbox_derived_pipeline_state *)p)->original;
    }
    return NULL;
}

/* Native shader pair identified from the uploaded menu parts, not stride.
 * Hashes cover the complete serialized code parts, including headers. */
static enum ui_cpu_shader_id ui_cpu_classify(const struct xbox_graphics_pipeline_state *g)
{
    static const struct { size_t ps_size,vs_size; uint64_t ps,vs; enum ui_cpu_shader_id id; } known[]={
        {448,576,UINT64_C(0x78eb8869f264a785),UINT64_C(0x8967f662b14bdce6),UI_CPU_VECTOR_BATCHED},
        {384,512,UINT64_C(0xf39fabe063eda276),UINT64_C(0xefc741a5af6c9890),UI_CPU_VECTOR_SINGLE},
        {448,512,UINT64_C(0x0d1bb629e156a4bb),UINT64_C(0xedaaf18eb8b83453),UI_CPU_TEXTURE_RGBA},
        {384,448,UINT64_C(0x15c19444076e51b4),UINT64_C(0x2a0edfe6a665e123),UI_CPU_TEXTURE_ALPHA},
        {576,512,UINT64_C(0x1af9eb83c25b6107),UINT64_C(0xb22a616bd1de62a9),UI_CPU_TEXTURE_DITHER},
        {384,320,UINT64_C(0xc4ec50ad3da88a5a),UINT64_C(0x66479e9f045dd1aa),UI_CPU_TINT},
        {448,512,UINT64_C(0xf961cb1ad25eb42f),UINT64_C(0x1493f104502f79e8),UI_CPU_TEXTURE_MODULATE},
        {576,512,UINT64_C(0xa88b2180f4358252),UINT64_C(0x2c35f740d0911d14),UI_CPU_TEXTURE_SRGB},
        {576,576,UINT64_C(0xa2f907d81dd1ab7c),UINT64_C(0x88bc8ab5a612f077),UI_CPU_BINK},
    };
    if(!g || !g->parts[2].data || !g->parts[4].data) return UI_CPU_UNKNOWN;
    for(size_t i=0;i<sizeof(known)/sizeof(*known);++i) if(g->parts[2].size==known[i].ps_size && g->parts[4].size==known[i].vs_size && shader_blob_hash(g->parts[2].data,g->parts[2].size)==known[i].ps && shader_blob_hash(g->parts[4].data,g->parts[4].size)==known[i].vs) return known[i].id;
    return UI_CPU_UNKNOWN;
}
static enum ui_cpu_shader_id ui_cpu_identify(const void *p)
{
    for(unsigned depth=0;p&&depth<16;++depth) {
        const struct com_object *o=p;if(!o->name)return UI_CPU_UNKNOWN;
        if(!strcmp(o->name,"PipelineState"))return ((const struct ui_stream_pipeline *)p)->shader_id;
        if(!strcmp(o->name,"GraphicsPipelineStateX"))return ((const struct xbox_graphics_pipeline_state *)p)->shader_id;
        if(strcmp(o->name,"DerivedPipelineStateX"))break;
        p=((const struct xbox_derived_pipeline_state *)p)->original;
    }
    return UI_CPU_UNKNOWN;
}

/* Known GFX10 CB_BLEND0_CONTROL patterns from captured PSOs. Derived
 * overrides are not decoded yet; retain the original register as fallback. */
static uint8_t ui_pipeline_blend(const void *p)
{
    const struct xbox_graphics_pipeline_state *g=ui_cpu_original_graphics(p);
    uint32_t reg=0;if(!g||g->parts[0].size<0xd4)return 0;
    memcpy(&reg,(const uint8_t *)g->parts[0].data+0xd0,4);
    switch(reg){case 0xe5010501u:return 1;case 0xe5040504u:return 3;default:return 0;}
}

/* VS_Clear uses two packed stream headers: low nibble component count,
 * bits [8:??] byte offset /4, bits [5:8] stride in dwords (native ISA).
 * PS_Clear exports flat float4, so capture triangle positions and color. */
static void ui_debug_capture_stream(struct xbox_command_list *list,uint32_t count,uint32_t instances,uint32_t first,uint32_t first_instance)
{
    enum ui_cpu_shader_id id=ui_cpu_identify(list->pipeline_state);
    if(list->closed||instances!=1||first_instance||first)return;
    if(id==UI_CPU_STREAM_CLEAR&&count!=3)return;
    if(id==UI_CPU_STREAM_CALIBRATION&&count!=3&&count!=4)return;
    if(id==UI_CPU_STREAM_CLEAR||id==UI_CPU_STREAM_CALIBRATION){
        static atomic_uint seen;const char *debug=getenv("LOADER_UI_SHADER_DEBUG");unsigned bit=1u<<(unsigned)id;
        if(debug&&!strcmp(debug,"1")&&!(atomic_fetch_or_explicit(&seen,bit,memory_order_relaxed)&bit))
            fprintf(stderr,"UI shader stream id=%u topology=%u stride=%u root0_kind=%u\n",id,list->primitive_topology,list->graphics.vertex_buffers[0].stride_or_format,list->graphics.graphics[0].kind);
    }
    const struct discovery_root_binding *root=&list->graphics.graphics[0];
    if(id==UI_CPU_STREAM_CLEAR&&root->kind==DISCOVERY_ROOT_SRV&&root->address&&list->primitive_topology==4){
        uint32_t header[4];if(!page_mapping_read(header,root->address,sizeof(header))||(header[0]&15)!=3||(header[3]&15)!=4)return;
        unsigned ps=(header[0]>>3)&60,cs=(header[3]>>3)&60,po=(header[0]>>7)&0x1fffffc,co=(header[3]>>7)&0x1fffffc;
        if(ps<12||cs<16||po>65536||co>65536)return;
        struct ui_debug_vertex v[3]={0};float rgba[4];
        if(!page_mapping_read(rgba,root->address+co,16))return;
        for(unsigned c=0;c<4;++c)if(!isfinite(rgba[c]))return;
        for(unsigned k=0;k<3;++k){float pos[3];if(!page_mapping_read(pos,root->address+po+k*ps,12)||!isfinite(pos[0])||!isfinite(pos[1])||fabsf(pos[0])>16||fabsf(pos[1])>16)return;
            v[k]=(struct ui_debug_vertex){.x=(pos[0]+1)*.5f,.y=(1-pos[1])*.5f,.r=rgba[0],.g=rgba[1],.b=rgba[2],.a=rgba[3],.mode=UI_DEBUG_CLEAR,.coverage=1,.opacity=1};}
        if(ui_debug_reserve(&list->ui_recorded,3)){memcpy(list->ui_recorded.vertices+list->ui_recorded.count,v,sizeof(v));list->ui_recorded.count+=3;}
        return;
    }
    /* PS_BlitCalibration is a nonlinear two-alpha-texture operation.
     * VS_Blit is a wrapped shader with an external fetch routine; only use
     * the verified 24-byte position/color/UV layout for this preview. */
    if(id!=UI_CPU_STREAM_CALIBRATION||root->kind!=DISCOVERY_ROOT_TABLE||!root->address||!((list->primitive_topology==17&&count==3)||(list->primitive_topology==5&&count==4)))return;
    const struct discovery_buffer_view *vb=&list->graphics.vertex_buffers[0];
    struct yuv_guest_vertex in[4];uint32_t table[16];float cb[4];
    struct xbox_device *device=(struct xbox_device *)list->base.parent;
    if(vb->stride_or_format!=24||vb->size<count*sizeof(*in)||!page_mapping_read(in,vb->address,count*sizeof(*in))||!page_mapping_read(table,root->address,sizeof(table)))return;
    /* Read the exact CB float4 at +0x30 (not the first vector). */
    uint32_t desc[4];if(!page_mapping_read(desc,root->address+64,sizeof(desc)))return;
    pthread_mutex_lock(&page_mapping_lock);bool ok=yuv_debug_cb_read(device,desc,0x30,cb,sizeof(cb));pthread_mutex_unlock(&page_mapping_lock);
    if(!ok||!isfinite(cb[0])||!isfinite(cb[1])||!isfinite(cb[2])||!isfinite(cb[3])||cb[2]<=0||cb[3]<=0)return;
    struct ui_debug_image *a=ui_capture_image(device,table),*b=ui_capture_image(device,table+8);
    if(!a||!b||!a->width||!b->width){
        static atomic_bool reported;const char *dbg=getenv("LOADER_UI_SHADER_DEBUG");
        if(dbg&&!strcmp(dbg,"1")&&!atomic_exchange(&reported,true)){fprintf(stderr,"UI shader calibration image descriptors:");for(unsigned j=0;j<16;++j)fprintf(stderr," %08x",table[j]);fputc('\n',stderr);}
        ui_debug_image_release(a);ui_debug_image_release(b);return;}
    struct ui_debug_vertex v[4]={0};
    for(unsigned k=0;k<count;++k){if(!isfinite(in[k].x)||!isfinite(in[k].y)||!isfinite(in[k].u)||!isfinite(in[k].v)||fabsf(in[k].x)>16||fabsf(in[k].y)>16){ui_debug_image_release(a);ui_debug_image_release(b);return;}
        v[k]=(struct ui_debug_vertex){.x=(in[k].x+1)*.5f,.y=(1-in[k].y)*.5f,.u=in[k].u,.v=in[k].v,.mode=UI_DEBUG_CALIBRATION,.coverage=1,.opacity=1,.image=a,.image2=b};memcpy(v[k].add,cb,sizeof(cb));}
    if(count==3){v[3]=v[1];v[3].x=v[0].x+v[2].x-v[1].x;v[3].y=v[0].y+v[2].y-v[1].y;v[3].u=v[0].u+v[2].u-v[1].u;v[3].v=v[0].v+v[2].v-v[1].v;}
    size_t bytes=ui_share_snapshot(&list->ui_recorded,&a)+ui_share_snapshot(&list->ui_recorded,&b);
    for(unsigned k=0;k<4;++k){v[k].image=a;v[k].image2=b;}
    if(bytes>UI_DEBUG_MAX_FRAME_VIDEO_BYTES-list->ui_recorded.image_bytes||!ui_debug_reserve(&list->ui_recorded,6)){ui_debug_image_release(a);ui_debug_image_release(b);return;}
    const unsigned ids[6]={0,1,2,0,2,3},strip[6]={0,1,2,2,1,3};for(unsigned k=0;k<6;++k){struct ui_debug_vertex q=v[(count==4?strip:ids)[k]];q.image_owner=k==0;list->ui_recorded.vertices[list->ui_recorded.count++]=q;}list->ui_recorded.image_bytes+=bytes;
}

/* Experimental reference shader: VS passes clip-space XYZ + RGBA8;
 * PS multiplies interpolated RGBA by float4 at CB + 0x20. The product
 * can be moved to the vertices for a uniform tint. The existing preview
 * still flattens render targets and assumes straight-alpha blending, so
 * this path is opt-in until the original blend/target state is decoded. */
static void ui_debug_capture_tint(struct xbox_command_list *list, uint32_t count,
                                  uint32_t instances, uint32_t first, uint32_t first_instance)
{
    const char *enabled = getenv("LOADER_UI_TINT_PREVIEW");
    if ((enabled && !strcmp(enabled, "0")) || list->closed || count != 3 ||
        instances != 1 || first_instance || list->primitive_topology != 17 ||
        ui_cpu_identify(list->pipeline_state) != UI_CPU_TINT) return;
    const struct discovery_buffer_view *vb = &list->graphics.vertex_buffers[0];
    const struct discovery_root_binding *root = &list->graphics.graphics[0];
    struct { float x,y,z; uint32_t color; float u,v; } in[3];
    if (vb->stride_or_format != 24 || (uint64_t)first+3 > vb->size/24 ||
        vb->address > UINT64_MAX-(uint64_t)first*24 ||
        root->kind != DISCOVERY_ROOT_TABLE || !root->address ||
        !page_mapping_read(in, vb->address+(uint64_t)first*24, sizeof(in))) return;
    uint64_t descriptor;
    float tint[4];
    if (!page_mapping_read(&descriptor, root->address, sizeof(descriptor))) return;
    uint64_t cb = descriptor & UINT64_C(0xffffffffffff);
    if (!cb || !page_mapping_read(tint, cb+0x20, sizeof(tint))) return;
    for (unsigned c=0; c<4; ++c) if (!isfinite(tint[c])) return;
    /* Only the observed axis-aligned three-corner rectangle; do not guess
     * arbitrary Xbox topology-17 interpolation or clip-space semantics. */
    if (in[0].x != in[1].x || in[1].y != in[2].y ||
        in[0].x == in[2].x || in[0].y == in[1].y ||
        in[0].z != in[1].z || in[1].z != in[2].z ||
        in[0].color != in[1].color || in[1].color != in[2].color) return;
    for (unsigned i=0; i<3; ++i)
        if (!isfinite(in[i].x) || !isfinite(in[i].y) || !isfinite(in[i].z) ||
            fabsf(in[i].x)>1.0f || fabsf(in[i].y)>1.0f) return;
    if (!ui_debug_reserve(&list->ui_recorded, 6)) return;
    float rgba[4];
    for (unsigned c=0;c<4;++c)
        rgba[c] = ui_shader_saturate(((in[0].color>>(8*c))&255u)/255.0f*tint[c]);
    struct ui_debug_vertex v[4];
    for (unsigned i=0;i<4;++i) {
        float x=i==3?in[2].x:in[i].x, y=i==3?in[0].y:in[i].y;
        v[i]=(struct ui_debug_vertex){.x=(x+1)*0.5f,.y=(1-y)*0.5f,
            .r=rgba[0],.g=rgba[1],.b=rgba[2],.a=rgba[3]};
    }
    static const unsigned ids[6]={0,1,2,0,2,3};
    for (unsigned i=0;i<6;++i)
        list->ui_recorded.vertices[list->ui_recorded.count++]=v[ids[i]];
}

/* The two 24-byte texture blits share the same matrix/UV VS. A final
 * blit often samples a guest render target that our preview never writes.
 * Keep explicit opt-in for testing only CPU-backed texture inputs. */
static void ui_debug_capture_blit(struct xbox_command_list *list,uint32_t count,
    uint32_t instances,uint32_t first,uint32_t first_instance)
{
    const char *enabled=getenv("LOADER_UI_TEXTURE_BLIT_PREVIEW");
    if(enabled&&!strcmp(enabled,"0"))return;
    enum ui_cpu_shader_id id=ui_cpu_identify(list->pipeline_state);
    if(id!=UI_CPU_TEXTURE_MODULATE&&id!=UI_CPU_TEXTURE_SRGB)return;
    const struct discovery_buffer_view *vb=&list->graphics.vertex_buffers[0];
    const struct discovery_root_binding *root=&list->graphics.graphics[0];
    unsigned top=list->primitive_topology;
    if(list->closed||instances!=1||first_instance||!((top==17&&count==3)||(top==5&&count==4)||(top==4&&count==3))||vb->stride_or_format!=24||(uint64_t)first+count>vb->size/24||vb->address>UINT64_MAX-(uint64_t)first*24||root->kind!=DISCOVERY_ROOT_TABLE||!root->address)return;
    struct xbox_device *device=(struct xbox_device *)list->base.parent;
    uint32_t table[20]; float object[16],view[16]; struct yuv_guest_vertex in[4];
    if(!page_mapping_read(table,root->address,sizeof(table))||!page_mapping_read(in,vb->address+(uint64_t)first*24,count*sizeof(*in)))return;
    pthread_mutex_lock(&page_mapping_lock);
    bool ok=yuv_debug_cb_read(device,table+16,0x160,view,sizeof(view));
    if(ok && !(table[0]|table[1]|table[2]|table[3])) { memset(object,0,sizeof(object));for(unsigned k=0;k<4;++k)object[k*5]=1; }
    else if(ok)ok=yuv_debug_cb_read(device,table,0,object,sizeof(object));
    pthread_mutex_unlock(&page_mapping_lock);
    if(!ok)return;
    for(unsigned i=0;i<16;++i)if(!isfinite(object[i])||!isfinite(view[i]))return;
    struct ui_debug_vertex v[4]={0}; float cw=0;
    for(unsigned i=0;i<count;++i) {
        float p[3],clip[4];
        for(unsigned j=0;j<3;++j)p[j]=in[i].x*object[j]+in[i].y*object[4+j]+in[i].z*object[8+j]+object[12+j];
        for(unsigned j=0;j<4;++j)clip[j]=p[0]*view[j]+p[1]*view[4+j]+p[2]*view[8+j]+view[12+j];
        if(!isfinite(clip[3])||clip[3]<=1e-6f||(i&&fabsf(clip[3]-cw)>1e-5f*fabsf(cw)))return;
        cw=clip[3];
        v[i]=(struct ui_debug_vertex){.x=(1+clip[0]/cw)*.5f,.y=(1-clip[1]/cw)*.5f,.u=in[i].u,.v=in[i].v,
            .r=(in[i].color&255)/255.f,.g=((in[i].color>>8)&255)/255.f,.b=((in[i].color>>16)&255)/255.f,.a=(in[i].color>>24)/255.f,
            .coverage=1,.opacity=1,.mode=id==UI_CPU_TEXTURE_SRGB?UI_DEBUG_SHADER_SRGB:UI_DEBUG_SHADER_MODULATE};
        if(!isfinite(v[i].x)||!isfinite(v[i].y)||!isfinite(v[i].u)||!isfinite(v[i].v)||fabsf(v[i].x)>16||fabsf(v[i].y)>16)return;
    }
    if(top==17) {
        /* Observed 3-corner rectangle: complete the affine fourth vertex. */
        v[3]=v[1];v[3].x=v[0].x+v[2].x-v[1].x;v[3].y=v[0].y+v[2].y-v[1].y;
        v[3].u=v[0].u+v[2].u-v[1].u;v[3].v=v[0].v+v[2].v-v[1].v;
        v[3].r=v[0].r+v[2].r-v[1].r;v[3].g=v[0].g+v[2].g-v[1].g;v[3].b=v[0].b+v[2].b-v[1].b;v[3].a=v[0].a+v[2].a-v[1].a;
    }
    unsigned n=top==4?3:6;
    struct ui_debug_image *im=ui_capture_image(device,table+8);if(!im)return;
    size_t bytes=ui_share_snapshot(&list->ui_recorded,&im);
    if(bytes>UI_DEBUG_MAX_FRAME_VIDEO_BYTES-list->ui_recorded.image_bytes||!ui_debug_reserve(&list->ui_recorded,n)){ui_debug_image_release(im);return;}
    static const unsigned rect[6]={0,1,2,0,2,3},strip[6]={0,1,2,2,1,3};
    for(unsigned i=0;i<n;++i){struct ui_debug_vertex q=v[(top==5?strip:rect)[i]];q.image=im;q.image_owner=i==0;list->ui_recorded.vertices[list->ui_recorded.count++]=q;}
    list->ui_recorded.image_bytes+=bytes;
}

static bool yuv_debug_pipeline_supported(const void *p)
{
    if (!p) return false;
    const struct com_object *object=p;
    if (!object->name || strcmp(object->name,"GraphicsPipelineStateX")) return false;
    const struct xbox_graphics_pipeline_state *pipeline=p;
    const size_t expected[6]={388,188,576,400,576,240};
    static const uint8_t ps[]={0xde,0x0f,0x80,0xd5,0x68,0x77,0xfe,0x03,0x50,0x3d,0x32,0xee,0xf4,0xc7,0x80,0xd5,0x53,0x73,0xff,0x03,0x26,0xca,0x3b,0x3a};
    static const uint8_t vs[]={0xf6,0xf5,0x80,0xd5,0x96,0x87,0xfe,0x03,0xed,0x93,0x29,0x44,0x1a,0xdc,0x80,0xd5,0x8c,0xeb,0xff,0x03,0x56,0x5b,0xd4,0xb9};
    for (unsigned i=0;i<6;++i) if (pipeline->parts[i].size!=expected[i]) return false;
    return pipeline->parts[2].data && pipeline->parts[4].data &&
        !memcmp(pipeline->parts[2].data,ps,sizeof(ps)) && !memcmp(pipeline->parts[4].data,vs,sizeof(vs));
}

static void graphics_pipeline_destroy(struct com_object *object)
{
    struct xbox_graphics_pipeline_state *pipeline =
        (struct xbox_graphics_pipeline_state *)object;

    if (pipeline->root_signature)
        com_release(&pipeline->root_signature->base);
}

static int32_t PE_MS_ABI device_deserialize_graphics_pipeline_state_x(
    struct xbox_device *device,
    const struct graphics_pipeline_desc_x *desc,
    const uint8_t *iid,
    void **out)
{
    static const uint8_t expected_iid[16] = {
        0xf3, 0x30, 0x5a, 0x76,
        0x24, 0xf6, 0x6f, 0x4c,
        0xa8, 0x28, 0xac, 0xe9,
        0x48, 0x62, 0x24, 0x45,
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
        (struct xbox_graphics_pipeline_state *)
        com_create(
            size,
            "GraphicsPipelineStateX",
            expected_iid,
            &device->base,
            true
        );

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
                shader_dump_blob(meta, dir, label, pipeline->parts[i].data, pipeline->parts[i].size);
            }
            fclose(meta);
        }
    }

    pipeline->shader_id=ui_cpu_classify(pipeline);

    log_info(
        "D3D12Device::DeserializeGraphicsPipelineStateX: "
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
        pipeline->parts[5].size
    );

    com_log_created(&pipeline->pipeline.base);

    *out = pipeline;

    return S_OK;
}

/* Device ABI coverage: XCL console_slots(Device), independently implemented
 * for the CPU-only discovery backend. Known HRESULT methods fail explicitly
 * rather than letting the generic permissive stub report false success. */
static int32_t PE_MS_ABI device_get_frame_statistics_x(
    struct xbox_device *device, uint64_t token, uint32_t type,
    uint32_t *count, void *statistics)
{
    log_dbg("GetFrameStatisticsX: device=%p token=%llu type=%#x (no actual flip)",
            (void *)device, (unsigned long long)token, type);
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
    if (!device->page_pool.page_count ||
        (handle != 0 && handle != (uintptr_t)&device->page_pool))
        PATCH_RETURN_ERROR(E_INVALIDARG);
    device->page_pool = (struct xbox_page_pool){0};
    log_info("UnregisterPagePoolX: handle=%#llx", (unsigned long long)handle);
    return S_OK;
}

static int32_t PE_MS_ABI device_create_command_list_pc(
    struct xbox_device *device, uint32_t node, uint32_t type,
    struct xbox_command_allocator *allocator, void *pipeline,
    const uint8_t *iid, void **out)
{
    struct d3d12_command_list_desc_x desc = {.type = type, .reserved = {0, node, 0}};
    if (node > 1 || type == 0x10) {
        if (out) *out = NULL;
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
    const void *desc, uintptr_t destination)
{
    (void)device;
    struct software_cbv cbv = {0};
    if (desc) {
        memcpy(&cbv.address, desc, 8);
        memcpy(&cbv.size, (const uint8_t *)desc + 8, 4);
    }
    if (destination) memcpy((void *)destination, &cbv, sizeof(cbv));
    log_dbg("CreateConstantBufferView: va=%#llx size=%u dst=%p (software descriptor)",
            (unsigned long long)cbv.address, cbv.size, (void *)destination);
}

static void PE_MS_ABI device_create_sampler_pc(struct xbox_device *device,
    const void *desc, uintptr_t destination)
{
    (void)device;
    /* Standard sampler has a different layout from #61; do not read it as X. */
    if (destination && desc) memset((void *)destination, 0, 16);
    log_dbg("CreateSampler: desc=%p dst=%p (placeholder)", desc, (void *)destination);
}

static void PE_MS_ABI device_create_raw_uav_x(struct xbox_device *device,
    const void *resource_desc, const void *view_desc, uint64_t destination)
{
    (void)device;
    uint64_t address = 0, counter = 0;
    if (view_desc) {
        memcpy(&address, (const uint8_t *)view_desc + 0x28, 8);
        memcpy(&counter, (const uint8_t *)view_desc + 0x30, 8);
    }
    if (destination) memset((void *)(uintptr_t)destination, 0, 32);
    log_dbg("CreateRawUAVX: resource=%p view=%p va=%#llx counter=%#llx dst=%#llx (placeholder)",
            resource_desc, view_desc, (unsigned long long)address,
            (unsigned long long)counter, (unsigned long long)destination);
}

static void PE_MS_ABI device_copy_descriptors(struct xbox_device *device,
    uint32_t nd, const uintptr_t *dsts, const uint32_t *dsizes,
    uint32_t ns, const uintptr_t *srcs, const uint32_t *ssizes, uint32_t type)
{
    uint32_t stride = descriptor_increment_size(type);
    if (!stride || (nd && !dsts) || (ns && !srcs)) return;
    uint64_t dn = 0, sn = 0;
    for (uint32_t i = 0; i < nd; ++i) dn += dsizes ? dsizes[i] : 1;
    for (uint32_t i = 0; i < ns; ++i) sn += ssizes ? ssizes[i] : 1;
    if (dn != sn || dn > SIZE_MAX / stride) {
        log_warn("CopyDescriptors: unequal or oversized ranges"); return;
    }
    uint32_t d = 0, t = 0, di = 0, si = 0;
    while (d < nd && t < ns) {
        uint32_t dc = dsizes ? dsizes[d] : 1, sc = ssizes ? ssizes[t] : 1;
        if (di == dc) { ++d; di = 0; continue; }
        if (si == sc) { ++t; si = 0; continue; }
        uint32_t n = dc-di < sc-si ? dc-di : sc-si;
        uint64_t doff = (uint64_t)di * stride, soff = (uint64_t)si * stride;
        uint64_t bytes = (uint64_t)n * stride;
        if (!dsts[d] || !srcs[t] || doff > UINTPTR_MAX-dsts[d] ||
            soff > UINTPTR_MAX-srcs[t] || bytes > UINTPTR_MAX-dsts[d]-doff ||
            bytes > UINTPTR_MAX-srcs[t]-soff) {
            log_err("CopyDescriptors: invalid address range"); return;
        }
        device_copy_descriptors_simple(device,n,dsts[d]+doff,srcs[t]+soff,type);
        di += n; si += n;
    }
}

/* PSO creation is discovery-only, just like the existing stream PSO path.
 * No caller descriptor pointers survive the call. */
static int32_t create_discovery_pso(struct xbox_device *device, const void *desc,
    const uint8_t *iid, void **out, const char *name)
{
    static const uint8_t pipeline_iid[16] = {
        0xf3,0x30,0x5a,0x76,0x24,0xf6,0x6f,0x4c,0xa8,0x28,0xac,0xe9,0x48,0x62,0x24,0x45
    };
    if (!out) PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!desc || !iid) PATCH_RETURN_ERROR(E_POINTER);
    if (!iid_equal(iid,pipeline_iid)) PATCH_RETURN_WARN(E_NOINTERFACE);
    struct xbox_pipeline_state *p = (struct xbox_pipeline_state *)
        com_create(sizeof(*p), name, pipeline_iid, &device->base, true);
    if (!p) PATCH_RETURN_ERROR(E_OUTOFMEMORY);
    *out = p;
    com_log_created(&p->base);
    log_info("%s: desc=%p (placeholder PSO, no shader compilation)", name, desc);
    return S_OK;
}
static int32_t PE_MS_ABI device_create_graphics_pso_pc(struct xbox_device *d,
    const void *desc, const uint8_t *iid, void **out)
{ return create_discovery_pso(d,desc,iid,out,"GraphicsPipelineState"); }
static int32_t PE_MS_ABI device_create_compute_pso_pc(struct xbox_device *d,
    const void *desc, const uint8_t *iid, void **out)
{ return create_discovery_pso(d,desc,iid,out,"ComputePipelineState"); }
static int32_t PE_MS_ABI device_create_graphics_pso_x(struct xbox_device *d,
    const void *desc, uint32_t count, const void *extensions, const uint8_t *iid, void **out)
{
    log_dbg("CreateGraphicsPipelineStateX: extensions=%u ptr=%p (ignored)",count,extensions);
    return device_create_graphics_pso_pc(d,desc,iid,out);
}
static int32_t PE_MS_ABI device_create_compute_pso_x(struct xbox_device *d,
    const void *desc, uintptr_t a, uintptr_t b, const uint8_t *iid, void **out)
{
    log_dbg("CreateComputePipelineStateX: extensions=%#llx/%#llx (ignored)",
            (unsigned long long)a,(unsigned long long)b);
    return device_create_compute_pso_pc(d,desc,iid,out);
}

static int32_t PE_MS_ABI device_create_placed_resource_pc(struct xbox_device *d,
    void *heap, uint64_t offset, const struct d3d12_resource_desc *desc,
    uint32_t state, const void *clear, const uint8_t *iid, void **out)
{
    (void)d; (void)desc; (void)state; (void)clear; (void)iid;
    if (!out) PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    log_err("CreatePlacedResource: heap=%p offset=%#llx (heap backing not implemented)",
             heap,(unsigned long long)offset);
    return E_NOTIMPL;
}

static int32_t PE_MS_ABI device_create_committed_resource_76(struct xbox_device *d,
    const struct d3d12_heap_properties *heap, uint32_t flags,
    const struct d3d12_resource_desc *desc, uint32_t state,
    const void *clear, const uint8_t *iid, void **out)
{
    (void)clear;
    if (!out) PATCH_RETURN_ERROR(E_POINTER);
    *out = NULL;
    if (!heap || !desc || !iid) PATCH_RETURN_ERROR(E_POINTER);
    if (!iid_equal(iid,resource_iid)) PATCH_RETURN_WARN(E_NOINTERFACE);
    if (heap->type < 1 || heap->type > 3) PATCH_RETURN_ERROR(E_NOTIMPL);
    log_dbg("CreateCommittedResourceX #76: heap=%u flags=%#x (CPU storage)",heap->type,flags);
    return create_committed_storage(d,desc,state,iid,out,false);
}

/* D3D12's linear copy footprint is not the Scarlett tiled allocation.
 * Support buffers and ordinary single-plane uncompressed/BC textures. */
struct software_footprint {
    uint64_t offset;
    uint32_t format, width, height, depth, row_pitch;
};
_Static_assert(sizeof(struct software_footprint) == 32, "placed footprint ABI");
static void PE_MS_ABI device_get_copyable_footprints(struct xbox_device *d,
    const struct d3d12_resource_desc *desc, uint32_t first, uint32_t num,
    uint64_t base, struct software_footprint *layouts, uint32_t *rows,
    uint64_t *row_sizes, uint64_t *total)
{
    (void)d;
    if (total) *total = UINT64_MAX;
    if (!desc || !desc->width || desc->sample_count != 1) return;
    if (!num) { if(total) *total=0; return; }
    struct d3d12_format_block block = {1,1,1};
    if (desc->dimension != 1) {
        if (desc->dimension < 2 || desc->dimension > 4 || !desc->height ||
            !desc->depth_or_array_size || !desc->mip_levels ||
            !format_block_info(desc->format,&block)) return;
        /* Do not guess multi-plane/packed/depth format layouts. */
        if ((desc->format >= 19 && desc->format <= 22) ||
            (desc->format >= 39 && desc->format <= 47) || desc->format == 55 ||
            desc->format == 66 || desc->format == 68 || desc->format == 69 ||
            desc->format >= 100) return;
    }
    uint32_t mips = desc->dimension == 1 ? 1 : desc->mip_levels;
    uint32_t arrays = desc->dimension == 1 || desc->dimension == 4 ? 1 : desc->depth_or_array_size;
    if ((uint64_t)first+num > (uint64_t)mips*arrays) return;
    uint64_t cursor=base, initial=0;
    for (uint32_t i=0;i<num;++i) {
        uint32_t mip=(first+i)%mips;
        uint64_t w=desc->width, h=desc->dimension<=2?1:desc->height;
        uint64_t z=desc->dimension==4?desc->depth_or_array_size:1;
        for (uint32_t j=0;j<mip;++j) { if(w>1)w>>=1; if(h>1)h>>=1; if(z>1)z>>=1; }
        if (w>UINT32_MAX || h>UINT32_MAX || z>UINT32_MAX) return;
        uint64_t row=1+(w-1)/block.width, nrows=1+(h-1)/block.height;
        uint64_t pitch, offset, bytes, slice;
        if (!multiply_u64(&row,block.bytes) || !align_up_u64(row,256,&pitch) ||
            pitch>UINT32_MAX || !align_up_u64(cursor,512,&offset)) return;
        if (!i) initial=offset;
        slice=pitch; if(!multiply_u64(&slice,nrows)) return;
        bytes=slice; if(!multiply_u64(&bytes,z)) return;
        bytes-=pitch-row; cursor=offset; if(!add_u64(&cursor,bytes)) return;
        if(layouts) layouts[i]=(struct software_footprint){offset,desc->format,(uint32_t)w,(uint32_t)h,(uint32_t)z,(uint32_t)pitch};
        if(rows) rows[i]=(uint32_t)nrows;
        if(row_sizes) row_sizes[i]=row;
    }
    if(total) *total=cursor-initial;
}

static struct xbox_device *host_create_device(void)
{
    struct xbox_device *device = (struct xbox_device *)
        com_create(sizeof(*device), "Device", device_iid, NULL, false);
    if (device == NULL)
        return NULL;

    device->base.destroy = device_destroy_page_mappings;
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
    log_dbg(
        "D3D12ConfigureVirtualMemoryX: caller=%p configuration=%p",
        __builtin_return_address(0),
        configuration
    );

    return S_OK;
}

/*
 * Instrumented discovery device.
 *
 * Currently provides COM object identity, reference counting,
 * and identifiable sentinels for unimplemented virtual methods.
 *
 * No actual GPU device or rendering backend is created yet.
 */
static int32_t PE_MS_ABI D3D12XboxCreateDevice(
    void *adapter,
    const void *parameters,
    const uint8_t *iid,
    void **out)
{
    log_info(
        "D3D12XboxCreateDevice: caller=%p "
        "adapter=%p parameters=%p iid=%p out=%p",
        __builtin_return_address(0),
        adapter,
        (const void *)parameters,
        (const void *)iid,
        (void *)out
    );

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

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("d3d12_xs.dll", "D3D12ConfigureVirtualMemoryX", D3D12ConfigureVirtualMemoryX, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("d3d12_xs.dll", "D3D12XboxCreateDevice", D3D12XboxCreateDevice, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("d3d12_xs.dll", "D3D12SerializeVersionedRootSignature", serialize_versioned_root_signature, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
