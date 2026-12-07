#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/uio.h>
#include <dlfcn.h>
#include <limits.h>
#include <math.h>
#include <SDL3/SDL.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>

#include <iat_patch.h>
#include <host.h>
#include <log.h>

/* Experimental CPU-decoding adapter. No game assets or vendor DLL required.
 * ABI references: Leonida/docs/movies.md (HBINK prefix) and
 * hoshino-114514/gta6-video-reader/skill/assets/src/binkdec.c (framebuffers).
 * Memory-backed KB2 only. Host playback of one selected audio track. Guest
 * sound callbacks, full options ABI and exact Scarlett scheduling are not implemented. */
#define BINK_FRAME_SLOTS 3u /* Fixed guest ABI capacity. */
#define BINK_DEFAULT_FRAME_SLOTS 2u
/* Public Bink2 flag; exact Scarlett flag semantics remain to be verified. */
#define BINKUSETRIPLEBUFFERING UINT32_C(0x00000008)
#define BINK_PLANE_SLOTS 5u
#define BINK_MAX_FILE_SIZE (UINT64_C(512) * 1024 * 1024)

struct bink_plane {
    void *buffer;
    uint32_t allocate;
    uint32_t pitch;
};

struct bink_frame_set {
    struct bink_plane plane[BINK_PLANE_SLOTS]; /* Y, Cr, Cb, A, extra */
};

struct bink_frame_buffers {
    uint32_t total_frames;
    uint32_t ya_width;
    uint32_t ya_height;
    uint32_t chroma_width;
    uint32_t chroma_height;
    uint32_t frame_index;
    struct bink_frame_set frames[BINK_FRAME_SLOTS];
};

struct bink_guest_handle {
    uint32_t width;
    uint32_t height;
    uint32_t frames;
    uint32_t frame_num;
    uint32_t last_frame_num; /* conventional Bink prefix; provisional */
    uint32_t frame_rate;
    uint32_t frame_rate_div;
    uint32_t read_error; /* conventional Bink prefix; provisional */
    uint8_t unknown_20[0x18];
    uint32_t audio_tracks;
    uint8_t unknown_3c[0x60 - 0x3c];
    /* Guest reads these vectors directly and uploads them to its video PS.
     * R, G, B coefficients for normalized Cr, Cb, offset and Y, respectively. */
    float color_space[4][4];
    uint8_t unknown_a0[0x300 - 0xa0];
};

_Static_assert(sizeof(struct bink_plane) == 0x10, "plane ABI");
_Static_assert(offsetof(struct bink_plane, allocate) == 8, "plane flag ABI");
_Static_assert(offsetof(struct bink_frame_buffers, frames) == 0x18, "framebuffer ABI");
_Static_assert(sizeof(struct bink_frame_buffers) == 0x108, "framebuffer ABI");
_Static_assert(offsetof(struct bink_guest_handle, frame_rate) == 0x14, "HBINK ABI");
_Static_assert(offsetof(struct bink_guest_handle, audio_tracks) == 0x38, "HBINK ABI");
_Static_assert(offsetof(struct bink_guest_handle, color_space) == 0x60, "HBINK color ABI");
_Static_assert(sizeof(((struct bink_guest_handle *)0)->color_space) == 0x40, "HBINK color size");
_Static_assert(offsetof(struct bink_guest_handle, unknown_a0) == 0xa0, "HBINK color end");
_Static_assert(sizeof(struct bink_guest_handle) == 0x300, "HBINK size");

struct bink_movie {
    struct bink_guest_handle guest;
    uint8_t *data;
    size_t size;
    size_t pos;
    AVIOContext *io;
    AVFormatContext *format;
    AVCodecContext *decoder;
    AVPacket *packet;
    AVFrame *frame;
    int video_stream;
    int audio_stream;
    uint32_t audio_track_id;
    AVCodecContext *audio_decoder;
    AVFrame *audio_frame;
    SDL_AudioStream *audio_output;
    float *audio_pcm;
    size_t audio_count, audio_capacity;
    unsigned audio_rate, audio_channels;
    atomic_bool audio_started, audio_stop, audio_play;
    bool audio_worker_valid, audio_first_logged, audio_error_logged;
    pthread_t audio_worker;
    uint64_t audio_cursor, audio_skip_until;
    atomic_uint_fast64_t audio_dropped;
    atomic_int audio_volume;
    int audio_applied_volume;
    bool audio_force_volume;
    unsigned audio_queue_checks, audio_queue_empty;
    int audio_queue_min, audio_queue_max;
    uint32_t decoded;
    uint32_t displayed_slot;
    bool alpha;
    bool registered;
    bool loop;
    bool paused;
    bool clock_started;
    uint64_t last_publish_ns;
    /* These are set under mutex before a job is submitted. They remain
     * immutable while the worker is decoding/publishing. */
    uint64_t job_start_ns;
    uint64_t job_deadline_ns;
    uint64_t open_finished_ns;
    uint64_t registered_ns;
    uint64_t worker_create_ns;
    bool first_frame_logged;
    uint64_t pause_ns;
    struct bink_frame_buffers *guest_buffers;
    struct bink_frame_buffers buffers;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    pthread_t worker;
    bool worker_started;
    bool stop_worker;
    bool pending;
    bool busy;
    int result;
    bool validate_each_frame;
    uint32_t open_flags; /* Original BinkOpenWithOptions flags. */
    uint64_t profile_decode_ns, profile_publish_ns, profile_pace_ns;
    unsigned profile_frames, profile_decodes;
};

static struct {
    _Atomic uintptr_t file_callbacks[4];
    _Atomic uintptr_t alloc_callback;
    _Atomic uintptr_t free_callback;
    _Atomic uintptr_t sound_callback;
    _Atomic uintptr_t sound_param;
} bink_state;

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static bool mapped_range(const void *ptr, size_t size, bool write);

/* Safely read arbitrary guest pointers in our address space. In particular,
 * a filename or an unrecognized options pointer must not crash the loader. */
static bool guest_read(void *dst, const void *src, size_t size)
{
    uintptr_t addr = (uintptr_t)src;
    if (addr == 0 || size > UINTPTR_MAX - addr)
        return false;
    while (size) {
        size_t chunk = size > (1u << 20) ? (1u << 20) : size;
        struct iovec local = {dst, chunk};
        struct iovec remote = {(void *)addr, chunk};
        ssize_t n = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EPERM || errno == ENOSYS)) {
            if (!mapped_range((void *)addr, size, false))
                return false;
            memcpy(dst, (const void *)addr, size);
            return true;
        }
        if (n <= 0)
            return false;
        dst = (uint8_t *)dst + n;
        addr += (size_t)n;
        size -= (size_t)n;
    }
    return true;
}

static bool guest_write(void *dst, const void *src, size_t size)
{
    struct iovec local = {(void *)src, size};
    struct iovec remote = {dst, size};
    ssize_t n;
    do {
        n = process_vm_writev(getpid(), &local, 1, &remote, 1, 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == EPERM || errno == ENOSYS)) {
        if (!mapped_range(dst, size, true))
            return false;
        memcpy(dst, src, size);
        return true;
    }
    return n >= 0 && (size_t)n == size;
}

/* Registered buffers must stay alive until the outstanding job finishes.
 * The range check catches unmapped/readonly or clearly undersized planes. */
static bool mapped_range(const void *ptr, size_t size, bool write)
{
    uintptr_t pos = (uintptr_t)ptr;
    if (!pos || !size || size > UINTPTR_MAX - pos)
        return false;
    uintptr_t end = pos + size;
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps)
        return false;
    char line[1024];
    while (pos < end && fgets(line, sizeof(line), maps)) {
        unsigned long lo, hi;
        char perm[5];
        if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perm) != 3)
            continue;
        if (hi <= pos)
            continue;
        if (lo > pos || (write ? perm[1] != 'w' : perm[0] != 'r'))
            break;
        pos = hi;
    }
    fclose(maps);
    return pos >= end;
}

static void bink_log_av_error(const char *operation, int ret)
{
    char message[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, message, sizeof(message));
    log_warn("Bink Librempeg: %s: %s (%d)", operation, message, ret);
}

static int bink_read_packet(void *opaque, uint8_t *dst, int size)
{
    struct bink_movie *movie = opaque;
    size_t available = movie->size - movie->pos;
    if (size <= 0 || !available)
        return AVERROR_EOF;
    if ((size_t)size > available)
        size = (int)available;
    memcpy(dst, movie->data + movie->pos, (size_t)size);
    movie->pos += (size_t)size;
    return size;
}

static int64_t bink_seek_packet(void *opaque, int64_t offset, int whence)
{
    struct bink_movie *movie = opaque;
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE)
        return (int64_t)movie->size;
    int64_t base;
    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = (int64_t)movie->pos;
        break;
    case SEEK_END:
        base = (int64_t)movie->size;
        break;
    default:
        return AVERROR(EINVAL);
    }
    if (offset < -base || offset > (int64_t)movie->size - base)
        return AVERROR(EINVAL);
    movie->pos = (size_t)(base + offset);
    return (int64_t)movie->pos;
}

/* Each movie has its own SDL logical playback device. SDL mixes it with
 * the spatial audio backend on the host default output. Keep the library
 * and audio subsystem reference alive for the lifetime of this module. */
#define BINK_AUDIO_API(X)          \
    X(SDL_InitSubSystem)           \
    X(SDL_GetError)                \
    X(SDL_OpenAudioDeviceStream)   \
    X(SDL_DestroyAudioStream)      \
    X(SDL_PutAudioStreamData)      \
    X(SDL_GetAudioStreamQueued)    \
    X(SDL_ResumeAudioStreamDevice) \
    X(SDL_PauseAudioStreamDevice)  \
    X(SDL_ClearAudioStream)        \
    X(SDL_SetAudioStreamGain)
static struct {
    void *library;
    atomic_bool ready;
#define DECLARE(name) __typeof__(&name) name;
    BINK_AUDIO_API(DECLARE)
#undef DECLARE
} bink_sdl;

static void bink_audio_sdl_init(void *unused)
{
    (void)unused;
    if (atomic_load(&bink_sdl.ready))
        return;
    if (!bink_sdl.library) {
        bink_sdl.library = dlopen("libSDL3.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!bink_sdl.library)
            bink_sdl.library = dlopen("libSDL3.so", RTLD_NOW | RTLD_LOCAL);
        if (!bink_sdl.library) {
            log_warn("Bink audio: SDL3 unavailable: %s", dlerror());
            return;
        }
#define LOAD(name)                                                                               \
    do {                                                                                         \
        bink_sdl.name = __extension__(__typeof__(bink_sdl.name)) dlsym(bink_sdl.library, #name); \
        if (!bink_sdl.name) {                                                                    \
            log_warn("Bink audio: missing SDL3 symbol %s", #name);                               \
            dlclose(bink_sdl.library);                                                           \
            bink_sdl.library = NULL;                                                             \
            return;                                                                              \
        }                                                                                        \
    } while (0);
        BINK_AUDIO_API(LOAD)
#undef LOAD
    }
    if (!bink_sdl.SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        log_warn("Bink audio: SDL init failed: %s", bink_sdl.SDL_GetError());
        return;
    }
    atomic_store(&bink_sdl.ready, true);
}
#undef BINK_AUDIO_API

static bool bink_audio_enabled(void)
{
    const char *all = getenv("LOADER_AUDIO_DISABLE");
    const char *movie = getenv("LOADER_BINK_AUDIO_DISABLE");
    return !(all && !strcmp(all, "1")) && !(movie && !strcmp(movie, "1"));
}

static bool bink_audio_ready(void)
{
    if (!bink_audio_enabled())
        return false;
    return atomic_load(&bink_sdl.ready) ||
           (host_main_thread_invoke(bink_audio_sdl_init, NULL, true) &&
            atomic_load(&bink_sdl.ready));
}

static void bink_audio_join(struct bink_movie *m)
{
    if (!m->audio_worker_valid)
        return;
    atomic_store(&m->audio_stop, true);
    pthread_join(m->audio_worker, NULL);
    m->audio_worker_valid = false;
}

static void bink_audio_close(struct bink_movie *m)
{
    bink_audio_join(m);
    if (m->audio_output)
        bink_sdl.SDL_DestroyAudioStream(m->audio_output);
    m->audio_output = NULL;
    av_frame_free(&m->audio_frame);
    avcodec_free_context(&m->audio_decoder);
    free(m->audio_pcm);
    m->audio_pcm = NULL;
    m->audio_count = m->audio_capacity = 0;
    m->audio_stream = -1;
    m->audio_started = false;
}

/* Audio is optional: decoder/device failure must never break video. Track 0
 * is preferred; otherwise pick the first supported mono/stereo track. An
 * explicit Bink track ID can be supplied for assets with multiple languages. */
static void bink_audio_open(struct bink_movie *m)
{
    m->audio_stream = -1;
    const char *choice = getenv("LOADER_BINK_AUDIO_TRACK");
    bool explicit_track = choice && *choice;
    unsigned long requested = 0;
    if (explicit_track) {
        char *end;
        errno = 0;
        requested = strtoul(choice, &end, 0);
        if (errno || *end || requested > UINT32_MAX) {
            log_warn("Bink audio: invalid LOADER_BINK_AUDIO_TRACK=%s", choice);
            return;
        }
    }
    int selected = -1;
    for (unsigned i = 0; i < m->format->nb_streams; ++i) {
        AVStream *st = m->format->streams[i];
        AVCodecParameters *par = st->codecpar;
        if (par->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        const AVCodec *codec = avcodec_find_decoder(par->codec_id);
        log_info("Bink audio track: stream=%u id=%u codec=%s rate=%d channels=%d decoder=%s",
                 i, (unsigned)st->id, avcodec_get_name(par->codec_id), par->sample_rate,
                 par->ch_layout.nb_channels, codec ? codec->name : "unavailable");
        if (!codec || par->sample_rate < 8000 || par->sample_rate > 192000 ||
            par->ch_layout.nb_channels < 1 || par->ch_layout.nb_channels > 2)
            continue;
        if (explicit_track) {
            if ((uint32_t)st->id == requested)
                selected = (int)i;
        } else if (selected < 0 || st->id == 0) {
            selected = (int)i;
        }
    }
    if (selected < 0 || !bink_audio_ready()) {
        if (m->guest.audio_tracks)
            log_warn("Bink audio: no selected playable track or SDL device; video continues");
        return;
    }
    AVStream *st = m->format->streams[selected];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    m->audio_decoder = avcodec_alloc_context3(codec);
    m->audio_frame = av_frame_alloc();
    if (!m->audio_decoder || !m->audio_frame)
        goto fail;
    if (avcodec_parameters_to_context(m->audio_decoder, st->codecpar) < 0 ||
        avcodec_open2(m->audio_decoder, codec, NULL) < 0)
        goto fail;
    int rate = m->audio_decoder->sample_rate;
    int channels = m->audio_decoder->ch_layout.nb_channels;
    if (rate < 8000 || rate > 192000 || channels < 1 || channels > 2)
        goto fail;
    m->audio_rate = (unsigned)rate;
    m->audio_channels = (unsigned)channels;
    const SDL_AudioSpec spec = {
        .format = SDL_AUDIO_F32, .channels = channels, .freq = rate};
    m->audio_output = bink_sdl.SDL_OpenAudioDeviceStream(
        SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!m->audio_output) {
        log_warn("Bink audio: SDL open failed: %s", bink_sdl.SDL_GetError());
        goto fail;
    }
    m->audio_stream = selected;
    m->audio_track_id = (uint32_t)st->id;
    log_info("Bink audio: opened handle=%p stream=%d track=%u rate=%u channels=%u",
             (void *)m, selected, m->audio_track_id, m->audio_rate, m->audio_channels);
    return;
fail:
    log_warn("Bink audio: could not initialize track %u; video continues", (unsigned)st->id);
    bink_audio_close(m);
}

/* Sample count is in interleaved floats. Bink can preload audio in large
 * packets; allow several seconds of staging per packet. */
static bool bink_audio_append(struct bink_movie *m, const AVFrame *f)
{
    const unsigned channels = m->audio_channels;
    if (f->nb_samples < 0 || !f->extended_data ||
        f->ch_layout.nb_channels != (int)channels ||
        (f->sample_rate && f->sample_rate != (int)m->audio_rate))
        return false;
    enum AVSampleFormat fmt = (enum AVSampleFormat)f->format;
    bool planar = fmt == AV_SAMPLE_FMT_FLTP || fmt == AV_SAMPLE_FMT_S16P;
    bool floating = fmt == AV_SAMPLE_FMT_FLT || fmt == AV_SAMPLE_FMT_FLTP;
    if (!floating && fmt != AV_SAMPLE_FMT_S16 && fmt != AV_SAMPLE_FMT_S16P)
        return false;
    for (unsigned c = 0; c < (planar ? channels : 1u); ++c)
        if (!f->extended_data[c])
            return false;
    uint64_t start = m->audio_cursor;
    m->audio_cursor += (unsigned)f->nb_samples;
    unsigned skip = m->audio_skip_until > start ? (unsigned)((m->audio_skip_until - start < (uint64_t)f->nb_samples) ? m->audio_skip_until - start : (uint64_t)f->nb_samples) : 0;
    size_t n = (size_t)(f->nb_samples - (int)skip) * channels;
    const size_t limit = (size_t)m->audio_rate * channels * 4;
    if (n > limit - m->audio_count) {
        n = limit - m->audio_count;
        n -= n % channels;
        ++m->audio_dropped;
    }
    if (!n)
        return true;
    size_t needed = m->audio_count + n;
    if (needed > m->audio_capacity) {
        size_t cap = m->audio_capacity ? m->audio_capacity * 2 : 4096;
        if (cap < needed)
            cap = needed;
        if (cap > limit)
            cap = limit;
        float *p = realloc(m->audio_pcm, cap * sizeof(float));
        if (!p)
            return false;
        m->audio_pcm = p;
        m->audio_capacity = cap;
    }
    for (size_t i = 0; i < n; ++i) {
        size_t frame = skip + i / channels;
        unsigned c = (unsigned)(i % channels);
        size_t index = planar ? frame : frame * channels + c;
        const uint8_t *src = f->extended_data[planar ? c : 0];
        float x;
        if (floating) {
            memcpy(&x, src + index * sizeof(float), sizeof(x));
        } else {
            int16_t v;
            memcpy(&v, src + index * sizeof(v), sizeof(v));
            x = v * (1.0f / 32768.0f);
        }
        m->audio_pcm[m->audio_count++] = !isfinite(x) ? 0.0f : x < -1.0f ? -1.0f
                                                           : x > 1.0f    ? 1.0f
                                                                         : x;
    }
    return true;
}

static int bink_audio_receive(struct bink_movie *m)
{
    int ret;
    while ((ret = avcodec_receive_frame(m->audio_decoder, m->audio_frame)) >= 0) {
        bool ok = bink_audio_append(m, m->audio_frame);
        av_frame_unref(m->audio_frame);
        if (!ok)
            return AVERROR_INVALIDDATA;
    }
    return ret == AVERROR(EAGAIN) || ret == AVERROR_EOF ? 0 : ret;
}

static int bink_audio_decode(struct bink_movie *m, const AVPacket *pkt)
{
    if (!m->audio_output || (pkt && pkt->stream_index != m->audio_stream))
        return 0;
    int ret = avcodec_send_packet(m->audio_decoder, pkt);
    if (ret == AVERROR(EAGAIN)) {
        ret = bink_audio_receive(m);
        if (ret >= 0)
            ret = avcodec_send_packet(m->audio_decoder, pkt);
    }
    if (ret >= 0)
        ret = bink_audio_receive(m);
    if (ret < 0) {
        char err[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, err, sizeof(err));
        log_warn("Bink audio: decode failed: %s; continuing video", err);
    }
    return ret;
}

/* Only the decoder owner touches the SDL stream. The guest volume setter
 * just stores the latest request, so it never waits for video decoding. */
static void bink_audio_apply_volume(struct bink_movie *m)
{
    if (!m->audio_output)
        return;
    int volume = m->audio_force_volume ? 3277 : atomic_load_explicit(&m->audio_volume, memory_order_relaxed);
    if (volume == m->audio_applied_volume)
        return;
    float gain = volume > 0 ? volume / 32768.0f : 0.0f;
    if (bink_sdl.SDL_SetAudioStreamGain(m->audio_output, gain))
        m->audio_applied_volume = volume;
    else
        log_warn("Bink audio: gain failed: %s", bink_sdl.SDL_GetError());
}

/* Track SDL input queue depth (not device hardware underruns). Called once
 * per published frame, including frames with no new audio packet. */
static void bink_audio_monitor(struct bink_movie *m)
{
    if (!m->audio_output || !m->audio_started || m->paused)
        return;
    int queued = bink_sdl.SDL_GetAudioStreamQueued(m->audio_output);
    if (queued < 0)
        return;
    if (!m->audio_queue_checks || queued < m->audio_queue_min)
        m->audio_queue_min = queued;
    if (!m->audio_queue_checks || queued > m->audio_queue_max)
        m->audio_queue_max = queued;
    if (!queued)
        ++m->audio_queue_empty;
    if (++m->audio_queue_checks == 30 || m->guest.frame_num == m->guest.frames) {
        double bytes_per_ms = (double)m->audio_rate * m->audio_channels * sizeof(float) / 1000.0;
        log_info("Bink audio queue: handle=%p frame=%u min=%.1f ms max=%.1f ms empty=%u/%u dropped=%llu",
                 (void *)m, m->guest.frame_num, m->audio_queue_min / bytes_per_ms,
                 m->audio_queue_max / bytes_per_ms, m->audio_queue_empty, m->audio_queue_checks,
                 (unsigned long long)m->audio_dropped);
        m->audio_queue_checks = m->audio_queue_empty = 0;
    }
}

/* Audio and video read the same immutable memory through independent AVIO
 * cursors. Never decode video on the audio worker. No guest calls here. */
static void *bink_audio_worker(void *opaque)
{
    struct bink_movie *m = opaque;
    struct bink_movie reader = {.data = m->data, .size = m->size};
    AVPacket *pkt = NULL;
    const AVInputFormat *input = av_find_input_format("bink");
    bool eof = false, playing = false;
    int ret = AVERROR(ENOMEM);
    const size_t bytes_per_sec = (size_t)m->audio_rate * m->audio_channels * sizeof(float);
    const size_t target = bytes_per_sec * 3 / 4; /* 750 ms of lookahead */
    const struct timespec tick = {.tv_sec = 0, .tv_nsec = 5000000L};
    uint8_t *buf = av_malloc(65536);
    if (!buf)
        goto done;
    reader.io = avio_alloc_context(buf, 65536, 0, &reader,
                                   bink_read_packet, NULL, bink_seek_packet);
    if (!reader.io) {
        av_free(buf);
        goto done;
    }
    reader.format = avformat_alloc_context();
    if (!reader.format)
        goto done;
    reader.format->pb = reader.io;
    reader.format->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (!input) {
        ret = AVERROR(ENOSYS);
        goto done;
    }
    ret = avformat_open_input(&reader.format, NULL, input, NULL);
    if (ret < 0)
        goto done;
    if ((unsigned)m->audio_stream >= reader.format->nb_streams ||
        reader.format->streams[m->audio_stream]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO ||
        (uint32_t)reader.format->streams[m->audio_stream]->id != m->audio_track_id) {
        ret = AVERROR_INVALIDDATA;
        goto done;
    }
    pkt = av_packet_alloc();
    if (!pkt) {
        ret = AVERROR(ENOMEM);
        goto done;
    }
    log_info("Bink audio: independent demuxer started handle=%p lookahead=750ms", (void *)m);
    while (!atomic_load(&m->audio_stop)) {
        bink_audio_apply_volume(m);
        int queued = bink_sdl.SDL_GetAudioStreamQueued(m->audio_output);
        if (queued < 0) {
            ret = AVERROR(EIO);
            goto done;
        }
        bool want_play = atomic_load(&m->audio_play);
        if (!want_play && playing) {
            bink_sdl.SDL_PauseAudioStreamDevice(m->audio_output);
            playing = false;
            atomic_store(&m->audio_started, false);
        }
        /* Start once the initial buffer is populated, or at EOF for a short clip. */
        if (want_play && !playing && queued > 0 &&
            ((size_t)queued >= bytes_per_sec / 5 || eof)) {
            if (!bink_sdl.SDL_ResumeAudioStreamDevice(m->audio_output)) {
                ret = AVERROR(EIO);
                goto done;
            }
            playing = true;
            atomic_store(&m->audio_started, true);
            log_info("Bink audio: playback started handle=%p queued=%.1f ms", (void *)m,
                     1000.0 * queued / bytes_per_sec);
        }
        if (eof || (size_t)queued >= target) {
            nanosleep(&tick, NULL);
            continue;
        }
        ret = av_read_frame(reader.format, pkt);
        if (ret == AVERROR_EOF) {
            ret = bink_audio_decode(m, NULL);
            eof = true;
        } else if (ret >= 0) {
            if (pkt->stream_index == m->audio_stream)
                ret = bink_audio_decode(m, pkt);
            av_packet_unref(pkt);
        }
        if (ret < 0)
            goto done;
        if (m->audio_count) {
            size_t bytes = m->audio_count * sizeof(float);
            if (!bink_sdl.SDL_PutAudioStreamData(m->audio_output, m->audio_pcm, (int)bytes)) {
                ret = AVERROR(EIO);
                goto done;
            }
            m->audio_count = 0;
            if (!m->audio_first_logged) {
                log_info("Bink audio: first PCM handle=%p bytes=%zu (independent demuxer)",
                         (void *)m, bytes);
                m->audio_first_logged = true;
            }
        }
        if (eof)
            log_info("Bink audio: soundtrack EOF handle=%p samples=%llu", (void *)m,
                     (unsigned long long)m->audio_cursor);
    }
    ret = 0;
done:
    if (ret < 0 && !atomic_load(&m->audio_stop))
        bink_log_av_error("independent audio worker", ret);
    bink_sdl.SDL_PauseAudioStreamDevice(m->audio_output);
    atomic_store(&m->audio_started, false);
    av_packet_free(&pkt);
    avformat_close_input(&reader.format);
    if (reader.io) {
        av_freep(&reader.io->buffer);
        avio_context_free(&reader.io);
    }
    return NULL;
}

/* Begin at first actual publication, not at metadata-only BinkOpen. */
static void bink_audio_publish(struct bink_movie *m)
{
    if (!m->audio_output)
        return;
    atomic_store(&m->audio_play, !m->paused);
    if (m->audio_worker_valid)
        return;
    atomic_store(&m->audio_stop, false);
    if (pthread_create(&m->audio_worker, NULL, bink_audio_worker, m)) {
        log_warn("Bink audio: could not start independent worker");
        return;
    }
    m->audio_worker_valid = true;
}

/* Idle or decode-worker only. Flush the SDL queue and decoder on rewind;
 * decode dependency packets from the beginning but discard samples before
 * the requested movie timestamp. This assumes continuous Bink PCM timing. */
static void bink_audio_rewind(struct bink_movie *m)
{
    if (!m->audio_output)
        return;
    bink_audio_join(m);
    atomic_store(&m->audio_play, false);
    bink_sdl.SDL_PauseAudioStreamDevice(m->audio_output);
    bink_sdl.SDL_ClearAudioStream(m->audio_output);
    avcodec_flush_buffers(m->audio_decoder);
    av_frame_unref(m->audio_frame);
    m->audio_count = 0;
    m->audio_cursor = 0;
    m->audio_skip_until = 0;
    m->audio_started = false;
    m->audio_queue_checks = m->audio_queue_empty = 0;
}

static void bink_audio_seek_target(struct bink_movie *m, uint32_t target)
{
    if (!m->audio_output)
        return;
    /* Use wide arithmetic for valid large header frame rate divisors. */
    __uint128_t n = (__uint128_t)(target - 1) * m->guest.frame_rate_div * m->audio_rate;
    n /= m->guest.frame_rate;
    m->audio_skip_until = n > UINT64_MAX ? UINT64_MAX : (uint64_t)n;
}

static void bink_release_decoder(struct bink_movie *movie)
{
    bink_audio_close(movie);
    av_frame_free(&movie->frame);
    av_packet_free(&movie->packet);
    avcodec_free_context(&movie->decoder);
    avformat_close_input(&movie->format);
    if (movie->io) {
        av_freep(&movie->io->buffer);
        avio_context_free(&movie->io);
    }
    free(movie->data);
}

static int bink_initialize_decoder(struct bink_movie *movie)
{
    const AVInputFormat *input = av_find_input_format("bink");
    if (!input)
        return AVERROR(ENOSYS);
    uint8_t *io_buffer = av_malloc(65536);
    if (!io_buffer)
        return AVERROR(ENOMEM);
    movie->io = avio_alloc_context(io_buffer, 65536, 0, movie,
                                   bink_read_packet, NULL, bink_seek_packet);
    if (!movie->io) {
        av_free(io_buffer);
        return AVERROR(ENOMEM);
    }
    movie->format = avformat_alloc_context();
    if (!movie->format)
        return AVERROR(ENOMEM);
    movie->format->pb = movie->io;
    movie->format->flags |= AVFMT_FLAG_CUSTOM_IO;
    int ret = avformat_open_input(&movie->format, NULL, input, NULL);
    if (ret < 0)
        return ret;
    /* The Bink demuxer supplies codec parameters in read_header. Avoid
     * probing/decoding frames merely to answer the engine's metadata query. */
    movie->video_stream = -1;
    for (unsigned i = 0; i < movie->format->nb_streams; ++i) {
        if (movie->format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            movie->video_stream = (int)i;
            break;
        }
    }
    if (movie->video_stream < 0)
        return AVERROR_INVALIDDATA;
    AVCodecParameters *par = movie->format->streams[movie->video_stream]->codecpar;
    const AVCodec *codec = avcodec_find_decoder_by_name("binkvideo2");
    if (!codec || codec->id != par->codec_id) {
        log_warn("Bink Librempeg: binkvideo2 decoder unavailable; check linked library");
        return AVERROR(ENOSYS);
    }
    movie->decoder = avcodec_alloc_context3(codec);
    if (!movie->decoder)
        return AVERROR(ENOMEM);
    ret = avcodec_parameters_to_context(movie->decoder, par);
    if (ret < 0)
        return ret;
    /* Request slice workers only if the codec implements them. Frame
     * threading could introduce delayed output, which this adapter does not
     * currently support. Never change the coded resolution. */
    const bool slice_threads = !!(codec->capabilities & AV_CODEC_CAP_SLICE_THREADS);
    movie->decoder->thread_type = slice_threads ? FF_THREAD_SLICE : 0;
    movie->decoder->thread_count = slice_threads ? 6 : 1;
    ret = avcodec_open2(movie->decoder, codec, NULL);
    if (ret < 0)
        return ret;
    log_info("Bink decoder: configured_threads=%d active_thread_type=%d slice_supported=%d frame_supported=%d max_lowres=%u",
             movie->decoder->thread_count, movie->decoder->active_thread_type,
             !!(codec->capabilities & AV_CODEC_CAP_SLICE_THREADS),
             !!(codec->capabilities & AV_CODEC_CAP_FRAME_THREADS),
             (unsigned)codec->max_lowres);
    movie->alpha = movie->decoder->pix_fmt == AV_PIX_FMT_YUVA420P;
    if (!movie->alpha && movie->decoder->pix_fmt != AV_PIX_FMT_YUV420P)
        return AVERROR(ENOSYS);
    movie->packet = av_packet_alloc();
    movie->frame = av_frame_alloc();
    if (!movie->packet || !movie->frame)
        return AVERROR(ENOMEM);
    return 0;
}

/* Initialize before returning HBINK to the guest; never rewrite the matrix
 * from the async decoder thread. Unknown metadata falls back to the limited
 * BT.709 matrix validated by the live guest's video draw. */
static void bink_make_color_space(float color[4][4], enum AVColorSpace space,
                                  enum AVColorRange range)
{
    double kr = 0.2126, kb = 0.0722; /* BT.709 / unknown */
    switch (space) {
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
        kr = 0.299;
        kb = 0.114;
        break;
    case AVCOL_SPC_FCC:
        kr = 0.30;
        kb = 0.11;
        break;
    case AVCOL_SPC_SMPTE240M:
        kr = 0.212;
        kb = 0.087;
        break;
    case AVCOL_SPC_BT2020_NCL:
        kr = 0.2627;
        kb = 0.0593;
        break;
    default:
        break;
    }
    const double kg = 1.0 - kr - kb;
    const bool full = range == AVCOL_RANGE_JPEG;
    const double ys = full ? 1.0 : 255.0 / 219.0;
    const double cs = full ? 1.0 : 255.0 / 224.0;
    const double y0 = full ? 0.0 : 16.0 / 255.0;
    const double c0 = 128.0 / 255.0;
    const double cr[3] = {2.0 * (1.0 - kr) * cs,
                          -2.0 * kr * (1.0 - kr) / kg * cs, 0.0};
    const double cb[3] = {0.0, -2.0 * kb * (1.0 - kb) / kg * cs,
                          2.0 * (1.0 - kb) * cs};
    memset(color, 0, 4 * sizeof(*color));
    for (unsigned i = 0; i < 3; ++i) {
        color[0][i] = (float)cr[i];
        color[1][i] = (float)cb[i];
        color[2][i] = (float)(-y0 * ys - c0 * (cr[i] + cb[i]));
        color[3][i] = (float)ys;
    }
}

static void bink_make_buffer_info(struct bink_movie *movie, struct bink_frame_buffers *info)
{
    memset(info, 0, sizeof(*info));
    /* ABI capacity is three, but only advertise the active buffer count.
     * Public Bink2 uses two by default and three with triple buffering.
     * Scarlett flag semantics and coded padding are still experimental. */
    info->total_frames = (movie->open_flags & BINKUSETRIPLEBUFFERING)
                             ? BINK_FRAME_SLOTS
                             : BINK_DEFAULT_FRAME_SLOTS;
    info->ya_width = (movie->guest.width + 31u) & ~31u;
    info->ya_height = (movie->guest.height + 31u) & ~31u;
    info->chroma_width = info->ya_width / 2;
    info->chroma_height = info->ya_height / 2;
    for (unsigned i = 0; i < info->total_frames; ++i) {
        for (unsigned j = 0; j < 3; ++j)
            info->frames[i].plane[j].allocate = 1;
        info->frames[i].plane[3].allocate = movie->alpha;
    }
}

static bool bink_validate_plane(const struct bink_plane *plane, unsigned width, unsigned height)
{
    if (!plane->buffer || plane->pitch < width || plane->pitch > (1u << 20) || !height)
        return false;
    size_t size = (size_t)plane->pitch * (height - 1u) + width;
    return mapped_range(plane->buffer, size, true);
}

static bool bink_copy_plane(const struct bink_plane *plane, const uint8_t *src,
                            int stride, unsigned width, unsigned height,
                            unsigned padded_width, unsigned padded_height, bool validate_each_frame)
{
    if (!src || stride < (int)width || !width || !height ||
        width > padded_width || height > padded_height ||
        !plane->buffer || plane->pitch < padded_width ||
        (validate_each_frame && !bink_validate_plane(plane, padded_width, padded_height)))
        return false;
    uint8_t *dst = plane->buffer;
    /* Registration validates the complete writable range. The guest must
     * retain registered planes until outstanding jobs finish, as before. */
    if ((unsigned)stride == width && plane->pitch == width && width == padded_width) {
        memcpy(dst, src, (size_t)width * height);
    } else {
        for (unsigned y = 0; y < height; ++y) {
            const uint8_t *row = src + (size_t)y * (size_t)stride;
            uint8_t *out = dst + (size_t)y * plane->pitch;
            memcpy(out, row, width);
            if (padded_width > width)
                memset(out + width, row[width - 1], padded_width - width);
        }
    }
    /* Repeat the final visible (already horizontally padded) row. */
    const uint8_t *last = dst + (size_t)(height - 1u) * plane->pitch;
    for (unsigned y = height; y < padded_height; ++y)
        memcpy(dst + (size_t)y * plane->pitch, last, padded_width);
    return true;
}

/* Integer ceil of the nominal frame period, with no cumulative clock debt. */
static uint64_t bink_period_ns(const struct bink_movie *movie)
{
    const uint64_t n = UINT64_C(1000000000) * movie->guest.frame_rate_div;
    const uint32_t rate = movie->guest.frame_rate;
    return rate ? (n + rate - 1) / rate : 0;
}

/* Called under mutex while idle, before either kind of decode submission.
 * The first frame, seeks, rewinds and duplicate requests have no delay. */
static void bink_begin_job(struct bink_movie *movie, uint64_t now)
{
    if (!movie->clock_started || movie->guest.frame_num != movie->guest.last_frame_num)
        movie->job_start_ns = now;
    movie->job_deadline_ns = 0;
    if (movie->clock_started && movie->guest.frame_num > movie->guest.last_frame_num &&
        movie->guest.frame_num >= movie->decoded)
        movie->job_deadline_ns = movie->last_publish_ns + bink_period_ns(movie);
}

/* One actual sleep at most, after useful work. The absolute deadline was
 * calculated at submission; expensive frames do not incur a second wait. */
static void bink_pace_publish(struct bink_movie *movie)
{
    const uint64_t deadline = movie->job_deadline_ns;
    const uint64_t now = monotonic_ns();
    if (now >= deadline)
        return;
    const struct timespec until = {
        .tv_sec = (time_t)(deadline / UINT64_C(1000000000)),
        .tv_nsec = (long)(deadline % UINT64_C(1000000000)),
    };
    int rc;
    do {
        rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL);
    } while (rc == EINTR);
    movie->profile_pace_ns += monotonic_ns() - now;
}

static int bink_publish_frame(struct bink_movie *movie)
{
    if (!movie->registered) {
        log_warn("BinkDoFrame: no registered guest framebuffers");
        return AVERROR(EINVAL);
    }
    AVFrame *frame = movie->frame;
    if (frame->format != AV_PIX_FMT_YUV420P && frame->format != AV_PIX_FMT_YUVA420P)
        return AVERROR(ENOSYS);
    unsigned w = movie->guest.width;
    unsigned h = movie->guest.height;
    if (frame->width < (int)w || frame->height < (int)h)
        return AVERROR_INVALIDDATA;
    unsigned slot = (movie->guest.frame_num - 1u) % movie->buffers.total_frames;
    struct bink_frame_set *set = &movie->buffers.frames[slot];
    /* Librempeg outputs Y/U/V; Scarlett registers Y/Cr/Cb. */
    const unsigned source_plane[4] = {0, 2, 1, 3};
    for (unsigned i = 0; i < (movie->alpha ? 4u : 3u); ++i) {
        bool chroma = i == 1 || i == 2;
        unsigned sw = chroma ? (w + 1u) / 2u : w;
        unsigned sh = chroma ? (h + 1u) / 2u : h;
        unsigned dw = chroma ? movie->buffers.chroma_width : movie->buffers.ya_width;
        unsigned dh = chroma ? movie->buffers.chroma_height : movie->buffers.ya_height;
        unsigned p = source_plane[i];
        if (!bink_copy_plane(&set->plane[i], frame->data[p], frame->linesize[p], sw, sh, dw, dh, movie->validate_each_frame))
            return AVERROR(EFAULT);
    }
    bink_pace_publish(movie);
    if (!guest_write((uint8_t *)movie->guest_buffers + offsetof(struct bink_frame_buffers, frame_index),
                     &slot, sizeof(slot)))
        return AVERROR(EFAULT);
    movie->displayed_slot = slot;
    bink_audio_monitor(movie);
    bink_audio_publish(movie);
    const uint64_t published = monotonic_ns();
    if (!movie->clock_started || movie->guest.last_frame_num != movie->guest.frame_num)
        movie->last_publish_ns = published;
    movie->guest.last_frame_num = movie->guest.frame_num;
    movie->clock_started = true;
    if (movie->guest.frame_num == 1 || movie->guest.frame_num % 30 == 0 ||
        movie->guest.frame_num == movie->guest.frames) {
        log_info("Bink frame: handle=%p frame=%u/%u slot=%u", (void *)movie,
                 movie->guest.frame_num, movie->guest.frames, slot);
    }
    return 0;
}

/* Librempeg's current Bink2 decoder has no delayed-frame capability and
 * produces one frame per video packet. Audio has its own demuxer. */
static int bink_decode_one(struct bink_movie *movie)
{
    int ret;
    do {
        av_packet_unref(movie->packet);
        ret = av_read_frame(movie->format, movie->packet);
        if (ret < 0)
            return ret;
    } while (movie->packet->stream_index != movie->video_stream);
    ret = avcodec_send_packet(movie->decoder, movie->packet);
    av_packet_unref(movie->packet);
    if (ret < 0)
        return ret;
    ret = avcodec_receive_frame(movie->decoder, movie->frame);
    if (ret < 0)
        return ret;
    ++movie->decoded;
    return 0;
}

static int bink_rewind(struct bink_movie *movie)
{
    int ret = av_seek_frame(movie->format, movie->video_stream, 0, AVSEEK_FLAG_BACKWARD);
    if (ret < 0)
        return ret;
    bink_audio_rewind(movie);
    avcodec_flush_buffers(movie->decoder);
    av_frame_unref(movie->frame);
    av_packet_unref(movie->packet);
    movie->decoded = 0;
    return 0;
}

static int bink_decode_current(struct bink_movie *movie)
{
    uint32_t target = movie->guest.frame_num;
    if (!target || target > movie->guest.frames || !movie->registered)
        return AVERROR(EINVAL);
    /* Repeated requests must not copy/publish the same slot again or
     * reset the timing reference. Registration and seeks invalidate it. */
    if (movie->clock_started && movie->guest.last_frame_num == target &&
        movie->decoded == target)
        return 0;
    int ret = 0;
    if (target < movie->decoded) {
        movie->clock_started = false;
        ret = bink_rewind(movie);
        if (ret < 0)
            return ret;
        bink_audio_seek_target(movie, target);
    }
    uint64_t start = monotonic_ns();
    unsigned decoded_before = movie->decoded;
    while (movie->decoded < target) {
        ret = bink_decode_one(movie);
        if (ret < 0)
            return ret;
    }
    uint64_t mid = monotonic_ns();
    uint64_t pace_before = movie->profile_pace_ns;
    ret = bink_publish_frame(movie);
    if (ret >= 0) {
        const uint64_t end = monotonic_ns();
        const uint64_t pace = movie->profile_pace_ns - pace_before;
        const uint64_t publish = end - mid >= pace ? end - mid - pace : 0;
        if (!movie->first_frame_logged) {
            log_info("Bink first frame: handle=%p open_to_request=%.2f ms registration_to_request=%.2f ms worker_create=%.2f ms dispatch=%.2f ms decode=%.2f ms publish=%.2f ms pace=%.2f ms",
                     (void *)movie,
                     (movie->job_start_ns - movie->open_finished_ns) / 1000000.0,
                     movie->registered_ns ? (movie->job_start_ns - movie->registered_ns) / 1000000.0 : 0.0,
                     movie->worker_create_ns / 1000000.0,
                     (start - movie->job_start_ns) / 1000000.0,
                     (mid - start) / 1000000.0, publish / 1000000.0, pace / 1000000.0);
            movie->first_frame_logged = true;
        }
        movie->profile_decode_ns += mid - start;
        movie->profile_publish_ns += publish;
        movie->profile_decodes += movie->decoded - decoded_before;
        if (++movie->profile_frames == 30 || target == movie->guest.frames) {
            log_info("Bink performance: %ux%u decode=%.2f ms/decoded frame (%u) publish=%.2f ms/frame (%u) pace=%.2f ms/frame configured_threads=%d active_thread_type=%d",
                     movie->guest.width, movie->guest.height,
                     movie->profile_decodes ? movie->profile_decode_ns / (1000000.0 * movie->profile_decodes) : 0.0,
                     movie->profile_decodes, movie->profile_publish_ns / (1000000.0 * movie->profile_frames),
                     movie->profile_frames, movie->profile_pace_ns / (1000000.0 * movie->profile_frames),
                     movie->decoder->thread_count, movie->decoder->active_thread_type);
            movie->profile_frames = movie->profile_decodes = 0;
            movie->profile_decode_ns = movie->profile_publish_ns = movie->profile_pace_ns = 0;
        }
    }
    return ret;
}

static void bink_set_decode_result(struct bink_movie *movie, int ret)
{
    movie->result = ret;
    if (ret < 0) {
        movie->guest.read_error = 1;
        bink_audio_rewind(movie);
        bink_log_av_error("decode/publish", ret);
    }
}

/* A single host worker per active movie. Guest thread numbers are advisory;
 * no guest code or guest callbacks execute on this host pthread. */
static void *bink_worker(void *opaque)
{
    struct bink_movie *movie = opaque;
    pthread_mutex_lock(&movie->mutex);
    for (;;) {
        while (!movie->pending && !movie->stop_worker)
            pthread_cond_wait(&movie->cond, &movie->mutex);
        if (movie->stop_worker)
            break;
        movie->pending = false;
        movie->busy = true;
        pthread_mutex_unlock(&movie->mutex);
        int ret = bink_decode_current(movie);
        pthread_mutex_lock(&movie->mutex);
        bink_set_decode_result(movie, ret);
        movie->busy = false;
        pthread_cond_broadcast(&movie->cond);
    }
    pthread_mutex_unlock(&movie->mutex);
    return NULL;
}

static void bink_wait_idle(struct bink_movie *movie)
{
    while (movie->pending || movie->busy)
        pthread_cond_wait(&movie->cond, &movie->mutex);
}

static void *PE_MS_ABI bink_open_with_options(const void *source, const void *options, uint32_t flags)
{
    const uint64_t open_start = monotonic_ns();
    uint8_t header[44];
    if (!guest_read(header, source, sizeof(header)) || memcmp(header, "KB2", 3)) {
        log_warn("BinkOpenWithOptions: caller=%p source=%p flags=%#x (only in-memory KB2 supported)",
                 __builtin_return_address(0), source, flags);
        return NULL;
    }
    uint64_t size = (uint64_t)read_le32(header + 4) + 8;
    uint32_t frames = read_le32(header + 8);
    uint32_t width = read_le32(header + 20);
    uint32_t height = read_le32(header + 24);
    uint32_t rate = read_le32(header + 28);
    uint32_t div = read_le32(header + 32);
    uint32_t tracks = read_le32(header + 40);
    if (size < sizeof(header) || size > BINK_MAX_FILE_SIZE || !frames || frames > 1000000 ||
        !width || width > 7680 || !height || height > 4800 || !rate || !div || tracks > 256) {
        log_warn("BinkOpenWithOptions: caller=%p invalid KB2 header at %p",
                 __builtin_return_address(0), source);
        return NULL;
    }
    struct bink_movie *movie = calloc(1, sizeof(*movie));
    if (!movie) {
        log_warn("BinkOpenWithOptions: caller=%p source=%p options=%p flags=%#x (allocation failed)",
                 __builtin_return_address(0), source, options, flags);
        return NULL;
    }
    atomic_init(&movie->audio_volume, 32768);
    atomic_init(&movie->audio_started, false);
    atomic_init(&movie->audio_stop, false);
    atomic_init(&movie->audio_play, false);
    atomic_init(&movie->audio_dropped, 0);
    movie->audio_applied_volume = 32768; /* SDL default gain is unity. */
    movie->audio_force_volume = true;    /* TODO: Fix this */
    const char *validate = getenv("LOADER_BINK_VALIDATE_PLANES");
    movie->validate_each_frame = validate && !strcmp(validate, "1");
    movie->open_flags = flags;
    movie->guest.width = width;
    movie->guest.height = height;
    movie->guest.frames = frames;
    movie->guest.frame_num = 1;
    movie->guest.frame_rate = rate;
    movie->guest.frame_rate_div = div;
    movie->guest.audio_tracks = tracks;
    movie->size = (size_t)size;
    const uint64_t copy_start = monotonic_ns();
    movie->data = malloc(movie->size);
    if (!movie->data || !guest_read(movie->data, source, movie->size)) {
        log_warn("BinkOpenWithOptions: caller=%p incomplete readable source range at %p",
                 __builtin_return_address(0), source);
        goto fail;
    }
    const uint64_t copy_end = monotonic_ns();
    int ret = bink_initialize_decoder(movie);
    const uint64_t decoder_end = monotonic_ns();
    if (ret < 0) {
        char message[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, message, sizeof(message));
        log_warn("BinkOpenWithOptions: caller=%p source=%p decoder error=%s (%d)",
                 __builtin_return_address(0), source, message, ret);
        goto fail;
    }
    bink_audio_open(movie);
    bink_make_color_space(movie->guest.color_space, movie->decoder->colorspace,
                          movie->decoder->color_range);
    log_info("Bink color matrix: handle=%p colorspace=%d range=%d Cr=(%.6f,%.6f,%.6f) Cb=(%.6f,%.6f,%.6f) Y=%.6f",
             (void *)movie, (int)movie->decoder->colorspace,
             (int)movie->decoder->color_range,
             movie->guest.color_space[0][0], movie->guest.color_space[0][1],
             movie->guest.color_space[0][2], movie->guest.color_space[1][0],
             movie->guest.color_space[1][1], movie->guest.color_space[1][2],
             movie->guest.color_space[3][0]);
    if (pthread_mutex_init(&movie->mutex, NULL)) {
        log_warn("BinkOpenWithOptions: caller=%p source=%p (mutex initialization failed)",
                 __builtin_return_address(0), source);
        goto fail;
    }
    pthread_condattr_t attr;
    int cond_ret = pthread_condattr_init(&attr);
    if (!cond_ret) {
        cond_ret = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        if (!cond_ret)
            cond_ret = pthread_cond_init(&movie->cond, &attr);
        pthread_condattr_destroy(&attr);
    }
    if (cond_ret) {
        log_warn("BinkOpenWithOptions: caller=%p source=%p (condition initialization failed)",
                 __builtin_return_address(0), source);
        pthread_mutex_destroy(&movie->mutex);
        goto fail;
    }
    log_info("BinkOpenWithOptions: caller=%p source=%p options=%p flags=%#x handle=%p KB2%c %ux%u frames=%u rate=%u/%u tracks=%u bytes=%zu (Librempeg, optional SDL3 audio)",
             __builtin_return_address(0), source, options, flags, (void *)movie,
             header[3], width, height, frames, rate, div, tracks, movie->size);
    movie->open_finished_ns = monotonic_ns();
    log_info("Bink open timing: handle=%p input_copy=%.2f ms decoder_init=%.2f ms total=%.2f ms",
             (void *)movie, (copy_end - copy_start) / 1000000.0,
             (decoder_end - copy_end) / 1000000.0,
             (movie->open_finished_ns - open_start) / 1000000.0);
    return movie;
fail:
    bink_release_decoder(movie);
    free(movie);
    return NULL;
}

static void PE_MS_ABI bink_get_frame_buffers_info(void *handle, void *out)
{
    struct bink_movie *movie = handle;
    if (!movie || !out) {
        log_warn("BinkGetFrameBuffersInfo: caller=%p handle=%p out=%p (invalid arguments)",
                 __builtin_return_address(0), handle, out);
        return;
    }
    struct bink_frame_buffers info;
    bink_make_buffer_info(movie, &info);
    if (!guest_write(out, &info, sizeof(info))) {
        log_warn("BinkGetFrameBuffersInfo: caller=%p invalid output=%p",
                 __builtin_return_address(0), out);
        return;
    }
    log_info("BinkGetFrameBuffersInfo: caller=%p handle=%p out=%p size=%zu flags=%#x buffers=%u YA=%ux%u UV=%ux%u alpha=%u (experimental ABI)",
             __builtin_return_address(0), handle, out, sizeof(info), movie->open_flags, info.total_frames, info.ya_width, info.ya_height,
             info.chroma_width, info.chroma_height, (unsigned)movie->alpha);
}

static void PE_MS_ABI bink_register_frame_buffers(void *handle, void *buffers)
{
    struct bink_movie *movie = handle;
    if (!movie || !buffers) {
        log_warn("BinkRegisterFrameBuffers: caller=%p handle=%p buffers=%p (invalid arguments)",
                 __builtin_return_address(0), handle, buffers);
        return;
    }
    struct bink_frame_buffers info, expected;
    bool invalid_plane = false;
    bink_make_buffer_info(movie, &expected);
    pthread_mutex_lock(&movie->mutex);
    bink_wait_idle(movie);
    movie->registered = false;
    if (!guest_read(&info, buffers, sizeof(info)) || !info.total_frames ||
        info.total_frames > BINK_FRAME_SLOTS || info.ya_width != expected.ya_width ||
        info.ya_height != expected.ya_height || info.chroma_width != expected.chroma_width ||
        info.chroma_height != expected.chroma_height)
        goto fail;
    for (unsigned i = 0; i < info.total_frames; ++i) {
        for (unsigned j = 0; j < (movie->alpha ? 4u : 3u); ++j) {
            bool chroma = j == 1 || j == 2;
            struct bink_plane *plane = &info.frames[i].plane[j];
            if (!bink_validate_plane(plane, chroma ? info.chroma_width : info.ya_width,
                                     chroma ? info.chroma_height : info.ya_height)) {
                log_warn("BinkRegisterFrameBuffers: caller=%p invalid plane slot=%u plane=%u ptr=%p pitch=%u",
                         __builtin_return_address(0), i, j, plane->buffer, plane->pitch);
                invalid_plane = true;
                goto fail;
            }
        }
    }
    movie->buffers = info;
    movie->guest_buffers = buffers;
    movie->registered = true;
    movie->clock_started = false;
    movie->job_deadline_ns = 0;
    movie->registered_ns = monotonic_ns();
    log_info("BinkRegisterFrameBuffers: caller=%p handle=%p buffers=%p count=%u",
             __builtin_return_address(0), handle, buffers, info.total_frames);
    pthread_mutex_unlock(&movie->mutex);
    return;
fail:
    movie->guest_buffers = NULL;
    movie->guest.read_error = 1;
    if (!invalid_plane)
        log_warn("BinkRegisterFrameBuffers: caller=%p rejected experimental framebuffer descriptor %p",
                 __builtin_return_address(0), buffers);
    pthread_mutex_unlock(&movie->mutex);
}

static int32_t PE_MS_ABI bink_do_frame(void *handle)
{
    log_info("BinkDoFrame: caller=%p handle=%p",
             __builtin_return_address(0), handle);
    struct bink_movie *movie = handle;
    if (!movie)
        return 1;
    pthread_mutex_lock(&movie->mutex);
    bink_wait_idle(movie);
    bink_begin_job(movie, monotonic_ns());
    movie->busy = true;
    /* Do not hold the movie mutex during expensive decoding or pacing. */
    pthread_mutex_unlock(&movie->mutex);
    int ret = bink_decode_current(movie);
    pthread_mutex_lock(&movie->mutex);
    bink_set_decode_result(movie, ret);
    movie->busy = false;
    pthread_cond_broadcast(&movie->cond);
    pthread_mutex_unlock(&movie->mutex);
    return ret < 0 ? 1 : 0;
}

static int32_t PE_MS_ABI bink_do_frame_async_multi(void *handle, const uint32_t *threads, int32_t count)
{
    log_info("BinkDoFrameAsyncMulti: caller=%p handle=%p threads=%p count=%d",
             __builtin_return_address(0), handle, (const void *)threads, count);
    struct bink_movie *movie = handle;
    /* Guest thread IDs are advisory in this adapter. A zero-count
     * submission still needs decoding on our per-movie host worker. */
    if (!movie || count < 0 || (count > 0 && !threads))
        return 0;
    pthread_mutex_lock(&movie->mutex);
    if (!movie->registered || movie->pending || movie->busy) {
        pthread_mutex_unlock(&movie->mutex);
        return 0;
    }
    const uint64_t submitted = monotonic_ns();
    if (!movie->worker_started) {
        if (pthread_create(&movie->worker, NULL, bink_worker, movie)) {
            pthread_mutex_unlock(&movie->mutex);
            return 0;
        }
        movie->worker_started = true;
        movie->worker_create_ns = monotonic_ns() - submitted;
    }
    bink_begin_job(movie, submitted);
    movie->pending = true;
    movie->result = 0;
    pthread_cond_signal(&movie->cond);
    pthread_mutex_unlock(&movie->mutex);
    return 1;
}

static int32_t PE_MS_ABI bink_do_frame_async_wait(void *handle, int32_t timeout_us)
{
    log_info("BinkDoFrameAsyncWait: caller=%p handle=%p timeout_us=%d",
             __builtin_return_address(0), handle, timeout_us);
    struct bink_movie *movie = handle;
    if (!movie)
        return 0;
    pthread_mutex_lock(&movie->mutex);
    if (timeout_us < 0) {
        bink_wait_idle(movie);
    } else if (timeout_us > 0) {
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_sec += timeout_us / 1000000;
        until.tv_nsec += (long)(timeout_us % 1000000) * 1000L;
        if (until.tv_nsec >= 1000000000L) {
            ++until.tv_sec;
            until.tv_nsec -= 1000000000L;
        }
        while (movie->pending || movie->busy) {
            if (pthread_cond_timedwait(&movie->cond, &movie->mutex, &until))
                break;
        }
    }
    /* Completion and successful decoding are distinct. On decode error the
     * guest read_error field is set and the host logs the actual error. */
    int32_t done = !movie->pending && !movie->busy;
    pthread_mutex_unlock(&movie->mutex);
    return done;
}

static void PE_MS_ABI bink_close(void *handle)
{
    struct bink_movie *movie = handle;
    if (!movie) {
        log_warn("BinkClose: caller=%p handle=%p (invalid handle)",
                 __builtin_return_address(0), handle);
        return;
    }
    pthread_mutex_lock(&movie->mutex);
    bink_wait_idle(movie);
    movie->stop_worker = true;
    pthread_cond_signal(&movie->cond);
    pthread_mutex_unlock(&movie->mutex);
    if (movie->worker_started)
        pthread_join(movie->worker, NULL);
    log_info("BinkClose: caller=%p handle=%p decoded=%u",
             __builtin_return_address(0), handle, movie->decoded);
    pthread_cond_destroy(&movie->cond);
    pthread_mutex_destroy(&movie->mutex);
    bink_release_decoder(movie);
    free(movie);
}

static void PE_MS_ABI bink_next_frame(void *handle)
{
    log_info("BinkNextFrame: caller=%p handle=%p",
             __builtin_return_address(0), handle);
    struct bink_movie *movie = handle;
    if (!movie)
        return;
    pthread_mutex_lock(&movie->mutex);
    bink_wait_idle(movie);
    if (movie->guest.frame_num < movie->guest.frames) {
        ++movie->guest.frame_num;
    } else if (movie->loop) {
        movie->guest.frame_num = 1;
        movie->clock_started = false;
        int ret = bink_rewind(movie);
        bink_set_decode_result(movie, ret);
    }
    pthread_mutex_unlock(&movie->mutex);
}

static void PE_MS_ABI bink_goto(void *handle, uint32_t frame, int32_t flags)
{
    struct bink_movie *movie = handle;
    if (!movie || !frame || frame > movie->guest.frames) {
        log_warn("BinkGoto: caller=%p handle=%p frame=%u flags=%#x (invalid arguments)",
                 __builtin_return_address(0), handle, frame, (unsigned)flags);
        return;
    }
    pthread_mutex_lock(&movie->mutex);
    bink_wait_idle(movie);
    if (frame < movie->decoded || movie->audio_output) {
        int ret = bink_rewind(movie);
        if (ret < 0) {
            log_warn("BinkGoto: caller=%p handle=%p frame=%u flags=%#x rewind_error=%d",
                     __builtin_return_address(0), handle, frame, (unsigned)flags, ret);
            bink_set_decode_result(movie, ret);
            pthread_mutex_unlock(&movie->mutex);
            return;
        }
    }
    bink_audio_seek_target(movie, frame);
    /* Decode forward on the next DoFrame, including dependency frames. */
    movie->guest.frame_num = frame;
    movie->clock_started = false;
    log_info("BinkGoto: caller=%p handle=%p frame=%u flags=%#x (exact deferred seek)",
             __builtin_return_address(0), handle, frame, (unsigned)flags);
    pthread_mutex_unlock(&movie->mutex);
}

static uint32_t PE_MS_ABI bink_get_key_frame(void *handle, uint32_t frame, int32_t flags)
{
    log_info("BinkGetKeyFrame: caller=%p handle=%p frame=%u flags=%#x",
             __builtin_return_address(0), handle, frame, (unsigned)flags);
    struct bink_movie *movie = handle;
    if (!movie || !frame || frame > movie->guest.frames)
        return 0;
    pthread_mutex_lock(&movie->mutex);
    bink_wait_idle(movie);
    AVStream *stream = movie->format->streams[movie->video_stream];
    int64_t t = (int64_t)frame - 1;
    int64_t prev_t = t - !!(flags & 128);
    int64_t next_t = t + !!(flags & 128);
    int prev = av_index_search_timestamp(stream, prev_t, AVSEEK_FLAG_BACKWARD);
    int next = av_index_search_timestamp(stream, next_t, 0);
    uint32_t before = 0, after = 0;
    if (prev >= 0) {
        const AVIndexEntry *e = avformat_index_get_entry(stream, prev);
        if (e)
            before = (uint32_t)e->timestamp + 1;
    }
    if (next >= 0) {
        const AVIndexEntry *e = avformat_index_get_entry(stream, next);
        if (e)
            after = (uint32_t)e->timestamp + 1;
    }
    uint32_t result = before;
    switch (flags & 127) {
    case 1:
        result = after;
        break;
    case 2:
        if (!before || (after && after - frame < frame - before))
            result = after;
        break;
    default:
        break;
    }
    pthread_mutex_unlock(&movie->mutex);
    return result;
}

static int32_t PE_MS_ABI bink_wait(void *handle)
{
    log_info("BinkWait: caller=%p handle=%p",
             __builtin_return_address(0), handle);
    struct bink_movie *movie = handle;
    if (!movie)
        return 0;
    pthread_mutex_lock(&movie->mutex);
    /* BinkWait is a timing poll, not BinkDoFrameAsyncWait. Before the first
     * frame or a seek it is immediately ready. For a pending decode, use
     * its immutable timing deadline rather than waiting for completion.
     * After a successful publication, count elapsed decode time toward the
     * next submission interval instead of starting another full period. */
    int32_t wait = movie->paused;
    if (!wait) {
        const uint64_t now = monotonic_ns();
        if (movie->pending || movie->busy)
            wait = now < movie->job_deadline_ns;
        else if (movie->clock_started && movie->guest.frame_num == movie->guest.last_frame_num)
            wait = now < movie->job_start_ns + bink_period_ns(movie);
    }
    pthread_mutex_unlock(&movie->mutex);
    return wait;
}

static int32_t PE_MS_ABI bink_pause(void *handle, int32_t pause)
{
    log_info("BinkPause: caller=%p handle=%p pause=%d",
             __builtin_return_address(0), handle, pause);
    struct bink_movie *movie = handle;
    if (!movie)
        return 0;
    pthread_mutex_lock(&movie->mutex);
    bink_wait_idle(movie);
    int32_t previous = movie->paused;
    if (pause && !movie->paused) {
        movie->pause_ns = monotonic_ns();
        movie->paused = true;
        atomic_store(&movie->audio_play, false);
    } else if (!pause && movie->paused) {
        if (movie->clock_started) {
            const uint64_t now = monotonic_ns();
            const uint64_t paused_for = now - movie->pause_ns;
            /* A frame may be decoded/published while paused (initial
             * pre-roll or a seek). Only compensate for the part of the
             * pause after each timestamp was established. A timestamp
             * created during the pause starts running on resume. */
            movie->last_publish_ns = movie->last_publish_ns >= movie->pause_ns
                                         ? now
                                         : movie->last_publish_ns + paused_for;
            movie->job_start_ns = movie->job_start_ns >= movie->pause_ns
                                      ? now
                                      : movie->job_start_ns + paused_for;
        }
        movie->paused = false;
        atomic_store(&movie->audio_play, true);
    }
    pthread_mutex_unlock(&movie->mutex);
    return previous;
}

static void PE_MS_ABI bink_set_will_loop(void *handle, int32_t loop)
{
    log_info("BinkSetWillLoop: caller=%p handle=%p loop=%d",
             __builtin_return_address(0), handle, loop);
    struct bink_movie *movie = handle;
    if (!movie)
        return;
    pthread_mutex_lock(&movie->mutex);
    movie->loop = loop != 0;
    pthread_mutex_unlock(&movie->mutex);
}

static int32_t PE_MS_ABI bink_should_skip(void *handle)
{
    log_info("BinkShouldSkip: caller=%p handle=%p",
             __builtin_return_address(0), handle);
    /* No frame skipping until dependency and presentation rules are known. */
    return 0;
}

static void PE_MS_ABI bink_set_os_file_callbacks(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
{
    atomic_store(&bink_state.file_callbacks[0], a);
    atomic_store(&bink_state.file_callbacks[1], b);
    atomic_store(&bink_state.file_callbacks[2], c);
    atomic_store(&bink_state.file_callbacks[3], d);
    log_info("BinkSetOSFileCallbacks: caller=%p callbacks=[%p,%p,%p,%p] (recorded only)",
             __builtin_return_address(0), (void *)a, (void *)b, (void *)c, (void *)d);
}

static void PE_MS_ABI bink_set_memory(uintptr_t alloc_callback, uintptr_t free_callback)
{
    atomic_store(&bink_state.alloc_callback, alloc_callback);
    atomic_store(&bink_state.free_callback, free_callback);
    log_info("BinkSetMemory: caller=%p alloc=%p free=%p (host allocations used)",
             __builtin_return_address(0), (void *)alloc_callback, (void *)free_callback);
}

static int32_t PE_MS_ABI bink_start_async_thread(int32_t thread_num, const void *param)
{
    if (thread_num < 0) {
        log_warn("BinkStartAsyncThread: caller=%p thread=%d param=%p (invalid thread)",
                 __builtin_return_address(0), thread_num, param);
        return 0;
    }
    log_info("BinkStartAsyncThread: caller=%p thread=%d param=%p (lazy per-movie host worker)",
             __builtin_return_address(0), thread_num, param);
    return 1;
}

static int32_t PE_MS_ABI bink_request_stop_async_threads_multi(uintptr_t arg0, uintptr_t arg1)
{
    log_info("BinkRequestStopAsyncThreadsMulti: caller=%p args=%#llx,%#llx (workers owned by movies)",
             __builtin_return_address(0), (unsigned long long)arg0, (unsigned long long)arg1);
    return 1;
}

static int32_t PE_MS_ABI bink_wait_stop_async_threads_multi(uintptr_t arg0, uintptr_t arg1)
{
    log_info("BinkWaitStopAsyncThreadsMulti: caller=%p args=%#llx,%#llx (joined at BinkClose)",
             __builtin_return_address(0), (unsigned long long)arg0, (unsigned long long)arg1);
    return 1;
}

static int32_t PE_MS_ABI bink_set_sound_system(uintptr_t callback, uintptr_t param)
{
    atomic_store(&bink_state.sound_callback, callback);
    atomic_store(&bink_state.sound_param, param);
    const bool ready = bink_audio_ready();
    log_info("BinkSetSoundSystem: caller=%p callback=%p param=%p host SDL3=%d (guest callback not invoked)",
             __builtin_return_address(0), (void *)callback, (void *)param, ready);
    return ready ? 1 : 0;
}

static void PE_MS_ABI bink_set_volume(void *handle, uint32_t track, int32_t volume)
{
    struct bink_movie *movie = handle;
    if (!movie)
        return;
    /* Track ID is immutable once the handle has been returned. Do not read
     * audio_output here: the decode worker may destroy it on decode error. */
    if (track != movie->audio_track_id)
        return;
    int old = atomic_exchange_explicit(&movie->audio_volume, volume, memory_order_relaxed);
    if (old != volume)
        log_info("BinkSetVolume: caller=%p handle=%p track=%u volume=%d",
                 __builtin_return_address(0), handle, track, volume);
}

static int32_t PE_MS_ABI bink_get_platform_info(int32_t query, void *out)
{
    log_warn("BinkGetPlatformInfo: caller=%p query=%d out=%p (unknown output ABI)",
             __builtin_return_address(0), query, out);
    return 0;
}

static void PE_MS_ABI bink_free_globals(void)
{
    log_info("BinkFreeGlobals: caller=%p (decoder state owned by each movie)",
             __builtin_return_address(0));
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkClose", bink_close, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkDoFrame", bink_do_frame, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkDoFrameAsyncMulti", bink_do_frame_async_multi, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkDoFrameAsyncWait", bink_do_frame_async_wait, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkFreeGlobals", bink_free_globals, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkGetFrameBuffersInfo", bink_get_frame_buffers_info, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkGetKeyFrame", bink_get_key_frame, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkGetPlatformInfo", bink_get_platform_info, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkGoto", bink_goto, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkNextFrame", bink_next_frame, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkOpenWithOptions", bink_open_with_options, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkPause", bink_pause, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkRegisterFrameBuffers", bink_register_frame_buffers, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkRequestStopAsyncThreadsMulti", bink_request_stop_async_threads_multi, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetMemory", bink_set_memory, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetOSFileCallbacks", bink_set_os_file_callbacks, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetSoundSystem", bink_set_sound_system, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetVolume", bink_set_volume, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetWillLoop", bink_set_will_loop, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkShouldSkip", bink_should_skip, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkStartAsyncThread", bink_start_async_thread, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkWait", bink_wait, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkWaitStopAsyncThreadsMulti", bink_wait_stop_async_threads_multi, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
