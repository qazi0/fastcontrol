#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "types.h"
#include "screen/fc_gui.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct FreefallProviderSpec {
    const char *id;
    const char *label;
} FreefallProviderSpec;

static const FreefallProviderSpec kFreefallProviders[] = {
    {"chatgpt:", "Codex"},
    {"gemini:gemini-3.5-flash-lite", "Gemini 3.5 Flash-Lite"},
    {"agy:gemini-4-hydrogen-low", "Antigravity Hydrogen"},
    {"agy:gemini-helium-low", "Antigravity Helium"},
    {"openai-compatible:default", "Splash Local"},
    {"mlx-fast:Qwen3-VL-4B-Instruct-4bit", "Local MLX"}
};

static bool is_allowed_freefall_provider(const char *s) {
    if (!s || s[0] == '\0') {
        return false;
    }
    for (size_t i = 0u; i < sizeof(kFreefallProviders) / sizeof(kFreefallProviders[0]); ++i) {
        if (strcmp(s, kFreefallProviders[i].id) == 0) {
            return true;
        }
    }
    return false;
}

static bool normalize_mouse_mode(const char *in, char out[16]) {
    if (!in || !in[0]) return false;
    if (strcasecmp(in, "trackpad") == 0 || strcasecmp(in, "touchpad") == 0) {
        snprintf(out, 16, "trackpad");
        return true;
    }
    if (strcasecmp(in, "direct") == 0) {
        snprintf(out, 16, "direct");
        return true;
    }
    return false;
}

static bool normalize_stt_provider(const char *in, char out[24]) {
    if (!in || !in[0]) return false;
    if (strcasecmp(in, "parakeet") == 0 || strcasecmp(in, "parakeet-ane") == 0) {
        snprintf(out, 24, "parakeet");
        return true;
    }
    if (strcasecmp(in, "whisper") == 0 || strcasecmp(in, "whispercpp") == 0) {
        snprintf(out, 24, "whisper");
        return true;
    }
    if (strcasecmp(in, "android") == 0) {
        snprintf(out, 24, "android");
        return true;
    }
    return false;
}

static const char *cp_fallback_home(void) {
#ifdef _WIN32
    const char *h = getenv("USERPROFILE");
    if (h && h[0]) return h;
    h = getenv("HOME");
    if (h && h[0]) return h;
    h = getenv("TEMP");
    if (h && h[0]) return h;
    return ".";
#else
    const char *h = getenv("HOME");
    return (h && h[0]) ? h : "/tmp";
#endif
}

static void settings_file_path(Hub *hub, char *out, size_t cap) {
    const RelayConfig *cfg = hub ? hub_config(hub) : NULL;
    const char *home = (cfg && cfg->home_dir[0]) ? cfg->home_dir : cp_fallback_home();
    snprintf(out, cap, "%s/.fastcontrol/host-settings.json", home);
}

static void set_json_resp(HttpResponse *resp, int status, char *json_owned, size_t len) {
    resp->status = status;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    resp->extra_headers[0] = '\0';
    resp->body = (uint8_t *)json_owned;
    resp->body_len = json_owned ? len : 0u;
    resp->owns_body = (json_owned != NULL);
}

static void set_json_err(HttpResponse *resp, int status, const char *msg) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        resp->status = status;
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "error", msg ? msg : "Internal Error");
    size_t len = 0u;
    char *s = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    set_json_resp(resp, status, s, len);
}

static void set_json_ok_bool(HttpResponse *resp, int status, const char *extra_key, bool extra_val) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        resp->status = status;
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    if (extra_key) {
        yyjson_mut_obj_add_bool(doc, root, extra_key, extra_val);
    }
    size_t len = 0u;
    char *s = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    set_json_resp(resp, status, s, len);
}

static void save_host_settings(Hub *hub, const HostSettings *s) {
    if (!hub || !s) return;
    char path[768];
    settings_file_path(hub, path, sizeof(path));

    const RelayConfig *cfg = hub_config(hub);
    const char *home = (cfg && cfg->home_dir[0]) ? cfg->home_dir : cp_fallback_home();
    if (home && home[0]) {
        char dir[640];
        snprintf(dir, sizeof(dir), "%s/.fastcontrol", home);
        (void)mkdir(dir, 0700);
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "autoSyncClipboard", s->auto_sync_clipboard);
    yyjson_mut_obj_add_bool(doc, root, "cursorHighlightGlow", s->cursor_highlight_glow);
    yyjson_mut_obj_add_str(doc, root, "mouseMode", s->mouse_mode);
    yyjson_mut_obj_add_str(doc, root, "sttProvider", s->stt_provider);
    yyjson_mut_obj_add_str(doc, root, "freefallProvider", s->freefall_provider);

    size_t len = 0u;
    char *json = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (json) {
        (void)write_file_atomic(path, json, len, 0600);
        free(json);
    }
}

void control_panel_init(Hub *hub) {
    if (!hub) return;

    HostSettings s;
    hub_get_host_settings(hub, &s);

    char path[768];
    settings_file_path(hub, path, sizeof(path));
    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    if (read_file_bounded(path, 65536u, &raw, &raw_len) && raw && raw_len > 0u) {
        yyjson_doc *doc = yyjson_read((const char *)raw, raw_len, 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            if (root && yyjson_is_obj(root)) {
                yyjson_val *v = NULL;
                if ((v = yyjson_obj_get(root, "autoSyncClipboard")) && yyjson_is_bool(v)) {
                    s.auto_sync_clipboard = yyjson_get_bool(v);
                }
                if ((v = yyjson_obj_get(root, "cursorHighlightGlow")) && yyjson_is_bool(v)) {
                    s.cursor_highlight_glow = yyjson_get_bool(v);
                }
                if ((v = yyjson_obj_get(root, "mouseMode")) && yyjson_is_str(v)) {
                    char norm[16];
                    if (normalize_mouse_mode(yyjson_get_str(v), norm)) {
                        snprintf(s.mouse_mode, sizeof(s.mouse_mode), "%s", norm);
                    }
                }
                if ((v = yyjson_obj_get(root, "sttProvider")) && yyjson_is_str(v)) {
                    char norm[24];
                    if (normalize_stt_provider(yyjson_get_str(v), norm)) {
                        snprintf(s.stt_provider, sizeof(s.stt_provider), "%s", norm);
                    }
                }
                if ((v = yyjson_obj_get(root, "freefallProvider")) && yyjson_is_str(v)) {
                    const char *fp = yyjson_get_str(v);
                    if (is_allowed_freefall_provider(fp)) {
                        snprintf(s.freefall_provider, sizeof(s.freefall_provider), "%s", fp);
                    }
                }
            }
            yyjson_doc_free(doc);
        }
        free(raw);
    }

    hub_set_host_settings(hub, &s);
    SpeechManager *sp = hub_speech(hub);
    if (sp) {
        speech_set_provider(sp, s.stt_provider);
    }
    ScreenHost *sh = hub_screen_host(hub);
    if (sh) {
        screen_host_set_auto_sync_clipboard(sh, s.auto_sync_clipboard);
    }
}

char *control_panel_build_json(Hub *hub, size_t *out_len) {
    if (!hub) {
        return NULL;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    const RelayConfig *cfg = hub_config(hub);
    ScreenHost *sh = hub_screen_host(hub);
    SpeechManager *sp = hub_speech(hub);
    UsageManager *um = hub_usage(hub);

    ScreenHostMetrics sm;
    screen_host_get_metrics(sh, &sm);
    HostSettings hs;
    hub_get_host_settings(hub, &hs);

    bool ff_avail = host_freefall_available();
    bool sp_avail = speech_available(sp);
    bool pk_ready = speech_parakeet_ready(sp);
    bool wh_ready = speech_whisper_ready(sp);
    bool clip_avail = false;
#if defined(__APPLE__) || defined(_WIN32)
    clip_avail = true;
#elif defined(FC_ENABLE_SCREEN_HOST)
    /* Wayland hands the clipboard only to the screen sharing session. */
    clip_avail = sm.available;
#endif

    yyjson_mut_obj_add_str(doc, root, "t", "controlPanel");
    yyjson_mut_obj_add_uint(doc, root, "rev", hub_control_panel_rev(hub));
    yyjson_mut_obj_add_strcpy(doc, root, "host", (cfg && cfg->host_name[0]) ? cfg->host_name : "Host");
#ifdef __APPLE__
    yyjson_mut_obj_add_str(doc, root, "platform", "darwin");
#elif defined(_WIN32)
    yyjson_mut_obj_add_str(doc, root, "platform", "windows");
#else
    yyjson_mut_obj_add_str(doc, root, "platform", "linux");
#endif

    /* capabilities */
    yyjson_mut_val *caps = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, caps, "agents", true);
    yyjson_mut_obj_add_bool(doc, caps, "screen", sm.available);
    yyjson_mut_obj_add_bool(doc, caps, "gui", fc_gui_platform_available());
    yyjson_mut_obj_add_bool(doc, caps, "voice", sp_avail || ff_avail);
    yyjson_mut_obj_add_bool(doc, caps, "clipboard", clip_avail);
    yyjson_mut_obj_add_bool(doc, caps, "freefall", ff_avail);
    yyjson_mut_val *sp_arr = yyjson_mut_arr(doc);
    if (pk_ready) yyjson_mut_arr_add_str(doc, sp_arr, "parakeet");
    if (wh_ready) yyjson_mut_arr_add_str(doc, sp_arr, "whisper");
    yyjson_mut_obj_add_val(doc, caps, "speech", sp_arr);
    yyjson_mut_obj_add_val(doc, root, "capabilities", caps);

    /* screen */
    yyjson_mut_val *scr = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, scr, "available", sm.available);
    yyjson_mut_obj_add_uint(doc, scr, "udpPort", sm.udp_port);
    yyjson_mut_obj_add_bool(doc, scr, "streaming", sm.streaming);
    yyjson_mut_val *perms = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, perms, "screenRecording", sm.perm_screen_recording);
    yyjson_mut_obj_add_bool(doc, perms, "accessibility", sm.perm_accessibility);
    yyjson_mut_obj_add_val(doc, scr, "permissions", perms);
    if (sm.streaming) {
        yyjson_mut_val *met = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_real(doc, met, "fps", (double)sm.fps_x10 / 10.0);
        yyjson_mut_obj_add_real(doc, met, "rttMs", (double)sm.rtt_us / 1000.0);
        yyjson_mut_obj_add_real(doc, met, "captureEncodeMs", (double)sm.capture_encode_us / 1000.0);
        yyjson_mut_obj_add_uint(doc, met, "bitrateKbps", sm.bitrate_kbps);
        yyjson_mut_obj_add_uint(doc, met, "width", sm.width);
        yyjson_mut_obj_add_uint(doc, met, "height", sm.height);
        yyjson_mut_obj_add_strcpy(doc, met, "codec", sm.codec[0] ? sm.codec : "hevc");
        yyjson_mut_obj_add_strcpy(doc, met, "path", sm.path_kind[0] ? sm.path_kind : "unknown");
        yyjson_mut_obj_add_strcpy(doc, met, "peerIp", sm.peer_ip);
        yyjson_mut_obj_add_val(doc, scr, "metrics", met);
    } else {
        yyjson_mut_obj_add_null(doc, scr, "metrics");
    }
    yyjson_mut_obj_add_val(doc, root, "screen", scr);

    /* settings */
    yyjson_mut_val *set = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, set, "autoSyncClipboard", hs.auto_sync_clipboard);
    yyjson_mut_obj_add_bool(doc, set, "cursorHighlightGlow", hs.cursor_highlight_glow);
    yyjson_mut_obj_add_strcpy(doc, set, "mouseMode", hs.mouse_mode[0] ? hs.mouse_mode : "trackpad");
    yyjson_mut_obj_add_strcpy(doc, set, "sttProvider", hs.stt_provider[0] ? hs.stt_provider : "parakeet");
    yyjson_mut_obj_add_strcpy(doc, set, "freefallProvider", hs.freefall_provider[0] ? hs.freefall_provider : "chatgpt:");
    yyjson_mut_obj_add_val(doc, root, "settings", set);

    /* speech */
    yyjson_mut_val *sp_obj = yyjson_mut_obj(doc);
    if (sp) {
        speech_append_status_obj(sp, doc, sp_obj);
    } else {
        yyjson_mut_obj_add_bool(doc, sp_obj, "available", false);
        yyjson_mut_obj_add_str(doc, sp_obj, "provider", hs.stt_provider[0] ? hs.stt_provider : "parakeet");
        yyjson_mut_obj_add_str(doc, sp_obj, "engine", "");
        yyjson_mut_obj_add_str(doc, sp_obj, "model", "");
        yyjson_mut_obj_add_bool(doc, sp_obj, "daemonWarm", false);
        yyjson_mut_obj_add_val(doc, sp_obj, "engines", yyjson_mut_arr(doc));
        yyjson_mut_obj_add_bool(doc, sp_obj, "installable", false);
        yyjson_mut_obj_add_bool(doc, sp_obj, "installing", false);
        yyjson_mut_obj_add_int(doc, sp_obj, "progress", 0);
        yyjson_mut_obj_add_str(doc, sp_obj, "error", "");
        yyjson_mut_obj_add_val(doc, sp_obj, "formats", yyjson_mut_arr(doc));
    }
    yyjson_mut_obj_add_val(doc, root, "speech", sp_obj);

    /* freefall */
    yyjson_mut_val *ff = yyjson_mut_obj(doc);
    char ff_prov[96] = "chatgpt:";
    char ff_state[32] = "idle";
    char ff_detail[256] = "Unavailable";
    bool ff_running = false;
    if (ff_avail) {
        host_freefall_status(ff_prov, sizeof(ff_prov), &ff_running,
                             ff_state, sizeof(ff_state), ff_detail, sizeof(ff_detail));
        if (ff_prov[0] != '\0') {
            yyjson_mut_obj_replace(set, yyjson_mut_str(doc, "freefallProvider"),
                                   yyjson_mut_strcpy(doc, ff_prov));
        }
    }
    yyjson_mut_obj_add_bool(doc, ff, "available", ff_avail);
    yyjson_mut_obj_add_strcpy(doc, ff, "provider", ff_prov);
    yyjson_mut_obj_add_bool(doc, ff, "running", ff_running);
    yyjson_mut_obj_add_strcpy(doc, ff, "state", ff_state);
    yyjson_mut_obj_add_strcpy(doc, ff, "detail", ff_detail);
    yyjson_mut_val *ff_provs = yyjson_mut_arr(doc);
    for (size_t i = 0u; i < sizeof(kFreefallProviders) / sizeof(kFreefallProviders[0]); ++i) {
        yyjson_mut_val *p = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, p, "id", kFreefallProviders[i].id);
        yyjson_mut_obj_add_str(doc, p, "label", kFreefallProviders[i].label);
        yyjson_mut_arr_add_val(ff_provs, p);
    }
    yyjson_mut_obj_add_val(doc, ff, "providers", ff_provs);
    yyjson_mut_obj_add_val(doc, root, "freefall", ff);

    /* agents */
    CodexEngine *cx = hub_codex(hub);
    ClaudeManager *cm = hub_claude(hub);
    AntigravityManager *ag = hub_antigravity(hub);
    GrokManager *gr = hub_grok(hub);

    size_t cx_run = cx ? codex_running_count(cx) : 0u;
    size_t cm_run = cm ? claude_running_count(cm) : 0u;
    size_t ag_run = ag ? antigravity_running_count(ag) : 0u;
    size_t gr_run = gr ? grok_running_count(gr) : 0u;

    yyjson_mut_val *agents = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, agents, "runningTotal", cx_run + cm_run + ag_run + gr_run);

    yyjson_mut_val *provs = yyjson_mut_obj(doc);
    yyjson_mut_val *pcx = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, pcx, "available", cx ? codex_available(cx) : false);
    yyjson_mut_obj_add_uint(doc, pcx, "running", cx_run);
    yyjson_mut_obj_add_val(doc, provs, "codex", pcx);

    yyjson_mut_val *pcm = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, pcm, "available", cm ? claude_available(cm) : false);
    yyjson_mut_obj_add_uint(doc, pcm, "running", cm_run);
    yyjson_mut_obj_add_val(doc, provs, "claude", pcm);

    yyjson_mut_val *pag = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, pag, "available", ag ? antigravity_available(ag) : false);
    yyjson_mut_obj_add_uint(doc, pag, "running", ag_run);
    yyjson_mut_obj_add_val(doc, provs, "antigravity", pag);

    yyjson_mut_val *pgr = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, pgr, "available", gr ? grok_available(gr) : false);
    yyjson_mut_obj_add_bool(doc, pgr, "signedIn", gr ? grok_signed_in(gr) : false);
    yyjson_mut_obj_add_uint(doc, pgr, "running", gr_run);
    yyjson_mut_obj_add_val(doc, provs, "grok", pgr);
    yyjson_mut_obj_add_val(doc, agents, "providers", provs);

    yyjson_mut_val *active = yyjson_mut_arr(doc);
    if (ag) antigravity_append_active_sessions(ag, doc, active);
    if (cx) codex_append_active_sessions(cx, doc, active);
    if (cm) claude_append_active_sessions(cm, doc, active);
    if (gr) grok_append_active_sessions(gr, doc, active);
    yyjson_mut_obj_add_val(doc, agents, "activeSessions", active);
    yyjson_mut_obj_add_val(doc, root, "agents", agents);

    /* recoveryPeers */
    yyjson_mut_val *rpeers = yyjson_mut_arr(doc);
    hub_append_recovery_peers_arr(hub, doc, rpeers);
    yyjson_mut_obj_add_val(doc, root, "recoveryPeers", rpeers);

    /* cached quotas (zero blocking scans) */
    yyjson_mut_val *quotas = yyjson_mut_obj(doc);
    if (um) {
        usage_append_cached_quotas_obj(um, doc, quotas);
    }
    yyjson_mut_obj_add_val(doc, root, "quotas", quotas);

    char *json = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    return json;
}

void control_panel_broadcast(Hub *hub) {
    if (!hub || hub_client_count(hub) == 0u) {
        return;
    }
    (void)hub_bump_control_panel_rev(hub);
    size_t len = 0u;
    char *json = control_panel_build_json(hub, &len);
    if (json) {
        hub_broadcast_all(hub, json, len);
        free(json);
    }
}

bool control_panel_apply_settings_val(Hub *hub, yyjson_val *root, char *err_buf, size_t err_cap) {
    if (!hub || !root || !yyjson_is_obj(root)) {
        if (err_buf && err_cap > 0u) snprintf(err_buf, err_cap, "Expected JSON Object");
        return false;
    }

    HostSettings s;
    hub_get_host_settings(hub, &s);
    bool changed_clip = false;
    bool changed_stt = false;
    bool changed_ff = false;

    yyjson_val *v = NULL;
    if ((v = yyjson_obj_get(root, "autoSyncClipboard")) != NULL) {
        if (!yyjson_is_bool(v)) {
            if (err_buf && err_cap > 0u) snprintf(err_buf, err_cap, "Invalid autoSyncClipboard");
            return false;
        }
        s.auto_sync_clipboard = yyjson_get_bool(v);
        changed_clip = true;
    }
    if ((v = yyjson_obj_get(root, "cursorHighlightGlow")) != NULL) {
        if (!yyjson_is_bool(v)) {
            if (err_buf && err_cap > 0u) snprintf(err_buf, err_cap, "Invalid cursorHighlightGlow");
            return false;
        }
        s.cursor_highlight_glow = yyjson_get_bool(v);
    }
    if ((v = yyjson_obj_get(root, "mouseMode")) != NULL) {
        char norm[16];
        if (!yyjson_is_str(v) || !normalize_mouse_mode(yyjson_get_str(v), norm)) {
            if (err_buf && err_cap > 0u) snprintf(err_buf, err_cap, "Invalid mouseMode");
            return false;
        }
        snprintf(s.mouse_mode, sizeof(s.mouse_mode), "%s", norm);
    }
    if ((v = yyjson_obj_get(root, "sttProvider")) != NULL) {
        char norm[24];
        if (!yyjson_is_str(v) || !normalize_stt_provider(yyjson_get_str(v), norm)) {
            if (err_buf && err_cap > 0u) snprintf(err_buf, err_cap, "Invalid sttProvider");
            return false;
        }
        snprintf(s.stt_provider, sizeof(s.stt_provider), "%s", norm);
        changed_stt = true;
    }
    if ((v = yyjson_obj_get(root, "freefallProvider")) != NULL) {
        const char *fp = yyjson_is_str(v) ? yyjson_get_str(v) : NULL;
        if (!is_allowed_freefall_provider(fp)) {
            if (err_buf && err_cap > 0u) snprintf(err_buf, err_cap, "Unsupported Freefall Provider");
            return false;
        }
        snprintf(s.freefall_provider, sizeof(s.freefall_provider), "%s", fp);
        changed_ff = true;
    }

    hub_set_host_settings(hub, &s);
    save_host_settings(hub, &s);

    if (changed_clip) {
        ScreenHost *sh = hub_screen_host(hub);
        if (sh) screen_host_set_auto_sync_clipboard(sh, s.auto_sync_clipboard);
    }
    if (changed_stt) {
        SpeechManager *sp = hub_speech(hub);
        if (sp) speech_set_provider(sp, s.stt_provider);
    }
    if (changed_ff && host_freefall_available()) {
        (void)host_freefall_set_provider(s.freefall_provider, strlen(s.freefall_provider));
    }

    (void)hub_bump_control_panel_rev(hub);
    return true;
}

void handle_control_panel_get(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    (void)req;
    if (!hub || !resp) return;
    size_t len = 0u;
    char *json = control_panel_build_json(hub, &len);
    if (!json) {
        set_json_err(resp, 500, "Out Of Memory");
        return;
    }
    set_json_resp(resp, 200, json, len);
}

void handle_control_panel_settings_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    if (!req->body || req->body_len == 0u || req->body_len > 65536u) {
        set_json_err(resp, 400, "Invalid Request Body");
        return;
    }
    yyjson_doc *doc = yyjson_read((const char *)req->body, req->body_len, 0);
    if (!doc) {
        set_json_err(resp, 400, "Invalid JSON");
        return;
    }
    char err_msg[128] = "";
    bool ok = control_panel_apply_settings_val(hub, yyjson_doc_get_root(doc), err_msg, sizeof(err_msg));
    yyjson_doc_free(doc);
    if (!ok) {
        set_json_err(resp, 400, err_msg[0] ? err_msg : "Invalid Settings");
        return;
    }
    size_t len = 0u;
    char *json = control_panel_build_json(hub, &len);
    if (!json) {
        set_json_err(resp, 500, "Out Of Memory");
        return;
    }
    if (hub_client_count(hub) > 0u) {
        hub_broadcast_all(hub, json, len);
    }
    set_json_resp(resp, 200, json, len);
}

void handle_screen_bootstrap_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    ScreenHost *sh = hub_screen_host(hub);
    if (!screen_host_available(sh)) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (!doc) {
            set_json_err(resp, 500, "Out Of Memory");
            return;
        }
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_bool(doc, root, "available", false);
        yyjson_mut_obj_add_str(doc, root, "error", "Screen Streaming Unavailable On This Host");
        size_t len = 0u;
        char *s = yyjson_mut_to_str(doc, &len);
        yyjson_mut_doc_free(doc);
        set_json_resp(resp, 503, s, len);
        return;
    }

    char client_x[128] = "";
    char client_ed[128] = "";
    char dev_name[128] = "Android";
    bool has_keys = false;

    if (req->body && req->body_len > 0u && req->body_len <= 16384u) {
        yyjson_doc *idoc = yyjson_read((const char *)req->body, req->body_len, 0);
        if (!idoc) {
            set_json_err(resp, 400, "Invalid JSON");
            return;
        }
        yyjson_val *iroot = yyjson_doc_get_root(idoc);
        if (iroot && yyjson_is_obj(iroot)) {
            yyjson_val *vx = yyjson_obj_get(iroot, "clientX25519Pk");
            yyjson_val *ve = yyjson_obj_get(iroot, "clientEd25519Pk");
            yyjson_val *vn = yyjson_obj_get(iroot, "deviceName");
            if (vx && yyjson_is_str(vx)) snprintf(client_x, sizeof(client_x), "%s", yyjson_get_str(vx));
            if (ve && yyjson_is_str(ve)) snprintf(client_ed, sizeof(client_ed), "%s", yyjson_get_str(ve));
            if (vn && yyjson_is_str(vn) && yyjson_get_str(vn)[0]) {
                snprintf(dev_name, sizeof(dev_name), "%s", yyjson_get_str(vn));
            }
            if (client_x[0] != '\0' || client_ed[0] != '\0') {
                has_keys = true;
            }
        }
        yyjson_doc_free(idoc);
    }

    char host_x[64] = "";
    char host_ed[64] = "";
    uint64_t seq_floor = 0u;
    RelayStatus st = screen_host_bootstrap_client(
        sh,
        has_keys ? client_x : NULL,
        has_keys ? client_ed : NULL,
        dev_name,
        host_x,
        host_ed,
        &seq_floor
    );
    if (st != STATUS_OK) {
        set_json_err(resp, (st == STATUS_ERR_INVALID) ? 400 : 500, "Invalid Client Identity Keys");
        return;
    }

    ScreenHostMetrics sm;
    screen_host_get_metrics(sh, &sm);
    const RelayConfig *cfg = hub_config(hub);
    SpeechManager *sp = hub_speech(hub);
    uint16_t udp_port = screen_host_udp_port(sh);

    bool ff_avail = host_freefall_available();
    bool sp_avail = speech_available(sp);
    bool clip_avail = false;
#if defined(__APPLE__) || defined(_WIN32)
    clip_avail = true;
#elif defined(FC_ENABLE_SCREEN_HOST)
    /* Wayland hands the clipboard only to the screen sharing session. */
    clip_avail = sm.available;
#endif

    NetHostEndpoint eps[16];
    size_t ep_count = net_get_host_endpoints(udp_port, eps, 16u);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        set_json_err(resp, 500, "Out Of Memory");
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "available", true);
    yyjson_mut_obj_add_uint(doc, root, "udpPort", udp_port);
    yyjson_mut_obj_add_strcpy(doc, root, "hostX25519Pk", host_x);
    yyjson_mut_obj_add_strcpy(doc, root, "hostEd25519Pk", host_ed);
#ifdef _WIN32
    yyjson_mut_obj_add_strcpy(doc, root, "hostName", (cfg && cfg->host_name[0]) ? cfg->host_name : "Windows");
    yyjson_mut_obj_add_str(doc, root, "platform", "windows");
#elif defined(__APPLE__)
    yyjson_mut_obj_add_strcpy(doc, root, "hostName", (cfg && cfg->host_name[0]) ? cfg->host_name : "Mac");
    yyjson_mut_obj_add_str(doc, root, "platform", "darwin");
#else
    yyjson_mut_obj_add_strcpy(doc, root, "hostName", (cfg && cfg->host_name[0]) ? cfg->host_name : "Host");
    yyjson_mut_obj_add_str(doc, root, "platform", "linux");
#endif

    yyjson_mut_val *caps = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, caps, "freefall", ff_avail);
    yyjson_mut_obj_add_bool(doc, caps, "speech", sp_avail);
    yyjson_mut_obj_add_bool(doc, caps, "voice", sp_avail || ff_avail);
    yyjson_mut_obj_add_bool(doc, caps, "clipboard", clip_avail);
    yyjson_mut_obj_add_bool(doc, caps, "gui", fc_gui_platform_available());
    yyjson_mut_obj_add_val(doc, root, "capabilities", caps);

    yyjson_mut_val *ep_arr = yyjson_mut_arr(doc);
    for (size_t i = 0u; i < ep_count; ++i) {
        yyjson_mut_val *eo = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, eo, "host", eps[i].host);
        yyjson_mut_obj_add_uint(doc, eo, "port", eps[i].port);
        yyjson_mut_obj_add_strcpy(doc, eo, "kind", eps[i].kind);
        yyjson_mut_arr_add_val(ep_arr, eo);
    }
    yyjson_mut_obj_add_val(doc, root, "endpoints", ep_arr);
    yyjson_mut_obj_add_str(doc, root, "codec", "hevc");
    yyjson_mut_obj_add_uint(doc, root, "displayWidth", sm.width ? sm.width : 1920u);
    yyjson_mut_obj_add_uint(doc, root, "displayHeight", sm.height ? sm.height : 1080u);
#ifdef _WIN32
    yyjson_mut_obj_add_uint(doc, root, "maxFps", 144u);
#else
    yyjson_mut_obj_add_uint(doc, root, "maxFps", 120u);
#endif

    yyjson_mut_val *perms = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, perms, "screenRecording", sm.perm_screen_recording);
    yyjson_mut_obj_add_bool(doc, perms, "accessibility", sm.perm_accessibility);
    yyjson_mut_obj_add_val(doc, root, "permissions", perms);
    yyjson_mut_obj_add_uint(doc, root, "handshakeSeqFloor", seq_floor);
    yyjson_mut_obj_add_bool(doc, root, "registered", has_keys);

    size_t len = 0u;
    char *json = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    set_json_resp(resp, 200, json, len);
}

void handle_screen_session_delete(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    (void)req;
    if (!hub || !resp) return;
    ScreenHost *sh = hub_screen_host(hub);
    if (sh) {
        screen_host_disconnect_session(sh);
    }
    set_json_ok_bool(resp, 200, "streaming", false);
}

void handle_screen_revoke_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    ScreenHost *sh = hub_screen_host(hub);
    if (!screen_host_available(sh)) {
        set_json_err(resp, 503, "Screen Host Unavailable");
        return;
    }
    if (!req->body || req->body_len == 0u || req->body_len > 8192u) {
        set_json_err(resp, 400, "Invalid Request Body");
        return;
    }
    yyjson_doc *doc = yyjson_read((const char *)req->body, req->body_len, 0);
    if (!doc) {
        set_json_err(resp, 400, "Invalid JSON");
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *vx = (root && yyjson_is_obj(root)) ? yyjson_obj_get(root, "clientX25519Pk") : NULL;
    const char *pk = (vx && yyjson_is_str(vx)) ? yyjson_get_str(vx) : NULL;
    RelayStatus st = pk ? screen_host_revoke_client(sh, pk) : STATUS_ERR_INVALID;
    yyjson_doc_free(doc);

    if (st == STATUS_OK) {
        set_json_ok_bool(resp, 200, "revoked", true);
    } else if (st == STATUS_ERR_NOT_FOUND) {
        set_json_err(resp, 404, "Device Not Found");
    } else {
        set_json_err(resp, 400, "Invalid Client Key");
    }
}

void handle_screen_windows_get(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    (void)req;
    if (!hub || !resp) return;
    ScreenHost *sh = hub_screen_host(hub);
    size_t len = 0u;
    char *json = screen_host_windows_json(sh, &len);
    if (!json) {
        set_json_err(resp, 500, "Could Not List Windows");
        return;
    }
    set_json_resp(resp, 200, json, len);
}

void handle_screen_focus_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    ScreenHost *sh = hub_screen_host(hub);
    if (!req->body || req->body_len == 0u || req->body_len > 8192u) {
        set_json_err(resp, 400, "Invalid Request Body");
        return;
    }
    yyjson_doc *doc = yyjson_read((const char *)req->body, req->body_len, 0);
    if (!doc) {
        set_json_err(resp, 400, "Invalid JSON");
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        set_json_err(resp, 400, "Expected JSON Object");
        return;
    }
    yyjson_val *vw = yyjson_obj_get(root, "windowId");
    yyjson_val *vc = yyjson_obj_get(root, "crop");
    yyjson_val *vr = yyjson_obj_get(root, "raise");
    uint32_t wid = (vw && yyjson_is_uint(vw)) ? (uint32_t)yyjson_get_uint(vw) : 0u;
    bool crop = (vc && yyjson_is_bool(vc)) ? yyjson_get_bool(vc) : false;
    bool raise = (vr && yyjson_is_bool(vr)) ? yyjson_get_bool(vr) : true;
    yyjson_doc_free(doc);

    RelayStatus st = screen_host_focus_window(sh, wid, crop, raise);
    if (st != STATUS_OK) {
        set_json_err(resp, 503, "Focus Window Unavailable");
        return;
    }
    set_json_ok_bool(resp, 200, "focused", true);
}

static void parse_base_ct(const char *raw, char out[64]) {
    out[0] = '\0';
    if (!raw) return;
    while (*raw == ' ' || *raw == '\t') raw++;
    size_t j = 0u;
    while (*raw && *raw != ';' && j + 1u < 64u) {
        out[j++] = (char)tolower((unsigned char)*raw++);
    }
    while (j > 0u && (out[j - 1u] == ' ' || out[j - 1u] == '\t')) j--;
    out[j] = '\0';
}

void handle_clipboard_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    (void)hub;
    if (!req || !resp) return;
    char paste_q[16] = "";
    bool paste = query_get(req->query, "paste", paste_q, sizeof(paste_q)) &&
                 (strcmp(paste_q, "1") == 0 || strcasecmp(paste_q, "true") == 0);

    char ct[64];
    parse_base_ct(req->content_type, ct);
    if (strcmp(ct, "image/png") == 0 || strcmp(ct, "image/jpeg") == 0) {
        if (!req->body || req->body_len < 8u) {
            set_json_err(resp, 400, "Invalid Image Body");
            return;
        }
        if (req->body_len > MAX_CLIPBOARD_IMAGE_BYTES) {
            set_json_err(resp, 413, "Clipboard Image Must Be Smaller Than 1.8 MB");
            return;
        }
        RelayStatus st = host_clipboard_set_image(req->body, req->body_len, paste);
        if (st == STATUS_ERR_UNSUPPORTED) {
            set_json_err(resp, 503, "Clipboard Unavailable On This Host");
        } else if (st != STATUS_OK) {
            set_json_err(resp, 500, "Could Not Write Clipboard Image");
        } else {
            set_json_ok_bool(resp, 200, "pasted", paste);
        }
        return;
    }

    /* Default to UTF-8 text/plain */
    if (!req->body || req->body_len == 0u || req->body_len > (256u * 1024u)) {
        set_json_err(resp, 400, "Invalid Clipboard Text");
        return;
    }
    RelayStatus st = host_clipboard_set_text((const char *)req->body, req->body_len, paste);
    if (st == STATUS_ERR_UNSUPPORTED) {
        set_json_err(resp, 503, "Clipboard Unavailable On This Host");
    } else if (st != STATUS_OK) {
        set_json_err(resp, 500, "Could Not Write Clipboard");
    } else {
        set_json_ok_bool(resp, 200, "pasted", paste);
    }
}

void handle_voice_task_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    (void)hub;
    if (!req || !resp) return;
    if (!req->body || req->body_len == 0u || req->body_len > 8192u) {
        set_json_err(resp, 400, "Invalid Request Body");
        return;
    }
    yyjson_doc *doc = yyjson_read((const char *)req->body, req->body_len, 0);
    if (!doc) {
        set_json_err(resp, 400, "Invalid JSON");
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        set_json_err(resp, 400, "Expected JSON Object");
        return;
    }
    yyjson_val *vt = yyjson_obj_get(root, "text");
    const char *text = (vt && yyjson_is_str(vt)) ? yyjson_get_str(vt) : NULL;
    size_t text_len = text ? strlen(text) : 0u;
    if (!text || text_len == 0u || text_len > 4096u) {
        yyjson_doc_free(doc);
        set_json_err(resp, 400, "Task Text Must Be 1 To 4096 Bytes");
        return;
    }
    yyjson_val *vp = yyjson_obj_get(root, "provider");
    if (vp && yyjson_is_str(vp) && yyjson_get_str(vp)[0] != '\0') {
        const char *prov = yyjson_get_str(vp);
        if (!is_allowed_freefall_provider(prov)) {
            yyjson_doc_free(doc);
            set_json_err(resp, 400, "Unsupported Freefall Provider");
            return;
        }
        (void)host_freefall_set_provider(prov, strlen(prov));
    }

    RelayStatus st = host_freefall_run_task(text, text_len);
    yyjson_doc_free(doc);
    if (st == STATUS_ERR_UNSUPPORTED) {
        set_json_err(resp, 503, "Freefall Is Unavailable On This Host");
        return;
    }
    if (st != STATUS_OK) {
        set_json_err(resp, 500, "Could Not Enqueue Voice Task");
        return;
    }
    set_json_ok_bool(resp, 200, "queued", true);
}

void handle_voice_stop_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    (void)hub;
    (void)req;
    if (!resp) return;
    (void)host_freefall_stop();
    set_json_ok_bool(resp, 200, "stopped", true);
}
