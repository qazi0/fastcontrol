/*
 * fastcontrol: Antigravity Direct Hub Connect-RPC Internal Contract
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef FASTCONTROL_ANTIGRAVITY_INTERNAL_H
#define FASTCONTROL_ANTIGRAVITY_INTERNAL_H

#include "types.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Connect-RPC service names */
#define AGY_SVC_LS   "exa.language_server_pb.LanguageServerService"
#define AGY_SVC_CONV "product.v1.ConversationService"

/* CSRF header names */
#define AGY_HDR_LS_CSRF   "x-codeium-csrf-token"
#define AGY_HDR_CONV_CSRF "x-antigravity-csrf-token"

/* Bounded network and protocol limits */
#define AGY_MAX_DAEMON_FILE_BYTES   (64u * 1024u)
#define AGY_MAX_HTTP_HDR_BYTES      (64u * 1024u)
#define AGY_MAX_UNARY_BODY_BYTES    (32u * 1024u * 1024u)
#define AGY_MAX_STREAM_FRAME_BYTES  (64u * 1024u * 1024u)
#define AGY_STREAM_SHRINK_THRESHOLD (512u * 1024u)
#define AGY_DEFAULT_STEP_WINDOW     30

/* Discovered live Antigravity language_server endpoint.
 * SECURITY INVARIANT: csrf_token is strictly heap-allocated, MUST be wiped
 * with agy_secure_zero() on reconnect/destroy, and MUST NEVER be printed,
 * logged, or embedded in error strings, WebSocket messages, or files. */
typedef struct AgyDaemonInfo {
    pid_t pid;
    uint16_t http_port;
    char subclient_type[32];
    char ls_version[64];
    int64_t mtime_ns;
    char *csrf_token;
    size_t csrf_token_len;
} AgyDaemonInfo;

/* Response for a unary JSON Connect-RPC call. */
typedef struct AgyRpcResponse {
    int http_status;
    RelayStatus status;
    char *body;
    size_t body_len;
    char err_msg[256];
} AgyRpcResponse;

/* Streaming Connect-RPC frame callback.
 * flags == 0: uncompressed JSON message frame.
 * flags == 2: Connect end-of-stream trailer JSON frame.
 * flags == 0xFF: periodic idle tick (json_payload == NULL, json_len == 0) for trailing flush.
 * Return false to stop streaming cleanly. */
#define AGY_FRAME_IDLE_TICK 0xffu
typedef bool (*AgyStreamFrameFn)(
    void *ctx,
    uint8_t flags,
    const char *json_payload,
    size_t json_len
);

/* Incremental HTTP/1.1 Transfer-Encoding: chunked + 5-byte Connect envelope parser. */
typedef struct AgyConnectStreamParser {
    bool chunked;
    int chunk_state;         /* 0=size line, 1=payload, 2=trailing CRLF, 3=done */
    size_t chunk_rem;
    char chunk_line[64];
    size_t chunk_line_len;
    bool chunk_line_overflow;

    uint8_t env_hdr[5];
    size_t env_hdr_len;
    uint8_t env_flags;
    uint32_t env_expected_len;
    StrBuf env_payload;
    bool end_stream_seen;
    bool proto_error;
} AgyConnectStreamParser;

/* Secure memory wipe (uses memset_s on macOS / volatile fallback elsewhere). */
void agy_secure_zero(void *ptr, size_t len);
void agy_redact_secret(char *buf, const char *secret, size_t secret_len);

/* Daemon info lifecycle helpers. */
void agy_daemon_info_clear(AgyDaemonInfo *info);
bool agy_daemon_info_copy(AgyDaemonInfo *dst, const AgyDaemonInfo *src);

/* Daemon discovery scanning JSON files in <daemon_dir> (or <home_dir>/.gemini/antigravity/daemon).
 * Verifies BOTH kill(pid, 0) == 0 AND non-blocking loopback TCP connect to 127.0.0.1:<httpPort>.
 * Ranks live candidates: subclientType == "hub" (newest mtime / highest lsVersion), then "cli".
 * Never spawns agy acp. */
bool agy_discover_daemon_dir(
    const char *daemon_dir,
    int connect_timeout_ms,
    AgyDaemonInfo *out_info
);
bool agy_discover_daemon(
    const char *home_dir,
    int connect_timeout_ms,
    AgyDaemonInfo *out_info
);

/* Loopback-only non-blocking TCP connect to 127.0.0.1:<port> with SO_NOSIGPIPE + FD_CLOEXEC. */
int agy_connect_loopback(
    uint16_t port,
    int timeout_ms,
    int wake_fd,
    const atomic_bool *stop_flag
);

/* Unary JSON Connect-RPC call over 127.0.0.1:<port>. */
void agy_rpc_response_free(AgyRpcResponse *resp);
RelayStatus agy_rpc_unary(
    const AgyDaemonInfo *daemon,
    const char *service,
    const char *method,
    const char *csrf_header,
    const char *req_json,
    size_t req_len,
    int timeout_ms,
    int wake_fd,
    const atomic_bool *stop_flag,
    AgyRpcResponse *out_resp
);

/* Streaming Connect-RPC call (application/connect+json) over 127.0.0.1:<port>. */
RelayStatus agy_rpc_stream(
    const AgyDaemonInfo *daemon,
    const char *service,
    const char *method,
    const char *csrf_header,
    const char *req_json,
    size_t req_len,
    int connect_timeout_ms,
    int wake_fd,
    const atomic_bool *stop_flag,
    AgyStreamFrameFn on_frame,
    void *frame_ctx,
    int *out_http_status,
    char *err_buf,
    size_t err_cap
);

/* Incremental Connect-RPC stream parser (handles arbitrary split TCP chunks). */
void agy_stream_parser_init(AgyConnectStreamParser *p, bool chunked);
void agy_stream_parser_free(AgyConnectStreamParser *p);
RelayStatus agy_stream_parser_feed(
    AgyConnectStreamParser *p,
    const uint8_t *data,
    size_t len,
    AgyStreamFrameFn on_frame,
    void *frame_ctx,
    bool *out_stop
);

/* Build SendUserCascadeMessage JSON payload (exported for direct unit tests). */
char *agy_build_send_payload(
    const char *cascade_id,
    const char *text,
    const char *const *image_paths,
    size_t image_count,
    const char *const *file_paths,
    size_t file_count,
    const char *home_dir,
    const char *requested_model,
    const char *permission_mode,
    size_t *out_len
);

/* Shared activity counter & hub notification (also declared in types.h). */
size_t antigravity_running_count(const AntigravityManager *ag);
void hub_notify_activity(Hub *hub);

/* Configure custom daemon directory on a manager (for deterministic unit tests). */
void antigravity_set_daemon_dir(AntigravityManager *ag, const char *daemon_dir);

/* --- Offline detection & Antigravity CLI (agy) discovery --- */

bool agy_has_summaries_db(const char *home_dir);
bool agy_find_cli_binary(const char *home_dir, char *out_path, size_t out_cap);

/* Build ACP session/prompt content blocks JSON array (reusing upload validation). */
char *agy_acp_build_prompt_blocks(
    const char *text,
    const char *const *image_paths,
    size_t image_count,
    const char *home_dir,
    size_t *out_len
);

/* --- Lazy agy ACP JSON-RPC 2.0 client (used ONLY when Desktop Hub LS is closed) --- */

typedef struct AgyAcpClient AgyAcpClient;

typedef enum AgyAcpEventKind {
    AGY_ACP_EV_UPDATE = 0,
    AGY_ACP_EV_PERMISSION = 1,
    AGY_ACP_EV_ELICITATION = 2,
    AGY_ACP_EV_CLOSE = 3
} AgyAcpEventKind;

typedef void (*AgyAcpEventFn)(
    void *ctx,
    AgyAcpEventKind kind,
    const char *req_id,
    const char *params_json,
    size_t params_len,
    const char *err_msg
);

typedef struct AgyAcpConfig {
    const char *bin_path;
    const char *app_data_dir;
    const char *cwd;
    bool skip_permissions;
    AgyAcpEventFn on_event;
    void *event_ctx;
} AgyAcpConfig;

AgyAcpClient *agy_acp_start(const AgyAcpConfig *cfg, char *err_buf, size_t err_cap);
bool agy_acp_is_closed(const AgyAcpClient *c);
bool agy_acp_supports_resume(const AgyAcpClient *c);
uint64_t agy_acp_last_rpc_ms(const AgyAcpClient *c);
void agy_acp_touch(AgyAcpClient *c);

RelayStatus agy_acp_call(
    AgyAcpClient *c,
    const char *method,
    const char *params_json,
    size_t params_len,
    int timeout_ms,
    char **out_result_json,
    size_t *out_result_len,
    int *out_rpc_err_code,
    char *err_buf,
    size_t err_cap
);

RelayStatus agy_acp_notify(
    AgyAcpClient *c,
    const char *method,
    const char *params_json,
    size_t params_len
);

RelayStatus agy_acp_respond_permission(
    AgyAcpClient *c,
    const char *req_id,
    const char *option_id,
    bool cancelled
);

RelayStatus agy_acp_respond_elicitation(
    AgyAcpClient *c,
    const char *req_id,
    const char *action,
    const char *content_json,
    size_t content_len
);

void agy_acp_cancel_pending(AgyAcpClient *c, const char *session_id);
void agy_acp_drain_dispatch(AgyAcpClient *c);
void agy_acp_abort(AgyAcpClient *c);
void agy_acp_close(AgyAcpClient *c);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_ANTIGRAVITY_INTERNAL_H */
