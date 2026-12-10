#define _GNU_SOURCE
#include <stdint.h>
#include <sys/random.h>
#include <errno.h>
#include <stdio.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <dlfcn.h>
#include <link.h>
#include <math.h>
#include <unistd.h>
#include <SDL3/SDL.h>

#include <iat_patch.h>
#include <host.h>
#include <log.h>
#include "patch_diagnostics.h"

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

#define OK ((int32_t)0)
#define FALSE_HR ((int32_t)1)
#define INVALID ((int32_t)0x80070057u)
#define NOINTERFACE ((int32_t)0x80004002u)
#define NOTIMPL ((int32_t)0x80004001u)
#define OOM ((int32_t)0x8007000eu)
#define NOTFOUND ((int32_t)0x80070490u)
#define ORDER ((int32_t)0x88890101u)
#define STATIC_UNAVAILABLE ((int32_t)0x8889010bu)
#define ALREADY_ACTIVE ((int32_t)0x8889010cu)
#define FRAMES 480u
#define RATE 48000u
#define STATIC_MASK 0x3fffeu
#define V(f) ((uintptr_t)(f))

/* Native x64 Windows GUID representation. */
#define GUID(n, a, b, c, ...) static const struct guid n = {a, b, c, {__VA_ARGS__}}
GUID(iid_unknown, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46);
GUID(clsid_enum, 0xbcde0395, 0xe52f, 0x467c, 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e);
GUID(iid_enum, 0xa95664d2, 0x9614, 0x4f35, 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6);
GUID(iid_collection, 0x0bd7a1be, 0x7a1a, 0x44db, 0x83, 0x97, 0xcc, 0x53, 0x92, 0x38, 0x7b, 0x5e);
GUID(iid_device, 0xd666063f, 0x1587, 0x4e43, 0x81, 0xf1, 0xb9, 0x48, 0xe8, 0x07, 0x36, 0x3f);
GUID(iid_client, 0x1cb9ad4c, 0xdbfa, 0x4c32, 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2);
GUID(iid_spatial, 0xbbf8e066, 0xaaaa, 0x49be, 0x9a, 0x4d, 0xfd, 0x2a, 0x85, 0x8e, 0xa2, 0x7f);
GUID(iid_formats, 0xdcdaa858, 0x895a, 0x4a22, 0xa5, 0xeb, 0x67, 0xbd, 0xa5, 0x06, 0x09, 0x6d);
GUID(iid_stream, 0xbab5f473, 0xb423, 0x477b, 0x85, 0xf5, 0xb5, 0xa3, 0x32, 0xa0, 0x41, 0x53);
GUID(iid_stream_base, 0xfeaaf403, 0xc1d8, 0x450d, 0xaa, 0x05, 0xe0, 0xcc, 0xee, 0x75, 0x02, 0xa8);
GUID(iid_object, 0xdde28967, 0x521b, 0x46e5, 0x8f, 0x00, 0xbd, 0x6f, 0x2b, 0xc8, 0xab, 0x1d);
GUID(iid_object_base, 0xcce0b8f2, 0x8d4d, 0x4efb, 0xa8, 0xcf, 0x3d, 0x6e, 0xcf, 0x1c, 0x30, 0xe0);
GUID(subtype_float, 3, 0, 0x0010, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71);

static int eq(const void *a, const struct guid *b)
{
    return a && !memcmp(a, b, 16);
}

struct __attribute__((packed)) wave_format {
    uint16_t tag, channels;
    uint32_t rate, bytes_per_second;
    uint16_t align, bits, extra;
};

struct __attribute__((packed)) wave_ext {
    struct wave_format f;
    uint16_t valid_bits;
    uint32_t channel_mask;
    struct guid subtype;
};
_Static_assert(sizeof(struct wave_format) == 18, "WAVEFORMATEX ABI");
_Static_assert(sizeof(struct wave_ext) == 40, "WAVEFORMATEXTENSIBLE ABI");
static struct wave_format object_format = {3, 1, RATE, RATE * 4, 4, 32, 0};
struct activation_params {
    const struct wave_format *format;
    uint32_t mask, min_dynamic, max_dynamic, category;
    void *event, *notify;
};

struct propvariant_blob {
    uint16_t vt, r1, r2, r3;
    uint32_t size, padding;
    const void *data;
};
_Static_assert(sizeof(struct activation_params) == 40 &&
                   offsetof(struct activation_params, event) == 24,
               "activation ABI");
_Static_assert(sizeof(struct propvariant_blob) == 24 &&
                   offsetof(struct propvariant_blob, data) == 16,
               "PROPVARIANT ABI");

struct com {
    const uintptr_t *vtable;
    atomic_uint refs;
    const struct guid *iid;
    void (*destroy)(struct com *);
};

static void init_com(struct com *o, const uintptr_t *v, const struct guid *iid, void (*destroy)(struct com *))
{
    o->vtable = v;
    atomic_init(&o->refs, 1);
    o->iid = iid;
    o->destroy = destroy;
}

static uint32_t PE_MS_ABI addref(struct com *o)
{
    return atomic_fetch_add(&o->refs, 1) + 1;
}

static uint32_t PE_MS_ABI release(struct com *o)
{
    uint32_t n = atomic_fetch_sub(&o->refs, 1) - 1;
    if (!n) {
        if (o->destroy)
            o->destroy(o);
        else
            free(o);
    }
    return n;
}

static int32_t PE_MS_ABI query(struct com *o, const void *iid, void **out)
{
    if (!out)
        return INVALID;
    *out = NULL;
    if (!eq(iid, &iid_unknown) && !eq(iid, o->iid) &&
        !(o->iid == &iid_stream && eq(iid, &iid_stream_base)) &&
        !(o->iid == &iid_object && eq(iid, &iid_object_base)))
        return NOINTERFACE;
    addref(o);
    *out = o;
    return OK;
}

#define BASE V(query), V(addref), V(release)
static int32_t PE_MS_ABI unimplemented(struct com *o)
{
    (void)o;
    log_warn("audio COM: unsupported method");
    return NOTIMPL;
}

static int32_t make_com(const uintptr_t *v, const struct guid *iid, void **out)
{
    if (!out)
        return INVALID;
    *out = NULL;
    struct com *o = calloc(1, sizeof(*o));
    if (!o)
        return OOM;
    init_com(o, v, iid, NULL);
    *out = o;
    return OK;
}

static const uintptr_t enum_vt[8], collection_vt[5], device_vt[7], client_vt[15], spatial_vt[11],
    formats_vt[5], stream_vt[11], object_vt[9];

/* Single permanent render endpoint. No hotplug notifications are generated. */
static const uint16_t endpoint_id[] = {
    'L', 'o', 'a', 'd', 'e', 'r', '-', 'N', 'u', 'l', 'l', '-', 'R', 'e', 'n', 'd', 'e', 'r', 0};
struct collection {
    struct com base;
    uint32_t count;
};

static int32_t PE_MS_ABI enum_endpoints(struct com *o, uint32_t flow, uint32_t state, void **out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = NULL;
    if (flow > 2 || !state || (state & ~15u))
        return INVALID;
    struct collection *c = calloc(1, sizeof(*c));
    if (!c)
        return OOM;
    init_com(&c->base, collection_vt, &iid_collection, NULL);
    c->count = (flow != 1 && (state & 1)) ? 1 : 0;
    *out = c;
    log_info("audio: EnumAudioEndpoints flow=%u state=%#x count=%u", flow, state, c->count);
    return OK;
}

static int32_t PE_MS_ABI default_endpoint(struct com *o, uint32_t flow, uint32_t role, void **out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = NULL;
    if (flow > 1 || role > 2)
        return INVALID;
    if (flow == 1)
        return NOTFOUND;
    log_info("audio: GetDefaultAudioEndpoint render role=%u", role);
    return make_com(device_vt, &iid_device, out);
}

static int32_t PE_MS_ABI get_device(struct com *o, const uint16_t *id, void **out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = NULL;
    if (!id)
        return INVALID;
    for (size_t i = 0; i < sizeof(endpoint_id) / 2; i++) {
        if (id[i] != endpoint_id[i])
            return NOTFOUND;
    }
    return make_com(device_vt, &iid_device, out);
}

static int32_t PE_MS_ABI notifications(struct com *o, void *cb)
{
    (void)o;
    return cb ? OK : INVALID;
}

static int32_t PE_MS_ABI collection_count(struct collection *c, uint32_t *out)
{
    if (!out)
        return INVALID;
    *out = c->count;
    return OK;
}

static int32_t PE_MS_ABI collection_item(struct collection *c, uint32_t i, void **out)
{
    if (!out)
        return INVALID;
    *out = NULL;
    if (i >= c->count)
        return INVALID;
    return make_com(device_vt, &iid_device, out);
}

static int32_t PE_MS_ABI device_activate(struct com *o, const void *iid, uint32_t context, const void *params, void **out)
{
    (void)o;
    (void)context;
    (void)params;
    if (!out)
        return INVALID;
    *out = NULL;
    if (eq(iid, &iid_client)) {
        log_info("audio: Activate IAudioClient");
        return make_com(client_vt, &iid_client, out);
    }
    if (eq(iid, &iid_spatial)) {
        log_info("audio: Activate ISpatialAudioClient");
        return make_com(spatial_vt, &iid_spatial, out);
    }
    log_warn("audio: unsupported IMMDevice::Activate IID");
    return NOINTERFACE;
}

static int32_t PE_MS_ABI device_properties(struct com *o, uint32_t mode, void **out)
{
    (void)o;
    (void)mode;
    if (!out)
        return INVALID;
    *out = NULL;
    return NOTIMPL;
}

static int32_t PE_MS_ABI device_id(struct com *o, uint16_t **out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = malloc(sizeof(endpoint_id));
    if (!*out)
        return OOM;
    memcpy(*out, endpoint_id, sizeof(endpoint_id));
    return OK;
}

static int32_t PE_MS_ABI device_state(struct com *o, uint32_t *out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = 1;
    return OK;
}

static int32_t PE_MS_ABI mix_format(struct com *o, struct wave_format **out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = NULL;
    struct wave_ext *f = calloc(1, sizeof(*f));
    if (!f)
        return OOM;
    f->f = (struct wave_format){0xfffe, 2, RATE, RATE * 8, 8, 32, 22};
    f->valid_bits = 32;
    f->channel_mask = 3;
    f->subtype = subtype_float;
    *out = &f->f;
    return OK;
}

static int format_supported(const struct wave_format *f)
{
    return f && f->tag == 3 && f->channels == 1 && f->rate == RATE && f->align == 4 &&
           f->bits == 32 && f->bytes_per_second == RATE * 4;
}

static int32_t PE_MS_ABI format_count(struct com *o, uint32_t *out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = 1;
    return OK;
}

/* Stable format pointer, valid throughout the module lifetime. */
static int32_t PE_MS_ABI format_get(struct com *o, uint32_t i, struct wave_format **out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = NULL;
    if (i)
        return INVALID;
    *out = &object_format;
    return OK;
}

static int32_t PE_MS_ABI spatial_formats(struct com *o, void **out)
{
    (void)o;
    return make_com(formats_vt, &iid_formats, out);
}

static int32_t PE_MS_ABI spatial_mask(struct com *o, uint32_t *out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = STATIC_MASK;
    return OK;
}

static int32_t PE_MS_ABI spatial_dynamic(struct com *o, uint32_t *out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = 0;
    return OK;
}

static int32_t PE_MS_ABI spatial_frames(struct com *o, const struct wave_format *f, uint32_t *out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = 0;
    if (!format_supported(f))
        return INVALID;
    *out = FRAMES;
    return OK;
}

static int32_t PE_MS_ABI spatial_support(struct com *o, const struct wave_format *f)
{
    (void)o;
    return format_supported(f) ? OK : (int32_t)0x88890008u;
}

static int32_t PE_MS_ABI spatial_position(struct com *o, uint32_t type, float *x, float *y, float *z)
{
    (void)o;
    (void)type;
    if (!x || !y || !z)
        return INVALID;
    *x = *y = *z = 0;
    return NOTIMPL;
}

/* Resolve the same Windows event implementation used by xapu.c. */
typedef int32_t(PE_MS_ABI *set_event_fn)(void *);
static int find_set_event(struct dl_phdr_info *info, size_t size, void *opaque)
{
    (void)size;
    set_event_fn *out = opaque;
    if (!info->dlpi_name || !*info->dlpi_name)
        return 0;
    void *dso = dlopen(info->dlpi_name, RTLD_LAZY | RTLD_NOLOAD);
    if (!dso)
        return 0;
    const struct iat_patch_module *mod = dlsym(dso, IAT_PATCH_MODULE_SYMBOL);
    if (mod && mod->abi_version == IAT_PATCH_MODULE_ABI_VERSION && mod->exports) {
        for (const struct iat_patch_export *e = mod->exports; e->dll_name; ++e) {
            if (e->api_name && e->target && e->level != IAT_PATCH_ERROR_STUB &&
                !strcmp(e->api_name, "SetEvent")) {
                *out = (set_event_fn)e->target;
                break;
            }
        }
    }
    dlclose(dso);
    return *out != NULL;
}
struct stream;
struct audio_object {
    struct com base;
    struct stream *stream;
    struct audio_object *next;
    uint32_t type, valid_frames;
    int active, requested, eos;
    float volume, position[3];
    float samples[FRAMES];
};

struct stream {
    struct com base;
    pthread_mutex_t lock;
    pthread_t worker;
    atomic_bool running;
    int worker_valid, updating;
    uint32_t mask;
    void *event;
    set_event_fn set_event;
    struct audio_object *objects;
    uint64_t periods, samples, nonzero, nonfinite;
    double sum_sq;
    float peak;
    FILE *capture;
    SDL_AudioStream *playback;
    bool playback_started;
    uint64_t playback_dropped, playback_errors;
};

/* SDL3 is loaded dynamically so the COM patch does not need a new link rule.
 * Keep the library and its audio-subsystem reference for the process lifetime;
 * the window module may independently own the video subsystem. */
#define AUDIO_API_LIST(X)          \
    X(SDL_InitSubSystem)           \
    X(SDL_GetError)                \
    X(SDL_OpenAudioDeviceStream)   \
    X(SDL_DestroyAudioStream)      \
    X(SDL_GetAudioStreamQueued)    \
    X(SDL_PutAudioStreamData)      \
    X(SDL_ResumeAudioStreamDevice) \
    X(SDL_GetCurrentAudioDriver)

static struct {
    void *library;
    atomic_bool ready;
#define AUDIO_DECLARE(name) __typeof__(&name) name;
    AUDIO_API_LIST(AUDIO_DECLARE)
#undef AUDIO_DECLARE
} audio_sdl;

/* Only invoked on the loader's host main thread, like window initialization. */
static void audio_sdl_initialize(void *opaque)
{
    (void)opaque;
    if (audio_sdl.ready)
        return;
    if (!audio_sdl.library) {
        audio_sdl.library = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!audio_sdl.library)
            audio_sdl.library = dlopen("libSDL3.so", RTLD_NOW | RTLD_LOCAL);
        if (!audio_sdl.library) {
            log_warn("audio: SDL3 unavailable: %s", dlerror());
            return;
        }
#define AUDIO_LOAD(name)                                                                            \
    do {                                                                                            \
        audio_sdl.name = __extension__(__typeof__(audio_sdl.name)) dlsym(audio_sdl.library, #name); \
        if (!audio_sdl.name) {                                                                      \
            log_warn("audio: missing SDL3 symbol %s", #name);                                       \
            dlclose(audio_sdl.library);                                                             \
            audio_sdl.library = NULL;                                                               \
            return;                                                                                 \
        }                                                                                           \
    } while (0);
        AUDIO_API_LIST(AUDIO_LOAD)
#undef AUDIO_LOAD
    }
    if (!audio_sdl.SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        log_warn("audio: SDL3 initialization failed: %s", audio_sdl.SDL_GetError());
        return;
    }
    audio_sdl.ready = true;
    log_info("audio: SDL3 initialized, driver=%s", audio_sdl.SDL_GetCurrentAudioDriver());
}
#undef AUDIO_API_LIST

#define PLAYBACK_PERIOD_BYTES (FRAMES * 2u * sizeof(float))
#define PLAYBACK_PRIME_BYTES (3u * PLAYBACK_PERIOD_BYTES)
#define PLAYBACK_LIMIT_BYTES (8u * PLAYBACK_PERIOD_BYTES)

/* Called before the event worker starts, with no stream lock held. */
static void playback_open(struct stream *s)
{
    const char *disabled = getenv("LOADER_AUDIO_DISABLE");
    if (disabled && !strcmp(disabled, "1"))
        return;
    if (!host_main_thread_invoke(audio_sdl_initialize, NULL, true) || !audio_sdl.ready) {
        log_warn("audio: SDL3 unavailable; continuing with null output");
        return;
    }
    const SDL_AudioSpec spec = {
        .format = SDL_AUDIO_F32,
        .channels = 2,
        .freq = RATE,
    };
    s->playback = audio_sdl.SDL_OpenAudioDeviceStream(
        SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    s->playback_started = false;
    s->playback_dropped = s->playback_errors = 0;
    if (!s->playback) {
        log_warn("audio: cannot open SDL3 playback: %s", audio_sdl.SDL_GetError());
        return;
    }
    log_info("audio: SDL3 playback opened, float32 stereo %u Hz mask=%#x", RATE, s->mask);
}

/* Caller holds the stream lock. Destroying the convenience stream also closes
 * its logical playback device. No SDL callback ever accesses guest objects. */
static void playback_close(struct stream *s)
{
    if (s->playback) {
        audio_sdl.SDL_DestroyAudioStream(s->playback);
        s->playback = NULL;
    }
    s->playback_started = false;
}

/* Static speaker masks, not WAVEFORMATEXTENSIBLE channel-mask values.
 * Stereo is exact; other supported static layouts are approximately downmixed. */
static void stereo_weights(uint32_t type, double *left, double *right)
{
    *left = *right = 0;
    switch (type) {
    case 0x2:
        *left = 1;
        break; /* front left */
    case 0x4:
        *right = 1;
        break; /* front right */
    case 0x8:
        *left = *right = 0.70710678;
        break; /* center */
    case 0x10:
        *left = *right = 0.25;
        break; /* LFE */
    case 0x20:
    case 0x80:
    case 0x200:
    case 0x800:
    case 0x2000:
    case 0x8000:
        *left = 0.70710678;
        break;
    case 0x40:
    case 0x100:
    case 0x400:
    case 0x1000:
    case 0x4000:
    case 0x10000:
        *right = 0.70710678;
        break;
    case 0x20000:
        *left = *right = 0.5;
        break; /* back center */
    }
}

static void playback_mix(struct stream *s, float stereo[FRAMES][2])
{
    double mix[FRAMES][2] = {0};
    for (struct audio_object *a = s->objects; a; a = a->next) {
        if (!a->active || !a->requested)
            continue;
        double left, right;
        stereo_weights(a->type, &left, &right);
        left *= a->volume;
        right *= a->volume;
        uint32_t n = a->valid_frames < FRAMES ? a->valid_frames : FRAMES;
        for (uint32_t i = 0; i < n; ++i) {
            float x = a->samples[i];
            if (!isfinite(x))
                continue;
            mix[i][0] += (double)x * left;
            mix[i][1] += (double)x * right;
        }
    }
    for (unsigned i = 0; i < FRAMES; ++i)
        for (unsigned c = 0; c < 2; ++c) {
            double x = mix[i][c];
            stereo[i][c] = (float)(x > 1.0 ? 1.0 : x < -1.0 ? -1.0
                                                            : x);
        }
}

/* Called from EndUpdatingAudioObjects with the lock held. SDL copies the
 * interleaved PCM; the guest can immediately reuse its mono buffers. */
static void playback_period(struct stream *s)
{
    if (!s->playback)
        return;
    int queued = audio_sdl.SDL_GetAudioStreamQueued(s->playback);
    if (queued < 0)
        goto error;
    /* Avoid unbounded latency if the guest submits faster than the device. */
    if ((unsigned)queued > PLAYBACK_LIMIT_BYTES - PLAYBACK_PERIOD_BYTES) {
        if (++s->playback_dropped == 1 || s->playback_dropped % 100 == 0)
            log_warn("audio: SDL3 queue full, dropped periods=%llu queued=%d",
                     (unsigned long long)s->playback_dropped, queued);
        /* A paused device must still get a chance to resume after a failure. */
    } else {
        float stereo[FRAMES][2];
        playback_mix(s, stereo);
        if (!audio_sdl.SDL_PutAudioStreamData(s->playback, stereo, sizeof(stereo)))
            goto error;
        queued += sizeof(stereo);
    }
    if (!s->playback_started && (unsigned)queued >= PLAYBACK_PRIME_BYTES) {
        if (!audio_sdl.SDL_ResumeAudioStreamDevice(s->playback))
            goto error;
        s->playback_started = true;
        log_info("audio: SDL3 playback started, queued=%d bytes", queued);
    }
    return;
error:
    if (++s->playback_errors == 1 || s->playback_errors % 100 == 0)
        log_warn("audio: SDL3 playback error: %s", audio_sdl.SDL_GetError());
}

/* Optional capture of the raw submitted stereo PCM, before volume scaling.
 * A separate file per stream avoids mixing unrelated streams. Missing channels
 * are zero-filled; each successful EndUpdatingAudioObjects contributes FRAMES.
 * No RIFF header: the file remains usable if the process is interrupted. */
static void capture_open(struct stream *s)
{
    const char *enabled = getenv("LOADER_AUDIO_DUMP");
    if (!enabled || strcmp(enabled, "1"))
        return;
    if (s->mask != 0x6) {
        log_warn("audio: stereo capture skipped for mask=%#x", s->mask);
        return;
    }
    char path[] = "audio-XXXXXX.f32le";
    int fd = mkstemps(path, 6);
    if (fd < 0) {
        log_warn("audio: cannot create capture: %s", strerror(errno));
        return;
    }
    s->capture = fdopen(fd, "wb");
    if (!s->capture) {
        int err = errno;
        close(fd);
        unlink(path);
        log_warn("audio: cannot open capture: %s", strerror(err));
        return;
    }
    log_info("audio: capture %s (f32le stereo %u Hz, raw pre-volume)", path, RATE);
}

/* Called with the stream lock held, before any EOS changes or buffer clearing. */
static void capture_period(struct stream *s)
{
    if (!s->capture)
        return;
    float stereo[FRAMES][2] = {0};
    for (struct audio_object *a = s->objects; a; a = a->next) {
        if (!a->active || !a->requested)
            continue;
        unsigned channel;
        if (a->type == 0x2)
            channel = 0;
        else if (a->type == 0x4)
            channel = 1;
        else
            continue;
        uint32_t n = a->valid_frames < FRAMES ? a->valid_frames : FRAMES;
        for (uint32_t i = 0; i < n; ++i)
            memcpy(&stereo[i][channel], &a->samples[i], sizeof(float));
    }
    if (fwrite(stereo, sizeof(stereo[0]), FRAMES, s->capture) != FRAMES ||
        fflush(s->capture) != 0) {
        log_warn("audio: capture write failed; disabling capture");
        fclose(s->capture);
        s->capture = NULL;
    }
}

static void *audio_worker(void *arg)
{
    struct stream *s = arg;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    while (atomic_load(&s->running)) {
        if (!s->set_event(s->event)) {
            log_err("audio: SetEvent failed handle=%p", s->event);
            atomic_store(&s->running, 0);
            break;
        }
        next.tv_nsec += 10000000L;
        if (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec++;
        }
        int rc;
        do {
            rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        } while (rc == EINTR);
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > next.tv_sec ||
            (now.tv_sec == next.tv_sec && now.tv_nsec - next.tv_nsec > 10000000L))
            next = now;
    }
    return NULL;
}

/* Start/stop and COM lifetime are serialized by the guest in this backend.
 * The guest owns EventHandle and must keep it valid until Stop/Release. */
static int32_t PE_MS_ABI stream_stop(struct stream *s)
{
    atomic_store(&s->running, 0);
    if (s->worker_valid) {
        pthread_join(s->worker, NULL);
        s->worker_valid = 0;
    }
    pthread_mutex_lock(&s->lock);
    s->updating = 0;
    playback_close(s);
    pthread_mutex_unlock(&s->lock);
    return OK;
}

static int32_t PE_MS_ABI stream_start(struct stream *s)
{
    if (atomic_load(&s->running))
        return OK;
    if (s->worker_valid) {
        pthread_join(s->worker, NULL);
        s->worker_valid = 0;
    }
    /* A previous event-worker failure may have left a playback stream open. */
    pthread_mutex_lock(&s->lock);
    playback_close(s);
    pthread_mutex_unlock(&s->lock);
    playback_open(s);
    atomic_store(&s->running, 1);
    if (pthread_create(&s->worker, NULL, audio_worker, s)) {
        atomic_store(&s->running, 0);
        pthread_mutex_lock(&s->lock);
        playback_close(s);
        pthread_mutex_unlock(&s->lock);
        return (int32_t)0x80004005u;
    }
    s->worker_valid = 1;
    log_info("audio: spatial stream started, %u frames at %u Hz", FRAMES, RATE);
    return OK;
}

static void destroy_stream(struct com *o)
{
    struct stream *s = (void *)o;
    stream_stop(s);
    if (s->capture)
        fclose(s->capture);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static int32_t PE_MS_ABI stream_reset(struct stream *s)
{
    if (atomic_load(&s->running))
        return (int32_t)0x8889010au;
    pthread_mutex_lock(&s->lock);
    s->updating = 0;
    for (struct audio_object *a = s->objects; a; a = a->next) {
        a->requested = 0;
        a->eos = 0;
        a->valid_frames = FRAMES;
        memset(a->samples, 0, sizeof(a->samples));
    }
    pthread_mutex_unlock(&s->lock);
    return OK;
}

static int32_t PE_MS_ABI stream_available(struct stream *s, uint32_t *out)
{
    (void)s;
    if (!out)
        return INVALID;
    *out = 0;
    return OK;
}

static int32_t PE_MS_ABI stream_service(struct stream *s, const void *iid, void **out)
{
    (void)s;
    (void)iid;
    if (!out)
        return INVALID;
    *out = NULL;
    return NOINTERFACE;
}

static int32_t PE_MS_ABI stream_begin(struct stream *s, uint32_t *count, uint32_t *frames)
{
    if (!count || !frames)
        return INVALID;
    *count = *frames = 0;
    pthread_mutex_lock(&s->lock);
    if (!atomic_load(&s->running) || s->updating) {
        pthread_mutex_unlock(&s->lock);
        return ORDER;
    }
    s->updating = 1;
    *frames = FRAMES;
    for (struct audio_object *a = s->objects; a; a = a->next) {
        a->requested = 0;
        a->valid_frames = FRAMES;
        memset(a->samples, 0, sizeof(a->samples));
    }
    pthread_mutex_unlock(&s->lock);
    return OK;
}

static int32_t PE_MS_ABI stream_end(struct stream *s)
{
    pthread_mutex_lock(&s->lock);
    if (!s->updating) {
        pthread_mutex_unlock(&s->lock);
        return ORDER;
    }
    capture_period(s);
    playback_period(s);
    for (struct audio_object *a = s->objects; a; a = a->next) {
        if (a->active && a->requested) {
            for (uint32_t i = 0; i < a->valid_frames; i++) {
                float x = a->samples[i];
                ++s->samples;
                if (!isfinite(x)) {
                    ++s->nonfinite;
                    continue;
                }
                if (x != 0)
                    ++s->nonzero;
                float p = x < 0 ? -x : x;
                if (p > s->peak)
                    s->peak = p;
                s->sum_sq += (double)x * x;
            }
        }
        if (a->eos)
            a->active = 0;
    }
    s->updating = 0;
    ++s->periods;
    if (s->periods == 1 || s->periods % 100 == 0) {
        double rms = s->samples ? s->sum_sq / (double)s->samples : 0;
        __asm__("sqrtsd %0,%0" : "+x"(rms));
        log_info("audio: consumed periods=%llu samples=%llu nonzero=%llu nonfinite=%llu peak=%.6f rms=%.6f",
                 (unsigned long long)s->periods,
                 (unsigned long long)s->samples,
                 (unsigned long long)s->nonzero,
                 (unsigned long long)s->nonfinite,
                 (double)s->peak,
                 rms);
        s->samples = s->nonzero = s->nonfinite = 0;
        s->peak = 0;
        s->sum_sq = 0;
    }
    pthread_mutex_unlock(&s->lock);
    return OK;
}

static void destroy_object(struct com *o)
{
    struct audio_object *a = (void *)o;
    struct stream *s = a->stream;
    pthread_mutex_lock(&s->lock);
    struct audio_object **p = &s->objects;
    while (*p && *p != a)
        p = &(*p)->next;
    if (*p)
        *p = a->next;
    pthread_mutex_unlock(&s->lock);
    free(a);
    release(&s->base);
}

static int32_t PE_MS_ABI stream_object(struct stream *s, uint32_t type, void **out)
{
    if (!out)
        return INVALID;
    *out = NULL;
    if (!type || (type & (type - 1)) || !(type & s->mask))
        return STATIC_UNAVAILABLE;
    pthread_mutex_lock(&s->lock);
    if (!s->updating) {
        pthread_mutex_unlock(&s->lock);
        return ORDER;
    }
    for (struct audio_object *a = s->objects; a; a = a->next)
        if (a->type == type && a->active) {
            pthread_mutex_unlock(&s->lock);
            return ALREADY_ACTIVE;
        }
    struct audio_object *a = calloc(1, sizeof(*a));
    if (!a) {
        pthread_mutex_unlock(&s->lock);
        return OOM;
    }
    init_com(&a->base, object_vt, &iid_object, destroy_object);
    addref(&s->base);
    a->stream = s;
    a->type = type;
    a->active = 1;
    a->volume = 1;
    a->valid_frames = FRAMES;
    a->next = s->objects;
    s->objects = a;
    *out = a;
    pthread_mutex_unlock(&s->lock);
    log_info("audio: ActivateSpatialAudioObject type=%#x", type);
    return OK;
}

static int32_t PE_MS_ABI object_buffer(struct audio_object *a, uint8_t **buf, uint32_t *bytes)
{
    if (!buf || !bytes)
        return INVALID;
    *buf = NULL;
    *bytes = 0;
    struct stream *s = a->stream;
    pthread_mutex_lock(&s->lock);
    if (!s->updating || !a->active) {
        pthread_mutex_unlock(&s->lock);
        return ORDER;
    }
    a->requested = 1;
    *buf = (uint8_t *)a->samples;
    *bytes = sizeof(a->samples);
    pthread_mutex_unlock(&s->lock);
    return OK;
}

static int32_t PE_MS_ABI object_eos(struct audio_object *a, uint32_t frames)
{
    if (frames > FRAMES)
        return INVALID;
    pthread_mutex_lock(&a->stream->lock);
    if (!a->stream->updating || !a->active) {
        pthread_mutex_unlock(&a->stream->lock);
        return ORDER;
    }
    a->eos = 1;
    a->valid_frames = frames;
    pthread_mutex_unlock(&a->stream->lock);
    return OK;
}

static int32_t PE_MS_ABI object_active(struct audio_object *a, int32_t *out)
{
    if (!out)
        return INVALID;
    pthread_mutex_lock(&a->stream->lock);
    *out = a->active;
    pthread_mutex_unlock(&a->stream->lock);
    return OK;
}

static int32_t PE_MS_ABI object_type(struct audio_object *a, uint32_t *out)
{
    if (!out)
        return INVALID;
    *out = a->type;
    return OK;
}

static int32_t PE_MS_ABI object_position(struct audio_object *a, float x, float y, float z)
{
    pthread_mutex_lock(&a->stream->lock);
    a->position[0] = x;
    a->position[1] = y;
    a->position[2] = z;
    pthread_mutex_unlock(&a->stream->lock);
    return OK;
}

static int32_t PE_MS_ABI object_volume(struct audio_object *a, float v)
{
    if (!isfinite(v) || v < 0)
        return INVALID;
    pthread_mutex_lock(&a->stream->lock);
    a->volume = v;
    pthread_mutex_unlock(&a->stream->lock);
    return OK;
}

static int valid_activation(const struct propvariant_blob *p)
{
    if (!p || p->vt != 65 || p->size != sizeof(struct activation_params) || !p->data)
        return 0;
    const struct activation_params *a = p->data;
    return format_supported(a->format) && a->mask && !(a->mask & ~STATIC_MASK) &&
           a->min_dynamic == 0 && a->max_dynamic == 0 && a->event;
}

static int32_t PE_MS_ABI spatial_available(struct com *o,
                                           const void *iid,
                                           const struct propvariant_blob *p)
{
    (void)o;
    if (!eq(iid, &iid_stream))
        return NOINTERFACE;
    return valid_activation(p) ? OK : INVALID;
}

static int32_t PE_MS_ABI spatial_activate(struct com *o,
                                          const struct propvariant_blob *p,
                                          const void *iid,
                                          void **out)
{
    (void)o;
    if (!out)
        return INVALID;
    *out = NULL;
    if (!eq(iid, &iid_stream))
        return NOINTERFACE;
    if (!valid_activation(p)) {
        log_err(
            "audio: unsupported spatial activation vt=%u size=%u", p ? p->vt : 0, p ? p->size : 0);
        return INVALID;
    }
    const struct activation_params *a = p->data;
    struct stream *s = calloc(1, sizeof(*s));
    if (!s)
        return OOM;
    dl_iterate_phdr(find_set_event, &s->set_event);
    if (!s->set_event) {
        free(s);
        log_err("audio: SetEvent patch missing");
        return NOTIMPL;
    }
    if (pthread_mutex_init(&s->lock, NULL)) {
        free(s);
        return OOM;
    }
    init_com(&s->base, stream_vt, &iid_stream, destroy_stream);
    atomic_init(&s->running, 0);
    s->mask = a->mask;
    s->event = a->event;
    capture_open(s);
    *out = s;
    log_info("audio: ActivateSpatialAudioStream mask=%#x event=%p category=%u rate=%u",
             a->mask,
             a->event,
             a->category,
             a->format->rate);
    return OK;
}

static const uintptr_t enum_vt[8] = {
    BASE,
    V(enum_endpoints),
    V(default_endpoint),
    V(get_device),
    V(notifications),
    V(notifications)};
static const uintptr_t collection_vt[5] = {
    BASE,
    V(collection_count),
    V(collection_item)};
static const uintptr_t device_vt[7] = {
    BASE,
    V(device_activate),
    V(device_properties),
    V(device_id),
    V(device_state)};
/* Only GetMixFormat is implemented for the ordinary WASAPI client. */
static const uintptr_t client_vt[15] = {
    BASE,
    V(unimplemented),
    V(unimplemented),
    V(unimplemented),
    V(unimplemented),
    V(unimplemented),
    V(mix_format),
    V(unimplemented),
    V(unimplemented),
    V(unimplemented),
    V(unimplemented),
    V(unimplemented),
    V(unimplemented)};
static const uintptr_t spatial_vt[11] = {
    BASE,
    V(spatial_position),
    V(spatial_mask),
    V(spatial_dynamic),
    V(spatial_formats),
    V(spatial_frames),
    V(spatial_support),
    V(spatial_available),
    V(spatial_activate)};
static const uintptr_t formats_vt[5] = {
    BASE,
    V(format_count),
    V(format_get)};
static const uintptr_t stream_vt[11] = {
    BASE,
    V(stream_available),
    V(stream_service),
    V(stream_start),
    V(stream_stop),
    V(stream_reset),
    V(stream_begin),
    V(stream_end),
    V(stream_object)};
static const uintptr_t object_vt[9] = {
    BASE,
    V(object_buffer),
    V(object_eos),
    V(object_active),
    V(object_type),
    V(object_position),
    V(object_volume)};

static int32_t PE_MS_ABI co_create_instance(const void *clsid, void *outer, uint32_t context, const void *iid, void **out)
{
    if (!out)
        return INVALID;
    *out = NULL;
    if (!clsid || !iid || outer)
        return INVALID;
    if (!eq(clsid, &clsid_enum))
        return (int32_t)0x80040154u;
    if (!eq(iid, &iid_enum) && !eq(iid, &iid_unknown))
        return NOINTERFACE;
    log_info("CoCreateInstance: virtual MMDeviceEnumerator context=%#x", context);
    return make_com(enum_vt, &iid_enum, out);
}

static void PE_MS_ABI co_task_mem_free(void *p)
{
    free(p);
}

static void *PE_MS_ABI co_task_mem_alloc(size_t n)
{
    return malloc(n ? n : 1);
}

static _Thread_local uint32_t com_init_count, com_apartment;
static __attribute__((sysv_abi, noipa)) int32_t host_com_initialize_ex(void *reserved,
                                                                       uint32_t flags)
{
    if (reserved || (flags & ~0xeu))
        return INVALID;
    uint32_t apartment = flags & 2;
    int32_t result;
    if (com_init_count && com_apartment != apartment)
        result = (int32_t)0x80010106u;
    else if (com_init_count == UINT32_MAX)
        result = (int32_t)0x8000ffffu;
    else {
        result = com_init_count ? FALSE_HR : OK;
        com_apartment = apartment;
        ++com_init_count;
    }
    log_info("CoInitializeEx: flags=%#x apartment=%s count=%u HRESULT=%#x",
             flags,
             apartment ? "STA" : "MTA",
             com_init_count,
             (unsigned)result);
    return result;
}

static int32_t PE_MS_ABI com_initialize_ex(void *r, uint32_t f)
{
    return host_com_initialize_ex(r, f);
}

static void PE_MS_ABI com_uninitialize(void)
{
    if (com_init_count && !--com_init_count)
        com_apartment = 0;
}

static int32_t PE_MS_ABI co_create_guid(uint8_t *out)
{
    if (!out)
        return INVALID;
    uint8_t b[16];
    size_t off = 0;
    while (off < sizeof(b)) {
        ssize_t n = getrandom(b + off, sizeof(b) - off, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return (int32_t)0x80004005u;
        off += (size_t)n;
    }
    b[7] = (b[7] & 15) | 0x40;
    b[8] = (b[8] & 63) | 0x80;
    memcpy(out, b, 16);
    return OK;
}

static int32_t PE_MS_ABI string_from_guid2(const uint8_t *g, uint16_t *out, int32_t count)
{
    if (!g || !out || count < 39)
        return 0;
    char text[39];
    int n = snprintf(text,
                     sizeof(text),
                     "{%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                     g[3],
                     g[2],
                     g[1],
                     g[0],
                     g[5],
                     g[4],
                     g[7],
                     g[6],
                     g[8],
                     g[9],
                     g[10],
                     g[11],
                     g[12],
                     g[13],
                     g[14],
                     g[15]);
    if (n != 38)
        return 0;
    for (int i = 0; i <= n; i++)
        out[i] = (uint8_t)text[i];
    return n + 1;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "CoCreateInstance", co_create_instance, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "CoInitializeEx", com_initialize_ex, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "CoUninitialize", com_uninitialize, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "CoCreateGuid", co_create_guid, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "StringFromGUID2", string_from_guid2, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "CoTaskMemFree", co_task_mem_free, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-com-l1-1-0.dll", "CoTaskMemAlloc", co_task_mem_alloc, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};
IAT_PATCH_MODULE(exports);
