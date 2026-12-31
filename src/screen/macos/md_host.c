#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "md_platform_internal.h"
#include "screen/md_agent.h"
#include "screen/md_input.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_wire.h"
#include "types.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

typedef struct HostTxSlot {
    uint8_t *data;
    size_t cap;
    size_t len;
    uint64_t pts_us;
    MdVideoCodec codec;
    uint16_t width;
    uint16_t height;
    uint8_t flags;
    uint32_t cropped_wid;
    bool is_cropped;
} HostTxSlot;

struct ScreenHost {
    Hub *hub;
    uint16_t listen_port;
    char data_dir[512];
    char host_name[256];
    char token_fp12[16];

    MdIdentity identity;
    MdDeviceStore device_store;
    MdTransport *transport;

    /* Lazy-allocated ONLY while a screen viewer is actively connected; destroyed immediately on disconnect. */
    MdCapturePipeline *capture;
    void *latency_activity;

    pthread_mutex_t lock;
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
    pthread_t bg_thread;
    bool bg_thread_started;
    int bg_wake_pipe[2];

    /* Bounded 2-slot async video TX ring so vt_output_callback never stalls on FEC/UDP pacing. */
    pthread_t tx_thread;
    bool tx_thread_started;
    pthread_mutex_t tx_mu;
    pthread_cond_t tx_cond;
    bool tx_stop;
    bool tx_awaiting_idr;
    uint32_t tx_head;
    uint32_t tx_count;
    uint32_t tx_next_fid;
    uint64_t tx_purge_gen;
    HostTxSlot tx_slots[2];

    pthread_mutex_t perf_mu;
    uint64_t fps_window_start_us;
    uint32_t fps_window_frames;
    uint64_t fps_window_bytes;
    uint32_t last_fps_x10;
    uint32_t last_bitrate_kbps;
};

static bool ensure_dir_recursive(const char *path, mode_t mode) {
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0u || len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, path, len + 1u);
    for (size_t i = 1u; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            (void)mkdir(tmp, mode);
            tmp[i] = '/';
        }
    }
    struct stat st;
    if (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) {
        return true;
    }
    return (mkdir(tmp, mode) == 0);
}

static void sh_wake_bg(ScreenHost *sh) {
    if (!sh || sh->bg_wake_pipe[1] < 0) {
        return;
    }
    uint8_t b = 1u;
    ssize_t r = write(sh->bg_wake_pipe[1], &b, 1u);
    (void)r;
}

static void sh_drain_wake_pipe(int fd) {
    if (fd < 0) {
        return;
    }
    uint8_t buf[64];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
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
    if (!md_macos_get_cursor_norm_ex(cropped_wid, is_cropped, &cx, &cy, &dw, &dh)) {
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
    /* Lock-free atomic read: VideoToolbox callback threads MUST NEVER acquire sh->lock
     * or pipe->lock, preventing AB-BA-CA deadlock with md_io_thread_main and SCStream. */
    uint64_t packed = atomic_load_explicit(&sh->effective_focus_packed, memory_order_acquire);
    bool is_cropped = ((packed >> 32) != 0ULL);
    uint32_t cropped_wid = is_cropped ? (uint32_t)(packed & 0xFFFFFFFFULL) : 0u;
    uint32_t raised_wid = atomic_load_explicit(&sh->raised_window_id, memory_order_acquire);
    uint32_t focused_wid = (cropped_wid != 0u) ? cropped_wid : raised_wid;

    if (out_focused_wid) *out_focused_wid = focused_wid;
    if (out_cropped_wid) *out_cropped_wid = cropped_wid;
    if (out_cropped) *out_cropped = is_cropped && (cropped_wid != 0u);
}

static void host_tx_purge_locked(ScreenHost *sh, bool free_bufs) {
    sh->tx_head = 0u;
    sh->tx_count = 0u;
    sh->tx_awaiting_idr = false;
    sh->tx_purge_gen++;
    if (free_bufs) {
        for (size_t i = 0u; i < 2u; ++i) {
            free(sh->tx_slots[i].data);
            sh->tx_slots[i].data = NULL;
            sh->tx_slots[i].cap = 0u;
            sh->tx_slots[i].len = 0u;
        }
    }
}

static void host_tx_purge(ScreenHost *sh, bool free_bufs) {
    if (!sh) return;
    pthread_mutex_lock(&sh->tx_mu);
    host_tx_purge_locked(sh, free_bufs);
    pthread_cond_signal(&sh->tx_cond);
    pthread_mutex_unlock(&sh->tx_mu);
}

static void *host_tx_thread_main(void *arg) {
    ScreenHost *sh = (ScreenHost *)arg;
    uint8_t *local_buf = NULL;
    size_t local_cap = 0u;
    uint64_t seen_purge_gen = 0u;

    for (;;) {
        HostTxSlot item;
        memset(&item, 0, sizeof(item));
        uint32_t wire_fid = 0u;

        pthread_mutex_lock(&sh->tx_mu);
        while (!sh->tx_stop && sh->tx_count == 0u) {
            if (seen_purge_gen != sh->tx_purge_gen) {
                seen_purge_gen = sh->tx_purge_gen;
                if (local_buf != NULL) {
                    free(local_buf);
                    local_buf = NULL;
                    local_cap = 0u;
                }
            }
            pthread_cond_wait(&sh->tx_cond, &sh->tx_mu);
        }
        if (sh->tx_stop) {
            pthread_mutex_unlock(&sh->tx_mu);
            break;
        }

        HostTxSlot *slot = &sh->tx_slots[sh->tx_head];
        item = *slot;
        /* Swap slot buffer with thread-local buffer for zero-copy handoff. */
        slot->data = local_buf;
        slot->cap = local_cap;
        slot->len = 0u;
        local_buf = item.data;
        local_cap = item.cap;

        sh->tx_head = (sh->tx_head + 1u) & 1u;
        sh->tx_count--;
        wire_fid = ++sh->tx_next_fid;
        if (wire_fid == 0u) {
            wire_fid = ++sh->tx_next_fid;
        }
        pthread_mutex_unlock(&sh->tx_mu);

        if (local_buf && item.len > 0u && sh->transport &&
            atomic_load_explicit(&sh->connected, memory_order_acquire)) {
            MdStatus send_st = md_transport_host_send_video(sh->transport,
                                                            local_buf,
                                                            item.len,
                                                            wire_fid,
                                                            item.pts_us,
                                                            item.codec,
                                                            item.width,
                                                            item.height,
                                                            item.flags);
            if (send_st == MD_OK) {
                atomic_store_explicit(&sh->last_video_frame_us, md_now_us(), memory_order_release);
                md_transport_host_set_video_active(sh->transport, true);
                host_send_cursor_if_changed(sh, item.cropped_wid, item.is_cropped, false);
            }
        }
    }

    free(local_buf);
    return NULL;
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
    (void)frame_id;
    ScreenHost *sh = (ScreenHost *)ctx;
    if (!sh || !sh->transport || !annexb_data || len == 0u || len > MD_MAX_VIDEO_FRAME_LEN) {
        return;
    }
    if (!atomic_load_explicit(&sh->connected, memory_order_acquire)) {
        return;
    }

    uint64_t now = md_now_us();
    uint32_t snap_fps_x10 = 0u;
    uint32_t snap_bitrate_kbps = 0u;

    pthread_mutex_lock(&sh->perf_mu);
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
    pthread_mutex_unlock(&sh->perf_mu);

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

    bool need_idr = false;
    pthread_mutex_lock(&sh->tx_mu);
    if (!sh->tx_stop) {
        if (sh->tx_awaiting_idr && !is_keyframe) {
            pthread_mutex_unlock(&sh->tx_mu);
            return;
        }
        if (is_keyframe) {
            sh->tx_awaiting_idr = false;
            if (sh->tx_count >= 2u) {
                /* Fresh keyframe supersedes stale queued deltas so viewer jumps straight to live. */
                sh->tx_head = 0u;
                sh->tx_count = 0u;
            }
        } else if (sh->tx_count >= 2u) {
            /* Queue full on P-frame: shed delta cleanly and request fresh IDR so reference chain stays intact. */
            sh->tx_awaiting_idr = true;
            need_idr = true;
            pthread_mutex_unlock(&sh->tx_mu);
            atomic_store_explicit(&sh->pending_idr, true, memory_order_release);
            sh_wake_bg(sh);
            return;
        }

        uint32_t idx = (sh->tx_head + sh->tx_count) & 1u;
        HostTxSlot *slot = &sh->tx_slots[idx];
        if (slot->cap < len) {
            size_t next_cap = (slot->cap == 0u) ? (256u * 1024u) : slot->cap;
            while (next_cap < len) {
                next_cap *= 2u;
            }
            uint8_t *nb = (uint8_t *)realloc(slot->data, next_cap);
            if (!nb) {
                if (!is_keyframe) {
                    sh->tx_awaiting_idr = true;
                    need_idr = true;
                }
                pthread_mutex_unlock(&sh->tx_mu);
                if (need_idr) {
                    atomic_store_explicit(&sh->pending_idr, true, memory_order_release);
                    sh_wake_bg(sh);
                }
                return;
            }
            slot->data = nb;
            slot->cap = next_cap;
        }
        memcpy(slot->data, annexb_data, len);
        slot->len = len;
        slot->pts_us = pts_us;
        slot->codec = codec;
        slot->width = width;
        slot->height = height;
        slot->flags = flags;
        slot->cropped_wid = cropped_wid;
        slot->is_cropped = is_cropped;
        sh->tx_count++;
        pthread_cond_signal(&sh->tx_cond);
    }
    pthread_mutex_unlock(&sh->tx_mu);
}

static void host_release_inputs_if_resumed(ScreenHost *sh) {
    if (!sh || !sh->transport) {
        return;
    }
    MdTelemetrySnapshot snap;
    md_transport_get_telemetry(sh->transport, &snap);

    bool release_inputs = false;
    pthread_mutex_lock(&sh->lock);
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
    pthread_mutex_unlock(&sh->lock);

    if (release_inputs) {
        md_macos_release_held_inputs();
    }
}

static void host_on_idr_requested(void *user_ctx) {
    ScreenHost *sh = (ScreenHost *)user_ctx;
    if (!sh) {
        return;
    }
    host_release_inputs_if_resumed(sh);
    md_macos_wake_display();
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
        pthread_mutex_lock(&sh->lock);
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
        pthread_mutex_unlock(&sh->lock);

        md_macos_release_held_inputs();
        md_macos_wake_display();
        uint32_t init_abr_kbps = (telemetry != NULL && telemetry->bitrate_kbps >= 500u)
                                     ? telemetry->bitrate_kbps
                                     : 32000u;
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
        pthread_mutex_lock(&sh->lock);
        sh->last_seen_reconnect_us = 0u;
        sh->last_seen_path = MD_PATH_UNKNOWN;
        sh->last_seen_peer_ip[0] = '\0';
        sh->has_seen_session_meta = false;
        sh->stream_cfg.hi_dpi &= (uint8_t)~MD_STREAM_FLAG_AUDIO;
        pthread_mutex_unlock(&sh->lock);

        atomic_store_explicit(&sh->want_capture, false, memory_order_release);
        atomic_store_explicit(&sh->last_video_frame_us, 0u, memory_order_release);
        host_tx_purge(sh, true);
        if (sh->transport) {
            md_transport_host_set_video_active(sh->transport, false);
        }
        if (sh->hub) {
            speech_cancel_stream(hub_speech(sh->hub));
        }
        md_macos_release_held_inputs();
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

    if (host_freefall_available() && count < MD_MAX_AGENTS) {
        MdAgentSession ff;
        memset(&ff, 0, sizeof(ff));
        ff.kind = MD_AGENT_FREEFALL;
        ff.updated_at_unix = out_list->sampled_at_unix;
        char prov[96] = "chatgpt:";
        char st[32] = "idle";
        char det[128] = "Ready";
        bool running = false;
        host_freefall_status(prov, sizeof(prov), &running, st, sizeof(st), det, sizeof(det));
        ff.state = running ? MD_AGENT_RUNNING : MD_AGENT_IDLE;
        snprintf(ff.session_id, sizeof(ff.session_id), "freefall:%s", prov);
        snprintf(ff.title, sizeof(ff.title), "Freefall");
        snprintf(ff.detail, sizeof(ff.detail), "%s", det);
        out_list->items[count++] = ff;
    }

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
                (void)md_macos_inject_mouse(&ev, cropped_wid, is_cropped);
                host_send_cursor_if_changed(sh, cropped_wid, is_cropped, false);
            }
            break;
        }
        case MD_CTRL_INPUT_SCROLL: {
            MdScrollEvent ev;
            if (md_input_decode_scroll(payload, payload_len, &ev) == MD_OK) {
                (void)md_macos_inject_scroll(&ev);
            }
            break;
        }
        case MD_CTRL_INPUT_KEY: {
            MdKeyEvent ev;
            if (md_input_decode_key(payload, payload_len, &ev) == MD_OK) {
                (void)md_macos_inject_key(&ev);
            }
            break;
        }
        case MD_CTRL_INPUT_TEXT: {
            if (payload && payload_len > 0u) {
                (void)md_macos_inject_text((const char *)payload, payload_len);
            }
            break;
        }
        case MD_CTRL_INPUT_MACRO: {
            MdMacroKind macro = MD_MACRO_ENTER;
            if (md_input_decode_macro(payload, payload_len, &macro) == MD_OK) {
                (void)md_macos_inject_macro(macro);
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_TEXT: {
            if (payload && payload_len > 0u) {
                (void)md_macos_set_clipboard_text((const char *)payload, payload_len);
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_IMAGE: {
            if (payload && payload_len >= 8u && payload_len <= MAX_CLIPBOARD_IMAGE_BYTES) {
                (void)md_macos_set_clipboard_image(payload, payload_len);
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_IMAGE_PASTE: {
            if (payload && payload_len >= 8u && payload_len <= MAX_CLIPBOARD_IMAGE_BYTES) {
                (void)md_macos_set_clipboard_image_and_paste(payload, payload_len);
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
                pthread_mutex_lock(&sh->lock);
                MdVideoCodec cur_codec = sh->stream_cfg.codec;
                MdVideoCodec req_codec = (cfg.codec == MD_CODEC_HEVC || cfg.codec == MD_CODEC_H264)
                                             ? cfg.codec
                                             : cur_codec;
                sh->stream_cfg = cfg;
                sh->stream_cfg.codec = req_codec;
                pthread_mutex_unlock(&sh->lock);
                if (sh->transport) {
                    md_transport_host_set_active_codec(sh->transport, req_codec);
                }
                atomic_store_explicit(&sh->pending_reconfig, true, memory_order_release);
                sh_wake_bg(sh);
            }
            break;
        }
        case MD_CTRL_WINDOW_LIST_REQ: {
            /* Offload CGWindowList enumeration off md_io_thread_main so opening Controls never
             * stalls incoming mouse moves, keepalives, or cursor echoes. */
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
            md_macos_wake_display();
            host_on_idr_requested(sh);
            uint32_t cropped_wid = 0u;
            bool is_cropped = false;
            host_sync_effective_telemetry_meta(sh, NULL, &cropped_wid, &is_cropped);
            host_send_cursor_if_changed(sh, cropped_wid, is_cropped, true);
            break;
        }
        case MD_CTRL_FREEFALL_TASK: {
            if (payload && payload_len > 0u) {
                md_macos_wake_display();
                const char *task_ptr = (const char *)payload;
                size_t task_len = payload_len;
                yyjson_doc *tdoc = NULL;
                if (payload[0] == '{') {
                    tdoc = yyjson_read((const char *)payload, payload_len, 0);
                    yyjson_val *troot = tdoc ? yyjson_doc_get_root(tdoc) : NULL;
                    yyjson_val *vt = (troot && yyjson_is_obj(troot)) ? yyjson_obj_get(troot, "text") : NULL;
                    if (vt && yyjson_is_str(vt) && yyjson_get_len(vt) > 0u) {
                        task_ptr = yyjson_get_str(vt);
                        task_len = yyjson_get_len(vt);
                    }
                }
                (void)host_freefall_run_task(task_ptr, task_len);
                if (tdoc) yyjson_doc_free(tdoc);
            }
            break;
        }
        case MD_CTRL_FREEFALL_STOP: {
            (void)host_freefall_stop();
            (void)md_macos_inject_macro(MD_MACRO_INTERRUPT_ESC);
            (void)md_macos_inject_macro(MD_MACRO_INTERRUPT_ESC);
            break;
        }
        case MD_CTRL_FREEFALL_CONFIG: {
            if (payload && payload_len > 0u && payload_len <= 96u) {
                (void)host_freefall_set_provider((const char *)payload, payload_len);
            }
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
                md_macos_wake_display();
                (void)speech_dictate_wav_async(sp, payload + 4u, payload_len - 4u, engine);
            } else if (mode == 2u) {
                md_macos_wake_display();
                (void)speech_dictate_pcm_chunk(sp, payload + 4u, payload_len - 4u, engine, flags, seq);
            }
            break;
        }
        default:
            break;
    }
}

static int host_open_freefall_event_sock(const char *data_dir, char *out_path, size_t out_cap) {
    if (!data_dir || !data_dir[0] || !out_path || out_cap == 0u) {
        return -1;
    }
    out_path[0] = '\0';
    (void)ensure_dir_recursive(data_dir, 0700);
    int n = snprintf(out_path, out_cap, "%s/freefall_events.sock", data_dir);
    if (n <= 0 || (size_t)n >= out_cap) {
        out_path[0] = '\0';
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(out_path) >= sizeof(addr.sun_path)) {
        out_path[0] = '\0';
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) {
        out_path[0] = '\0';
        return -1;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    unlink(out_path);
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, out_path, strlen(out_path) + 1u);
    if (bind(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) != 0) {
        close(fd);
        out_path[0] = '\0';
        return -1;
    }
    (void)chmod(out_path, 0600);
    return fd;
}

static void host_set_latency_activity(ScreenHost *sh, bool active) {
    if (!sh) {
        return;
    }
    if (active) {
        pthread_mutex_lock(&sh->lock);
        bool already = (sh->latency_activity != NULL);
        pthread_mutex_unlock(&sh->lock);
        if (!already) {
            void *tok = md_macos_begin_latency_critical_activity();
            if (tok != NULL) {
                pthread_mutex_lock(&sh->lock);
                if (sh->latency_activity == NULL) {
                    sh->latency_activity = tok;
                    tok = NULL;
                }
                pthread_mutex_unlock(&sh->lock);
                if (tok != NULL) {
                    md_macos_end_latency_critical_activity(tok);
                }
            }
        }
    } else {
        pthread_mutex_lock(&sh->lock);
        void *tok = sh->latency_activity;
        sh->latency_activity = NULL;
        pthread_mutex_unlock(&sh->lock);
        if (tok != NULL) {
            md_macos_end_latency_critical_activity(tok);
        }
    }
}

static bool host_should_use_macos_444(const MdStreamConfig *cfg) {
#if defined(__aarch64__)
    /* Apple Silicon hardware VideoToolbox outputs HEVC Main/Main10 (4:2:0);
     * use zero-copy NV12 (11.6 MB vs 30.9 MB BGRA at 3456x2234) for 2.67x lower
     * capture memory bandwidth and zero BGRA->NV12 conversion overhead. */
    (void)cfg;
    return false;
#else
    if (!cfg || cfg->codec != MD_CODEC_HEVC) {
        return false;
    }
    return (cfg->hi_dpi & MD_STREAM_FLAG_CHROMA_444) != 0u;
#endif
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

static void host_send_native_client_cursor_mode(ScreenHost *sh) {
    if (!sh || !sh->transport) {
        return;
    }
    /* fmt=0 tells desktop viewers the macOS host disabled baked-in showsCursor so the viewer
     * renders its native local hardware cursor at 0 ms latency with zero double cursor. */
    uint8_t buf[14];
    memset(buf, 0, sizeof(buf));
    buf[0] = 1u; /* visible */
    buf[1] = 0u; /* fmt=0: native OS cursor */
    (void)md_transport_host_send_ctrl(sh->transport, MD_CTRL_CURSOR_SHAPE, buf, sizeof(buf));
}

static void host_destroy_capture_locked_release(ScreenHost *sh) {
    pthread_mutex_lock(&sh->lock);
    MdCapturePipeline *cap = sh->capture;
    sh->capture = NULL;
    pthread_mutex_unlock(&sh->lock);
    host_publish_effective_focus(sh, 0u, false);
    if (cap != NULL) {
        md_capture_destroy(cap);
    }
}

static void *host_bg_thread_main(void *arg) {
    ScreenHost *sh = (ScreenHost *)arg;
    uint64_t next_retry_us = 0u;
    uint64_t retry_backoff_us = 250000u;
    uint64_t last_clip_poll_us = 0u;
    bool clip_seeded = false;

    char ev_sock_path[560];
    int ev_fd = host_open_freefall_event_sock(sh->data_dir, ev_sock_path, sizeof(ev_sock_path));

    while (!atomic_load_explicit(&sh->stop_bg, memory_order_acquire)) {
        uint64_t now_us = md_now_us();
        bool want_cap = atomic_load_explicit(&sh->want_capture, memory_order_acquire);
        bool is_conn = atomic_load_explicit(&sh->connected, memory_order_acquire);

        pthread_mutex_lock(&sh->lock);
        MdCapturePipeline *cap = sh->capture;
        MdStreamConfig cfg_snap = sh->stream_cfg;
        pthread_mutex_unlock(&sh->lock);

        bool has_cap = (cap != NULL);
        bool is_running = has_cap && md_capture_is_running(cap);

        /* 1. Strict lazy ScreenCaptureKit + VideoToolbox lifecycle: bg_thread is sole owner
         * of md_capture_* calls (zero sh->lock held across md_capture_* -> zero deadlock). */
        if (want_cap && !is_running) {
            if (now_us >= next_retry_us) {
                if (!has_cap) {
                    /* Consume any pre-start config snapshot; new requests arriving during startup
                     * will re-arm pending_reconfig and wake bg_thread on the next iteration. */
                    atomic_store_explicit(&sh->pending_reconfig, false, memory_order_release);
                    atomic_store_explicit(&sh->pending_idr, false, memory_order_release);
                    uint32_t init_kbps = (uint32_t)cfg_snap.max_bitrate_kbps;
                    if (init_kbps == 0u) {
                        init_kbps = 65000u;
                    }
                    uint32_t abr_kbps = atomic_load_explicit(&sh->abr_active_kbps, memory_order_acquire);
                    if (abr_kbps >= 500u && abr_kbps < init_kbps) {
                        init_kbps = abr_kbps;
                    }
                    MdCapturePipeline *new_cap = NULL;
                    if (md_capture_create(cfg_snap.codec,
                                          cfg_snap.target_width,
                                          cfg_snap.target_height,
                                          cfg_snap.target_fps,
                                          init_kbps,
                                          host_on_encoded_frame,
                                          sh,
                                          &new_cap) == MD_OK) {
                        bool want_client_cursor = (cfg_snap.hi_dpi & MD_STREAM_FLAG_CLIENT_CURSOR) != 0u;
                        bool want_audio = (cfg_snap.hi_dpi & MD_STREAM_FLAG_AUDIO) != 0u;
                        md_capture_set_chroma_444(new_cap, host_should_use_macos_444(&cfg_snap));
                        md_capture_set_client_cursor(new_cap, want_client_cursor);
                        md_capture_set_audio(new_cap, want_audio, host_on_captured_audio, sh);
                        pthread_mutex_lock(&sh->lock);
                        sh->capture = new_cap;
                        pthread_mutex_unlock(&sh->lock);
                        cap = new_cap;
                        has_cap = true;
                    }
                }
                if (has_cap) {
                    host_set_latency_activity(sh, true);
                }
                MdStatus start_st = has_cap ? md_capture_start(cap) : MD_ERR_IO;
                if (start_st == MD_OK) {
                    uint32_t cur_wid = 0u;
                    bool cur_cropped = false;
                    md_capture_get_effective_focus(cap, &cur_wid, &cur_cropped);
                    host_publish_effective_focus(sh, cur_wid, cur_cropped);
                    if (sh->transport) {
                        md_transport_host_set_active_codec(sh->transport, md_capture_get_effective_codec(cap));
                        if ((cfg_snap.hi_dpi & MD_STREAM_FLAG_CLIENT_CURSOR) != 0u) {
                            host_send_native_client_cursor_mode(sh);
                        }
                    }
                    (void)md_capture_force_keyframe(cap);
                    retry_backoff_us = 250000u;
                    next_retry_us = 0u;
                    is_running = true;
                } else {
                    host_set_latency_activity(sh, false);
                    next_retry_us = now_us + retry_backoff_us;
                    if (retry_backoff_us < 2000000u) {
                        retry_backoff_us *= 2u;
                    }
                }
            }
        } else if (want_cap && is_running && cap != NULL) {
            /* Drain pending reconfigure, focus, bitrate, and IDR requests without holding sh->lock. */
            if (atomic_exchange_explicit(&sh->pending_reconfig, false, memory_order_acq_rel)) {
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
                bool want_client_cursor = (cfg_snap.hi_dpi & MD_STREAM_FLAG_CLIENT_CURSOR) != 0u;
                bool want_audio = (cfg_snap.hi_dpi & MD_STREAM_FLAG_AUDIO) != 0u;
                md_capture_set_chroma_444(cap, host_should_use_macos_444(&cfg_snap));
                md_capture_set_client_cursor(cap, want_client_cursor);
                md_capture_set_audio(cap, want_audio, host_on_captured_audio, sh);
                MdStatus reconf_st = md_capture_reconfigure(cap,
                                                            cfg_snap.codec,
                                                            cfg_snap.target_width,
                                                            cfg_snap.target_height,
                                                            eff_fps,
                                                            eff_kbps);
                MdVideoCodec eff_codec = md_capture_get_effective_codec(cap);
                if (reconf_st == MD_OK) {
                    pthread_mutex_lock(&sh->lock);
                    sh->stream_cfg.codec = eff_codec;
                    pthread_mutex_unlock(&sh->lock);
                }
                if (sh->transport) {
                    md_transport_host_set_active_codec(sh->transport, eff_codec);
                    if (want_client_cursor) {
                        host_send_native_client_cursor_mode(sh);
                    }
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
            /* Always destroy capture and release QoS assertion when viewer leaves
             * (even if didStopWithError set is_running=false). */
            host_destroy_capture_locked_release(sh);
            host_set_latency_activity(sh, false);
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
        } else if (!want_cap) {
            host_set_latency_activity(sh, false);
            retry_backoff_us = 250000u;
            next_retry_us = 0u;
            clip_seeded = false;
        }

        /* 2. Report video_active strictly from recent frames, handle resume input release,
         * and service offloaded window-list requests without stalling md_io_thread_main. */
        if (sh->transport != NULL) {
            if (is_conn) {
                if (atomic_exchange_explicit(&sh->pending_window_list, false, memory_order_acq_rel)) {
                    MdWindowList *wlist = (MdWindowList *)calloc(1u, sizeof(MdWindowList));
                    uint8_t *wbuf = (uint8_t *)malloc(32768u);
                    if (wlist && wbuf) {
                        if (md_macos_list_windows(wlist) == MD_OK) {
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

        /* 3. Optional 1s clipboard poll ONLY when viewer connected AND autoSyncClipboard is ON. */
        bool want_clip = is_conn && atomic_load_explicit(&sh->auto_sync_clipboard, memory_order_acquire);
        if (want_clip && !clip_seeded) {
            int64_t seed_gen = 0;
            char *seed_utf8 = NULL;
            size_t seed_len = 0u;
            if (md_macos_clipboard_peek_if_changed(MD_MAX_CTRL_PAYLOAD, &seed_gen, &seed_utf8, &seed_len) == MD_OK &&
                seed_utf8 != NULL) {
                md_macos_clipboard_ack_gen(seed_gen);
                free(seed_utf8);
            }
            clip_seeded = true;
            last_clip_poll_us = now_us;
        } else if (want_clip && sh->transport != NULL && now_us >= last_clip_poll_us + 1000000u) {
            last_clip_poll_us = now_us;
            int64_t clip_gen = 0;
            char *clip_utf8 = NULL;
            size_t clip_len = 0u;
            MdStatus peek_st = md_macos_clipboard_peek_if_changed(MD_MAX_CTRL_PAYLOAD,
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
                    md_macos_clipboard_ack_gen(clip_gen);
                }
            } else {
                free(clip_utf8);
            }
        }

        /* 4. Compute exact poll timeout: -1 (infinite sleep, 0.0% CPU) when idle! */
        int poll_ms = -1;
        if (want_cap && !is_running) {
            uint64_t rem_us = (next_retry_us > now_us) ? (next_retry_us - now_us) : 50000u;
            poll_ms = (int)((rem_us + 999u) / 1000u);
            if (poll_ms < 20) poll_ms = 20;
            if (poll_ms > 2000) poll_ms = 2000;
        } else if (is_conn) {
            if (want_clip) {
                uint64_t next_clip_us = last_clip_poll_us + 1000000u;
                uint64_t rem_us = (next_clip_us > now_us) ? (next_clip_us - now_us) : 50000u;
                poll_ms = (int)((rem_us + 999u) / 1000u);
                if (poll_ms < 50) poll_ms = 50;
                if (poll_ms > 1000) poll_ms = 1000;
            } else {
                poll_ms = 1000;
            }
        }

        struct pollfd fds[2];
        nfds_t nfds = 0u;
        int wake_idx = -1;
        int ev_idx = -1;
        if (sh->bg_wake_pipe[0] >= 0) {
            wake_idx = (int)nfds;
            fds[nfds].fd = sh->bg_wake_pipe[0];
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }
        if (ev_fd >= 0) {
            ev_idx = (int)nfds;
            fds[nfds].fd = ev_fd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }
        if (nfds > 0u) {
            int pr = poll(fds, nfds, poll_ms);
            if (pr > 0) {
                if (wake_idx >= 0 && (fds[wake_idx].revents & POLLIN) != 0) {
                    sh_drain_wake_pipe(sh->bg_wake_pipe[0]);
                }
                if (ev_idx >= 0 && (fds[ev_idx].revents & POLLIN) != 0) {
                    uint8_t ev_buf[512];
                    for (;;) {
                        ssize_t rlen = recv(ev_fd, ev_buf, sizeof(ev_buf), 0);
                        if (rlen <= 0) break;
                        if (atomic_load_explicit(&sh->connected, memory_order_acquire) &&
                            sh->transport != NULL) {
                            (void)md_transport_host_send_ctrl(sh->transport,
                                                              MD_CTRL_FREEFALL_EVENT,
                                                              ev_buf,
                                                              (size_t)rlen);
                        }
                    }
                }
            }
        }
    }

    if (ev_fd >= 0) {
        close(ev_fd);
        if (ev_sock_path[0] != '\0') {
            unlink(ev_sock_path);
        }
    }

    host_destroy_capture_locked_release(sh);
    host_set_latency_activity(sh, false);
    if (sh->transport != NULL) {
        md_transport_host_set_video_active(sh->transport, false);
    }
    return NULL;
}

ScreenHost *screen_host_create(
    Hub *hub,
    uint16_t udp_port,
    const char *home_dir,
    const char *host_name,
    const char *token_fp12
) {
    ScreenHost *sh = (ScreenHost *)calloc(1u, sizeof(*sh));
    if (!sh) {
        return NULL;
    }
    sh->hub = hub;
    sh->listen_port = udp_port;
    sh->bg_wake_pipe[0] = -1;
    sh->bg_wake_pipe[1] = -1;
    atomic_init(&sh->raised_window_id, 0u);
    atomic_init(&sh->effective_focus_packed, 0ULL);
    atomic_init(&sh->want_capture, false);
    atomic_init(&sh->connected, false);
    atomic_init(&sh->stop_bg, false);
    atomic_init(&sh->auto_sync_clipboard, true);
    atomic_init(&sh->pending_idr, false);
    atomic_init(&sh->pending_reconfig, false);
    atomic_init(&sh->pending_focus, false);
    atomic_init(&sh->pending_bitrate_kbps, 0u);
    atomic_init(&sh->pending_bitrate_fps, 0u);
    atomic_init(&sh->abr_active_kbps, 10000u);
    atomic_init(&sh->abr_active_fps, 0u);
    atomic_init(&sh->last_video_frame_us, 0u);
    atomic_init(&sh->last_cursor_packed, UINT64_MAX);

    const char *h = (home_dir && home_dir[0] != '\0') ? home_dir : getenv("HOME");
    if (!h || !h[0]) h = "/tmp";
    snprintf(sh->data_dir, sizeof(sh->data_dir), "%s/.fastcontrol", h);
    if (!ensure_dir_recursive(sh->data_dir, 0700)) {
        free(sh);
        return NULL;
    }
    snprintf(sh->host_name, sizeof(sh->host_name), "%s", (host_name && host_name[0]) ? host_name : "Mac");
    snprintf(sh->token_fp12, sizeof(sh->token_fp12), "%s", token_fp12 ? token_fp12 : "");

    if (pipe(sh->bg_wake_pipe) != 0) {
        free(sh);
        return NULL;
    }
    (void)fcntl(sh->bg_wake_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(sh->bg_wake_pipe[1], F_SETFD, FD_CLOEXEC);
    int fl0 = fcntl(sh->bg_wake_pipe[0], F_GETFL, 0);
    int fl1 = fcntl(sh->bg_wake_pipe[1], F_GETFL, 0);
    if (fl0 >= 0) (void)fcntl(sh->bg_wake_pipe[0], F_SETFL, fl0 | O_NONBLOCK);
    if (fl1 >= 0) (void)fcntl(sh->bg_wake_pipe[1], F_SETFL, fl1 | O_NONBLOCK);

    if (md_macos_load_or_create_identity(sh->data_dir, false, &sh->identity) != MD_OK) {
        close(sh->bg_wake_pipe[0]);
        close(sh->bg_wake_pipe[1]);
        free(sh);
        return NULL;
    }

    char store_path[560];
    snprintf(store_path, sizeof(store_path), "%s/paired_devices.dat", sh->data_dir);
    md_device_store_init(&sh->device_store, store_path);
    if (sh->token_fp12[0] != '\0') {
        md_device_store_set_token_fp(&sh->device_store, sh->token_fp12);
    }
    (void)md_device_store_load(&sh->device_store);

    pthread_mutex_init(&sh->lock, NULL);
    pthread_mutex_init(&sh->perf_mu, NULL);
    pthread_mutex_init(&sh->tx_mu, NULL);
    pthread_cond_init(&sh->tx_cond, NULL);
    sh->tx_stop = false;
    sh->tx_awaiting_idr = false;
    sh->tx_head = 0u;
    sh->tx_count = 0u;
    sh->tx_next_fid = 0u;
    sh->tx_purge_gen = 0u;
    sh->stream_cfg.target_width = 0u;
    sh->stream_cfg.target_height = 0u;
    sh->stream_cfg.target_fps = 120u;
    sh->stream_cfg.max_bitrate_kbps = 65000u;
    sh->stream_cfg.codec = MD_CODEC_HEVC;
    sh->stream_cfg.preset = MD_QUALITY_CRISP_TEXT;
    sh->stream_cfg.hi_dpi = MD_STREAM_FLAG_HIDPI | MD_STREAM_FLAG_CHROMA_444;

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
        pthread_cond_destroy(&sh->tx_cond);
        pthread_mutex_destroy(&sh->tx_mu);
        pthread_mutex_destroy(&sh->perf_mu);
        pthread_mutex_destroy(&sh->lock);
        md_identity_wipe(&sh->identity);
        close(sh->bg_wake_pipe[0]);
        close(sh->bg_wake_pipe[1]);
        free(sh);
        return NULL;
    }

    md_transport_host_set_active_codec(sh->transport, MD_CODEC_HEVC);
    md_transport_host_set_video_active(sh->transport, false);
    md_mac_audio_restore_if_pending();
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
    pthread_mutex_lock(&sh->tx_mu);
    sh->tx_stop = false;
    sh->tx_awaiting_idr = false;
    sh->tx_head = 0u;
    sh->tx_count = 0u;
    pthread_mutex_unlock(&sh->tx_mu);
    if (pthread_create(&sh->tx_thread, NULL, host_tx_thread_main, sh) != 0) {
        md_transport_stop(sh->transport);
        return STATUS_ERR_IO;
    }
    sh->tx_thread_started = true;

    atomic_store_explicit(&sh->stop_bg, false, memory_order_release);
    if (pthread_create(&sh->bg_thread, NULL, host_bg_thread_main, sh) != 0) {
        pthread_mutex_lock(&sh->tx_mu);
        sh->tx_stop = true;
        pthread_cond_broadcast(&sh->tx_cond);
        pthread_mutex_unlock(&sh->tx_mu);
        pthread_join(sh->tx_thread, NULL);
        sh->tx_thread_started = false;
        md_transport_stop(sh->transport);
        return STATUS_ERR_IO;
    }
    sh->bg_thread_started = true;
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

    if (sh->bg_thread_started) {
        pthread_join(sh->bg_thread, NULL);
        sh->bg_thread_started = false;
    }
    host_destroy_capture_locked_release(sh);
    host_set_latency_activity(sh, false);

    if (sh->tx_thread_started) {
        pthread_mutex_lock(&sh->tx_mu);
        sh->tx_stop = true;
        host_tx_purge_locked(sh, true);
        pthread_cond_broadcast(&sh->tx_cond);
        pthread_mutex_unlock(&sh->tx_mu);
        pthread_join(sh->tx_thread, NULL);
        sh->tx_thread_started = false;
    } else {
        host_tx_purge(sh, true);
    }

    if (sh->transport != NULL) {
        md_transport_host_set_video_active(sh->transport, false);
        md_transport_stop(sh->transport);
    }

    if (sh->hub) {
        speech_cancel_stream(hub_speech(sh->hub));
    }
    (void)host_freefall_stop();
    md_macos_release_held_inputs();
    md_mac_audio_restore_if_pending();
    sh->started = false;
}

void screen_host_destroy(ScreenHost *sh) {
    if (!sh) {
        return;
    }
    screen_host_stop(sh);
    host_destroy_capture_locked_release(sh);
    host_set_latency_activity(sh, false);
    md_mac_audio_restore_if_pending();
    if (sh->transport != NULL) {
        md_transport_destroy(sh->transport);
        sh->transport = NULL;
    }
    if (sh->bg_wake_pipe[0] >= 0) close(sh->bg_wake_pipe[0]);
    if (sh->bg_wake_pipe[1] >= 0) close(sh->bg_wake_pipe[1]);
    host_tx_purge(sh, true);
    pthread_cond_destroy(&sh->tx_cond);
    pthread_mutex_destroy(&sh->tx_mu);
    pthread_mutex_destroy(&sh->perf_mu);
    pthread_mutex_destroy(&sh->lock);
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
    md_macos_release_held_inputs();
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
    (void)md_macos_list_windows(wlist);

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
        if (md_macos_focus_window(window_id) == MD_OK && sh) {
            atomic_store_explicit(&sh->raised_window_id, window_id, memory_order_release);
        }
    } else if (window_id == 0u && sh) {
        atomic_store_explicit(&sh->raised_window_id, 0u, memory_order_release);
    }

    if (sh) {
        bool want_crop = crop && (window_id != 0u);
        pthread_mutex_lock(&sh->lock);
        sh->stream_cfg.focus_window_id = want_crop ? window_id : 0u;
        sh->stream_cfg.crop_to_window = want_crop ? 1u : 0u;
        pthread_mutex_unlock(&sh->lock);
        atomic_store_explicit(&sh->pending_focus, true, memory_order_release);
        sh_wake_bg(sh);
    }
    return STATUS_OK;
}
