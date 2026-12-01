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

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>

#include <iat_patch.h>
#include <host.h>
#include <log.h>

/* Experimental CPU-decoding adapter. No game assets or vendor DLL required.
 * ABI references: Leonida/docs/movies.md (HBINK prefix) and
 * hoshino-114514/gta6-video-reader/skill/assets/src/binkdec.c (framebuffers).
 * Memory-backed KB2 only. Audio output, options, guest callbacks and exact
 * Scarlett scheduling semantics are not implemented. */
#define BINK_FRAME_SLOTS 3u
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
    uint32_t decoded;
    uint32_t displayed_slot;
    bool alpha;
    bool registered;
    bool loop;
    bool paused;
    bool clock_started;
    uint64_t clock_ns;
    uint64_t pause_ns;
    uint32_t clock_frame;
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
    uint64_t profile_decode_ns, profile_publish_ns;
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
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (int64_t)movie->pos; break;
    case SEEK_END: base = (int64_t)movie->size; break;
    default: return AVERROR(EINVAL);
    }
    if (offset < -base || offset > (int64_t)movie->size - base)
        return AVERROR(EINVAL);
    movie->pos = (size_t)(base + offset);
    return (int64_t)movie->pos;
}

static void bink_release_decoder(struct bink_movie *movie)
{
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
    /* Existing Bink2 builds expose neither threading capability. Enable
     * threading only when the installed decoder actually implements it. */
    int threads = 0;
    if (codec->capabilities & AV_CODEC_CAP_SLICE_THREADS) threads |= FF_THREAD_SLICE;
    if (codec->capabilities & AV_CODEC_CAP_FRAME_THREADS) threads |= FF_THREAD_FRAME;
    /* This wrapper expects one output frame per packet (no delayed frames).
     * Slice threads preserve that contract; frame threads may not. */
    movie->decoder->thread_type = threads & FF_THREAD_SLICE;
    movie->decoder->thread_count = movie->decoder->thread_type ? 0 : 1;
    ret = avcodec_open2(movie->decoder, codec, NULL);
    if (ret < 0)
        return ret;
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
        kr = 0.299; kb = 0.114; break;
    case AVCOL_SPC_FCC:
        kr = 0.30; kb = 0.11; break;
    case AVCOL_SPC_SMPTE240M:
        kr = 0.212; kb = 0.087; break;
    case AVCOL_SPC_BT2020_NCL:
        kr = 0.2627; kb = 0.0593; break;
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
    /* Librempeg Bink2 uses 32-aligned coded dimensions. Exact Scarlett
     * padding and number of buffers are experimental for this adapter. */
    info->total_frames = BINK_FRAME_SLOTS;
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
    if (!guest_write((uint8_t *)movie->guest_buffers + offsetof(struct bink_frame_buffers, frame_index),
                     &slot, sizeof(slot)))
        return AVERROR(EFAULT);
    movie->displayed_slot = slot;
    movie->guest.last_frame_num = movie->guest.frame_num;
    if (!movie->clock_started) {
        movie->clock_started = true;
        movie->clock_frame = movie->guest.frame_num;
        movie->clock_ns = monotonic_ns();
    }
    if (movie->guest.frame_num == 1 || movie->guest.frame_num % 30 == 0 ||
        movie->guest.frame_num == movie->guest.frames) {
        log_info("Bink frame: handle=%p frame=%u/%u slot=%u", (void *)movie,
                 movie->guest.frame_num, movie->guest.frames, slot);
    }
    return 0;
}

/* Librempeg's current Bink2 decoder has no delayed-frame capability and
 * produces one frame per video packet. Audio packets are deliberately skipped. */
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
    int ret = 0;
    if (target < movie->decoded) {
        ret = bink_rewind(movie);
        if (ret < 0)
            return ret;
    }
    uint64_t start = monotonic_ns();
    unsigned decoded_before = movie->decoded;
    while (movie->decoded < target) {
        ret = bink_decode_one(movie);
        if (ret < 0)
            return ret;
    }
    uint64_t mid = monotonic_ns();
    ret = bink_publish_frame(movie);
    if (ret >= 0) {
        movie->profile_decode_ns += mid - start;
        movie->profile_publish_ns += monotonic_ns() - mid;
        movie->profile_decodes += movie->decoded - decoded_before;
        if (++movie->profile_frames == 30 || target == movie->guest.frames) {
            log_info("Bink performance: %ux%u decode=%.2f ms/decoded frame (%u) publish=%.2f ms/frame (%u) active_thread_type=%d",
                movie->guest.width, movie->guest.height,
                movie->profile_decodes ? movie->profile_decode_ns / (1000000.0 * movie->profile_decodes) : 0.0,
                movie->profile_decodes, movie->profile_publish_ns / (1000000.0 * movie->profile_frames),
                movie->profile_frames, movie->decoder->active_thread_type);
            movie->profile_frames = movie->profile_decodes = 0;
            movie->profile_decode_ns = movie->profile_publish_ns = 0;
        }
    }
    return ret;
}

static void bink_set_decode_result(struct bink_movie *movie, int ret)
{
    movie->result = ret;
    if (ret < 0) {
        movie->guest.read_error = 1;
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
    const char *validate = getenv("LOADER_BINK_VALIDATE_PLANES");
    movie->validate_each_frame = validate && !strcmp(validate, "1");
    movie->guest.width = width;
    movie->guest.height = height;
    movie->guest.frames = frames;
    movie->guest.frame_num = 1;
    movie->guest.frame_rate = rate;
    movie->guest.frame_rate_div = div;
    movie->guest.audio_tracks = tracks;
    movie->size = (size_t)size;
    movie->data = malloc(movie->size);
    if (!movie->data || !guest_read(movie->data, source, movie->size)) {
        log_warn("BinkOpenWithOptions: caller=%p incomplete readable source range at %p",
                 __builtin_return_address(0), source);
        goto fail;
    }
    int ret = bink_initialize_decoder(movie);
    if (ret < 0) {
        char message[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(ret, message, sizeof(message));
        log_warn("BinkOpenWithOptions: caller=%p source=%p decoder error=%s (%d)",
                 __builtin_return_address(0), source, message, ret);
        goto fail;
    }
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
    if (pthread_cond_init(&movie->cond, NULL)) {
        log_warn("BinkOpenWithOptions: caller=%p source=%p (condition initialization failed)",
                 __builtin_return_address(0), source);
        pthread_mutex_destroy(&movie->mutex);
        goto fail;
    }
    log_info("BinkOpenWithOptions: caller=%p source=%p options=%p flags=%#x handle=%p KB2%c %ux%u frames=%u rate=%u/%u tracks=%u bytes=%zu (Librempeg, video only)",
             __builtin_return_address(0), source, options, flags, (void *)movie,
             header[3], width, height, frames, rate, div, tracks, movie->size);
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
    log_info("BinkGetFrameBuffersInfo: caller=%p handle=%p out=%p size=%zu buffers=%u YA=%ux%u UV=%ux%u alpha=%u (experimental ABI)",
             __builtin_return_address(0), handle, out, sizeof(info), info.total_frames, info.ya_width, info.ya_height,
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
    int ret = bink_decode_current(movie);
    bink_set_decode_result(movie, ret);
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
    if (!movie->worker_started) {
        if (pthread_create(&movie->worker, NULL, bink_worker, movie)) {
            pthread_mutex_unlock(&movie->mutex);
            return 0;
        }
        movie->worker_started = true;
    }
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
        clock_gettime(CLOCK_REALTIME, &until);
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
    if (frame < movie->decoded) {
        int ret = bink_rewind(movie);
        if (ret < 0) {
            log_warn("BinkGoto: caller=%p handle=%p frame=%u flags=%#x rewind_error=%d",
                     __builtin_return_address(0), handle, frame, (unsigned)flags, ret);
            bink_set_decode_result(movie, ret);
            pthread_mutex_unlock(&movie->mutex);
            return;
        }
    }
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
    int32_t wait = movie->paused;
    /* Worker may update the clock while decoding. Do not inspect its fields
     * until completion has been published under the mutex. */
    if (movie->pending || movie->busy) {
        wait = 1;
    } else if (!wait && movie->clock_started) {
        uint32_t next = movie->guest.frame_num;
        if (movie->guest.last_frame_num >= next)
            next = movie->guest.last_frame_num + 1;
        uint32_t elapsed_frames = next > movie->clock_frame ? next - movie->clock_frame : 0;
        const long double period = 1000000000.0L *
                                   movie->guest.frame_rate_div / movie->guest.frame_rate;
        const long double due = (long double)elapsed_frames * period;
        const uint64_t now = monotonic_ns();
        const long double elapsed = (long double)(now - movie->clock_ns);
        wait = elapsed < due;
        /* Bound catch-up after a stall. Grant this frame now, then schedule
         * the next relative to this grant rather than replaying a backlog.
         * Keep the original clock for small jitter so decode time overlaps
         * the frame period. This is a video-only pacing policy, not A/V sync. */
        if (!wait && elapsed - due >= period) {
            movie->clock_frame = next;
            movie->clock_ns = now;
        }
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
    } else if (!pause && movie->paused) {
        if (movie->clock_started)
            movie->clock_ns += monotonic_ns() - movie->pause_ns;
        movie->paused = false;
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
    log_warn("BinkSetSoundSystem: caller=%p callback=%p param=%p (audio output unsupported)",
             __builtin_return_address(0), (void *)callback, (void *)param);
    return 0;
}

static void PE_MS_ABI bink_set_volume(void *handle, uint32_t track, int32_t volume)
{
    log_info("BinkSetVolume: caller=%p handle=%p track=%u volume=%d (audio output unsupported)",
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
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetSoundSystem", bink_set_sound_system, IAT_PATCH_ERROR_STUB),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetVolume", bink_set_volume, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetWillLoop", bink_set_will_loop, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkShouldSkip", bink_should_skip, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkStartAsyncThread", bink_start_async_thread, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkWait", bink_wait, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkWaitStopAsyncThreadsMulti", bink_wait_stop_async_threads_multi, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
