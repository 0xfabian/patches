#define _POSIX_C_SOURCE 200809L

#include <stdatomic.h>
#include <inttypes.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"

enum gameinput_hresult {
    GAMEINPUT_S_OK = 0,
    GAMEINPUT_E_NOINTERFACE = (int32_t)UINT32_C(0x80004002),
    GAMEINPUT_E_POINTER = (int32_t)UINT32_C(0x80004003),
    GAMEINPUT_E_NOTIMPL = (int32_t)UINT32_C(0x80004001),
    GAMEINPUT_E_DEVICE_NOT_FOUND = (int32_t)UINT32_C(0x838a0002),
    GAMEINPUT_E_READING_NOT_FOUND = (int32_t)UINT32_C(0x838a0003),
};

struct gameinput_guid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};

struct gameinput_interface;

typedef void(PE_MS_ABI *gameinput_raw_method)(void);

struct gameinput_vtable {
    gameinput_raw_method methods[18];
};

struct gameinput_interface {
    const struct gameinput_vtable *vtable;
    atomic_uint reference_count;
};

typedef void(PE_MS_ABI *gameinput_device_callback)(uint64_t token, void *context, void *device, uint64_t timestamp, uint32_t current_status, uint32_t previous_status);
typedef void(PE_MS_ABI *gameinput_reading_callback)(uint64_t token, void *context, void *reading);

static int32_t PE_MS_ABI gameinput_query_interface(struct gameinput_interface *self, const struct gameinput_guid *interface_id, void **result);
static uint32_t PE_MS_ABI gameinput_add_ref(struct gameinput_interface *self);
static uint32_t PE_MS_ABI gameinput_release(struct gameinput_interface *self);
static uint64_t PE_MS_ABI gameinput_get_current_timestamp(struct gameinput_interface *self);
static int32_t PE_MS_ABI gameinput_get_current_reading(struct gameinput_interface *self, uint32_t input_kind, void *device, void **reading);
static int32_t PE_MS_ABI gameinput_get_next_reading(struct gameinput_interface *self, void *reference_reading, uint32_t input_kind, void *device, void **reading);
static int32_t PE_MS_ABI gameinput_get_previous_reading(struct gameinput_interface *self, void *reference_reading, uint32_t input_kind, void *device, void **reading);
static int32_t PE_MS_ABI gameinput_get_temporal_reading(struct gameinput_interface *self, uint64_t timestamp, uint64_t window_size, uint32_t input_kind, void *device, void **reading);
static int32_t PE_MS_ABI gameinput_register_reading_callback(struct gameinput_interface *self, void *device, uint32_t input_kind, float threshold, void *context, gameinput_reading_callback callback, uint64_t *token);
static int32_t PE_MS_ABI gameinput_register_device_callback(struct gameinput_interface *self, void *device, uint32_t input_kind, uint32_t status_filter, uint32_t enumeration_kind, void *context, gameinput_device_callback callback, uint64_t *token);
static int32_t PE_MS_ABI gameinput_register_system_button_callback(struct gameinput_interface *self, void *device, uint32_t button_filter, void *context, void *callback, uint64_t *token);
static int32_t PE_MS_ABI gameinput_register_keyboard_layout_callback(struct gameinput_interface *self, void *device, void *context, void *callback, uint64_t *token);
static void PE_MS_ABI gameinput_stop_callback(struct gameinput_interface *self, uint64_t token);
static int32_t PE_MS_ABI gameinput_unregister_callback(struct gameinput_interface *self, uint64_t token, uint64_t timeout_ms);
static int32_t PE_MS_ABI gameinput_create_dispatcher(struct gameinput_interface *self, void **dispatcher);
static int32_t PE_MS_ABI gameinput_find_device_from_id(struct gameinput_interface *self, const void *device_id, void **device);
static int32_t PE_MS_ABI gameinput_find_device_from_platform_string(struct gameinput_interface *self, const uint16_t *platform_string, void **device);
static void PE_MS_ABI gameinput_set_focus_policy(struct gameinput_interface *self, uint32_t policy);

/*
 * This binary uses the GameInput v0 interface layout: its observed
 * RegisterDeviceCallback call is at +0x48 and UnregisterCallback at +0x68.
 * The extra GetTemporalReading slot at +0x38 explains the shift from later
 * GameInput interface versions.
 */
static const struct gameinput_vtable gameinput_vtable = {
    .methods = {
        (gameinput_raw_method)gameinput_query_interface,
        (gameinput_raw_method)gameinput_add_ref,
        (gameinput_raw_method)gameinput_release,
        (gameinput_raw_method)gameinput_get_current_timestamp,
        (gameinput_raw_method)gameinput_get_current_reading,
        (gameinput_raw_method)gameinput_get_next_reading,
        (gameinput_raw_method)gameinput_get_previous_reading,
        (gameinput_raw_method)gameinput_get_temporal_reading,
        (gameinput_raw_method)gameinput_register_reading_callback,
        (gameinput_raw_method)gameinput_register_device_callback,
        (gameinput_raw_method)gameinput_register_system_button_callback,
        (gameinput_raw_method)gameinput_register_keyboard_layout_callback,
        (gameinput_raw_method)gameinput_stop_callback,
        (gameinput_raw_method)gameinput_unregister_callback,
        (gameinput_raw_method)gameinput_create_dispatcher,
        (gameinput_raw_method)gameinput_find_device_from_id,
        (gameinput_raw_method)gameinput_find_device_from_platform_string,
        (gameinput_raw_method)gameinput_set_focus_policy,
    },
};

static struct gameinput_interface gameinput_singleton = {
    .vtable = &gameinput_vtable,
    .reference_count = ATOMIC_VAR_INIT(0),
};

static atomic_uint_fast64_t next_callback_token = ATOMIC_VAR_INIT(1);

static uint64_t allocate_callback_token(void)
{
    uint64_t token = atomic_fetch_add_explicit(&next_callback_token, 1, memory_order_relaxed);

    if (token == 0 || token == UINT64_MAX)
        token = atomic_fetch_add_explicit(&next_callback_token, 1, memory_order_relaxed);

    return token;
}

/*
 * The empty-device backend issues tokens but never delivers events.
 * TODO: retain each callback, context and filters by token when adding host
 * input. Deliver matching device and reading events and coordinate pending
 * dispatch with StopCallback and UnregisterCallback before releasing context.
 */
static int32_t write_callback_token(uint64_t *token)
{
    if (token != NULL)
        *token = allocate_callback_token();

    return GAMEINPUT_S_OK;
}

static int32_t PE_MS_ABI gameinput_query_interface(struct gameinput_interface *self, const struct gameinput_guid *interface_id, void **result)
{
    static const struct gameinput_guid iunknown_id = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
    static const struct gameinput_guid igameinput_id = {0xbbaa66d2, 0x837a, 0x40f7, {0xa3, 0x03, 0x91, 0x7d, 0x50, 0x09, 0x55, 0xf4}};

    if (result == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    *result = NULL;

    if (interface_id == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    if (memcmp(interface_id, &iunknown_id, sizeof(*interface_id)) != 0 && memcmp(interface_id, &igameinput_id, sizeof(*interface_id)) != 0)
        PATCH_RETURN_WARN(GAMEINPUT_E_NOINTERFACE);

    gameinput_add_ref(self);
    *result = self;

    return GAMEINPUT_S_OK;
}

static uint32_t PE_MS_ABI gameinput_add_ref(struct gameinput_interface *self)
{
    return atomic_fetch_add_explicit(&self->reference_count, 1, memory_order_relaxed) + 1;
}

static uint32_t PE_MS_ABI gameinput_release(struct gameinput_interface *self)
{
    unsigned int current = atomic_load_explicit(&self->reference_count, memory_order_relaxed);

    while (current != 0) {
        if (atomic_compare_exchange_weak_explicit(&self->reference_count, &current, current - 1, memory_order_relaxed, memory_order_relaxed))
            return current - 1;
    }

    return 0;
}

static uint64_t PE_MS_ABI gameinput_get_current_timestamp(struct gameinput_interface *self)
{
    struct timespec now;

    (void)self;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;

    return (uint64_t)now.tv_sec * UINT64_C(1000000) + (uint64_t)now.tv_nsec / UINT64_C(1000);
}

static int32_t PE_MS_ABI gameinput_get_current_reading(struct gameinput_interface *self, uint32_t input_kind, void *device, void **reading)
{
    (void)self;

    log_dbg("IGameInput::GetCurrentReading kind=0x%08x device=%p", input_kind, device);

    if (reading == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    *reading = NULL;

    return GAMEINPUT_E_READING_NOT_FOUND;
}

static int32_t PE_MS_ABI gameinput_get_next_reading(struct gameinput_interface *self, void *reference_reading, uint32_t input_kind, void *device, void **reading)
{
    (void)self;

    log_dbg("IGameInput::GetNextReading reference=%p kind=0x%08x device=%p", reference_reading, input_kind, device);

    if (reading == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    *reading = NULL;

    return GAMEINPUT_E_READING_NOT_FOUND;
}

static int32_t PE_MS_ABI gameinput_get_previous_reading(struct gameinput_interface *self, void *reference_reading, uint32_t input_kind, void *device, void **reading)
{
    (void)self;

    log_dbg("IGameInput::GetPreviousReading reference=%p kind=0x%08x device=%p", reference_reading, input_kind, device);

    if (reading == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    *reading = NULL;

    return GAMEINPUT_E_READING_NOT_FOUND;
}

static int32_t PE_MS_ABI gameinput_get_temporal_reading(struct gameinput_interface *self, uint64_t timestamp, uint64_t window_size, uint32_t input_kind, void *device, void **reading)
{
    (void)self;
    (void)timestamp;
    (void)window_size;
    (void)input_kind;
    (void)device;

    if (reading != NULL)
        *reading = NULL;

    PATCH_RETURN_ERROR(GAMEINPUT_E_NOTIMPL);
}

static int32_t PE_MS_ABI gameinput_register_reading_callback(struct gameinput_interface *self, void *device, uint32_t input_kind, float threshold, void *context, gameinput_reading_callback callback, uint64_t *token)
{
    (void)self;
    (void)device;
    (void)input_kind;
    (void)threshold;
    (void)context;

    if (callback == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    log_info("IGameInput::RegisterReadingCallback kind=0x%08x", input_kind);

    return write_callback_token(token);
}

static int32_t PE_MS_ABI gameinput_register_device_callback(struct gameinput_interface *self, void *device, uint32_t input_kind, uint32_t status_filter, uint32_t enumeration_kind, void *context, gameinput_device_callback callback, uint64_t *token)
{
    (void)self;
    (void)device;
    (void)input_kind;
    (void)status_filter;
    (void)enumeration_kind;
    (void)context;

    if (callback == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    log_info("IGameInput::RegisterDeviceCallback kind=0x%08x status=0x%08x enumeration=%u", input_kind, status_filter, enumeration_kind);

    return write_callback_token(token);
}

static int32_t PE_MS_ABI gameinput_register_system_button_callback(struct gameinput_interface *self, void *device, uint32_t button_filter, void *context, void *callback, uint64_t *token)
{
    (void)self;
    (void)device;
    (void)button_filter;
    (void)context;

    if (callback == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    return write_callback_token(token);
}

static int32_t PE_MS_ABI gameinput_register_keyboard_layout_callback(struct gameinput_interface *self, void *device, void *context, void *callback, uint64_t *token)
{
    (void)self;
    (void)device;
    (void)context;

    if (callback == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    return write_callback_token(token);
}

static void PE_MS_ABI gameinput_stop_callback(struct gameinput_interface *self, uint64_t token)
{
    (void)self;
    (void)token;
}

static int32_t PE_MS_ABI gameinput_unregister_callback(struct gameinput_interface *self, uint64_t token, uint64_t timeout_ms)
{
    (void)self;

    log_dbg("IGameInput::UnregisterCallback token=%" PRIu64 " timeout=%" PRIu64, token, timeout_ms);

    return GAMEINPUT_S_OK;
}

static int32_t PE_MS_ABI gameinput_create_dispatcher(struct gameinput_interface *self, void **dispatcher)
{
    (void)self;

    if (dispatcher == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    *dispatcher = NULL;

    PATCH_RETURN_ERROR(GAMEINPUT_E_NOTIMPL);
}

static int32_t PE_MS_ABI gameinput_find_device_from_id(struct gameinput_interface *self, const void *device_id, void **device)
{
    (void)self;

    log_dbg("IGameInput::FindDeviceFromId id=%p", device_id);

    if (device == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    *device = NULL;

    return GAMEINPUT_E_DEVICE_NOT_FOUND;
}

static int32_t PE_MS_ABI gameinput_find_device_from_platform_string(struct gameinput_interface *self, const uint16_t *platform_string, void **device)
{
    (void)self;

    log_dbg("IGameInput::FindDeviceFromPlatformString path=%p", (const void *)platform_string);

    if (device == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    *device = NULL;

    return GAMEINPUT_E_DEVICE_NOT_FOUND;
}

static void PE_MS_ABI gameinput_set_focus_policy(struct gameinput_interface *self, uint32_t policy)
{
    (void)self;
    (void)policy;
}

static int32_t PE_MS_ABI GameInputCreate(struct gameinput_interface **game_input)
{
    if (game_input == NULL)
        PATCH_RETURN_ERROR(GAMEINPUT_E_POINTER);

    *game_input = &gameinput_singleton;
    gameinput_add_ref(&gameinput_singleton);
    log_info("GameInputCreate returned the empty-input IGameInput singleton");

    return GAMEINPUT_S_OK;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT_ORDINAL("GameInput.dll", 1, GameInputCreate, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
