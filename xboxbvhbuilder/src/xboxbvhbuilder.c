#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/uio.h>

#include <iat_patch.h>
#include <log.h>

/* Existing discovery constructor: caller allocates exactly 24 bytes. */
struct xbox_bvh_builder {
    uint8_t opaque[24];
};

static struct xbox_bvh_builder *PE_MS_ABI xbox_bvh_construct(struct xbox_bvh_builder *self, void *device, bool option)
{
    memset(self, 0, sizeof(*self));
    log_dbg("XboxBvhBuilder discovery constructor: object %p, device %p, option %u", (void *)self, device, (unsigned)option);
    return self;
}

/* Discovery-only setting: no Morton-code generation or GPU build yet. */
static void PE_MS_ABI xbox_bvh_set_64bit_morton_codes(
    struct xbox_bvh_builder *self, bool enabled)
{
    log_dbg("XboxBvhBuilder::Set64BitMortonCodes: caller=%p object=%p enabled=%u (discovery stub)",
            __builtin_return_address(0), (void *)self, (unsigned)enabled);
    (void)self;
    (void)enabled;
}

/* Public DXR x64 ABI, also observed in the Xbox prebuild wrapper.
 * All addresses in the geometry payload are GPU VAs, NOT CPU pointers. */
struct bvh_inputs {
    uint32_t type; /* 0 TLAS, 1 BLAS */
    uint32_t flags;
    uint32_t num_descs;
    uint32_t descs_layout; /* 0 contiguous array, 1 pointer array */
    uint64_t descs;        /* TLAS GPU VA or BLAS CPU pointer */
};

struct bvh_triangles {
    uint64_t transform;
    uint32_t index_format;
    uint32_t vertex_format;
    uint32_t index_count;
    uint32_t vertex_count;
    uint64_t index_buffer;
    uint64_t vertex_buffer;
    uint64_t vertex_stride;
};

struct bvh_geometry {
    uint32_t type;
    uint32_t flags;
    union {
        struct bvh_triangles triangles;
        struct {
            uint64_t count;
            uint64_t address;
            uint64_t stride;
        } aabbs;
    } data;
};

struct bvh_prebuild_info {
    uint64_t result_size;
    uint64_t scratch_size;
    uint64_t update_scratch_size;
};

_Static_assert(sizeof(void *) == 8, "x64 guest required");
_Static_assert(sizeof(struct xbox_bvh_builder) == 24, "Builder ABI");
_Static_assert(sizeof(struct bvh_inputs) == 24, "Inputs ABI");
_Static_assert(offsetof(struct bvh_inputs, descs) == 16, "Inputs pointer ABI");
_Static_assert(sizeof(struct bvh_triangles) == 48, "Triangles ABI");
_Static_assert(offsetof(struct bvh_triangles, index_count) == 16, "Index count ABI");
_Static_assert(offsetof(struct bvh_triangles, vertex_count) == 20, "Vertex count ABI");
_Static_assert(sizeof(struct bvh_geometry) == 56, "Geometry ABI");
_Static_assert(offsetof(struct bvh_geometry, data) == 8, "Geometry union ABI");
_Static_assert(sizeof(struct bvh_prebuild_info) == 24, "Prebuild ABI");

#define BVH_ALLOW_UPDATE 0x1u
#define BVH_PERFORM_UPDATE 0x20u
#define BVH_MAX_GEOMETRIES (1u << 20) /* discovery sanity limit */

/* Read CPU-visible descriptors only. Do not dereference instance, vertex,
 * index or transform GPU addresses. Reject partial/inaccessible reads. */
static bool bvh_read(void *out, uint64_t address, size_t size)
{
    if (!address || size > UINT64_MAX - address)
        return false;
    struct iovec local = {out, size};
    struct iovec remote = {(void *)(uintptr_t)address, size};
    ssize_t n;
    do {
        n = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    } while (n < 0 && errno == EINTR);
    return n == (ssize_t)size;
}

static bool bvh_add(uint64_t a, uint64_t b, uint64_t *out)
{
    return !__builtin_add_overflow(a, b, out);
}

static bool bvh_mul(uint64_t a, uint64_t b, uint64_t *out)
{
    return !__builtin_mul_overflow(a, b, out);
}

static bool bvh_align_1k(uint64_t n, uint64_t *out)
{
    if (!bvh_add(n, 1023, out))
        return false;
    *out &= ~UINT64_C(1023);
    return true;
}

static bool bvh_count_primitives(const struct bvh_inputs *in,
                                 uint64_t *count, const char **reason)
{
    *count = 0;
    if (in->type == 0) {
        /* Instance data resides on the GPU; NumDescs is the instance count. */
        *count = in->num_descs;
        return true;
    }
    if (in->type != 1 || in->descs_layout > 1 ||
        in->num_descs > BVH_MAX_GEOMETRIES) {
        *reason = "unsupported type/layout/geometry count";
        return false;
    }

    for (uint32_t i = 0; i < in->num_descs; ++i) {
        struct bvh_geometry g;
        uint64_t address;
        uint64_t stride = in->descs_layout ? sizeof(uint64_t) : sizeof(g);
        if (!in->descs || !bvh_add(in->descs, (uint64_t)i * stride, &address)) {
            *reason = "invalid geometry array address";
            return false;
        }
        if (in->descs_layout && !bvh_read(&address, address, sizeof(address))) {
            *reason = "unreadable geometry pointer";
            return false;
        }
        if (!bvh_read(&g, address, sizeof(g))) {
            *reason = "unreadable geometry descriptor";
            return false;
        }
        if (g.type != 0) {
            log_err("XboxBvhBuilder: geometry[%u] type=%u flags=%#x", i, g.type, g.flags);
            *reason = "non-triangle geometry not modeled";
            return false;
        }
        const struct bvh_triangles *t = &g.data.triangles;
        uint32_t elements;
        switch (t->index_format) {
        case 0: /* DXGI_FORMAT_UNKNOWN: non-indexed */
            elements = t->vertex_count;
            break;
        case 42: /* R32_UINT */
        case 57: /* R16_UINT */
            elements = t->index_count;
            break;
        default:
            *reason = "unsupported index format";
            return false;
        }
        if (elements % 3) {
            *reason = "incomplete triangle list";
            return false;
        }
        if (!bvh_add(*count, elements / 3, count)) {
            *reason = "primitive count overflow";
            return false;
        }
        log_dbg("XboxBvhBuilder geometry[%u]: flags=%#x index_format=%u vertex_format=%u indices=%u vertices=%u stride=%llu triangles=%u", i, g.flags, t->index_format, t->vertex_format, t->index_count, t->vertex_count, (unsigned long long)t->vertex_stride, elements / 3);
    }
    return true;
}

/* Result-size model measured by XCL on 17 default-profile queries:
 * https://github.com/xcl-dev/xcl/blob/main/HANDOFF.md
 * 256-byte header, 64-byte BLAS / 128-byte TLAS leaf, 128-byte box,
 * and a 4-byte parent pointer per 64 bytes of nodes. Not a guarantee
 * for every flag, procedural geometry, or console builder setting.
 *
 * Scratch is a separate DISCOVERY estimate, not a measured Xbox value.
 * Budget for temporary nodes, two 16-byte sorting records per primitive,
 * 64 bytes per BLAS geometry and a 64 KiB workspace. An actual builder
 * must query/compute its own requirements before executing GPU work. */
static bool bvh_estimate(const struct bvh_inputs *in, uint64_t n,
                         struct bvh_prebuild_info *out)
{
    uint64_t leaves, boxes, nodes, result, scratch, sort, geometries;
    if (!bvh_mul(n, in->type == 0 ? 128 : 64, &leaves) ||
        !bvh_mul(n > 1 ? n - 1 : 1, 128, &boxes) ||
        !bvh_add(leaves, boxes, &nodes) ||
        !bvh_add(nodes, nodes / 16, &result) ||
        !bvh_add(result, 256, &result) ||
        !bvh_align_1k(result, &result) ||
        !bvh_mul(n, 32, &sort) ||
        !bvh_mul(in->type == 1 ? in->num_descs : 0, 64, &geometries) ||
        !bvh_add(nodes, sort, &scratch) ||
        !bvh_add(scratch, geometries, &scratch) ||
        !bvh_add(scratch, 65536, &scratch) ||
        !bvh_align_1k(scratch, &scratch))
        return false;
    *out = (struct bvh_prebuild_info){result, scratch,
                                      (in->flags & (BVH_ALLOW_UPDATE | BVH_PERFORM_UPDATE)) ? scratch : 0};
    return true;
}

static void PE_MS_ABI xbox_bvh_get_prebuild_info(
    struct xbox_bvh_builder *self, const struct bvh_inputs *inputs,
    const void *stream_desc, struct bvh_prebuild_info *out)
{
    void *caller = __builtin_return_address(0);
    struct bvh_inputs in = {0};
    struct bvh_prebuild_info sizes;
    uint64_t primitives;
    const char *reason = "invalid input";
    if (!out) {
        log_err("XboxBvhBuilder::GetRaytracingAccelerationStructurePrebuildInfo: caller=%p null output", caller);
        return;
    }
    /* On rejection leave zero sizes rather than inventing a success. The
     * real Xbox method throws a C++ exception; this shim does not unwind. */
    memset(out, 0, sizeof(*out));
    if (!self || !bvh_read(&in, (uintptr_t)inputs, sizeof(in)))
        goto fail;
    if (stream_desc) {
        reason = "non-null XDXR stream descriptor not implemented";
        goto fail;
    }
    if (in.flags & ~0x3fu) {
        reason = "unknown build flags";
        goto fail;
    }
    if (!bvh_count_primitives(&in, &primitives, &reason))
        goto fail;
    if (!bvh_estimate(&in, primitives, &sizes)) {
        reason = "size arithmetic overflow";
        goto fail;
    }
    *out = sizes;
    log_info("XboxBvhBuilder::GetRaytracingAccelerationStructurePrebuildInfo: caller=%p object=%p type=%s flags=%#x descs=%u layout=%u primitives=%llu result=%#llx scratch=%#llx update=%#llx (discovery estimates; no GPU build)", caller, (void *)self, in.type == 0 ? "TLAS" : "BLAS", in.flags, in.num_descs, in.descs_layout, (unsigned long long)primitives, (unsigned long long)sizes.result_size, (unsigned long long)sizes.scratch_size, (unsigned long long)sizes.update_scratch_size);
    return;
fail:
    log_err("XboxBvhBuilder::GetRaytracingAccelerationStructurePrebuildInfo: caller=%p object=%p inputs=%p stream=%p type=%u flags=%#x descs=%u layout=%u address=%#llx reason=%s; zero sizes", caller, (void *)self, (const void *)inputs, stream_desc, in.type, in.flags, in.num_descs, in.descs_layout, (unsigned long long)in.descs, reason);
}

/* Discovery-only: the descriptor array is opaque until its Scarlett ABI
 * is established. Do not touch the result/scratch resources or claim that
 * a hardware acceleration structure has been built. */
static void PE_MS_ABI xbox_bvh_build_batched2_x(
    struct xbox_bvh_builder *self, void *command_list,
    uint32_t count, const void *descs)
{
    log_info("XboxBvhBuilder::BuildRaytracingAccelerationStructureBatched2X: "
             "caller=%p object=%p list=%p count=%u descs=%p "
             "(discovery stub; no GPU build)",
             __builtin_return_address(0), (void *)self, command_list,
             (unsigned)count, descs);
    (void)self;
    (void)command_list;
    (void)count;
    (void)descs;
}

/* Rehydration has an HRESULT return, unlike the void build method.
 * Serialized Scarlett acceleration structures are not decoded by this shim.
 * Leave all destination buffers untouched and allow a guest fallback if any.
 */
static int32_t PE_MS_ABI xbox_bvh_rehydrate_batched2_x(
    struct xbox_bvh_builder *self, void *command_list,
    uint32_t count, const void *descs, const uint64_t *serialized_addresses)
{
    log_info("XboxBvhBuilder::RehydrateRaytracingAccelerationStructureBatched2X: "
             "caller=%p object=%p list=%p count=%u descs=%p addresses=%p "
             "(not implemented; no GPU rehydration)",
             __builtin_return_address(0), (void *)self, command_list,
             (unsigned)count, descs, (const void *)serialized_addresses);
    (void)self;
    (void)command_list;
    (void)count;
    (void)descs;
    (void)serialized_addresses;
    return (int32_t)UINT32_C(0x80004001); /* E_NOTIMPL */
}

/* The discovery constructor owns no resources and does not retain the
 * device. This is an in-place C++ destructor: guest owns object storage. */
static void PE_MS_ABI xbox_bvh_destruct(struct xbox_bvh_builder *self)
{
    log_dbg("XboxBvhBuilder::~XboxBvhBuilder: caller=%p object=%p (discovery stub)",
            __builtin_return_address(0), (void *)self);
    (void)self;
}

/* GPU VAs are opaque here. In particular, CLONE/COMPACT/SERIALIZE/
 * DESERIALIZE are not interchangeable with a CPU memcpy. A real backend
 * must implement the requested operation at command-list execution time. */
static void PE_MS_ABI xbox_bvh_copy_acceleration_structure(
    struct xbox_bvh_builder *self, void *command_list,
    uint64_t destination, uint64_t source, uint32_t mode)
{
    log_info("XboxBvhBuilder::CopyRaytracingAccelerationStructure: "
             "caller=%p object=%p list=%p dst=%#llx src=%#llx mode=%u "
             "(discovery stub; no GPU copy)",
             __builtin_return_address(0), (void *)self, command_list,
             (unsigned long long)destination, (unsigned long long)source,
             (unsigned)mode);
    (void)self;
    (void)command_list;
    (void)destination;
    (void)source;
    (void)mode;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("XboxBvhBuilder.dll", "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z", xbox_bvh_construct, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("XboxBvhBuilder.dll", "?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z", xbox_bvh_get_prebuild_info, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("XboxBvhBuilder.dll", "?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z", xbox_bvh_set_64bit_morton_codes, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("XboxBvhBuilder.dll", "?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@IPEBUD3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z", xbox_bvh_build_batched2_x, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("XboxBvhBuilder.dll", "?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z", xbox_bvh_rehydrate_batched2_x, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("XboxBvhBuilder.dll", "??1XboxBvhBuilder@@QEAA@XZ", xbox_bvh_destruct, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("XboxBvhBuilder.dll", "?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_K1W4D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE@@@Z", xbox_bvh_copy_acceleration_structure, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
