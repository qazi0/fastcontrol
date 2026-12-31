/*
 * fastcontrol: Native Linux Screen Host Coordinator
 *
 * Same life cycle as the macOS and Windows hosts: with no viewer connected there is no compositor
 * session, no PipeWire stream, no encoder and no timer, only a thread asleep on a condition.
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "md_linux_internal.h"

#include "screen/md_agent.h"
#include "screen/md_input.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_wire.h"
#include "types.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define RETRY_MIN_US          250000u
#define RETRY_MAX_US          2000000u
#define CLIPBOARD_POLL_US     1000000u
#define CONNECTED_TICK_US     1000000u
#define VIDEO_FRESH_US        2000000u
/* Viewers send a keepalive every 150 ms. */
#define VIEWER_SILENT_US      1000000u
#define PERF_WINDOW_US        500000u
#define DEFAULT_ABR_KBPS      32000u
#define MIN_ABR_KBPS          500u
#define MIN_ABR_FPS           15u
#define LIST_REPLY_CAP        32768u
#define CURSOR_SHAPE_HEADER   14u
#define CURSOR_SHAPE_MAX_BYTES (128u * 128u * 4u)

struct ScreenHost {
    Hub *hub;
    uint16_t listen_port;
    char data_dir[512];
    char host_name[256];
    char token_fp12[16];

    MdIdentity identity;
    MdDeviceStore device_store;
    MdTransport *transport;

    /* The background thread is the only user of these three. */
    MdCapturePipeline *capture; /* exists only while a viewer is connected */
    uint64_t rx_bytes;
    uint64_t rx_us;

    pthread_mutex_t lock;
    MdStreamConfig stream_cfg;
    uint32_t last_seen_reconnect_us;
    MdPathKind last_seen_path;
    char last_seen_peer_ip[MD_MAX_HOST_LEN];
    bool has_seen_session_meta;

    _Atomic bool want_capture;
    _Atomic bool connected;
    _Atomic bool stop_bg;
    _Atomic bool auto_sync_clipboard;
    _Atomic bool new_viewer; /* a viewer connected since the last capture attempt */
    _Atomic bool pending_idr;
    _Atomic bool pending_reconfig;
    _Atomic uint32_t pending_bitrate_kbps;
    _Atomic uint32_t pending_bitrate_fps;
    _Atomic uint32_t abr_active_kbps;
    _Atomic uint32_t abr_active_fps;
    _Atomic uint64_t last_video_frame_us;
    _Atomic uint64_t last_cursor_packed;

    bool started;
    pthread_t bg_thread;
    pthread_mutex_t wake_mu;
    pthread_cond_t wake_cv;
    bool woken;

    pthread_mutex_t perf_mu;
    uint64_t fps_window_start_us;
    uint32_t fps_window_frames;
    uint64_t fps_window_bytes;
    uint32_t last_fps_x10;
    uint32_t last_bitrate_kbps;
};

static void sh_wake_bg(ScreenHost *sh) {
    (void)pthread_mutex_lock(&sh->wake_mu);
    sh->woken = true;
    (void)pthread_cond_signal(&sh->wake_cv);
    (void)pthread_mutex_unlock(&sh->wake_mu);
}

/* Sleep until woken, or until wait_us passed; UINT64_MAX waits for a wake only. */
static void sh_wait(ScreenHost *sh, uint64_t wait_us) {
    struct timespec deadline;
    (void)clock_gettime(CLOCK_MONOTONIC, &deadline);
    if (wait_us != UINT64_MAX) {
        uint64_t ns = (uint64_t)deadline.tv_nsec + (wait_us % 1000000u) * 1000u;
        deadline.tv_sec += (time_t)(wait_us / 1000000u + ns / 1000000000u);
        deadline.tv_nsec = (long)(ns % 1000000000u);
    }
    (void)pthread_mutex_lock(&sh->wake_mu);
    int rc = 0;
    while (!sh->woken && rc == 0) {
        rc = wait_us == UINT64_MAX ? pthread_cond_wait(&sh->wake_cv, &sh->wake_mu)
                                   : pthread_cond_timedwait(&sh->wake_cv, &sh->wake_mu, &deadline);
    }
    sh->woken = false;
    (void)pthread_mutex_unlock(&sh->wake_mu);
}

/* =========================================================================
 * Capture callbacks
 * ========================================================================= */

static void host_send_cursor(ScreenHost *sh, bool force) {
    uint16_t cx = 0u;
    uint16_t cy = 0u;
    uint16_t dw = 0u;
    uint16_t dh = 0u;
    if (!md_linux_get_cursor_norm(&cx, &cy, &dw, &dh)) return;
    uint64_t packed = ((uint64_t)cx << 16) | (uint64_t)cy;
    uint64_t prev = atomic_exchange_explicit(&sh->last_cursor_packed, packed, memory_order_acq_rel);
    if (force || prev != packed) {
        (void)md_transport_host_send_cursor_pos_ex(sh->transport, cx, cy, dw, dh);
    }
}

static void host_on_cursor_move(void *ctx) {
    ScreenHost *sh = ctx;
    if (atomic_load_explicit(&sh->connected, memory_order_acquire)) host_send_cursor(sh, false);
}

static void put_u16le(uint8_t *out, uint16_t v) {
    out[0] = (uint8_t)(v & 0xFFu);
    out[1] = (uint8_t)(v >> 8u);
}

static void host_on_cursor_shape(void *ctx,
                                 bool visible,
                                 uint8_t format,
                                 uint16_t width,
                                 uint16_t height,
                                 uint16_t hot_x,
                                 uint16_t hot_y,
                                 uint32_t shape_id,
                                 const uint8_t *bgra,
                                 size_t bgra_len) {
    ScreenHost *sh = ctx;
    if (!atomic_load_explicit(&sh->connected, memory_order_acquire) ||
        bgra_len > CURSOR_SHAPE_MAX_BYTES) {
        return;
    }
    uint8_t *buf = malloc(CURSOR_SHAPE_HEADER + bgra_len);
    if (buf == NULL) return;
    buf[0] = visible ? 1u : 0u;
    buf[1] = format;
    put_u16le(buf + 2, width);
    put_u16le(buf + 4, height);
    put_u16le(buf + 6, hot_x);
    put_u16le(buf + 8, hot_y);
    put_u16le(buf + 10, (uint16_t)(shape_id & 0xFFFFu));
    put_u16le(buf + 12, (uint16_t)(shape_id >> 16u));
    if (bgra_len > 0u) memcpy(buf + CURSOR_SHAPE_HEADER, bgra, bgra_len);
    (void)md_transport_host_send_ctrl(sh->transport, MD_CTRL_CURSOR_SHAPE, buf,
                                      CURSOR_SHAPE_HEADER + bgra_len);
    free(buf);
}

static void host_on_encoded_frame(void *ctx,
                                  const uint8_t *annexb_data,
                                  size_t len,
                                  uint32_t frame_id,
                                  uint64_t pts_us,
                                  MdVideoCodec codec,
                                  uint16_t width,
                                  uint16_t height,
                                  bool is_keyframe,
                                  uint32_t capture_encode_us) {
    ScreenHost *sh = (ScreenHost *)ctx;
    if (!sh || !sh->transport || !annexb_data || len == 0u) {
        return;
    }
    if (!atomic_load_explicit(&sh->connected, memory_order_acquire)) {
        return;
    }

    uint64_t now = md_now_us();
    uint32_t snap_fps_x10 = 0u;
    uint32_t snap_bitrate_kbps = 0u;

    (void)pthread_mutex_lock(&sh->perf_mu);
    if (sh->fps_window_start_us == 0u) {
        sh->fps_window_start_us = now;
    }
    sh->fps_window_frames++;
    sh->fps_window_bytes += (uint64_t)len;

    uint64_t elapsed_us = (now >= sh->fps_window_start_us) ? (now - sh->fps_window_start_us) : 0u;
    if (elapsed_us >= PERF_WINDOW_US) {
        uint64_t fps_x10 = ((uint64_t)sh->fps_window_frames * 10000000u) / elapsed_us;
        uint64_t kbps = (sh->fps_window_bytes * 8000u) / elapsed_us;
        sh->last_fps_x10 = (fps_x10 > 2400u) ? 2400u : (uint32_t)fps_x10;
        sh->last_bitrate_kbps = (kbps > 200000u) ? 200000u : (uint32_t)kbps;
        sh->fps_window_start_us = now;
        sh->fps_window_frames = 0u;
        sh->fps_window_bytes = 0u;
    }
    snap_fps_x10 = sh->last_fps_x10;
    snap_bitrate_kbps = sh->last_bitrate_kbps;
    (void)pthread_mutex_unlock(&sh->perf_mu);

    uint8_t flags = 0u;
    if (is_keyframe) {
        flags |= (uint8_t)(MD_VIDEO_FLAG_KEYFRAME | MD_VIDEO_FLAG_CONFIG);
    }

    md_transport_update_host_perf(sh->transport,
                                  capture_encode_us,
                                  snap_fps_x10,
                                  snap_bitrate_kbps,
                                  width,
                                  height,
                                  0u,
                                  0u);

    MdStatus send_st = md_transport_host_send_video(sh->transport,
                                                    annexb_data,
                                                    len,
                                                    frame_id,
                                                    pts_us,
                                                    codec,
                                                    width,
                                                    height,
                                                    flags);
    if (send_st == MD_OK) {
        atomic_store_explicit(&sh->last_video_frame_us, now, memory_order_release);
        md_transport_host_set_video_active(sh->transport, true);
    }
}

static void host_release_inputs_if_resumed(ScreenHost *sh) {
    if (!sh || !sh->transport) {
        return;
    }
    MdTelemetrySnapshot snap;
    md_transport_get_telemetry(sh->transport, &snap);

    bool release_inputs = false;
    (void)pthread_mutex_lock(&sh->lock);
    bool reconnect_changed = (snap.reconnect_last_us != 0u &&
                              snap.reconnect_last_us != sh->last_seen_reconnect_us);
    bool path_changed = (sh->has_seen_session_meta &&
                         snap.active_path != MD_PATH_UNKNOWN &&
                         sh->last_seen_path != MD_PATH_UNKNOWN &&
                         snap.active_path != sh->last_seen_path);
    bool ip_changed = (sh->has_seen_session_meta &&
                       snap.peer_ip[0] != '\0' &&
                       sh->last_seen_peer_ip[0] != '\0' &&
                       strcmp(snap.peer_ip, sh->last_seen_peer_ip) != 0);
    if (reconnect_changed || path_changed || ip_changed) {
        release_inputs = true;
    }
    sh->last_seen_reconnect_us = snap.reconnect_last_us;
    if (snap.active_path != MD_PATH_UNKNOWN) {
        sh->last_seen_path = snap.active_path;
    }
    if (snap.peer_ip[0] != '\0') {
        snprintf(sh->last_seen_peer_ip, sizeof(sh->last_seen_peer_ip), "%s", snap.peer_ip);
    }
    sh->has_seen_session_meta = true;
    (void)pthread_mutex_unlock(&sh->lock);

    if (release_inputs) {
        md_linux_release_held_inputs();
    }
}

static void host_on_idr_requested(void *user_ctx) {
    ScreenHost *sh = (ScreenHost *)user_ctx;
    if (!sh) {
        return;
    }
    host_release_inputs_if_resumed(sh);
    md_linux_wake_display();
    atomic_store_explicit(&sh->pending_idr, true, memory_order_release);
    sh_wake_bg(sh);
}

static void host_on_bitrate_target(void *user_ctx, uint32_t target_kbps, uint32_t target_fps) {
    ScreenHost *sh = (ScreenHost *)user_ctx;
    if (!sh) {
        return;
    }
    if (target_kbps > 0u) {
        atomic_store_explicit(&sh->abr_active_kbps, target_kbps, memory_order_release);
    }
    if (target_fps > 0u) {
        atomic_store_explicit(&sh->abr_active_fps, target_fps, memory_order_release);
    }
    atomic_store_explicit(&sh->pending_bitrate_kbps, target_kbps, memory_order_release);
    atomic_store_explicit(&sh->pending_bitrate_fps, target_fps, memory_order_release);
    sh_wake_bg(sh);
}

static void host_on_session_state(void *user_ctx,
                                  MdSessionState state,
                                  const MdTelemetrySnapshot *telemetry) {
    ScreenHost *sh = (ScreenHost *)user_ctx;
    if (!sh) {
        return;
    }
    bool was_conn = atomic_load_explicit(&sh->connected, memory_order_acquire);
    bool is_conn = (state == MD_STATE_CONNECTED);
    atomic_store_explicit(&sh->connected, is_conn, memory_order_release);

    if (is_conn) {
        (void)pthread_mutex_lock(&sh->lock);
        if (telemetry != NULL) {
            sh->last_seen_reconnect_us = telemetry->reconnect_last_us;
            sh->last_seen_path = telemetry->active_path;
            snprintf(sh->last_seen_peer_ip, sizeof(sh->last_seen_peer_ip), "%s", telemetry->peer_ip);
            sh->has_seen_session_meta = true;
        } else {
            sh->last_seen_reconnect_us = 0u;
            sh->last_seen_path = MD_PATH_UNKNOWN;
            sh->last_seen_peer_ip[0] = '\0';
            sh->has_seen_session_meta = false;
        }
        (void)pthread_mutex_unlock(&sh->lock);

        (void)pthread_mutex_lock(&sh->perf_mu);
        sh->fps_window_start_us = 0u;
        sh->fps_window_frames = 0u;
        sh->fps_window_bytes = 0u;
        sh->last_fps_x10 = 0u;
        sh->last_bitrate_kbps = 0u;
        (void)pthread_mutex_unlock(&sh->perf_mu);

        md_linux_release_held_inputs();
        md_linux_wake_display();
        md_linux_clipboard_set_viewer(true);
        uint32_t init_abr_kbps = (telemetry != NULL && telemetry->bitrate_kbps >= MIN_ABR_KBPS)
                                     ? telemetry->bitrate_kbps
                                     : DEFAULT_ABR_KBPS;
        atomic_store_explicit(&sh->abr_active_kbps, init_abr_kbps, memory_order_release);
        atomic_store_explicit(&sh->abr_active_fps, 0u, memory_order_release);
        atomic_store_explicit(&sh->last_cursor_packed, UINT64_MAX, memory_order_release);
        if (!was_conn) atomic_store_explicit(&sh->new_viewer, true, memory_order_release);
        atomic_store_explicit(&sh->want_capture, true, memory_order_release);
        sh_wake_bg(sh);
        if (sh->hub) {
            hub_touch_activity(sh->hub);
            if (!was_conn) {
                control_panel_broadcast(sh->hub);
            }
        }
    } else if (state == MD_STATE_IDLE || state == MD_STATE_DISCONNECTED) {
        (void)pthread_mutex_lock(&sh->lock);
        sh->last_seen_reconnect_us = 0u;
        sh->last_seen_path = MD_PATH_UNKNOWN;
        sh->last_seen_peer_ip[0] = '\0';
        sh->has_seen_session_meta = false;
        sh->stream_cfg.hi_dpi &= (uint8_t)~MD_STREAM_FLAG_AUDIO;
        (void)pthread_mutex_unlock(&sh->lock);

        atomic_store_explicit(&sh->want_capture, false, memory_order_release);
        atomic_store_explicit(&sh->last_video_frame_us, 0u, memory_order_release);
        if (sh->transport) {
            md_transport_host_set_video_active(sh->transport, false);
        }
        if (sh->hub) {
            speech_cancel_stream(hub_speech(sh->hub));
        }
        md_linux_release_held_inputs();
        md_linux_clipboard_set_viewer(false);
        sh_wake_bg(sh);
        if (sh->hub && was_conn) {
            control_panel_broadcast(sh->hub);
        }
    }
}

static void host_populate_agent_list(ScreenHost *sh, MdAgentList *out_list) {
    memset(out_list, 0, sizeof(*out_list));
    out_list->sampled_at_unix = md_now_unix_s();
    size_t count = 0u;

    if (sh && sh->hub && count < MD_MAX_AGENTS) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *arr = yyjson_mut_arr(doc);
            yyjson_mut_doc_set_root(doc, arr);
            AntigravityManager *ag = hub_antigravity(sh->hub);
            CodexEngine *cx = hub_codex(sh->hub);
            ClaudeManager *cm = hub_claude(sh->hub);
            GrokManager *gr = hub_grok(sh->hub);
            if (ag) antigravity_append_active_sessions(ag, doc, arr);
            if (cx) codex_append_active_sessions(cx, doc, arr);
            if (cm) claude_append_active_sessions(cm, doc, arr);
            if (gr) grok_append_active_sessions(gr, doc, arr);

            size_t idx = 0u, max = 0u;
            yyjson_mut_val *item = NULL;
            yyjson_mut_arr_foreach(arr, idx, max, item) {
                if (count >= MD_MAX_AGENTS) break;
                yyjson_mut_val *pv = yyjson_mut_obj_get(item, "provider");
                yyjson_mut_val *idv = yyjson_mut_obj_get(item, "id");
                yyjson_mut_val *tv = yyjson_mut_obj_get(item, "title");
                yyjson_mut_val *rv = yyjson_mut_obj_get(item, "running");
                yyjson_mut_val *nv = yyjson_mut_obj_get(item, "needsYou");
                const char *prov = yyjson_mut_get_str(pv);
                const char *sid = yyjson_mut_get_str(idv);
                const char *title = yyjson_mut_get_str(tv);
                bool running = yyjson_mut_get_bool(rv);
                bool needs_you = yyjson_mut_get_bool(nv);

                MdAgentSession s;
                memset(&s, 0, sizeof(s));
                if (prov && strcmp(prov, "antigravity") == 0) s.kind = MD_AGENT_ANTIGRAVITY;
                else if (prov && strcmp(prov, "codex") == 0) s.kind = MD_AGENT_CODEX;
                else if (prov && strcmp(prov, "claude") == 0) s.kind = MD_AGENT_CLAUDE_CODE;
                else s.kind = MD_AGENT_TERMINAL;
                s.state = needs_you ? MD_AGENT_NEEDS_APPROVAL : (running ? MD_AGENT_RUNNING : MD_AGENT_IDLE);
                s.updated_at_unix = out_list->sampled_at_unix;
                snprintf(s.session_id, sizeof(s.session_id), "%s", sid ? sid : "");
                snprintf(s.title, sizeof(s.title), "%s", (title && title[0]) ? title : "Session");
                snprintf(s.detail, sizeof(s.detail), "%s", needs_you ? "Needs Input" : (running ? "Running" : "Idle"));
                out_list->items[count++] = s;
            }
            yyjson_mut_doc_free(doc);
        }
    }
    out_list->count = (uint16_t)count;
}

static void host_send_window_list(ScreenHost *sh) {
    /* Wayland gives other programs no window list, so only the display size is known. */
    uint8_t *buf = malloc(LIST_REPLY_CAP);
    MdWindowList *list = calloc(1u, sizeof(*list));
    if (buf != NULL && list != NULL) {
        uint16_t x = 0u;
        uint16_t y = 0u;
        size_t len = 0u;
        (void)md_linux_get_cursor_norm(&x, &y, &list->display_width, &list->display_height);
        if (md_agent_encode_window_list(list, buf, LIST_REPLY_CAP, &len) == MD_OK) {
            (void)md_transport_host_send_ctrl(sh->transport, MD_CTRL_WINDOW_LIST_RESP, buf, len);
        }
    }
    free(list);
    free(buf);
}

static void host_handle_ctrl(void *user_ctx,
                             MdCtrlKind kind,
                             const uint8_t *payload,
                             size_t payload_len) {
    ScreenHost *sh = (ScreenHost *)user_ctx;
    if (!sh) {
        return;
    }

    switch (kind) {
        case MD_CTRL_INPUT_MOUSE: {
            MdMouseEvent ev;
            if (md_input_decode_mouse(payload, payload_len, &ev) == MD_OK) {
                if (md_linux_inject_mouse(&ev) == MD_OK) {
                    /* Echo the new position at once, paired with the acknowledged mouse sequence,
                     * so the viewer's pointer never snaps back to an older one. */
                    host_send_cursor(sh, true);
                }
            }
            break;
        }
        case MD_CTRL_INPUT_SCROLL: {
            MdScrollEvent ev;
            if (md_input_decode_scroll(payload, payload_len, &ev) == MD_OK) {
                (void)md_linux_inject_scroll(&ev);
            }
            break;
        }
        case MD_CTRL_INPUT_KEY: {
            MdKeyEvent ev;
            if (md_input_decode_key(payload, payload_len, &ev) == MD_OK) {
                (void)md_linux_inject_key(&ev);
            }
            break;
        }
        case MD_CTRL_INPUT_TEXT: {
            if (payload && payload_len > 0u) {
                (void)md_linux_inject_text((const char *)payload, payload_len);
            }
            break;
        }
        case MD_CTRL_INPUT_MACRO: {
            MdMacroKind macro = MD_MACRO_ENTER;
            if (md_input_decode_macro(payload, payload_len, &macro) == MD_OK) {
                (void)md_linux_inject_macro(macro);
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_TEXT: {
            if (payload && payload_len > 0u) {
                (void)md_linux_set_clipboard_text((const char *)payload, payload_len);
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_IMAGE: {
            if (payload && payload_len >= 8u && payload_len <= MAX_CLIPBOARD_IMAGE_BYTES) {
                (void)md_linux_set_clipboard_image(payload, payload_len);
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_IMAGE_PASTE: {
            if (payload && payload_len >= 8u && payload_len <= MAX_CLIPBOARD_IMAGE_BYTES) {
                (void)md_linux_set_clipboard_image_and_paste(payload, payload_len);
            }
            break;
        }
        case MD_CTRL_REQUEST_IDR: {
            host_on_idr_requested(sh);
            host_send_cursor(sh, true);
            break;
        }
        case MD_CTRL_STREAM_CONFIG: {
            MdStreamConfig cfg;
            if (md_wire_decode_stream_config(payload, payload_len, &cfg) == MD_OK) {
                (void)pthread_mutex_lock(&sh->lock);
                MdVideoCodec cur_codec = sh->stream_cfg.codec;
                MdVideoCodec req_codec = (cfg.codec == MD_CODEC_HEVC || cfg.codec == MD_CODEC_H264)
                                             ? cfg.codec
                                             : cur_codec;
                sh->stream_cfg = cfg;
                sh->stream_cfg.codec = req_codec;
                (void)pthread_mutex_unlock(&sh->lock);
                if (sh->transport) {
                    md_transport_host_set_active_codec(sh->transport, req_codec);
                }
                atomic_store_explicit(&sh->pending_reconfig, true, memory_order_release);
                sh_wake_bg(sh);
            }
            break;
        }
        case MD_CTRL_WINDOW_LIST_REQ: {
            host_send_window_list(sh);
            host_send_cursor(sh, true);
            break;
        }
        case MD_CTRL_FOCUS_WINDOW: {
            MdFocusWindowCmd cmd;
            if (md_input_decode_focus_window(payload, payload_len, &cmd) == MD_OK) {
                (void)screen_host_focus_window(sh, cmd.window_id, cmd.crop_to_window != 0u, cmd.raise_window != 0u);
            }
            break;
        }
        case MD_CTRL_AGENT_LIST_REQ: {
            MdAgentList *alist = (MdAgentList *)calloc(1u, sizeof(MdAgentList));
            uint8_t *buf = (uint8_t *)malloc(LIST_REPLY_CAP);
            if (alist && buf && sh->transport) {
                host_populate_agent_list(sh, alist);
                size_t encoded_len = 0u;
                if (md_agent_encode_agent_list(alist, buf, LIST_REPLY_CAP, &encoded_len) == MD_OK) {
                    (void)md_transport_host_send_ctrl(sh->transport,
                                                      MD_CTRL_AGENT_LIST_RESP,
                                                      buf,
                                                      encoded_len);
                }
            }
            free(buf);
            free(alist);
            break;
        }
        case MD_CTRL_WAKE_DISPLAY: {
            md_linux_wake_display();
            host_on_idr_requested(sh);
            host_send_cursor(sh, true);
            break;
        }
        case MD_CTRL_FREEFALL_STOP: {
            (void)md_linux_inject_macro(MD_MACRO_INTERRUPT_ESC);
            (void)md_linux_inject_macro(MD_MACRO_INTERRUPT_ESC);
            break;
        }
        case MD_CTRL_VOICE_AUDIO: {
            if (!payload || payload_len < 4u || payload_len > MD_MAX_CTRL_PAYLOAD || !sh->hub) {
                break;
            }
            SpeechManager *sp = hub_speech(sh->hub);
            if (!sp) {
                break;
            }
            uint8_t mode = payload[0];
            uint8_t engine = payload[1];
            uint8_t flags = payload[2];
            uint8_t seq = payload[3];
            if (mode == 1u) {
                if (payload_len <= 48u) break;
                md_linux_wake_display();
                (void)speech_dictate_wav_async(sp, payload + 4u, payload_len - 4u, engine);
            } else if (mode == 2u) {
                md_linux_wake_display();
                (void)speech_dictate_pcm_chunk(sp, payload + 4u, payload_len - 4u, engine, flags, seq);
            }
            break;
        }
        default:
            break;
    }
}

/* =========================================================================
 * Background thread: capture life cycle, telemetry and clipboard
 * ========================================================================= */

typedef struct CaptureRates {
    uint32_t kbps;
    uint16_t fps;
} CaptureRates;

/* What the viewer asked for, held down by what the network currently carries. */
static CaptureRates effective_rates(ScreenHost *sh, const MdStreamConfig *cfg) {
    CaptureRates r = {.kbps = cfg->max_bitrate_kbps, .fps = cfg->target_fps};
    if (r.kbps == 0u) r.kbps = MD_LINUX_DEFAULT_KBPS;
    uint32_t abr_kbps = atomic_load_explicit(&sh->abr_active_kbps, memory_order_acquire);
    uint32_t abr_fps = atomic_load_explicit(&sh->abr_active_fps, memory_order_acquire);
    if (abr_kbps >= MIN_ABR_KBPS && abr_kbps < r.kbps) r.kbps = abr_kbps;
    if (abr_fps >= MIN_ABR_FPS && abr_fps < r.fps) r.fps = (uint16_t)abr_fps;
    return r;
}

static void apply_client_cursor(ScreenHost *sh, const MdStreamConfig *cfg) {
    md_linux_capture_set_client_cursor(sh->capture,
                                       (cfg->hi_dpi & MD_STREAM_FLAG_CLIENT_CURSOR) != 0u,
                                       host_on_cursor_shape, host_on_cursor_move, sh);
}

static MdStreamConfig snapshot_config(ScreenHost *sh) {
    (void)pthread_mutex_lock(&sh->lock);
    MdStreamConfig cfg = sh->stream_cfg;
    (void)pthread_mutex_unlock(&sh->lock);
    return cfg;
}

static void destroy_capture(ScreenHost *sh) {
    md_capture_destroy(sh->capture);
    sh->capture = NULL;
}

static bool start_capture(ScreenHost *sh) {
    destroy_capture(sh);
    /* Cleared before the settings are read, so a change that arrives now is applied later. */
    atomic_store_explicit(&sh->pending_reconfig, false, memory_order_release);
    atomic_store_explicit(&sh->pending_idr, false, memory_order_release);
    MdStreamConfig cfg = snapshot_config(sh);
    CaptureRates rates = effective_rates(sh, &cfg);
    if (md_capture_create(cfg.codec, cfg.target_width, cfg.target_height, rates.fps, rates.kbps,
                          host_on_encoded_frame, sh, &sh->capture) != MD_OK) {
        return false;
    }
    md_linux_capture_set_data_dir(sh->capture, sh->data_dir);
    apply_client_cursor(sh, &cfg);
    if (md_capture_start(sh->capture) != MD_OK) return false;
    md_transport_host_set_active_codec(sh->transport, md_capture_get_effective_codec(sh->capture));
    return true;
}

static void apply_pending_settings(ScreenHost *sh) {
    if (atomic_exchange_explicit(&sh->pending_reconfig, false, memory_order_acq_rel)) {
        MdStreamConfig cfg = snapshot_config(sh);
        CaptureRates rates = effective_rates(sh, &cfg);
        apply_client_cursor(sh, &cfg);
        (void)md_capture_reconfigure(sh->capture, cfg.codec, cfg.target_width, cfg.target_height,
                                     rates.fps, rates.kbps);
        md_transport_host_set_active_codec(sh->transport,
                                           md_capture_get_effective_codec(sh->capture));
    }
    uint32_t kbps = atomic_exchange_explicit(&sh->pending_bitrate_kbps, 0u, memory_order_acq_rel);
    uint32_t fps = atomic_exchange_explicit(&sh->pending_bitrate_fps, 0u, memory_order_acq_rel);
    if (kbps > 0u || fps > 0u) (void)md_capture_set_bitrate(sh->capture, kbps, fps);
    if (atomic_exchange_explicit(&sh->pending_idr, false, memory_order_acq_rel)) {
        (void)md_capture_force_keyframe(sh->capture);
    }
}

static void forward_clipboard(ScreenHost *sh) {
    int64_t gen = 0;
    char *text = NULL;
    size_t len = 0u;
    if (md_linux_clipboard_peek_if_changed(&gen, &text, &len) != MD_OK || text == NULL) return;
    if (md_transport_host_send_ctrl(sh->transport, MD_CTRL_CLIPBOARD_TEXT, (const uint8_t *)text,
                                    len) == MD_OK) {
        md_linux_clipboard_ack_gen(gen);
    }
    free(text);
}

/* The transport waits 20 seconds before it gives up on a silent viewer. The compositor repeats a
 * held key all that time, so let go of everything as soon as the viewer goes quiet. */
static void release_inputs_if_silent(ScreenHost *sh, uint64_t now) {
    MdTelemetrySnapshot snap;
    md_transport_get_telemetry(sh->transport, &snap);
    if (snap.bytes_received != sh->rx_bytes) {
        sh->rx_bytes = snap.bytes_received;
        sh->rx_us = now;
    } else if (now >= sh->rx_us + VIEWER_SILENT_US) {
        md_linux_release_held_inputs();
    }
}

static void *host_bg_thread_main(void *arg) {
    ScreenHost *sh = arg;
    uint64_t next_retry_us = 0u;
    uint64_t backoff_us = RETRY_MIN_US;
    bool refused = false; /* asked and denied at the machine: wait for the next viewer */

    while (!atomic_load_explicit(&sh->stop_bg, memory_order_acquire)) {
        uint64_t now = md_now_us();
        bool want = atomic_load_explicit(&sh->want_capture, memory_order_acquire);
        bool connected = atomic_load_explicit(&sh->connected, memory_order_acquire);
        bool running = md_capture_is_running(sh->capture);
        uint64_t last_frame = atomic_load_explicit(&sh->last_video_frame_us, memory_order_acquire);
        bool streaming = running && last_frame > 0u && now < last_frame + VIDEO_FRESH_US;

        if (!want) {
            destroy_capture(sh);
            atomic_store_explicit(&sh->pending_bitrate_kbps, 0u, memory_order_release);
            atomic_store_explicit(&sh->pending_bitrate_fps, 0u, memory_order_release);
            next_retry_us = 0u;
            backoff_us = RETRY_MIN_US;
        } else if (!running) {
            if (sh->capture != NULL &&
                md_linux_capture_exit_status(sh->capture) == MD_ERR_PERMISSION) {
                if (!refused) fprintf(stderr, "screen: sharing was refused or ended at this machine\n");
                refused = true;
            }
            if (atomic_exchange_explicit(&sh->new_viewer, false, memory_order_acq_rel)) {
                refused = false;
                next_retry_us = 0u;
            }
            if (!refused && now >= next_retry_us) {
                running = start_capture(sh);
                next_retry_us = now + backoff_us;
                if (backoff_us < RETRY_MAX_US) backoff_us *= 2u;
            }
        } else {
            atomic_store_explicit(&sh->new_viewer, false, memory_order_release);
            apply_pending_settings(sh);
            if (streaming) backoff_us = RETRY_MIN_US;
        }

        md_transport_host_set_video_active(sh->transport, connected && streaming);
        bool sync_clipboard =
            connected && atomic_load_explicit(&sh->auto_sync_clipboard, memory_order_acquire);
        md_linux_clipboard_watch(sync_clipboard);
        if (connected) {
            host_release_inputs_if_resumed(sh);
            release_inputs_if_silent(sh, now);
            if (sync_clipboard) forward_clipboard(sh);
        }

        /* With no viewer there is nothing to do until something wakes this thread. */
        uint64_t wait_us = connected ? CONNECTED_TICK_US : UINT64_MAX;
        if (want && !running && !refused) {
            uint64_t retry_us = next_retry_us > now ? next_retry_us - now : 0u;
            if (retry_us < wait_us) wait_us = retry_us;
        }
        sh_wait(sh, wait_us);
    }

    destroy_capture(sh);
    md_linux_clipboard_watch(false);
    md_transport_host_set_video_active(sh->transport, false);
    return NULL;
}

/* =========================================================================
 * ScreenHost API
 * ========================================================================= */

ScreenHost *screen_host_create(
    Hub *hub,
    uint16_t udp_port,
    const char *home_dir,
    const char *host_name,
    const char *token_fp12
) {
    if (!md_linux_capture_supported()) {
        fprintf(stderr, "screen: no VAAPI encoder for HEVC or H.264 on this machine\n");
        return NULL;
    }
    ScreenHost *sh = calloc(1u, sizeof(*sh));
    if (sh == NULL) return NULL;
    sh->hub = hub;
    sh->listen_port = udp_port;
    atomic_init(&sh->want_capture, false);
    atomic_init(&sh->connected, false);
    atomic_init(&sh->stop_bg, false);
    atomic_init(&sh->auto_sync_clipboard, true);
    atomic_init(&sh->new_viewer, false);
    atomic_init(&sh->pending_idr, false);
    atomic_init(&sh->pending_reconfig, false);
    atomic_init(&sh->pending_bitrate_kbps, 0u);
    atomic_init(&sh->pending_bitrate_fps, 0u);
    atomic_init(&sh->abr_active_kbps, DEFAULT_ABR_KBPS);
    atomic_init(&sh->abr_active_fps, 0u);
    atomic_init(&sh->last_video_frame_us, 0u);
    atomic_init(&sh->last_cursor_packed, UINT64_MAX);

    const char *home = (home_dir != NULL && home_dir[0] != '\0') ? home_dir : getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        free(sh);
        return NULL;
    }
    (void)snprintf(sh->data_dir, sizeof(sh->data_dir), "%s/.fastcontrol", home);
    if (mkdir(sh->data_dir, 0700) != 0 && errno != EEXIST) {
        free(sh);
        return NULL;
    }
    (void)snprintf(sh->host_name, sizeof(sh->host_name), "%s",
                   (host_name != NULL && host_name[0] != '\0') ? host_name : "Linux");
    (void)snprintf(sh->token_fp12, sizeof(sh->token_fp12), "%s", token_fp12 != NULL ? token_fp12 : "");

    char path[560];
    (void)snprintf(path, sizeof(path), "%s/screen_identity.bin", sh->data_dir);
    if (md_identity_load_or_create(path, &sh->identity) != MD_OK) {
        free(sh);
        return NULL;
    }
    (void)snprintf(path, sizeof(path), "%s/paired_devices.dat", sh->data_dir);
    md_device_store_init(&sh->device_store, path);
    if (sh->token_fp12[0] != '\0') md_device_store_set_token_fp(&sh->device_store, sh->token_fp12);
    (void)md_device_store_load(&sh->device_store);

    (void)pthread_mutex_init(&sh->lock, NULL);
    (void)pthread_mutex_init(&sh->perf_mu, NULL);
    (void)pthread_mutex_init(&sh->wake_mu, NULL);
    pthread_condattr_t attr;
    (void)pthread_condattr_init(&attr);
    (void)pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    (void)pthread_cond_init(&sh->wake_cv, &attr);
    (void)pthread_condattr_destroy(&attr);

    sh->stream_cfg.target_width = 0u; /* 0x0: the monitor's own size */
    sh->stream_cfg.target_height = 0u;
    sh->stream_cfg.target_fps = 60u;
    sh->stream_cfg.max_bitrate_kbps = MD_LINUX_DEFAULT_KBPS;
    sh->stream_cfg.codec = MD_CODEC_HEVC;
    sh->stream_cfg.preset = MD_QUALITY_CRISP_TEXT;
    sh->stream_cfg.hi_dpi = MD_STREAM_FLAG_HIDPI;

    MdHostTransportConfig tcfg;
    memset(&tcfg, 0, sizeof(tcfg));
    tcfg.listen_port = sh->listen_port;
    tcfg.host_identity = &sh->identity;
    tcfg.device_store = &sh->device_store;
    (void)snprintf(tcfg.host_name, sizeof(tcfg.host_name), "%s", sh->host_name);
    tcfg.callbacks.user_ctx = sh;
    tcfg.callbacks.on_ctrl_msg = host_handle_ctrl;
    tcfg.callbacks.on_idr_requested = host_on_idr_requested;
    tcfg.callbacks.on_bitrate_target = host_on_bitrate_target;
    tcfg.callbacks.on_session_state = host_on_session_state;
    if (md_transport_host_create(&tcfg, &sh->transport) != MD_OK) {
        screen_host_destroy(sh);
        return NULL;
    }
    md_transport_host_set_active_codec(sh->transport, MD_CODEC_HEVC);
    md_transport_host_set_video_active(sh->transport, false);
    return sh;
}

RelayStatus screen_host_start(ScreenHost *sh) {
    if (sh == NULL || sh->transport == NULL) return STATUS_ERR_INVALID;
    if (sh->started) return STATUS_OK;
    if (md_transport_host_start(sh->transport) != MD_OK) return STATUS_ERR_IO;
    atomic_store_explicit(&sh->stop_bg, false, memory_order_release);
    if (pthread_create(&sh->bg_thread, NULL, host_bg_thread_main, sh) != 0) {
        md_transport_stop(sh->transport);
        return STATUS_ERR_IO;
    }
    sh->started = true;
    return STATUS_OK;
}

void screen_host_stop(ScreenHost *sh) {
    if (sh == NULL || !sh->started) return;
    /* The capture pipeline sends through the transport, so it goes first. */
    atomic_store_explicit(&sh->want_capture, false, memory_order_release);
    atomic_store_explicit(&sh->connected, false, memory_order_release);
    atomic_store_explicit(&sh->stop_bg, true, memory_order_release);
    sh_wake_bg(sh);
    (void)pthread_join(sh->bg_thread, NULL);
    md_transport_stop(sh->transport);
    if (sh->hub != NULL) speech_cancel_stream(hub_speech(sh->hub));
    sh->started = false;
}

void screen_host_destroy(ScreenHost *sh) {
    if (sh == NULL) return;
    screen_host_stop(sh);
    if (sh->transport != NULL) md_transport_destroy(sh->transport);
    (void)pthread_cond_destroy(&sh->wake_cv);
    (void)pthread_mutex_destroy(&sh->wake_mu);
    (void)pthread_mutex_destroy(&sh->perf_mu);
    (void)pthread_mutex_destroy(&sh->lock);
    md_identity_wipe(&sh->identity);
    free(sh);
}

bool screen_host_available(const ScreenHost *sh) {
    return sh != NULL && sh->transport != NULL;
}

uint16_t screen_host_udp_port(const ScreenHost *sh) {
    if (!sh || !sh->transport) {
        return 0u;
    }
    uint16_t p = md_transport_get_bound_port(sh->transport);
    return (p != 0u) ? p : sh->listen_port;
}

void screen_host_set_auto_sync_clipboard(ScreenHost *sh, bool enabled) {
    if (!sh) {
        return;
    }
    atomic_store_explicit(&sh->auto_sync_clipboard, enabled, memory_order_release);
    sh_wake_bg(sh);
}

void screen_host_get_metrics(const ScreenHost *sh, ScreenHostMetrics *out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    MdHostPermissions perms = md_host_check_permissions();
    out->perm_screen_recording = perms.screen_recording;
    out->perm_accessibility = perms.accessibility;
    if (!sh || !sh->transport) {
        out->available = false;
        return;
    }
    out->available = true;
    out->udp_port = screen_host_udp_port(sh);
    bool is_conn = atomic_load_explicit(&sh->connected, memory_order_acquire);
    out->streaming = is_conn;
    if (!is_conn) {
        return;
    }

    MdTelemetrySnapshot snap;
    md_transport_get_telemetry(sh->transport, &snap);
    out->fps_x10 = snap.fps_x10;
    out->rtt_us = snap.rtt_us;
    out->capture_encode_us = snap.capture_encode_us;
    out->bitrate_kbps = snap.bitrate_kbps;
    out->width = snap.video_width;
    out->height = snap.video_height;
    snprintf(out->codec, sizeof(out->codec), "%s",
             (snap.codec == MD_CODEC_H264) ? "h264" : "hevc");
    const char *path_str = "unknown";
    if (snap.active_path == MD_PATH_LAN) path_str = "lan";
    else if (snap.active_path == MD_PATH_TAILSCALE) path_str = "tailscale";
    snprintf(out->path_kind, sizeof(out->path_kind), "%s", path_str);
    snprintf(out->peer_ip, sizeof(out->peer_ip), "%s", snap.peer_ip);
}

void screen_host_disconnect_session(ScreenHost *sh) {
    if (!sh || !sh->transport) {
        return;
    }
    atomic_store_explicit(&sh->want_capture, false, memory_order_release);
    atomic_store_explicit(&sh->connected, false, memory_order_release);
    md_transport_host_disconnect_peer(sh->transport);
    if (sh->hub) {
        speech_cancel_stream(hub_speech(sh->hub));
        control_panel_broadcast(sh->hub);
    }
    md_linux_release_held_inputs();
    sh_wake_bg(sh);
}

RelayStatus screen_host_bootstrap_client(
    ScreenHost *sh,
    const char *client_x25519_b64,
    const char *client_ed25519_b64,
    const char *device_name,
    char host_x25519_b64[64],
    char host_ed25519_b64[64],
    uint64_t *out_seq_floor
) {
    if (!sh || !sh->transport || !host_x25519_b64 || !host_ed25519_b64) {
        return STATUS_ERR_INVALID;
    }
    host_x25519_b64[0] = '\0';
    host_ed25519_b64[0] = '\0';
    if (out_seq_floor) *out_seq_floor = 0u;

    (void)md_b64url_encode(sh->identity.x25519_pk, MD_KEY_LEN, host_x25519_b64, 64u);
    (void)md_b64url_encode(sh->identity.ed25519_pk, MD_ED25519_PK_LEN, host_ed25519_b64, 64u);

    if (!client_x25519_b64 || client_x25519_b64[0] == '\0' ||
        !client_ed25519_b64 || client_ed25519_b64[0] == '\0') {
        return STATUS_OK;
    }

    uint8_t cx[MD_KEY_LEN];
    uint8_t ced[MD_ED25519_PK_LEN];
    size_t cx_len = 0u, ced_len = 0u;
    if (md_b64url_decode(client_x25519_b64, cx, sizeof(cx), &cx_len) != MD_OK ||
        cx_len != MD_KEY_LEN ||
        md_b64url_decode(client_ed25519_b64, ced, sizeof(ced), &ced_len) != MD_OK ||
        ced_len != MD_ED25519_PK_LEN) {
        return STATUS_ERR_INVALID;
    }

    uint64_t seq_floor = 0u;
    MdStatus st = md_transport_host_register_device(
        sh->transport, cx, ced, (device_name && device_name[0]) ? device_name : "Android", &seq_floor);
    if (st != MD_OK) {
        return STATUS_ERR_IO;
    }
    if (out_seq_floor) *out_seq_floor = seq_floor;
    return STATUS_OK;
}

RelayStatus screen_host_revoke_client(ScreenHost *sh, const char *client_x25519_b64) {
    if (!sh || !sh->transport || !client_x25519_b64 || client_x25519_b64[0] == '\0') {
        return STATUS_ERR_INVALID;
    }
    uint8_t cx[MD_KEY_LEN];
    size_t cx_len = 0u;
    if (md_b64url_decode(client_x25519_b64, cx, sizeof(cx), &cx_len) != MD_OK ||
        cx_len != MD_KEY_LEN) {
        return STATUS_ERR_INVALID;
    }
    return (md_transport_host_revoke_device(sh->transport, cx) == MD_OK) ? STATUS_OK : STATUS_ERR_NOT_FOUND;
}

char *screen_host_windows_json(ScreenHost *sh, size_t *out_len) {
    (void)sh;
    uint16_t x = 0u;
    uint16_t y = 0u;
    uint16_t width = 0u;
    uint16_t height = 0u;
    (void)md_linux_get_cursor_norm(&x, &y, &width, &height);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) return NULL;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_uint(doc, root, "displayWidth", width);
    yyjson_mut_obj_add_uint(doc, root, "displayHeight", height);
    yyjson_mut_obj_add_uint(doc, root, "activeWindowId", 0u);
    yyjson_mut_obj_add_val(doc, root, "windows", yyjson_mut_arr(doc));
    char *json = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    return json;
}

RelayStatus screen_host_focus_window(ScreenHost *sh, uint32_t window_id, bool crop, bool raise) {
    (void)sh;
    (void)crop;
    (void)raise;
    return window_id == 0u ? STATUS_OK : STATUS_ERR_UNSUPPORTED;
}

/* The portal asks for both permissions together, when a viewer first connects. */
MdHostPermissions md_host_check_permissions(void) {
    return (MdHostPermissions){.screen_recording = true, .accessibility = true};
}
