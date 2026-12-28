#ifndef FASTCONTROL_CODEX_INTERNAL_H
#define FASTCONTROL_CODEX_INTERNAL_H

#include "types.h"

#include <sys/stat.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Immer JSON Patch Applier (src/immer.c)
 * ============================================================================ */

bool immer_path_key(yyjson_val *elem,
                       char *key_buf,
                       size_t key_cap,
                       size_t *out_key_len,
                       int64_t *out_idx,
                       bool *out_numeric);

/* immer_apply_patch and immer_apply_patches are declared in types.h */
yyjson_mut_doc *immer_compact(yyjson_mut_doc *doc);

/* ============================================================================
 * Codex Desktop IPC Client (src/ipc.c)
 * ============================================================================ */

typedef void (*IpcBroadcastFn)(void *ctx,
                                 const char *method,
                                 const char *source_client_id,
                                 yyjson_val *params);
typedef void (*IpcResetFn)(void *ctx);

typedef struct IpcResponse {
    bool ok;
    char handled_by[128];
    char error_msg[512];
    yyjson_doc *doc;
    yyjson_val *result;
} IpcResponse;

void ipc_response_free(IpcResponse *resp);

IpcClient *ipc_create(const char *sock_path,
                           IpcBroadcastFn on_broadcast,
                           IpcResetFn on_reset,
                           void *cb_ctx);
void ipc_set_hub(IpcClient *ipc, Hub *hub);
void ipc_start(IpcClient *ipc);
void ipc_stop(IpcClient *ipc);
void ipc_destroy(IpcClient *ipc);

bool ipc_connected(const IpcClient *ipc);
bool ipc_client_id(const IpcClient *ipc, char *out, size_t cap);
int ipc_method_version(const char *method);

RelayStatus ipc_request(IpcClient *ipc,
                        const char *method,
                        yyjson_mut_val *params_val,
                        const char *target_client_id,
                        int timeout_ms,
                        int version_override,
                        IpcResponse *out_resp);

RelayStatus ipc_broadcast(IpcClient *ipc,
                          const char *method,
                          yyjson_mut_val *params_val,
                          const char *const *targets,
                          size_t target_count);

/* ============================================================================
 * Codex App-Server Multi-Client Transport & Lock Detector (src/codex_appserver.c)
 * ============================================================================ */

typedef enum AppServerMode {
    APPSRV_NONE = 0,
    APPSRV_DAEMON_WS = 1,
    APPSRV_STDIO = 2
} AppServerMode;

typedef struct CodexAppServer CodexAppServer;

typedef void (*AppServerNotifyFn)(void *ctx, const char *method, yyjson_val *params);
typedef void (*AppServerRequestFn)(void *ctx, yyjson_val *raw_id, const char *method, yyjson_val *params);
typedef void (*AppServerResetFn)(void *ctx, AppServerMode old_mode);

typedef struct AppServerResponse {
    bool ok;
    char error_msg[512];
    yyjson_doc *doc;
    yyjson_val *result;
} AppServerResponse;

typedef struct CodexLockInfo {
    bool locked;
    pid_t owner_pid;
    char owner_app[128];
    char lock_path[768];
} CodexLockInfo;

void appserver_response_free(AppServerResponse *resp);

CodexAppServer *codex_appserver_create(const char *daemon_sock_path,
                                            const char *codex_bin_path,
                                            const char *home_dir,
                                            AppServerNotifyFn on_notify,
                                            AppServerRequestFn on_request,
                                            AppServerResetFn on_reset,
                                            void *cb_ctx);
void codex_appserver_stop(CodexAppServer *as);
void codex_appserver_destroy(CodexAppServer *as);

AppServerMode codex_appserver_mode(const CodexAppServer *as);
pid_t codex_appserver_stdio_pid(const CodexAppServer *as);
bool codex_appserver_daemon_socket_exists(const CodexAppServer *as);
RelayStatus codex_appserver_connect_daemon(CodexAppServer *as);
RelayStatus codex_appserver_connect_stdio(CodexAppServer *as);

RelayStatus codex_appserver_call(CodexAppServer *as,
                                 const char *method,
                                 yyjson_mut_val *params_val,
                                 int timeout_ms,
                                 AppServerResponse *out_resp);

RelayStatus codex_appserver_notify(CodexAppServer *as,
                                   const char *method,
                                   yyjson_mut_val *params_val);

RelayStatus codex_appserver_reply_raw_id(CodexAppServer *as,
                                         yyjson_val *raw_id_val,
                                         yyjson_mut_val *result_val);

/* Native writer-lock & macOS proc_pidinfo conflict detector */
bool codex_check_writer_lock(const char *codex_home,
                                const char *thread_id,
                                const char *rollout_path,
                                CodexLockInfo *out);

/* Native macOS proc_pidinfo batch probe for active rollout writers (no lsof spawn) */
bool codex_probe_open_writers(const char *const *paths,
                                 const struct stat *stats,
                                 size_t count,
                                 bool *out_alive);

/* ============================================================================
 * Wire Model, Desktop Converter, and JSONL Rollout Reader (src/rollout.c)
 * ============================================================================ */

typedef struct AskPrompt {
    char *title;
    char **options;
    char **descriptions;
    size_t opt_count;
} AskPrompt;

typedef struct TurnItem {
    char *id;
    char *k;
    char *text;
    char *title;
    char *body;
    char *status;
    bool has_exit;
    int exit_code;
    char *phase;
    char **images;
    size_t image_count;
    char **audio;
    size_t audio_count;
    char *agent_path;
    char *agent_id;
    char *agent_kind;
    AskPrompt *asks;
    size_t ask_count;
} TurnItem;

typedef struct Turn {
    char *key;
    bool has_diff;
    char *turn_id;
    char *status;
    int64_t started_at;
    int64_t duration_ms;
    char *error;
    TurnItem *items;
    size_t item_count;
    size_t item_cap;
} Turn;

typedef struct AskQuestion {
    char *id;
    char *header;
    char *question;
    char **options;
    char **descriptions;
    size_t opt_count;
    bool other;
    bool secret;
} AskQuestion;

typedef struct ApprovalRequest {
    char *id;
    char *method;
    char *kind;
    char *title;
    char *body;
    AskQuestion *questions;
    size_t question_count;
} ApprovalRequest;

typedef struct ThreadMeta {
    bool connecting;
    char *provider;
    char *permission_mode;
    char *title;
    char *cwd;
    char *branch;
    char *model;
    char *effort;
    char *approval;
    char *reviewer;
    char *sandbox;
    int64_t ctx_used;
    int64_t ctx_max;
    int64_t turn_at;
    bool exec_mode;
    bool has_older;
    char *mode;
    bool running;
    char *runtime;
    bool read_only;
    char *agent_state;
    ApprovalRequest *requests;
    size_t request_count;
} ThreadMeta;

typedef struct RolloutStatus {
    bool running;
    char *last_msg;
    char *last_err;
    int64_t turn_at;
    char *activity;
} RolloutStatus;

typedef struct RolloutItemDelta {
    size_t turn_idx;
    size_t item_idx;
} RolloutItemDelta;

typedef struct RolloutChange {
    size_t *new_turns;
    size_t new_turn_count;
    size_t *status_turns;
    size_t status_turn_count;
    RolloutItemDelta *item_deltas;
    size_t item_delta_count;
    bool ctx_changed;
} RolloutChange;

typedef struct RolloutView RolloutView;

void turn_item_free(TurnItem *it);
void rollout_turn_free(Turn *t);
void thread_meta_free(ThreadMeta *m);
void rollout_status_free(RolloutStatus *st);
void rollout_change_free(RolloutChange *ch);

char *clip_head(const char *s, size_t max_bytes);
char *clip_plain(const char *s, size_t max_bytes);
char *clip_tail(const char *s, size_t max_bytes);
char *extract_shell_script(const char *cmd);
char *humanize_label(const char *s);
char *error_text(const char *s);
char *prefix_lines(const char *s, const char *pre);

yyjson_mut_val *turn_item_to_yyjson(yyjson_mut_doc *doc, const TurnItem *it);
yyjson_mut_val *rollout_turn_to_yyjson(yyjson_mut_doc *doc, const Turn *t);
yyjson_mut_val *thread_meta_to_yyjson(yyjson_mut_doc *doc, const ThreadMeta *m);

/* Desktop mutable state converters */
bool desktop_turn_order(yyjson_mut_val *state, char ***out_keys, size_t *out_count);
void string_list_free(char **list, size_t count);
yyjson_mut_val *desktop_entities(yyjson_mut_val *state);
void desktop_item_from_mut(yyjson_mut_val *raw, const char *home_dir, TurnItem *out);
void desktop_turn_from_mut(const char *key, yyjson_mut_val *raw, const char *home_dir, Turn *out);
void desktop_meta_from_mut(yyjson_mut_val *state, const char *fallback_title, ThreadMeta *out);
char *desktop_turn_diff(yyjson_mut_val *state, const char *key);
bool desktop_last_turn_id(yyjson_mut_val *state, char *out, size_t cap);

/* Rollout JSONL viewer and tail status */
RolloutView *rollout_create(const char *path, const char *home_dir);
void rollout_destroy(RolloutView *v);
RelayStatus rollout_load(RolloutView *v);
bool rollout_grow(RolloutView *v, size_t want_turns);
bool rollout_has_older(const RolloutView *v, size_t window);
RelayStatus rollout_poll(RolloutView *v, RolloutChange *out_ch);
size_t rollout_turn_count(const RolloutView *v);
const Turn *rollout_turn_at(const RolloutView *v, size_t idx);
const Turn *rollout_last_turn(const RolloutView *v);
bool rollout_running(const RolloutView *v);
int64_t rollout_ctx_used(const RolloutView *v);
int64_t rollout_ctx_max(const RolloutView *v);
const char *rollout_diff(const RolloutView *v, const char *key);
yyjson_mut_val *rollout_snapshot_to_yyjson(const RolloutView *v,
                                              yyjson_mut_doc *doc,
                                              size_t max_turns,
                                              bool mark_last_interrupted);

bool rollout_tail_status(const char *path,
                            const struct stat *st,
                            RolloutStatus *out_status);
bool rollout_status_cache_changed(const char *path, const struct stat *st);
bool rollout_find_by_id(const char *codex_home,
                           const char *thread_id,
                           char *out_path,
                           size_t cap);
char *rollout_activity_line(const char *line, size_t len);
void rollout_caches_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_CODEX_INTERNAL_H */
