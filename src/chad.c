#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>

#include <iat_patch.h>
#include "patch_diagnostics.h"

#define S_OK                           ((int32_t)0x00000000)
#define E_POINTER                      ((int32_t)0x80004003)
#define E_INVALIDARG                   ((int32_t)0x80070057)
#define E_OUTOFMEMORY                  ((int32_t)0x8007000e)

#define XDSP_E_NO_DEVICE_RESOURCES     ((int32_t)0x8ac810a2)
#define XDSP_E_NOT_ALL_DEACTIVATED     ((int32_t)0x8ac810a4)

/*
 * Reverse-engineered guest structures.
 */

struct xdsp_activation_parameters {
    uint32_t kind;
    uint32_t options;
    uint32_t frames;
    uint32_t channels;
    uint32_t impulse_response_length;
    const float *impulse_response;
} __attribute__((packed));

struct xdsp_status {
    _Atomic uint32_t submitted;
    _Atomic uint32_t completed;
    _Atomic uint32_t first_failed;
    _Atomic int32_t result;
};

struct xdsp_command {
    float gains[2];
    const float *input;
    float *output;
    uint64_t reserved;
};

_Static_assert(sizeof(struct xdsp_status) == 0x10,
               "Invalid XDsp status layout");

_Static_assert(sizeof(struct xdsp_activation_parameters) == 0x1c,
               "Invalid XDsp activation layout");

_Static_assert(sizeof(struct xdsp_command) == 0x20,
               "Invalid XDsp command layout");

_Static_assert(offsetof(struct xdsp_command, output) == 0x10,
               "Invalid XDsp output offset");

/*
 * Host-side objects.
 */

struct xdsp_client {
    void *memory;
    uint32_t memory_size;
    uint32_t impulse_response_limit;
    uint32_t max_streams;
    uint32_t channel_config;
    uint32_t active_streams;

    struct xdsp_client *next;
};

struct xdsp_stream {
    struct xdsp_client *client;

    uint32_t kind;
    uint32_t options;
    uint32_t frames;
    uint32_t channels;

    struct xdsp_status status;

    struct xdsp_stream *next;
};

static pthread_mutex_t dsp_lock = PTHREAD_MUTEX_INITIALIZER;

static struct xdsp_client *clients;
static struct xdsp_stream *streams;

/*
 * These helpers must be called with dsp_lock held.
 *
 * Handles are validated against our object lists instead of
 * dereferencing arbitrary guest-provided pointers.
 */

static struct xdsp_client *find_client(void *handle)
{
    for (struct xdsp_client *c = clients; c; c = c->next) {
        if ((void *)c == handle)
            return c;
    }

    return NULL;
}

static struct xdsp_stream *find_stream(void *handle)
{
    for (struct xdsp_stream *s = streams; s; s = s->next) {
        if ((void *)s == handle)
            return s;
    }

    return NULL;
}

/*
 * Establish a connection to the virtual DSP.
 *
 * The guest owns the supplied backing memory.
 * We neither modify nor free it.
 */

static int32_t PE_MS_ABI XDspConnectWithMaximumStreamLimit(
    void *memory,
    uint32_t memory_size,
    uint32_t impulse_response_limit,
    uint32_t max_streams,
    uint32_t channel_config,
    void **out_client)
{
    if (!out_client)
        PATCH_RETURN_ERROR(E_POINTER);

    *out_client = NULL;

    if (!memory || !memory_size || !max_streams)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    struct xdsp_client *client = calloc(1, sizeof(*client));

    if (!client)
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);

    client->memory = memory;
    client->memory_size = memory_size;
    client->impulse_response_limit = impulse_response_limit;
    client->max_streams = max_streams;
    client->channel_config = channel_config;

    pthread_mutex_lock(&dsp_lock);

    client->next = clients;
    clients = client;

    *out_client = client;

    pthread_mutex_unlock(&dsp_lock);

    fprintf(stderr,
            "[INFO] XDspConnectWithMaximumStreamLimit: "
            "memory=%p size=0x%x ir_limit=%u "
            "max_streams=%u channels=%u client=%p\n",
            memory,
            memory_size,
            impulse_response_limit,
            max_streams,
            channel_config,
            (void *)client);

    return S_OK;
}

/*
 * Disconnect a DSP client.
 */

static int32_t PE_MS_ABI XDspDisconnect(void *handle)
{
    pthread_mutex_lock(&dsp_lock);

    struct xdsp_client **link = &clients;

    while (*link && (void *)*link != handle)
        link = &(*link)->next;

    if (!*link) {
        pthread_mutex_unlock(&dsp_lock);
        PATCH_RETURN_ERROR(E_INVALIDARG);
    }

    struct xdsp_client *client = *link;

    if (client->active_streams != 0) {
        pthread_mutex_unlock(&dsp_lock);
        PATCH_RETURN_ERROR(XDSP_E_NOT_ALL_DEACTIVATED);
    }

    *link = client->next;

    fprintf(stderr,
            "[INFO] XDspDisconnect: client=%p\n",
            handle);

    free(client);

    pthread_mutex_unlock(&dsp_lock);

    return S_OK;
}

/*
 * Activate a virtual DSP stream.
 *
 * Return both:
 *
 *   - A persistent status block polled by the guest.
 *   - An opaque stream handle for command submission.
 */

static int32_t PE_MS_ABI XDspActivate(
    void *client_handle,
    const struct xdsp_activation_parameters *params,
    struct xdsp_status **out_status,
    void **out_stream)
{
    if (!out_status || !out_stream)
        PATCH_RETURN_ERROR(E_POINTER);

    *out_status = NULL;
    *out_stream = NULL;

    if (!params)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    pthread_mutex_lock(&dsp_lock);

    struct xdsp_client *client = find_client(client_handle);

    if (!client) {
        pthread_mutex_unlock(&dsp_lock);
        PATCH_RETURN_ERROR(E_INVALIDARG);
    }

    if (client->active_streams >= client->max_streams) {
        pthread_mutex_unlock(&dsp_lock);
        PATCH_RETURN_ERROR(XDSP_E_NO_DEVICE_RESOURCES);
    }

    uint32_t frames = params->frames;
    uint32_t channels = params->channels;

    /*
     * Restrict output dimensions to known plausible values.
     * This prevents an incorrect descriptor from producing
     * an enormous memset during command submission.
     */

    if (frames == 0 || frames > 0x800 ||
        channels == 0 || channels > 2) {

        fprintf(stderr,
                "[WARN] XDspActivate: unsupported dimensions "
                "kind=%u options=0x%x frames=%u channels=%u\n",
                params->kind,
                params->options,
                frames,
                channels);

        pthread_mutex_unlock(&dsp_lock);
        PATCH_RETURN_ERROR(E_INVALIDARG);
    }

    struct xdsp_stream *stream = calloc(1, sizeof(*stream));

    if (!stream) {
        pthread_mutex_unlock(&dsp_lock);
        PATCH_RETURN_ERROR(E_OUTOFMEMORY);
    }

    stream->client = client;
    stream->kind = params->kind;
    stream->options = params->options;
    stream->frames = frames;
    stream->channels = channels;

    atomic_init(&stream->status.submitted, 0);
    atomic_init(&stream->status.completed, 0);
    atomic_init(&stream->status.first_failed, 0);
    atomic_init(&stream->status.result, S_OK);

    stream->next = streams;
    streams = stream;

    ++client->active_streams;

    *out_status = &stream->status;
    *out_stream = stream;

    fprintf(stderr,
            "[INFO] XDspActivate: client=%p stream=%p "
            "status=%p kind=%u options=0x%x "
            "frames=%u channels=%u ir_length=%u\n",
            client_handle,
            (void *)stream,
            (void *)&stream->status,
            stream->kind,
            stream->options,
            stream->frames,
            stream->channels,
            params->impulse_response_length);

    pthread_mutex_unlock(&dsp_lock);

    return S_OK;
}

/*
 * Deactivate a stream.
 */

static int32_t PE_MS_ABI XDspDeactivate(void *handle)
{
    pthread_mutex_lock(&dsp_lock);

    struct xdsp_stream **link = &streams;

    while (*link && (void *)*link != handle)
        link = &(*link)->next;

    if (!*link) {
        pthread_mutex_unlock(&dsp_lock);
        PATCH_RETURN_ERROR(E_INVALIDARG);
    }

    struct xdsp_stream *stream = *link;

    *link = stream->next;

    --stream->client->active_streams;

    fprintf(stderr,
            "[INFO] XDspDeactivate: stream=%p\n",
            handle);

    free(stream);

    pthread_mutex_unlock(&dsp_lock);

    return S_OK;
}

/*
 * Submit a command to the virtual DSP.
 *
 * Instead of performing convolution or other DSP operations,
 * generate silence and immediately mark the command complete.
 */

static int32_t PE_MS_ABI XDspSubmitCommand(
    void *stream_handle,
    const struct xdsp_command *command,
    uint32_t *out_sequence)
{
    if (!command)
        PATCH_RETURN_ERROR(E_INVALIDARG);

    pthread_mutex_lock(&dsp_lock);

    struct xdsp_stream *stream = find_stream(stream_handle);

    if (!stream) {
        pthread_mutex_unlock(&dsp_lock);
        PATCH_RETURN_ERROR(E_INVALIDARG);
    }

    uint32_t sequence =
        atomic_load_explicit(
            &stream->status.submitted,
            memory_order_relaxed
        ) + 1;

    atomic_store_explicit(
        &stream->status.submitted,
        sequence,
        memory_order_relaxed
    );

    /*
     * Produce silent floating-point PCM.
     */

    if (command->output) {
        size_t samples =
            (size_t)stream->frames * stream->channels;

        memset(command->output, 0, samples * sizeof(float));
    }

    atomic_store_explicit(
        &stream->status.result,
        S_OK,
        memory_order_relaxed
    );

    atomic_store_explicit(
        &stream->status.first_failed,
        0,
        memory_order_relaxed
    );

    /*
     * Publish completion after the output buffer and status
     * have been updated.
     */

    atomic_store_explicit(
        &stream->status.completed,
        sequence,
        memory_order_release
    );

    if (out_sequence)
        *out_sequence = sequence;

    /*
     * Avoid flooding the log with audio commands.
     */

    if (sequence <= 3) {
        fprintf(stderr,
                "[DEBUG] XDspSubmitCommand: stream=%p "
                "sequence=%u input=%p output=%p "
                "frames=%u channels=%u\n",
                stream_handle,
                sequence,
                (const void *)command->input,
                (void *)command->output,
                stream->frames,
                stream->channels);
    }

    pthread_mutex_unlock(&dsp_lock);

    return S_OK;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT(
        "chad.dll",
        "XDspConnectWithMaximumStreamLimit",
        XDspConnectWithMaximumStreamLimit,
        IAT_PATCH_PARTIAL
    ),

    IAT_PATCH_EXPORT(
        "chad.dll",
        "XDspDisconnect",
        XDspDisconnect,
        IAT_PATCH_PARTIAL
    ),

    IAT_PATCH_EXPORT(
        "chad.dll",
        "XDspActivate",
        XDspActivate,
        IAT_PATCH_PARTIAL
    ),

    IAT_PATCH_EXPORT(
        "chad.dll",
        "XDspDeactivate",
        XDspDeactivate,
        IAT_PATCH_PARTIAL
    ),

    IAT_PATCH_EXPORT(
        "chad.dll",
        "XDspSubmitCommand",
        XDspSubmitCommand,
        IAT_PATCH_PARTIAL
    ),

    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
