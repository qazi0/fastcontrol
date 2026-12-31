/*
 * fastcontrol: Linux Capture Pipeline (PipeWire stream to encoded frames)
 *
 * One worker thread per pipeline owns the compositor session, the PipeWire stream and the
 * encoder, so nothing but the settings block is shared. It sleeps in poll() until the compositor
 * delivers a changed frame, a setting changes, or the once-a-second repeat of a still screen
 * is due.
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "md_linux_internal.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/debug/types.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>

#define MIN_FRAME_DIM     128u
#define MAX_STREAM_DIM    16384u
#define MIN_FPS           1u
#define MAX_FPS           240u
#define DEFAULT_FPS       60u
#define HEARTBEAT_US      1000000u
#define SOURCE_LOST_US    2000000u
/* The compositor sends one picture at once, even of a still screen. */
#define FIRST_PICTURE_US  5000000u
#define MAX_CURSOR_DIM    128u /* largest bitmap a cursor shape message carries */
#define MAX_SOURCE_CURSOR 384u
#define SESSION_FDS       12u
#define US_PER_S          1000000u

#define CURSOR_META_SIZE(dim) \
    (sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + (size_t)(dim) * (dim) * 4u)

typedef struct CaptureSettings {
    MdVideoCodec codec;
    uint16_t width;
    uint16_t height;
    uint16_t fps;
    uint32_t bitrate_kbps;
    bool client_cursor;
    MdLinuxCursorShapeCallback shape_cb;
    MdLinuxCursorMoveCallback move_cb;
    void *cursor_ctx;
} CaptureSettings;

/* Shared by all pipelines: a viewer drops every frame that is not newer than its last one, and
 * the host replaces the pipeline under a connected viewer when the session has to be opened
 * again. */
static _Atomic uint32_t g_next_frame_id = 1u;

struct MdCapturePipeline {
    MdEncodedFrameCallback cb;
    void *cb_ctx;
    char data_dir[512];

    pthread_mutex_t lock;
    CaptureSettings settings;

    int stop_fd;
    int wake_fd;
    pthread_t thread;
    bool joinable;
    _Atomic bool running;
    _Atomic bool force_idr;
    _Atomic int exit_status;
};

typedef struct CursorShape {
    bool known;
    bool visible;
    uint16_t width;
    uint16_t height;
    uint16_t hot_x;
    uint16_t hot_y;
    uint32_t id;
    uint8_t bgra[MAX_CURSOR_DIM * MAX_CURSOR_DIM * 4u];
} CursorShape;

/* Worker state for one compositor session. */
typedef struct Capture {
    MdCapturePipeline *pipe;
    CaptureSettings settings;
    MdLinuxSession *session;

    struct pw_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct spa_hook core_listener;
    struct pw_stream *stream;
    struct spa_hook stream_listener;
    bool failed;
    bool seen_picture;
    uint64_t source_deadline_us; /* when a stream without pictures counts as lost */
    bool shm_only;

    struct spa_video_info_raw format;
    bool has_format;
    struct pw_buffer *picture; /* newest frame, kept so a still screen survives a new encoder */
    uint64_t picture_us;
    bool fresh; /* the picture has not been encoded yet */

    MdLinuxEncoder *enc;
    MdVideoCodec enc_requested_codec;
    uint16_t enc_w;
    uint16_t enc_h;
    uint16_t enc_fps;
    uint32_t enc_kbps;
    bool loaded; /* the encoder holds a picture and can encode it again */
    uint64_t last_encode_us;

    CursorShape cursor;
} Capture;

/* =========================================================================
 * Codec support
 * ========================================================================= */

static pthread_once_t g_support_once = PTHREAD_ONCE_INIT;
typedef struct CodecSupport {
    bool available;
    uint16_t max_w;
    uint16_t max_h;
} CodecSupport;
static CodecSupport g_hevc;
static CodecSupport g_h264;

static void probe_codecs(void) {
    g_hevc.available = md_linux_encoder_supports(MD_CODEC_HEVC, &g_hevc.max_w, &g_hevc.max_h);
    g_h264.available = md_linux_encoder_supports(MD_CODEC_H264, &g_h264.max_w, &g_h264.max_h);
}

bool md_linux_capture_supported(void) {
    (void)pthread_once(&g_support_once, probe_codecs);
    return g_hevc.available || g_h264.available;
}

static MdVideoCodec usable_codec(MdVideoCodec requested) {
    (void)pthread_once(&g_support_once, probe_codecs);
    if (requested == MD_CODEC_H264) return g_h264.available ? MD_CODEC_H264 : MD_CODEC_HEVC;
    return g_hevc.available ? MD_CODEC_HEVC : MD_CODEC_H264;
}

/* =========================================================================
 * Encoding
 * ========================================================================= */

/* The largest even size with the stream's shape that fits the viewer (0 asks for the stream's own
 * size) and the encoder; never larger than the stream itself. */
static void fit_size(const CaptureSettings *cfg, uint32_t src_w, uint32_t src_h, uint16_t *out_w,
                     uint16_t *out_h) {
    const CodecSupport *codec = cfg->codec == MD_CODEC_H264 ? &g_h264 : &g_hevc;
    uint32_t max_w = cfg->width > 0u && cfg->width < codec->max_w ? cfg->width : codec->max_w;
    uint32_t max_h = cfg->height > 0u && cfg->height < codec->max_h ? cfg->height : codec->max_h;
    double scale = 1.0;
    if ((double)max_w / src_w < scale) scale = (double)max_w / src_w;
    if ((double)max_h / src_h < scale) scale = (double)max_h / src_h;
    uint32_t w = (uint32_t)(src_w * scale + 0.5) & ~1u;
    uint32_t h = (uint32_t)(src_h * scale + 0.5) & ~1u;
    *out_w = (uint16_t)(w < MIN_FRAME_DIM ? MIN_FRAME_DIM : w);
    *out_h = (uint16_t)(h < MIN_FRAME_DIM ? MIN_FRAME_DIM : h);
}

static void drop_encoder(Capture *c) {
    md_linux_encoder_destroy(c->enc);
    c->enc = NULL;
    c->loaded = false;
}

/* The rate frames can really arrive at. The encoder shares the bitrate out between the frames it is
 * told to expect, so a viewer that asks for 120 fps of a 60 Hz screen would get half of it. */
static uint16_t expected_fps(const Capture *c) {
    const struct spa_fraction *max = &c->format.max_framerate;
    if (max->num == 0u || max->denom == 0u) return c->settings.fps;
    uint32_t refresh = (max->num + max->denom - 1u) / max->denom;
    return refresh < c->settings.fps ? (uint16_t)refresh : c->settings.fps;
}

/* Create, retune or replace the encoder so it matches the stream and the settings. */
static MdStatus ensure_encoder(Capture *c) {
    uint16_t fps = expected_fps(c);
    uint16_t w = 0u;
    uint16_t h = 0u;
    fit_size(&c->settings, c->format.size.width, c->format.size.height, &w, &h);
    if (c->enc != NULL && (w != c->enc_w || h != c->enc_h ||
                           c->settings.codec != c->enc_requested_codec)) {
        drop_encoder(c);
    }
    if (c->enc == NULL) {
        MdStatus st = md_linux_encoder_create(c->settings.codec, w, h, fps,
                                              c->settings.bitrate_kbps, &c->enc);
        if (st != MD_OK) {
            fprintf(stderr, "screen: no hardware encoder for %ux%u\n", (unsigned)w, (unsigned)h);
            return st;
        }
        c->enc_requested_codec = c->settings.codec;
        c->enc_w = w;
        c->enc_h = h;
    } else if (fps != c->enc_fps || c->settings.bitrate_kbps != c->enc_kbps) {
        md_linux_encoder_set_rate(c->enc, c->settings.bitrate_kbps, fps);
    }
    c->enc_fps = fps;
    c->enc_kbps = c->settings.bitrate_kbps;
    return MD_OK;
}

static uint32_t drm_format_of(enum spa_video_format format) {
    switch (format) {
        case SPA_VIDEO_FORMAT_BGRx: return DRM_FORMAT_XRGB8888;
        case SPA_VIDEO_FORMAT_BGRA: return DRM_FORMAT_ARGB8888;
        case SPA_VIDEO_FORMAT_RGBx: return DRM_FORMAT_XBGR8888;
        case SPA_VIDEO_FORMAT_RGBA: return DRM_FORMAT_ABGR8888;
        default:                    return 0u;
    }
}

static void release_picture(Capture *c) {
    if (c->picture != NULL) (void)pw_stream_queue_buffer(c->stream, c->picture);
    c->picture = NULL;
    c->fresh = false;
}

static void update_stream_params(Capture *c);

static MdStatus load_picture(Capture *c) {
    const struct spa_data *d = &c->picture->buffer->datas[0];
    bool dmabuf = d->type == SPA_DATA_DmaBuf;
    MdLinuxImage img = {
        .drm_format = drm_format_of(c->format.format),
        .width = (uint16_t)c->format.size.width,
        .height = (uint16_t)c->format.size.height,
        .stride = (uint32_t)d->chunk->stride,
        .offset = d->chunk->offset,
        .dmabuf_fd = dmabuf ? (int)d->fd : -1,
        .modifier = c->format.modifier,
        .data = dmabuf ? NULL : d->data,
    };
    if (!dmabuf && (d->data == NULL || img.stride < (uint32_t)img.width * 4u ||
                    (uint64_t)img.offset + (uint64_t)img.stride * img.height > d->maxsize)) {
        return MD_ERR_INVALID_ARG;
    }
    MdStatus st = md_linux_encoder_load(c->enc, &img);
    c->loaded = st == MD_OK;
    c->fresh = false;
    if (st != MD_OK && dmabuf) {
        fprintf(stderr, "screen: cannot import the compositor's buffers, using shared memory\n");
        release_picture(c);
        c->shm_only = true;
        c->has_format = false;
        update_stream_params(c);
        return MD_OK;
    }
    return st;
}

static void send_cursor_shape(const Capture *c) {
    const CursorShape *s = &c->cursor;
    if (!s->known || c->settings.shape_cb == NULL) return;
    size_t len = s->visible ? (size_t)s->width * s->height * 4u : 0u;
    c->settings.shape_cb(c->settings.cursor_ctx, s->visible, s->visible ? 1u : 0u, s->width,
                         s->height, s->hot_x, s->hot_y, s->id, len > 0u ? s->bgra : NULL, len);
}

/* Encode when a new frame is due, a keyframe was asked for, or the screen has been still for a
 * second. Sets *out_next_us to when it wants to run again. */
static MdStatus encode_due(Capture *c, uint64_t *out_next_us) {
    *out_next_us = UINT64_MAX;
    if (c->picture == NULL && !c->loaded) return MD_OK;

    uint64_t now = md_now_us();
    uint64_t interval = US_PER_S / c->settings.fps;
    /* A quarter of a frame of tolerance: compositor frames do not arrive perfectly spaced. */
    uint64_t due = c->last_encode_us + interval - interval / 4u;
    uint64_t heartbeat = c->last_encode_us + HEARTBEAT_US;
    bool idr = atomic_exchange_explicit(&c->pipe->force_idr, false, memory_order_acq_rel);
    if (idr || now >= heartbeat || (c->fresh && now >= due)) {
        uint64_t started = c->fresh ? c->picture_us : now;
        MdStatus st = ensure_encoder(c);
        if (st == MD_OK && c->picture != NULL && (c->fresh || !c->loaded)) st = load_picture(c);
        if (st != MD_OK) return st;
        if (idr) send_cursor_shape(c);
        if (!c->loaded) {
            /* The picture went with the old buffers; the next one starts with a keyframe. */
            atomic_store_explicit(&c->pipe->force_idr, true, memory_order_release);
            return MD_OK;
        }

        const uint8_t *data = NULL;
        size_t len = 0u;
        bool key = false;
        st = md_linux_encoder_encode(c->enc, idr, &data, &len, &key);
        if (st != MD_OK) return st;
        c->last_encode_us = now;
        uint32_t elapsed = (uint32_t)(md_now_us() - started);
        uint32_t id = atomic_fetch_add_explicit(&g_next_frame_id, 1u, memory_order_relaxed);
        c->pipe->cb(c->pipe->cb_ctx, data, len, id, started, md_linux_encoder_codec(c->enc),
                    c->enc_w, c->enc_h, key, elapsed);
        *out_next_us = now + HEARTBEAT_US;
    } else {
        *out_next_us = c->fresh ? due : heartbeat;
    }
    return MD_OK;
}

/* =========================================================================
 * Cursor metadata
 * ========================================================================= */

static uint32_t hash_bytes(uint32_t h, const uint8_t *data, size_t len) {
    for (size_t i = 0u; i < len; ++i) h = (h ^ data[i]) * 16777619u;
    return h;
}

/* Store the compositor's premultiplied bitmap as straight BGRA, shrunk by a whole factor when it
 * is larger than a message can carry. */
static bool convert_cursor(CursorShape *out, const struct spa_meta_cursor *cur,
                           const struct spa_meta_bitmap *bmp) {
    bool rgba = bmp->format == SPA_VIDEO_FORMAT_RGBA;
    if ((!rgba && bmp->format != SPA_VIDEO_FORMAT_BGRA) || bmp->size.width > MAX_SOURCE_CURSOR ||
        bmp->size.height > MAX_SOURCE_CURSOR ||
        bmp->stride < (int32_t)(bmp->size.width * 4u)) {
        return false;
    }
    uint32_t largest = bmp->size.width > bmp->size.height ? bmp->size.width : bmp->size.height;
    uint32_t step = (largest + MAX_CURSOR_DIM - 1u) / MAX_CURSOR_DIM;
    out->width = (uint16_t)(bmp->size.width / step);
    out->height = (uint16_t)(bmp->size.height / step);
    out->hot_x = (uint16_t)(cur->hotspot.x > 0 ? (uint32_t)cur->hotspot.x / step : 0u);
    out->hot_y = (uint16_t)(cur->hotspot.y > 0 ? (uint32_t)cur->hotspot.y / step : 0u);

    const uint8_t *pixels = SPA_PTROFF(bmp, bmp->offset, const uint8_t);
    uint8_t *dst = out->bgra;
    bool any = false;
    for (uint32_t y = 0u; y < out->height; ++y) {
        const uint8_t *row = pixels + (size_t)y * step * (size_t)bmp->stride;
        for (uint32_t x = 0u; x < out->width; ++x, dst += 4) {
            const uint8_t *px = row + (size_t)x * step * 4u;
            uint32_t a = px[3];
            uint32_t rgb[3] = {rgba ? px[2] : px[0], px[1], rgba ? px[0] : px[2]};
            for (int i = 0; i < 3; ++i) {
                uint32_t v = a > 0u ? (rgb[i] * 255u + a / 2u) / a : 0u;
                dst[i] = (uint8_t)(v > 255u ? 255u : v);
            }
            dst[3] = (uint8_t)a;
            any = any || a > 0u;
        }
    }
    out->visible = any;
    return true;
}

static void hide_cursor(CursorShape *out) {
    out->visible = false;
    out->width = out->height = out->hot_x = out->hot_y = 0u;
}

static void read_cursor(Capture *c, struct spa_buffer *buffer) {
    const struct spa_meta *meta = spa_buffer_find_meta(buffer, SPA_META_Cursor);
    if (meta == NULL || meta->size < sizeof(struct spa_meta_cursor)) return;
    const struct spa_meta_cursor *cur = meta->data;

    CursorShape *shape = &c->cursor;
    uint32_t old_id = shape->id;
    bool was_known = shape->known;
    if (!spa_meta_cursor_is_valid(cur)) {
        /* No pointer on this monitor. */
        if (was_known && !shape->visible) return;
        hide_cursor(shape);
    } else {
        md_linux_set_cursor_pos(cur->position.x, cur->position.y);
        if (c->settings.move_cb != NULL) c->settings.move_cb(c->settings.cursor_ctx);
        if (cur->bitmap_offset < sizeof(struct spa_meta_cursor)) return; /* same shape */
        if (cur->bitmap_offset + sizeof(struct spa_meta_bitmap) > meta->size) return;
        const struct spa_meta_bitmap *bmp =
            SPA_PTROFF(cur, cur->bitmap_offset, const struct spa_meta_bitmap);
        if (bmp->size.width == 0u || bmp->size.height == 0u || bmp->offset == 0u) {
            hide_cursor(shape);
        } else {
            size_t end = cur->bitmap_offset + bmp->offset +
                         (size_t)bmp->stride * bmp->size.height;
            if (end > meta->size || !convert_cursor(shape, cur, bmp)) return;
        }
    }
    uint16_t head[5] = {shape->visible ? 1u : 0u, shape->width, shape->height, shape->hot_x,
                        shape->hot_y};
    shape->id = hash_bytes(2166136261u, (const uint8_t *)head, sizeof(head));
    shape->id = hash_bytes(shape->id, shape->bgra, (size_t)shape->width * shape->height * 4u);
    shape->known = true;
    if (!was_known || shape->id != old_id) send_cursor_shape(c);
}

/* =========================================================================
 * PipeWire stream
 * ========================================================================= */

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message) {
    Capture *c = data;
    (void)seq;
    if (id != PW_ID_CORE) return;
    fprintf(stderr, "screen: PipeWire: %s\n", message != NULL ? message : strerror(-res));
    c->failed = true;
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_core_error,
};

static void on_state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state,
                             const char *error) {
    Capture *c = data;
    if (state == PW_STREAM_STATE_ERROR) {
        fprintf(stderr, "screen: stream failed: %s\n", error != NULL ? error : "unknown error");
        c->failed = true;
    } else if (state == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_UNCONNECTED) {
        c->failed = true;
    }
    if (!c->seen_picture) return;
    /* A new size pauses the stream for a moment; one that stays paused has lost its source. */
    bool paused = state == PW_STREAM_STATE_PAUSED && old == PW_STREAM_STATE_STREAMING;
    c->source_deadline_us = paused ? md_now_us() + SOURCE_LOST_US : UINT64_MAX;
}

static const struct spa_pod *build_format(const Capture *c, struct spa_pod_builder *b, bool dmabuf) {
    struct spa_pod_frame f;
    struct spa_rectangle size_def = SPA_RECTANGLE(1920u, 1080u);
    struct spa_rectangle size_min = SPA_RECTANGLE(1u, 1u);
    struct spa_rectangle size_max = SPA_RECTANGLE(MAX_STREAM_DIM, MAX_STREAM_DIM);
    struct spa_fraction variable = SPA_FRACTION(0u, 1u);
    /* A quarter above the wanted rate, matching the tolerance in encode_due(): at exactly the
     * display's rate the compositor delays every frame that comes a little early. */
    struct spa_fraction max_rate = SPA_FRACTION(c->settings.fps * 5u, 4u);
    struct spa_fraction min_rate = SPA_FRACTION(1u, 1u);

    spa_pod_builder_push_object(b, &f, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                        SPA_FORMAT_VIDEO_format,
                        SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
                                               SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx,
                                               SPA_VIDEO_FORMAT_RGBA),
                        0);
    if (dmabuf) {
        /* Linear: any driver can import it, whichever one the compositor renders with. */
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
        spa_pod_builder_long(b, DRM_FORMAT_MOD_LINEAR);
    }
    spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size,
                        SPA_POD_CHOICE_RANGE_Rectangle(&size_def, &size_min, &size_max),
                        SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&variable),
                        SPA_FORMAT_VIDEO_maxFramerate,
                        SPA_POD_CHOICE_RANGE_Fraction(&max_rate, &min_rate, &max_rate), 0);
    return spa_pod_builder_pop(b, &f);
}

static uint32_t build_formats(const Capture *c, struct spa_pod_builder *b,
                              const struct spa_pod *params[2]) {
    uint32_t n = 0u;
    if (!c->shm_only) params[n++] = build_format(c, b, true);
    params[n++] = build_format(c, b, false);
    return n;
}

static void update_stream_params(Capture *c) {
    uint8_t storage[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    const struct spa_pod *params[2];
    uint32_t n = build_formats(c, &b, params);
    (void)pw_stream_update_params(c->stream, params, n);
}

static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param) {
    Capture *c = data;
    if (id != SPA_PARAM_Format || param == NULL) return;
    struct spa_video_info_raw info;
    memset(&info, 0, sizeof(info));
    if (spa_format_video_raw_parse(param, &info) < 0 || info.size.width == 0u ||
        info.size.height == 0u || info.size.width > MAX_STREAM_DIM ||
        info.size.height > MAX_STREAM_DIM) {
        return;
    }
    c->format = info;
    c->has_format = true;
    uint16_t w = (uint16_t)info.size.width;
    uint16_t h = (uint16_t)info.size.height;
    md_linux_session_set_frame_size(c->session, w, h);
    md_linux_set_display_size(w, h);

    bool dmabuf = spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier) != NULL;
    int32_t types = dmabuf ? 1 << SPA_DATA_DmaBuf : (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr);
    uint8_t storage[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    const struct spa_pod *params[3];
    params[0] = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
        SPA_POD_CHOICE_RANGE_Int(4, 2, 8), SPA_PARAM_BUFFERS_dataType,
        SPA_POD_CHOICE_FLAGS_Int(types));
    params[1] = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
        SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size,
        SPA_POD_Int(sizeof(struct spa_meta_header)));
    params[2] = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
        SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size,
        SPA_POD_CHOICE_RANGE_Int(CURSOR_META_SIZE(64), CURSOR_META_SIZE(1),
                                 CURSOR_META_SIZE(MAX_SOURCE_CURSOR)));
    (void)pw_stream_update_params(c->stream, params, 3u);
}

static void on_remove_buffer(void *data, struct pw_buffer *buffer) {
    Capture *c = data;
    if (c->picture != buffer) return;
    c->picture = NULL;
    c->fresh = false;
}

/* Buffers that only carry a moved cursor have no picture. */
static bool has_picture(struct spa_buffer *buffer) {
    const struct spa_meta_header *header =
        spa_buffer_find_meta_data(buffer, SPA_META_Header, sizeof(*header));
    if (header != NULL && (header->flags & SPA_META_HEADER_FLAG_CORRUPTED) != 0u) return false;
    return buffer->n_datas > 0u && buffer->datas[0].chunk->size > 0u &&
           (buffer->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) == 0;
}

static void on_process(void *data) {
    Capture *c = data;
    struct pw_buffer *b = NULL;
    while ((b = pw_stream_dequeue_buffer(c->stream)) != NULL) {
        if (c->settings.client_cursor) read_cursor(c, b->buffer);
        if (c->has_format && has_picture(b->buffer)) {
            release_picture(c);
            c->picture = b;
            c->picture_us = md_now_us();
            c->fresh = true;
            if (!c->seen_picture) {
                c->seen_picture = true;
                c->source_deadline_us = UINT64_MAX;
            }
        } else {
            (void)pw_stream_queue_buffer(c->stream, b);
        }
    }
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state_changed,
    .param_changed = on_param_changed,
    .remove_buffer = on_remove_buffer,
    .process = on_process,
};

/* Takes ownership of info->pipewire_fd. */
static MdStatus open_stream(Capture *c, const MdLinuxStreamInfo *info) {
    c->loop = pw_loop_new(NULL);
    if (c->loop != NULL) c->context = pw_context_new(c->loop, NULL, 0u);
    if (c->context == NULL) {
        if (info->pipewire_fd >= 0) close(info->pipewire_fd);
        return MD_ERR_NOMEM;
    }
    pw_loop_enter(c->loop);
    c->core = info->pipewire_fd >= 0
                  ? pw_context_connect_fd(c->context, info->pipewire_fd, NULL, 0u)
                  : pw_context_connect(c->context, NULL, 0u);
    if (c->core == NULL) {
        fprintf(stderr, "screen: cannot connect to PipeWire: %s\n", strerror(errno));
        return MD_ERR_IO;
    }
    pw_core_add_listener(c->core, &c->core_listener, &core_events, c);

    c->stream = pw_stream_new(c->core, "fastcontrol-screen",
                              pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY,
                                                "Capture", PW_KEY_MEDIA_ROLE, "Screen", NULL));
    if (c->stream == NULL) return MD_ERR_NOMEM;
    pw_stream_add_listener(c->stream, &c->stream_listener, &stream_events, c);

    uint8_t storage[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    const struct spa_pod *params[2];
    uint32_t n = build_formats(c, &b, params);
    /* Without DONT_RECONNECT the session manager may link another video source, such as a camera,
     * once this one is gone. */
    int rc = pw_stream_connect(c->stream, PW_DIRECTION_INPUT, info->node_id,
                               PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                   PW_STREAM_FLAG_DONT_RECONNECT,
                               params, n);
    return rc >= 0 ? MD_OK : MD_ERR_IO;
}

static void close_stream(Capture *c) {
    if (c->stream != NULL) {
        c->picture = NULL;
        spa_hook_remove(&c->stream_listener);
        pw_stream_destroy(c->stream);
    }
    if (c->core != NULL) {
        spa_hook_remove(&c->core_listener);
        (void)pw_core_disconnect(c->core);
    }
    if (c->context != NULL) {
        pw_loop_leave(c->loop);
        pw_context_destroy(c->context);
    }
    if (c->loop != NULL) pw_loop_destroy(c->loop);
}

/* =========================================================================
 * Worker
 * ========================================================================= */

static bool fd_signalled(int fd) {
    uint64_t value = 0u;
    return read(fd, &value, sizeof(value)) == (ssize_t)sizeof(value);
}

static void fd_signal(int fd) {
    uint64_t one = 1u;
    ssize_t n = write(fd, &one, sizeof(one));
    (void)n; /* A full counter is already signalled. */
}

static CaptureSettings snapshot_settings(MdCapturePipeline *pipe) {
    (void)pthread_mutex_lock(&pipe->lock);
    CaptureSettings s = pipe->settings;
    (void)pthread_mutex_unlock(&pipe->lock);
    return s;
}

static int poll_timeout_ms(uint64_t next_us) {
    if (next_us == UINT64_MAX) return -1;
    uint64_t now = md_now_us();
    return next_us > now ? (int)((next_us - now + 999u) / 1000u) : 0;
}

/* Capture until asked to stop (MD_OK, *out_stop true), until the session has to be opened again
 * with different settings (MD_OK), or until something is lost. */
static MdStatus run_session(Capture *c, bool *out_stop) {
    int pw_fd = pw_loop_get_fd(c->loop);
    uint64_t next_us = UINT64_MAX;
    for (;;) {
        struct pollfd fds[3u + SESSION_FDS] = {
            {.fd = c->pipe->stop_fd, .events = POLLIN},
            {.fd = c->pipe->wake_fd, .events = POLLIN},
            {.fd = pw_fd, .events = POLLIN},
        };
        size_t n = 3u + md_linux_session_poll_fds(c->session, fds + 3, SESSION_FDS);
        uint64_t wake_us = next_us < c->source_deadline_us ? next_us : c->source_deadline_us;
        if (poll(fds, (nfds_t)n, poll_timeout_ms(wake_us)) < 0 && errno != EINTR) return MD_ERR_IO;

        if ((fds[0].revents & POLLIN) != 0) {
            *out_stop = true;
            return MD_OK;
        }
        if ((fds[1].revents & POLLIN) != 0 && fd_signalled(c->pipe->wake_fd)) {
            bool had_client_cursor = c->settings.client_cursor;
            c->settings = snapshot_settings(c->pipe);
            if (c->settings.client_cursor != had_client_cursor) return MD_OK;
        }
        int rc = pw_loop_iterate(c->loop, 0);
        if (rc < 0 && rc != -EINTR) return MD_ERR_IO;
        if (c->failed) return MD_ERR_IO;
        if (md_now_us() >= c->source_deadline_us) {
            fprintf(stderr, "screen: the stream stopped; opening it again\n");
            return MD_ERR_IO;
        }
        MdLinuxSessionState state = md_linux_session_service(c->session);
        if (state == MD_LINUX_SESSION_STALE) return MD_OK;
        if (state == MD_LINUX_SESSION_LOST) return MD_ERR_IO;
        if (state == MD_LINUX_SESSION_CLOSED) {
            /* On the portal this is the person at the machine ending the share. */
            return md_linux_backend() == MD_LINUX_BACKEND_PORTAL ? MD_ERR_PERMISSION : MD_ERR_IO;
        }
        MdStatus st = encode_due(c, &next_us);
        if (st != MD_OK) return st;
    }
}

static void *capture_thread(void *arg) {
    MdCapturePipeline *pipe = arg;
    MdStatus st = MD_OK;
    bool stop = false;
    pw_init(NULL, NULL);
    while (st == MD_OK && !stop) {
        Capture *c = calloc(1u, sizeof(*c));
        if (c == NULL) {
            st = MD_ERR_NOMEM;
            break;
        }
        c->pipe = pipe;
        (void)fd_signalled(pipe->wake_fd);
        c->settings = snapshot_settings(pipe);
        const char *dmabuf = getenv("FASTCONTROL_SCREEN_DMABUF");
        c->shm_only = dmabuf != NULL && strcmp(dmabuf, "0") == 0;

        MdLinuxStreamInfo info;
        st = md_linux_session_open(pipe->data_dir, !c->settings.client_cursor, pipe->stop_fd,
                                   &c->session, &info);
        if (st == MD_OK) st = open_stream(c, &info);
        if (st == MD_OK) {
            c->source_deadline_us = md_now_us() + FIRST_PICTURE_US;
            md_linux_wake_display();
            st = run_session(c, &stop);
        }
        close_stream(c);
        drop_encoder(c);
        if (c->session != NULL) {
            md_linux_release_held_inputs();
            md_linux_session_close(c->session);
            md_linux_forget_held_inputs();
        }
        free(c);
    }
    pw_deinit();
    atomic_store_explicit(&pipe->exit_status, st, memory_order_release);
    atomic_store_explicit(&pipe->running, false, memory_order_release);
    return NULL;
}

/* =========================================================================
 * Pipeline API
 * ========================================================================= */

static void sanitize_settings(CaptureSettings *s) {
    s->codec = usable_codec(s->codec);
    if (s->fps < MIN_FPS) s->fps = DEFAULT_FPS;
    if (s->fps > MAX_FPS) s->fps = MAX_FPS;
    if (s->bitrate_kbps == 0u) s->bitrate_kbps = MD_LINUX_DEFAULT_KBPS;
}

MdStatus md_capture_create(MdVideoCodec codec,
                           uint16_t width,
                           uint16_t height,
                           uint16_t fps,
                           uint32_t bitrate_kbps,
                           MdEncodedFrameCallback cb,
                           void *cb_ctx,
                           MdCapturePipeline **out_pipe) {
    if (cb == NULL || out_pipe == NULL) return MD_ERR_INVALID_ARG;
    *out_pipe = NULL;
    if (!md_linux_capture_supported()) return MD_ERR_UNSUPPORTED;
    MdCapturePipeline *pipe = calloc(1u, sizeof(*pipe));
    if (pipe == NULL) return MD_ERR_NOMEM;
    pipe->cb = cb;
    pipe->cb_ctx = cb_ctx;
    pipe->settings = (CaptureSettings){.codec = codec, .width = width, .height = height, .fps = fps,
                                       .bitrate_kbps = bitrate_kbps};
    sanitize_settings(&pipe->settings);
    atomic_init(&pipe->running, false);
    atomic_init(&pipe->force_idr, false);
    atomic_init(&pipe->exit_status, MD_OK);
    pipe->stop_fd = eventfd(0u, EFD_CLOEXEC | EFD_NONBLOCK);
    pipe->wake_fd = eventfd(0u, EFD_CLOEXEC | EFD_NONBLOCK);
    if (pipe->stop_fd < 0 || pipe->wake_fd < 0 || pthread_mutex_init(&pipe->lock, NULL) != 0) {
        if (pipe->stop_fd >= 0) close(pipe->stop_fd);
        if (pipe->wake_fd >= 0) close(pipe->wake_fd);
        free(pipe);
        return MD_ERR_IO;
    }
    *out_pipe = pipe;
    return MD_OK;
}

void md_linux_capture_set_data_dir(MdCapturePipeline *pipe, const char *data_dir) {
    (void)snprintf(pipe->data_dir, sizeof(pipe->data_dir), "%s", data_dir);
}

void md_linux_capture_set_client_cursor(MdCapturePipeline *pipe,
                                        bool client_cursor,
                                        MdLinuxCursorShapeCallback shape_cb,
                                        MdLinuxCursorMoveCallback move_cb,
                                        void *cb_ctx) {
    (void)pthread_mutex_lock(&pipe->lock);
    pipe->settings.client_cursor = client_cursor;
    pipe->settings.shape_cb = shape_cb;
    pipe->settings.move_cb = move_cb;
    pipe->settings.cursor_ctx = cb_ctx;
    (void)pthread_mutex_unlock(&pipe->lock);
    fd_signal(pipe->wake_fd);
}

/* Returns before the session is up: the person at the machine may have to allow it first. */
MdStatus md_capture_start(MdCapturePipeline *pipe) {
    if (pipe == NULL) return MD_ERR_INVALID_ARG;
    if (md_capture_is_running(pipe)) return MD_OK;
    md_capture_stop(pipe);
    (void)fd_signalled(pipe->stop_fd);
    atomic_store_explicit(&pipe->exit_status, MD_OK, memory_order_release);
    atomic_store_explicit(&pipe->running, true, memory_order_release);
    if (pthread_create(&pipe->thread, NULL, capture_thread, pipe) != 0) {
        atomic_store_explicit(&pipe->running, false, memory_order_release);
        return MD_ERR_IO;
    }
    pipe->joinable = true;
    return MD_OK;
}

MdStatus md_linux_capture_exit_status(const MdCapturePipeline *pipe) {
    return (MdStatus)atomic_load_explicit(&pipe->exit_status, memory_order_acquire);
}

/* Wayland gives other programs no list of windows and no way to raise one. */
MdStatus md_capture_set_focus_window(MdCapturePipeline *pipe, uint32_t window_id, bool crop) {
    (void)crop;
    if (pipe == NULL) return MD_ERR_INVALID_ARG;
    return window_id == 0u ? MD_OK : MD_ERR_UNSUPPORTED;
}

void md_capture_get_effective_focus(const MdCapturePipeline *pipe,
                                    uint32_t *out_window_id,
                                    bool *out_cropped) {
    (void)pipe;
    if (out_window_id != NULL) *out_window_id = 0u;
    if (out_cropped != NULL) *out_cropped = false;
}

MdStatus md_capture_force_keyframe(MdCapturePipeline *pipe) {
    if (pipe == NULL) return MD_ERR_INVALID_ARG;
    atomic_store_explicit(&pipe->force_idr, true, memory_order_release);
    fd_signal(pipe->wake_fd);
    return MD_OK;
}

MdStatus md_capture_set_bitrate(MdCapturePipeline *pipe, uint32_t bitrate_kbps, uint32_t fps) {
    if (pipe == NULL) return MD_ERR_INVALID_ARG;
    (void)pthread_mutex_lock(&pipe->lock);
    if (bitrate_kbps > 0u) pipe->settings.bitrate_kbps = bitrate_kbps;
    if (fps > 0u) pipe->settings.fps = (uint16_t)(fps > MAX_FPS ? MAX_FPS : fps);
    (void)pthread_mutex_unlock(&pipe->lock);
    fd_signal(pipe->wake_fd);
    return MD_OK;
}

MdStatus md_capture_reconfigure(MdCapturePipeline *pipe,
                                MdVideoCodec codec,
                                uint16_t width,
                                uint16_t height,
                                uint16_t fps,
                                uint32_t bitrate_kbps) {
    if (pipe == NULL) return MD_ERR_INVALID_ARG;
    (void)pthread_mutex_lock(&pipe->lock);
    pipe->settings.codec = codec;
    pipe->settings.width = width;
    pipe->settings.height = height;
    pipe->settings.fps = fps;
    pipe->settings.bitrate_kbps = bitrate_kbps;
    sanitize_settings(&pipe->settings);
    (void)pthread_mutex_unlock(&pipe->lock);
    return md_capture_force_keyframe(pipe);
}

bool md_capture_is_running(const MdCapturePipeline *pipe) {
    return pipe != NULL && atomic_load_explicit(&pipe->running, memory_order_acquire);
}

MdVideoCodec md_capture_get_effective_codec(const MdCapturePipeline *pipe) {
    return snapshot_settings((MdCapturePipeline *)pipe).codec;
}

void md_capture_stop(MdCapturePipeline *pipe) {
    if (pipe == NULL || !pipe->joinable) return;
    fd_signal(pipe->stop_fd);
    (void)pthread_join(pipe->thread, NULL);
    pipe->joinable = false;
}

void md_capture_destroy(MdCapturePipeline *pipe) {
    if (pipe == NULL) return;
    md_capture_stop(pipe);
    (void)pthread_mutex_destroy(&pipe->lock);
    close(pipe->stop_fd);
    close(pipe->wake_fd);
    free(pipe);
}
