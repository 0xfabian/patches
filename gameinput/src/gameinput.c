#define _POSIX_C_SOURCE 200809L
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <iat_patch.h>
#include <log.h>
#include "gameinput_host.h"

struct guid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
};
_Static_assert(sizeof(struct guid) == 16, "GUID ABI");

/* The COM ABI exposes the vtable pointer first. Reference counts and other
 * host metadata are deliberately owned by each concrete implementation. */
struct com_interface {
    const void *vtable;
};
_Static_assert(offsetof(struct com_interface, vtable) == 0, "COM vtable ABI");

/* Xbox keyboard-backed GameInput v0 subset. ABI layouts checked against
 * the public GameInput v0 declarations (Wine gameinput.idl / GDK docs).
 * The IGameInput tail retains the loader's observed interface layout. */
#define GI_OK 0
#define GI_PTR ((int32_t)0x80004003u)
#define GI_NOINTERFACE ((int32_t)0x80004002u)
#define GI_NOTIMPL ((int32_t)0x80004001u)
#define GI_NOMEM ((int32_t)0x8007000eu)
#define GI_DEVICE_NOT_FOUND ((int32_t)0x838a0002u)
#define GI_READING_NOT_FOUND ((int32_t)0x838a0003u)
#define GI_TOO_OLD ((int32_t)0x838a0004u)
#define GI_PAD_KIND 0x00040000u
/* GameInput v0 exposes logical menu navigation alongside gamepad state. */
#define GI_UI_NAV_KIND 0x01000000u
#define GI_CONNECTED 3u /* connected | input enabled */
#define GI_HISTORY 256u
#define GI_CALLBACKS 64u

enum gi_ui_navigation_button {
    GI_UI_NAV_MENU = 1u << 0,
    GI_UI_NAV_VIEW = 1u << 1,
    GI_UI_NAV_ACCEPT = 1u << 2,
    GI_UI_NAV_CANCEL = 1u << 3,
    GI_UI_NAV_UP = 1u << 4,
    GI_UI_NAV_DOWN = 1u << 5,
    GI_UI_NAV_LEFT = 1u << 6,
    GI_UI_NAV_RIGHT = 1u << 7,
    GI_UI_NAV_SCROLL_UP = 1u << 16,
    GI_UI_NAV_SCROLL_DOWN = 1u << 17,
};

typedef void(PE_MS_ABI *raw_method)(void);
struct gi_object {
    const raw_method *vtable;
    atomic_uint refs;
};
struct gi_ui_navigation_state {
    uint32_t buttons;
};
_Static_assert(sizeof(struct gi_ui_navigation_state) == 4, "GameInput UI navigation ABI");
static const struct guid iid_unknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const struct guid iid_input = {0x11be2a7e, 0x4254, 0x445a, {0x9c, 9, 0xff, 0xc4, 0x0f, 0, 0x69, 0x18}};
/* The previous stub accepted this IID despite its v0 slot layout. Retain
 * compatibility with that exact caller; this is NOT a full v2 interface. */
static const struct guid iid_legacy_input = {0xbbaa66d2, 0x837a, 0x40f7, {0xa3, 3, 0x91, 0x7d, 0x50, 9, 0x55, 0xf4}};
static const struct guid iid_device = {0x31dd86fb, 0x4c1b, 0x408a, {0x86, 0x8f, 0x43, 0x9b, 0x3c, 0xd4, 0x71, 0x25}};
static const struct guid iid_reading = {0x2156947a, 0xe1fa, 0x4de0, {0xa3, 0x0b, 0xd8, 0x12, 0x93, 0x1d, 0xbd, 0x8d}};
static const raw_method input_vtable[18], device_vtable[22], reading_vtable[25];
static struct gi_object input = {input_vtable, ATOMIC_VAR_INIT(0)};
static struct gi_object device = {device_vtable, ATOMIC_VAR_INIT(1)};

static uint64_t now_us(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        return 0;
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
static uint32_t PE_MS_ABI addref(struct gi_object *o)
{
    return atomic_fetch_add_explicit(&o->refs, 1, memory_order_relaxed) + 1;
}
static uint32_t PE_MS_ABI release(struct gi_object *o)
{
    unsigned old = atomic_load_explicit(&o->refs, memory_order_relaxed);
    unsigned floor = o == &device ? 1u : 0u;
    while (old > floor) {
        if (atomic_compare_exchange_weak_explicit(&o->refs, &old, old - 1, memory_order_acq_rel, memory_order_relaxed)) {
            if (old == 1 && o != &input)
                free(o);
            return old - 1;
        }
    }
    return old;
}
static int32_t PE_MS_ABI query(struct gi_object *o, const struct guid *iid, void **out)
{
    if (!out)
        return GI_PTR;
    *out = NULL;
    if (!iid)
        return GI_PTR;
    const struct guid *own = o == &input ? &iid_input : o == &device ? &iid_device
                                                                     : &iid_reading;
    if (memcmp(iid, &iid_unknown, 16) && memcmp(iid, own, 16) &&
        !(o == &input && !memcmp(iid, &iid_legacy_input, 16)))
        return GI_NOINTERFACE;
    addref(o);
    *out = o;
    return GI_OK;
}

/* Stable metadata: GameInputDeviceInfo v0, not the later v1/v2 layout.
 * Only the fixed-format gamepad view is advertised; no raw HID reports. */
struct gi_string {
    uint32_t bytes, points;
    const char *data;
};
struct gi_device_info {
    uint32_t size;
    uint16_t vendor, product, revision;
    uint8_t interface_number, collection_number;
    uint16_t usage_page, usage_id;
    uint16_t hardware[4], firmware[4];
    uint8_t id[32], root_id[32];
    int32_t family;
    uint32_t capabilities, supported_input, rumble_motors;
    uint32_t report_count[3], axis_count, button_count, switch_count;
    uint32_t touch_points, touch_sensors, ff_motors, haptic_motors, string_count, descriptor_size;
    const void *report_info[3], *axis_info, *button_info, *switch_info;
    const void *keyboard_info, *mouse_info, *touch_info, *motion_info;
    const void *arcade_info, *flight_info, *gamepad_info, *wheel_info, *ui_info;
    const void *ff_info, *haptic_info;
    const struct gi_string *display_name;
    const void *strings, *descriptor;
    uint32_t system_buttons;
};
_Static_assert(offsetof(struct gi_device_info, id) == 32, "device id offset");
_Static_assert(offsetof(struct gi_device_info, supported_input) == 104, "input kinds offset");
_Static_assert(offsetof(struct gi_device_info, gamepad_info) == 256, "gamepad info offset");
_Static_assert(sizeof(struct gi_device_info) == 328, "device info size");
static const uint32_t pad_labels[14] = {4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 18, 17, 20};
static const char pad_name[] = "Loader Keyboard Xbox Controller";
static const struct gi_string pad_display = {sizeof(pad_name), sizeof(pad_name) - 1, pad_name};
static const struct gi_device_info pad_info = {
    .size = sizeof(pad_info), .vendor = 0x045e, .product = 0x02ea, .revision = 1, .usage_page = 1, .usage_id = 5, .hardware = {1}, .firmware = {1}, .id = {0x4c, 0x4f, 0x41, 0x44, 0x45, 0x52, 0x2d, 0x50, 0x41, 0x44, 1}, .root_id = {0x4c, 0x4f, 0x41, 0x44, 0x45, 0x52, 0x2d, 0x50, 0x41, 0x44, 1}, .family = 1, .supported_input = GI_PAD_KIND | GI_UI_NAV_KIND, .gamepad_info = pad_labels, .display_name = &pad_display};
static const struct gi_device_info *PE_MS_ABI device_info(struct gi_object *o)
{
    (void)o;
    log_info("GameInput: GetDeviceInfo virtual Xbox pad");
    return &pad_info;
}
static uint32_t PE_MS_ABI device_status(struct gi_object *o)
{
    (void)o;
    return GI_CONNECTED;
}
static void PE_MS_ABI device_battery(struct gi_object *o, void *state)
{
    (void)o;
    if (state)
        memset(state, 0, 20);
} /* no battery */
static int32_t PE_MS_ABI device_ff(struct gi_object *o, uint32_t motor, const void *p, void **out)
{
    (void)o;
    (void)motor;
    (void)p;
    if (out)
        *out = NULL;
    return GI_NOTIMPL;
}
static bool PE_MS_ABI device_motor(struct gi_object *o, uint32_t motor)
{
    (void)o;
    (void)motor;
    return false;
}
static void PE_MS_ABI device_gain(struct gi_object *o, uint32_t motor, float gain)
{
    (void)o;
    (void)motor;
    (void)gain;
}
static int32_t PE_MS_ABI device_haptic(struct gi_object *o, uint32_t motor, const void *p)
{
    (void)o;
    (void)motor;
    (void)p;
    return GI_NOTIMPL;
}
static void PE_MS_ABI device_rumble(struct gi_object *o, const void *p)
{
    (void)o;
    (void)p;
}
static void PE_MS_ABI device_sync(struct gi_object *o, bool enabled)
{
    (void)o;
    (void)enabled;
}
static void PE_MS_ABI device_noop(struct gi_object *o)
{
    (void)o;
}
static int32_t PE_MS_ABI device_report(struct gi_object *o, uint32_t id, uint32_t kind, void **out)
{
    (void)o;
    (void)id;
    (void)kind;
    if (out)
        *out = NULL;
    return GI_NOTIMPL;
}
static int32_t PE_MS_ABI device_feature(struct gi_object *o, uint32_t id, void **out)
{
    (void)o;
    (void)id;
    if (out)
        *out = NULL;
    return GI_NOTIMPL;
}
static int32_t PE_MS_ABI device_send(struct gi_object *o, void *p)
{
    (void)o;
    (void)p;
    return GI_NOTIMPL;
}
static int32_t PE_MS_ABI device_reply(struct gi_object *o, void *p, void **out)
{
    (void)o;
    (void)p;
    if (out)
        *out = NULL;
    return GI_NOTIMPL;
}
static int32_t PE_MS_ABI device_ioctl(struct gi_object *o, uint32_t code, size_t ni, const void *in, size_t no, void *out, size_t *written)
{
    (void)o;
    (void)code;
    (void)ni;
    (void)in;
    (void)no;
    (void)out;
    if (written)
        *written = 0;
    return GI_NOTIMPL;
}
static bool PE_MS_ABI device_exclusive(struct gi_object *o, uint64_t timeout)
{
    (void)o;
    (void)timeout;
    return false;
}
#define M(x) ((raw_method)(x))
static const raw_method device_vtable[] = {
    M(query), M(addref), M(release), M(device_info), M(device_status), M(device_battery),
    M(device_ff), M(device_motor), M(device_gain), M(device_haptic), M(device_rumble),
    M(device_sync), M(device_noop), M(device_noop), M(device_report), M(device_feature),
    M(device_send), M(device_send), M(device_reply), M(device_ioctl), M(device_exclusive), M(device_noop)};

/* The SDL thread publishes state transitions into a bounded history. Guest
 * readings are reference-counted immutable objects, never pointers to the ring. */
struct sample {
    uint64_t seq, time;
    struct gi_pad_state pad;
};
struct gi_reading {
    struct gi_object base;
    struct sample value;
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct sample history[GI_HISTORY];
static uint64_t newest;
static atomic_uint current_reading_calls;
static atomic_uint_fast64_t last_logged_reading_sequence;
static atomic_uint last_guest_buttons;
static atomic_uint_fast64_t last_guest_sequence;
static atomic_bool autoplay_video_finished;
static atomic_bool autoplay_video_started;
static atomic_uint autoplay_video_duration_ms;
static atomic_bool autoplay_started;
static atomic_uint autoplay_buttons;
static struct gi_pad_state latest_host_pad;

static void sleep_milliseconds(long milliseconds)
{
    struct timespec delay = {
        .tv_sec = milliseconds / 1000,
        .tv_nsec = (milliseconds % 1000) * 1000000,
    };

    while (nanosleep(&delay, &delay) != 0 && errno == EINTR) {
    }
}

static uint64_t latest_host_sequence(void)
{
    pthread_mutex_lock(&lock);
    uint64_t sequence = newest;
    pthread_mutex_unlock(&lock);

    return sequence;
}

static bool wait_for_guest_buttons(uint32_t buttons, uint64_t after_sequence)
{
    uint64_t deadline = now_us() + 2000000u;

    while (now_us() < deadline) {
        uint64_t sequence = atomic_load_explicit(&last_guest_sequence, memory_order_acquire);
        unsigned observed_buttons = atomic_load_explicit(&last_guest_buttons, memory_order_acquire);

        if (sequence > after_sequence && observed_buttons == buttons)
            return true;

        sleep_milliseconds(10);
    }

    uint64_t sequence = atomic_load_explicit(&last_guest_sequence, memory_order_acquire);
    unsigned observed_buttons = atomic_load_explicit(&last_guest_buttons, memory_order_acquire);

    return sequence > after_sequence && observed_buttons == buttons;
}

static bool autoplay_tap(uint32_t buttons)
{
    log_info("GameInput autoplay: injecting buttons %#x", buttons);

    uint64_t sequence = latest_host_sequence();
    gameinput_host_set_autoplay_buttons(buttons);

    if (!wait_for_guest_buttons(buttons, sequence)) {
        log_warn("GameInput autoplay: guest did not read button state %#x", buttons);
        gameinput_host_set_autoplay_buttons(0);

        return false;
    }

    log_info("GameInput autoplay: guest observed buttons %#x", buttons);
    sleep_milliseconds(250);
    gameinput_host_set_autoplay_buttons(0);
    sleep_milliseconds(350);
    return true;
}

static void *autoplay_startup(void *unused)
{
    (void)unused;

    while (atomic_load_explicit(&current_reading_calls, memory_order_relaxed) < 20)
        sleep_milliseconds(10);

    log_info("GameInput autoplay: account picker ready; pressing A");

    if (!autoplay_tap(GI_A))
        return NULL;

    uint64_t video_wait_started = now_us();
    while (!atomic_load_explicit(&autoplay_video_started, memory_order_acquire)) {
        if (now_us() - video_wait_started > 120000000u) {
            log_warn("GameInput autoplay: timed out waiting for the intro video to start");

            return NULL;
        }

        sleep_milliseconds(20);
    }

    unsigned duration_ms = atomic_load_explicit(&autoplay_video_duration_ms, memory_order_relaxed);
    uint64_t video_end_deadline = now_us() + ((uint64_t)duration_ms + 30000u) * 1000u;
    log_info("GameInput autoplay: intro video is about %u seconds", duration_ms / 1000);

    while (!atomic_load_explicit(&autoplay_video_finished, memory_order_acquire)) {
        if (now_us() > video_end_deadline) {
            log_warn("GameInput autoplay: intro video did not report completion");

            return NULL;
        }

        sleep_milliseconds(50);
    }

    log_info("GameInput autoplay: intro video ended; advancing setup screens");

    /* Each A tap advances one observed onboarding page; wait for GameInput to
     * sample and release every tap so adjacent screens cannot swallow input. */
    for (unsigned i = 0; i < 5; i++) {
        if (!autoplay_tap(GI_A))
            return NULL;
    }

    if (!autoplay_tap(GI_DOWN))
        return NULL;

    log_info("GameInput autoplay: photosensitivity notice; waiting five seconds");
    sleep_milliseconds(5000);

    if (!autoplay_tap(GI_DOWN))
        return NULL;

    if (!autoplay_tap(GI_A))
        return NULL;

    /* The legal screen uses focus navigation: toggle each checkbox, then
     * move focus to Confirm and activate it. */
    if (!autoplay_tap(GI_A))
        return NULL;

    if (!autoplay_tap(GI_DOWN))
        return NULL;

    /* Accept Terms of Service, then move to the enabled confirmation button. */
    if (!autoplay_tap(GI_A))
        return NULL;

    if (!autoplay_tap(GI_DOWN))
        return NULL;

    if (!autoplay_tap(GI_A))
        return NULL;

    /* The game presents one more Continue prompt after consent and loading. */
    sleep_milliseconds(2000);

    log_info("GameInput autoplay: activating the post-setup Continue prompt");

    if (!autoplay_tap(GI_A))
        return NULL;

    log_info("GameInput autoplay: startup inputs sent");

    return NULL;
}

static void start_autoplay_if_requested(void)
{
    const char *enabled = getenv("LOADER_AUTOPLAY");

    if (!enabled || strcmp(enabled, "1") != 0)
        return;

    bool expected = false;

    if (!atomic_compare_exchange_strong(&autoplay_started, &expected, true))
        return;

    pthread_t thread;
    int error = pthread_create(&thread, NULL, autoplay_startup, NULL);

    if (error != 0) {
        atomic_store(&autoplay_started, false);
        log_err("GameInput autoplay: cannot start input sequence (%d)", error);

        return;
    }

    pthread_detach(thread);
    log_info("GameInput autoplay: enabled; waiting for game input polling");
}

/* Called by the Bink patch when the intro stream opens and closes. */
void gameinput_host_autoplay_video_started(uint32_t frames, uint32_t rate, uint32_t rate_div)
{
    if (atomic_load_explicit(&autoplay_video_started, memory_order_acquire))
        return;

    uint64_t duration_ms = rate ? ((uint64_t)frames * rate_div * 1000u) / rate : 0;
    if (duration_ms > 120000u)
        duration_ms = 120000u;
    atomic_store_explicit(&autoplay_video_duration_ms, (unsigned)duration_ms, memory_order_relaxed);
    atomic_store_explicit(&autoplay_video_started, true, memory_order_release);
    log_info("GameInput autoplay: Bink intro opened (%u frames at %u/%u)", frames, rate, rate_div);
}

void gameinput_host_autoplay_video_finished(uint32_t decoded_frames)
{
    atomic_store_explicit(&autoplay_video_finished, true, memory_order_release);
    log_info("GameInput autoplay: Bink intro closed (%u decoded frames)", decoded_frames);
}

static void ensure_history_locked(void)
{
    if (!newest) {
        newest = 1;
        history[1] = (struct sample){.seq = 1, .time = now_us()};
    }
}

static void publish_pad_locked(const struct gi_pad_state *pad)
{
    ensure_history_locked();

    if (memcmp(&history[newest % GI_HISTORY].pad, pad, sizeof(*pad))) {
        uint64_t t = now_us();
        uint64_t prev = history[newest % GI_HISTORY].time;

        if (t <= prev)
            t = prev + 1;

        ++newest;
        history[newest % GI_HISTORY] = (struct sample){newest, t, *pad};
        log_info("GameInput host: seq=%" PRIu64 " buttons=%#x sticks=[%.2f %.2f %.2f %.2f] triggers=[%.1f %.1f]", newest, pad->buttons, pad->lx, pad->ly, pad->rx, pad->ry, pad->lt, pad->rt);
    }
}

void gameinput_host_set_autoplay_buttons(uint32_t buttons)
{
    pthread_mutex_lock(&lock);
    atomic_store_explicit(&autoplay_buttons, buttons, memory_order_release);

    struct gi_pad_state effective = latest_host_pad;
    effective.buttons |= buttons;
    publish_pad_locked(&effective);

    pthread_mutex_unlock(&lock);
}

void gameinput_host_publish(const struct gi_pad_state *pad)
{
    if (!pad)
        return;

    pthread_mutex_lock(&lock);
    latest_host_pad = *pad;

    struct gi_pad_state effective = *pad;
    effective.buttons |= atomic_load_explicit(&autoplay_buttons, memory_order_acquire);
    publish_pad_locked(&effective);

    pthread_mutex_unlock(&lock);
}
static struct gi_reading *new_reading(const struct sample *s)
{
    struct gi_reading *r = malloc(sizeof(*r));
    if (r) {
        r->base.vtable = reading_vtable;
        atomic_init(&r->base.refs, 1);
        r->value = *s;
    }
    return r;
}
static uint32_t PE_MS_ABI reading_kind(struct gi_reading *r)
{
    (void)r;
    return GI_PAD_KIND | GI_UI_NAV_KIND;
}

static uint64_t PE_MS_ABI reading_seq(struct gi_reading *r, uint32_t kind)
{
    return kind & (GI_PAD_KIND | GI_UI_NAV_KIND) ? r->value.seq : 0;
}

static uint64_t PE_MS_ABI reading_time(struct gi_reading *r)
{
    return r->value.time;
}
static void PE_MS_ABI reading_device(struct gi_reading *r, void **out)
{
    (void)r;
    if (out) {
        addref(&device);
        *out = &device;
    }
}
static bool PE_MS_ABI reading_report(struct gi_reading *r, void **out)
{
    (void)r;
    if (out)
        *out = NULL;
    return false;
}
static uint32_t PE_MS_ABI reading_count_zero(struct gi_reading *r)
{
    (void)r;
    return 0;
}
static uint32_t PE_MS_ABI reading_array_zero(struct gi_reading *r, uint32_t n, void *out)
{
    (void)r;
    (void)n;
    (void)out;
    return 0;
}
static bool PE_MS_ABI reading_unsupported(struct gi_reading *r, void *out)
{
    (void)r;
    (void)out;
    return false;
}

static void acknowledge_guest_reading(const struct gi_reading *reading)
{
    atomic_store_explicit(&last_guest_buttons,
                          reading->value.pad.buttons,
                          memory_order_release);
    atomic_store_explicit(&last_guest_sequence,
                          reading->value.seq,
                          memory_order_release);

    uint64_t previous = atomic_exchange_explicit(&last_logged_reading_sequence,
                                                 reading->value.seq,
                                                 memory_order_relaxed);

    if (previous != reading->value.seq)
        log_info("GameInput guest read: seq=%" PRIu64 " buttons=%#x",
                 reading->value.seq,
                 reading->value.pad.buttons);
}

static bool PE_MS_ABI reading_pad(struct gi_reading *r, struct gi_pad_state *out)
{
    if (!out)
        return false;

    *out = r->value.pad;
    acknowledge_guest_reading(r);

    static atomic_uint calls;
    unsigned n = atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed) + 1;

    if (n <= 8 || !(n & (n - 1)))
        log_info("GameInput: GetGamepadState seq=%" PRIu64 " buttons=%#x calls=%u", r->value.seq, out->buttons, n);

    return true;
}

/* UI navigation is a separate logical view of the same GameInput reading. */
static bool PE_MS_ABI reading_ui_navigation(struct gi_reading *r,
                                            struct gi_ui_navigation_state *out)
{
    if (!out)
        return false;

    uint32_t pad = r->value.pad.buttons;
    uint32_t buttons = 0;

    if (pad & GI_MENU)
        buttons |= GI_UI_NAV_MENU;

    if (pad & GI_VIEW)
        buttons |= GI_UI_NAV_VIEW;

    if (pad & GI_A)
        buttons |= GI_UI_NAV_ACCEPT;

    if (pad & GI_B)
        buttons |= GI_UI_NAV_CANCEL;

    if (pad & GI_UP)
        buttons |= GI_UI_NAV_UP;

    if (pad & GI_DOWN)
        buttons |= GI_UI_NAV_DOWN;

    if (pad & GI_LEFT)
        buttons |= GI_UI_NAV_LEFT;

    if (pad & GI_RIGHT)
        buttons |= GI_UI_NAV_RIGHT;

    if (r->value.pad.ry > 0.5f)
        buttons |= GI_UI_NAV_SCROLL_UP;

    if (r->value.pad.ry < -0.5f)
        buttons |= GI_UI_NAV_SCROLL_DOWN;

    out->buttons = buttons;
    acknowledge_guest_reading(r);

    static atomic_uint calls;
    unsigned n = atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed) + 1;

    if (n <= 8 || !(n & (n - 1)))
        log_info("GameInput: GetUiNavigationState seq=%" PRIu64 " buttons=%#x calls=%u",
                 r->value.seq,
                 buttons,
                 n);

    return true;
}

static const raw_method reading_vtable[] = {
    M(query), M(addref), M(release), M(reading_kind), M(reading_seq), M(reading_time), M(reading_device), M(reading_report),
    M(reading_count_zero), M(reading_array_zero), M(reading_count_zero), M(reading_array_zero),
    M(reading_count_zero), M(reading_array_zero), M(reading_count_zero), M(reading_array_zero),
    M(reading_unsupported), M(reading_count_zero), M(reading_array_zero), M(reading_unsupported),
    M(reading_unsupported), M(reading_unsupported), M(reading_pad), M(reading_unsupported), M(reading_ui_navigation)};
_Static_assert(sizeof(reading_vtable) / sizeof(*reading_vtable) == 25, "v0 reading slots");

/* Never execute guest code from the native SDL thread (guest TLS/TEB).
 * Blocking enumeration is synchronous; async enumeration and reading callbacks
 * are cooperatively serviced on guest polling calls. No true async worker yet. */
typedef void(PE_MS_ABI *device_cb)(uint64_t, void *, void *, uint64_t, uint32_t, uint32_t);
typedef void(PE_MS_ABI *reading_cb)(uint64_t, void *, void *, bool);
struct subscription {
    uint64_t token, cursor;
    void *context;
    device_cb on_device;
    reading_cb on_reading;
    bool enabled, pending, running;
};
static struct subscription callbacks[GI_CALLBACKS];
static uint64_t next_token = 1;
static _Thread_local bool dispatching;
static _Thread_local uint64_t active_token;
static struct subscription *find_locked(uint64_t token)
{
    if (!token)
        return NULL;
    for (size_t i = 0; i < GI_CALLBACKS; i++)
        if (callbacks[i].token == token)
            return &callbacks[i];
    return NULL;
}
static struct subscription *register_locked(uint64_t *token)
{
    for (size_t i = 0; i < GI_CALLBACKS; i++)
        if (!callbacks[i].token) {
            struct subscription *s = &callbacks[i];
            *s = (struct subscription){.token = next_token++, .enabled = true, .cursor = newest};
            *token = s->token;
            return s;
        }
    return NULL;
}
static void finish_callback(uint64_t token)
{
    pthread_mutex_lock(&lock);
    struct subscription *s = find_locked(token);
    if (s) {
        s->running = false;
        if (!s->enabled)
            *s = (struct subscription){0};
    }
    pthread_mutex_unlock(&lock);
}
static void call_device(struct subscription s)
{
    bool was = dispatching;
    uint64_t previous = active_token;
    dispatching = true;
    active_token = s.token;
    log_info("GameInput: enumerate Xbox pad token=%" PRIu64, s.token);
    s.on_device(s.token, s.context, &device, now_us(), GI_CONNECTED, 0);
    active_token = previous;
    dispatching = was;
    finish_callback(s.token);
}
static void dispatch_pending(void)
{
    if (dispatching)
        return;
    dispatching = true;
    /* Bound the work per poll. Each subscription can consume its own cursor. */
    for (unsigned budget = 0; budget < 64; budget++) {
        struct subscription task = {0};
        struct sample value = {0};
        bool overrun = false;
        pthread_mutex_lock(&lock);
        ensure_history_locked();
        for (size_t i = 0; i < GI_CALLBACKS; i++) {
            struct subscription *s = &callbacks[i];
            if (!s->token || !s->enabled || s->running)
                continue;
            if (s->pending && s->on_device) {
                s->pending = false;
                s->running = true;
                task = *s;
                break;
            }
            if (s->on_reading && s->cursor < newest) {
                uint64_t oldest = newest >= GI_HISTORY ? newest - GI_HISTORY + 1 : 1;
                uint64_t seq = s->cursor + 1;
                if (seq < oldest) {
                    seq = oldest;
                    overrun = true;
                }
                value = history[seq % GI_HISTORY];
                s->cursor = seq;
                s->running = true;
                task = *s;
                break;
            }
        }
        pthread_mutex_unlock(&lock);
        if (!task.token)
            break;
        if (task.on_device) {
            call_device(task);
            continue;
        }
        struct gi_reading *r = new_reading(&value);
        if (r) {
            active_token = task.token;
            task.on_reading(task.token, task.context, r, overrun);
            active_token = 0;
            release(&r->base);
        }
        finish_callback(task.token);
    }
    dispatching = false;
}
static uint64_t PE_MS_ABI current_time(struct gi_object *o)
{
    (void)o;
    dispatch_pending();
    return now_us();
}
static bool matches(uint32_t kind, void *d)
{
    return (kind & (GI_PAD_KIND | GI_UI_NAV_KIND)) != 0 && (!d || d == &device);
}
static int32_t return_sample(uint32_t kind, void *d, void **out, struct gi_reading *ref, int direction)
{
    if (!out)
        return GI_PTR;
    *out = NULL;
    if (!matches(kind, d))
        return GI_READING_NOT_FOUND;
    dispatch_pending();
    pthread_mutex_lock(&lock);
    ensure_history_locked();
    uint64_t oldest = newest >= GI_HISTORY ? newest - GI_HISTORY + 1 : 1;
    uint64_t seq = newest;
    if (direction) {
        if (!ref || ref->base.vtable != reading_vtable) {
            pthread_mutex_unlock(&lock);
            return GI_READING_NOT_FOUND;
        }
        uint64_t previous = ref->value.seq;
        if (previous < oldest) {
            pthread_mutex_unlock(&lock);
            return GI_TOO_OLD;
        }
        if ((direction > 0 && previous >= newest) || (direction < 0 && previous <= oldest)) {
            pthread_mutex_unlock(&lock);
            return GI_READING_NOT_FOUND;
        }
        seq = direction > 0 ? previous + 1 : previous - 1;
    }
    struct sample s = history[seq % GI_HISTORY];
    pthread_mutex_unlock(&lock);
    struct gi_reading *r = new_reading(&s);
    if (!r)
        return GI_NOMEM;
    *out = r;
    return GI_OK;
}
static int32_t PE_MS_ABI current_reading(struct gi_object *o, uint32_t kind, void *d, void **out)
{
    (void)o;
    atomic_fetch_add_explicit(&current_reading_calls, 1, memory_order_relaxed);
    return return_sample(kind, d, out, NULL, 0);
}
static int32_t PE_MS_ABI next_reading(struct gi_object *o, struct gi_reading *r, uint32_t kind, void *d, void **out)
{
    (void)o;
    return return_sample(kind, d, out, r, 1);
}
static int32_t PE_MS_ABI previous_reading(struct gi_object *o, struct gi_reading *r, uint32_t kind, void *d, void **out)
{
    (void)o;
    return return_sample(kind, d, out, r, -1);
}
static int32_t PE_MS_ABI temporal_reading(struct gi_object *o, uint64_t time, void *d, void **out)
{
    (void)o;
    (void)time;
    (void)d;
    if (out)
        *out = NULL;
    return GI_NOTIMPL;
}
static int32_t PE_MS_ABI register_reading(struct gi_object *o, void *d, uint32_t kind, float threshold, void *ctx, reading_cb cb, uint64_t *token)
{
    (void)o;
    (void)threshold;
    if (!cb || !token)
        return GI_PTR;
    *token = 0;
    pthread_mutex_lock(&lock);
    ensure_history_locked();
    struct subscription *s = register_locked(token);
    if (s && matches(kind, d)) {
        s->context = ctx;
        s->on_reading = cb;
    }
    pthread_mutex_unlock(&lock);
    log_info("GameInput: RegisterReadingCallback kind=%#x token=%" PRIu64, kind, *token);
    return s ? GI_OK : GI_NOMEM;
}
static int32_t PE_MS_ABI register_device(struct gi_object *o, void *d, uint32_t kind, uint32_t status, uint32_t enumeration, void *ctx, device_cb cb, uint64_t *token)
{
    (void)o;
    if (!cb || !token)
        return GI_PTR;
    *token = 0;
    struct subscription task = {0};
    pthread_mutex_lock(&lock);
    ensure_history_locked();
    struct subscription *s = register_locked(token);
    if (s && matches(kind, d) && (status & GI_CONNECTED) && enumeration) {
        s->context = ctx;
        s->on_device = cb;
        if (enumeration == 2) {
            s->running = true;
            task = *s;
        } else
            s->pending = true;
    }
    pthread_mutex_unlock(&lock);
    log_info("GameInput: RegisterDeviceCallback kind=%#x status=%#x enum=%u token=%" PRIu64, kind, status, enumeration, *token);
    if (task.token)
        call_device(task);
    return s ? GI_OK : GI_NOMEM;
}
static int32_t ignored_callback(void *cb, uint64_t *token)
{
    if (!cb || !token)
        return GI_PTR;
    *token = 0;
    pthread_mutex_lock(&lock);
    struct subscription *s = register_locked(token);
    pthread_mutex_unlock(&lock);
    return s ? GI_OK : GI_NOMEM;
}
static int32_t PE_MS_ABI register_system(struct gi_object *o, void *d, uint32_t mask, void *ctx, void *cb, uint64_t *token)
{
    (void)o;
    (void)d;
    (void)mask;
    (void)ctx;
    return ignored_callback(cb, token);
}
static int32_t PE_MS_ABI register_keyboard(struct gi_object *o, void *d, void *ctx, void *cb, uint64_t *token)
{
    (void)o;
    (void)d;
    (void)ctx;
    return ignored_callback(cb, token);
}
static void PE_MS_ABI stop_callback(struct gi_object *o, uint64_t token)
{
    (void)o;
    if (token == UINT64_MAX)
        token = active_token;
    pthread_mutex_lock(&lock);
    struct subscription *s = find_locked(token);
    if (s)
        s->enabled = false;
    pthread_mutex_unlock(&lock);
}
static bool PE_MS_ABI unregister_callback(struct gi_object *o, uint64_t token, uint64_t timeout)
{
    (void)o;
    if (token == UINT64_MAX)
        token = active_token;
    uint64_t start = now_us();
    for (;;) {
        pthread_mutex_lock(&lock);
        struct subscription *s = find_locked(token);
        if (!s) {
            pthread_mutex_unlock(&lock);
            return true;
        }
        s->enabled = false;
        if (!s->running) {
            *s = (struct subscription){0};
            pthread_mutex_unlock(&lock);
            return true;
        }
        pthread_mutex_unlock(&lock);
        if (active_token == token)
            return true;
        if (timeout != UINT64_MAX && (now_us() - start) / 1000u >= timeout)
            return false;
        struct timespec delay = {.tv_nsec = 1000000};
        nanosleep(&delay, NULL);
    }
}
static int32_t PE_MS_ABI create_dispatcher(struct gi_object *o, void **out)
{
    (void)o;
    if (!out)
        return GI_PTR;
    *out = NULL;
    return GI_NOTIMPL;
}
static int32_t PE_MS_ABI find_id(struct gi_object *o, const void *id, void **out)
{
    (void)o;
    if (!out)
        return GI_PTR;
    *out = NULL;
    if (!id || memcmp(id, pad_info.id, 32))
        return GI_DEVICE_NOT_FOUND;
    addref(&device);
    *out = &device;
    return GI_OK;
}
static int32_t PE_MS_ABI find_platform(struct gi_object *o, const uint16_t *name, void **out)
{
    (void)o;
    (void)name;
    if (!out)
        return GI_PTR;
    *out = NULL;
    return GI_DEVICE_NOT_FOUND;
}
static void PE_MS_ABI focus_policy(struct gi_object *o, uint32_t policy)
{
    (void)o;
    (void)policy;
}
static const raw_method input_vtable[] = {
    M(query), M(addref), M(release), M(current_time), M(current_reading), M(next_reading), M(previous_reading), M(temporal_reading),
    M(register_reading), M(register_device), M(register_system), M(register_keyboard), M(stop_callback), M(unregister_callback),
    M(create_dispatcher), M(find_id), M(find_platform), M(focus_policy)};
#undef M
static int32_t PE_MS_ABI GameInputCreate(struct gi_object **out)
{
    if (!out)
        return GI_PTR;
    pthread_mutex_lock(&lock);
    ensure_history_locked();
    pthread_mutex_unlock(&lock);
    addref(&input);
    *out = &input;
    log_info("GameInputCreate: keyboard-backed Xbox gamepad, v0 discovery ABI");
    start_autoplay_if_requested();
    return GI_OK;
}
static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT_ORDINAL("GameInput.dll", 1, GameInputCreate, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};
IAT_PATCH_MODULE(exports);
