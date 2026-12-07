#define _GNU_SOURCE
/*
 * xapu.dll -- Linux software decoder and synchronous result queue.
 * ABI reference: xcl-dev/xcl, crates/xcl/src/hle/acphal.rs (XApu section):
 * https://github.com/xcl-dev/xcl/blob/main/crates/xcl/src/hle/acphal.rs
 * Independent C implementation using the observed wire layouts.
 * All guest entry points use the Microsoft x64 ABI; libopus uses host ABI.
 * Build: -pthread -ldl (libopus.so.0 loaded at runtime).
 */
#include <dlfcn.h>
#include <limits.h>
#include <link.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"

#define XAPU_INVALID_ARGUMENT ((int32_t)UINT32_C(0x80070057))
#define XAPU_OUT_OF_MEMORY ((int32_t)UINT32_C(0x8007000e))
#define XAPU_NOT_IMPLEMENTED ((int32_t)UINT32_C(0x80004001))
#define XAPU_NO_RESULTS ((int32_t)UINT32_C(0x8ac81001))
#define XAPU_ACTIVATE 1u
#define XAPU_DEACTIVATE 2u
#define XAPU_PROCESS 3u
#define XAPU_DEINTERLEAVED 4u
#define XAPU_READY_EVENT 8u
#define XAPU_NOTIFY 1u
#define XAPU_MAX_PACKET_FRAMES 5760u /* 120 ms at 48 kHz */

/* Current inspected XCL main returns pending length in both count outputs.
 * Set to 1 to follow the cumulative-counter correction proposed upstream. */
#ifndef XAPU_CUMULATIVE_COUNTS
#define XAPU_CUMULATIVE_COUNTS 0
#endif

struct __attribute__((packed)) xapu_connect_input {
    uint32_t process, streams, commands_per_stream, data_bytes;
    uint32_t frames_per_output, options;
};
struct __attribute__((packed)) xapu_connect_output {
    void *data, *ready;
};
struct __attribute__((packed)) xapu_command {
    uint32_t kind, stream, sequence, options;
    void *context;
};
struct __attribute__((packed)) xapu_activate {
    struct xapu_command id;
    uint32_t channels;
};
struct __attribute__((packed)) xapu_process {
    struct xapu_command id;
    float ramp, pitch;
    uint32_t first_frame, frames, input_bytes;
    const void *input;
    uint32_t output_bytes;
    void *output;
};
struct __attribute__((packed)) xapu_result {
    struct xapu_command id;
    uint32_t state;
    uint64_t state_data, time;
    int32_t error;
    uint32_t frames, output_bytes;
    void *output;
    float pitch;
    uint32_t input_bytes;
    const void *input;
};
_Static_assert(sizeof(void *) == 8, "x64 only");
_Static_assert(sizeof(struct xapu_connect_input) == 24, "connect input ABI");
_Static_assert(sizeof(struct xapu_connect_output) == 16, "connect output ABI");
_Static_assert(sizeof(struct xapu_command) == 24, "command ABI");
_Static_assert(sizeof(struct xapu_activate) == 28, "activate prefix ABI");
_Static_assert(sizeof(struct xapu_process) == 64, "process ABI");
_Static_assert(offsetof(struct xapu_process, input) == 44, "input pointer ABI");
_Static_assert(offsetof(struct xapu_process, output) == 56, "output pointer ABI");
_Static_assert(sizeof(struct xapu_result) == 80, "result ABI");
_Static_assert(offsetof(struct xapu_result, output) == 56, "result output ABI");
_Static_assert(offsetof(struct xapu_result, input) == 72, "result input ABI");

/* No libopus development headers or link-time dependency required. */
typedef struct OpusDecoder OpusDecoder;
static struct {
    void *library;
    OpusDecoder *(*create)(int32_t, int, int *);
    void (*destroy)(OpusDecoder *);
    int (*decode)(OpusDecoder *, const unsigned char *, int32_t, float *, int, int);
    int (*ctl)(OpusDecoder *, int, ...);
} opus;
static pthread_once_t opus_once = PTHREAD_ONCE_INIT;

static void load_opus(void)
{
    opus.library = dlopen("libopus.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!opus.library)
        opus.library = dlopen("libopus.so", RTLD_NOW | RTLD_LOCAL);
    if (opus.library) {
        opus.create = __extension__ (__typeof__(opus.create))dlsym(opus.library, "opus_decoder_create");
        opus.destroy = __extension__ (__typeof__(opus.destroy))dlsym(opus.library, "opus_decoder_destroy");
        opus.decode = __extension__ (__typeof__(opus.decode))dlsym(opus.library, "opus_decode_float");
        opus.ctl = __extension__ (__typeof__(opus.ctl))dlsym(opus.library, "opus_decoder_ctl");
        if (opus.create && opus.destroy && opus.decode && opus.ctl) {
            log_info("xapu: native libopus available");
            return;
        }
        dlclose(opus.library);
        memset(&opus, 0, sizeof(opus));
    }
    log_warn("xapu: libopus unavailable; decoder will return silence");
}

/* Reuse the loader's existing event handle type, not an eventfd masquerading
 * as a Windows HANDLE. Even RTLD_LOCAL patch DSOs can be inspected by handle.
 * The loader must retain those modules for the lifetime of the guest. */
struct event_api {
    void *(PE_MS_ABI *create)(void *, int32_t, int32_t, const void *);
    void *(PE_MS_ABI *create_ex)(void *, const void *, uint32_t, uint32_t);
    int32_t (PE_MS_ABI *set)(void *);
    int32_t (PE_MS_ABI *close)(void *);
};
static int find_event_exports(struct dl_phdr_info *info, size_t size, void *opaque)
{
    (void)size;
    struct event_api *api = opaque;
    if (!info->dlpi_name || !*info->dlpi_name)
        return 0;
    void *dso = dlopen(info->dlpi_name, RTLD_LAZY | RTLD_NOLOAD);
    if (!dso)
        return 0;
    const struct iat_patch_module *module = dlsym(dso, IAT_PATCH_MODULE_SYMBOL);
    if (module && module->abi_version == IAT_PATCH_MODULE_ABI_VERSION && module->exports) {
        for (const struct iat_patch_export *e = module->exports; e->dll_name; ++e) {
            if (!e->api_name || !e->target || e->level == IAT_PATCH_ERROR_STUB)
                continue;
            if (!api->create && (!strcmp(e->api_name, "CreateEventW") || !strcmp(e->api_name, "CreateEventA")))
                api->create = (void *(PE_MS_ABI *)(void *, int32_t, int32_t, const void *))e->target;
            else if (!api->create_ex && (!strcmp(e->api_name, "CreateEventExW") || !strcmp(e->api_name, "CreateEventExA")))
                api->create_ex = (void *(PE_MS_ABI *)(void *, const void *, uint32_t, uint32_t))e->target;
            else if (!api->set && !strcmp(e->api_name, "SetEvent"))
                api->set = (int32_t (PE_MS_ABI *)(void *))e->target;
            else if (!api->close && !strcmp(e->api_name, "CloseHandle"))
                api->close = (int32_t (PE_MS_ABI *)(void *))e->target;
        }
    }
    dlclose(dso);
    return (api->create || api->create_ex) && api->set && api->close;
}

struct xapu_stream {
    OpusDecoder *decoder;
    unsigned channels;
    int active;
};
struct xapu_pending {
    struct xapu_result result;
    struct xapu_pending *next;
};
struct xapu_connection {
    struct xapu_connection *next;
    struct xapu_stream *streams;
    uint32_t stream_count, frames_per_output, options;
    void *data, *ready;
    size_t data_size;
    struct event_api events;
    struct xapu_pending *head, *tail;
    uint32_t pending, enqueued, dequeued;
    uint64_t packets, errors, frames, silent, unknown;
};
/* Serialize access including disconnect, so stale handles cannot be
 * dereferenced while another guest thread destroys a connection. */
static pthread_mutex_t xapu_lock = PTHREAD_MUTEX_INITIALIZER;
static struct xapu_connection *connections;

static struct xapu_connection *lookup(void *handle)
{
    for (struct xapu_connection *x = connections; x; x = x->next)
        if (x == handle)
            return x;
    return NULL;
}

static void *allocate_data(uint32_t bytes, size_t *mapped_size)
{
    if (!bytes)
        return NULL;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || page > 65536 || 65536 % page)
        return NULL;
    size_t p = (size_t)page;
    size_t length = ((size_t)bytes + p - 1) / p * p;
    size_t reserve = length + 65536;
    void *raw = mmap(NULL, reserve, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED)
        return NULL;
    uintptr_t start = (uintptr_t)raw;
    uintptr_t aligned = (start + 65535) & ~(uintptr_t)65535;
    size_t prefix = aligned - start;
    size_t suffix = reserve - prefix - length;
    if (prefix)
        munmap(raw, prefix);
    if (suffix)
        munmap((void *)(aligned + length), suffix);
    *mapped_size = length;
    return (void *)aligned;
}

static void destroy_connection(struct xapu_connection *x)
{
    if (x->ready)
        x->events.close(x->ready);
    if (x->data)
        munmap(x->data, x->data_size);
    if (x->streams) {
        for (uint32_t i = 0; i < x->stream_count; ++i)
            if (x->streams[i].decoder)
                opus.destroy(x->streams[i].decoder);
        free(x->streams);
    }
    while (x->head) {
        struct xapu_pending *node = x->head;
        x->head = node->next;
        free(node);
    }
    free(x);
}

static int32_t PE_MS_ABI XApuConnect(const struct xapu_connect_input *input,
                                    struct xapu_connect_output *output,
                                    void **handle)
{
    if (!input || !output || !handle)
        PATCH_RETURN_ERROR(XAPU_INVALID_ARGUMENT);
    struct xapu_connect_input i;
    memcpy(&i, input, sizeof(i));
    memset(output, 0, sizeof(*output));
    void *empty = NULL;
    memcpy(handle, &empty, sizeof(empty));
    log_info("XApuConnect: process=%#x streams=%u per_stream=%u data=%#x frames=%u options=%#x",
             i.process, i.streams, i.commands_per_stream, i.data_bytes,
             i.frames_per_output, i.options);
    pthread_once(&opus_once, load_opus);
    struct xapu_connection *x = calloc(1, sizeof(*x));
    if (!x)
        PATCH_RETURN_ERROR(XAPU_OUT_OF_MEMORY);
    int32_t error = XAPU_OUT_OF_MEMORY;
    x->stream_count = i.streams ? i.streams : 1;
    x->frames_per_output = i.frames_per_output;
    x->options = i.options;
    x->streams = calloc(x->stream_count, sizeof(*x->streams));
    if (!x->streams)
        goto fail;
    for (uint32_t j = 0; j < x->stream_count; ++j)
        x->streams[j].channels = 2;
    if (i.data_bytes) {
        x->data = allocate_data(i.data_bytes, &x->data_size);
        if (!x->data)
            goto fail;
    }
    if (i.options & XAPU_READY_EVENT) {
        dl_iterate_phdr(find_event_exports, &x->events);
        if ((!x->events.create && !x->events.create_ex) || !x->events.set || !x->events.close) {
            log_warn("XApuConnect: option 8 requires CreateEvent(A/W/Ex), SetEvent and CloseHandle patches");
            error = XAPU_NOT_IMPLEMENTED;
            goto fail;
        }
        if (x->events.create)
            x->ready = x->events.create(NULL, 0, 0, NULL);
        else
            x->ready = x->events.create_ex(NULL, NULL, 0, 0x1f0003u);
        if (!x->ready || x->ready == (void *)(uintptr_t)-1) {
            x->ready = NULL;
            goto fail;
        }
    }
    pthread_mutex_lock(&xapu_lock);
    x->next = connections;
    connections = x;
    pthread_mutex_unlock(&xapu_lock);
    struct xapu_connect_output o = { .data = x->data, .ready = x->ready };
    memcpy(output, &o, sizeof(o));
    void *h = x;
    memcpy(handle, &h, sizeof(h));
    log_info("XApuConnect: handle=%p data=%p ready=%p", h, x->data, x->ready);
    return 0;
fail:
    destroy_connection(x);
    return error;
}

static int32_t PE_MS_ABI XApuDisconnect(void *handle)
{
    pthread_mutex_lock(&xapu_lock);
    struct xapu_connection **link = &connections;
    while (*link && *link != handle)
        link = &(*link)->next;
    struct xapu_connection *x = *link;
    if (!x) {
        pthread_mutex_unlock(&xapu_lock);
        PATCH_RETURN_ERROR(XAPU_INVALID_ARGUMENT);
    }
    *link = x->next;
    pthread_mutex_unlock(&xapu_lock);
    log_info("XApuDisconnect: handle=%p decoded=%llu errors=%llu frames=%llu silent=%llu",
             handle, (unsigned long long)x->packets, (unsigned long long)x->errors,
             (unsigned long long)x->frames, (unsigned long long)x->silent);
    destroy_connection(x);
    return 0;
}

static void activate(struct xapu_stream *s, unsigned channels)
{
    if (s->decoder && (s->channels != channels || opus.ctl(s->decoder, 4028) != 0)) {
        opus.destroy(s->decoder);
        s->decoder = NULL;
    }
    s->channels = channels;
    s->active = 1;
    if (!s->decoder && opus.create) {
        int error = 0;
        s->decoder = opus.create(48000, (int)channels, &error);
        if (!s->decoder)
            log_err("xapu: opus_decoder_create failed: %d", error);
    }
}

static void process_packet(struct xapu_connection *x, const struct xapu_process *p,
                           struct xapu_result *r)
{
    struct xapu_stream *s = p->id.stream < x->stream_count ? &x->streams[p->id.stream] : NULL;
    unsigned channels = s ? s->channels : x->streams[0].channels;
    uint32_t capacity = p->output_bytes / (channels * sizeof(float));
    uint32_t requested = p->frames ? p->frames : x->frames_per_output;
    if (!requested)
        requested = 960;
    if (requested > capacity)
        requested = capacity;
    if (!p->output)
        requested = 0;
    uint32_t written = requested;
    float samples[XAPU_MAX_PACKET_FRAMES * 2];
    int decoded = -1;
    if (requested && s && s->active && s->decoder && p->input &&
        p->input_bytes && p->input_bytes <= INT32_MAX) {
        decoded = opus.decode(s->decoder, p->input, (int32_t)p->input_bytes,
                              samples, XAPU_MAX_PACKET_FRAMES, 0);
        if (decoded < 0) {
            ++x->errors;
            if (x->errors <= 8)
                log_warn("xapu: opus decode error %d stream=%u input_bytes=%u",
                         decoded, p->id.stream, p->input_bytes);
        }
    }
    if (requested) {
        unsigned char *out = p->output;
        memset(out, 0, (size_t)requested * channels * sizeof(float));
        if (decoded > 0) {
            uint32_t skip = p->first_frame < (uint32_t)decoded ? p->first_frame : (uint32_t)decoded;
            written = (uint32_t)decoded - skip;
            if (written > requested)
                written = requested;
            const float *src = samples + (size_t)skip * channels;
            if ((x->options & XAPU_DEINTERLEAVED) && channels > 1) {
                for (unsigned c = 0; c < channels; ++c)
                    for (uint32_t f = 0; f < written; ++f)
                        memcpy(out + ((size_t)c * written + f) * sizeof(float),
                               &src[(size_t)f * channels + c], sizeof(float));
            } else {
                memcpy(out, src, (size_t)written * channels * sizeof(float));
            }
            ++x->packets;
            x->frames += written;
            if (x->packets == 1 || x->packets % 4096 == 0)
                log_info("xapu: decoded=%llu frames=%llu errors=%llu",
                         (unsigned long long)x->packets, (unsigned long long)x->frames,
                         (unsigned long long)x->errors);
        } else {
            ++x->silent;
        }
    }
    r->state = 3; /* output ready, more input requested */
    r->frames = written;
    r->output_bytes = written * channels * sizeof(float);
    r->output = p->output;
    r->pitch = p->pitch;
    r->input_bytes = p->input_bytes;
    r->input = p->input;
}

static int32_t PE_MS_ABI XApuEnqueueCommand(void *handle,
                                            const struct xapu_command *command,
                                            uint32_t *count)
{
    if (!command)
        PATCH_RETURN_ERROR(XAPU_INVALID_ARGUMENT);
    pthread_mutex_lock(&xapu_lock);
    struct xapu_connection *x = lookup(handle);
    if (!x) {
        pthread_mutex_unlock(&xapu_lock);
        PATCH_RETURN_ERROR(XAPU_INVALID_ARGUMENT);
    }
    if (x->pending == UINT32_MAX) {
        pthread_mutex_unlock(&xapu_lock);
        PATCH_RETURN_ERROR(XAPU_OUT_OF_MEMORY);
    }
    struct xapu_pending *node = calloc(1, sizeof(*node));
    if (!node) {
        pthread_mutex_unlock(&xapu_lock);
        PATCH_RETURN_ERROR(XAPU_OUT_OF_MEMORY);
    }
    struct xapu_result *r = &node->result;
    memcpy(&r->id, command, sizeof(r->id));
    r->pitch = 1.0f;
    uint32_t stream = r->id.stream;
    switch (r->id.kind) {
    case XAPU_ACTIVATE: {
        struct xapu_activate a;
        memcpy(&a, command, sizeof(a));
        if (stream < x->stream_count)
            activate(&x->streams[stream], a.channels == 1 ? 1 : 2);
        else
            log_warn("xapu: Activate unknown stream %u", stream);
        log_dbg("xapu: Activate stream=%u channels=%u", stream, a.channels);
        break;
    }
    case XAPU_DEACTIVATE:
        if (stream < x->stream_count)
            x->streams[stream].active = 0;
        log_dbg("xapu: Deactivate stream=%u", stream);
        break;
    case XAPU_PROCESS: {
        struct xapu_process p;
        memcpy(&p, command, sizeof(p));
        process_packet(x, &p, r);
        break;
    }
    default:
        /* XCL acknowledges unknown command kinds; this is not execution. */
        if (++x->unknown <= 16)
            log_warn("xapu: acknowledging unknown command %#x stream=%u", r->id.kind, stream);
        break;
    }
    if (x->tail)
        x->tail->next = node;
    else
        x->head = node;
    x->tail = node;
    ++x->pending;
    ++x->enqueued;
    uint32_t n = XAPU_CUMULATIVE_COUNTS ? x->enqueued : x->pending;
    if (count)
        memcpy(count, &n, sizeof(n));
    if (x->ready && (r->id.options & XAPU_NOTIFY) && !x->events.set(x->ready))
        log_err("xapu: SetEvent failed for %p", x->ready);
    pthread_mutex_unlock(&xapu_lock);
    return 0;
}

static int32_t PE_MS_ABI XApuDequeueResult(void *handle, struct xapu_result *result)
{
    if (!result)
        PATCH_RETURN_ERROR(XAPU_INVALID_ARGUMENT);
    pthread_mutex_lock(&xapu_lock);
    struct xapu_connection *x = lookup(handle);
    if (!x) {
        pthread_mutex_unlock(&xapu_lock);
        PATCH_RETURN_ERROR(XAPU_INVALID_ARGUMENT);
    }
    struct xapu_pending *node = x->head;
    if (!node) {
        pthread_mutex_unlock(&xapu_lock);
        return XAPU_NO_RESULTS;
    }
    x->head = node->next;
    if (!x->head)
        x->tail = NULL;
    --x->pending;
    ++x->dequeued;
    memcpy(result, &node->result, sizeof(*result));
    free(node);
    pthread_mutex_unlock(&xapu_lock);
    return 0;
}

static uint32_t PE_MS_ABI XApuGetResultCount(void *handle, uint32_t *total)
{
    pthread_mutex_lock(&xapu_lock);
    struct xapu_connection *x = lookup(handle);
    uint32_t pending = x ? x->pending : 0;
    if (x && total) {
        uint32_t n = XAPU_CUMULATIVE_COUNTS ? x->dequeued : pending;
        memcpy(total, &n, sizeof(n));
    }
    pthread_mutex_unlock(&xapu_lock);
    return pending;
}

/* XCL's additional export; capacity reporting is synthetic. */
static int32_t PE_MS_ABI XApuGetUtilization(uint32_t a, uint32_t b, uint32_t *utilization)
{
    (void)a;
    (void)b;
    if (!utilization)
        PATCH_RETURN_ERROR(XAPU_INVALID_ARGUMENT);
    const uint32_t values[2] = {256, 256};
    memcpy(utilization, values, sizeof(values));
    return 0;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("xapu.dll", "XApuConnect", XApuConnect, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xapu.dll", "XApuDisconnect", XApuDisconnect, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xapu.dll", "XApuEnqueueCommand", XApuEnqueueCommand, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xapu.dll", "XApuDequeueResult", XApuDequeueResult, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xapu.dll", "XApuGetResultCount", XApuGetResultCount, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("xapu.dll", "XApuGetUtilization", XApuGetUtilization, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};
IAT_PATCH_MODULE(exports);
