#include <vulkan/vulkan.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>

#include <iat_patch.h>
#include <com.h>
#include <log.h>

#include "command_allocator.h"
#include "command_list.h"

struct vkxs_command_list {
    struct com_object base;

    /* The allocator reference also keeps the parent Vulkan device alive. */
    struct vkxs_command_allocator *allocator;
    struct d3d12_command_list_desc_x desc;

    VkCommandBuffer buffer;
    bool recording;
    bool closed;
    HRESULT recording_error;
};

struct vkxs_command_list_vtable {
    HRESULT (PE_MS_ABI *query_interface)(struct vkxs_command_list *, const IID *, void **);
    ULONG (PE_MS_ABI *add_ref)(struct vkxs_command_list *);
    ULONG (PE_MS_ABI *release)(struct vkxs_command_list *);

    void (PE_MS_ABI *reserved_3_7[5])(void);

    enum d3d12_command_list_type (PE_MS_ABI *get_type)(struct vkxs_command_list *);
    HRESULT (PE_MS_ABI *close)(struct vkxs_command_list *);

    /* Preserve recovered Xbox slot offsets; unsupported methods remain NULL. */
    void (PE_MS_ABI *reserved_10_130[121])(void);

    void (PE_MS_ABI *flush_gpu_cache_range_x)(struct vkxs_command_list *, UINT, UINT, UINT64, UINT64);
    void (PE_MS_ABI *flush_shader_cache_range_x)(struct vkxs_command_list *, UINT, UINT, UINT64, UINT64);

    void (PE_MS_ABI *reserved_133_148[16])(void);
};

_Static_assert(offsetof(struct vkxs_command_list, base) == 0, "COM object ABI");
_Static_assert(offsetof(struct vkxs_command_list_vtable, get_type) == 0x40, "Invalid GetType vtable offset");
_Static_assert(offsetof(struct vkxs_command_list_vtable, close) == 0x48, "Invalid Close vtable offset");
_Static_assert(offsetof(struct vkxs_command_list_vtable, flush_gpu_cache_range_x) == 0x418, "Invalid FlushGpuCacheRangeX vtable offset");
_Static_assert(offsetof(struct vkxs_command_list_vtable, flush_shader_cache_range_x) == 0x420, "Invalid FlushShaderCacheRangeX vtable offset");
_Static_assert(sizeof(struct vkxs_command_list_vtable) == 149 * sizeof(void *), "Invalid command list vtable size");

static const IID iunknown_iid = GUID_INIT(0x00000000, 0x0000, 0x0000, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
static const IID command_list_x_iid = GUID_INIT(0xc3827890, 0x4024, 0x474c, 0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74);
static const IID graphics_command_list_iid = GUID_INIT(0x5b160d0f, 0xac1b, 0x4185, 0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55);

static bool vkxs_command_list_supports_interface(const IID *iid)
{
    return guid_equal(iid, &iunknown_iid) ||
           guid_equal(iid, &command_list_x_iid) ||
           guid_equal(iid, &graphics_command_list_iid);
}

static void vkxs_command_list_destroy(struct vkxs_command_list *list)
{
    /*
     * The guest COM object and a submitted recording have different lifetimes.
     * TODO: Before enabling submission, retain pending command buffers and
     * their allocators independently of the current list recording.
     */
    vkxs_command_allocator_free_buffer(list->allocator, list->buffer);

    free(list);
}

static HRESULT PE_MS_ABI vkxs_command_list_query_interface(struct vkxs_command_list *list, const IID *iid, void **out)
{
    log_dbg("ID3D12GraphicsCommandList::QueryInterface: this=%p iid=%p out=%p", (void *)list, (void *)iid, (void *)out);

    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (!vkxs_command_list_supports_interface(iid))
        return E_NOINTERFACE;

    com_object_add_ref(&list->base);
    *out = list;

    return S_OK;
}

static ULONG PE_MS_ABI vkxs_command_list_add_ref(struct vkxs_command_list *list)
{
    unsigned int refs = com_object_add_ref(&list->base);

    log_dbg("ID3D12GraphicsCommandList::AddRef: this=%p refs=%u", (void *)list, refs);

    return refs;
}

static ULONG PE_MS_ABI vkxs_command_list_release(struct vkxs_command_list *list)
{
    log_dbg("ID3D12GraphicsCommandList::Release: this=%p", (void *)list);

    unsigned int refs = com_object_release(&list->base);

    if (refs == 0)
        vkxs_command_list_destroy(list);

    return refs;
}

static enum d3d12_command_list_type PE_MS_ABI vkxs_command_list_get_type(struct vkxs_command_list *list)
{
    log_dbg("ID3D12GraphicsCommandList::GetType: this=%p type=%u", (void *)list, (unsigned int)list->desc.type);

    return list->desc.type;
}

static HRESULT PE_MS_ABI vkxs_command_list_close(struct vkxs_command_list *list)
{
    log_dbg("ID3D12GraphicsCommandList::Close: this=%p", (void *)list);

    if (!list->recording)
        return E_FAIL;

    /* Close makes a recording executable; it does not submit GPU work. */
    HRESULT result = vkxs_command_allocator_end_buffer(list->allocator, list->buffer);

    /* Void recording methods report failures through Close(), as in D3D12. */
    if (SUCCEEDED(result) && FAILED(list->recording_error))
        result = list->recording_error;

    list->recording = false;
    list->closed = SUCCEEDED(result);

    return result;
}

static void vkxs_command_list_flush_cache_range(struct vkxs_command_list *list, UINT flags, UINT flags2, UINT64 size)
{
    if (!list->recording || vkxs_command_allocator_lock_recording(list->allocator, list->buffer) != 0) {
        log_err("Cannot record a cache flush on an inactive command list");
        list->recording_error = E_FAIL;
        return;
    }

    /*
     * Xbox exposes hardware cache operations for shader and GPU memory.
     * Vulkan expresses GPU ordering and visibility through memory dependencies;
     * the driver manages the physical caches and native executable shader code.
     *
     * Until the Xbox flag bits and guest address mappings are decoded, use a
     * global dependency instead of guessing individual cache/stage masks or
     * treating a guest address as a native Vulkan resource address. This also
     * covers indirect argument buffers produced by earlier compute work.
     * It does not flush noncoherent host mappings or synchronize other queues.
     *
     * TODO: Narrow the scopes after decoding the cache flags and mapping ranges.
     * TODO: End any active rendering scope before recording this global barrier
     * once rendering is implemented.
     */
    if (flags != 0 || flags2 != 0 || size != 0) {
        const VkMemoryBarrier barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };

        vkCmdPipelineBarrier(list->buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
    }

    vkxs_command_allocator_unlock_recording(list->allocator);
}

static void PE_MS_ABI vkxs_command_list_flush_gpu_cache_range_x(struct vkxs_command_list *list,
                                                                UINT flags,
                                                                UINT flags2,
                                                                UINT64 address,
                                                                UINT64 size)
{
    log_dbg("ID3D12GraphicsCommandList::FlushGpuCacheRangeX: this=%p flags=%#x flags2=%#x address=%#llx size=%#llx",
            (void *)list, flags, flags2, (unsigned long long)address, (unsigned long long)size);

    vkxs_command_list_flush_cache_range(list, flags, flags2, size);
}

static void PE_MS_ABI vkxs_command_list_flush_shader_cache_range_x(struct vkxs_command_list *list,
                                                                   UINT flags,
                                                                   UINT flags2,
                                                                   UINT64 address,
                                                                   UINT64 size)
{
    log_dbg("ID3D12GraphicsCommandList::FlushShaderCacheRangeX: this=%p flags=%#x flags2=%#x address=%#llx size=%#llx",
            (void *)list, flags, flags2, (unsigned long long)address, (unsigned long long)size);

    vkxs_command_list_flush_cache_range(list, flags, flags2, size);
}

static const struct vkxs_command_list_vtable command_list_vtable = {
    .query_interface = vkxs_command_list_query_interface,
    .add_ref = vkxs_command_list_add_ref,
    .release = vkxs_command_list_release,
    .get_type = vkxs_command_list_get_type,
    .close = vkxs_command_list_close,
    .flush_gpu_cache_range_x = vkxs_command_list_flush_gpu_cache_range_x,
    .flush_shader_cache_range_x = vkxs_command_list_flush_shader_cache_range_x,
};

HRESULT vkxs_command_list_create_x(struct vkxs_device *device,
                                   const struct d3d12_command_list_desc_x *desc,
                                   struct vkxs_command_allocator *allocator,
                                   struct vkxs_pipeline *pipeline,
                                   const IID *iid,
                                   void **out)
{
    if (out == NULL)
        return E_POINTER;

    *out = NULL;

    if (desc == NULL || allocator == NULL)
        return E_INVALIDARG;

    if (!vkxs_command_list_supports_interface(iid))
        return E_NOINTERFACE;

    if (pipeline != NULL) {
        log_warn("Initial command list pipeline is not supported");
        return E_NOTIMPL;
    }

    if (desc->type != D3D12_COMMAND_LIST_TYPE_DIRECT && desc->type != D3D12_COMMAND_LIST_TYPE_COMPUTE)
        return E_NOTIMPL;

    struct vkxs_command_list *list = calloc(1, sizeof(*list));

    if (list == NULL)
        return E_OUTOFMEMORY;

    /*
     * Allocate from the supplied guest allocator rather than a device-wide
     * pool, preserving the original allocator lifetime and family affinity.
     * The allocator retains itself on successful buffer allocation.
     */
    HRESULT result = vkxs_command_allocator_begin_buffer(allocator, device, desc->type, &list->buffer);

    if (FAILED(result)) {
        free(list);
        return result;
    }

    com_object_init(&list->base, &command_list_vtable);
    list->allocator = allocator;
    list->desc = *desc;
    list->recording = true;

    *out = list;

    log_dbg("Created command list: object=%p buffer=%p allocator=%p type=%u unknown=[%#x,%#x,%#x]",
            (void *)list, (void *)list->buffer, (void *)allocator, (unsigned int)desc->type,
            desc->unknown_04, desc->unknown_08, desc->unknown_0c);

    return S_OK;
}
