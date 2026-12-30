#ifndef FASTCONTROL_TYPES_H
#define FASTCONTROL_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef _WIN32
#include "fc_win32_compat.h"
#define STAT_MTIME_SEC(st)  ((int64_t)(st).st_mtime)
#define STAT_MTIME_NSEC(st) ((int64_t)(st).st_mtime_nsec)
#define SPAWN_ADDCHDIR(fa, dir) posix_spawn_file_actions_addchdir_np((fa), (dir))
#else
#include <strings.h>
#include <pthread.h>

#ifdef __APPLE__
#include <AvailabilityMacros.h>
#define STAT_MTIME_SEC(st)  ((int64_t)(st).st_mtimespec.tv_sec)
#define STAT_MTIME_NSEC(st) ((int64_t)(st).st_mtimespec.tv_nsec)
#if defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
#define SPAWN_ADDCHDIR(fa, dir) posix_spawn_file_actions_addchdir((fa), (dir))
#else
#define SPAWN_ADDCHDIR(fa, dir) posix_spawn_file_actions_addchdir_np((fa), (dir))
#endif
#else
#define STAT_MTIME_SEC(st)  ((int64_t)(st).st_mtim.tv_sec)
#define STAT_MTIME_NSEC(st) ((int64_t)(st).st_mtim.tv_nsec)
#define SPAWN_ADDCHDIR(fa, dir) posix_spawn_file_actions_addchdir_np((fa), (dir))
#endif
#endif

#include "yyjson.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RELAY_VERSION_STR "1.0.0-c17"
#define DEFAULT_PORT 8787
#define DEFAULT_SCREEN_PORT 47910
#define MAX_WS_MSG_BYTES (1024u * 1024u)
#define MAX_UPLOAD_BYTES (25u * 1024u * 1024u)
#define MAX_TRANSCRIBE_BYTES (128u * 1024u * 1024u)
#define MAX_CLIPBOARD_IMAGE_BYTES (1887437u) /* 1.8 MiB */
#define MAX_CLIENT_QUEUE 1024u

typedef enum RelayStatus {
    STATUS_OK = 0,
    STATUS_ERR_INVALID = -1,
    STATUS_ERR_NOMEM = -2,
    STATUS_ERR_IO = -3,
    STATUS_ERR_AUTH = -4,
    STATUS_ERR_NOT_FOUND = -5,
    STATUS_ERR_TIMEOUT = -6,
    STATUS_ERR_TLS = -7,
    STATUS_ERR_PROTO = -8,
    STATUS_ERR_UNSUPPORTED = -9,
    STATUS_ERR_BUSY = -10
} RelayStatus;

/* Forward declarations of core opaque subsystems */
typedef struct Hub Hub;
typedef struct Client Client;
typedef struct HttpServer HttpServer;
typedef struct TlsContext TlsContext;
typedef struct IpcClient IpcClient;
typedef struct CodexEngine CodexEngine;
typedef CodexEngine CodexManager;
typedef struct ClaudeManager ClaudeManager;
typedef struct AntigravityManager AntigravityManager;
typedef struct GrokManager GrokManager;
typedef struct UsageManager UsageManager;
typedef struct SpeechManager SpeechManager;
typedef struct ScreenHost ScreenHost;
typedef struct FcGuiEngine FcGuiEngine;

typedef struct HostSettings {
    bool auto_sync_clipboard;
    bool cursor_highlight_glow;
    char mouse_mode[16];        /* "trackpad" | "direct" */
    char stt_provider[24];      /* "parakeet" | "whisper" | "android" */
    char freefall_provider[96]; /* allowlisted Freefall provider spec */
} HostSettings;

typedef struct ScreenHostMetrics {
    bool available;
    bool streaming;
    uint16_t udp_port;
    bool perm_screen_recording;
    bool perm_accessibility;
    uint32_t fps_x10;
    uint32_t rtt_us;
    uint32_t capture_encode_us;
    uint32_t bitrate_kbps;
    uint16_t width;
    uint16_t height;
    char codec[16];
    char path_kind[16];
    char peer_ip[64];
} ScreenHostMetrics;

typedef struct NetHostEndpoint {
    char host[256];
    uint16_t port;
    char kind[16]; /* "lan" | "tailscale" */
} NetHostEndpoint;

/* Dynamic byte buffer owned by caller (free with strbuf_free). */
typedef struct StrBuf {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

/* HTTP request/response abstraction passed from http to endpoint handlers. */
typedef struct HttpRequest {
    char method[16];
    char path[1024];
    char query[4096];
    char auth_header[512];
    char origin[256];
    char content_type[256];
    char x_file_name[4096];
    char range_header[128];
    char if_range_header[128];
    char if_none_match[128];
    const uint8_t *body;
    size_t body_len;
    char body_file_path[768];
} HttpRequest;

typedef struct HttpResponse {
    int status;
    char content_type[128];
    char extra_headers[2048];
    uint8_t *body;
    size_t body_len;
    bool owns_body;
    int file_fd;
    int64_t file_offset;
    int64_t file_len;
    bool is_streaming_file;
} HttpResponse;

/* Runtime CLI configuration (100% flag-compatible with Go fastcontrol). */
typedef struct RelayConfig {
    int port;
    uint16_t screen_port;
    char bind_spec[512];
    char token_file[512];
    char ipc_path[512];
    char home_dir[512];
    char host_name[256];
    char token[128];
    char launch_url[2048];
    bool use_tls;
    bool no_qr;
    bool no_screen;
    bool mode_pair;
    bool mode_menubar;
    bool mode_app;
    bool mode_speech_status;
    bool mode_install_speech;
    bool mode_usage_json;
} RelayConfig;

/* Client WebSocket queue & callbacks (implemented in hub.c & ws.c). */
typedef void (*WsSendFn)(void *ws_ctx, const char *json_utf8, size_t len);
typedef void (*WsCloseFn)(void *ws_ctx);

/* --- Shared utility helpers (util.c, owned by hub-main) --- */
uint64_t monotonic_ms(void);      /* Monotonic clock in milliseconds (CLOCK_MONOTONIC) */
int64_t unix_time_ms(void);      /* Wall-clock Unix epoch in milliseconds (CLOCK_REALTIME) */
int64_t unix_time_s(void);
void strbuf_init(StrBuf *b);
bool strbuf_reserve(StrBuf *b, size_t extra);
bool strbuf_append(StrBuf *b, const void *src, size_t len);
bool strbuf_append_str(StrBuf *b, const char *s);
void strbuf_free(StrBuf *b);
bool constant_time_eq(const char *a, size_t alen, const char *b, size_t blen);
bool query_get(const char *query, const char *key, char *out, size_t out_cap);
bool url_decode(const char *src, size_t src_len, char *dst, size_t dst_cap);
bool url_encode(const char *src, char *dst, size_t dst_cap);
char *utf8_sanitize(const char *s, size_t len, size_t *out_len);
bool read_file_bounded(const char *path, size_t max_bytes, uint8_t **out_data, size_t *out_len);
bool write_file_atomic(const char *path, const void *data, size_t len, unsigned int mode);
void random_uuid(char out[37]);
char *yyjson_mut_to_str(yyjson_mut_doc *doc, size_t *out_len);

/* --- Hub public contract (owned by hub-main) --- */
Hub *hub_create(const RelayConfig *cfg);
void hub_start(Hub *hub);
void hub_begin_shutdown(Hub *hub);
void hub_stop(Hub *hub);
void hub_destroy(Hub *hub);
bool hub_stopping(Hub *hub);
void hub_notify_activity(Hub *hub);
size_t hub_client_count(const Hub *hub);
bool hub_is_active(const Hub *hub);
bool hub_wait_active(Hub *hub, int timeout_ms);
void hub_touch_activity(Hub *hub);
void hub_wake_waiters(Hub *hub);

/* Called by ws when a client connects, sends a text frame, or disconnects. */
Client *hub_client_attach(Hub *hub, void *ws_ctx, WsSendFn send_fn, WsCloseFn close_fn, bool events_only);
void hub_client_detach(Hub *hub, Client *client);
void hub_handle_ws_message(Hub *hub, Client *client, const char *json_utf8, size_t len);

/* Push JSON frame to one client or broadcast to all / thread subscribers. */
bool client_push(Client *client, const char *json_utf8, size_t len);
bool client_events_only(const Client *client);
void hub_broadcast_all(Hub *hub, const char *json_utf8, size_t len);
void hub_broadcast_thread(Hub *hub, const char *provider, const char *thread_id, const char *json_utf8, size_t len);
void hub_broadcast_events(Hub *hub, const char *json_utf8, size_t len);

/* Address & TLS metadata shared between core-net and hub-main. */
void hub_set_addresses(Hub *hub, const char *const *urls, size_t count, const char *tls_pin);
size_t hub_get_addresses(Hub *hub, char out_urls[][256], size_t max_urls, char *out_pin, size_t pin_cap);
const RelayConfig *hub_config(const Hub *hub);
UsageManager *hub_usage(Hub *hub);
SpeechManager *hub_speech(Hub *hub);
CodexEngine *hub_codex(Hub *hub);
ClaudeManager *hub_claude(Hub *hub);
AntigravityManager *hub_antigravity(Hub *hub);
GrokManager *hub_grok(Hub *hub);
void hub_set_screen_host(Hub *hub, ScreenHost *sh);
ScreenHost *hub_screen_host(Hub *hub);
FcGuiEngine *hub_gui(Hub *hub);
void hub_compute_token_fp12(const Hub *hub, char out_fp12[13]);
bool hub_generate_pair_code(Hub *hub, char out_code[7], uint32_t *out_ttl_sec);
bool hub_exchange_pair_code(Hub *hub, const char *code);
uint64_t hub_bump_control_panel_rev(Hub *hub);
uint64_t hub_control_panel_rev(Hub *hub);
void hub_get_host_settings(Hub *hub, HostSettings *out);
void hub_set_host_settings(Hub *hub, const HostSettings *in);
void hub_append_recovery_peers_arr(Hub *hub, yyjson_mut_doc *doc, yyjson_mut_val *arr);

/* --- core-net subsystem contract (owned by core-net) --- */
size_t net_discover_addrs(char out_ips[][64], size_t max_ips, char *out_preferred, size_t pref_cap);
size_t net_get_host_endpoints(uint16_t port, NetHostEndpoint *out, size_t max_out);
bool net_local_hostname(char *out, size_t cap);
bool net_tailscale_hostname(char *out, size_t cap);
int net_compare_url_priority(const void *a, const void *b);
void net_mdns_start(const char *host_name, int port, bool use_tls, const char *token_fp, const char *local_host);
void net_mdns_start_ex(
    const char *host_name,
    int port,
    bool use_tls,
    const char *token_fp,
    const char *local_host,
    bool has_screen,
    bool has_voice,
    uint16_t udp_port
);
void net_mdns_stop(void);
RelayStatus tls_create(const char *tls_dir, const char *const *san_ips, size_t san_count, TlsContext **out_ctx, char out_pin_hex[65]);
RelayStatus tls_refresh_sans(TlsContext *ctx, const char *const *san_ips, size_t san_count);
bool tls_x509_spki_pin_hex(const void *x509_cert, char out_pin[65]);
void *tls_acquire_ssl_ctx(TlsContext *ctx); /* returns retained SSL_CTX*; caller must SSL_CTX_free() */
void tls_destroy(TlsContext *ctx);
void *tls_ssl_ctx(TlsContext *ctx); /* deprecated non-retained accessor for legacy unit test only */

RelayStatus http_server_start(Hub *hub, TlsContext *tls_ctx, const char *const *bind_ips, size_t bind_count, int port, HttpServer **out_srv);
void http_server_stop(HttpServer *srv);
void http_server_destroy(HttpServer *srv);

/* Pairing QR & CLI -pair client */
RelayStatus pairing_build_link(const char *host_name, const char *const *urls, size_t url_count, const char *token, const char *pin, char *out_link, size_t out_cap);
void qr_print_terminal(const char *text);
RelayStatus pairing_cli_fetch_and_print(int port, const char *token);

/* File, Image, Audio, Upload, Embedded WebFS, Speech endpoints */
bool webfs_lookup(const char *url_path, const uint8_t **out_bytes, size_t *out_len, const char **out_mime);
void handle_image_get(const HttpRequest *req, HttpResponse *resp);
void handle_audio_get(const HttpRequest *req, HttpResponse *resp);
void handle_file_get(const HttpRequest *req, HttpResponse *resp);
void handle_upload_post(const HttpRequest *req, HttpResponse *resp);

/* WebSocket framing & handshake helpers (ws.c, exposed for core unit tests) */
bool ws_compute_accept_key(const char *client_key, char out_accept[32]);
void ws_unmask_payload(uint8_t *buf, size_t len, const uint8_t mask[4]);

SpeechManager *speech_create(const char *home_dir);
void speech_begin_shutdown(SpeechManager *sp);
void speech_destroy(SpeechManager *sp);
bool speech_available(SpeechManager *sp);
bool speech_parakeet_ready(SpeechManager *sp);
bool speech_whisper_ready(SpeechManager *sp);
void speech_set_provider(SpeechManager *sp, const char *provider);
void speech_get_provider(SpeechManager *sp, char out_provider[24]);
void speech_append_status_obj(SpeechManager *sp, yyjson_mut_doc *doc, yyjson_mut_val *obj);
char *speech_status_json(SpeechManager *sp, size_t *out_len);
RelayStatus speech_install_sync(SpeechManager *sp, char *err_buf, size_t err_cap);
void speech_handle_transcribe(SpeechManager *sp, const HttpRequest *req, HttpResponse *resp);
void speech_handle_install(SpeechManager *sp, const HttpRequest *req, HttpResponse *resp);
void speech_handle_voice_dictate(SpeechManager *sp, const HttpRequest *req, HttpResponse *resp);
RelayStatus speech_dictate_wav_async(SpeechManager *sp, const uint8_t *wav_bytes, size_t wav_len, uint8_t engine_mode);
RelayStatus speech_dictate_pcm_chunk(SpeechManager *sp, const uint8_t *pcm_bytes, size_t pcm_len, uint8_t engine_mode, uint8_t flags, uint8_t seq);
void speech_cancel_stream(SpeechManager *sp);

/* --- codex-engine subsystem contract (owned by codex-engine) --- */
CodexEngine *codex_create(Hub *hub, const RelayConfig *cfg);
void codex_start(CodexEngine *cx);
void codex_stop(CodexEngine *cx);
void codex_destroy(CodexEngine *cx);

bool codex_available(const CodexEngine *cx);
bool codex_desktop_connected(const CodexEngine *cx);
const char *codex_sync_mode(CodexEngine *cx);
size_t codex_running_count(const CodexManager *cx);
void codex_append_active_sessions(CodexEngine *cx, yyjson_mut_doc *doc, yyjson_mut_val *arr);
void codex_refresh_list(CodexEngine *cx);
void codex_send_threads(CodexEngine *cx, Client *client);
void codex_send_models(CodexEngine *cx, Client *client);
void codex_send_projects(CodexEngine *cx, Client *client);
bool codex_handle_ws(CodexEngine *cx, Client *client, const char *msg_type, yyjson_val *root);
void codex_client_closed(CodexEngine *cx, Client *client);

/* Immer patch engine & Codex rollout parser (exposed for core unit tests) */
bool immer_apply_patch(yyjson_mut_doc *doc, yyjson_mut_val **root, yyjson_val *patch_obj);
bool immer_apply_patches(yyjson_mut_doc *doc, yyjson_mut_val **root, yyjson_val *patches_arr);
char *rollout_parse_file_json(const char *path, int window_turns, size_t *out_len);

/* --- claude-usage subsystem contract (owned by claude-usage) --- */
ClaudeManager *claude_create(Hub *hub, const RelayConfig *cfg);
void claude_start(ClaudeManager *cm);
void claude_stop(ClaudeManager *cm);
void claude_destroy(ClaudeManager *cm);

bool claude_available(const ClaudeManager *cm);
size_t claude_running_count(const ClaudeManager *cm);
void claude_append_active_sessions(ClaudeManager *cm, yyjson_mut_doc *doc, yyjson_mut_val *arr);
void claude_refresh_list(ClaudeManager *cm);
void claude_send_threads(ClaudeManager *cm, Client *client);
void claude_send_models(ClaudeManager *cm, Client *client);
void claude_send_projects(ClaudeManager *cm, Client *client);
bool claude_handle_ws(ClaudeManager *cm, Client *client, const char *msg_type, yyjson_val *root);
void claude_client_closed(ClaudeManager *cm, Client *client);

/* Claude JSONL transcript parser (exposed for core unit tests) */
char *claude_transcript_parse_file_json(const char *path, int window_turns, size_t *out_len);

UsageManager *usage_create(const char *home_dir, const char *host_name);
void usage_destroy(UsageManager *um);
char *usage_collect_json(UsageManager *um, bool force_refresh, size_t *out_len);
void usage_append_cached_quotas_obj(UsageManager *um, yyjson_mut_doc *doc, yyjson_mut_val *obj);
void usage_handle_http(UsageManager *um, const HttpRequest *req, HttpResponse *resp);

/* --- antigravity-sync subsystem contract (owned by antigravity-sync) --- */
AntigravityManager *antigravity_create(Hub *hub, const char *home_dir);
void antigravity_start(AntigravityManager *ag);
void antigravity_stop(AntigravityManager *ag);
void antigravity_destroy(AntigravityManager *ag);

bool antigravity_available(AntigravityManager *ag);
size_t antigravity_running_count(const AntigravityManager *ag);
void antigravity_append_active_sessions(AntigravityManager *ag, yyjson_mut_doc *doc, yyjson_mut_val *arr);
void antigravity_send_threads(AntigravityManager *ag, Client *client);
void antigravity_send_models(AntigravityManager *ag, Client *client);
void antigravity_send_projects(AntigravityManager *ag, Client *client);
bool antigravity_handle_ws(AntigravityManager *ag, Client *client, const char *op, yyjson_val *root);
void antigravity_client_closed(AntigravityManager *ag, Client *client);

/* --- grok subsystem contract (read-only local sessions + auth-guarded CLI) --- */
bool grok_auth_configured(const char *grok_home);
GrokManager *grok_create(Hub *hub, const char *home_dir);
void grok_start(GrokManager *gr);
void grok_stop(GrokManager *gr);
void grok_destroy(GrokManager *gr);

bool grok_available(const GrokManager *gr);
bool grok_signed_in(const GrokManager *gr);
size_t grok_running_count(const GrokManager *gr);
void grok_append_active_sessions(GrokManager *gr, yyjson_mut_doc *doc, yyjson_mut_val *arr);
void grok_send_threads(GrokManager *gr, Client *client);
void grok_send_models(GrokManager *gr, Client *client);
void grok_send_projects(GrokManager *gr, Client *client);
bool grok_handle_ws(GrokManager *gr, Client *client, const char *op, yyjson_val *root);
void grok_client_closed(GrokManager *gr, Client *client);

/* --- Unified Screen Host And Dormant Host Actions (macOS native / Linux stub) --- */
ScreenHost *screen_host_create(
    Hub *hub,
    uint16_t udp_port,
    const char *home_dir,
    const char *host_name,
    const char *token_fp12
);
RelayStatus screen_host_start(ScreenHost *sh);
void screen_host_stop(ScreenHost *sh);
void screen_host_destroy(ScreenHost *sh);
bool screen_host_available(const ScreenHost *sh);
uint16_t screen_host_udp_port(const ScreenHost *sh);
void screen_host_set_auto_sync_clipboard(ScreenHost *sh, bool enabled);
void screen_host_get_metrics(const ScreenHost *sh, ScreenHostMetrics *out);
void screen_host_disconnect_session(ScreenHost *sh);
RelayStatus screen_host_bootstrap_client(
    ScreenHost *sh,
    const char *client_x25519_b64,
    const char *client_ed25519_b64,
    const char *device_name,
    char host_x25519_b64[64],
    char host_ed25519_b64[64],
    uint64_t *out_seq_floor
);
RelayStatus screen_host_revoke_client(ScreenHost *sh, const char *client_x25519_b64);
char *screen_host_windows_json(ScreenHost *sh, size_t *out_len);
RelayStatus screen_host_focus_window(ScreenHost *sh, uint32_t window_id, bool crop, bool raise);

RelayStatus host_clipboard_set_text(const char *utf8, size_t len, bool paste);
RelayStatus host_clipboard_set_image(const uint8_t *bytes, size_t len, bool paste);
RelayStatus host_paste_text_preserve_clipboard(const char *utf8, size_t len);
bool host_freefall_available(void);
void host_freefall_status(
    char *out_provider,
    size_t prov_cap,
    bool *out_running,
    char *out_state,
    size_t st_cap,
    char *out_detail,
    size_t det_cap
);
RelayStatus host_freefall_run_task(const char *utf8, size_t len);
RelayStatus host_freefall_stop(void);
RelayStatus host_freefall_set_provider(const char *provider, size_t len);
int host_run_menubar_app(Hub *hub, ScreenHost *sh);
int host_run_desktop_app(Hub *hub, ScreenHost *sh, const RelayConfig *cfg);
int host_run_daemon_loop(int sig_read_fd, const RelayConfig *cfg);

/* --- Unified Control Panel & Screen Bootstrap Endpoints (src/control_panel.c) --- */
void control_panel_init(Hub *hub);
void control_panel_broadcast(Hub *hub);
char *control_panel_build_json(Hub *hub, size_t *out_len);
bool control_panel_apply_settings_val(Hub *hub, yyjson_val *root, char *err_buf, size_t err_cap);
void handle_control_panel_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_control_panel_settings_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_screen_bootstrap_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_screen_session_delete(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_screen_revoke_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_screen_windows_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_screen_focus_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_clipboard_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_voice_task_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_voice_stop_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);

/* --- Native GUI Observation And Automation Endpoints (src/gui/fc_gui_core.c) --- */
void handle_gui_status_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_displays_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_windows_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_screenshot_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_ax_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_ocr_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_inspect_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_observe_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_act_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_wait_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_TYPES_H */
