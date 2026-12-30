/*
 * fastcontrol: Native Windows ScreenHost Coordinator (C17)
 * Matches src/screen/macos/md_host.c 1:1 with strict 0.0% idle dormancy:
 * zero capture threads, zero D3D11/DXGI/NVENC resources, zero SetThreadExecutionState
 * held when no viewer is actively connected.
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <process.h>

#include "md_win_internal.h"
#include "screen/md_agent.h"
#include "screen/md_input.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_wire.h"
#include "types.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Crash-safe virtual-audio-sink restore helper defined in md_capture_win.cpp. */
extern void md_win_audio_restore_if_pending(void);

struct ScreenHost {
    Hub *hub;
    uint16_t listen_port;
    char data_dir[512];
    char host_name[256];
    char token_fp12[16];

    MdIdentity identity;
    MdDeviceStore device_store;
    MdTransport *transport;

    /* Lazy-allocated ONLY while a screen viewer is actively connected; destroyed on disconnect. */
    MdCapturePipeline *capture;
    bool exec_state_boosted;
    DWORD saved_priority_class;

    CRITICAL_SECTION lock;
    MdStreamConfig stream_cfg;
    uint32_t last_seen_reconnect_us;
    MdPathKind last_seen_path;
    char last_seen_peer_ip[MD_MAX_HOST_LEN];
    bool has_seen_session_meta;

    _Atomic uint32_t raised_window_id;
    _Atomic uint64_t effective_focus_packed;
    _Atomic bool want_capture;
    _Atomic bool connected;
    _Atomic bool stop_bg;
    _Atomic bool auto_sync_clipboard;
    _Atomic bool pending_idr;
    _Atomic bool pending_reconfig;
    _Atomic bool pending_focus;
    _Atomic bool pending_window_list;
    _Atomic uint32_t pending_bitrate_kbps;
    _Atomic uint32_t pending_bitrate_fps;
    _Atomic uint32_t abr_active_kbps;
    _Atomic uint32_t abr_active_fps;
    _Atomic uint64_t last_video_frame_us;
    _Atomic uint64_t last_cursor_packed;

    bool started;
    HANDLE bg_thread;
    HANDLE bg_wake_event;

    CRITICAL_SECTION perf_mu;
    uint64_t fps_window_start_us;
    uint32_t fps_window_frames;
    uint64_t fps_window_bytes;
    uint32_t last_fps_x10;
    uint32_t last_bitrate_kbps;
};

static bool ensure_win_dir_recursive(const char *utf8_path) {
    if (!utf8_path || !utf8_path[0]) {
        return false;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, 0u, utf8_path, -1, NULL, 0);
    if (wlen <= 0 || wlen > 1024) {
        return false;
    }
    wchar_t wpath[1024];
    if (MultiByteToWideChar(CP_UTF8, 0u, utf8_path, -1, wpath, wlen) <= 0) {
        return false;
    }
    for (int i = 0; i < wlen; ++i) {
        if (wpath[i] == L'/') wpath[i] = L'\\';
    }
    for (int i = 1; wpath[i] != L'\0'; ++i) {
        if (wpath[i] == L'\\') {
            if (i == 2 && wpath[1] == L':') {
                continue; /* Skip drive root like C:\ */
            }
            wpath[i] = L'\0';
            (void)CreateDirectoryW(wpath, NULL);
            wpath[i] = L'\\';
        }
    }
    DWORD attr = GetFileAttributesW(wpath);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        return true;
    }
    return (CreateDirectoryW(wpath, NULL) != FALSE || GetLastError() == ERROR_ALREADY_EXISTS);
}

static void sh_wake_bg(ScreenHost *sh) {
    if (sh && sh->bg_wake_event != NULL) {
        (void)SetEvent(sh->bg_wake_event);
    }
}

static void host_send_cursor_if_changed(ScreenHost *sh,
                                        uint32_t cropped_wid,
                                        bool is_cropped,
                                        bool force) {
    if (!sh || !sh->transport) {
        return;
    }
    uint16_t cx = 0u;
    uint16_t cy = 0u;
    uint16_t dw = 0u;
    uint16_t dh = 0u;
    if (!md_win_get_cursor_norm_ex(cropped_wid, is_cropped, &cx, &cy, &dw, &dh)) {
        return;
    }
    uint64_t packed = ((uint64_t)cx << 16) | (uint64_t)cy;
    uint64_t prev = atomic_exchange_explicit(&sh->last_cursor_packed, packed, memory_order_acq_rel);
    if (force || prev != packed) {
        (void)md_transport_host_send_cursor_pos_ex(sh->transport, cx, cy, dw, dh);
    }
}

static void host_publish_effective_focus(ScreenHost *sh, uint32_t cropped_wid, bool is_cropped) {
    if (!sh) return;
    uint64_t packed = (is_cropped && cropped_wid != 0u)
                          ? ((1ULL << 32) | (uint64_t)cropped_wid)
                          : 0ULL;
    atomic_store_explicit(&sh->effective_focus_packed, packed, memory_order_release);
}

static void host_sync_effective_telemetry_meta(ScreenHost *sh,
                                               uint32_t *out_focused_wid,
                                               uint32_t *out_cropped_wid,
                                               bool *out_cropped) {
    uint64_t packed = atomic_load_explicit(&sh->effective_focus_packed, memory_order_acquire);
    bool is_cropped = ((packed >> 32) != 0ULL);
    uint32_t cropped_wid = is_cropped ? (uint32_t)(packed & 0xFFFFFFFFULL) : 0u;
    uint32_t raised_wid = atomic_load_explicit(&sh->raised_window_id, memory_order_acquire);
    uint32_t focused_wid = (cropped_wid != 0u) ? cropped_wid : raised_wid;

    if (out_focused_wid) *out_focused_wid = focused_wid;
    if (out_cropped_wid) *out_cropped_wid = cropped_wid;
    if (out_cropped) *out_cropped = is_cropped && (cropped_wid != 0u);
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
    ScreenHost *sh = (ScreenHost *)ctx;
    if (!sh || !sh->transport || !atomic_load_explicit(&sh->connected, memory_order_acquire)) {
        return;
    }
    if (bgra_len > 128u * 128u * 4u) return;
    size_t total = 14u + ((visible && format == 1u && bgra) ? bgra_len : 0u);
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return;
    buf[0] = visible ? 1u : 0u;
    buf[1] = format;
    buf[2] = (uint8_t)(width & 0xFFu);
    buf[3] = (uint8_t)((width >> 8u) & 0xFFu);
    buf[4] = (uint8_t)(height & 0xFFu);
    buf[5] = (uint8_t)((height >> 8u) & 0xFFu);
    buf[6] = (uint8_t)(hot_x & 0xFFu);
    buf[7] = (uint8_t)((hot_x >> 8u) & 0xFFu);
    buf[8] = (uint8_t)(hot_y & 0xFFu);
    buf[9] = (uint8_t)((hot_y >> 8u) & 0xFFu);
    buf[10] = (uint8_t)(shape_id & 0xFFu);
    buf[11] = (uint8_t)((shape_id >> 8u) & 0xFFu);
    buf[12] = (uint8_t)((shape_id >> 16u) & 0xFFu);
    buf[13] = (uint8_t)((shape_id >> 24u) & 0xFFu);
    if (total > 14u) {
        memcpy(buf + 14u, bgra, bgra_len);
    }
    (void)md_transport_host_send_ctrl(sh->transport, MD_CTRL_CURSOR_SHAPE, buf, total);
    free(buf);
}

static void host_on_captured_audio(void *ctx,
                                   const uint8_t *audio_data,
                                   size_t audio_len,
                                   uint32_t seq,
                                   uint64_t pts_us,
                                   uint32_t sample_rate,
                                   uint8_t channels,
                                   uint8_t format,
                                   uint16_t frame_samples) {
    ScreenHost *sh = (ScreenHost *)ctx;
    if (!sh || !sh->transport || !audio_data || audio_len == 0u) {
        return;
    }
    if (!atomic_load_explicit(&sh->connected, memory_order_acquire)) {
        return;
    }
    (void)md_transport_host_send_audio(sh->transport,
                                       audio_data,
                                       audio_len,
                                       seq,
                                       pts_us,
                                       sample_rate,
                                       channels,
                                       format,
                                       frame_samples);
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

    EnterCriticalSection(&sh->perf_mu);
    if (sh->fps_window_start_us == 0u) {
        sh->fps_window_start_us = now;
    }
    sh->fps_window_frames++;
    sh->fps_window_bytes += (uint64_t)len;

    uint64_t elapsed_us = (now >= sh->fps_window_start_us) ? (now - sh->fps_window_start_us) : 0u;
    if (elapsed_us >= 500000u) {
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
    LeaveCriticalSection(&sh->perf_mu);

    uint32_t focused_wid = 0u;
    uint32_t cropped_wid = 0u;
    bool is_cropped = false;
    host_sync_effective_telemetry_meta(sh, &focused_wid, &cropped_wid, &is_cropped);

    uint8_t flags = 0u;
    if (is_keyframe) {
        flags |= (uint8_t)(MD_VIDEO_FLAG_KEYFRAME | MD_VIDEO_FLAG_CONFIG);
    }
    if (is_cropped) {
        flags |= (uint8_t)MD_VIDEO_FLAG_CROPPED;
    }

    md_transport_update_host_perf(sh->transport,
                                  capture_encode_us,
                                  snap_fps_x10,
                                  snap_bitrate_kbps,
                                  width,
                                  height,
                                  focused_wid,
                                  cropped_wid);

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
        host_send_cursor_if_changed(sh, cropped_wid, is_cropped, false);
    }
}

static void host_release_inputs_if_resumed(ScreenHost *sh) {
    if (!sh || !sh->transport) {
        return;
    }
    MdTelemetrySnapshot snap;
    md_transport_get_telemetry(sh->transport, &snap);

    bool release_inputs = false;
    EnterCriticalSection(&sh->lock);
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
    LeaveCriticalSection(&sh->lock);

    if (release_inputs) {
        md_win_release_held_inputs();
    }
}

static void host_on_idr_requested(void *user_ctx) {
    ScreenHost *sh = (ScreenHost *)user_ctx;
    if (!sh) {
        return;
    }
    host_release_inputs_if_resumed(sh);
    md_win_wake_display();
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
        EnterCriticalSection(&sh->lock);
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
        LeaveCriticalSection(&sh->lock);

        EnterCriticalSection(&sh->perf_mu);
        sh->fps_window_start_us = 0u;
        sh->fps_window_frames = 0u;
        sh->fps_window_bytes = 0u;
        sh->last_fps_x10 = 0u;
        sh->last_bitrate_kbps = 0u;
        LeaveCriticalSection(&sh->perf_mu);

        md_win_release_held_inputs();
        md_win_wake_display();
        uint32_t init_abr_kbps = (telemetry != NULL && telemetry->bitrate_kbps >= 500u)
                                     ? telemetry->bitrate_kbps
                                     : 10000u;
        atomic_store_explicit(&sh->abr_active_kbps, init_abr_kbps, memory_order_release);
        atomic_store_explicit(&sh->abr_active_fps, 0u, memory_order_release);
        atomic_store_explicit(&sh->last_cursor_packed, UINT64_MAX, memory_order_release);
        atomic_store_explicit(&sh->want_capture, true, memory_order_release);
        sh_wake_bg(sh);
        if (sh->hub) {
            hub_touch_activity(sh->hub);
            if (!was_conn) {
                control_panel_broadcast(sh->hub);
            }
        }
    } else if (state == MD_STATE_IDLE || state == MD_STATE_DISCONNECTED) {
        EnterCriticalSection(&sh->lock);
        sh->last_seen_reconnect_us = 0u;
        sh->last_seen_path = MD_PATH_UNKNOWN;
        sh->last_seen_peer_ip[0] = '\0';
        sh->has_seen_session_meta = false;
        sh->stream_cfg.hi_dpi &= (uint8_t)~MD_STREAM_FLAG_AUDIO;
        LeaveCriticalSection(&sh->lock);

        atomic_store_explicit(&sh->want_capture, false, memory_order_release);
        atomic_store_explicit(&sh->last_video_frame_us, 0u, memory_order_release);
        if (sh->transport) {
            md_transport_host_set_video_active(sh->transport, false);
        }
        if (sh->hub) {
            speech_cancel_stream(hub_speech(sh->hub));
        }
        md_win_release_held_inputs();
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
                uint32_t cropped_wid = 0u;
                bool is_cropped = false;
                host_sync_effective_telemetry_meta(sh, NULL, &cropped_wid, &is_cropped);
                uint16_t cx = 0u, cy = 0u, dw = 0u, dh = 0u;
                if (md_win_inject_mouse_ex(&ev, cropped_wid, is_cropped, &cx, &cy, &dw, &dh) == MD_OK &&
                    sh->transport != NULL && dw > 0u && dh > 0u) {
                    /* Immediately echo the synchronously committed post-move coordinates paired
                     * with ack_mouse_seq so the client pointer never snaps back to stale coords. */
                    uint64_t packed = ((uint64_t)cx << 16) | (uint64_t)cy;
                    atomic_store_explicit(&sh->last_cursor_packed, packed, memory_order_release);
                    (void)md_transport_host_send_cursor_pos_ex(sh->transport, cx, cy, dw, dh);
                }
            }
            break;
        }
        case MD_CTRL_INPUT_SCROLL: {
            MdScrollEvent ev;
            if (md_input_decode_scroll(payload, payload_len, &ev) == MD_OK) {
                (void)md_win_inject_scroll(&ev);
            }
            break;
        }
        case MD_CTRL_INPUT_KEY: {
            MdKeyEvent ev;
            if (md_input_decode_key(payload, payload_len, &ev) == MD_OK) {
                (void)md_win_inject_key(&ev);
            }
            break;
        }
        case MD_CTRL_INPUT_TEXT: {
            if (payload && payload_len > 0u) {
                (void)md_win_inject_text((const char *)payload, payload_len);
            }
            break;
        }
        case MD_CTRL_INPUT_MACRO: {
            MdMacroKind macro = MD_MACRO_ENTER;
            if (md_input_decode_macro(payload, payload_len, &macro) == MD_OK) {
                (void)md_win_inject_macro(macro);
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_TEXT: {
            if (payload && payload_len > 0u) {
                (void)md_win_set_clipboard_text((const char *)payload, payload_len);
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_IMAGE: {
            if (payload && payload_len >= 8u && payload_len <= MAX_CLIPBOARD_IMAGE_BYTES) {
                (void)md_win_set_clipboard_image(payload, payload_len);
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_IMAGE_PASTE: {
            if (payload && payload_len >= 8u && payload_len <= MAX_CLIPBOARD_IMAGE_BYTES) {
                (void)md_win_set_clipboard_image_and_paste(payload, payload_len);
            }
            break;
        }
        case MD_CTRL_REQUEST_IDR: {
            host_on_idr_requested(sh);
            uint32_t cropped_wid = 0u;
            bool is_cropped = false;
            host_sync_effective_telemetry_meta(sh, NULL, &cropped_wid, &is_cropped);
            host_send_cursor_if_changed(sh, cropped_wid, is_cropped, true);
            break;
        }
        case MD_CTRL_STREAM_CONFIG: {
            MdStreamConfig cfg;
            if (md_wire_decode_stream_config(payload, payload_len, &cfg) == MD_OK) {
                EnterCriticalSection(&sh->lock);
                MdVideoCodec cur_codec = sh->stream_cfg.codec;
                MdVideoCodec req_codec = (cfg.codec == MD_CODEC_HEVC || cfg.codec == MD_CODEC_H264)
                                             ? cfg.codec
                                             : cur_codec;
                sh->stream_cfg = cfg;
                sh->stream_cfg.codec = req_codec;
                LeaveCriticalSection(&sh->lock);
                if (sh->transport) {
                    md_transport_host_set_active_codec(sh->transport, req_codec);
                }
                atomic_store_explicit(&sh->pending_reconfig, true, memory_order_release);
                sh_wake_bg(sh);
            }
            break;
        }
        case MD_CTRL_WINDOW_LIST_REQ: {
            /* Offload EnumWindows off transport IO thread so mouse/keepalives never stall. */
            atomic_store_explicit(&sh->pending_window_list, true, memory_order_release);
            sh_wake_bg(sh);
            uint32_t cropped_wid = 0u;
            bool is_cropped = false;
            host_sync_effective_telemetry_meta(sh, NULL, &cropped_wid, &is_cropped);
            host_send_cursor_if_changed(sh, cropped_wid, is_cropped, true);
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
            uint8_t *buf = (uint8_t *)malloc(32768u);
            if (alist && buf && sh->transport) {
                host_populate_agent_list(sh, alist);
                size_t encoded_len = 0u;
                if (md_agent_encode_agent_list(alist, buf, 32768u, &encoded_len) == MD_OK) {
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
            md_win_wake_display();
            host_on_idr_requested(sh);
            uint32_t cropped_wid = 0u;
            bool is_cropped = false;
            host_sync_effective_telemetry_meta(sh, NULL, &cropped_wid, &is_cropped);
            host_send_cursor_if_changed(sh, cropped_wid, is_cropped, true);
            break;
        }
        case MD_CTRL_FREEFALL_STOP: {
            (void)md_win_inject_macro(MD_MACRO_INTERRUPT_ESC);
            (void)md_win_inject_macro(MD_MACRO_INTERRUPT_ESC);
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
                md_win_wake_display();
                (void)speech_dictate_wav_async(sp, payload + 4u, payload_len - 4u, engine);
            } else if (mode == 2u) {
                md_win_wake_display();
                (void)speech_dictate_pcm_chunk(sp, payload + 4u, payload_len - 4u, engine, flags, seq);
            }
            break;
        }
        default:
            break;
    }
}

static void host_set_exec_state(ScreenHost *sh, bool active) {
    if (!sh) return;
    if (active && !sh->exec_state_boosted) {
        HANDLE proc = GetCurrentProcess();
        DWORD cur = GetPriorityClass(proc);
        if (cur == 0u || cur == BELOW_NORMAL_PRIORITY_CLASS || cur == IDLE_PRIORITY_CLASS) {
            sh->saved_priority_class = NORMAL_PRIORITY_CLASS;
        } else {
            sh->saved_priority_class = cur;
        }
        (void)SetPriorityClass(proc, PROCESS_MODE_BACKGROUND_END);
        (void)SetPriorityClass(proc, HIGH_PRIORITY_CLASS);
        (void)SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
        sh->exec_state_boosted = true;
    } else if (!active && sh->exec_state_boosted) {
        HANDLE proc = GetCurrentProcess();
        DWORD restore = (sh->saved_priority_class != 0u &&
                         sh->saved_priority_class != BELOW_NORMAL_PRIORITY_CLASS &&
                         sh->saved_priority_class != IDLE_PRIORITY_CLASS)
                            ? sh->saved_priority_class
                            : NORMAL_PRIORITY_CLASS;
        (void)SetPriorityClass(proc, restore);
        (void)SetThreadExecutionState(ES_CONTINUOUS);
        sh->exec_state_boosted = false;
    }
}

static void host_destroy_capture_release(ScreenHost *sh) {
    EnterCriticalSection(&sh->lock);
    MdCapturePipeline *cap = sh->capture;
    sh->capture = NULL;
    LeaveCriticalSection(&sh->lock);
    host_publish_effective_focus(sh, 0u, false);
    if (cap != NULL) {
        md_capture_destroy(cap);
    }
}

static unsigned __stdcall host_bg_thread_main(void *arg) {
    ScreenHost *sh = (ScreenHost *)arg;
    uint64_t next_retry_us = 0u;
    uint64_t retry_backoff_us = 250000u;
    uint64_t last_clip_poll_us = 0u;
    bool clip_seeded = false;
    bool has_applied_video_cfg = false;
    MdVideoCodec applied_codec = MD_CODEC_HEVC;
    uint16_t applied_w = 0u;
    uint16_t applied_h = 0u;
    uint16_t applied_fps = 0u;
    uint32_t applied_kbps = 0u;
    bool applied_c444 = false;

    while (!atomic_load_explicit(&sh->stop_bg, memory_order_acquire)) {
        uint64_t now_us = md_now_us();
        bool want_cap = atomic_load_explicit(&sh->want_capture, memory_order_acquire);
        bool is_conn = atomic_load_explicit(&sh->connected, memory_order_acquire);

        EnterCriticalSection(&sh->lock);
        MdCapturePipeline *cap = sh->capture;
        MdStreamConfig cfg_snap = sh->stream_cfg;
        LeaveCriticalSection(&sh->lock);

        bool has_cap = (cap != NULL);
        bool is_running = has_cap && md_capture_is_running(cap);

        /* 1. Strict lazy DXGI + NVENC lifecycle: bg_thread is sole owner of md_capture_*. */
        if (want_cap && !is_running) {
            if (now_us >= next_retry_us) {
                uint32_t start_kbps = cfg_snap.max_bitrate_kbps ? (uint32_t)cfg_snap.max_bitrate_kbps : 65000u;
                if (!has_cap) {
                    /* Snapshot latest stream_cfg atomically while clearing pending_reconfig
                     * so a concurrent MD_CTRL_STREAM_CONFIG is never lost. */
                    atomic_store_explicit(&sh->pending_reconfig, false, memory_order_release);
                    atomic_store_explicit(&sh->pending_idr, false, memory_order_release);
                    EnterCriticalSection(&sh->lock);
                    cfg_snap = sh->stream_cfg;
                    LeaveCriticalSection(&sh->lock);

                    start_kbps = cfg_snap.max_bitrate_kbps ? (uint32_t)cfg_snap.max_bitrate_kbps : 65000u;
                    uint32_t abr_kbps = atomic_load_explicit(&sh->abr_active_kbps, memory_order_acquire);
                    if (abr_kbps >= 500u && abr_kbps < start_kbps) {
                        start_kbps = abr_kbps;
                    }
                    MdCapturePipeline *new_cap = NULL;
                    if (md_capture_create(cfg_snap.codec,
                                          cfg_snap.target_width,
                                          cfg_snap.target_height,
                                          cfg_snap.target_fps,
                                          start_kbps,
                                          host_on_encoded_frame,
                                          sh,
                                          &new_cap) == MD_OK) {
                        md_win_capture_set_chroma_444(new_cap,
                            (cfg_snap.hi_dpi & MD_STREAM_FLAG_CHROMA_444) != 0u &&
                            cfg_snap.codec == MD_CODEC_HEVC);
                        md_win_capture_set_client_cursor(new_cap,
                            (cfg_snap.hi_dpi & MD_STREAM_FLAG_CLIENT_CURSOR) != 0u,
                            host_on_cursor_shape, sh);
                        md_win_capture_set_audio(new_cap,
                            (cfg_snap.hi_dpi & MD_STREAM_FLAG_AUDIO) != 0u,
                            host_on_captured_audio, sh);
                        if (cfg_snap.crop_to_window != 0u && cfg_snap.focus_window_id != 0u) {
                            (void)md_capture_set_focus_window(new_cap, cfg_snap.focus_window_id, true);
                        }
                        EnterCriticalSection(&sh->lock);
                        sh->capture = new_cap;
                        LeaveCriticalSection(&sh->lock);
                        cap = new_cap;
                        has_cap = true;
                    }
                }
                if (has_cap) {
                    host_set_exec_state(sh, true);
                }
                MdStatus start_st = has_cap ? md_capture_start(cap) : MD_ERR_IO;
                if (start_st == MD_OK) {
                    uint32_t cur_wid = 0u;
                    bool cur_cropped = false;
                    md_capture_get_effective_focus(cap, &cur_wid, &cur_cropped);
                    host_publish_effective_focus(sh, cur_wid, cur_cropped);
                    if (sh->transport) {
                        md_transport_host_set_active_codec(sh->transport, md_capture_get_effective_codec(cap));
                    }
                    has_applied_video_cfg = true;
                    applied_codec = md_capture_get_effective_codec(cap);
                    applied_w = cfg_snap.target_width;
                    applied_h = cfg_snap.target_height;
                    applied_fps = cfg_snap.target_fps;
                    applied_kbps = start_kbps;
                    applied_c444 = ((cfg_snap.hi_dpi & MD_STREAM_FLAG_CHROMA_444) != 0u &&
                                    cfg_snap.codec == MD_CODEC_HEVC);
                    /* Encoder emits a single clean initial IDR on frame 1; no double IDR. */
                    retry_backoff_us = 250000u;
                    next_retry_us = 0u;
                    is_running = true;
                } else {
                    host_set_exec_state(sh, false);
                    next_retry_us = now_us + retry_backoff_us;
                    if (retry_backoff_us < 2000000u) {
                        retry_backoff_us *= 2u;
                    }
                }
            }
        } else if (want_cap && is_running && cap != NULL) {
            if (atomic_exchange_explicit(&sh->pending_reconfig, false, memory_order_acq_rel)) {
                EnterCriticalSection(&sh->lock);
                cfg_snap = sh->stream_cfg;
                LeaveCriticalSection(&sh->lock);

                uint32_t eff_kbps = (uint32_t)cfg_snap.max_bitrate_kbps;
                if (eff_kbps == 0u) {
                    eff_kbps = 65000u;
                }
                uint32_t abr_kbps = atomic_load_explicit(&sh->abr_active_kbps, memory_order_acquire);
                if (abr_kbps >= 500u && abr_kbps < eff_kbps) {
                    eff_kbps = abr_kbps;
                }
                uint16_t eff_fps = cfg_snap.target_fps;
                uint32_t abr_fps = atomic_load_explicit(&sh->abr_active_fps, memory_order_acquire);
                if (abr_fps >= 15u && abr_fps < eff_fps) {
                    eff_fps = (uint16_t)abr_fps;
                }
                bool want_c444 = ((cfg_snap.hi_dpi & MD_STREAM_FLAG_CHROMA_444) != 0u &&
                                  cfg_snap.codec == MD_CODEC_HEVC);
                md_win_capture_set_chroma_444(cap, want_c444);
                md_win_capture_set_client_cursor(cap,
                    (cfg_snap.hi_dpi & MD_STREAM_FLAG_CLIENT_CURSOR) != 0u,
                    host_on_cursor_shape, sh);
                md_win_capture_set_audio(cap,
                    (cfg_snap.hi_dpi & MD_STREAM_FLAG_AUDIO) != 0u,
                    host_on_captured_audio, sh);

                bool video_changed = (!has_applied_video_cfg ||
                                      applied_codec != cfg_snap.codec ||
                                      applied_w != cfg_snap.target_width ||
                                      applied_h != cfg_snap.target_height ||
                                      applied_fps != eff_fps ||
                                      applied_kbps != eff_kbps ||
                                      applied_c444 != want_c444);
                if (video_changed) {
                    MdStatus reconf_st = md_capture_reconfigure(cap,
                                                                cfg_snap.codec,
                                                                cfg_snap.target_width,
                                                                cfg_snap.target_height,
                                                                eff_fps,
                                                                eff_kbps);
                    MdVideoCodec eff_codec = md_capture_get_effective_codec(cap);
                    if (reconf_st == MD_OK) {
                        EnterCriticalSection(&sh->lock);
                        sh->stream_cfg.codec = eff_codec;
                        LeaveCriticalSection(&sh->lock);
                    }
                    if (sh->transport) {
                        md_transport_host_set_active_codec(sh->transport, eff_codec);
                    }
                    has_applied_video_cfg = true;
                    applied_codec = eff_codec;
                    applied_w = cfg_snap.target_width;
                    applied_h = cfg_snap.target_height;
                    applied_fps = eff_fps;
                    applied_kbps = eff_kbps;
                    applied_c444 = want_c444;
                }
                bool req_crop = (cfg_snap.crop_to_window != 0u) && (cfg_snap.focus_window_id != 0u);
                uint32_t req_wid = req_crop ? cfg_snap.focus_window_id : 0u;
                uint32_t cur_wid = 0u;
                bool cur_cropped = false;
                md_capture_get_effective_focus(cap, &cur_wid, &cur_cropped);
                if (req_wid != cur_wid || req_crop != cur_cropped) {
                    (void)md_capture_set_focus_window(cap, req_wid, req_crop);
                    md_capture_get_effective_focus(cap, &cur_wid, &cur_cropped);
                }
                host_publish_effective_focus(sh, cur_wid, cur_cropped);
            }
            if (atomic_exchange_explicit(&sh->pending_focus, false, memory_order_acq_rel)) {
                EnterCriticalSection(&sh->lock);
                cfg_snap = sh->stream_cfg;
                LeaveCriticalSection(&sh->lock);
                bool req_crop = (cfg_snap.crop_to_window != 0u) && (cfg_snap.focus_window_id != 0u);
                uint32_t req_wid = req_crop ? cfg_snap.focus_window_id : 0u;
                (void)md_capture_set_focus_window(cap, req_wid, req_crop);
                uint32_t cur_wid = 0u;
                bool cur_cropped = false;
                md_capture_get_effective_focus(cap, &cur_wid, &cur_cropped);
                host_publish_effective_focus(sh, cur_wid, cur_cropped);
            }
            uint32_t pend_kbps = atomic_exchange_explicit(&sh->pending_bitrate_kbps, 0u, memory_order_acq_rel);
            uint32_t pend_fps = atomic_exchange_explicit(&sh->pending_bitrate_fps, 0u, memory_order_acq_rel);
            if (pend_kbps > 0u || pend_fps > 0u) {
                (void)md_capture_set_bitrate(cap, pend_kbps, pend_fps);
            }
            if (atomic_exchange_explicit(&sh->pending_idr, false, memory_order_acq_rel)) {
                (void)md_capture_force_keyframe(cap);
            }
        } else if (!want_cap && has_cap) {
            host_destroy_capture_release(sh);
            host_set_exec_state(sh, false);
            cap = NULL;
            has_cap = false;
            is_running = false;
            atomic_store_explicit(&sh->pending_idr, false, memory_order_release);
            atomic_store_explicit(&sh->pending_reconfig, false, memory_order_release);
            atomic_store_explicit(&sh->pending_focus, false, memory_order_release);
            atomic_store_explicit(&sh->pending_window_list, false, memory_order_release);
            atomic_store_explicit(&sh->pending_bitrate_kbps, 0u, memory_order_release);
            atomic_store_explicit(&sh->pending_bitrate_fps, 0u, memory_order_release);
            retry_backoff_us = 250000u;
            next_retry_us = 0u;
            clip_seeded = false;
            has_applied_video_cfg = false;
        } else if (!want_cap) {
            host_set_exec_state(sh, false);
            retry_backoff_us = 250000u;
            next_retry_us = 0u;
            clip_seeded = false;
            has_applied_video_cfg = false;
        }

        /* 2. Service offloaded window-list requests and report video_active strictly from frames. */
        if (sh->transport != NULL) {
            if (is_conn) {
                if (atomic_exchange_explicit(&sh->pending_window_list, false, memory_order_acq_rel)) {
                    MdWindowList *wlist = (MdWindowList *)calloc(1u, sizeof(MdWindowList));
                    uint8_t *wbuf = (uint8_t *)malloc(32768u);
                    if (wlist && wbuf) {
                        if (md_win_list_windows(wlist) == MD_OK) {
                            size_t encoded_len = 0u;
                            if (md_agent_encode_window_list(wlist, wbuf, 32768u, &encoded_len) == MD_OK) {
                                (void)md_transport_host_send_ctrl(sh->transport,
                                                                  MD_CTRL_WINDOW_LIST_RESP,
                                                                  wbuf,
                                                                  encoded_len);
                            }
                        }
                    }
                    free(wbuf);
                    free(wlist);
                }
                host_release_inputs_if_resumed(sh);
                uint64_t last_frame = atomic_load_explicit(&sh->last_video_frame_us, memory_order_acquire);
                bool recent_frame = (last_frame > 0u) && (now_us >= last_frame) &&
                                    ((now_us - last_frame) < 2000000u);
                md_transport_host_set_video_active(sh->transport, is_running && recent_frame);
            } else {
                md_transport_host_set_video_active(sh->transport, false);
            }
        }

        /* 3. Optional 1s clipboard poll ONLY while viewer connected AND autoSyncClipboard is ON. */
        bool want_clip = is_conn && atomic_load_explicit(&sh->auto_sync_clipboard, memory_order_acquire);
        if (want_clip && !clip_seeded) {
            int64_t seed_gen = 0;
            char *seed_utf8 = NULL;
            size_t seed_len = 0u;
            if (md_win_clipboard_peek_if_changed(MD_MAX_CTRL_PAYLOAD, &seed_gen, &seed_utf8, &seed_len) == MD_OK &&
                seed_utf8 != NULL) {
                md_win_clipboard_ack_gen(seed_gen);
                free(seed_utf8);
            }
            clip_seeded = true;
            last_clip_poll_us = now_us;
        } else if (want_clip && sh->transport != NULL && now_us >= last_clip_poll_us + 1000000u) {
            last_clip_poll_us = now_us;
            int64_t clip_gen = 0;
            char *clip_utf8 = NULL;
            size_t clip_len = 0u;
            MdStatus peek_st = md_win_clipboard_peek_if_changed(MD_MAX_CTRL_PAYLOAD,
                                                                &clip_gen,
                                                                &clip_utf8,
                                                                &clip_len);
            if (peek_st == MD_OK && clip_utf8 != NULL && clip_len > 0u) {
                MdStatus send_st = md_transport_host_send_ctrl(sh->transport,
                                                               MD_CTRL_CLIPBOARD_TEXT,
                                                               (const uint8_t *)clip_utf8,
                                                               clip_len);
                free(clip_utf8);
                if (send_st == MD_OK) {
                    md_win_clipboard_ack_gen(clip_gen);
                }
            } else {
                free(clip_utf8);
            }
        }

        /* 4. Exact wait timeout: INFINITE when idle -> strict 0.0% CPU dormancy! */
        DWORD wait_ms = INFINITE;
        if (want_cap && !is_running) {
            uint64_t rem_us = (next_retry_us > now_us) ? (next_retry_us - now_us) : 50000u;
            wait_ms = (DWORD)((rem_us + 999u) / 1000u);
            if (wait_ms < 20u) wait_ms = 20u;
            if (wait_ms > 2000u) wait_ms = 2000u;
        } else if (is_conn) {
            if (want_clip) {
                uint64_t next_clip_us = last_clip_poll_us + 1000000u;
                uint64_t rem_us = (next_clip_us > now_us) ? (next_clip_us - now_us) : 50000u;
                wait_ms = (DWORD)((rem_us + 999u) / 1000u);
                if (wait_ms < 50u) wait_ms = 50u;
                if (wait_ms > 1000u) wait_ms = 1000u;
            } else {
                wait_ms = 1000u;
            }
        }

        if (sh->bg_wake_event != NULL) {
            (void)WaitForSingleObject(sh->bg_wake_event, wait_ms);
        }
    }

    host_destroy_capture_release(sh);
    host_set_exec_state(sh, false);
    if (sh->transport != NULL) {
        md_transport_host_set_video_active(sh->transport, false);
    }
    return 0u;
}

ScreenHost *screen_host_create(
    Hub *hub,
    uint16_t udp_port,
    const char *home_dir,
    const char *host_name,
    const char *token_fp12
) {
    md_win_input_init();
    md_win_audio_restore_if_pending();
    {
        HANDLE proc = GetCurrentProcess();
        DWORD cur = GetPriorityClass(proc);
        if (cur == BELOW_NORMAL_PRIORITY_CLASS || cur == IDLE_PRIORITY_CLASS) {
            (void)SetPriorityClass(proc, PROCESS_MODE_BACKGROUND_END);
            (void)SetPriorityClass(proc, NORMAL_PRIORITY_CLASS);
        }
    }

    ScreenHost *sh = (ScreenHost *)calloc(1u, sizeof(*sh));
    if (!sh) {
        return NULL;
    }
    sh->hub = hub;
    sh->listen_port = udp_port;
    atomic_init(&sh->raised_window_id, 0u);
    atomic_init(&sh->effective_focus_packed, 0ULL);
    atomic_init(&sh->want_capture, false);
    atomic_init(&sh->connected, false);
    atomic_init(&sh->stop_bg, false);
    atomic_init(&sh->auto_sync_clipboard, true);
    atomic_init(&sh->pending_idr, false);
    atomic_init(&sh->pending_reconfig, false);
    atomic_init(&sh->pending_focus, false);
    atomic_init(&sh->pending_window_list, false);
    atomic_init(&sh->pending_bitrate_kbps, 0u);
    atomic_init(&sh->pending_bitrate_fps, 0u);
    atomic_init(&sh->abr_active_kbps, 10000u);
    atomic_init(&sh->abr_active_fps, 0u);
    atomic_init(&sh->last_video_frame_us, 0u);
    atomic_init(&sh->last_cursor_packed, UINT64_MAX);

    const char *h = (home_dir && home_dir[0] != '\0') ? home_dir : getenv("USERPROFILE");
    if (!h || !h[0]) h = getenv("HOME");
    if (!h || !h[0]) h = getenv("TEMP");
    if (!h || !h[0]) h = ".";
    snprintf(sh->data_dir, sizeof(sh->data_dir), "%s\\.fastcontrol", h);
    if (!ensure_win_dir_recursive(sh->data_dir)) {
        free(sh);
        return NULL;
    }
    snprintf(sh->host_name, sizeof(sh->host_name), "%s",
             (host_name && host_name[0]) ? host_name : "Windows");
    snprintf(sh->token_fp12, sizeof(sh->token_fp12), "%s", token_fp12 ? token_fp12 : "");

    sh->bg_wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!sh->bg_wake_event) {
        free(sh);
        return NULL;
    }

    char id_path[560];
    snprintf(id_path, sizeof(id_path), "%s\\screen_identity.bin", sh->data_dir);
    if (md_identity_load_or_create(id_path, &sh->identity) != MD_OK) {
        CloseHandle(sh->bg_wake_event);
        free(sh);
        return NULL;
    }

    char store_path[560];
    snprintf(store_path, sizeof(store_path), "%s\\paired_devices.dat", sh->data_dir);
    md_device_store_init(&sh->device_store, store_path);
    if (sh->token_fp12[0] != '\0') {
        md_device_store_set_token_fp(&sh->device_store, sh->token_fp12);
    }
    (void)md_device_store_load(&sh->device_store);

    InitializeCriticalSection(&sh->lock);
    InitializeCriticalSection(&sh->perf_mu);
    sh->stream_cfg.target_width = 0u;
    sh->stream_cfg.target_height = 0u;
    sh->stream_cfg.target_fps = 60u;
    sh->stream_cfg.max_bitrate_kbps = 65000u;
    sh->stream_cfg.codec = MD_CODEC_HEVC;
    sh->stream_cfg.preset = MD_QUALITY_CRISP_TEXT;
    sh->stream_cfg.hi_dpi = 1u;

    MdHostTransportConfig tcfg;
    memset(&tcfg, 0, sizeof(tcfg));
    tcfg.listen_port = sh->listen_port;
    tcfg.host_identity = &sh->identity;
    tcfg.device_store = &sh->device_store;
    snprintf(tcfg.host_name, sizeof(tcfg.host_name), "%s", sh->host_name);
    tcfg.callbacks.user_ctx = sh;
    tcfg.callbacks.on_ctrl_msg = host_handle_ctrl;
    tcfg.callbacks.on_idr_requested = host_on_idr_requested;
    tcfg.callbacks.on_bitrate_target = host_on_bitrate_target;
    tcfg.callbacks.on_session_state = host_on_session_state;

    if (md_transport_host_create(&tcfg, &sh->transport) != MD_OK) {
        DeleteCriticalSection(&sh->perf_mu);
        DeleteCriticalSection(&sh->lock);
        md_identity_wipe(&sh->identity);
        CloseHandle(sh->bg_wake_event);
        free(sh);
        return NULL;
    }

    md_transport_host_set_active_codec(sh->transport, MD_CODEC_HEVC);
    md_transport_host_set_video_active(sh->transport, false);
    return sh;
}

RelayStatus screen_host_start(ScreenHost *sh) {
    if (!sh || !sh->transport) {
        return STATUS_ERR_INVALID;
    }
    if (sh->started) {
        return STATUS_OK;
    }
    if (md_transport_host_start(sh->transport) != MD_OK) {
        return STATUS_ERR_IO;
    }
    atomic_store_explicit(&sh->stop_bg, false, memory_order_release);
    uintptr_t th = _beginthreadex(NULL, 0u, host_bg_thread_main, sh, 0u, NULL);
    if (th == 0u) {
        md_transport_stop(sh->transport);
        return STATUS_ERR_IO;
    }
    sh->bg_thread = (HANDLE)th;
    sh->started = true;
    return STATUS_OK;
}

void screen_host_stop(ScreenHost *sh) {
    if (!sh || !sh->started) {
        return;
    }
    /* Strict teardown order: stop capture + join bg_thread BEFORE stopping transport. */
    atomic_store_explicit(&sh->want_capture, false, memory_order_release);
    atomic_store_explicit(&sh->connected, false, memory_order_release);
    atomic_store_explicit(&sh->last_video_frame_us, 0u, memory_order_release);
    atomic_store_explicit(&sh->stop_bg, true, memory_order_release);
    sh_wake_bg(sh);

    if (sh->bg_thread != NULL) {
        (void)WaitForSingleObject(sh->bg_thread, INFINITE);
        CloseHandle(sh->bg_thread);
        sh->bg_thread = NULL;
    }
    host_destroy_capture_release(sh);
    md_win_audio_restore_if_pending();

    if (sh->transport != NULL) {
        md_transport_host_set_video_active(sh->transport, false);
        md_transport_stop(sh->transport);
    }

    if (sh->hub) {
        speech_cancel_stream(hub_speech(sh->hub));
    }
    md_win_release_held_inputs();
    sh->started = false;
}

void screen_host_destroy(ScreenHost *sh) {
    if (!sh) {
        return;
    }
    screen_host_stop(sh);
    host_destroy_capture_release(sh);
    md_win_audio_restore_if_pending();
    if (sh->transport != NULL) {
        md_transport_destroy(sh->transport);
        sh->transport = NULL;
    }
    if (sh->bg_wake_event != NULL) {
        CloseHandle(sh->bg_wake_event);
        sh->bg_wake_event = NULL;
    }
    DeleteCriticalSection(&sh->perf_mu);
    DeleteCriticalSection(&sh->lock);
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
    md_win_release_held_inputs();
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
    MdWindowList *wlist = (MdWindowList *)calloc(1u, sizeof(MdWindowList));
    if (!wlist) {
        return NULL;
    }
    (void)md_win_list_windows(wlist);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        free(wlist);
        return NULL;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_uint(doc, root, "displayWidth", wlist->display_width);
    yyjson_mut_obj_add_uint(doc, root, "displayHeight", wlist->display_height);
    yyjson_mut_obj_add_uint(doc, root, "activeWindowId", wlist->active_window_id);

    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (uint16_t i = 0u; i < wlist->count; ++i) {
        const MdWindowInfo *w = &wlist->items[i];
        yyjson_mut_val *o = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, o, "windowId", w->window_id);
        yyjson_mut_obj_add_int(doc, o, "pid", w->pid);
        yyjson_mut_obj_add_int(doc, o, "x", w->x);
        yyjson_mut_obj_add_int(doc, o, "y", w->y);
        yyjson_mut_obj_add_uint(doc, o, "width", w->width);
        yyjson_mut_obj_add_uint(doc, o, "height", w->height);
        yyjson_mut_obj_add_bool(doc, o, "focused", w->is_focused != 0u);
        yyjson_mut_obj_add_bool(doc, o, "codingApp", w->is_coding_app != 0u);
        yyjson_mut_obj_add_strcpy(doc, o, "appName", w->app_name);
        yyjson_mut_obj_add_strcpy(doc, o, "title", w->title);
        yyjson_mut_arr_add_val(arr, o);
    }
    yyjson_mut_obj_add_val(doc, root, "windows", arr);
    free(wlist);

    char *json = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    return json;
}

RelayStatus screen_host_focus_window(ScreenHost *sh, uint32_t window_id, bool crop, bool raise) {
    if (raise && window_id != 0u) {
        if (md_win_focus_window(window_id) == MD_OK && sh) {
            atomic_store_explicit(&sh->raised_window_id, window_id, memory_order_release);
        }
    } else if (window_id == 0u && sh) {
        atomic_store_explicit(&sh->raised_window_id, 0u, memory_order_release);
    }

    if (sh) {
        bool want_crop = crop && (window_id != 0u);
        EnterCriticalSection(&sh->lock);
        sh->stream_cfg.focus_window_id = want_crop ? window_id : 0u;
        sh->stream_cfg.crop_to_window = want_crop ? 1u : 0u;
        LeaveCriticalSection(&sh->lock);
        atomic_store_explicit(&sh->pending_focus, true, memory_order_release);
        sh_wake_bg(sh);
    }
    return STATUS_OK;
}

int host_run_daemon_loop(int sig_read_fd, const RelayConfig *cfg) {
    (void)sig_read_fd;
    (void)cfg;
    return -1;
}
