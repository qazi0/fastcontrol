#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "codex_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/evp.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifndef _WIN32
#include <dirent.h>
#include <glob.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#define WINDOW_TURNS 15u
#define MORE_TURNS 15u
#define FLUSH_EVERY_MS 60u
#define POLL_EVERY_MS 300u
#define LIST_TICK_ACTIVE_MS 1000u
#define LIST_TICK_IDLE_MS 2000u
#define LIST_FULL_MS 30000u
#define DAEMON_PROBE_MS 5000u
#define SEARCH_MAX_RESULTS 50u
#define SEARCH_MAX_SCAN_FILES 250u
#define SEARCH_CHUNK_BYTES (64u * 1024u)
#define SEARCH_MAX_FILE_BYTES (4u * 1024u * 1024u)
#define SEARCH_MAX_LINE_BYTES (32u * 1024u)
#define CMD_CACHE_MAX 256u
#define CMD_CACHE_TTL_MS 30000u
#define FOLLOW_RETRY_MS 5000u
#define IDLE_SHUTDOWN_MS 60000u
#define IPC_TIMEOUT_MS 15000
#define TURN_SUBMIT_TIMEOUT_MS 45000
#define APPSRV_RPC_TIMEOUT_MS 30000
#define ORG_FILE_LIMIT (8u * 1024u * 1024u)
#define ORG_ROW_LIMIT 20000u
#define MAX_WATCHED 6u
#define OWNER_CACHE_TTL_MS 3000u
#define OWNER_CACHE_CAP 2048u
#define OWNER_MISS_CONFIRM_COUNT 2u
#define CODEX_COMPLETE_SETTLE_MS 6000u
#define CODEX_COMPLETE_MIN_IDLE_POLLS 2u
#define IMMER_COMPACT_INTERVAL 256u
#define MAX_DIFF_WIRE (2u * 1024u * 1024u)

/* ============================================================================
 * Small string / time / JSON utilities
 * ============================================================================ */

static char *cx_dup(const char *s) {
    if (!s) {
        return NULL;
    }
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (!p) {
        return NULL;
    }
    memcpy(p, s, n + 1);
    return p;
}

static char *cx_dupn(const char *s, size_t n) {
    if (!s) {
        return NULL;
    }
    char *p = (char *)malloc(n + 1);
    if (!p) {
        return NULL;
    }
    if (n > 0) {
        memcpy(p, s, n);
    }
    p[n] = '\0';
    return p;
}

static char *cx_dup_nonempty(const char *s) {
    if (!s || s[0] == '\0') {
        return NULL;
    }
    return cx_dup(s);
}

static const char *jstr(yyjson_val *obj, const char *key) {
    if (!obj || !yyjson_is_obj(obj)) {
        return "";
    }
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (v && yyjson_is_str(v)) {
        const char *s = yyjson_get_str(v);
        return s ? s : "";
    }
    return "";
}

static void add_opt_s(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *k, const char *v) {
    if (v && v[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, obj, k, v);
    }
}

static bool same_stat_exact(const struct stat *a, const struct stat *b) {
    if (!a || !b) {
        return false;
    }
    return a->st_dev == b->st_dev &&
           a->st_ino == b->st_ino &&
           a->st_size == b->st_size &&
           STAT_MTIME_SEC(*a) == STAT_MTIME_SEC(*b) &&
           STAT_MTIME_NSEC(*a) == STAT_MTIME_NSEC(*b);
}

static void cx_timespec_add_ms(struct timespec *ts, int64_t ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    if (ms <= 0) {
        return;
    }
    ts->tv_sec += (time_t)(ms / 1000);
    ts->tv_nsec += (long)((ms % 1000) * 1000000LL);
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static bool set_fd_cloexec(int fd) {
    int f = fcntl(fd, F_GETFD);
    return f >= 0 && fcntl(fd, F_SETFD, f | FD_CLOEXEC) == 0;
}

static bool set_fd_nonblock(int fd) {
    int f = fcntl(fd, F_GETFL);
    return f >= 0 && fcntl(fd, F_SETFL, f | O_NONBLOCK) == 0;
}

static bool cx_is_stopping(const CodexEngine *cx);

/* ============================================================================
 * Domain structs: ThreadInfo, Organization, ExecRun, AppServer Events, Session
 * ============================================================================ */

typedef enum SessionTransport {
    SESS_TAIL = 0,
    SESS_LEGACY_IPC = 1,
    SESS_DAEMON_WS = 2,
    SESS_STDIO = 3
} SessionTransport;

typedef struct ThreadInfo {
    char *provider;
    char *id;
    char *title;
    char *preview;
    char *cwd;
    char *source;
    char *kind;
    int64_t recency;
    char *rollout;
    bool active;
    bool live;
    bool running;
    bool attention;
    bool subagent;
    char *parent_id;
    char *agent_path;
    char *agent_name;
    char *agent_id;
    char *agent_tool_id;
    char *agent_state;
    char *activity;
    bool pinned;
    bool exec_mode;
    char *last_msg;
    char *last_err;
    int64_t turn_at;
    char *branch;
    char *display_title;
    char *project_id;
    char **group_ids;
    size_t group_id_count;
    char *relation;
    char *origin;
    int subagent_count;

    /* DB settings */
    char *model;
    char *effort;
    char *approval;
    char *sandbox;
} ThreadInfo;

typedef struct OrgGroup {
    char *id;
    char *name;
    char *kind;
    int order;
    char **roots;
    size_t root_count;
} OrgGroup;

typedef struct OrgPlacement {
    char *thread_id;
    char *display_title;
    char *project_id;
    char **group_ids;
    size_t group_id_count;
    char *parent_id;
    char *relation;
    int position;
    bool archived;
} OrgPlacement;

typedef struct OrgSnapshot {
    OrgGroup *groups;
    size_t group_count;
    OrgPlacement *placements;
    size_t placement_count;
} OrgSnapshot;

typedef struct ForkLink {
    char *child;
    char *parent;
} ForkLink;

typedef struct PrevThreadState {
    char *id;
    bool running;
    bool attention;
    bool pending_complete;
    uint64_t idle_since_ms;
    uint32_t idle_polls;
} PrevThreadState;

typedef struct ClientSlot {
    Client *client;
    bool closed;
    int in_flight;
} ClientSlot;

typedef struct QueuedMsg {
    char *text;
    char **images;
    size_t image_count;
} QueuedMsg;

typedef struct ExecRun {
    char id[128];
    char *prompt;
    pid_t pid;
    pthread_mutex_t mu;
    bool done;
    QueuedMsg *queued;
    size_t queued_count;
    int refcount;
    struct ExecRun *next;
} ExecRun;

typedef struct DirtyTurn {
    char *key;
    bool full_turn;
    bool head_dirty;
    size_t *dirty_items;
    size_t dirty_item_count;
} DirtyTurn;

typedef struct IpcFrameQueueItem {
    char method[64];
    char source_client_id[128];
    char conversation_id[128];
    yyjson_doc *doc;
    struct IpcFrameQueueItem *next;
} IpcFrameQueueItem;

typedef struct AppSrvEventItem {
    bool is_request;
    char method[128];
    yyjson_doc *doc; /* holds {"id":..., "params":...} or params object */
    struct AppSrvEventItem *next;
} AppSrvEventItem;

typedef struct PendingServerReq {
    char req_id_str[128];
    char thread_id[128];
    char method[128];
    yyjson_doc *doc; /* {"id": <raw>, "method": "...", "params": {...}} */
    struct PendingServerReq *next;
} PendingServerReq;

typedef struct CodexSession {
    char id[128];
    ThreadInfo info;

    pthread_mutex_t mu;
    Client **subs;
    size_t sub_count;
    bool live;
    bool meta_known;
    bool running;
    bool attention;
    char attn_msg[300];
    int64_t turn_at;
    bool watch;
    bool closed;
    int waiters;
    pthread_cond_t live_cond;

    /* Owned by session_thread / guarded by session_mu */
    SessionTransport transport;
    char owner[128];
    int64_t revision;
    yyjson_mut_doc *state_doc;
    yyjson_mut_val *state_root;
    uint32_t patch_count;

    char **sent_keys;
    size_t sent_key_count;
    DirtyTurn *dirty;
    size_t dirty_count;
    bool dirty_meta;
    bool dirty_ord;

    char *last_meta_json;
    char *last_open_json;
    RolloutView *rv;
    bool following;
    bool awaiting_snapshot;
    bool connecting;
    bool try_follow_in_flight;
    int64_t snapshot_min_rev;
    uint64_t follow_at_ms;
    uint64_t last_try_ms;
    uint64_t idle_since_ms;
    size_t window;
    uint64_t more_at_ms;
    bool pending_more;
    bool pending_resync;
    bool pending_drop_live;
    bool pending_send_meta;

    struct CodexSession *next;
} CodexSession;

typedef struct OwnerCacheEntry {
    char *path;
    struct stat st;
    uint64_t checked_ms;
    bool alive;
    bool known;
    uint32_t miss_count;
} OwnerCacheEntry;

typedef struct OrgCacheStamp {
    char path[768];
    bool exists;
    struct stat st;
} OrgCacheStamp;

typedef struct CodexCommand {
    char *name;
    char *description;
    char *input_hint;
} CodexCommand;

struct CodexEngine {
    Hub *hub;
    RelayConfig cfg;
    char codex_home[640];
    char db_path[768]; /* Guarded by mu */
    char forks_path[768];
    char daemon_sock_path[512];
    char codex_bin[768];

    IpcClient *ipc;
    CodexAppServer *app_server;

    /* Client liveness registry (prevents UAF on async pushes) */
    pthread_mutex_t client_mu;
    pthread_cond_t client_cv;
    ClientSlot *clients;
    size_t client_count;
    size_t client_cap;

    /* List refresh serialization & state */
    pthread_mutex_t list_mu;
    pthread_mutex_t mu;
    ThreadInfo *threads;
    size_t thread_count;
    OrgSnapshot org_state;
    char *list_json;
    size_t list_json_len;
    PrevThreadState *prev_states;
    size_t prev_state_count;
    bool has_prev_states;

    /* Organization cache */
    pthread_mutex_t org_cache_mu;
    OrgCacheStamp org_stamps[3];
    char org_ids_hash[65];
    bool org_cache_valid;
    OrgSnapshot org_cache_snap;

    /* Supplemental fork links */
    pthread_mutex_t links_mu;
    ForkLink *links;
    size_t link_count;

    /* Slash commands / skills cache (leaf lock; I/O always runs unlocked) */
    pthread_mutex_t cmd_mu;
    CodexCommand *cached_cmds;
    size_t cached_cmd_count;
    uint64_t cmd_checked_ms;
    struct stat cmd_dir_st[3];
    bool cmd_dir_exists[3];
    bool cmd_cache_valid;
    char local_cmd_cwd[PATH_MAX];
    CodexCommand *local_cmds;
    size_t local_cmd_count;
    uint64_t local_cmd_checked_ms;

    /* Rollout owner cache */
    pthread_mutex_t owner_mu;
    pthread_cond_t owner_probe_cv;
    bool owner_probing;
    OwnerCacheEntry *owner_cache;
    size_t owner_cache_count;

    /* Sessions, IPC queue, AppServer event queue, pending requests (guarded by session_mu) */
    pthread_mutex_t session_mu;
    pthread_cond_t session_cv;
    CodexSession *sessions;
    IpcFrameQueueItem *ipc_q_head;
    IpcFrameQueueItem *ipc_q_tail;
    size_t ipc_q_count;
    bool ipc_reset_pending;

    AppSrvEventItem *as_q_head;
    AppSrvEventItem *as_q_tail;
    size_t as_q_count;
    bool as_reset_pending;
    AppServerMode as_reset_mode;
    PendingServerReq *pending_reqs;

    ExecRun *execs;

    /* Background threads & lifecycle */
    bool started;
    atomic_bool stopping;
    atomic_bool list_refresh_requested;
    atomic_size_t running_count;
    pthread_t list_thread;
    bool list_thread_started;
    pthread_t session_thread;
    bool session_thread_started;

    pthread_mutex_t list_wake_mu;
    pthread_cond_t list_wake_cv;

    pthread_mutex_t jobs_mu;
    pthread_cond_t jobs_cv;
    int active_jobs;
};

static bool cx_is_stopping(const CodexEngine *cx) {
    if (!cx) {
        return true;
    }
    if (atomic_load(&cx->stopping)) {
        return true;
    }
    return cx->hub != NULL && hub_stopping(cx->hub);
}

static bool cx_copy_db_path(const CodexEngine *cx, char *out, size_t cap) {
    if (!cx || !out || cap == 0) {
        return false;
    }
    CodexEngine *mut_cx = (CodexEngine *)cx;
    pthread_mutex_lock(&mut_cx->mu);
    snprintf(out, cap, "%s", mut_cx->db_path);
    pthread_mutex_unlock(&mut_cx->mu);
    return out[0] != '\0';
}

/* ============================================================================
 * Memory cleanup helpers
 * ============================================================================ */

static void thread_info_free(ThreadInfo *t) {
    if (!t) {
        return;
    }
    free(t->provider);
    free(t->id);
    free(t->title);
    free(t->preview);
    free(t->cwd);
    free(t->source);
    free(t->kind);
    free(t->rollout);
    free(t->parent_id);
    free(t->agent_path);
    free(t->agent_name);
    free(t->agent_id);
    free(t->agent_tool_id);
    free(t->agent_state);
    free(t->activity);
    free(t->last_msg);
    free(t->last_err);
    free(t->branch);
    free(t->display_title);
    free(t->project_id);
    string_list_free(t->group_ids, t->group_id_count);
    free(t->relation);
    free(t->origin);
    free(t->model);
    free(t->effort);
    free(t->approval);
    free(t->sandbox);
    memset(t, 0, sizeof(*t));
}

static void thread_info_copy(ThreadInfo *dst, const ThreadInfo *src) {
    memset(dst, 0, sizeof(*dst));
    dst->provider = cx_dup(src->provider);
    dst->id = cx_dup(src->id);
    dst->title = cx_dup(src->title);
    dst->preview = cx_dup(src->preview);
    dst->cwd = cx_dup(src->cwd);
    dst->source = cx_dup(src->source);
    dst->kind = cx_dup(src->kind);
    dst->recency = src->recency;
    dst->rollout = cx_dup(src->rollout);
    dst->active = src->active;
    dst->live = src->live;
    dst->running = src->running;
    dst->attention = src->attention;
    dst->subagent = src->subagent;
    dst->parent_id = cx_dup(src->parent_id);
    dst->agent_path = cx_dup(src->agent_path);
    dst->agent_name = cx_dup(src->agent_name);
    dst->agent_id = cx_dup(src->agent_id);
    dst->agent_tool_id = cx_dup(src->agent_tool_id);
    dst->agent_state = cx_dup(src->agent_state);
    dst->activity = cx_dup(src->activity);
    dst->pinned = src->pinned;
    dst->exec_mode = src->exec_mode;
    dst->last_msg = cx_dup(src->last_msg);
    dst->last_err = cx_dup(src->last_err);
    dst->turn_at = src->turn_at;
    dst->branch = cx_dup(src->branch);
    dst->display_title = cx_dup(src->display_title);
    dst->project_id = cx_dup(src->project_id);
    if (src->group_id_count > 0 && src->group_ids) {
        dst->group_ids = (char **)calloc(src->group_id_count, sizeof(char *));
        if (dst->group_ids) {
            for (size_t i = 0; i < src->group_id_count; i++) {
                dst->group_ids[i] = cx_dup(src->group_ids[i]);
            }
            dst->group_id_count = src->group_id_count;
        }
    }
    dst->relation = cx_dup(src->relation);
    dst->origin = cx_dup(src->origin);
    dst->subagent_count = src->subagent_count;
    dst->model = cx_dup(src->model);
    dst->effort = cx_dup(src->effort);
    dst->approval = cx_dup(src->approval);
    dst->sandbox = cx_dup(src->sandbox);
}

static void thread_list_free(ThreadInfo *arr, size_t count) {
    if (!arr) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        thread_info_free(&arr[i]);
    }
    free(arr);
}

static void org_snapshot_free(OrgSnapshot *s) {
    if (!s) {
        return;
    }
    for (size_t i = 0; i < s->group_count; i++) {
        free(s->groups[i].id);
        free(s->groups[i].name);
        free(s->groups[i].kind);
        string_list_free(s->groups[i].roots, s->groups[i].root_count);
    }
    free(s->groups);
    for (size_t i = 0; i < s->placement_count; i++) {
        free(s->placements[i].thread_id);
        free(s->placements[i].display_title);
        free(s->placements[i].project_id);
        string_list_free(s->placements[i].group_ids, s->placements[i].group_id_count);
        free(s->placements[i].parent_id);
        free(s->placements[i].relation);
    }
    free(s->placements);
    memset(s, 0, sizeof(*s));
}

static void org_snapshot_clone(OrgSnapshot *dst, const OrgSnapshot *src) {
    memset(dst, 0, sizeof(*dst));
    if (src->group_count > 0 && src->groups) {
        dst->groups = (OrgGroup *)calloc(src->group_count, sizeof(OrgGroup));
        if (dst->groups) {
            dst->group_count = src->group_count;
            for (size_t i = 0; i < src->group_count; i++) {
                dst->groups[i].id = cx_dup(src->groups[i].id);
                dst->groups[i].name = cx_dup(src->groups[i].name);
                dst->groups[i].kind = cx_dup(src->groups[i].kind);
                dst->groups[i].order = src->groups[i].order;
                if (src->groups[i].root_count > 0 && src->groups[i].roots) {
                    dst->groups[i].roots = (char **)calloc(src->groups[i].root_count, sizeof(char *));
                    if (dst->groups[i].roots) {
                        for (size_t j = 0; j < src->groups[i].root_count; j++) {
                            dst->groups[i].roots[j] = cx_dup(src->groups[i].roots[j]);
                        }
                        dst->groups[i].root_count = src->groups[i].root_count;
                    }
                }
            }
        }
    }
    if (src->placement_count > 0 && src->placements) {
        dst->placements = (OrgPlacement *)calloc(src->placement_count, sizeof(OrgPlacement));
        if (dst->placements) {
            dst->placement_count = src->placement_count;
            for (size_t i = 0; i < src->placement_count; i++) {
                dst->placements[i].thread_id = cx_dup(src->placements[i].thread_id);
                dst->placements[i].display_title = cx_dup(src->placements[i].display_title);
                dst->placements[i].project_id = cx_dup(src->placements[i].project_id);
                if (src->placements[i].group_id_count > 0 && src->placements[i].group_ids) {
                    dst->placements[i].group_ids = (char **)calloc(src->placements[i].group_id_count, sizeof(char *));
                    if (dst->placements[i].group_ids) {
                        for (size_t j = 0; j < src->placements[i].group_id_count; j++) {
                            dst->placements[i].group_ids[j] = cx_dup(src->placements[i].group_ids[j]);
                        }
                        dst->placements[i].group_id_count = src->placements[i].group_id_count;
                    }
                }
                dst->placements[i].parent_id = cx_dup(src->placements[i].parent_id);
                dst->placements[i].relation = cx_dup(src->placements[i].relation);
                dst->placements[i].position = src->placements[i].position;
                dst->placements[i].archived = src->placements[i].archived;
            }
        }
    }
}

/* ============================================================================
 * Tracked jobs & UAF-safe client push registry
 * ============================================================================ */

static void cx_job_enter(CodexEngine *cx) {
    pthread_mutex_lock(&cx->jobs_mu);
    cx->active_jobs++;
    pthread_mutex_unlock(&cx->jobs_mu);
}

static void cx_job_leave(CodexEngine *cx) {
    pthread_mutex_lock(&cx->jobs_mu);
    cx->active_jobs--;
    if (cx->active_jobs == 0) {
        pthread_cond_broadcast(&cx->jobs_cv);
    }
    pthread_mutex_unlock(&cx->jobs_mu);
}

static void cx_register_client(CodexEngine *cx, Client *client) {
    if (!cx || !client) {
        return;
    }
    pthread_mutex_lock(&cx->client_mu);
    for (size_t i = 0; i < cx->client_count; i++) {
        if (cx->clients[i].client == client) {
            cx->clients[i].closed = false;
            pthread_mutex_unlock(&cx->client_mu);
            return;
        }
    }
    if (cx->client_count == cx->client_cap) {
        size_t ncap = cx->client_cap ? cx->client_cap * 2 : 16;
        ClientSlot *grown = (ClientSlot *)realloc(cx->clients, ncap * sizeof(ClientSlot));
        if (!grown) {
            pthread_mutex_unlock(&cx->client_mu);
            return;
        }
        cx->clients = grown;
        cx->client_cap = ncap;
    }
    ClientSlot *s = &cx->clients[cx->client_count++];
    s->client = client;
    s->closed = false;
    s->in_flight = 0;
    pthread_mutex_unlock(&cx->client_mu);
}

static void cx_push_client(CodexEngine *cx, Client *client, const char *json, size_t len) {
    if (!cx || !client || !json || len == 0) {
        return;
    }
    pthread_mutex_lock(&cx->client_mu);
    ssize_t idx = -1;
    for (size_t i = 0; i < cx->client_count; i++) {
        if (cx->clients[i].client == client) {
            idx = (ssize_t)i;
            break;
        }
    }
    if (idx < 0 || cx->clients[idx].closed) {
        pthread_mutex_unlock(&cx->client_mu);
        return;
    }
    cx->clients[idx].in_flight++;
    pthread_mutex_unlock(&cx->client_mu);

    (void)client_push(client, json, len);

    pthread_mutex_lock(&cx->client_mu);
    for (size_t i = 0; i < cx->client_count; i++) {
        if (cx->clients[i].client == client) {
            cx->clients[i].in_flight--;
            if (cx->clients[i].in_flight == 0 && cx->clients[i].closed) {
                pthread_cond_broadcast(&cx->client_cv);
            }
            break;
        }
    }
    pthread_mutex_unlock(&cx->client_mu);
}

static void cx_send_ack_extra(CodexEngine *cx,
                              Client *client,
                              const char *op,
                              const char *id,
                              const char *nonce,
                              bool ok,
                              const char *err_msg,
                              const char *extra_key,
                              yyjson_mut_val *extra_val,
                              yyjson_mut_doc *extra_owner_doc) {
    yyjson_mut_doc *doc = extra_owner_doc ? extra_owner_doc : yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "ack");
    yyjson_mut_obj_add_strcpy(doc, root, "op", op ? op : "");
    yyjson_mut_obj_add_strcpy(doc, root, "id", id ? id : "");
    yyjson_mut_obj_add_strcpy(doc, root, "nonce", nonce ? nonce : "");
    yyjson_mut_obj_add_bool(doc, root, "ok", ok);
    if (!ok && err_msg && err_msg[0] != '\0') {
        char *clean = utf8_sanitize(err_msg, strlen(err_msg), NULL);
        yyjson_mut_obj_add_strcpy(doc, root, "msg", clean ? clean : err_msg);
        free(clean);
    }
    if (extra_key && extra_val) {
        yyjson_mut_obj_add_val(doc, root, extra_key, extra_val);
    }
    size_t len = 0;
    char *json = yyjson_mut_to_str(doc, &len);
    if (!extra_owner_doc) {
        yyjson_mut_doc_free(doc);
    }
    if (json) {
        cx_push_client(cx, client, json, len);
        free(json);
    }
}

static void cx_send_ack(CodexEngine *cx,
                        Client *client,
                        const char *op,
                        const char *id,
                        const char *nonce,
                        bool ok,
                        const char *err_msg) {
    cx_send_ack_extra(cx, client, op, id, nonce, ok, err_msg, NULL, NULL, NULL);
}

static void cx_send_owner_busy_ack(CodexEngine *cx,
                                   Client *client,
                                   const char *op,
                                   const char *id,
                                   const char *nonce,
                                   const CodexLockInfo *lock_info) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "ack");
    yyjson_mut_obj_add_strcpy(doc, root, "op", op ? op : "");
    yyjson_mut_obj_add_strcpy(doc, root, "id", id ? id : "");
    yyjson_mut_obj_add_strcpy(doc, root, "nonce", nonce ? nonce : "");
    yyjson_mut_obj_add_bool(doc, root, "ok", false);
    yyjson_mut_obj_add_str(doc, root, "code", "owner_busy");
    yyjson_mut_obj_add_bool(doc, root, "needsTakeover", true);
    if (lock_info && lock_info->owner_pid > 0) {
        yyjson_mut_obj_add_sint(doc, root, "ownerPid", (int64_t)lock_info->owner_pid);
    }
    const char *app = (lock_info && lock_info->owner_app[0] != '\0') ? lock_info->owner_app : "Codex";
    yyjson_mut_obj_add_strcpy(doc, root, "ownerApp", app);
    yyjson_mut_obj_add_str(doc, root, "recommendedAction", "enable_shared_daemon");

    char msg[320];
    if (lock_info && lock_info->owner_pid > 0) {
        snprintf(msg, sizeof(msg),
                 "This chat is open in %s (PID %lld). Start the shared Codex daemon for live multi-client sync or close it there first.",
                 app, (long long)lock_info->owner_pid);
    } else {
        snprintf(msg, sizeof(msg),
                 "This chat is locked by another %s process. Start the shared Codex daemon for live multi-client sync or close it there first.",
                 app);
    }
    yyjson_mut_obj_add_strcpy(doc, root, "msg", msg);

    size_t len = 0;
    char *json = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (json) {
        cx_push_client(cx, client, json, len);
        free(json);
    }
}

/* ============================================================================
 * Safe subprocess runner via posix_spawn (direct exec, no shell)
 * ============================================================================ */

static char **build_codex_env(const char *home_dir, size_t *out_count) {
    size_t count = 0;
    while (environ && environ[count]) {
        count++;
    }
    char **envp = (char **)calloc(count + 2, sizeof(char *));
    if (!envp) {
        *out_count = 0;
        return NULL;
    }
    bool found_path = false;
    size_t out_i = 0;
    for (size_t i = 0; i < count; i++) {
        if (strncmp(environ[i], "PATH=", 5) == 0) {
            found_path = true;
            StrBuf b;
            strbuf_init(&b);
            strbuf_append_str(&b, environ[i]);
            strbuf_append(&b, ":", 1);
            strbuf_append_str(&b, home_dir);
            strbuf_append_str(&b, "/.local/bin:/opt/homebrew/bin:/usr/local/bin");
            envp[out_i++] = b.data;
        } else {
            envp[out_i++] = cx_dup(environ[i]);
        }
    }
    if (!found_path) {
        StrBuf b;
        strbuf_init(&b);
        strbuf_append_str(&b, "PATH=/usr/bin:/bin:/usr/sbin:/sbin:");
        strbuf_append_str(&b, home_dir);
        strbuf_append_str(&b, "/.local/bin:/opt/homebrew/bin:/usr/local/bin");
        envp[out_i++] = b.data;
    }
    envp[out_i] = NULL;
    *out_count = out_i;
    return envp;
}

static void free_envp(char **envp, size_t count) {
    if (!envp) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free(envp[i]);
    }
    free(envp);
}

static bool is_exec_file(const char *path) {
    struct stat st;
    return path && path[0] != '\0' && stat(path, &st) == 0 &&
           S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

static bool find_codex_bin(const char *home_dir, char *out, size_t cap) {
    static const char *const fixed[] = {
        "/Applications/ChatGPT.app/Contents/Resources/codex-cli/bin/codex",
        "/Applications/Codex.app/Contents/Resources/codex-cli/bin/codex",
        "/opt/homebrew/bin/codex",
        "/usr/local/bin/codex",
    };
    for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
        if (is_exec_file(fixed[i])) {
            snprintf(out, cap, "%s", fixed[i]);
            return true;
        }
    }
    char local_bin[768];
#ifdef _WIN32
    static const char *const kWinNames[] = {"codex.exe", "codex.cmd", "codex.bat"};
    const char *appdata = getenv("APPDATA");
    if (appdata && appdata[0] != '\0') {
        for (size_t ni = 0; ni < sizeof(kWinNames) / sizeof(kWinNames[0]); ni++) {
            snprintf(local_bin, sizeof(local_bin), "%s\\npm\\%s", appdata, kWinNames[ni]);
            if (is_exec_file(local_bin)) {
                snprintf(out, cap, "%s", local_bin);
                return true;
            }
        }
    }
    if (home_dir && home_dir[0] != '\0') {
        for (size_t ni = 0; ni < sizeof(kWinNames) / sizeof(kWinNames[0]); ni++) {
            snprintf(local_bin, sizeof(local_bin), "%s\\AppData\\Roaming\\npm\\%s", home_dir, kWinNames[ni]);
            if (is_exec_file(local_bin)) {
                snprintf(out, cap, "%s", local_bin);
                return true;
            }
            snprintf(local_bin, sizeof(local_bin), "%s\\.local\\bin\\%s", home_dir, kWinNames[ni]);
            if (is_exec_file(local_bin)) {
                snprintf(out, cap, "%s", local_bin);
                return true;
            }
        }
    }
    const char *path_env = getenv("PATH");
    if (path_env) {
        const char *p = path_env;
        while (*p != '\0') {
            const char *sep = strchr(p, ';');
            size_t dlen = sep ? (size_t)(sep - p) : strlen(p);
            while (dlen > 0 && (p[dlen - 1] == '\\' || p[dlen - 1] == '/')) {
                dlen--;
            }
            if (dlen > 0 && dlen + 16 < sizeof(local_bin)) {
                for (size_t ni = 0; ni < sizeof(kWinNames) / sizeof(kWinNames[0]); ni++) {
                    snprintf(local_bin, sizeof(local_bin), "%.*s\\%s", (int)dlen, p, kWinNames[ni]);
                    if (is_exec_file(local_bin)) {
                        snprintf(out, cap, "%s", local_bin);
                        return true;
                    }
                }
            }
            if (!sep) {
                break;
            }
            p = sep + 1;
        }
    }
#else
    snprintf(local_bin, sizeof(local_bin), "%s/.local/bin/codex", home_dir);
    if (is_exec_file(local_bin)) {
        snprintf(out, cap, "%s", local_bin);
        return true;
    }
    const char *path_env = getenv("PATH");
    if (path_env) {
        const char *p = path_env;
        while (*p != '\0') {
            const char *colon = strchr(p, ':');
            size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
            if (dlen > 0 && dlen + 8 < sizeof(local_bin)) {
                memcpy(local_bin, p, dlen);
                snprintf(local_bin + dlen, sizeof(local_bin) - dlen, "/codex");
                if (is_exec_file(local_bin)) {
                    snprintf(out, cap, "%s", local_bin);
                    return true;
                }
            }
            if (!colon) {
                break;
            }
            p = colon + 1;
        }
    }
#endif
    return false;
}

static int spawn_capture_output(const char *exe,
                                char *const argv[],
                                char *const envp[],
                                int timeout_ms,
                                bool merge_stderr,
                                size_t max_bytes,
                                StrBuf *out_buf) {
    strbuf_init(out_buf);
    int out_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) {
        return -1;
    }
    (void)set_fd_cloexec(out_pipe[0]);
    (void)set_fd_cloexec(out_pipe[1]);
    (void)set_fd_nonblock(out_pipe[0]);

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }
    (void)posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    (void)posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
    if (merge_stderr) {
        (void)posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDERR_FILENO);
    } else {
        (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    (void)posix_spawn_file_actions_addclose(&actions, out_pipe[0]);
    (void)posix_spawn_file_actions_addclose(&actions, out_pipe[1]);

    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }
    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    (void)posix_spawnattr_setflags(&attr, flags);
    (void)posix_spawnattr_setpgroup(&attr, 0);

    pid_t pid = 0;
    int rc = posix_spawn(&pid, exe, &actions, &attr, argv, envp ? envp : environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    close(out_pipe[1]);
    if (rc != 0) {
        close(out_pipe[0]);
        return -1;
    }

    uint64_t deadline = monotonic_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 5000);
    bool timed_out = false;
    bool eof = false;
    char tmp[8192];

    while (!eof) {
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            timed_out = true;
            break;
        }
        int rem = (int)(deadline - now);
        if (rem > 250) {
            rem = 250;
        }
        struct pollfd pfd;
        pfd.fd = out_pipe[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int prc = poll(&pfd, 1, rem);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (prc == 0) {
            continue;
        }
        ssize_t n = read(out_pipe[0], tmp, sizeof(tmp));
        if (n > 0) {
            if (out_buf->len < max_bytes) {
                size_t keep = (size_t)n;
                if (out_buf->len + keep > max_bytes) {
                    keep = max_bytes - out_buf->len;
                }
                (void)strbuf_append(out_buf, tmp, keep);
            }
        } else if (n == 0) {
            eof = true;
        } else if (errno != EAGAIN && errno != EINTR) {
            break;
        }
    }
    close(out_pipe[0]);

    int status = 0;
    if (timed_out) {
        (void)kill(-pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
        return -2;
    }
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (monotonic_ms() >= deadline) {
            (void)kill(-pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            return -2;
        }
        struct timespec ts = {0, 20000000L};
        (void)nanosleep(&ts, NULL);
    }
}

static bool open_desktop_thread(const char *thread_id) {
#ifdef _WIN32
    (void)thread_id;
    return false;
#else
    if (!thread_id || thread_id[0] == '\0') {
        return false;
    }
    char url[256];
    snprintf(url, sizeof(url), "codex://threads/%s", thread_id);
    char *argv[] = {(char *)"/usr/bin/open", (char *)"-g", url, NULL};
    StrBuf out;
    int rc = spawn_capture_output("/usr/bin/open", argv, NULL, 5000, true, 4096, &out);
    strbuf_free(&out);
    return rc == 0;
#endif
}

/* ============================================================================
 * SQLite read-only database helper (libsqlite3 direct, zero CLI spawn)
 * ============================================================================ */

static sqlite3 *open_codex_db_ro(const char *db_path) {
    if (!db_path || db_path[0] == '\0') {
        return NULL;
    }
    StrBuf uri;
    strbuf_init(&uri);
    strbuf_append_str(&uri, "file:");
    for (const char *p = db_path; *p != '\0'; p++) {
        if (*p == '?') {
            strbuf_append_str(&uri, "%3F");
        } else if (*p == '#') {
            strbuf_append_str(&uri, "%23");
        } else if (*p == '%') {
            strbuf_append_str(&uri, "%25");
#ifdef _WIN32
        } else if (*p == '\\') {
            strbuf_append(&uri, "/", 1);
#endif
        } else {
            strbuf_append(&uri, p, 1);
        }
    }
    size_t base_len = uri.len;

    sqlite3 *db = NULL;
    for (int attempt = 0; attempt < 3; attempt++) {
        uri.len = base_len;
        if (uri.data) {
            uri.data[base_len] = '\0';
        }
        strbuf_append_str(&uri, (attempt == 2) ? "?immutable=1" : "?mode=ro");
        int rc = sqlite3_open_v2(uri.data, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, NULL);
        if (rc == SQLITE_OK && db) {
            (void)sqlite3_busy_timeout(db, 500);
            strbuf_free(&uri);
            return db;
        }
        if (db) {
            sqlite3_close(db);
            db = NULL;
        }
        struct timespec ts = {0, 30000000L};
        (void)nanosleep(&ts, NULL);
    }
    strbuf_free(&uri);
    return NULL;
}

static bool find_state_db_path(const char *codex_home, char *out, size_t cap) {
    out[0] = '\0';
#ifdef _WIN32
    if (!codex_home || codex_home[0] == '\0') {
        return false;
    }
    DIR *d = opendir(codex_home);
    if (!d) {
        return false;
    }
    char best[PATH_MAX];
    best[0] = '\0';
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        size_t nlen = strlen(name);
        if (nlen <= 13u || strncmp(name, "state_", 6u) != 0) {
            continue;
        }
        if (strcmp(name + nlen - 7u, ".sqlite") != 0) {
            continue;
        }
        char cand[PATH_MAX];
        if (snprintf(cand, sizeof(cand), "%s/%s", codex_home, name) >= (int)sizeof(cand)) {
            continue;
        }
        if (best[0] == '\0' || strcmp(cand, best) > 0) {
            snprintf(best, sizeof(best), "%s", cand);
        }
    }
    closedir(d);
    if (best[0] == '\0') {
        return false;
    }
    snprintf(out, cap, "%s", best);
    return true;
#else
    char pattern[768];
    snprintf(pattern, sizeof(pattern), "%s/state_*.sqlite", codex_home);
    glob_t g;
    memset(&g, 0, sizeof(g));
    if (glob(pattern, 0, NULL, &g) != 0 || g.gl_pathc == 0) {
        globfree(&g);
        return false;
    }
    const char *best = g.gl_pathv[0];
    for (size_t i = 1; i < g.gl_pathc; i++) {
        if (strcmp(g.gl_pathv[i], best) > 0) {
            best = g.gl_pathv[i];
        }
    }
    snprintf(out, cap, "%s", best);
    globfree(&g);
    return true;
#endif
}

static const char *col_str(sqlite3_stmt *stmt, int col) {
    const unsigned char *txt = sqlite3_column_text(stmt, col);
    return txt ? (const char *)txt : "";
}

static char *db_sandbox_map(const char *raw) {
    if (!raw || raw[0] == '\0') {
        return cx_dup("");
    }
    yyjson_doc *doc = yyjson_read(raw, strlen(raw), 0);
    if (!doc) {
        return cx_dup("");
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *t = jstr(root, "type");
    char *out = NULL;
    if (strcmp(t, "disabled") == 0 ||
        strcmp(t, "danger-full-access") == 0 ||
        strcmp(t, "dangerFullAccess") == 0) {
        out = cx_dup("dangerFullAccess");
    } else if (strcmp(t, "managed") == 0) {
        bool writable = false;
        yyjson_val *fs = root ? yyjson_obj_get(root, "file_system") : NULL;
        yyjson_val *entries = (fs && yyjson_is_obj(fs)) ? yyjson_obj_get(fs, "entries") : NULL;
        if (entries && yyjson_is_arr(entries)) {
            size_t i = 0;
            size_t max = 0;
            yyjson_val *e = NULL;
            yyjson_arr_foreach(entries, i, max, e) {
                const char *acc = jstr(e, "access");
                if (strcmp(acc, "write") == 0 ||
                    strcmp(acc, "read-write") == 0 ||
                    strcmp(acc, "readWrite") == 0) {
                    writable = true;
                    break;
                }
            }
        }
        out = cx_dup(writable ? "workspaceWrite" : "readOnly");
    } else {
        out = cx_dup(t);
    }
    yyjson_doc_free(doc);
    return out;
}

/* ============================================================================
 * Rollout owner probe (native macOS proc_pidinfo first, lsof fallback)
 * ============================================================================ */

static void owner_probe_paths(CodexEngine *cx,
                              const char *const *paths,
                              const struct stat *stats,
                              size_t count) {
    if (count == 0) {
        return;
    }
    pthread_mutex_lock(&cx->owner_mu);
    while (cx->owner_probing) {
        pthread_cond_wait(&cx->owner_probe_cv, &cx->owner_mu);
    }
    cx->owner_probing = true;

    size_t need_count = 0;
    const char **need_paths = (const char **)calloc(count, sizeof(char *));
    struct stat *need_stats = (struct stat *)calloc(count, sizeof(struct stat));
    if (!need_paths || !need_stats) {
        free(need_paths);
        free(need_stats);
        cx->owner_probing = false;
        pthread_cond_broadcast(&cx->owner_probe_cv);
        pthread_mutex_unlock(&cx->owner_mu);
        return;
    }

    uint64_t now = monotonic_ms();
    for (size_t i = 0; i < count; i++) {
        bool fresh = false;
        for (size_t j = 0; j < cx->owner_cache_count; j++) {
            OwnerCacheEntry *e = &cx->owner_cache[j];
            if (strcmp(e->path, paths[i]) == 0 &&
                same_stat_exact(&e->st, &stats[i]) &&
                (now - e->checked_ms) <= OWNER_CACHE_TTL_MS) {
                fresh = true;
                break;
            }
        }
        if (!fresh) {
            need_paths[need_count] = paths[i];
            need_stats[need_count] = stats[i];
            need_count++;
        }
    }

    if (need_count == 0) {
        free(need_paths);
        free(need_stats);
        cx->owner_probing = false;
        pthread_cond_broadcast(&cx->owner_probe_cv);
        pthread_mutex_unlock(&cx->owner_mu);
        return;
    }
    pthread_mutex_unlock(&cx->owner_mu);

    bool *alive = (bool *)calloc(need_count, sizeof(bool));
    if (!alive) {
        free(need_paths);
        free(need_stats);
        pthread_mutex_lock(&cx->owner_mu);
        cx->owner_probing = false;
        pthread_cond_broadcast(&cx->owner_probe_cv);
        pthread_mutex_unlock(&cx->owner_mu);
        return;
    }

    /* Try native macOS kernel proc_pidinfo first (zero subprocess spawn) */
    bool probe_known = codex_probe_open_writers(need_paths, need_stats, need_count, alive);

#ifndef _WIN32
    if (!probe_known) {
        char **canon = (char **)calloc(need_count, sizeof(char *));
        char **argv = (char **)calloc(need_count + 6, sizeof(char *));
        if (canon && argv) {
            size_t argc = 0;
            argv[argc++] = (char *)"/usr/sbin/lsof";
            argv[argc++] = (char *)"-nP";
            argv[argc++] = (char *)"-w";
            argv[argc++] = (char *)"-F0fain";
            argv[argc++] = (char *)"--";
            for (size_t i = 0; i < need_count; i++) {
                char rp[PATH_MAX];
                canon[i] = cx_dup(realpath(need_paths[i], rp) != NULL ? rp : need_paths[i]);
                argv[argc++] = canon[i];
            }
            argv[argc] = NULL;

            StrBuf out;
            int rc = spawn_capture_output("/usr/sbin/lsof", argv, NULL, 2000, false,
                                          4u * 1024u * 1024u, &out);
            probe_known = (rc == 0 || rc == 1);
            if (probe_known && out.data && out.len > 0) {
                char access_ch = 0;
                uint64_t inode_val = 0;
                size_t pos = 0;
                while (pos < out.len) {
                    size_t end = pos;
                    while (end < out.len && out.data[end] != '\0') {
                        end++;
                    }
                    const char *field = out.data + pos;
                    size_t flen = end - pos;
                    if (flen > 0 && field[0] == '\n') {
                        field++;
                        flen--;
                    }
                    if (flen >= 2) {
                        if (field[0] == 'f') {
                            access_ch = 0;
                            inode_val = 0;
                        } else if (field[0] == 'a') {
                            access_ch = field[1];
                        } else if (field[0] == 'i') {
                            char tmp[32];
                            size_t clen = (flen - 1 < sizeof(tmp) - 1) ? flen - 1 : sizeof(tmp) - 1;
                            memcpy(tmp, field + 1, clen);
                            tmp[clen] = '\0';
                            inode_val = (uint64_t)strtoull(tmp, NULL, 10);
                        } else if (field[0] == 'n' && (access_ch == 'w' || access_ch == 'u')) {
                            const char *name = field + 1;
                            size_t nlen = flen - 1;
                            for (size_t i = 0; i < need_count; i++) {
                                if (canon[i] && strlen(canon[i]) == nlen &&
                                    memcmp(canon[i], name, nlen) == 0 &&
                                    (uint64_t)need_stats[i].st_ino == inode_val) {
                                    alive[i] = true;
                                }
                            }
                        }
                    }
                    pos = end + 1;
                }
            }
            strbuf_free(&out);
        }
        string_list_free(canon, need_count);
        free(argv);
    }
#endif

    uint64_t checked = monotonic_ms();
    pthread_mutex_lock(&cx->owner_mu);
    for (size_t i = 0; i < need_count; i++) {
        struct stat after;
        if (stat(need_paths[i], &after) != 0 || !same_stat_exact(&need_stats[i], &after)) {
            continue;
        }
        OwnerCacheEntry *slot = NULL;
        for (size_t j = 0; j < cx->owner_cache_count; j++) {
            if (strcmp(cx->owner_cache[j].path, need_paths[i]) == 0) {
                slot = &cx->owner_cache[j];
                break;
            }
        }
        if (!slot) {
            if (cx->owner_cache_count >= OWNER_CACHE_CAP) {
                size_t oldest = 0;
                for (size_t j = 1; j < cx->owner_cache_count; j++) {
                    if (cx->owner_cache[j].checked_ms < cx->owner_cache[oldest].checked_ms) {
                        oldest = j;
                    }
                }
                slot = &cx->owner_cache[oldest];
                free(slot->path);
                memset(slot, 0, sizeof(*slot));
                slot->path = cx_dup(need_paths[i]);
            } else {
                OwnerCacheEntry *grown = (OwnerCacheEntry *)realloc(
                    cx->owner_cache, (cx->owner_cache_count + 1) * sizeof(OwnerCacheEntry));
                if (grown) {
                    cx->owner_cache = grown;
                    slot = &cx->owner_cache[cx->owner_cache_count++];
                    memset(slot, 0, sizeof(*slot));
                    slot->path = cx_dup(need_paths[i]);
                }
            }
        }
        if (slot && slot->path) {
            bool same_st = slot->known && same_stat_exact(&slot->st, &need_stats[i]);
            bool keep_old = !probe_known && same_st;
            slot->st = need_stats[i];
            slot->checked_ms = checked;
            if (!keep_old) {
                slot->known = probe_known;
                if (!probe_known) {
                    slot->alive = true;
                    slot->miss_count = 0u;
                } else if (alive[i]) {
                    slot->alive = true;
                    slot->miss_count = 0u;
                } else {
                    uint32_t misses = same_st ? (slot->miss_count + 1u) : 1u;
                    slot->miss_count = misses;
                    slot->alive = (misses < OWNER_MISS_CONFIRM_COUNT);
                }
            }
        }
    }
    cx->owner_probing = false;
    pthread_cond_broadcast(&cx->owner_probe_cv);
    pthread_mutex_unlock(&cx->owner_mu);

    free(alive);
    free(need_paths);
    free(need_stats);
}

static bool owner_cache_is_running(CodexEngine *cx, const char *path, const struct stat *st) {
    if (!cx || !path || !st) {
        return false;
    }
    int64_t now_s = unix_time_s();
    if (now_s - STAT_MTIME_SEC(*st) <= 60) {
        return true;
    }
    pthread_mutex_lock(&cx->owner_mu);
    bool running = true;
    for (size_t i = 0; i < cx->owner_cache_count; i++) {
        OwnerCacheEntry *e = &cx->owner_cache[i];
        if (strcmp(e->path, path) == 0 && same_stat_exact(&e->st, st)) {
            if (e->known) {
                running = e->alive;
            }
            break;
        }
    }
    pthread_mutex_unlock(&cx->owner_mu);
    return running;
}

static void confirm_thread_activity(CodexEngine *cx, ThreadInfo *threads, size_t count) {
    const char **paths = NULL;
    struct stat *stats = NULL;
    size_t *indices = NULL;
    size_t pcount = 0;
    int64_t now_s = unix_time_s();

    for (size_t i = 0; i < count; i++) {
        ThreadInfo *t = &threads[i];
        if (!t->running || !t->rollout || t->rollout[0] == '\0') {
            continue;
        }
        struct stat st;
        if (stat(t->rollout, &st) != 0) {
            t->running = false;
            t->active = false;
            continue;
        }
        if (now_s - STAT_MTIME_SEC(st) > 60) {
            const char **gp = (const char **)realloc(paths, (pcount + 1) * sizeof(char *));
            struct stat *gs = (struct stat *)realloc(stats, (pcount + 1) * sizeof(struct stat));
            size_t *gi = (size_t *)realloc(indices, (pcount + 1) * sizeof(size_t));
            if (gp && gs && gi) {
                paths = gp;
                stats = gs;
                indices = gi;
                paths[pcount] = t->rollout;
                stats[pcount] = st;
                indices[pcount] = i;
                pcount++;
            } else {
                free(gp ? gp : paths);
                free(gs ? gs : stats);
                free(gi ? gi : indices);
                return;
            }
        }
    }

    if (pcount > 0) {
        owner_probe_paths(cx, paths, stats, pcount);
        for (size_t i = 0; i < pcount; i++) {
            ThreadInfo *t = &threads[indices[i]];
            if (t->running && !owner_cache_is_running(cx, paths[i], &stats[i])) {
                t->running = false;
                t->active = false;
                free(t->last_err);
                t->last_err = cx_dup("Process exited");
            }
        }
    }

    free(paths);
    free(stats);
    free(indices);
}

static bool live_rollout_running(CodexEngine *cx, const char *path, bool started) {
    if (!started || !path || path[0] == '\0') {
        return false;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    return owner_cache_is_running(cx, path, &st);
}

/* ============================================================================
 * Thread queries & subagent classification (threads.go + agents.go parity)
 * ============================================================================ */

static const char *k_thread_select_sql =
    "SELECT id, "
    "coalesce(nullif(name,''), nullif(title,''), substr(first_user_message,1,80)) AS title, "
    "substr(preview,1,160) AS preview, cwd, source, coalesce(thread_source,'') AS kind, "
    "recency_at_ms AS recency, rollout_path AS rollout, is_pinned AS pinned, "
    "coalesce(git_branch,'') AS branch, coalesce(model,'') AS model, "
    "coalesce(reasoning_effort,'') AS effort, approval_mode AS approval, "
    "sandbox_policy AS sandbox FROM threads";

static bool codex_full_child_raw(bool subagent, const char *source, const char *kind) {
    if (subagent) {
        return false;
    }
    if (source && (strcmp(source, "desktop") == 0 || strcmp(source, "app") == 0 ||
                   strcmp(source, "vscode") == 0 || strcmp(source, "cli") == 0)) {
        return true;
    }
    if (kind && (strcmp(kind, "main") == 0 || strcmp(kind, "user") == 0 ||
                 strcmp(kind, "app") == 0 || strcmp(kind, "cli") == 0)) {
        return true;
    }
    if (source && source[0] == '{') {
        yyjson_doc *doc = yyjson_read(source, strlen(source), 0);
        if (doc) {
            bool is_fork = jstr(yyjson_doc_get_root(doc), "forked_from_id")[0] != '\0';
            yyjson_doc_free(doc);
            return is_fork;
        }
    }
    return false;
}

static const char *codex_origin_for_source(const char *source) {
    if (!source || source[0] == '\0') {
        return "app";
    }
    if (strcasecmp(source, "cli") == 0 ||
        strcasecmp(source, "exec") == 0 ||
        strcasecmp(source, "mcp") == 0) {
        return "cli";
    }
    return "app";
}

static bool codex_full_child(const ThreadInfo *t) {
    return codex_full_child_raw(t->subagent, t->source, t->kind);
}

static bool read_thread_rows(CodexEngine *cx,
                             sqlite3 *db,
                             sqlite3_stmt *stmt,
                             bool skip_activity_confirm,
                             ThreadInfo **out_arr,
                             size_t *out_count) {
    *out_arr = NULL;
    *out_count = 0;
    ThreadInfo *arr = NULL;
    size_t count = 0;
    size_t cap = 0;
    int64_t now_s = unix_time_s();

    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 64;
            ThreadInfo *grown = (ThreadInfo *)realloc(arr, ncap * sizeof(ThreadInfo));
            if (!grown) {
                thread_list_free(arr, count);
                return false;
            }
            arr = grown;
            cap = ncap;
        }
        ThreadInfo *t = &arr[count++];
        memset(t, 0, sizeof(*t));
        t->id = cx_dup(col_str(stmt, 0));
        t->title = cx_dup(col_str(stmt, 1));
        t->preview = cx_dup(col_str(stmt, 2));
        t->cwd = cx_dup(col_str(stmt, 3));
        t->source = cx_dup(col_str(stmt, 4));
        t->origin = cx_dup(codex_origin_for_source(t->source));
        t->kind = cx_dup_nonempty(col_str(stmt, 5));
        t->recency = sqlite3_column_int64(stmt, 6);
        t->rollout = cx_dup(col_str(stmt, 7));
        t->pinned = sqlite3_column_int(stmt, 8) != 0;
        t->branch = cx_dup_nonempty(col_str(stmt, 9));
        t->model = cx_dup_nonempty(col_str(stmt, 10));
        t->effort = cx_dup_nonempty(col_str(stmt, 11));
        t->approval = cx_dup_nonempty(col_str(stmt, 12));
        t->sandbox = db_sandbox_map(col_str(stmt, 13));

        if (t->kind && (strcmp(t->kind, "subagent") == 0 || strcmp(t->kind, "guardian_review") == 0)) {
            t->subagent = true;
        }
        if (t->source && t->source[0] == '{') {
            yyjson_doc *sdoc = yyjson_read(t->source, strlen(t->source), 0);
            if (sdoc) {
                yyjson_val *sroot = yyjson_doc_get_root(sdoc);
                yyjson_val *sub = sroot ? yyjson_obj_get(sroot, "subagent") : NULL;
                yyjson_val *sp = (sub && yyjson_is_obj(sub)) ? yyjson_obj_get(sub, "thread_spawn") : NULL;
                if (sp && yyjson_is_obj(sp)) {
                    t->parent_id = cx_dup_nonempty(jstr(sp, "parent_thread_id"));
                    t->agent_path = cx_dup_nonempty(jstr(sp, "agent_path"));
                    t->agent_name = cx_dup_nonempty(jstr(sp, "agent_nickname"));
                    if (t->parent_id) {
                        t->subagent = true;
                    }
                }
                yyjson_doc_free(sdoc);
            }
        }

        if (t->rollout && t->rollout[0] != '\0') {
            struct stat st;
            if (stat(t->rollout, &st) == 0) {
                RolloutStatus rs;
                if (rollout_tail_status(t->rollout, &st, &rs)) {
                    t->active = rs.running || ((now_s - STAT_MTIME_SEC(st)) < 15 * 60);
                    t->running = rs.running;
                    t->last_msg = rs.last_msg;
                    rs.last_msg = NULL;
                    t->last_err = rs.last_err;
                    rs.last_err = NULL;
                    t->turn_at = rs.turn_at;
                    if (t->subagent) {
                        t->activity = rs.activity;
                        rs.activity = NULL;
                    }
                    rollout_status_free(&rs);
                }
            }
        }
    }
    (void)db;

    if (step_rc != SQLITE_DONE) {
        thread_list_free(arr, count);
        return false;
    }

    if (!skip_activity_confirm && count > 0) {
        confirm_thread_activity(cx, arr, count);
    }
    *out_arr = arr;
    *out_count = count;
    return true;
}

static bool query_codex_threads(CodexEngine *cx,
                                const char *where_order_sql,
                                const char *bind1,
                                const char *bind2,
                                ThreadInfo **out_arr,
                                size_t *out_count) {
    *out_arr = NULL;
    *out_count = 0;
    char db_path[768];
    if (!cx_copy_db_path(cx, db_path, sizeof(db_path))) {
        return true;
    }
    sqlite3 *db = open_codex_db_ro(db_path);
    if (!db) {
        return false;
    }
    StrBuf sql;
    strbuf_init(&sql);
    strbuf_append_str(&sql, k_thread_select_sql);
    strbuf_append(&sql, " ", 1);
    strbuf_append_str(&sql, where_order_sql);

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql.data, -1, &stmt, NULL);
    strbuf_free(&sql);
    if (rc != SQLITE_OK) {
        sqlite3_close(db);
        return false;
    }
    if (bind1) {
        sqlite3_bind_text(stmt, 1, bind1, -1, SQLITE_TRANSIENT);
    }
    if (bind2) {
        sqlite3_bind_text(stmt, 2, bind2, -1, SQLITE_TRANSIENT);
    }
    bool ok = read_thread_rows(cx, db, stmt, false, out_arr, out_count);
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return ok;
}

static yyjson_mut_val *thread_info_to_yyjson(yyjson_mut_doc *doc, const ThreadInfo *t) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (!obj || !t) {
        return obj;
    }
    add_opt_s(doc, obj, "provider", t->provider);
    yyjson_mut_obj_add_strcpy(doc, obj, "id", t->id ? t->id : "");
    yyjson_mut_obj_add_strcpy(doc, obj, "title", t->title ? t->title : "");
    yyjson_mut_obj_add_strcpy(doc, obj, "preview", t->preview ? t->preview : "");
    yyjson_mut_obj_add_strcpy(doc, obj, "cwd", t->cwd ? t->cwd : "");
    yyjson_mut_obj_add_strcpy(doc, obj, "source", t->source ? t->source : "");
    add_opt_s(doc, obj, "kind", t->kind);
    yyjson_mut_obj_add_sint(doc, obj, "recency", t->recency);
    yyjson_mut_obj_add_bool(doc, obj, "active", t->active);
    yyjson_mut_obj_add_bool(doc, obj, "live", t->live);
    yyjson_mut_obj_add_bool(doc, obj, "running", t->running);
    if (t->attention) {
        yyjson_mut_obj_add_bool(doc, obj, "attention", true);
    }
    if (t->subagent) {
        yyjson_mut_obj_add_bool(doc, obj, "subagent", true);
    }
    add_opt_s(doc, obj, "parentId", t->parent_id);
    add_opt_s(doc, obj, "agentPath", t->agent_path);
    add_opt_s(doc, obj, "agentName", t->agent_name);
    add_opt_s(doc, obj, "agentId", t->agent_id);
    add_opt_s(doc, obj, "toolId", t->agent_tool_id);
    add_opt_s(doc, obj, "agentState", t->agent_state);
    add_opt_s(doc, obj, "activity", t->activity);
    if (t->pinned) {
        yyjson_mut_obj_add_bool(doc, obj, "pinned", true);
    }
    if (t->exec_mode) {
        yyjson_mut_obj_add_bool(doc, obj, "exec", true);
    }
    add_opt_s(doc, obj, "lastMsg", t->last_msg);
    add_opt_s(doc, obj, "lastErr", t->last_err);
    if (t->turn_at != 0) {
        yyjson_mut_obj_add_sint(doc, obj, "turnAt", t->turn_at);
    }
    add_opt_s(doc, obj, "branch", t->branch);
    add_opt_s(doc, obj, "displayTitle", t->display_title);
    add_opt_s(doc, obj, "projectId", t->project_id);
    if (t->group_id_count > 0 && t->group_ids) {
        yyjson_mut_val *garr = yyjson_mut_obj_add_arr(doc, obj, "groupIds");
        for (size_t i = 0; i < t->group_id_count; i++) {
            if (t->group_ids[i]) {
                yyjson_mut_arr_add_strcpy(doc, garr, t->group_ids[i]);
            }
        }
    }
    add_opt_s(doc, obj, "relation", t->relation);
    add_opt_s(doc, obj, "model", t->model);
    yyjson_mut_obj_add_strcpy(doc, obj, "origin",
                              (t->origin && t->origin[0] != '\0')
                                  ? t->origin
                                  : codex_origin_for_source(t->source));
    yyjson_mut_obj_add_int(doc, obj, "subagentCount", t->subagent_count);
    return obj;
}

static void populate_codex_subagent_counts(CodexEngine *cx,
                                           ThreadInfo *ts,
                                           size_t tcount) {
    if (!cx || !ts || tcount == 0) {
        return;
    }
    char db_path[768];
    if (!cx_copy_db_path(cx, db_path, sizeof(db_path))) {
        return;
    }
    sqlite3 *db = open_codex_db_ro(db_path);
    if (!db) {
        return;
    }
    const char *q1 =
        "SELECT parent_id, count(DISTINCT child_id) FROM ("
        " SELECT e.parent_thread_id AS parent_id, e.child_thread_id AS child_id"
        " FROM thread_spawn_edges e"
        " JOIN threads t ON t.id = e.child_thread_id"
        " WHERE coalesce(t.thread_source,'') IN ('subagent','guardian_review')"
        " OR (json_valid(t.source) AND json_extract(t.source,'$.subagent.thread_spawn.parent_thread_id') IS NOT NULL)"
        " UNION"
        " SELECT json_extract(source,'$.subagent.thread_spawn.parent_thread_id') AS parent_id, id AS child_id"
        " FROM threads"
        " WHERE json_valid(source) AND json_extract(source,'$.subagent.thread_spawn.parent_thread_id') IS NOT NULL"
        ") WHERE parent_id IS NOT NULL AND parent_id <> '' GROUP BY parent_id";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, q1, -1, &stmt, NULL) != SQLITE_OK) {
        const char *q2 =
            "SELECT json_extract(source,'$.subagent.thread_spawn.parent_thread_id') AS parent_id, count(*)"
            " FROM threads"
            " WHERE json_valid(source) AND json_extract(source,'$.subagent.thread_spawn.parent_thread_id') IS NOT NULL"
            " GROUP BY parent_id";
        if (sqlite3_prepare_v2(db, q2, -1, &stmt, NULL) != SQLITE_OK) {
            sqlite3_close(db);
            return;
        }
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *pid = col_str(stmt, 0);
        int cnt = sqlite3_column_int(stmt, 1);
        if (!pid[0] || cnt <= 0) {
            continue;
        }
        for (size_t i = 0; i < tcount; i++) {
            if (ts[i].id && strcmp(ts[i].id, pid) == 0) {
                ts[i].subagent_count = cnt;
                break;
            }
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

static yyjson_mut_val *org_groups_to_yyjson(yyjson_mut_doc *doc,
                                            const OrgSnapshot *org,
                                            const ThreadInfo *ts,
                                            size_t tcount) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (!arr || !org) {
        return arr;
    }
    for (size_t i = 0; i < org->group_count; i++) {
        const OrgGroup *g = &org->groups[i];
        yyjson_mut_val *obj = yyjson_mut_arr_add_obj(doc, arr);
        yyjson_mut_obj_add_strcpy(doc, obj, "id", g->id ? g->id : "");
        yyjson_mut_obj_add_strcpy(doc, obj, "name", g->name ? g->name : "");
        yyjson_mut_obj_add_strcpy(doc, obj, "kind", g->kind ? g->kind : "");
        yyjson_mut_obj_add_int(doc, obj, "order", g->order);
        bool has_member = false;
        bool has_app = false;
        if (g->id && g->id[0] != '\0' && ts) {
            for (size_t ti = 0; ti < tcount; ti++) {
                const ThreadInfo *t = &ts[ti];
                if (t->subagent) {
                    continue;
                }
                bool in_g = (t->project_id && strcmp(t->project_id, g->id) == 0);
                for (size_t gi = 0; !in_g && gi < t->group_id_count; gi++) {
                    if (t->group_ids[gi] && strcmp(t->group_ids[gi], g->id) == 0) {
                        in_g = true;
                    }
                }
                if (in_g) {
                    has_member = true;
                    const char *orig = (t->origin && t->origin[0] != '\0')
                                           ? t->origin
                                           : codex_origin_for_source(t->source);
                    if (strcmp(orig, "cli") != 0) {
                        has_app = true;
                        break;
                    }
                }
            }
        }
        yyjson_mut_obj_add_str(doc, obj, "origin", (has_member && !has_app) ? "cli" : "app");
        if (g->root_count > 0 && g->roots) {
            yyjson_mut_val *rarr = yyjson_mut_obj_add_arr(doc, obj, "roots");
            for (size_t j = 0; j < g->root_count; j++) {
                if (g->roots[j]) {
                    yyjson_mut_arr_add_strcpy(doc, rarr, g->roots[j]);
                }
            }
        }
    }
    return arr;
}

/* ============================================================================
 * Native Codex Organization Reader (codex_organization.go parity)
 * ============================================================================ */

static bool valid_org_id(const char *id) {
    if (!id || id[0] == '\0') {
        return false;
    }
    size_t len = strlen(id);
    if (len > 256) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)id[i];
        if (c < 33 || c == '/' || c == '\\' || c == 127) {
            return false;
        }
    }
    return true;
}

static char *clean_org_text(const char *val) {
    if (!val || val[0] == '\0') {
        return cx_dup("");
    }
    size_t len = strlen(val);
    char *tmp = (char *)malloc(len + 1);
    if (!tmp) {
        return cx_dup("");
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)val[i];
        tmp[i] = (c < 32 || c == 127) ? ' ' : (char)c;
    }
    tmp[len] = '\0';
    size_t s = 0;
    while (s < len && isspace((unsigned char)tmp[s])) {
        s++;
    }
    size_t e = len;
    while (e > s && isspace((unsigned char)tmp[e - 1])) {
        e--;
    }
    size_t out_len = e - s;
    if (out_len > 1024) {
        out_len = 1024;
        while (out_len > 0 && ((unsigned char)tmp[s + out_len] & 0xC0u) == 0x80u) {
            out_len--;
        }
    }
    char *res = cx_dupn(tmp + s, out_len);
    free(tmp);
    return res;
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

static int cmp_org_group(const void *a, const void *b) {
    const OrgGroup *ga = (const OrgGroup *)a;
    const OrgGroup *gb = (const OrgGroup *)b;
    if (ga->order != gb->order) {
        return (ga->order < gb->order) ? -1 : 1;
    }
    return strcmp(ga->id ? ga->id : "", gb->id ? gb->id : "");
}

static bool org_has_group(const OrgSnapshot *s, const char *gid) {
    for (size_t i = 0; i < s->group_count; i++) {
        if (s->groups[i].id && strcmp(s->groups[i].id, gid) == 0) {
            return true;
        }
    }
    return false;
}

static OrgPlacement *org_find_placement(OrgSnapshot *s, const char *tid) {
    if (!tid || tid[0] == '\0') {
        return NULL;
    }
    for (size_t i = 0; i < s->placement_count; i++) {
        if (s->placements[i].thread_id && strcmp(s->placements[i].thread_id, tid) == 0) {
            return &s->placements[i];
        }
    }
    return NULL;
}

static const OrgPlacement *org_find_placement_const(const OrgSnapshot *s, const char *tid) {
    if (!tid || tid[0] == '\0') {
        return NULL;
    }
    for (size_t i = 0; i < s->placement_count; i++) {
        if (s->placements[i].thread_id && strcmp(s->placements[i].thread_id, tid) == 0) {
            return &s->placements[i];
        }
    }
    return NULL;
}

static OrgPlacement *org_get_or_add_placement(OrgSnapshot *s, const char *tid) {
    OrgPlacement *p = org_find_placement(s, tid);
    if (p) {
        return p;
    }
    OrgPlacement *grown = (OrgPlacement *)realloc(
        s->placements, (s->placement_count + 1) * sizeof(OrgPlacement));
    if (!grown) {
        return NULL;
    }
    s->placements = grown;
    p = &s->placements[s->placement_count++];
    memset(p, 0, sizeof(*p));
    p->thread_id = cx_dup(tid);
    return p;
}

static void placement_add_group(OrgPlacement *p, const char *gid) {
    if (!p || !gid || gid[0] == '\0') {
        return;
    }
    for (size_t i = 0; i < p->group_id_count; i++) {
        if (p->group_ids[i] && strcmp(p->group_ids[i], gid) == 0) {
            return;
        }
    }
    char **grown = (char **)realloc(p->group_ids, (p->group_id_count + 1) * sizeof(char *));
    if (!grown) {
        return;
    }
    p->group_ids = grown;
    p->group_ids[p->group_id_count++] = cx_dup(gid);
}

static void org_add_group(OrgSnapshot *s, const char *id, const char *name, const char *kind, int order) {
    OrgGroup *grown = (OrgGroup *)realloc(s->groups, (s->group_count + 1) * sizeof(OrgGroup));
    if (!grown) {
        return;
    }
    s->groups = grown;
    OrgGroup *g = &s->groups[s->group_count++];
    memset(g, 0, sizeof(*g));
    g->id = cx_dup(id);
    g->name = cx_dup(name);
    g->kind = cx_dup(kind);
    g->order = order;
}

static bool sorted_ids_contains(char *const *ids, size_t count, const char *target) {
    if (!ids || count == 0 || !target) {
        return false;
    }
    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = strcmp(ids[mid], target);
        if (cmp == 0) {
            return true;
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return false;
}

static void normalize_organization(OrgSnapshot *s) {
    size_t gw = 0;
    for (size_t i = 0; i < s->group_count; i++) {
        OrgGroup *g = &s->groups[i];
        char *clean = clean_org_text(g->name);
        free(g->name);
        g->name = clean;
        bool dup = false;
        for (size_t j = 0; j < gw; j++) {
            if (strcmp(s->groups[j].id, g->id) == 0) {
                dup = true;
                break;
            }
        }
        if (!g->id || g->id[0] == '\0' || strlen(g->id) > 512 || !g->name || g->name[0] == '\0' || dup) {
            free(g->id);
            free(g->name);
            free(g->kind);
            string_list_free(g->roots, g->root_count);
            continue;
        }
        if (gw != i) {
            s->groups[gw] = *g;
        }
        gw++;
    }
    s->group_count = gw;

    for (size_t i = 0; i < s->placement_count; i++) {
        OrgPlacement *p = &s->placements[i];
        char *dt = clean_org_text(p->display_title);
        free(p->display_title);
        p->display_title = (dt && dt[0] != '\0') ? dt : NULL;
        if (dt && dt[0] == '\0') {
            free(dt);
        }

        size_t nw = 0;
        for (size_t j = 0; j < p->group_id_count; j++) {
            const char *gid = p->group_ids[j];
            bool seen = false;
            for (size_t k = 0; k < nw; k++) {
                if (strcmp(p->group_ids[k], gid) == 0) {
                    seen = true;
                    break;
                }
            }
            if (org_has_group(s, gid) && !seen) {
                p->group_ids[nw++] = p->group_ids[j];
            } else {
                free(p->group_ids[j]);
            }
        }
        p->group_id_count = nw;

        if (p->project_id && !org_has_group(s, p->project_id)) {
            free(p->project_id);
            p->project_id = NULL;
        }

        const OrgPlacement *par = p->parent_id ? org_find_placement_const(s, p->parent_id) : NULL;
        if (p->parent_id && (strcmp(p->parent_id, p->thread_id) == 0 || !par || par->archived || p->archived)) {
            free(p->parent_id);
            p->parent_id = NULL;
            free(p->relation);
            p->relation = NULL;
        }
    }

    if (s->placement_count > 0) {
        bool *bad = (bool *)calloc(s->placement_count, sizeof(bool));
        if (bad) {
            size_t chain[130];
            for (size_t start = 0; start < s->placement_count; start++) {
                size_t clen = 0;
                size_t cur = start;
                for (;;) {
                    const char *par_id = s->placements[cur].parent_id;
                    if (!par_id || par_id[0] == '\0') {
                        break;
                    }
                    bool found_cycle = false;
                    for (size_t c = 0; c < clen; c++) {
                        if (chain[c] == cur) {
                            for (size_t x = c; x < clen; x++) {
                                bad[chain[x]] = true;
                            }
                            found_cycle = true;
                            break;
                        }
                    }
                    if (found_cycle) {
                        break;
                    }
                    if (clen >= 128) {
                        for (size_t x = 0; x < clen; x++) {
                            bad[chain[x]] = true;
                        }
                        break;
                    }
                    chain[clen++] = cur;
                    ssize_t next_idx = -1;
                    for (size_t k = 0; k < s->placement_count; k++) {
                        if (strcmp(s->placements[k].thread_id, par_id) == 0) {
                            next_idx = (ssize_t)k;
                            break;
                        }
                    }
                    if (next_idx < 0) {
                        break;
                    }
                    cur = (size_t)next_idx;
                }
            }
            for (size_t i = 0; i < s->placement_count; i++) {
                if (bad[i]) {
                    free(s->placements[i].parent_id);
                    s->placements[i].parent_id = NULL;
                    free(s->placements[i].relation);
                    s->placements[i].relation = NULL;
                }
            }
            free(bad);
        }
    }

    if (s->group_count > 1) {
        qsort(s->groups, s->group_count, sizeof(OrgGroup), cmp_org_group);
    }
}

static void load_legacy_or_migrating_codex_state(const char *legacy_path,
                                                 const char *db_path,
                                                 bool native_projects,
                                                 char *const *sorted_known,
                                                 size_t known_count,
                                                 OrgSnapshot *s) {
    struct stat st;
    if (lstat(legacy_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > (off_t)ORG_FILE_LIMIT) {
        return;
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    if (!read_file_bounded(legacy_path, ORG_FILE_LIMIT, &raw, &raw_len)) {
        return;
    }
    yyjson_doc *doc = yyjson_read((const char *)raw, raw_len, 0);
    free(raw);
    if (!doc) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    if (!native_projects) {
        yyjson_val *projects = yyjson_obj_get(root, "local-projects");
        yyjson_val *assigns = yyjson_obj_get(root, "thread-project-assignments");
        yyjson_val *order = yyjson_obj_get(root, "project-order");

        if (projects && yyjson_is_obj(projects) && yyjson_obj_size(projects) <= ORG_ROW_LIMIT) {
            size_t oi = 0;
            size_t omax = 0;
            yyjson_val *kval = NULL;
            yyjson_val *pval = NULL;
            yyjson_obj_foreach(projects, oi, omax, kval, pval) {
                const char *key = yyjson_get_str(kval);
                const char *pid = jstr(pval, "id");
                if (!key || strcmp(pid, key) != 0 || !valid_org_id(pid)) {
                    continue;
                }
                int pos = 0;
                if (order && yyjson_is_arr(order)) {
                    size_t ai = 0;
                    size_t amax = 0;
                    yyjson_val *ov = NULL;
                    yyjson_arr_foreach(order, ai, amax, ov) {
                        if (yyjson_is_str(ov) && strcmp(yyjson_get_str(ov), key) == 0) {
                            pos = (int)ai;
                            break;
                        }
                    }
                }
                char gid[300];
                snprintf(gid, sizeof(gid), "codex:project:%s", pid);
                org_add_group(s, gid, jstr(pval, "name"), "project", pos);
                yyjson_val *roots = yyjson_obj_get(pval, "rootPaths");
                if (roots && yyjson_is_arr(roots) && yyjson_arr_size(roots) <= 1000 && s->group_count > 0) {
                    OrgGroup *g = &s->groups[s->group_count - 1];
                    size_t rn = yyjson_arr_size(roots);
                    g->roots = (char **)calloc(rn, sizeof(char *));
                    if (g->roots) {
                        size_t ri = 0;
                        size_t rmax = 0;
                        yyjson_val *rv = NULL;
                        yyjson_arr_foreach(roots, ri, rmax, rv) {
                            if (yyjson_is_str(rv)) {
                                g->roots[g->root_count++] = cx_dup(yyjson_get_str(rv));
                            }
                        }
                    }
                }
            }
        }
        if (assigns && yyjson_is_obj(assigns) && yyjson_obj_size(assigns) <= ORG_ROW_LIMIT) {
            size_t oi = 0;
            size_t omax = 0;
            yyjson_val *kval = NULL;
            yyjson_val *aval = NULL;
            yyjson_obj_foreach(assigns, oi, omax, kval, aval) {
                const char *tid = yyjson_get_str(kval);
                if (!tid || !sorted_ids_contains(sorted_known, known_count, tid)) {
                    continue;
                }
                if (strcmp(jstr(aval, "projectKind"), "local") != 0) {
                    continue;
                }
                char gid[300];
                snprintf(gid, sizeof(gid), "codex:project:%s", jstr(aval, "projectId"));
                if (!org_has_group(s, gid)) {
                    continue;
                }
                OrgPlacement *p = org_get_or_add_placement(s, tid);
                if (!p || p->archived) {
                    continue;
                }
                free(p->project_id);
                p->project_id = cx_dup(gid);
                placement_add_group(p, gid);
            }
        }
    } else if (db_path && db_path[0] != '\0') {
        char dir_buf[768];
        snprintf(dir_buf, sizeof(dir_buf), "%s", db_path);
        char *slash = strrchr(dir_buf, '/');
        if (slash) {
            *slash = '\0';
        }
        char host_key[800];
        snprintf(host_key, sizeof(host_key), "local:%s", dir_buf);

        yyjson_val *migs = yyjson_obj_get(root, "app-server-projects-migration-by-host");
        yyjson_val *mig = (migs && yyjson_is_obj(migs)) ? yyjson_obj_get(migs, host_key) : NULL;
        yyjson_val *donev = (mig && yyjson_is_obj(mig)) ? yyjson_obj_get(mig, "threadAssignmentsMigrated") : NULL;
        if (donev && yyjson_is_bool(donev) && !yyjson_get_bool(donev)) {
            yyjson_val *maps = yyjson_obj_get(root, "app-server-project-id-by-legacy-project-id-by-host");
            yyjson_val *hmap = (maps && yyjson_is_obj(maps)) ? yyjson_obj_get(maps, host_key) : NULL;
            yyjson_val *assigns = yyjson_obj_get(root, "thread-project-assignments");
            yyjson_val *hosts = yyjson_obj_get(root, "thread-project-membership-host-ids");
            if (hmap && yyjson_is_obj(hmap) && assigns && yyjson_is_obj(assigns)) {
                size_t oi = 0;
                size_t omax = 0;
                yyjson_val *kval = NULL;
                yyjson_val *aval = NULL;
                yyjson_obj_foreach(assigns, oi, omax, kval, aval) {
                    const char *tid = yyjson_get_str(kval);
                    if (!tid || !sorted_ids_contains(sorted_known, known_count, tid)) {
                        continue;
                    }
                    if (strcmp(jstr(aval, "projectKind"), "local") != 0) {
                        continue;
                    }
                    const char *mhost = hosts ? jstr(hosts, tid) : "";
                    if (mhost[0] != '\0' && strcmp(mhost, "local") != 0) {
                        continue;
                    }
                    OrgPlacement *p = org_find_placement(s, tid);
                    if (!p || p->archived || (p->project_id && p->project_id[0] != '\0')) {
                        continue;
                    }
                    const char *mapped = jstr(hmap, jstr(aval, "projectId"));
                    if (mapped[0] == '\0') {
                        continue;
                    }
                    char gid[300];
                    snprintf(gid, sizeof(gid), "codex:project:%s", mapped);
                    if (!org_has_group(s, gid)) {
                        continue;
                    }
                    p->project_id = cx_dup(gid);
                    placement_add_group(p, gid);
                }
            }
        }
    }

    yyjson_doc_free(doc);
}

static bool capture_org_stamps(const char *db_path, const char *legacy_path, OrgCacheStamp out[3]) {
    memset(out, 0, sizeof(OrgCacheStamp) * 3);
    snprintf(out[0].path, sizeof(out[0].path), "%s", legacy_path);
    snprintf(out[1].path, sizeof(out[1].path), "%s", db_path);
    snprintf(out[2].path, sizeof(out[2].path), "%s-wal", db_path);
    for (int i = 0; i < 3; i++) {
        if (out[i].path[0] == '\0' || strcmp(out[i].path, "-wal") == 0) {
            continue;
        }
        struct stat st;
        if (lstat(out[i].path, &st) == 0) {
            if (S_ISLNK(st.st_mode)) {
                return false;
            }
            out[i].exists = true;
            out[i].st = st;
        }
    }
    return true;
}

static bool same_org_stamps(const OrgCacheStamp a[3], const OrgCacheStamp b[3]) {
    for (int i = 0; i < 3; i++) {
        if (a[i].exists != b[i].exists || strcmp(a[i].path, b[i].path) != 0) {
            return false;
        }
        if (a[i].exists && !same_stat_exact(&a[i].st, &b[i].st)) {
            return false;
        }
    }
    return true;
}

static void hash_sorted_ids(char *const *ids, size_t count, char out_hex[65]) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    unsigned char digest[32];
    unsigned int dlen = 0;
    memset(digest, 0, sizeof(digest));
    if (ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1) {
        for (size_t i = 0; i < count; i++) {
            if (i > 0) {
                char nul = '\0';
                EVP_DigestUpdate(ctx, &nul, 1);
            }
            EVP_DigestUpdate(ctx, ids[i], strlen(ids[i]));
        }
        EVP_DigestFinal_ex(ctx, digest, &dlen);
    }
    EVP_MD_CTX_free(ctx);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0x0fu];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0fu];
    }
    out_hex[64] = '\0';
}

static bool load_codex_organization(CodexEngine *cx,
                                    char *const *local_ids,
                                    size_t local_id_count,
                                    OrgSnapshot *out_snap) {
    memset(out_snap, 0, sizeof(*out_snap));
    if (local_id_count > ORG_ROW_LIMIT) {
        return false;
    }

    char db_path[768];
    (void)cx_copy_db_path(cx, db_path, sizeof(db_path));

    char **sorted = (local_id_count > 0) ? (char **)malloc(local_id_count * sizeof(char *)) : NULL;
    size_t scount = 0;
    for (size_t i = 0; i < local_id_count; i++) {
        if (valid_org_id(local_ids[i])) {
            sorted[scount++] = cx_dup(local_ids[i]);
        }
    }
    if (scount > 1) {
        qsort(sorted, scount, sizeof(char *), cmp_str_ptr);
        size_t w = 1;
        for (size_t i = 1; i < scount; i++) {
            if (strcmp(sorted[i], sorted[w - 1]) != 0) {
                sorted[w++] = sorted[i];
            } else {
                free(sorted[i]);
            }
        }
        scount = w;
    }

    char ids_hash[65];
    hash_sorted_ids(sorted, scount, ids_hash);

    char legacy_path[768];
    snprintf(legacy_path, sizeof(legacy_path), "%s/.codex-global-state.json", cx->codex_home);

    OrgCacheStamp before[3];
    if (!capture_org_stamps(db_path, legacy_path, before)) {
        string_list_free(sorted, scount);
        return false;
    }

    pthread_mutex_lock(&cx->org_cache_mu);
    if (cx->org_cache_valid &&
        strcmp(cx->org_ids_hash, ids_hash) == 0 &&
        same_org_stamps(cx->org_stamps, before)) {
        org_snapshot_clone(out_snap, &cx->org_cache_snap);
        pthread_mutex_unlock(&cx->org_cache_mu);
        string_list_free(sorted, scount);
        return true;
    }
    pthread_mutex_unlock(&cx->org_cache_mu);

    bool native_projects = false;
    bool sql_ok = true;
    sqlite3 *db = open_codex_db_ro(db_path);
    if (db) {
        bool has_threads = false;
        bool has_projects = false;
        bool has_roots = false;
        bool has_sections = false;
        bool has_edges = false;

        sqlite3_stmt *stmt = NULL;
        int step_rc = SQLITE_DONE;
        if (sqlite3_prepare_v2(
                db,
                "SELECT name FROM sqlite_master WHERE type='table' AND name IN "
                "('threads','projects','project_roots','thread_sections','thread_spawn_edges')",
                -1, &stmt, NULL) == SQLITE_OK) {
            while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                const char *n = col_str(stmt, 0);
                if (strcmp(n, "threads") == 0) has_threads = true;
                else if (strcmp(n, "projects") == 0) has_projects = true;
                else if (strcmp(n, "project_roots") == 0) has_roots = true;
                else if (strcmp(n, "thread_sections") == 0) has_sections = true;
                else if (strcmp(n, "thread_spawn_edges") == 0) has_edges = true;
            }
            if (step_rc != SQLITE_DONE) sql_ok = false;
            sqlite3_finalize(stmt);
        }

        native_projects = has_projects;

        if (sql_ok && has_projects &&
            sqlite3_prepare_v2(db, "SELECT id, name, position FROM projects ORDER BY position, id LIMIT 20001",
                               -1, &stmt, NULL) == SQLITE_OK) {
            while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                const char *pid = col_str(stmt, 0);
                if (!valid_org_id(pid)) {
                    continue;
                }
                char gid[300];
                snprintf(gid, sizeof(gid), "codex:project:%s", pid);
                org_add_group(out_snap, gid, col_str(stmt, 1), "project", sqlite3_column_int(stmt, 2));
            }
            if (step_rc != SQLITE_DONE) sql_ok = false;
            sqlite3_finalize(stmt);
        }

        if (sql_ok && has_roots &&
            sqlite3_prepare_v2(db, "SELECT project_id, path FROM project_roots ORDER BY project_id, position LIMIT 20001",
                               -1, &stmt, NULL) == SQLITE_OK) {
            while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                const char *pid = col_str(stmt, 0);
                const char *path = col_str(stmt, 1);
                if (path[0] == '\0' || strlen(path) >= 32768) {
                    continue;
                }
                char gid[300];
                snprintf(gid, sizeof(gid), "codex:project:%s", pid);
                for (size_t i = 0; i < out_snap->group_count; i++) {
                    if (strcmp(out_snap->groups[i].id, gid) == 0) {
                        OrgGroup *g = &out_snap->groups[i];
                        char **grown = (char **)realloc(g->roots, (g->root_count + 1) * sizeof(char *));
                        if (grown) {
                            g->roots = grown;
                            g->roots[g->root_count++] = cx_dup(path);
                        }
                        break;
                    }
                }
            }
            if (step_rc != SQLITE_DONE) sql_ok = false;
            sqlite3_finalize(stmt);
        }

        if (sql_ok && has_sections &&
            sqlite3_prepare_v2(db, "SELECT id, name FROM thread_sections ORDER BY id LIMIT 20001",
                               -1, &stmt, NULL) == SQLITE_OK) {
            int sidx = 0;
            while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                const char *sid = col_str(stmt, 0);
                if (valid_org_id(sid)) {
                    char gid[300];
                    snprintf(gid, sizeof(gid), "codex:section:%s", sid);
                    org_add_group(out_snap, gid, col_str(stmt, 1), "group", sidx);
                }
                sidx++;
            }
            if (step_rc != SQLITE_DONE) sql_ok = false;
            sqlite3_finalize(stmt);
        }

        if (sql_ok && has_threads && scount > 0) {
            bool col_name = false, col_title = false, col_proj = false, col_sec = false;
            bool col_pos = false, col_arch = false, col_src = false, col_tsrc = false;
            if (sqlite3_prepare_v2(db, "SELECT name FROM pragma_table_info('threads')",
                                   -1, &stmt, NULL) == SQLITE_OK) {
                while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                    const char *cn = col_str(stmt, 0);
                    if (strcmp(cn, "name") == 0) col_name = true;
                    else if (strcmp(cn, "title") == 0) col_title = true;
                    else if (strcmp(cn, "project_id") == 0) col_proj = true;
                    else if (strcmp(cn, "thread_section_id") == 0) col_sec = true;
                    else if (strcmp(cn, "section_position") == 0) col_pos = true;
                    else if (strcmp(cn, "archived") == 0) col_arch = true;
                    else if (strcmp(cn, "source") == 0) col_src = true;
                    else if (strcmp(cn, "thread_source") == 0) col_tsrc = true;
                }
                if (step_rc != SQLITE_DONE) sql_ok = false;
                sqlite3_finalize(stmt);
            }

            StrBuf q;
            strbuf_init(&q);
            strbuf_append_str(&q, "SELECT id, ");
            if (col_name && col_title) {
                strbuf_append_str(&q, "coalesce(nullif(name,''),nullif(title,''),'')");
            } else if (col_name) {
                strbuf_append_str(&q, "coalesce(nullif(name,''),'')");
            } else if (col_title) {
                strbuf_append_str(&q, "coalesce(nullif(title,''),'')");
            } else {
                strbuf_append_str(&q, "''");
            }
            strbuf_append_str(&q, ", ");
            strbuf_append_str(&q, col_proj ? "coalesce(project_id,'')" : "''");
            strbuf_append_str(&q, ", ");
            strbuf_append_str(&q, col_sec ? "coalesce(thread_section_id,'')" : "''");
            strbuf_append_str(&q, ", ");
            strbuf_append_str(&q, col_pos ? "coalesce(section_position,0)" : "0");
            strbuf_append_str(&q, ", ");
            strbuf_append_str(&q, col_arch ? "coalesce(archived,0)" : "0");
            strbuf_append_str(&q, ", ");
            strbuf_append_str(&q, col_src ? "coalesce(source,'')" : "''");
            strbuf_append_str(&q, ", ");
            strbuf_append_str(&q, col_tsrc ? "coalesce(thread_source,'')" : "''");
            strbuf_append_str(&q, " FROM threads WHERE archived=0 LIMIT 20001");

            char **pkinds = NULL;
            char **psources = NULL;
            size_t pmeta_cap = 0;

            if (sql_ok && sqlite3_prepare_v2(db, q.data, -1, &stmt, NULL) == SQLITE_OK) {
                while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                    const char *tid = col_str(stmt, 0);
                    if (!sorted_ids_contains(sorted, scount, tid)) {
                        continue;
                    }
                    OrgPlacement *p = org_get_or_add_placement(out_snap, tid);
                    if (!p) {
                        continue;
                    }
                    p->display_title = cx_dup_nonempty(col_str(stmt, 1));
                    const char *proj = col_str(stmt, 2);
                    const char *sec = col_str(stmt, 3);
                    p->position = sqlite3_column_int(stmt, 4);
                    p->archived = sqlite3_column_int(stmt, 5) != 0;
                    const char *src = col_str(stmt, 6);
                    const char *kind = col_str(stmt, 7);

                    if (!p->archived && proj[0] != '\0') {
                        char pgid[300];
                        snprintf(pgid, sizeof(pgid), "codex:project:%s", proj);
                        if (org_has_group(out_snap, pgid)) {
                            p->project_id = cx_dup(pgid);
                            placement_add_group(p, pgid);
                        }
                    }
                    if (!p->archived && sec[0] != '\0') {
                        char sgid[300];
                        snprintf(sgid, sizeof(sgid), "codex:section:%s", sec);
                        if (org_has_group(out_snap, sgid)) {
                            placement_add_group(p, sgid);
                        }
                    }
                    if (src[0] == '{') {
                        yyjson_doc *sdoc = yyjson_read(src, strlen(src), 0);
                        if (sdoc) {
                            yyjson_val *sr = yyjson_doc_get_root(sdoc);
                            const char *fork_id = jstr(sr, "forked_from_id");
                            if (fork_id[0] != '\0') {
                                p->parent_id = cx_dup(fork_id);
                                p->relation = cx_dup("fork");
                            } else {
                                yyjson_val *sub = sr ? yyjson_obj_get(sr, "subagent") : NULL;
                                yyjson_val *sp = (sub && yyjson_is_obj(sub)) ? yyjson_obj_get(sub, "thread_spawn") : NULL;
                                const char *pid = jstr(sp, "parent_thread_id");
                                if (pid[0] != '\0') {
                                    p->parent_id = cx_dup(pid);
                                    p->relation = cx_dup("subagent");
                                }
                            }
                            yyjson_doc_free(sdoc);
                        }
                    }

                    if (out_snap->placement_count > pmeta_cap) {
                        size_t ncap = pmeta_cap ? pmeta_cap * 2 : 128;
                        if (ncap < out_snap->placement_count) {
                            ncap = out_snap->placement_count;
                        }
                        char **gk = (char **)realloc(pkinds, ncap * sizeof(char *));
                        if (gk) {
                            memset(gk + pmeta_cap, 0, (ncap - pmeta_cap) * sizeof(char *));
                            pkinds = gk;
                            char **gs = (char **)realloc(psources, ncap * sizeof(char *));
                            if (gs) {
                                memset(gs + pmeta_cap, 0, (ncap - pmeta_cap) * sizeof(char *));
                                psources = gs;
                                pmeta_cap = ncap;
                            }
                        }
                    }
                    if (out_snap->placement_count <= pmeta_cap && pkinds && psources) {
                        pkinds[out_snap->placement_count - 1] = cx_dup(kind);
                        psources[out_snap->placement_count - 1] = cx_dup(src);
                    }
                }
                if (step_rc != SQLITE_DONE) sql_ok = false;
                sqlite3_finalize(stmt);
            }
            strbuf_free(&q);

            if (sql_ok && has_edges && out_snap->placement_count > 0 &&
                sqlite3_prepare_v2(db, "SELECT parent_thread_id, child_thread_id FROM thread_spawn_edges LIMIT 20001",
                                   -1, &stmt, NULL) == SQLITE_OK) {
                char **edge_parent = (char **)calloc(out_snap->placement_count, sizeof(char *));
                bool *edge_ambig = (bool *)calloc(out_snap->placement_count, sizeof(bool));
                if (edge_parent && edge_ambig) {
                    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                        const char *par = col_str(stmt, 0);
                        const char *ch = col_str(stmt, 1);
                        for (size_t i = 0; i < out_snap->placement_count; i++) {
                            if (strcmp(out_snap->placements[i].thread_id, ch) == 0) {
                                if (edge_parent[i] && strcmp(edge_parent[i], par) != 0) {
                                    edge_ambig[i] = true;
                                } else if (!edge_parent[i]) {
                                    edge_parent[i] = cx_dup(par);
                                }
                                break;
                            }
                        }
                    }
                    if (step_rc != SQLITE_DONE) sql_ok = false;
                    if (sql_ok) {
                        for (size_t i = 0; i < out_snap->placement_count; i++) {
                            if (!edge_parent[i]) {
                                continue;
                            }
                            OrgPlacement *p = &out_snap->placements[i];
                            if (p->relation && strcmp(p->relation, "fork") == 0) {
                                continue;
                            }
                            if (edge_ambig[i]) {
                                free(p->parent_id);
                                p->parent_id = NULL;
                                free(p->relation);
                                p->relation = NULL;
                            } else {
                                bool was_sub = (p->relation && strcmp(p->relation, "subagent") == 0);
                                free(p->parent_id);
                                p->parent_id = cx_dup(edge_parent[i]);
                                const char *k = (pkinds && i < pmeta_cap && pkinds[i]) ? pkinds[i] : "";
                                const char *s = (psources && i < pmeta_cap && psources[i]) ? psources[i] : "";
                                bool is_sub = was_sub ||
                                              strcmp(k, "subagent") == 0 ||
                                              strcmp(k, "guardian_review") == 0 ||
                                              !codex_full_child_raw(false, s, k);
                                free(p->relation);
                                p->relation = cx_dup(is_sub ? "subagent" : "delegated");
                            }
                        }
                    }
                    string_list_free(edge_parent, out_snap->placement_count);
                    free(edge_ambig);
                } else {
                    free(edge_parent);
                    free(edge_ambig);
                }
                sqlite3_finalize(stmt);
            }

            if (pkinds) {
                string_list_free(pkinds, pmeta_cap);
            }
            if (psources) {
                string_list_free(psources, pmeta_cap);
            }
        }
        sqlite3_close(db);
    }

    if (!sql_ok) {
        org_snapshot_free(out_snap);
        string_list_free(sorted, scount);
        return false;
    }

    load_legacy_or_migrating_codex_state(legacy_path, db_path, native_projects, sorted, scount, out_snap);
    normalize_organization(out_snap);

    OrgCacheStamp after[3];
    if (capture_org_stamps(db_path, legacy_path, after) && same_org_stamps(before, after)) {
        pthread_mutex_lock(&cx->org_cache_mu);
        org_snapshot_free(&cx->org_cache_snap);
        org_snapshot_clone(&cx->org_cache_snap, out_snap);
        memcpy(cx->org_stamps, after, sizeof(after));
        snprintf(cx->org_ids_hash, sizeof(cx->org_ids_hash), "%s", ids_hash);
        cx->org_cache_valid = true;
        pthread_mutex_unlock(&cx->org_cache_mu);
    }

    string_list_free(sorted, scount);
    return true;
}

/* Supplemental fork links (~/.fastcontrol/codex-forks.json) */
static void load_fork_links(CodexEngine *cx) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (!read_file_bounded(cx->forks_path, 2u * 1024u * 1024u, &raw, &len)) {
        return;
    }
    yyjson_doc *doc = yyjson_read((const char *)raw, len, 0);
    free(raw);
    if (!doc) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (root && yyjson_is_obj(root)) {
        pthread_mutex_lock(&cx->links_mu);
        size_t i = 0;
        size_t max = 0;
        yyjson_val *k = NULL;
        yyjson_val *v = NULL;
        yyjson_obj_foreach(root, i, max, k, v) {
            const char *cs = yyjson_get_str(k);
            const char *ps = yyjson_is_str(v) ? yyjson_get_str(v) : NULL;
            if (!cs || !ps) {
                continue;
            }
            ForkLink *grown = (ForkLink *)realloc(cx->links, (cx->link_count + 1) * sizeof(ForkLink));
            if (grown) {
                cx->links = grown;
                cx->links[cx->link_count].child = cx_dup(cs);
                cx->links[cx->link_count].parent = cx_dup(ps);
                cx->link_count++;
            }
        }
        pthread_mutex_unlock(&cx->links_mu);
    }
    yyjson_doc_free(doc);
}

static void save_fork_link(CodexEngine *cx, const char *child, const char *parent) {
    if (!child || !parent || child[0] == '\0' || parent[0] == '\0') {
        return;
    }
    pthread_mutex_lock(&cx->links_mu);
    bool updated = false;
    bool unchanged = false;
    for (size_t i = 0; i < cx->link_count; i++) {
        if (strcmp(cx->links[i].child, child) == 0) {
            if (cx->links[i].parent && strcmp(cx->links[i].parent, parent) == 0) {
                unchanged = true;
            } else {
                free(cx->links[i].parent);
                cx->links[i].parent = cx_dup(parent);
            }
            updated = true;
            break;
        }
    }
    if (unchanged) {
        pthread_mutex_unlock(&cx->links_mu);
        return;
    }
    if (!updated) {
        ForkLink *grown = (ForkLink *)realloc(cx->links, (cx->link_count + 1) * sizeof(ForkLink));
        if (grown) {
            cx->links = grown;
            cx->links[cx->link_count].child = cx_dup(child);
            cx->links[cx->link_count].parent = cx_dup(parent);
            cx->link_count++;
        }
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        for (size_t i = 0; i < cx->link_count; i++) {
            yyjson_mut_val *kv = yyjson_mut_strcpy(doc, cx->links[i].child);
            yyjson_mut_val *vv = yyjson_mut_strcpy(doc, cx->links[i].parent);
            if (kv && vv) {
                (void)yyjson_mut_obj_add(root, kv, vv);
            }
        }
        size_t jlen = 0;
        char *jstr = yyjson_mut_to_str(doc, &jlen);
        yyjson_mut_doc_free(doc);
        if (jstr) {
            char dir[768];
            snprintf(dir, sizeof(dir), "%s/.fastcontrol", cx->cfg.home_dir);
            (void)mkdir(dir, 0700);
            (void)write_file_atomic(cx->forks_path, jstr, jlen, 0600);
            free(jstr);
        }
    }
    pthread_mutex_unlock(&cx->links_mu);
}

static void apply_fork_links(CodexEngine *cx, OrgSnapshot *snap) {
    pthread_mutex_lock(&cx->links_mu);
    for (size_t i = 0; i < cx->link_count; i++) {
        const char *child = cx->links[i].child;
        const char *parent = cx->links[i].parent;
        if (!child || !parent || strcmp(child, parent) == 0) {
            continue;
        }
        OrgPlacement *p = org_find_placement(snap, child);
        const OrgPlacement *src = org_find_placement_const(snap, parent);
        if (!p || !src || p->archived || src->archived ||
            (p->relation && strcmp(p->relation, "subagent") == 0)) {
            continue;
        }
        free(p->parent_id);
        p->parent_id = cx_dup(parent);
        free(p->relation);
        p->relation = cx_dup("fork");
    }
    pthread_mutex_unlock(&cx->links_mu);
}

static void apply_thread_organization(ThreadInfo *threads, size_t count, const OrgSnapshot *s) {
    for (size_t i = 0; i < count; i++) {
        ThreadInfo *t = &threads[i];
        free(t->display_title);
        t->display_title = NULL;
        free(t->project_id);
        t->project_id = NULL;
        free(t->relation);
        t->relation = NULL;
        string_list_free(t->group_ids, t->group_id_count);
        t->group_ids = NULL;
        t->group_id_count = 0;
        if (!t->subagent) {
            free(t->parent_id);
            t->parent_id = NULL;
        }
        const OrgPlacement *p = org_find_placement_const(s, t->id);
        if (p) {
            t->display_title = cx_dup_nonempty(p->display_title);
            t->project_id = cx_dup_nonempty(p->project_id);
            t->relation = cx_dup_nonempty(p->relation);
            if (p->group_id_count > 0 && p->group_ids) {
                t->group_ids = (char **)calloc(p->group_id_count, sizeof(char *));
                if (t->group_ids) {
                    for (size_t j = 0; j < p->group_id_count; j++) {
                        t->group_ids[j] = cx_dup(p->group_ids[j]);
                    }
                    t->group_id_count = p->group_id_count;
                }
            }
            if (p->parent_id && p->parent_id[0] != '\0') {
                free(t->parent_id);
                t->parent_id = cx_dup(p->parent_id);
            }
            if (p->relation && strcmp(p->relation, "subagent") == 0) {
                t->subagent = true;
            }
        }
    }
}

static bool codex_org_all_ids(CodexEngine *cx,
                              const ThreadInfo *fallback,
                              size_t fallback_count,
                              char ***out_ids,
                              size_t *out_count) {
    *out_ids = NULL;
    *out_count = 0;
    char db_path[768];
    if (cx_copy_db_path(cx, db_path, sizeof(db_path))) {
        sqlite3 *db = open_codex_db_ro(db_path);
        if (db) {
            sqlite3_stmt *stmt = NULL;
            if (sqlite3_prepare_v2(db, "SELECT id FROM threads WHERE archived=0 AND preview<>'' LIMIT 20001",
                                   -1, &stmt, NULL) == SQLITE_OK) {
                char **ids = NULL;
                size_t count = 0;
                size_t cap = 0;
                int step_rc = SQLITE_DONE;
                while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                    if (count >= ORG_ROW_LIMIT) {
                        count++;
                        break;
                    }
                    if (count == cap) {
                        size_t ncap = cap ? cap * 2 : 256;
                        char **grown = (char **)realloc(ids, ncap * sizeof(char *));
                        if (!grown) {
                            step_rc = SQLITE_NOMEM;
                            break;
                        }
                        ids = grown;
                        cap = ncap;
                    }
                    ids[count++] = cx_dup(col_str(stmt, 0));
                }
                sqlite3_finalize(stmt);
                sqlite3_close(db);
                if (step_rc == SQLITE_DONE && count <= ORG_ROW_LIMIT) {
                    *out_ids = ids;
                    *out_count = count;
                    return true;
                }
                string_list_free(ids, count > ORG_ROW_LIMIT ? ORG_ROW_LIMIT : count);
            } else {
                sqlite3_close(db);
            }
        }
    }

    if (fallback_count == 0) {
        return true;
    }
    char **ids = (char **)calloc(fallback_count, sizeof(char *));
    if (!ids) {
        return false;
    }
    for (size_t i = 0; i < fallback_count; i++) {
        ids[i] = cx_dup(fallback[i].id);
    }
    *out_ids = ids;
    *out_count = fallback_count;
    return true;
}

/* ============================================================================
 * Models & Config (threads.go + ops.go parity)
 * ============================================================================ */

typedef struct ModelEntry {
    char *slug;
    char *name;
    char *description;
    char *default_effort;
    char **efforts;
    size_t effort_count;
    int priority;
    size_t orig_idx;
} ModelEntry;

static int cmp_model_entry(const void *a, const void *b) {
    const ModelEntry *ma = (const ModelEntry *)a;
    const ModelEntry *mb = (const ModelEntry *)b;
    if (ma->priority != mb->priority) {
        return (ma->priority < mb->priority) ? -1 : 1;
    }
    return (ma->orig_idx < mb->orig_idx) ? -1 : 1;
}

static yyjson_mut_val *read_default_model_config(const char *codex_home, yyjson_mut_doc *doc) {
    char path[768];
    snprintf(path, sizeof(path), "%s/config.toml", codex_home);
    FILE *f = fopen(path, "r");
    if (!f) {
        return NULL;
    }
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    char line[1024];
    while (fgets(line, sizeof(line), f) != NULL) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (*p == '[') {
            break;
        }
        if (*p == '\0' || *p == '#') {
            continue;
        }
        char *eq = strchr(p, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *k = p;
        char *kend = eq - 1;
        while (kend >= k && isspace((unsigned char)*kend)) {
            *kend-- = '\0';
        }
        char *v = eq + 1;
        while (*v && isspace((unsigned char)*v)) {
            v++;
        }
        size_t vlen = strlen(v);
        while (vlen > 0 && isspace((unsigned char)v[vlen - 1])) {
            v[--vlen] = '\0';
        }
        if (vlen >= 2 && v[0] == '"' && v[vlen - 1] == '"') {
            v++;
            v[vlen - 2] = '\0';
        }
        if (strcmp(k, "model") == 0) {
            yyjson_mut_obj_add_strcpy(doc, obj, "model", v);
        } else if (strcmp(k, "model_reasoning_effort") == 0) {
            yyjson_mut_obj_add_strcpy(doc, obj, "effort", v);
        } else if (strcmp(k, "approval_policy") == 0) {
            yyjson_mut_obj_add_strcpy(doc, obj, "approval", v);
        } else if (strcmp(k, "sandbox_mode") == 0) {
            yyjson_mut_obj_add_strcpy(doc, obj, "sandbox", v);
        }
    }
    fclose(f);
    return obj;
}

void codex_send_models(CodexEngine *cx, Client *client) {
    if (!cx || !client) {
        return;
    }
    cx_register_client(cx, client);

    char path[768];
    snprintf(path, sizeof(path), "%s/models_cache.json", cx->codex_home);
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    ModelEntry *entries = NULL;
    size_t ecount = 0;
    char err_msg[256];
    err_msg[0] = '\0';

    if (read_file_bounded(path, 8u * 1024u * 1024u, &raw, &raw_len)) {
        yyjson_doc *doc = yyjson_read((const char *)raw, raw_len, 0);
        free(raw);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *models = (root && yyjson_is_obj(root)) ? yyjson_obj_get(root, "models") : NULL;
            if (models && yyjson_is_arr(models) && yyjson_arr_size(models) > 0) {
                entries = (ModelEntry *)calloc(yyjson_arr_size(models), sizeof(ModelEntry));
                if (entries) {
                    size_t i = 0;
                    size_t max = 0;
                    yyjson_val *m = NULL;
                    yyjson_arr_foreach(models, i, max, m) {
                        if (!yyjson_is_obj(m) || strcmp(jstr(m, "visibility"), "list") != 0) {
                            continue;
                        }
                        ModelEntry *me = &entries[ecount++];
                        me->slug = cx_dup(jstr(m, "slug"));
                        me->name = cx_dup(jstr(m, "display_name"));
                        me->description = cx_dup_nonempty(jstr(m, "description"));
                        me->default_effort = cx_dup(jstr(m, "default_reasoning_level"));
                        yyjson_val *pv = yyjson_obj_get(m, "priority");
                        me->priority = (pv && yyjson_is_int(pv)) ? (int)yyjson_get_sint(pv) : 0;
                        me->orig_idx = i;
                        yyjson_val *lvls = yyjson_obj_get(m, "supported_reasoning_levels");
                        if (lvls && yyjson_is_arr(lvls) && yyjson_arr_size(lvls) > 0) {
                            me->efforts = (char **)calloc(yyjson_arr_size(lvls), sizeof(char *));
                            if (me->efforts) {
                                size_t li = 0;
                                size_t lmax = 0;
                                yyjson_val *lv = NULL;
                                yyjson_arr_foreach(lvls, li, lmax, lv) {
                                    me->efforts[me->effort_count++] = cx_dup(jstr(lv, "effort"));
                                }
                            }
                        }
                    }
                    if (ecount > 1) {
                        qsort(entries, ecount, sizeof(ModelEntry), cmp_model_entry);
                    }
                }
            }
            yyjson_doc_free(doc);
            if (ecount == 0) {
                snprintf(err_msg, sizeof(err_msg), "No Codex Models Available");
            }
        } else {
            snprintf(err_msg, sizeof(err_msg), "Could Not Parse Codex Models Cache");
        }
    } else {
        snprintf(err_msg, sizeof(err_msg), "Could Not Read Codex Models Cache");
    }

    yyjson_mut_doc *out = yyjson_mut_doc_new(NULL);
    if (out) {
        yyjson_mut_val *root = yyjson_mut_obj(out);
        yyjson_mut_doc_set_root(out, root);
        yyjson_mut_obj_add_str(out, root, "t", "models");
        yyjson_mut_val *marr = yyjson_mut_obj_add_arr(out, root, "models");
        for (size_t i = 0; i < ecount; i++) {
            yyjson_mut_val *mo = yyjson_mut_arr_add_obj(out, marr);
            yyjson_mut_obj_add_strcpy(out, mo, "slug", entries[i].slug ? entries[i].slug : "");
            yyjson_mut_obj_add_strcpy(out, mo, "name", entries[i].name ? entries[i].name : "");
            add_opt_s(out, mo, "description", entries[i].description);
            yyjson_mut_obj_add_strcpy(out, mo, "defaultEffort",
                                      entries[i].default_effort ? entries[i].default_effort : "");
            yyjson_mut_val *earr = yyjson_mut_obj_add_arr(out, mo, "efforts");
            for (size_t j = 0; j < entries[i].effort_count; j++) {
                yyjson_mut_arr_add_strcpy(out, earr, entries[i].efforts[j] ? entries[i].efforts[j] : "");
            }
        }
        yyjson_mut_val *def = read_default_model_config(cx->codex_home, out);
        if (def) {
            yyjson_mut_obj_add_val(out, root, "default", def);
        } else {
            yyjson_mut_obj_add_null(out, root, "default");
        }
        if (ecount == 0 && err_msg[0] != '\0') {
            yyjson_mut_obj_add_strcpy(out, root, "error", err_msg);
        }
        size_t jlen = 0;
        char *json = yyjson_mut_to_str(out, &jlen);
        yyjson_mut_doc_free(out);
        if (json) {
            cx_push_client(cx, client, json, jlen);
            free(json);
        }
    }

    for (size_t i = 0; i < ecount; i++) {
        free(entries[i].slug);
        free(entries[i].name);
        free(entries[i].description);
        free(entries[i].default_effort);
        string_list_free(entries[i].efforts, entries[i].effort_count);
    }
    free(entries);
}

void codex_send_projects(CodexEngine *cx, Client *client) {
    if (!cx || !client) {
        return;
    }
    cx_register_client(cx, client);

    yyjson_mut_doc *out = yyjson_mut_doc_new(NULL);
    if (!out) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(out);
    yyjson_mut_doc_set_root(out, root);
    yyjson_mut_obj_add_str(out, root, "t", "projects");
    yyjson_mut_val *parr = yyjson_mut_obj_add_arr(out, root, "projects");

    char db_path[768];
    if (cx_copy_db_path(cx, db_path, sizeof(db_path))) {
        sqlite3 *db = open_codex_db_ro(db_path);
        if (db) {
            sqlite3_stmt *stmt = NULL;
            const char *sql =
                "SELECT cwd, count(*) AS threads, max(recency_at_ms) AS recency, "
                "max(CASE WHEN lower(coalesce(source,'')) NOT IN ('cli','exec','mcp') THEN 1 ELSE 0 END) AS has_app "
                "FROM threads "
                "WHERE archived=0 AND preview<>'' AND coalesce(thread_source,'') NOT IN ('subagent','guardian_review') "
                "GROUP BY cwd ORDER BY recency DESC LIMIT 80";
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
                while (sqlite3_step(stmt) == SQLITE_ROW) {
                    yyjson_mut_val *po = yyjson_mut_arr_add_obj(out, parr);
                    yyjson_mut_obj_add_strcpy(out, po, "cwd", col_str(stmt, 0));
                    yyjson_mut_obj_add_int(out, po, "threads", sqlite3_column_int(stmt, 1));
                    yyjson_mut_obj_add_sint(out, po, "recency", sqlite3_column_int64(stmt, 2));
                    yyjson_mut_obj_add_str(out, po, "origin", sqlite3_column_int(stmt, 3) ? "app" : "cli");
                }
                sqlite3_finalize(stmt);
            }
            sqlite3_close(db);
        }
    }
    yyjson_mut_obj_add_strcpy(out, root, "home", cx->cfg.home_dir);

    size_t jlen = 0;
    char *json = yyjson_mut_to_str(out, &jlen);
    yyjson_mut_doc_free(out);
    if (json) {
        cx_push_client(cx, client, json, jlen);
        free(json);
    }
}

/* ============================================================================
 * ExecRun helpers (codex exec fallback for new threads)
 * ============================================================================ */

static void exec_run_unref(ExecRun *x) {
    if (!x) {
        return;
    }
    pthread_mutex_lock(&x->mu);
    int left = --x->refcount;
    pthread_mutex_unlock(&x->mu);
    if (left == 0) {
        free(x->prompt);
        for (size_t i = 0; i < x->queued_count; i++) {
            free(x->queued[i].text);
            string_list_free(x->queued[i].images, x->queued[i].image_count);
        }
        free(x->queued);
        pthread_mutex_destroy(&x->mu);
        free(x);
    }
}

static ExecRun *cx_exec_for_ref(CodexEngine *cx, const char *id) {
    if (!cx || !id || id[0] == '\0') {
        return NULL;
    }
    pthread_mutex_lock(&cx->mu);
    ExecRun *found = NULL;
    for (ExecRun *x = cx->execs; x != NULL; x = x->next) {
        if (strcmp(x->id, id) == 0) {
            pthread_mutex_lock(&x->mu);
            x->refcount++;
            pthread_mutex_unlock(&x->mu);
            found = x;
            break;
        }
    }
    pthread_mutex_unlock(&cx->mu);
    return found;
}

static bool exec_run_is_running(ExecRun *x) {
    if (!x) {
        return false;
    }
    pthread_mutex_lock(&x->mu);
    bool r = !x->done;
    pthread_mutex_unlock(&x->mu);
    return r;
}

static bool exec_run_queue(ExecRun *x, const char *text, char *const *images, size_t image_count) {
    pthread_mutex_lock(&x->mu);
    if (x->done) {
        pthread_mutex_unlock(&x->mu);
        return false;
    }
    QueuedMsg *grown = (QueuedMsg *)realloc(x->queued, (x->queued_count + 1) * sizeof(QueuedMsg));
    if (!grown) {
        pthread_mutex_unlock(&x->mu);
        return false;
    }
    x->queued = grown;
    QueuedMsg *qm = &x->queued[x->queued_count++];
    qm->text = cx_dup(text ? text : "");
    qm->images = NULL;
    qm->image_count = 0;
    if (image_count > 0 && images) {
        qm->images = (char **)calloc(image_count, sizeof(char *));
        if (qm->images) {
            for (size_t i = 0; i < image_count; i++) {
                qm->images[i] = cx_dup(images[i]);
            }
            qm->image_count = image_count;
        }
    }
    pthread_mutex_unlock(&x->mu);
    return true;
}

/* ============================================================================
 * Session state helpers & live delta flushing (hub.go + headless.go parity)
 * ============================================================================ */

static void session_clear_dirty(CodexSession *s) {
    for (size_t i = 0; i < s->dirty_count; i++) {
        free(s->dirty[i].key);
        free(s->dirty[i].dirty_items);
    }
    free(s->dirty);
    s->dirty = NULL;
    s->dirty_count = 0;
    s->dirty_meta = false;
    s->dirty_ord = false;
}

static DirtyTurn *session_dirty_for(CodexSession *s, const char *key) {
    for (size_t i = 0; i < s->dirty_count; i++) {
        if (strcmp(s->dirty[i].key, key) == 0) {
            return &s->dirty[i];
        }
    }
    DirtyTurn *grown = (DirtyTurn *)realloc(s->dirty, (s->dirty_count + 1) * sizeof(DirtyTurn));
    if (!grown) {
        return NULL;
    }
    s->dirty = grown;
    DirtyTurn *d = &s->dirty[s->dirty_count++];
    memset(d, 0, sizeof(*d));
    d->key = cx_dup(key);
    return d;
}

static void dirty_add_item_idx(DirtyTurn *d, size_t idx) {
    if (!d) {
        return;
    }
    for (size_t i = 0; i < d->dirty_item_count; i++) {
        if (d->dirty_items[i] == idx) {
            return;
        }
    }
    size_t *grown = (size_t *)realloc(d->dirty_items, (d->dirty_item_count + 1) * sizeof(size_t));
    if (!grown) {
        return;
    }
    d->dirty_items = grown;
    d->dirty_items[d->dirty_item_count++] = idx;
}

static void session_destroy(CodexSession *s) {
    if (!s) {
        return;
    }
    session_clear_dirty(s);
    string_list_free(s->sent_keys, s->sent_key_count);
    if (s->state_doc) {
        yyjson_mut_doc_free(s->state_doc);
    }
    free(s->last_meta_json);
    free(s->last_open_json);
    if (s->rv) {
        rollout_destroy(s->rv);
    }
    free(s->subs);
    thread_info_free(&s->info);
    pthread_cond_destroy(&s->live_cond);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

static void cx_request_list_refresh(CodexEngine *cx) {
    atomic_store(&cx->list_refresh_requested, true);
    pthread_mutex_lock(&cx->list_wake_mu);
    pthread_cond_signal(&cx->list_wake_cv);
    pthread_mutex_unlock(&cx->list_wake_mu);
}

static void session_build_meta(CodexEngine *cx, CodexSession *s, ThreadMeta *out_meta) {
    memset(out_meta, 0, sizeof(*out_meta));
    if (s->state_root) {
        desktop_meta_from_mut(s->state_root, s->info.title, out_meta);
        if (!out_meta->cwd && s->info.cwd) {
            out_meta->cwd = cx_dup_nonempty(s->info.cwd);
        }
        if (!out_meta->branch && s->info.branch) {
            out_meta->branch = cx_dup_nonempty(s->info.branch);
        }
        char **keys = NULL;
        size_t kcount = 0;
        if (desktop_turn_order(s->state_root, &keys, &kcount)) {
            if (kcount > s->window) {
                out_meta->has_older = true;
            }
        }
        string_list_free(keys, kcount);
    } else {
        out_meta->mode = cx_dup("tail");
        out_meta->title = cx_dup(s->info.title ? s->info.title : "");
        out_meta->cwd = cx_dup_nonempty(s->info.cwd);
        out_meta->branch = cx_dup_nonempty(s->info.branch);
        out_meta->model = cx_dup_nonempty(s->info.model);
        out_meta->effort = cx_dup_nonempty(s->info.effort);
        out_meta->approval = cx_dup_nonempty(s->info.approval);
        out_meta->sandbox = cx_dup_nonempty(s->info.sandbox);
        out_meta->connecting = s->connecting || s->awaiting_snapshot;
        if (s->rv) {
            out_meta->running = live_rollout_running(cx, s->info.rollout, rollout_running(s->rv));
            out_meta->ctx_used = rollout_ctx_used(s->rv);
            out_meta->ctx_max = rollout_ctx_max(s->rv);
            out_meta->has_older = rollout_has_older(s->rv, s->window);
            const Turn *lt = rollout_last_turn(s->rv);
            if (lt) {
                out_meta->turn_at = lt->started_at;
            }
        }
    }

    ExecRun *x = cx_exec_for_ref(cx, s->id);
    if (x) {
        if (exec_run_is_running(x)) {
            out_meta->exec_mode = true;
            if (!s->rv || !rollout_last_turn(s->rv) || rollout_running(s->rv)) {
                out_meta->running = true;
            }
        }
        exec_run_unref(x);
    }
    out_meta->read_only = s->info.subagent;
}

static void session_publish_meta(CodexEngine *cx, CodexSession *s, const ThreadMeta *m) {
    bool attn = m->request_count > 0;
    char msg[300];
    msg[0] = '\0';
    if (attn && m->requests) {
        const ApprovalRequest *r = &m->requests[0];
        if (r->body && r->body[0] != '\0') {
            char *clipped = clip_plain(r->body, 200);
            snprintf(msg, sizeof(msg), "%s %s", r->title ? r->title : "", clipped ? clipped : "");
            free(clipped);
        } else if (r->question_count > 0 && r->questions && r->questions[0].question) {
            char *clipped = clip_plain(r->questions[0].question, 200);
            snprintf(msg, sizeof(msg), "%s %s", r->title ? r->title : "", clipped ? clipped : "");
            free(clipped);
        } else {
            snprintf(msg, sizeof(msg), "%s", r->title ? r->title : "");
        }
    }

    pthread_mutex_lock(&s->mu);
    s->meta_known = true;
    bool changed = (s->running != m->running) || (s->attention != attn) ||
                   (m->turn_at != 0 && s->turn_at != m->turn_at);
    s->running = m->running;
    s->attention = attn;
    snprintf(s->attn_msg, sizeof(s->attn_msg), "%s", msg);
    if (m->turn_at != 0) {
        s->turn_at = m->turn_at;
    }
    pthread_mutex_unlock(&s->mu);

    if (changed) {
        cx_request_list_refresh(cx);
    }
}

static void session_set_live(CodexEngine *cx, CodexSession *s, bool live) {
    pthread_mutex_lock(&s->mu);
    bool changed = (s->live != live);
    s->live = live;
    if (live) {
        pthread_cond_broadcast(&s->live_cond);
    }
    pthread_mutex_unlock(&s->mu);
    if (changed) {
        cx_request_list_refresh(cx);
    }
}

static bool cx_streq_ci(const char *a, const char *b) {
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void cx_cmd_list_free(CodexCommand *cmds, size_t count) {
    if (!cmds) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free(cmds[i].name);
        free(cmds[i].description);
        free(cmds[i].input_hint);
    }
    free(cmds);
}

static void cx_cmd_list_add(CodexCommand **cmds_p,
                            size_t *count_p,
                            size_t *cap_p,
                            const char *raw_name,
                            const char *desc,
                            const char *hint) {
    if (!raw_name || *count_p >= CMD_CACHE_MAX) {
        return;
    }
    while (*raw_name == '/' || isspace((unsigned char)*raw_name)) {
        raw_name++;
    }
    if (raw_name[0] == '\0') {
        return;
    }
    char clean_name[128];
    size_t nlen = strlen(raw_name);
    while (nlen > 0 && isspace((unsigned char)raw_name[nlen - 1])) {
        nlen--;
    }
    if (nlen == 0 || nlen >= sizeof(clean_name)) {
        return;
    }
    memcpy(clean_name, raw_name, nlen);
    clean_name[nlen] = '\0';

    for (size_t i = 0; i < *count_p; i++) {
        if ((*cmds_p)[i].name && cx_streq_ci((*cmds_p)[i].name, clean_name)) {
            if (desc && desc[0] != '\0' && (!(*cmds_p)[i].description || (*cmds_p)[i].description[0] == '\0')) {
                free((*cmds_p)[i].description);
                (*cmds_p)[i].description = cx_dup(desc);
            }
            if (hint && hint[0] != '\0' && (!(*cmds_p)[i].input_hint || (*cmds_p)[i].input_hint[0] == '\0')) {
                free((*cmds_p)[i].input_hint);
                (*cmds_p)[i].input_hint = cx_dup(hint);
            }
            return;
        }
    }
    if (*count_p == *cap_p) {
        size_t ncap = (*cap_p == 0) ? 32u : (*cap_p * 2u);
        if (ncap > CMD_CACHE_MAX) {
            ncap = CMD_CACHE_MAX;
        }
        CodexCommand *grown = (CodexCommand *)realloc(*cmds_p, ncap * sizeof(CodexCommand));
        if (!grown) {
            return;
        }
        *cmds_p = grown;
        *cap_p = ncap;
    }
    CodexCommand *dst = &(*cmds_p)[(*count_p)++];
    dst->name = cx_dup(clean_name);
    dst->description = (desc && desc[0] != '\0') ? clip_plain(desc, 160) : NULL;
    dst->input_hint = (hint && hint[0] != '\0') ? cx_dup(hint) : NULL;
}

static void cx_parse_frontmatter_md(const char *path,
                                    char *out_name,
                                    size_t name_cap,
                                    char *out_desc,
                                    size_t desc_cap) {
    out_name[0] = '\0';
    out_desc[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return;
    }
    buf[n] = '\0';

    const char *p = buf;
    if (n >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    bool in_fm = (strncmp(p, "---", 3) == 0 && (p[3] == '\n' || p[3] == '\r'));
    if (in_fm) {
        p += 3;
        while (*p && *p != '\n') {
            p++;
        }
        if (*p == '\n') {
            p++;
        }
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t llen = eol ? (size_t)(eol - p) : strlen(p);
            size_t tlen = llen;
            while (tlen > 0 && (p[tlen - 1] == '\r' || p[tlen - 1] == ' ' || p[tlen - 1] == '\t')) {
                tlen--;
            }
            if (tlen == 3 && memcmp(p, "---", 3) == 0) {
                break;
            }
            const char *colon = (const char *)memchr(p, ':', tlen);
            if (colon) {
                size_t klen = (size_t)(colon - p);
                const char *v = colon + 1;
                size_t vlen = tlen - klen - 1;
                while (vlen > 0 && (*v == ' ' || *v == '\t')) {
                    v++;
                    vlen--;
                }
                if (vlen >= 2 && ((v[0] == '"' && v[vlen - 1] == '"') ||
                                  (v[0] == '\'' && v[vlen - 1] == '\''))) {
                    v++;
                    vlen -= 2;
                }
                if (klen == 4 && strncmp(p, "name", 4) == 0 && vlen > 0 && out_name[0] == '\0') {
                    size_t cp = (vlen < name_cap - 1) ? vlen : (name_cap - 1);
                    memcpy(out_name, v, cp);
                    out_name[cp] = '\0';
                } else if (klen == 11 && strncmp(p, "description", 11) == 0 && vlen > 0 && out_desc[0] == '\0') {
                    size_t cp = (vlen < desc_cap - 1) ? vlen : (desc_cap - 1);
                    memcpy(out_desc, v, cp);
                    out_desc[cp] = '\0';
                }
            }
            if (!eol) {
                break;
            }
            p = eol + 1;
        }
    }
}

static void cx_scan_prompts_dir(const char *dir_path,
                                CodexCommand **cmds_p,
                                size_t *count_p,
                                size_t *cap_p) {
    DIR *d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent *de = NULL;
    while ((de = readdir(d)) != NULL && *count_p < CMD_CACHE_MAX) {
        const char *fn = de->d_name;
        if (fn[0] == '.') {
            continue;
        }
        size_t flen = strlen(fn);
        if (flen <= 3 || strcmp(fn + flen - 3, ".md") != 0) {
            continue;
        }
        char fpath[PATH_MAX];
        int wr = snprintf(fpath, sizeof(fpath), "%s/%s", dir_path, fn);
        if (wr <= 0 || (size_t)wr >= sizeof(fpath)) {
            continue;
        }
        struct stat st;
        if (stat(fpath, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        char nm[128];
        char desc[256];
        cx_parse_frontmatter_md(fpath, nm, sizeof(nm), desc, sizeof(desc));
        if (nm[0] == '\0') {
            size_t base_len = flen - 3;
            if (base_len >= sizeof(nm)) {
                base_len = sizeof(nm) - 1;
            }
            memcpy(nm, fn, base_len);
            nm[base_len] = '\0';
        }
        cx_cmd_list_add(cmds_p, count_p, cap_p, nm, desc, NULL);
    }
    closedir(d);
}

static void cx_scan_skills_dir(const char *dir_path,
                               CodexCommand **cmds_p,
                               size_t *count_p,
                               size_t *cap_p) {
    DIR *d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent *de = NULL;
    while ((de = readdir(d)) != NULL && *count_p < CMD_CACHE_MAX) {
        const char *fn = de->d_name;
        if (fn[0] == '.') {
            continue;
        }
        char spath[PATH_MAX];
        int wr = snprintf(spath, sizeof(spath), "%s/%s/SKILL.md", dir_path, fn);
        if (wr <= 0 || (size_t)wr >= sizeof(spath)) {
            continue;
        }
        struct stat st;
        if (stat(spath, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        char nm[128];
        char desc[256];
        cx_parse_frontmatter_md(spath, nm, sizeof(nm), desc, sizeof(desc));
        cx_cmd_list_add(cmds_p, count_p, cap_p, nm[0] != '\0' ? nm : fn, desc, NULL);
    }
    closedir(d);
}

static void cx_refresh_commands_unlocked(CodexEngine *cx, const char *cwd) {
    static const struct {
        const char *name;
        const char *desc;
        const char *hint;
    } k_builtins[] = {
        {"compact", "Summarize conversation to free context", NULL},
        {"review", "Review current code changes", "[instructions]"},
        {"diff", "Show uncommitted git diff", NULL},
        {"plan", "Switch to or propose an implementation plan", "[task]"},
        {"status", "Show current session configuration and context", NULL},
        {"init", "Create an AGENTS.md guide for this repository", NULL},
        {"model", "Switch model or reasoning effort", "[model]"},
        {"approvals", "Configure approval policy", NULL},
        {"new", "Start a new conversation", NULL},
        {"mention", "Reference a file or symbol", "<path>"},
    };
    if (!cx) {
        return;
    }

    uint64_t now = monotonic_ms();
    bool need_global = false;
    struct stat prev_st[3];
    bool prev_ex[3];
    bool prev_valid = false;

    pthread_mutex_lock(&cx->cmd_mu);
    prev_valid = cx->cmd_cache_valid;
    if (!prev_valid || (now - cx->cmd_checked_ms) >= CMD_CACHE_TTL_MS) {
        need_global = true;
        for (int i = 0; i < 3; i++) {
            prev_st[i] = cx->cmd_dir_st[i];
            prev_ex[i] = cx->cmd_dir_exists[i];
        }
    }
    bool need_local = false;
    if (cwd && cwd[0] != '\0') {
        if (strcmp(cx->local_cmd_cwd, cwd) != 0 ||
            (now - cx->local_cmd_checked_ms) >= CMD_CACHE_TTL_MS) {
            need_local = true;
        }
    }
    pthread_mutex_unlock(&cx->cmd_mu);

    if (need_global) {
        char dirs[3][PATH_MAX];
        snprintf(dirs[0], sizeof(dirs[0]), "%s/prompts", cx->codex_home);
        snprintf(dirs[1], sizeof(dirs[1]), "%s/skills", cx->codex_home);
        snprintf(dirs[2], sizeof(dirs[2]), "%s/.agents/skills", cx->cfg.home_dir);

        struct stat cur_st[3];
        bool cur_ex[3];
        bool changed = !prev_valid;
        for (int i = 0; i < 3; i++) {
            memset(&cur_st[i], 0, sizeof(cur_st[i]));
            cur_ex[i] = (stat(dirs[i], &cur_st[i]) == 0 && S_ISDIR(cur_st[i].st_mode));
            if (prev_valid) {
                if (cur_ex[i] != prev_ex[i] ||
                    (cur_ex[i] && !same_stat_exact(&cur_st[i], &prev_st[i]))) {
                    changed = true;
                }
            }
        }

        if (changed) {
            CodexCommand *cmds = NULL;
            size_t count = 0;
            size_t cap = 0;
            for (size_t i = 0; i < sizeof(k_builtins) / sizeof(k_builtins[0]); i++) {
                cx_cmd_list_add(&cmds, &count, &cap, k_builtins[i].name, k_builtins[i].desc, k_builtins[i].hint);
            }
            if (cur_ex[0]) {
                cx_scan_prompts_dir(dirs[0], &cmds, &count, &cap);
            }
            if (cur_ex[1]) {
                cx_scan_skills_dir(dirs[1], &cmds, &count, &cap);
            }
            if (cur_ex[2]) {
                cx_scan_skills_dir(dirs[2], &cmds, &count, &cap);
            }
            pthread_mutex_lock(&cx->cmd_mu);
            cx_cmd_list_free(cx->cached_cmds, cx->cached_cmd_count);
            cx->cached_cmds = cmds;
            cx->cached_cmd_count = count;
            for (int i = 0; i < 3; i++) {
                cx->cmd_dir_st[i] = cur_st[i];
                cx->cmd_dir_exists[i] = cur_ex[i];
            }
            cx->cmd_checked_ms = now;
            cx->cmd_cache_valid = true;
            pthread_mutex_unlock(&cx->cmd_mu);
        } else {
            pthread_mutex_lock(&cx->cmd_mu);
            cx->cmd_checked_ms = now;
            pthread_mutex_unlock(&cx->cmd_mu);
        }
    }

    if (need_local && cwd && cwd[0] != '\0') {
        CodexCommand *lcmds = NULL;
        size_t lcount = 0;
        size_t lcap = 0;
        char pdir[PATH_MAX];
        int wr = snprintf(pdir, sizeof(pdir), "%s/.codex/skills", cwd);
        if (wr > 0 && (size_t)wr < sizeof(pdir)) {
            cx_scan_skills_dir(pdir, &lcmds, &lcount, &lcap);
        }
        wr = snprintf(pdir, sizeof(pdir), "%s/.agents/skills", cwd);
        if (wr > 0 && (size_t)wr < sizeof(pdir)) {
            cx_scan_skills_dir(pdir, &lcmds, &lcount, &lcap);
        }
        pthread_mutex_lock(&cx->cmd_mu);
        cx_cmd_list_free(cx->local_cmds, cx->local_cmd_count);
        cx->local_cmds = lcmds;
        cx->local_cmd_count = lcount;
        snprintf(cx->local_cmd_cwd, sizeof(cx->local_cmd_cwd), "%s", cwd);
        cx->local_cmd_checked_ms = now;
        pthread_mutex_unlock(&cx->cmd_mu);
    }
}

static yyjson_mut_val *cx_meta_to_yyjson(CodexEngine *cx,
                                         yyjson_mut_doc *doc,
                                         const ThreadMeta *meta) {
    yyjson_mut_val *mval = thread_meta_to_yyjson(doc, meta);
    if (!mval || !cx || !meta || meta->read_only) {
        return mval;
    }

    CodexCommand *merged = NULL;
    size_t mcount = 0;
    size_t mcap = 0;

    pthread_mutex_lock(&cx->cmd_mu);
    for (size_t i = 0; i < cx->cached_cmd_count; i++) {
        cx_cmd_list_add(&merged, &mcount, &mcap,
                        cx->cached_cmds[i].name,
                        cx->cached_cmds[i].description,
                        cx->cached_cmds[i].input_hint);
    }
    if (meta->cwd && meta->cwd[0] != '\0' && strcmp(cx->local_cmd_cwd, meta->cwd) == 0) {
        for (size_t i = 0; i < cx->local_cmd_count; i++) {
            cx_cmd_list_add(&merged, &mcount, &mcap,
                            cx->local_cmds[i].name,
                            cx->local_cmds[i].description,
                            cx->local_cmds[i].input_hint);
        }
    }
    pthread_mutex_unlock(&cx->cmd_mu);

    if (mcount > 0 && merged) {
        yyjson_mut_val *carr = yyjson_mut_obj_add_arr(doc, mval, "commands");
        if (carr) {
            for (size_t i = 0; i < mcount; i++) {
                if (!merged[i].name || merged[i].name[0] == '\0') {
                    continue;
                }
                yyjson_mut_val *co = yyjson_mut_arr_add_obj(doc, carr);
                if (!co) {
                    continue;
                }
                yyjson_mut_obj_add_strcpy(doc, co, "name", merged[i].name);
                add_opt_s(doc, co, "description", merged[i].description);
                add_opt_s(doc, co, "inputHint", merged[i].input_hint);
            }
        }
    }
    cx_cmd_list_free(merged, mcount);
    return mval;
}

static char *session_build_open_json(CodexEngine *cx, CodexSession *s, size_t *out_len) {
    ThreadMeta meta;
    session_build_meta(cx, s, &meta);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        thread_meta_free(&meta);
        return NULL;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "open");
    yyjson_mut_obj_add_strcpy(doc, root, "id", s->id);
    yyjson_mut_val *mval = cx_meta_to_yyjson(cx, doc, &meta);
    yyjson_mut_obj_add_val(doc, root, "meta", mval);

    yyjson_mut_val *tarr = NULL;
    if (s->state_root) {
        char **keys = NULL;
        size_t kcount = 0;
        (void)desktop_turn_order(s->state_root, &keys, &kcount);
        size_t start = (kcount > s->window) ? (kcount - s->window) : 0;
        yyjson_mut_val *ents = desktop_entities(s->state_root);

        tarr = yyjson_mut_arr(doc);
        string_list_free(s->sent_keys, s->sent_key_count);
        s->sent_keys = NULL;
        s->sent_key_count = 0;
        if (kcount > start) {
            s->sent_keys = (char **)calloc(kcount - start, sizeof(char *));
        }
        for (size_t i = start; i < kcount; i++) {
            Turn t;
            yyjson_mut_val *raw_t = ents ? yyjson_mut_obj_get(ents, keys[i]) : NULL;
            desktop_turn_from_mut(keys[i], raw_t, cx->cfg.home_dir, &t);
            yyjson_mut_val *tv = rollout_turn_to_yyjson(doc, &t);
            if (tv) {
                yyjson_mut_arr_append(tarr, tv);
            }
            rollout_turn_free(&t);
            if (s->sent_keys) {
                s->sent_keys[s->sent_key_count++] = cx_dup(keys[i]);
            }
        }
        string_list_free(keys, kcount);
    } else if (s->rv) {
        bool mark_int = !meta.running && rollout_running(s->rv);
        tarr = rollout_snapshot_to_yyjson(s->rv, doc, s->window, mark_int);
    } else {
        tarr = yyjson_mut_arr(doc);
    }
    yyjson_mut_obj_add_val(doc, root, "turns", tarr);

    if (s->more_at_ms > 0 && (monotonic_ms() - s->more_at_ms) < 8000u) {
        yyjson_mut_obj_add_bool(doc, root, "more", true);
    }

    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (mdoc) {
        yyjson_mut_doc_set_root(mdoc, cx_meta_to_yyjson(cx, mdoc, &meta));
        size_t mlen = 0;
        char *mstr = yyjson_mut_to_str(mdoc, &mlen);
        yyjson_mut_doc_free(mdoc);
        if (mstr) {
            free(s->last_meta_json);
            s->last_meta_json = mstr;
        }
    }
    session_publish_meta(cx, s, &meta);
    thread_meta_free(&meta);

    char *json = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    return json;
}

static void session_send_meta_if_changed(CodexEngine *cx, CodexSession *s) {
    ThreadMeta meta;
    session_build_meta(cx, s, &meta);

    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (!mdoc) {
        thread_meta_free(&meta);
        return;
    }
    yyjson_mut_doc_set_root(mdoc, cx_meta_to_yyjson(cx, mdoc, &meta));
    size_t mlen = 0;
    char *mstr = yyjson_mut_to_str(mdoc, &mlen);
    yyjson_mut_doc_free(mdoc);
    if (!mstr) {
        thread_meta_free(&meta);
        return;
    }

    bool changed = (!s->last_meta_json || strcmp(s->last_meta_json, mstr) != 0);
    if (changed) {
        free(s->last_meta_json);
        s->last_meta_json = mstr;
        session_publish_meta(cx, s, &meta);

        if (!s->state_root && !meta.running && s->rv && rollout_running(s->rv)) {
            const Turn *lt = rollout_last_turn(s->rv);
            if (lt && lt->key) {
                yyjson_mut_doc *hdoc = yyjson_mut_doc_new(NULL);
                if (hdoc) {
                    yyjson_mut_val *hr = yyjson_mut_obj(hdoc);
                    yyjson_mut_doc_set_root(hdoc, hr);
                    yyjson_mut_obj_add_str(hdoc, hr, "t", "head");
                    yyjson_mut_obj_add_strcpy(hdoc, hr, "id", s->id);
                    yyjson_mut_obj_add_strcpy(hdoc, hr, "key", lt->key);
                    yyjson_mut_obj_add_str(hdoc, hr, "status", "interrupted");
                    size_t hlen = 0;
                    char *hjson = yyjson_mut_to_str(hdoc, &hlen);
                    yyjson_mut_doc_free(hdoc);
                    if (hjson) {
                        hub_broadcast_thread(cx->hub, "codex", s->id, hjson, hlen);
                        free(hjson);
                    }
                }
            }
        }

        yyjson_mut_doc *wdoc = yyjson_mut_doc_new(NULL);
        if (wdoc) {
            yyjson_mut_val *wr = yyjson_mut_obj(wdoc);
            yyjson_mut_doc_set_root(wdoc, wr);
            yyjson_mut_obj_add_str(wdoc, wr, "t", "meta");
            yyjson_mut_obj_add_strcpy(wdoc, wr, "id", s->id);
            yyjson_mut_obj_add_val(wdoc, wr, "meta", cx_meta_to_yyjson(cx, wdoc, &meta));
            size_t wlen = 0;
            char *wjson = yyjson_mut_to_str(wdoc, &wlen);
            yyjson_mut_doc_free(wdoc);
            if (wjson) {
                hub_broadcast_thread(cx->hub, "codex", s->id, wjson, wlen);
                free(wjson);
            }
        }
    } else {
        free(mstr);
    }
    thread_meta_free(&meta);
}

/* ============================================================================
 * App-Server State Projection into Canonical s->state_doc (Tier 1 & Tier 3)
 * ============================================================================ */

static void req_id_to_str(yyjson_val *idv, char *out, size_t cap) {
    out[0] = '\0';
    if (!idv) {
        return;
    }
    if (yyjson_is_str(idv)) {
        snprintf(out, cap, "%s", yyjson_get_str(idv));
    } else if (yyjson_is_sint(idv)) {
        snprintf(out, cap, "%lld", (long long)yyjson_get_sint(idv));
    } else if (yyjson_is_uint(idv)) {
        snprintf(out, cap, "%llu", (unsigned long long)yyjson_get_uint(idv));
    } else if (yyjson_is_real(idv)) {
        snprintf(out, cap, "%lld", (long long)yyjson_get_real(idv));
    }
}

static yyjson_mut_val *ensure_state_doc_locked(CodexSession *s) {
    if (s->state_doc && s->state_root && yyjson_mut_is_obj(s->state_root)) {
        return s->state_root;
    }
    if (s->state_doc) {
        yyjson_mut_doc_free(s->state_doc);
    }
    s->state_doc = yyjson_mut_doc_new(NULL);
    if (!s->state_doc) {
        s->state_root = NULL;
        return NULL;
    }
    yyjson_mut_val *r = yyjson_mut_obj(s->state_doc);
    yyjson_mut_doc_set_root(s->state_doc, r);
    s->state_root = r;
    s->patch_count = 0;

    yyjson_mut_obj_add_strcpy(s->state_doc, r, "title", s->info.title ? s->info.title : "");
    if (s->info.cwd) yyjson_mut_obj_add_strcpy(s->state_doc, r, "cwd", s->info.cwd);
    if (s->info.model) yyjson_mut_obj_add_strcpy(s->state_doc, r, "latestModel", s->info.model);
    if (s->info.effort) yyjson_mut_obj_add_strcpy(s->state_doc, r, "latestReasoningEffort", s->info.effort);
    (void)yyjson_mut_obj_add_obj(s->state_doc, r, "latestThreadSettings");
    (void)yyjson_mut_obj_add_arr(s->state_doc, r, "requests");

    yyjson_mut_val *th = yyjson_mut_obj_add_obj(s->state_doc, r, "turnHistory");
    yyjson_mut_val *hist = yyjson_mut_obj_add_obj(s->state_doc, th, "history");
    (void)yyjson_mut_obj_add_obj(s->state_doc, hist, "entitiesByKey");
    yyjson_mut_val *islands = yyjson_mut_obj_add_arr(s->state_doc, hist, "islands");
    yyjson_mut_val *isl = yyjson_mut_arr_add_obj(s->state_doc, islands);
    (void)yyjson_mut_obj_add_arr(s->state_doc, isl, "entries");
    return r;
}

static yyjson_mut_val *state_entries_arr(yyjson_mut_val *state) {
    yyjson_mut_val *th = state ? yyjson_mut_obj_get(state, "turnHistory") : NULL;
    yyjson_mut_val *hist = (th && yyjson_mut_is_obj(th)) ? yyjson_mut_obj_get(th, "history") : NULL;
    yyjson_mut_val *islands = (hist && yyjson_mut_is_obj(hist)) ? yyjson_mut_obj_get(hist, "islands") : NULL;
    yyjson_mut_val *isl = (islands && yyjson_mut_is_arr(islands)) ? yyjson_mut_arr_get_first(islands) : NULL;
    yyjson_mut_val *entries = (isl && yyjson_mut_is_obj(isl)) ? yyjson_mut_obj_get(isl, "entries") : NULL;
    return (entries && yyjson_mut_is_arr(entries)) ? entries : NULL;
}

static void state_sync_requests_locked(CodexEngine *cx, CodexSession *s) {
    if (!s->state_doc || !s->state_root) {
        return;
    }
    yyjson_mut_val *rarr = yyjson_mut_arr(s->state_doc);
    for (PendingServerReq *pr = cx->pending_reqs; pr != NULL; pr = pr->next) {
        if (strcmp(pr->thread_id, s->id) != 0 || !pr->doc) {
            continue;
        }
        yyjson_mut_val *cp = yyjson_val_mut_copy(s->state_doc, yyjson_doc_get_root(pr->doc));
        if (cp) {
            yyjson_mut_arr_append(rarr, cp);
        }
    }
    yyjson_mut_val *rk = yyjson_mut_str(s->state_doc, "requests");
    (void)yyjson_mut_obj_put(s->state_root, rk, rarr);
}

static void state_put_appserver_turn_locked(CodexSession *s, yyjson_val *turn_val) {
    if (!turn_val || !yyjson_is_obj(turn_val)) {
        return;
    }
    yyjson_mut_val *root = ensure_state_doc_locked(s);
    if (!root) {
        return;
    }
    const char *tid = jstr(turn_val, "id");
    if (tid[0] == '\0') {
        tid = jstr(turn_val, "turnId");
    }
    if (tid[0] == '\0') {
        return;
    }
    yyjson_mut_val *ents = desktop_entities(root);
    yyjson_mut_val *entries = state_entries_arr(root);
    if (!ents || !entries) {
        return;
    }

    yyjson_mut_val *prev = yyjson_mut_obj_get(ents, tid);
    yyjson_mut_val *prev_items = (prev && yyjson_mut_is_obj(prev)) ? yyjson_mut_obj_get(prev, "items") : NULL;
    yyjson_mut_val *prev_diff = (prev && yyjson_mut_is_obj(prev)) ? yyjson_mut_obj_get(prev, "diff") : NULL;

    yyjson_mut_val *copy = yyjson_val_mut_copy(s->state_doc, turn_val);
    if (!copy || !yyjson_mut_is_obj(copy)) {
        return;
    }
    yyjson_mut_obj_put(copy, yyjson_mut_str(s->state_doc, "turnId"), yyjson_mut_strcpy(s->state_doc, tid));

    yyjson_mut_val *new_diff = yyjson_mut_obj_get(copy, "diff");
    bool has_new_diff = (new_diff && yyjson_mut_is_str(new_diff) && yyjson_mut_get_len(new_diff) > 0);
    if (!has_new_diff && prev_diff && yyjson_mut_is_str(prev_diff) && yyjson_mut_get_len(prev_diff) > 0) {
        yyjson_mut_val *dcopy = yyjson_mut_val_mut_copy(s->state_doc, prev_diff);
        if (dcopy) {
            yyjson_mut_obj_put(copy, yyjson_mut_str(s->state_doc, "diff"), dcopy);
        }
    }

    yyjson_val *started = yyjson_obj_get(turn_val, "startedAt");
    if (started && yyjson_is_num(started)) {
        int64_t sec = yyjson_is_sint(started) ? yyjson_get_sint(started) : (int64_t)yyjson_get_real(started);
        yyjson_mut_obj_put(copy, yyjson_mut_str(s->state_doc, "turnStartedAtMs"),
                           yyjson_mut_sint(s->state_doc, sec * 1000));
    }

    yyjson_mut_val *new_items = yyjson_mut_obj_get(copy, "items");
    size_t new_cnt = (new_items && yyjson_mut_is_arr(new_items)) ? yyjson_mut_arr_size(new_items) : 0;
    if (new_cnt == 0 && prev_items && yyjson_mut_is_arr(prev_items) && yyjson_mut_arr_size(prev_items) > 0) {
        yyjson_mut_val *icopy = yyjson_mut_val_mut_copy(s->state_doc, prev_items);
        if (icopy) {
            yyjson_mut_obj_put(copy, yyjson_mut_str(s->state_doc, "items"), icopy);
        }
    } else if (!new_items) {
        yyjson_mut_obj_put(copy, yyjson_mut_str(s->state_doc, "items"), yyjson_mut_arr(s->state_doc));
    }

    yyjson_mut_obj_put(ents, yyjson_mut_strcpy(s->state_doc, tid), copy);

    bool in_entries = false;
    yyjson_mut_arr_iter eiter;
    yyjson_mut_arr_iter_init(entries, &eiter);
    yyjson_mut_val *ev = NULL;
    while ((ev = yyjson_mut_arr_iter_next(&eiter)) != NULL) {
        yyjson_mut_val *kv = yyjson_mut_is_obj(ev) ? yyjson_mut_obj_get(ev, "key") : NULL;
        if (kv && yyjson_mut_is_str(kv) && strcmp(yyjson_mut_get_str(kv), tid) == 0) {
            in_entries = true;
            break;
        }
    }
    if (!in_entries) {
        yyjson_mut_val *ent = yyjson_mut_arr_add_obj(s->state_doc, entries);
        yyjson_mut_obj_add_strcpy(s->state_doc, ent, "key", tid);
        s->dirty_ord = true;
    }

    DirtyTurn *dt = session_dirty_for(s, tid);
    if (dt) {
        dt->full_turn = true;
    }
    s->dirty_meta = true;
    s->patch_count++;
}

static void state_apply_resume_result_locked(CodexEngine *cx,
                                             CodexSession *s,
                                             SessionTransport transport,
                                             yyjson_val *resume_res,
                                             yyjson_val *turns_res) {
    yyjson_mut_val *root = ensure_state_doc_locked(s);
    if (!root) {
        return;
    }
    s->transport = transport;
    snprintf(s->owner, sizeof(s->owner), "%s",
             transport == SESS_DAEMON_WS ? "codex-shared-daemon" : "codex-app-server");
    s->connecting = false;
    s->awaiting_snapshot = false;

    if (resume_res && yyjson_is_obj(resume_res)) {
        yyjson_val *th = yyjson_obj_get(resume_res, "thread");
        if (th && yyjson_is_obj(th)) {
            const char *name = jstr(th, "name");
            const char *prev = jstr(th, "preview");
            const char *title = name[0] ? name : (prev[0] ? prev : (s->info.title ? s->info.title : "New Chat"));
            yyjson_mut_obj_put(root, yyjson_mut_str(s->state_doc, "title"),
                               yyjson_mut_strcpy(s->state_doc, title));
            const char *cwd = jstr(th, "cwd");
            if (cwd[0] != '\0') {
                yyjson_mut_obj_put(root, yyjson_mut_str(s->state_doc, "cwd"),
                                   yyjson_mut_strcpy(s->state_doc, cwd));
            }
            yyjson_val *st_v = yyjson_obj_get(th, "status");
            if (st_v && yyjson_is_obj(st_v)) {
                yyjson_mut_obj_put(root, yyjson_mut_str(s->state_doc, "threadRuntimeStatus"),
                                   yyjson_val_mut_copy(s->state_doc, st_v));
            }
            yyjson_val *git = yyjson_obj_get(th, "gitInfo");
            if (git && yyjson_is_obj(git)) {
                yyjson_mut_obj_put(root, yyjson_mut_str(s->state_doc, "gitInfo"),
                                   yyjson_val_mut_copy(s->state_doc, git));
            }
            yyjson_val *tu = yyjson_obj_get(th, "tokenUsage");
            if (tu && yyjson_is_obj(tu)) {
                yyjson_mut_obj_put(root, yyjson_mut_str(s->state_doc, "latestTokenUsageInfo"),
                                   yyjson_val_mut_copy(s->state_doc, tu));
            }
        }
        yyjson_mut_val *ts = yyjson_mut_obj(s->state_doc);
        const char *m = jstr(resume_res, "model");
        if (m[0]) yyjson_mut_obj_add_strcpy(s->state_doc, ts, "model", m);
        const char *ef = jstr(resume_res, "reasoningEffort");
        if (ef[0]) yyjson_mut_obj_add_strcpy(s->state_doc, ts, "effort", ef);
        const char *ap = jstr(resume_res, "approvalPolicy");
        if (ap[0]) yyjson_mut_obj_add_strcpy(s->state_doc, ts, "approvalPolicy", ap);
        const char *rv = jstr(resume_res, "approvalsReviewer");
        if (rv[0]) yyjson_mut_obj_add_strcpy(s->state_doc, ts, "approvalsReviewer", rv);
        yyjson_val *sb = yyjson_obj_get(resume_res, "sandbox");
        if (sb && yyjson_is_obj(sb)) {
            yyjson_mut_obj_add_val(s->state_doc, ts, "sandboxPolicy",
                                   yyjson_val_mut_copy(s->state_doc, sb));
        }
        yyjson_mut_obj_put(root, yyjson_mut_str(s->state_doc, "latestThreadSettings"), ts);
    }

    if (turns_res && yyjson_is_obj(turns_res)) {
        /* Rebuild turnHistory from turns/list data (descending -> chronological) */
        yyjson_mut_val *th = yyjson_mut_obj_get(root, "turnHistory");
        yyjson_mut_val *hist = (th && yyjson_mut_is_obj(th)) ? yyjson_mut_obj_get(th, "history") : NULL;
        if (hist && yyjson_mut_is_obj(hist)) {
            /* Preserve any active inProgress turn */
            yyjson_mut_val *old_ents = desktop_entities(root);
            yyjson_mut_val *new_ents = yyjson_mut_obj(s->state_doc);
            yyjson_mut_val *new_islands = yyjson_mut_arr(s->state_doc);
            yyjson_mut_val *isl = yyjson_mut_arr_add_obj(s->state_doc, new_islands);
            yyjson_mut_val *new_entries = yyjson_mut_arr(s->state_doc);
            yyjson_mut_obj_add_val(s->state_doc, isl, "entries", new_entries);

            yyjson_mut_obj_put(hist, yyjson_mut_str(s->state_doc, "entitiesByKey"), new_ents);
            yyjson_mut_obj_put(hist, yyjson_mut_str(s->state_doc, "islands"), new_islands);

            yyjson_val *data = yyjson_obj_get(turns_res, "data");
            if (data && yyjson_is_arr(data)) {
                size_t dn = yyjson_arr_size(data);
                for (size_t i = dn; i > 0; i--) {
                    state_put_appserver_turn_locked(s, yyjson_arr_get(data, i - 1));
                }
            }
            /* Re-overlay any live inProgress turn from old_ents */
            if (old_ents && yyjson_mut_is_obj(old_ents)) {
                yyjson_mut_obj_iter oiter;
                yyjson_mut_obj_iter_init(old_ents, &oiter);
                yyjson_mut_val *kval = NULL;
                while ((kval = yyjson_mut_obj_iter_next(&oiter)) != NULL) {
                    yyjson_mut_val *tval = yyjson_mut_obj_iter_get_val(kval);
                    if (!tval) {
                        break;
                    }
                    const char *ks = yyjson_mut_get_str(kval);
                    yyjson_mut_val *stv = yyjson_mut_is_obj(tval) ? yyjson_mut_obj_get(tval, "status") : NULL;
                    if (ks && stv && yyjson_mut_is_str(stv) &&
                        strcmp(yyjson_mut_get_str(stv), "inProgress") == 0 &&
                        !yyjson_mut_obj_get(new_ents, ks)) {
                        yyjson_mut_val *cp = yyjson_mut_val_mut_copy(s->state_doc, tval);
                        if (cp) {
                            yyjson_mut_obj_put(new_ents, yyjson_mut_strcpy(s->state_doc, ks), cp);
                            yyjson_mut_val *ent = yyjson_mut_arr_add_obj(s->state_doc, new_entries);
                            yyjson_mut_obj_add_strcpy(s->state_doc, ent, "key", ks);
                        }
                    }
                }
            }
            const char *nc = jstr(turns_res, "nextCursor");
            yyjson_mut_val *tp = yyjson_mut_obj(s->state_doc);
            yyjson_mut_obj_add_bool(s->state_doc, tp, "hasLoadedOldest", nc[0] == '\0');
            yyjson_mut_obj_put(root, yyjson_mut_str(s->state_doc, "turnsPagination"), tp);
        }
    }

    state_sync_requests_locked(cx, s);
    session_clear_dirty(s);
    session_set_live(cx, s, true);

    size_t olen = 0;
    char *ojson = session_build_open_json(cx, s, &olen);
    if (ojson) {
        if (!s->last_open_json || strcmp(s->last_open_json, ojson) != 0) {
            free(s->last_open_json);
            s->last_open_json = ojson;
            hub_broadcast_thread(cx->hub, "codex", s->id, ojson, olen);
        } else {
            free(ojson);
        }
    }
}

static void state_apply_appserver_event_locked(CodexEngine *cx, const AppSrvEventItem *ev) {
    if (!ev || !ev->doc) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(ev->doc);
    if (!root || !yyjson_is_obj(root)) {
        return;
    }

    if (ev->is_request) {
        yyjson_val *raw_id = yyjson_obj_get(root, "id");
        yyjson_val *params = yyjson_obj_get(root, "params");
        const char *tid = jstr(params, "threadId");
        char id_str[128];
        req_id_to_str(raw_id, id_str, sizeof(id_str));
        if (id_str[0] == '\0' || tid[0] == '\0') {
            return;
        }
        /* Store in cx->pending_reqs */
        PendingServerReq *pr = (PendingServerReq *)calloc(1, sizeof(PendingServerReq));
        if (pr) {
            snprintf(pr->req_id_str, sizeof(pr->req_id_str), "%s", id_str);
            snprintf(pr->thread_id, sizeof(pr->thread_id), "%s", tid);
            snprintf(pr->method, sizeof(pr->method), "%s", ev->method);
            size_t rlen = 0;
            char *rraw = yyjson_val_write(root, 0, &rlen);
            if (rraw) {
                pr->doc = yyjson_read(rraw, rlen, 0);
                free(rraw);
            }
            pr->next = cx->pending_reqs;
            cx->pending_reqs = pr;
        }
        for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
            if (strcmp(s->id, tid) == 0 && s->state_root) {
                state_sync_requests_locked(cx, s);
                s->dirty_meta = true;
                break;
            }
        }
        return;
    }

    /* ServerNotification */
    const char *method = ev->method;
    yyjson_val *p = root;

    if (strcmp(method, "serverRequest/resolved") == 0) {
        char rid_str[128];
        req_id_to_str(yyjson_obj_get(p, "requestId"), rid_str, sizeof(rid_str));
        if (rid_str[0] != '\0') {
            char affected_tid[128];
            affected_tid[0] = '\0';
            PendingServerReq **pp = &cx->pending_reqs;
            while (*pp) {
                if (strcmp((*pp)->req_id_str, rid_str) == 0) {
                    PendingServerReq *rm = *pp;
                    snprintf(affected_tid, sizeof(affected_tid), "%s", rm->thread_id);
                    *pp = rm->next;
                    yyjson_doc_free(rm->doc);
                    free(rm);
                    break;
                }
                pp = &(*pp)->next;
            }
            if (affected_tid[0] != '\0') {
                for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
                    if (strcmp(s->id, affected_tid) == 0 && s->state_root) {
                        state_sync_requests_locked(cx, s);
                        s->dirty_meta = true;
                        break;
                    }
                }
            }
        }
        return;
    }

    if (strcmp(method, "thread/archived") == 0 || strcmp(method, "thread/unarchived") == 0 ||
        strcmp(method, "thread/started") == 0 || strcmp(method, "thread/closed") == 0) {
        cx_request_list_refresh(cx);
    }

    const char *tid = jstr(p, "threadId");
    if (tid[0] == '\0') {
        yyjson_val *th = yyjson_obj_get(p, "thread");
        tid = jstr(th, "id");
    }
    if (tid[0] == '\0') {
        return;
    }

    CodexSession *s = NULL;
    for (CodexSession *cur = cx->sessions; cur != NULL; cur = cur->next) {
        if (strcmp(cur->id, tid) == 0) {
            s = cur;
            break;
        }
    }
    if (!s || !s->state_root || (s->transport != SESS_DAEMON_WS && s->transport != SESS_STDIO)) {
        return;
    }

    if (strcmp(method, "turn/started") == 0 || strcmp(method, "turn/completed") == 0) {
        state_put_appserver_turn_locked(s, yyjson_obj_get(p, "turn"));
        yyjson_mut_val *rt = yyjson_mut_obj(s->state_doc);
        if (rt) {
            yyjson_mut_obj_add_str(s->state_doc, rt, "type",
                                   strcmp(method, "turn/started") == 0 ? "active" : "idle");
            yyjson_mut_obj_put(s->state_root, yyjson_mut_str(s->state_doc, "threadRuntimeStatus"), rt);
        }
    } else if (strcmp(method, "item/started") == 0 || strcmp(method, "item/completed") == 0) {
        const char *turn_id = jstr(p, "turnId");
        yyjson_val *item = yyjson_obj_get(p, "item");
        yyjson_mut_val *ents = desktop_entities(s->state_root);
        yyjson_mut_val *turn = (ents && turn_id[0]) ? yyjson_mut_obj_get(ents, turn_id) : NULL;
        if (turn && yyjson_mut_is_obj(turn) && item && yyjson_is_obj(item)) {
            yyjson_mut_val *items = yyjson_mut_obj_get(turn, "items");
            if (!items || !yyjson_mut_is_arr(items)) {
                items = yyjson_mut_arr(s->state_doc);
                yyjson_mut_obj_put(turn, yyjson_mut_str(s->state_doc, "items"), items);
            }
            const char *iid = jstr(item, "id");
            yyjson_mut_val *icopy = yyjson_val_mut_copy(s->state_doc, item);
            if (icopy) {
                size_t found_idx = SIZE_MAX;
                size_t ii = 0;
                yyjson_mut_arr_iter iiter;
                yyjson_mut_arr_iter_init(items, &iiter);
                yyjson_mut_val *iv = NULL;
                while ((iv = yyjson_mut_arr_iter_next(&iiter)) != NULL) {
                    yyjson_mut_val *eid = yyjson_mut_is_obj(iv) ? yyjson_mut_obj_get(iv, "id") : NULL;
                    if (iid[0] && eid && yyjson_mut_is_str(eid) && strcmp(yyjson_mut_get_str(eid), iid) == 0) {
                        found_idx = ii;
                        break;
                    }
                    ii++;
                }
                if (found_idx != SIZE_MAX) {
                    (void)yyjson_mut_arr_replace(items, found_idx, icopy);
                } else {
                    found_idx = yyjson_mut_arr_size(items);
                    (void)yyjson_mut_arr_append(items, icopy);
                }
                DirtyTurn *dt = session_dirty_for(s, turn_id);
                dirty_add_item_idx(dt, found_idx);
                s->dirty_meta = true;
                s->patch_count++;
            }
        }
    } else if (strcmp(method, "item/agentMessage/delta") == 0 ||
               strcmp(method, "item/commandExecution/outputDelta") == 0 ||
               strcmp(method, "item/reasoning/summaryTextDelta") == 0 ||
               strcmp(method, "item/reasoning/summaryPartAdded") == 0 ||
               strcmp(method, "item/fileChange/outputDelta") == 0) {
        const char *turn_id = jstr(p, "turnId");
        const char *item_id = jstr(p, "itemId");
        const char *delta = jstr(p, "delta");
        yyjson_mut_val *ents = desktop_entities(s->state_root);
        yyjson_mut_val *turn = (ents && turn_id[0]) ? yyjson_mut_obj_get(ents, turn_id) : NULL;
        yyjson_mut_val *items = (turn && yyjson_mut_is_obj(turn)) ? yyjson_mut_obj_get(turn, "items") : NULL;
        if (items && yyjson_mut_is_arr(items)) {
            size_t ii = 0;
            yyjson_mut_arr_iter iiter;
            yyjson_mut_arr_iter_init(items, &iiter);
            yyjson_mut_val *iv = NULL;
            while ((iv = yyjson_mut_arr_iter_next(&iiter)) != NULL) {
                yyjson_mut_val *eid = yyjson_mut_is_obj(iv) ? yyjson_mut_obj_get(iv, "id") : NULL;
                if (!eid || !yyjson_mut_is_str(eid) || strcmp(yyjson_mut_get_str(eid), item_id) != 0) {
                    ii++;
                    continue;
                }
                if (strcmp(method, "item/agentMessage/delta") == 0) {
                    yyjson_mut_val *tv = yyjson_mut_obj_get(iv, "text");
                    const char *old = (tv && yyjson_mut_is_str(tv)) ? yyjson_mut_get_str(tv) : "";
                    StrBuf nb;
                    strbuf_init(&nb);
                    strbuf_append_str(&nb, old);
                    strbuf_append_str(&nb, delta);
                    yyjson_mut_obj_put(iv, yyjson_mut_str(s->state_doc, "text"),
                                       yyjson_mut_strcpy(s->state_doc, nb.data ? nb.data : ""));
                    strbuf_free(&nb);
                } else if (strcmp(method, "item/commandExecution/outputDelta") == 0) {
                    yyjson_mut_val *ov = yyjson_mut_obj_get(iv, "aggregatedOutput");
                    const char *old = (ov && yyjson_mut_is_str(ov)) ? yyjson_mut_get_str(ov) : "";
                    StrBuf nb;
                    strbuf_init(&nb);
                    strbuf_append_str(&nb, old);
                    strbuf_append_str(&nb, delta);
                    char *clipped = clip_tail(nb.data ? nb.data : "", 1500);
                    yyjson_mut_obj_put(iv, yyjson_mut_str(s->state_doc, "aggregatedOutput"),
                                       yyjson_mut_strcpy(s->state_doc, clipped ? clipped : ""));
                    free(clipped);
                    strbuf_free(&nb);
                } else if (strcmp(method, "item/fileChange/outputDelta") == 0) {
                    yyjson_mut_val *dv = yyjson_mut_obj_get(iv, "output");
                    const char *old = (dv && yyjson_mut_is_str(dv)) ? yyjson_mut_get_str(dv) : "";
                    StrBuf nb;
                    strbuf_init(&nb);
                    strbuf_append_str(&nb, old);
                    strbuf_append_str(&nb, delta);
                    char *clipped = clip_head(nb.data ? nb.data : "", 4000);
                    yyjson_mut_obj_put(iv, yyjson_mut_str(s->state_doc, "output"),
                                       yyjson_mut_strcpy(s->state_doc, clipped ? clipped : ""));
                    free(clipped);
                    strbuf_free(&nb);
                } else {
                    yyjson_val *sidx_v = yyjson_obj_get(p, "summaryIndex");
                    int64_t sidx = (sidx_v && yyjson_is_int(sidx_v)) ? yyjson_get_sint(sidx_v) : 0;
                    if (sidx >= 0 && sidx <= 100) {
                        yyjson_mut_val *sum = yyjson_mut_obj_get(iv, "summary");
                        if (!sum || !yyjson_mut_is_arr(sum)) {
                            sum = yyjson_mut_arr(s->state_doc);
                            yyjson_mut_obj_put(iv, yyjson_mut_str(s->state_doc, "summary"), sum);
                        }
                        while (yyjson_mut_arr_size(sum) <= (size_t)sidx) {
                            yyjson_mut_arr_add_str(s->state_doc, sum, "");
                        }
                        yyjson_mut_val *cur = yyjson_mut_arr_get(sum, (size_t)sidx);
                        const char *old = (cur && yyjson_mut_is_str(cur)) ? yyjson_mut_get_str(cur) : "";
                        StrBuf nb;
                        strbuf_init(&nb);
                        strbuf_append_str(&nb, old);
                        strbuf_append_str(&nb, delta);
                        (void)yyjson_mut_arr_replace(sum, (size_t)sidx,
                                                     yyjson_mut_strcpy(s->state_doc, nb.data ? nb.data : ""));
                        strbuf_free(&nb);
                    }
                }
                DirtyTurn *dt = session_dirty_for(s, turn_id);
                dirty_add_item_idx(dt, ii);
                s->patch_count++;
                break;
            }
        }
    } else if (strcmp(method, "turn/diff/updated") == 0) {
        const char *turn_id = jstr(p, "turnId");
        yyjson_mut_val *ents = desktop_entities(s->state_root);
        yyjson_mut_val *turn = (ents && turn_id[0]) ? yyjson_mut_obj_get(ents, turn_id) : NULL;
        if (turn && yyjson_mut_is_obj(turn)) {
            yyjson_mut_val *old_diff = yyjson_mut_obj_get(turn, "diff");
            bool had_diff = (old_diff && yyjson_mut_is_str(old_diff) && yyjson_mut_get_len(old_diff) > 0);
            char *clipped = clip_head(jstr(p, "diff"), MAX_DIFF_WIRE);
            bool now_has_diff = (clipped && clipped[0] != '\0');
            yyjson_mut_obj_put(turn, yyjson_mut_str(s->state_doc, "diff"),
                               yyjson_mut_strcpy(s->state_doc, clipped ? clipped : ""));
            free(clipped);
            DirtyTurn *dt = session_dirty_for(s, turn_id);
            if (dt) {
                dt->head_dirty = true;
                if (!had_diff && now_has_diff) {
                    dt->full_turn = true;
                }
            }
            s->patch_count++;
        }
    } else if (strcmp(method, "thread/tokenUsage/updated") == 0) {
        yyjson_val *tu = yyjson_obj_get(p, "tokenUsage");
        if (tu && yyjson_is_obj(tu)) {
            yyjson_mut_obj_put(s->state_root, yyjson_mut_str(s->state_doc, "latestTokenUsageInfo"),
                               yyjson_val_mut_copy(s->state_doc, tu));
            s->dirty_meta = true;
        }
    } else if (strcmp(method, "thread/status/changed") == 0) {
        yyjson_val *st = yyjson_obj_get(p, "status");
        if (st && yyjson_is_obj(st)) {
            yyjson_mut_obj_put(s->state_root, yyjson_mut_str(s->state_doc, "threadRuntimeStatus"),
                               yyjson_val_mut_copy(s->state_doc, st));
            s->dirty_meta = true;
        }
    } else if (strcmp(method, "thread/name/updated") == 0) {
        const char *nm = jstr(p, "threadName");
        if (nm[0] != '\0') {
            yyjson_mut_obj_put(s->state_root, yyjson_mut_str(s->state_doc, "title"),
                               yyjson_mut_strcpy(s->state_doc, nm));
            s->dirty_meta = true;
            cx_request_list_refresh(cx);
        }
    } else if (strcmp(method, "thread/settings/updated") == 0) {
        yyjson_val *ts = yyjson_obj_get(p, "threadSettings");
        if (ts && yyjson_is_obj(ts)) {
            yyjson_mut_obj_put(s->state_root, yyjson_mut_str(s->state_doc, "latestThreadSettings"),
                               yyjson_val_mut_copy(s->state_doc, ts));
            s->dirty_meta = true;
        }
    }

    if (s->patch_count >= IMMER_COMPACT_INTERVAL) {
        yyjson_mut_doc *compacted = immer_compact(s->state_doc);
        if (compacted) {
            s->state_doc = compacted;
            s->state_root = yyjson_mut_doc_get_root(compacted);
            s->patch_count = 0;
        }
    }
}

/* ============================================================================
 * AppServer Callbacks -> Session Queue (non-blocking on reader thread)
 * ============================================================================ */

static void on_appserver_notify(void *ctx, const char *method, yyjson_val *params) {
    CodexEngine *cx = (CodexEngine *)ctx;
    if (!cx || !method || cx_is_stopping(cx)) {
        return;
    }
    yyjson_doc *pdoc = NULL;
    if (params) {
        size_t plen = 0;
        char *praw = yyjson_val_write(params, 0, &plen);
        if (praw) {
            pdoc = yyjson_read(praw, plen, 0);
            free(praw);
        }
    } else {
        pdoc = yyjson_read("{}", 2, 0);
    }
    if (!pdoc) {
        return;
    }

    pthread_mutex_lock(&cx->session_mu);
    if (cx->as_q_count >= 4096) {
        pthread_mutex_unlock(&cx->session_mu);
        yyjson_doc_free(pdoc);
        return;
    }
    AppSrvEventItem *ev = (AppSrvEventItem *)calloc(1, sizeof(AppSrvEventItem));
    if (!ev) {
        pthread_mutex_unlock(&cx->session_mu);
        yyjson_doc_free(pdoc);
        return;
    }
    ev->is_request = false;
    snprintf(ev->method, sizeof(ev->method), "%s", method);
    ev->doc = pdoc;
    if (cx->as_q_tail) {
        cx->as_q_tail->next = ev;
    } else {
        cx->as_q_head = ev;
    }
    cx->as_q_tail = ev;
    cx->as_q_count++;
    pthread_cond_signal(&cx->session_cv);
    pthread_mutex_unlock(&cx->session_mu);
}

static void on_appserver_request(void *ctx, yyjson_val *raw_id, const char *method, yyjson_val *params) {
    CodexEngine *cx = (CodexEngine *)ctx;
    if (!cx || !raw_id || !method || cx_is_stopping(cx)) {
        return;
    }
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (!mdoc) {
        return;
    }
    yyjson_mut_val *mr = yyjson_mut_obj(mdoc);
    yyjson_mut_doc_set_root(mdoc, mr);
    yyjson_mut_obj_add_val(mdoc, mr, "id", yyjson_val_mut_copy(mdoc, raw_id));
    yyjson_mut_obj_add_strcpy(mdoc, mr, "method", method);
    if (params) {
        yyjson_mut_obj_add_val(mdoc, mr, "params", yyjson_val_mut_copy(mdoc, params));
    } else {
        (void)yyjson_mut_obj_add_obj(mdoc, mr, "params");
    }
    size_t jlen = 0;
    char *jstr_buf = yyjson_mut_to_str(mdoc, &jlen);
    yyjson_mut_doc_free(mdoc);
    if (!jstr_buf) {
        return;
    }
    yyjson_doc *pdoc = yyjson_read(jstr_buf, jlen, 0);
    free(jstr_buf);
    if (!pdoc) {
        return;
    }

    pthread_mutex_lock(&cx->session_mu);
    AppSrvEventItem *ev = (AppSrvEventItem *)calloc(1, sizeof(AppSrvEventItem));
    if (!ev) {
        pthread_mutex_unlock(&cx->session_mu);
        yyjson_doc_free(pdoc);
        return;
    }
    ev->is_request = true;
    snprintf(ev->method, sizeof(ev->method), "%s", method);
    ev->doc = pdoc;
    if (cx->as_q_tail) {
        cx->as_q_tail->next = ev;
    } else {
        cx->as_q_head = ev;
    }
    cx->as_q_tail = ev;
    cx->as_q_count++;
    pthread_cond_signal(&cx->session_cv);
    pthread_mutex_unlock(&cx->session_mu);
}

static void on_appserver_reset(void *ctx, AppServerMode old_mode) {
    CodexEngine *cx = (CodexEngine *)ctx;
    if (!cx) {
        return;
    }
    pthread_mutex_lock(&cx->session_mu);
    cx->as_reset_pending = true;
    cx->as_reset_mode = old_mode;
    pthread_cond_signal(&cx->session_cv);
    pthread_mutex_unlock(&cx->session_mu);
}

/* ============================================================================
 * Legacy IPC Follow / Unfollow / Drop-Live + Async Unsubscribe
 * ============================================================================ */

typedef struct UnsubJob {
    CodexEngine *cx;
    char thread_id[128];
} UnsubJob;

static void *appserver_unsub_thread_main(void *arg) {
    UnsubJob *job = (UnsubJob *)arg;
    CodexEngine *cx = job->cx;
    if (cx->app_server && codex_appserver_mode(cx->app_server) != APPSRV_NONE && !cx_is_stopping(cx)) {
        yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
        if (pdoc) {
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_strcpy(pdoc, p, "threadId", job->thread_id);
            AppServerResponse resp;
            (void)codex_appserver_call(cx->app_server, "thread/unsubscribe", p, 5000, &resp);
            appserver_response_free(&resp);
            yyjson_mut_doc_free(pdoc);
        }
    }
    free(job);
    cx_job_leave(cx);
    return NULL;
}

static void session_purge_pending_reqs_locked(CodexEngine *cx, const char *thread_id) {
    if (!cx || !thread_id || thread_id[0] == '\0') {
        return;
    }
    PendingServerReq **pp = &cx->pending_reqs;
    while (*pp) {
        if (strcmp((*pp)->thread_id, thread_id) == 0) {
            PendingServerReq *rm = *pp;
            *pp = rm->next;
            yyjson_doc_free(rm->doc);
            free(rm);
        } else {
            pp = &(*pp)->next;
        }
    }
}

static void session_unfollow_locked(CodexEngine *cx, CodexSession *s) {
    session_purge_pending_reqs_locked(cx, s->id);
    if (s->transport == SESS_DAEMON_WS || s->transport == SESS_STDIO) {
        if (!cx_is_stopping(cx)) {
            UnsubJob *job = (UnsubJob *)calloc(1, sizeof(UnsubJob));
            if (job) {
                job->cx = cx;
                snprintf(job->thread_id, sizeof(job->thread_id), "%s", s->id);
                cx_job_enter(cx);
                pthread_t tid;
                if (pthread_create(&tid, NULL, appserver_unsub_thread_main, job) == 0) {
                    (void)pthread_detach(tid);
                } else {
                    cx_job_leave(cx);
                    free(job);
                }
            }
        }
        s->transport = SESS_TAIL;
    } else if (s->owner[0] != '\0' && s->following && cx->ipc) {
        yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
        if (pdoc) {
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", s->id);
            yyjson_mut_obj_add_str(pdoc, p, "hostId", "local");
            yyjson_mut_obj_add_bool(pdoc, p, "following", false);
            const char *targets[1] = {s->owner};
            (void)ipc_broadcast(cx->ipc, "thread-stream-following-changed", p, targets, 1);
            yyjson_mut_doc_free(pdoc);
        }
    }
    s->following = false;
    s->awaiting_snapshot = false;
}

static void session_follow_locked(CodexEngine *cx, CodexSession *s, const char *owner) {
    uint64_t now = monotonic_ms();
    if (strcmp(s->owner, owner) == 0 && s->awaiting_snapshot && (now - s->follow_at_ms) < (uint64_t)IPC_TIMEOUT_MS) {
        return;
    }
    if (s->owner[0] != '\0' && strcmp(s->owner, owner) != 0) {
        session_unfollow_locked(cx, s);
        if (s->state_doc) {
            yyjson_mut_doc_free(s->state_doc);
            s->state_doc = NULL;
            s->state_root = NULL;
        }
        free(s->last_open_json);
        s->last_open_json = NULL;
        s->revision = -1;
        s->snapshot_min_rev = 0;
        session_set_live(cx, s, false);
    }
    s->transport = SESS_LEGACY_IPC;
    snprintf(s->owner, sizeof(s->owner), "%s", owner);
    s->connecting = false;
    s->following = true;
    s->awaiting_snapshot = true;
    s->follow_at_ms = now;

    if (cx->ipc) {
        yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
        if (pdoc) {
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", s->id);
            yyjson_mut_obj_add_str(pdoc, p, "hostId", "local");
            yyjson_mut_obj_add_bool(pdoc, p, "following", true);
            const char *targets[1] = {s->owner};
            if (ipc_broadcast(cx->ipc, "thread-stream-following-changed", p, targets, 1) != STATUS_OK) {
                s->following = false;
                s->awaiting_snapshot = false;
            }
            yyjson_mut_doc_free(pdoc);
        }
    }
    session_send_meta_if_changed(cx, s);
}

static void session_drop_live_locked(CodexEngine *cx, CodexSession *s) {
    if (!s->state_root && s->owner[0] == '\0') {
        return;
    }
    s->transport = SESS_TAIL;
    s->owner[0] = '\0';
    if (s->state_doc) {
        yyjson_mut_doc_free(s->state_doc);
        s->state_doc = NULL;
        s->state_root = NULL;
    }
    free(s->last_open_json);
    s->last_open_json = NULL;
    s->following = false;
    s->awaiting_snapshot = false;
    s->snapshot_min_rev = 0;
    session_set_live(cx, s, false);
    if (s->rv) {
        (void)rollout_load(s->rv);
    }
    size_t olen = 0;
    char *ojson = session_build_open_json(cx, s, &olen);
    if (ojson) {
        hub_broadcast_thread(cx->hub, "codex", s->id, ojson, olen);
        free(ojson);
    }
}

/* ============================================================================
 * 3-Tier Attach Helper (Tier 1 Daemon WS -> Tier 2 Legacy IPC -> Tier 3 Stdio)
 * ============================================================================ */

static CodexSession *ensure_session_locked(CodexEngine *cx,
                                             const char *id,
                                             const ThreadInfo *hint);

static bool appserver_resume_and_load(CodexEngine *cx,
                                      const char *thread_id,
                                      size_t window,
                                      SessionTransport transport,
                                      char *err_buf,
                                      size_t err_cap) {
    yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
    if (!pdoc) {
        snprintf(err_buf, err_cap, "out of memory");
        return false;
    }
    yyjson_mut_val *p = yyjson_mut_obj(pdoc);
    yyjson_mut_doc_set_root(pdoc, p);
    yyjson_mut_obj_add_strcpy(pdoc, p, "threadId", thread_id);
    yyjson_mut_obj_add_bool(pdoc, p, "excludeTurns", true);

    AppServerResponse res_resp;
    RelayStatus st = codex_appserver_call(cx->app_server, "thread/resume", p, APPSRV_RPC_TIMEOUT_MS, &res_resp);
    yyjson_mut_doc_free(pdoc);
    if (st != STATUS_OK) {
        snprintf(err_buf, err_cap, "%s", res_resp.error_msg[0] ? res_resp.error_msg : "thread/resume failed");
        appserver_response_free(&res_resp);
        return false;
    }

    yyjson_mut_doc *tdoc = yyjson_mut_doc_new(NULL);
    AppServerResponse turns_resp;
    memset(&turns_resp, 0, sizeof(turns_resp));
    if (tdoc) {
        yyjson_mut_val *tp = yyjson_mut_obj(tdoc);
        yyjson_mut_doc_set_root(tdoc, tp);
        yyjson_mut_obj_add_strcpy(tdoc, tp, "threadId", thread_id);
        yyjson_mut_obj_add_uint(tdoc, tp, "limit", (uint64_t)(window > 0 ? window : WINDOW_TURNS));
        yyjson_mut_obj_add_str(tdoc, tp, "sortDirection", "desc");
        yyjson_mut_obj_add_str(tdoc, tp, "itemsView", "full");
        (void)codex_appserver_call(cx->app_server, "thread/turns/list", tp, APPSRV_RPC_TIMEOUT_MS, &turns_resp);
        yyjson_mut_doc_free(tdoc);
    }

    pthread_mutex_lock(&cx->session_mu);
    CodexSession *s = ensure_session_locked(cx, thread_id, NULL);
    if (s) {
        state_apply_resume_result_locked(cx, s, transport, res_resp.result,
                                         turns_resp.ok ? turns_resp.result : NULL);
    }
    pthread_mutex_unlock(&cx->session_mu);

    appserver_response_free(&turns_resp);
    appserver_response_free(&res_resp);
    return true;
}

typedef struct TryFollowJob {
    CodexEngine *cx;
    char thread_id[128];
    size_t window;
} TryFollowJob;

static void *try_follow_thread_main(void *arg) {
    TryFollowJob *job = (TryFollowJob *)arg;
    CodexEngine *cx = job->cx;

    if (cx_is_stopping(cx)) {
        goto done_clear;
    }

    /* Tier 1: Prefer shared local daemon over UDS WebSocket when available */
    if (cx->app_server) {
        if (codex_appserver_mode(cx->app_server) == APPSRV_NONE &&
            codex_appserver_daemon_socket_exists(cx->app_server)) {
            (void)codex_appserver_connect_daemon(cx->app_server);
        }
        if (codex_appserver_mode(cx->app_server) == APPSRV_DAEMON_WS) {
            char err_buf[256];
            err_buf[0] = '\0';
            if (appserver_resume_and_load(cx, job->thread_id, job->window,
                                          SESS_DAEMON_WS, err_buf, sizeof(err_buf))) {
                goto done_clear;
            }
        }
    }

    /* Tier 2: Legacy Desktop ipc.sock only if connected and owner responds */
    char owner[128];
    owner[0] = '\0';
    if (cx->ipc && ipc_connected(cx->ipc) && !cx_is_stopping(cx)) {
        yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
        if (pdoc) {
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_str(pdoc, p, "hostId", "local");
            yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", job->thread_id);
            IpcResponse resp;
            if (ipc_request(cx->ipc, "thread-owner-discovery", p, NULL, 1500, -1, &resp) == STATUS_OK &&
                resp.handled_by[0] != '\0') {
                snprintf(owner, sizeof(owner), "%s", resp.handled_by);
            }
            ipc_response_free(&resp);
            yyjson_mut_doc_free(pdoc);
        }
    }

    pthread_mutex_lock(&cx->session_mu);
    for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
        if (strcmp(s->id, job->thread_id) == 0) {
            s->try_follow_in_flight = false;
            if (owner[0] != '\0') {
                if (!(strcmp(s->owner, owner) == 0 && s->following && s->state_root && !s->awaiting_snapshot)) {
                    session_follow_locked(cx, s, owner);
                }
            } else if (s->connecting) {
                s->connecting = false;
                s->pending_send_meta = true;
            }
            pthread_cond_signal(&cx->session_cv);
            break;
        }
    }
    pthread_mutex_unlock(&cx->session_mu);
    free(job);
    cx_job_leave(cx);
    return NULL;

done_clear:
    pthread_mutex_lock(&cx->session_mu);
    for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
        if (strcmp(s->id, job->thread_id) == 0) {
            s->try_follow_in_flight = false;
            if (s->connecting && !s->state_root) {
                s->connecting = false;
                s->pending_send_meta = true;
            }
            pthread_cond_signal(&cx->session_cv);
            break;
        }
    }
    pthread_mutex_unlock(&cx->session_mu);
    free(job);
    cx_job_leave(cx);
    return NULL;
}

static void session_kick_try_follow_locked(CodexEngine *cx, CodexSession *s) {
    if (s->try_follow_in_flight || cx_is_stopping(cx)) {
        return;
    }
    s->last_try_ms = monotonic_ms();
    bool has_daemon = cx->app_server &&
                      (codex_appserver_mode(cx->app_server) == APPSRV_DAEMON_WS ||
                       codex_appserver_daemon_socket_exists(cx->app_server));
    bool has_ipc = cx->ipc && ipc_connected(cx->ipc);
    if (!has_daemon && !has_ipc) {
        if (s->connecting) {
            s->connecting = false;
            s->pending_send_meta = true;
        }
        return;
    }
    TryFollowJob *job = (TryFollowJob *)calloc(1, sizeof(TryFollowJob));
    if (!job) {
        return;
    }
    job->cx = cx;
    snprintf(job->thread_id, sizeof(job->thread_id), "%s", s->id);
    job->window = s->window;
    s->try_follow_in_flight = true;
    cx_job_enter(cx);
    pthread_t tid;
    if (pthread_create(&tid, NULL, try_follow_thread_main, job) == 0) {
        (void)pthread_detach(tid);
    } else {
        s->try_follow_in_flight = false;
        cx_job_leave(cx);
        free(job);
    }
}

static void session_mark_dirty(CodexSession *s, yyjson_val *patch_obj) {
    yyjson_val *path = yyjson_obj_get(patch_obj, "path");
    yyjson_val *opv = yyjson_obj_get(patch_obj, "op");
    const char *op = (opv && yyjson_is_str(opv)) ? yyjson_get_str(opv) : "";
    size_t plen = (path && yyjson_is_arr(path)) ? yyjson_arr_size(path) : 0;
    if (plen == 0) {
        s->dirty_ord = true;
        return;
    }
    char seg[6][128];
    size_t nseg = (plen < 6) ? plen : 6;
    for (size_t i = 0; i < nseg; i++) {
        size_t klen = 0;
        int64_t idx = -1;
        bool num = false;
        if (!immer_path_key(yyjson_arr_get(path, i), seg[i], sizeof(seg[i]), &klen, &idx, &num)) {
            seg[i][0] = '\0';
        }
    }
    if (strcmp(seg[0], "turnHistory") != 0) {
        s->dirty_meta = true;
        return;
    }
    if (plen >= 4 && strcmp(seg[1], "history") == 0 && strcmp(seg[2], "entitiesByKey") == 0) {
        const char *key = seg[3];
        s->dirty_meta = true;
        DirtyTurn *dt = session_dirty_for(s, key);
        if (!dt) {
            s->dirty_ord = true;
            return;
        }
        if (plen == 4) {
            dt->full_turn = true;
            s->dirty_ord = true;
        } else if (strcmp(seg[4], "items") != 0) {
            dt->head_dirty = true;
            if (strcmp(seg[4], "diff") == 0) {
                dt->full_turn = true;
            }
        } else if (plen == 5) {
            dt->full_turn = true;
        } else {
            char *end = NULL;
            long idx = strtol(seg[5], &end, 10);
            if (!end || *end != '\0' || idx < 0 || (plen == 6 && strcmp(op, "remove") == 0)) {
                dt->full_turn = true;
                return;
            }
            if (plen == 6 && strcmp(op, "add") == 0) {
                yyjson_mut_val *ents = desktop_entities(s->state_root);
                yyjson_mut_val *t = ents ? yyjson_mut_obj_get(ents, key) : NULL;
                yyjson_mut_val *items = (t && yyjson_mut_is_obj(t)) ? yyjson_mut_obj_get(t, "items") : NULL;
                size_t icnt = (items && yyjson_mut_is_arr(items)) ? yyjson_mut_arr_size(items) : 0;
                if (icnt == 0 || (size_t)idx != icnt - 1) {
                    dt->full_turn = true;
                    return;
                }
            }
            dirty_add_item_idx(dt, (size_t)idx);
        }
        return;
    }
    s->dirty_ord = true;
}

static void session_apply_ipc_frame_locked(CodexEngine *cx,
                                           CodexSession *s,
                                           const char *method,
                                           const char *source_client_id,
                                           yyjson_val *params) {
    if (strcmp(method, "thread-stream-state-changed") != 0 || !params || !yyjson_is_obj(params)) {
        return;
    }
    if (s->transport == SESS_DAEMON_WS || s->transport == SESS_STDIO) {
        return;
    }
    yyjson_val *ch = yyjson_obj_get(params, "change");
    if (!ch || !yyjson_is_obj(ch)) {
        return;
    }
    const char *ctype = jstr(ch, "type");
    int64_t rev = 0;
    yyjson_val *revv = yyjson_obj_get(ch, "revision");
    if (revv && yyjson_is_int(revv)) {
        rev = yyjson_get_sint(revv);
    }

    if (strcmp(ctype, "snapshot") == 0) {
        if (s->owner[0] != '\0' && strcmp(source_client_id, s->owner) != 0) {
            return;
        }
        if (rev < s->snapshot_min_rev || (s->state_root && rev < s->revision)) {
            return;
        }
        yyjson_val *st_val = yyjson_obj_get(ch, "conversationState");
        if (!st_val || !yyjson_is_obj(st_val)) {
            return;
        }
        yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
        if (!mdoc) {
            return;
        }
        yyjson_mut_val *mroot = yyjson_val_mut_copy(mdoc, st_val);
        if (!mroot) {
            yyjson_mut_doc_free(mdoc);
            return;
        }
        yyjson_mut_doc_set_root(mdoc, mroot);
        if (s->state_doc) {
            yyjson_mut_doc_free(s->state_doc);
        }
        s->transport = SESS_LEGACY_IPC;
        s->state_doc = mdoc;
        s->state_root = mroot;
        s->patch_count = 0;
        snprintf(s->owner, sizeof(s->owner), "%s", source_client_id);
        s->revision = rev;
        s->awaiting_snapshot = false;
        s->snapshot_min_rev = 0;
        session_clear_dirty(s);
        session_set_live(cx, s, true);

        size_t olen = 0;
        char *ojson = session_build_open_json(cx, s, &olen);
        if (ojson) {
            if (!s->last_open_json || strcmp(s->last_open_json, ojson) != 0) {
                free(s->last_open_json);
                s->last_open_json = ojson;
                hub_broadcast_thread(cx->hub, "codex", s->id, ojson, olen);
            } else {
                free(ojson);
            }
        }
    } else if (strcmp(ctype, "patches") == 0) {
        if (!s->state_root || strcmp(source_client_id, s->owner) != 0) {
            return;
        }
        if (rev <= s->revision || s->awaiting_snapshot) {
            return;
        }
        int64_t base_rev = 0;
        yyjson_val *brev = yyjson_obj_get(ch, "baseRevision");
        if (brev && yyjson_is_int(brev)) {
            base_rev = yyjson_get_sint(brev);
        }
        if (base_rev != s->revision) {
            s->snapshot_min_rev = rev;
            session_follow_locked(cx, s, s->owner);
            return;
        }
        yyjson_val *patches = yyjson_obj_get(ch, "patches");
        if (!patches || !yyjson_is_arr(patches)) {
            return;
        }
        size_t pi = 0;
        size_t pmax = 0;
        yyjson_val *pt = NULL;
        yyjson_arr_foreach(patches, pi, pmax, pt) {
            if (!immer_apply_patch(s->state_doc, &s->state_root, pt)) {
                session_follow_locked(cx, s, s->owner);
                return;
            }
            session_mark_dirty(s, pt);
            s->patch_count++;
        }
        s->revision = rev;
        if (s->patch_count >= IMMER_COMPACT_INTERVAL) {
            yyjson_mut_doc *compacted = immer_compact(s->state_doc);
            if (compacted) {
                s->state_doc = compacted;
                s->state_root = yyjson_mut_doc_get_root(compacted);
                s->patch_count = 0;
            }
        }
    }
}

static void session_flush_locked(CodexEngine *cx, CodexSession *s) {
    if (!s->state_root) {
        return;
    }
    if (!s->dirty_ord && !s->dirty_meta && s->dirty_count == 0) {
        return;
    }
    free(s->last_open_json);
    s->last_open_json = NULL;

    if (s->dirty_ord) {
        char **keys = NULL;
        size_t kcount = 0;
        (void)desktop_turn_order(s->state_root, &keys, &kcount);
        bool prefix_ok = false;
        size_t start = 0;
        if (kcount >= s->sent_key_count) {
            start = kcount - s->sent_key_count;
            if (s->sent_key_count == 0) {
                prefix_ok = true;
                start = kcount;
            } else {
                for (size_t cand = 0; cand + s->sent_key_count <= kcount; cand++) {
                    bool eq = true;
                    for (size_t i = 0; i < s->sent_key_count; i++) {
                        if (strcmp(s->sent_keys[i], keys[cand + i]) != 0) {
                            eq = false;
                            break;
                        }
                    }
                    if (eq) {
                        prefix_ok = true;
                        start = cand;
                        break;
                    }
                }
            }
        }
        if (!prefix_ok) {
            string_list_free(keys, kcount);
            session_clear_dirty(s);
            size_t olen = 0;
            char *ojson = session_build_open_json(cx, s, &olen);
            if (ojson) {
                s->last_open_json = ojson;
                hub_broadcast_thread(cx->hub, "codex", s->id, ojson, olen);
            }
            return;
        }
        for (size_t i = start + s->sent_key_count; i < kcount; i++) {
            char **grown = (char **)realloc(s->sent_keys, (s->sent_key_count + 1) * sizeof(char *));
            if (grown) {
                s->sent_keys = grown;
                s->sent_keys[s->sent_key_count++] = cx_dup(keys[i]);
            }
            DirtyTurn *dt = session_dirty_for(s, keys[i]);
            if (dt) {
                dt->full_turn = true;
            }
        }
        string_list_free(keys, kcount);
    }

    yyjson_mut_val *ents = desktop_entities(s->state_root);
    for (size_t i = 0; i < s->sent_key_count; i++) {
        const char *key = s->sent_keys[i];
        DirtyTurn *dt = NULL;
        for (size_t j = 0; j < s->dirty_count; j++) {
            if (strcmp(s->dirty[j].key, key) == 0) {
                dt = &s->dirty[j];
                break;
            }
        }
        if (!dt) {
            continue;
        }
        yyjson_mut_val *raw_t = ents ? yyjson_mut_obj_get(ents, key) : NULL;
        if (dt->full_turn) {
            Turn t;
            desktop_turn_from_mut(key, raw_t, cx->cfg.home_dir, &t);
            yyjson_mut_doc *tdoc = yyjson_mut_doc_new(NULL);
            if (tdoc) {
                yyjson_mut_val *tr = yyjson_mut_obj(tdoc);
                yyjson_mut_doc_set_root(tdoc, tr);
                yyjson_mut_obj_add_str(tdoc, tr, "t", "turn");
                yyjson_mut_obj_add_strcpy(tdoc, tr, "id", s->id);
                yyjson_mut_obj_add_val(tdoc, tr, "turn", rollout_turn_to_yyjson(tdoc, &t));
                size_t tlen = 0;
                char *tjson = yyjson_mut_to_str(tdoc, &tlen);
                yyjson_mut_doc_free(tdoc);
                if (tjson) {
                    hub_broadcast_thread(cx->hub, "codex", s->id, tjson, tlen);
                    free(tjson);
                }
            }
            rollout_turn_free(&t);
            continue;
        }
        if (dt->head_dirty) {
            Turn t;
            desktop_turn_from_mut(key, raw_t, cx->cfg.home_dir, &t);
            yyjson_mut_doc *hdoc = yyjson_mut_doc_new(NULL);
            if (hdoc) {
                yyjson_mut_val *hr = yyjson_mut_obj(hdoc);
                yyjson_mut_doc_set_root(hdoc, hr);
                yyjson_mut_obj_add_str(hdoc, hr, "t", "head");
                yyjson_mut_obj_add_strcpy(hdoc, hr, "id", s->id);
                yyjson_mut_obj_add_strcpy(hdoc, hr, "key", key);
                yyjson_mut_obj_add_strcpy(hdoc, hr, "status", t.status ? t.status : "");
                yyjson_mut_obj_add_sint(hdoc, hr, "durationMs", t.duration_ms);
                yyjson_mut_obj_add_strcpy(hdoc, hr, "error", t.error ? t.error : "");
                yyjson_mut_obj_add_bool(hdoc, hr, "hasDiff", t.has_diff);
                size_t hlen = 0;
                char *hjson = yyjson_mut_to_str(hdoc, &hlen);
                yyjson_mut_doc_free(hdoc);
                if (hjson) {
                    hub_broadcast_thread(cx->hub, "codex", s->id, hjson, hlen);
                    free(hjson);
                }
            }
            rollout_turn_free(&t);
        }
        if (dt->dirty_item_count > 0 && raw_t && yyjson_mut_is_obj(raw_t)) {
            yyjson_mut_val *items = yyjson_mut_obj_get(raw_t, "items");
            size_t icnt = (items && yyjson_mut_is_arr(items)) ? yyjson_mut_arr_size(items) : 0;
            for (size_t k = 0; k < dt->dirty_item_count; k++) {
                size_t idx = dt->dirty_items[k];
                if (idx >= icnt) {
                    continue;
                }
                TurnItem it;
                desktop_item_from_mut(yyjson_mut_arr_get(items, idx), cx->cfg.home_dir, &it);
                yyjson_mut_doc *idoc = yyjson_mut_doc_new(NULL);
                if (idoc) {
                    yyjson_mut_val *ir = yyjson_mut_obj(idoc);
                    yyjson_mut_doc_set_root(idoc, ir);
                    yyjson_mut_obj_add_str(idoc, ir, "t", "item");
                    yyjson_mut_obj_add_strcpy(idoc, ir, "id", s->id);
                    yyjson_mut_obj_add_strcpy(idoc, ir, "key", key);
                    yyjson_mut_obj_add_uint(idoc, ir, "idx", (uint64_t)idx);
                    yyjson_mut_obj_add_val(idoc, ir, "item", turn_item_to_yyjson(idoc, &it));
                    size_t ilen = 0;
                    char *ijson = yyjson_mut_to_str(idoc, &ilen);
                    yyjson_mut_doc_free(idoc);
                    if (ijson) {
                        hub_broadcast_thread(cx->hub, "codex", s->id, ijson, ilen);
                        free(ijson);
                    }
                }
                turn_item_free(&it);
            }
        }
    }

    session_clear_dirty(s);
    session_send_meta_if_changed(cx, s);
}

static void session_poll_rollout_locked(CodexEngine *cx, CodexSession *s) {
    if (!s->rv) {
        return;
    }
    RolloutChange ch;
    memset(&ch, 0, sizeof(ch));
    if (rollout_poll(s->rv, &ch) != STATUS_OK) {
        rollout_change_free(&ch);
        return;
    }
    if (ch.new_turn_count == 0 && ch.status_turn_count == 0 &&
        ch.item_delta_count == 0 && !ch.ctx_changed) {
        rollout_change_free(&ch);
        session_send_meta_if_changed(cx, s);
        return;
    }

    for (size_t i = 0; i < ch.new_turn_count; i++) {
        const Turn *t = rollout_turn_at(s->rv, ch.new_turns[i]);
        if (!t) continue;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "turn");
            yyjson_mut_obj_add_strcpy(doc, r, "id", s->id);
            yyjson_mut_obj_add_val(doc, r, "turn", rollout_turn_to_yyjson(doc, t));
            size_t len = 0;
            char *json = yyjson_mut_to_str(doc, &len);
            yyjson_mut_doc_free(doc);
            if (json) {
                hub_broadcast_thread(cx->hub, "codex", s->id, json, len);
                free(json);
            }
        }
    }

    for (size_t i = 0; i < ch.status_turn_count; i++) {
        size_t tidx = ch.status_turns[i];
        bool is_new = false;
        for (size_t j = 0; j < ch.new_turn_count; j++) {
            if (ch.new_turns[j] == tidx) { is_new = true; break; }
        }
        if (is_new) continue;
        const Turn *t = rollout_turn_at(s->rv, tidx);
        if (!t) continue;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "head");
            yyjson_mut_obj_add_strcpy(doc, r, "id", s->id);
            yyjson_mut_obj_add_strcpy(doc, r, "key", t->key ? t->key : "");
            yyjson_mut_obj_add_strcpy(doc, r, "status", t->status ? t->status : "");
            yyjson_mut_obj_add_sint(doc, r, "durationMs", t->duration_ms);
            size_t len = 0;
            char *json = yyjson_mut_to_str(doc, &len);
            yyjson_mut_doc_free(doc);
            if (json) {
                hub_broadcast_thread(cx->hub, "codex", s->id, json, len);
                free(json);
            }
        }
    }

    for (size_t i = 0; i < ch.item_delta_count; i++) {
        size_t tidx = ch.item_deltas[i].turn_idx;
        size_t iidx = ch.item_deltas[i].item_idx;
        bool is_new = false;
        for (size_t j = 0; j < ch.new_turn_count; j++) {
            if (ch.new_turns[j] == tidx) { is_new = true; break; }
        }
        if (is_new) continue;
        const Turn *t = rollout_turn_at(s->rv, tidx);
        if (!t || iidx >= t->item_count) continue;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "item");
            yyjson_mut_obj_add_strcpy(doc, r, "id", s->id);
            yyjson_mut_obj_add_strcpy(doc, r, "key", t->key ? t->key : "");
            yyjson_mut_obj_add_uint(doc, r, "idx", (uint64_t)iidx);
            yyjson_mut_obj_add_val(doc, r, "item", turn_item_to_yyjson(doc, &t->items[iidx]));
            size_t len = 0;
            char *json = yyjson_mut_to_str(doc, &len);
            yyjson_mut_doc_free(doc);
            if (json) {
                hub_broadcast_thread(cx->hub, "codex", s->id, json, len);
                free(json);
            }
        }
    }

    bool meta_needed = (ch.status_turn_count > 0 || ch.ctx_changed);
    rollout_change_free(&ch);
    if (meta_needed) {
        session_send_meta_if_changed(cx, s);
    }
}

/* ============================================================================
 * Legacy IPC callbacks -> Session loop thread
 * ============================================================================ */

static void on_ipc_broadcast(void *ctx,
                             const char *method,
                             const char *source_client_id,
                             yyjson_val *params) {
    CodexEngine *cx = (CodexEngine *)ctx;
    if (!cx || !method || cx_is_stopping(cx)) {
        return;
    }

    if (strcmp(method, "thread-stream-state-changed") == 0 ||
        strcmp(method, "thread-stream-following-changed") == 0) {
        const char *cid = jstr(params, "conversationId");
        if (cid[0] == '\0') {
            return;
        }
        size_t plen = 0;
        char *praw = yyjson_val_write(params, 0, &plen);
        if (!praw) {
            return;
        }
        yyjson_doc *pdoc = yyjson_read(praw, plen, 0);
        free(praw);
        if (!pdoc) {
            return;
        }

        pthread_mutex_lock(&cx->session_mu);
        bool has_sess = false;
        for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
            if (strcmp(s->id, cid) == 0) {
                has_sess = true;
                break;
            }
        }
        if (!has_sess || cx->ipc_q_count >= 4096) {
            if (has_sess) {
                for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
                    if (strcmp(s->id, cid) == 0) {
                        s->pending_resync = true;
                        break;
                    }
                }
                pthread_cond_signal(&cx->session_cv);
            }
            pthread_mutex_unlock(&cx->session_mu);
            yyjson_doc_free(pdoc);
            return;
        }
        IpcFrameQueueItem *qi = (IpcFrameQueueItem *)calloc(1, sizeof(IpcFrameQueueItem));
        if (!qi) {
            pthread_mutex_unlock(&cx->session_mu);
            yyjson_doc_free(pdoc);
            return;
        }
        snprintf(qi->method, sizeof(qi->method), "%s", method);
        snprintf(qi->source_client_id, sizeof(qi->source_client_id), "%s",
                 source_client_id ? source_client_id : "");
        snprintf(qi->conversation_id, sizeof(qi->conversation_id), "%s", cid);
        qi->doc = pdoc;
        if (cx->ipc_q_tail) {
            cx->ipc_q_tail->next = qi;
        } else {
            cx->ipc_q_head = qi;
        }
        cx->ipc_q_tail = qi;
        cx->ipc_q_count++;
        pthread_cond_signal(&cx->session_cv);
        pthread_mutex_unlock(&cx->session_mu);
    } else if (strcmp(method, "client-status-changed") == 0) {
        if (strcmp(jstr(params, "status"), "disconnected") != 0) {
            return;
        }
        const char *gone = jstr(params, "clientId");
        if (gone[0] == '\0') {
            return;
        }
        pthread_mutex_lock(&cx->session_mu);
        for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
            if (s->transport == SESS_LEGACY_IPC && strcmp(s->owner, gone) == 0) {
                s->pending_drop_live = true;
            }
        }
        pthread_cond_signal(&cx->session_cv);
        pthread_mutex_unlock(&cx->session_mu);
    }
}

static void on_ipc_reset(void *ctx) {
    CodexEngine *cx = (CodexEngine *)ctx;
    if (!cx) {
        return;
    }
    pthread_mutex_lock(&cx->session_mu);
    cx->ipc_reset_pending = true;
    pthread_cond_signal(&cx->session_cv);
    pthread_mutex_unlock(&cx->session_mu);
}

/* ============================================================================
 * Load Complete History async job (op: "more" on live desktop/app-server threads)
 * ============================================================================ */

typedef struct LoadHistoryJob {
    CodexEngine *cx;
    SessionTransport transport;
    char thread_id[128];
    char owner[128];
    size_t window;
} LoadHistoryJob;

static void *load_history_thread_main(void *arg) {
    LoadHistoryJob *job = (LoadHistoryJob *)arg;
    CodexEngine *cx = job->cx;
    if (cx_is_stopping(cx)) {
        free(job);
        cx_job_leave(cx);
        return NULL;
    }

    if (job->transport == SESS_DAEMON_WS || job->transport == SESS_STDIO) {
        char err_buf[256];
        err_buf[0] = '\0';
        (void)appserver_resume_and_load(cx, job->thread_id, job->window,
                                        job->transport, err_buf, sizeof(err_buf));
    } else if (cx->ipc) {
        yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
        if (pdoc) {
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", job->thread_id);
            IpcResponse resp;
            if (ipc_request(cx->ipc, "thread-follower-load-complete-history", p,
                               job->owner, IPC_TIMEOUT_MS, -1, &resp) != STATUS_OK) {
                yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
                if (adoc) {
                    yyjson_mut_val *ar = yyjson_mut_obj(adoc);
                    yyjson_mut_doc_set_root(adoc, ar);
                    yyjson_mut_obj_add_str(adoc, ar, "t", "ack");
                    yyjson_mut_obj_add_str(adoc, ar, "op", "more");
                    yyjson_mut_obj_add_strcpy(adoc, ar, "id", job->thread_id);
                    yyjson_mut_obj_add_bool(adoc, ar, "ok", false);
                    yyjson_mut_obj_add_strcpy(adoc, ar, "msg", resp.error_msg);
                    size_t alen = 0;
                    char *ajson = yyjson_mut_to_str(adoc, &alen);
                    yyjson_mut_doc_free(adoc);
                    if (ajson) {
                        hub_broadcast_thread(cx->hub, "codex", job->thread_id, ajson, alen);
                        free(ajson);
                    }
                }
            }
            ipc_response_free(&resp);
            yyjson_mut_doc_free(pdoc);
        }
    }
    free(job);
    cx_job_leave(cx);
    return NULL;
}

static void *session_thread_main(void *arg) {
    CodexEngine *cx = (CodexEngine *)arg;
    uint64_t last_flush_ms = monotonic_ms();
    uint64_t last_poll_ms = last_flush_ms;

    pthread_mutex_lock(&cx->session_mu);
    while (!cx_is_stopping(cx)) {
        /* 1. Handle IPC & AppServer connection resets */
        if (cx->ipc_reset_pending) {
            cx->ipc_reset_pending = false;
            for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
                if (s->transport == SESS_LEGACY_IPC) {
                    session_drop_live_locked(cx, s);
                }
            }
        }
        if (cx->as_reset_pending) {
            AppServerMode old_mode = cx->as_reset_mode;
            cx->as_reset_pending = false;
            /* Clear pending server requests */
            while (cx->pending_reqs) {
                PendingServerReq *rm = cx->pending_reqs;
                cx->pending_reqs = rm->next;
                yyjson_doc_free(rm->doc);
                free(rm);
            }
            for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
                if ((old_mode == APPSRV_DAEMON_WS && s->transport == SESS_DAEMON_WS) ||
                    (old_mode == APPSRV_STDIO && s->transport == SESS_STDIO)) {
                    session_drop_live_locked(cx, s);
                }
            }
        }

        /* 2. Drain queued legacy IPC frames */
        while (cx->ipc_q_head) {
            IpcFrameQueueItem *qi = cx->ipc_q_head;
            cx->ipc_q_head = qi->next;
            if (!cx->ipc_q_head) {
                cx->ipc_q_tail = NULL;
            }
            cx->ipc_q_count--;

            for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
                if (strcmp(s->id, qi->conversation_id) == 0) {
                    session_apply_ipc_frame_locked(cx, s, qi->method, qi->source_client_id,
                                                   yyjson_doc_get_root(qi->doc));
                    break;
                }
            }
            yyjson_doc_free(qi->doc);
            free(qi);
        }

        /* 3. Drain queued AppServer notifications & requests */
        while (cx->as_q_head) {
            AppSrvEventItem *ev = cx->as_q_head;
            cx->as_q_head = ev->next;
            if (!cx->as_q_head) {
                cx->as_q_tail = NULL;
            }
            cx->as_q_count--;
            state_apply_appserver_event_locked(cx, ev);
            yyjson_doc_free(ev->doc);
            free(ev);
        }

        /* 4. Process per-session pending flags */
        uint64_t now = monotonic_ms();
        bool do_flush = (now - last_flush_ms) >= FLUSH_EVERY_MS;
        bool do_poll = (now - last_poll_ms) >= POLL_EVERY_MS;
        if (do_flush) {
            last_flush_ms = now;
        }
        if (do_poll) {
            last_poll_ms = now;
        }

        CodexSession **pp = &cx->sessions;
        while (*pp) {
            CodexSession *s = *pp;
            if (s->pending_drop_live) {
                s->pending_drop_live = false;
                session_drop_live_locked(cx, s);
            }
            if (s->pending_resync) {
                s->pending_resync = false;
                if (s->transport == SESS_LEGACY_IPC && s->owner[0] != '\0') {
                    session_follow_locked(cx, s, s->owner);
                }
            }
            if (s->pending_send_meta) {
                s->pending_send_meta = false;
                session_send_meta_if_changed(cx, s);
            }
            if (s->pending_more) {
                s->pending_more = false;
                s->window += MORE_TURNS;
                s->more_at_ms = now;
                if (s->state_root) {
                    ThreadMeta tmp;
                    desktop_meta_from_mut(s->state_root, s->info.title, &tmp);
                    bool need_hist = tmp.has_older;
                    thread_meta_free(&tmp);
                    if (!need_hist && s->transport == SESS_LEGACY_IPC) {
                        char **keys = NULL;
                        size_t kcount = 0;
                        (void)desktop_turn_order(s->state_root, &keys, &kcount);
                        size_t st = (kcount > s->window) ? (kcount - s->window) : 0;
                        yyjson_mut_val *ents = desktop_entities(s->state_root);
                        for (size_t i = st; i < kcount; i++) {
                            yyjson_mut_val *t = ents ? yyjson_mut_obj_get(ents, keys[i]) : NULL;
                            yyjson_mut_val *items = (t && yyjson_mut_is_obj(t)) ? yyjson_mut_obj_get(t, "items") : NULL;
                            if (!items || !yyjson_mut_is_arr(items) || yyjson_mut_arr_size(items) == 0) {
                                need_hist = true;
                                break;
                            }
                        }
                        string_list_free(keys, kcount);
                    }
                    if (need_hist && (s->transport == SESS_DAEMON_WS || s->transport == SESS_STDIO || s->owner[0] != '\0')) {
                        LoadHistoryJob *hj = (LoadHistoryJob *)calloc(1, sizeof(LoadHistoryJob));
                        if (hj) {
                            hj->cx = cx;
                            hj->transport = s->transport;
                            hj->window = s->window;
                            snprintf(hj->thread_id, sizeof(hj->thread_id), "%s", s->id);
                            snprintf(hj->owner, sizeof(hj->owner), "%s", s->owner);
                            cx_job_enter(cx);
                            pthread_t tid;
                            if (pthread_create(&tid, NULL, load_history_thread_main, hj) == 0) {
                                (void)pthread_detach(tid);
                            } else {
                                cx_job_leave(cx);
                                free(hj);
                            }
                        }
                    }
                } else if (s->rv) {
                    (void)rollout_grow(s->rv, s->window);
                }
                size_t olen = 0;
                char *ojson = session_build_open_json(cx, s, &olen);
                if (ojson) {
                    free(s->last_open_json);
                    s->last_open_json = ojson;
                    hub_broadcast_thread(cx->hub, "codex", s->id, ojson, olen);
                }
            }

            if (do_flush) {
                session_flush_locked(cx, s);
            }

            if (do_poll) {
                pthread_mutex_lock(&s->mu);
                size_t active_refs = s->sub_count + (s->watch ? 1u : 0u) + (size_t)s->waiters;
                pthread_mutex_unlock(&s->mu);

                if (active_refs == 0) {
                    bool hub_dormant = (cx->hub && !hub_is_active(cx->hub));
                    if (s->idle_since_ms == 0) {
                        s->idle_since_ms = now;
                    }
                    if (hub_dormant || (now - s->idle_since_ms) > IDLE_SHUTDOWN_MS) {
                        session_unfollow_locked(cx, s);
                        *pp = s->next;
                        session_destroy(s);
                        continue;
                    }
                } else {
                    s->idle_since_ms = 0;
                    if (s->awaiting_snapshot &&
                        (now - s->follow_at_ms) >= (uint64_t)IPC_TIMEOUT_MS &&
                        (now - s->last_try_ms) > FOLLOW_RETRY_MS) {
                        session_kick_try_follow_locked(cx, s);
                    }
                    if (!s->state_root) {
                        session_poll_rollout_locked(cx, s);
                        if ((now - s->last_try_ms) > FOLLOW_RETRY_MS) {
                            session_kick_try_follow_locked(cx, s);
                        }
                    }
                }
            }

            pp = &(*pp)->next;
        }

        if (!cx->sessions && !cx->ipc_q_head && !cx->as_q_head &&
            !cx->ipc_reset_pending && !cx->as_reset_pending && !cx_is_stopping(cx)) {
            /* Zero wakeups when no sessions or pending frames exist */
            (void)pthread_cond_wait(&cx->session_cv, &cx->session_mu);
        } else {
            bool any_active_sess = false;
            for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
                if (s->idle_since_ms == 0 || s->dirty_meta || s->dirty_count > 0 || s->dirty_ord || s->pending_send_meta) {
                    any_active_sess = true;
                    break;
                }
            }
            struct timespec ts;
            cx_timespec_add_ms(&ts, any_active_sess ? 50 : 500);
            (void)pthread_cond_timedwait(&cx->session_cv, &cx->session_mu, &ts);
        }
    }
    pthread_mutex_unlock(&cx->session_mu);
    return NULL;
}

/* ============================================================================
 * Session lookup / creation
 * ============================================================================ */

static bool find_cached_thread_info(CodexEngine *cx, const char *id, ThreadInfo *out) {
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&cx->mu);
    for (size_t i = 0; i < cx->thread_count; i++) {
        if (cx->threads[i].id && strcmp(cx->threads[i].id, id) == 0) {
            thread_info_copy(out, &cx->threads[i]);
            pthread_mutex_unlock(&cx->mu);
            return true;
        }
    }
    pthread_mutex_unlock(&cx->mu);
    return false;
}

static CodexSession *ensure_session_locked(CodexEngine *cx,
                                             const char *id,
                                             const ThreadInfo *explicit_info) {
    for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
        if (strcmp(s->id, id) == 0) {
            return s;
        }
    }
    ThreadInfo info;
    memset(&info, 0, sizeof(info));
    bool have_info = false;
    if (explicit_info) {
        thread_info_copy(&info, explicit_info);
        have_info = true;
    } else if (find_cached_thread_info(cx, id, &info)) {
        have_info = true;
    } else {
        char rpath[768];
        if (rollout_find_by_id(cx->codex_home, id, rpath, sizeof(rpath))) {
            info.id = cx_dup(id);
            info.rollout = cx_dup(rpath);
            ExecRun *x = cx_exec_for_ref(cx, id);
            if (x && x->prompt) {
                info.title = clip_plain(x->prompt, 80);
            } else {
                info.title = cx_dup("New Thread");
            }
            if (x) {
                exec_run_unref(x);
            }
            have_info = true;
        }
    }
    if (!have_info) {
        return NULL;
    }

    CodexSession *s = (CodexSession *)calloc(1, sizeof(CodexSession));
    if (!s) {
        thread_info_free(&info);
        return NULL;
    }
    snprintf(s->id, sizeof(s->id), "%s", id);
    s->info = info;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->live_cond, NULL);
    s->window = WINDOW_TURNS;
    s->connecting = true;
    s->rv = rollout_create(s->info.rollout, cx->cfg.home_dir);
    if (s->rv) {
        (void)rollout_load(s->rv);
    }

    s->next = cx->sessions;
    cx->sessions = s;
    session_kick_try_follow_locked(cx, s);
    pthread_cond_signal(&cx->session_cv);
    return s;
}

/* ============================================================================
 * List Refresh & Event Notifications (hub.go + events.go parity)
 * ============================================================================ */

typedef struct CodexEvent {
    char kind[24];
    char *id;
    char *title;
    char *text;
    char *cwd;
} CodexEvent;

static int cmp_running_recency(const void *a, const void *b) {
    const ThreadInfo *const *ta = (const ThreadInfo *const *)a;
    const ThreadInfo *const *tb = (const ThreadInfo *const *)b;
    if ((*ta)->recency == (*tb)->recency) {
        return 0;
    }
    return ((*ta)->recency > (*tb)->recency) ? -1 : 1;
}

/* Pure state-machine helper for Codex completion confirmation (also unit-tested). */
bool codex_eval_completion_transition(
    bool seen,
    bool prev_running,
    bool prev_attention,
    bool prev_pending_complete,
    uint64_t prev_idle_since_ms,
    uint32_t prev_idle_polls,
    bool cur_running,
    bool cur_attention,
    bool cur_has_running_subagent,
    bool cur_has_err,
    uint64_t now_ms,
    bool *out_next_running,
    bool *out_next_attention,
    bool *out_next_pending_complete,
    uint64_t *out_next_idle_since_ms,
    uint32_t *out_next_idle_polls,
    bool *out_emit_started,
    bool *out_emit_completed,
    bool *out_emit_failed,
    bool *out_emit_attention
) {
    bool eff_running = (cur_running || cur_has_running_subagent) && !cur_attention;
    bool next_running = false;
    bool next_attention = cur_attention;
    bool next_pending = false;
    uint64_t next_idle_since = 0u;
    uint32_t next_idle_polls = 0u;
    bool emit_started = false;
    bool emit_completed = false;
    bool emit_failed = false;
    bool emit_attention = false;

    if (cur_attention && (!seen || !prev_attention)) {
        emit_attention = true;
    }

    if (eff_running) {
        next_running = true;
        if (!seen || (!prev_running && !prev_pending_complete)) {
            emit_started = true;
        }
    } else if (cur_attention) {
        next_running = false;
    } else {
        if (seen && prev_running) {
            if (cur_has_err) {
                emit_failed = true;
            } else {
                next_pending = true;
                next_idle_since = now_ms;
                next_idle_polls = 1u;
            }
        } else if (seen && prev_pending_complete) {
            uint32_t polls = prev_idle_polls + 1u;
            if (cur_has_err) {
                emit_failed = true;
            } else if (polls >= CODEX_COMPLETE_MIN_IDLE_POLLS &&
                       now_ms >= prev_idle_since_ms &&
                       (now_ms - prev_idle_since_ms) >= CODEX_COMPLETE_SETTLE_MS) {
                emit_completed = true;
            } else {
                next_pending = true;
                next_idle_since = prev_idle_since_ms;
                next_idle_polls = polls;
            }
        }
    }

    if (out_next_running) *out_next_running = next_running;
    if (out_next_attention) *out_next_attention = next_attention;
    if (out_next_pending_complete) *out_next_pending_complete = next_pending;
    if (out_next_idle_since_ms) *out_next_idle_since_ms = next_idle_since;
    if (out_next_idle_polls) *out_next_idle_polls = next_idle_polls;
    if (out_emit_started) *out_emit_started = emit_started;
    if (out_emit_completed) *out_emit_completed = emit_completed;
    if (out_emit_failed) *out_emit_failed = emit_failed;
    if (out_emit_attention) *out_emit_attention = emit_attention;
    return emit_completed;
}

void codex_refresh_list(CodexEngine *cx) {
    if (!cx || cx_is_stopping(cx)) {
        return;
    }
    pthread_mutex_lock(&cx->list_mu);

    char db_path[768];
    if (!cx_copy_db_path(cx, db_path, sizeof(db_path))) {
        char found[768];
        if (find_state_db_path(cx->codex_home, found, sizeof(found))) {
            pthread_mutex_lock(&cx->mu);
            snprintf(cx->db_path, sizeof(cx->db_path), "%s", found);
            pthread_mutex_unlock(&cx->mu);
            snprintf(db_path, sizeof(db_path), "%s", found);
        }
    }

    ThreadInfo *ts = NULL;
    size_t tcount = 0;
    bool ok = true;
    if (db_path[0] != '\0') {
        ok = query_codex_threads(cx,
                                 "WHERE archived=0 AND preview<>'' ORDER BY is_pinned DESC, recency_at_ms DESC LIMIT 550",
                                 NULL, NULL, &ts, &tcount);
    }
    if (!ok) {
        pthread_mutex_unlock(&cx->list_mu);
        return;
    }

    if (db_path[0] != '\0' && tcount > 0) {
        populate_codex_subagent_counts(cx, ts, tcount);
    }

    OrgSnapshot org;
    memset(&org, 0, sizeof(org));
    if (db_path[0] != '\0' && tcount > 0) {
        char **org_ids = NULL;
        size_t org_id_count = 0;
        if (codex_org_all_ids(cx, ts, tcount, &org_ids, &org_id_count)) {
            if (load_codex_organization(cx, org_ids, org_id_count, &org)) {
                apply_fork_links(cx, &org);
                apply_thread_organization(ts, tcount, &org);
            }
            string_list_free(org_ids, org_id_count);
        }
    }

    pthread_mutex_lock(&cx->session_mu);
    for (size_t i = 0; i < tcount; i++) {
        ThreadInfo *t = &ts[i];
        for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
            if (strcmp(s->id, t->id) == 0) {
                pthread_mutex_lock(&s->mu);
                t->live = s->live;
                if (s->meta_known && s->live) {
                    t->running = s->running;
                    t->attention = s->attention;
                }
                if (s->turn_at != 0) {
                    t->turn_at = s->turn_at;
                }
                pthread_mutex_unlock(&s->mu);
                break;
            }
        }
        ExecRun *x = cx_exec_for_ref(cx, t->id);
        if (x) {
            if (exec_run_is_running(x)) {
                t->exec_mode = true;
                if (!t->active || t->running || t->turn_at == 0) {
                    t->running = true;
                }
            }
            exec_run_unref(x);
        }
    }
    pthread_mutex_unlock(&cx->session_mu);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        thread_list_free(ts, tcount);
        org_snapshot_free(&org);
        pthread_mutex_unlock(&cx->list_mu);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "threads");
    yyjson_mut_val *tarr = yyjson_mut_obj_add_arr(doc, root, "threads");
    for (size_t i = 0; i < tcount; i++) {
        yyjson_mut_val *tv = thread_info_to_yyjson(doc, &ts[i]);
        if (tv) {
            yyjson_mut_arr_append(tarr, tv);
        }
    }
    yyjson_mut_obj_add_val(doc, root, "groups", org_groups_to_yyjson(doc, &org, ts, tcount));

    size_t jlen = 0;
    char *jstr_buf = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (!jstr_buf) {
        thread_list_free(ts, tcount);
        org_snapshot_free(&org);
        pthread_mutex_unlock(&cx->list_mu);
        return;
    }

    CodexEvent *events = NULL;
    size_t event_count = 0;
    const ThreadInfo **running_ptrs = NULL;
    size_t running_count = 0;
    char watch_ids[MAX_WATCHED][128];
    size_t watch_count = 0;

    PrevThreadState *next_prev = (tcount > 0) ? (PrevThreadState *)calloc(tcount, sizeof(PrevThreadState)) : NULL;
    size_t next_prev_count = 0;

    uint64_t diff_now_ms = monotonic_ms();
    pthread_mutex_lock(&cx->mu);
    bool changed = (!cx->list_json || cx->list_json_len != jlen || memcmp(cx->list_json, jstr_buf, jlen) != 0);

    for (size_t i = 0; i < tcount; i++) {
        const ThreadInfo *t = &ts[i];
        if (t->subagent) {
            continue;
        }
        bool has_running_sub = false;
        for (size_t si = 0; si < tcount; si++) {
            if (ts[si].subagent && ts[si].running &&
                ts[si].parent_id && strcmp(ts[si].parent_id, t->id) == 0) {
                has_running_sub = true;
                break;
            }
        }
        bool eff_running = (t->running || has_running_sub) && !t->attention;
        if (t->running) {
            const ThreadInfo **grown = (const ThreadInfo **)realloc(
                running_ptrs, (running_count + 1) * sizeof(ThreadInfo *));
            if (grown) {
                running_ptrs = grown;
                running_ptrs[running_count++] = t;
            }
        }
        bool seen = false;
        bool old_run = false;
        bool old_attn = false;
        bool old_pending = false;
        uint64_t old_idle_since = 0u;
        uint32_t old_idle_polls = 0u;
        for (size_t j = 0; j < cx->prev_state_count; j++) {
            if (strcmp(cx->prev_states[j].id, t->id) == 0) {
                seen = true;
                old_run = cx->prev_states[j].running;
                old_attn = cx->prev_states[j].attention;
                old_pending = cx->prev_states[j].pending_complete;
                old_idle_since = cx->prev_states[j].idle_since_ms;
                old_idle_polls = cx->prev_states[j].idle_polls;
                break;
            }
        }
        bool next_run = eff_running;
        bool next_attn = t->attention;
        bool next_pending = false;
        uint64_t next_idle_since = 0u;
        uint32_t next_idle_polls = 0u;
        bool ev_started = false;
        bool ev_completed = false;
        bool ev_failed = false;
        bool ev_attention = false;
        bool has_err = (t->last_err && t->last_err[0] != '\0');
        if (cx->has_prev_states) {
            (void)codex_eval_completion_transition(
                seen, old_run, old_attn, old_pending, old_idle_since, old_idle_polls,
                t->running, t->attention, has_running_sub, has_err, diff_now_ms,
                &next_run, &next_attn, &next_pending, &next_idle_since, &next_idle_polls,
                &ev_started, &ev_completed, &ev_failed, &ev_attention
            );
        }
        if (next_prev) {
            next_prev[next_prev_count].id = cx_dup(t->id);
            next_prev[next_prev_count].running = next_run;
            next_prev[next_prev_count].attention = next_attn;
            next_prev[next_prev_count].pending_complete = next_pending;
            next_prev[next_prev_count].idle_since_ms = next_idle_since;
            next_prev[next_prev_count].idle_polls = next_idle_polls;
            next_prev_count++;
        }
        if (!cx->has_prev_states) {
            continue;
        }
        const char *title = (t->title && t->title[0] != '\0') ? t->title : (t->preview ? t->preview : "");
        if (ev_started) {
            CodexEvent *ge = (CodexEvent *)realloc(events, (event_count + 1) * sizeof(CodexEvent));
            if (ge) {
                events = ge;
                CodexEvent *ev = &events[event_count++];
                memset(ev, 0, sizeof(*ev));
                snprintf(ev->kind, sizeof(ev->kind), "started");
                ev->id = cx_dup(t->id);
                ev->title = cx_dup(title);
                ev->cwd = cx_dup_nonempty(t->cwd);
            }
        } else if (ev_failed || ev_completed) {
            CodexEvent *ge = (CodexEvent *)realloc(events, (event_count + 1) * sizeof(CodexEvent));
            if (ge) {
                events = ge;
                CodexEvent *ev = &events[event_count++];
                memset(ev, 0, sizeof(*ev));
                if (ev_failed && has_err) {
                    snprintf(ev->kind, sizeof(ev->kind), "failed");
                    ev->text = cx_dup(t->last_err);
                } else {
                    snprintf(ev->kind, sizeof(ev->kind), "completed");
                    ev->text = cx_dup_nonempty(t->last_msg);
                }
                ev->id = cx_dup(t->id);
                ev->title = cx_dup(title);
                ev->cwd = cx_dup_nonempty(t->cwd);
            }
        }
        if (ev_attention) {
            CodexEvent *ge = (CodexEvent *)realloc(events, (event_count + 1) * sizeof(CodexEvent));
            if (ge) {
                events = ge;
                CodexEvent *ev = &events[event_count++];
                memset(ev, 0, sizeof(*ev));
                snprintf(ev->kind, sizeof(ev->kind), "attention");
                ev->id = cx_dup(t->id);
                ev->title = cx_dup(title);
                ev->cwd = cx_dup_nonempty(t->cwd);
            }
        }
    }

    for (size_t i = 0; i < cx->prev_state_count; i++) {
        free(cx->prev_states[i].id);
    }
    free(cx->prev_states);
    cx->prev_states = next_prev;
    cx->prev_state_count = next_prev_count;
    cx->has_prev_states = true;

    if (running_count > 1) {
        qsort(running_ptrs, running_count, sizeof(ThreadInfo *), cmp_running_recency);
    }
    for (size_t i = 0; i < running_count && watch_count < MAX_WATCHED; i++) {
        snprintf(watch_ids[watch_count++], sizeof(watch_ids[0]), "%s", running_ptrs[i]->id);
    }
    free(running_ptrs);

    thread_list_free(cx->threads, cx->thread_count);
    cx->threads = ts;
    cx->thread_count = tcount;
    org_snapshot_free(&cx->org_state);
    cx->org_state = org;

    char *bcast_json = NULL;
    size_t bcast_len = 0;
    if (changed) {
        free(cx->list_json);
        cx->list_json = jstr_buf;
        cx->list_json_len = jlen;
        bcast_json = cx_dupn(jstr_buf, jlen);
        bcast_len = jlen;
    } else {
        free(jstr_buf);
    }
    pthread_mutex_unlock(&cx->mu);

    if (event_count > 0) {
        pthread_mutex_lock(&cx->session_mu);
        for (size_t i = 0; i < event_count; i++) {
            if (strcmp(events[i].kind, "attention") != 0) {
                continue;
            }
            for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
                if (strcmp(s->id, events[i].id) == 0) {
                    pthread_mutex_lock(&s->mu);
                    if (s->attn_msg[0] != '\0') {
                        free(events[i].text);
                        events[i].text = cx_dup(s->attn_msg);
                    }
                    pthread_mutex_unlock(&s->mu);
                    break;
                }
            }
        }
        pthread_mutex_unlock(&cx->session_mu);
    }

    if (bcast_json) {
        hub_broadcast_all(cx->hub, bcast_json, bcast_len);
        free(bcast_json);
    }

    for (size_t i = 0; i < event_count; i++) {
        yyjson_mut_doc *edoc = yyjson_mut_doc_new(NULL);
        if (edoc) {
            yyjson_mut_val *er = yyjson_mut_obj(edoc);
            yyjson_mut_doc_set_root(edoc, er);
            yyjson_mut_obj_add_str(edoc, er, "t", "event");
            yyjson_mut_obj_add_str(edoc, er, "provider", "codex");
            yyjson_mut_obj_add_strcpy(edoc, er, "kind", events[i].kind);
            yyjson_mut_obj_add_strcpy(edoc, er, "id", events[i].id ? events[i].id : "");
            yyjson_mut_obj_add_strcpy(edoc, er, "title", events[i].title ? events[i].title : "");
            yyjson_mut_obj_add_strcpy(edoc, er, "text", events[i].text ? events[i].text : "");
            yyjson_mut_obj_add_strcpy(edoc, er, "cwd", events[i].cwd ? events[i].cwd : "");
            size_t elen = 0;
            char *ejson = yyjson_mut_to_str(edoc, &elen);
            yyjson_mut_doc_free(edoc);
            if (ejson) {
                hub_broadcast_events(cx->hub, ejson, elen);
                free(ejson);
            }
        }
        free(events[i].id);
        free(events[i].title);
        free(events[i].text);
        free(events[i].cwd);
    }
    free(events);

    pthread_mutex_lock(&cx->session_mu);
    for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
        bool want = false;
        for (size_t i = 0; i < watch_count; i++) {
            if (strcmp(s->id, watch_ids[i]) == 0) {
                want = true;
                break;
            }
        }
        pthread_mutex_lock(&s->mu);
        s->watch = want;
        pthread_mutex_unlock(&s->mu);
    }
    for (size_t i = 0; i < watch_count; i++) {
        CodexSession *s = ensure_session_locked(cx, watch_ids[i], NULL);
        if (s) {
            pthread_mutex_lock(&s->mu);
            s->watch = true;
            pthread_mutex_unlock(&s->mu);
        }
    }
    pthread_mutex_unlock(&cx->session_mu);

    size_t prev_running = atomic_exchange(&cx->running_count, running_count);

    pthread_mutex_unlock(&cx->list_mu);

    if (prev_running != running_count && cx->hub) {
        hub_notify_activity(cx->hub);
    }
}

static bool running_rollouts_changed(CodexEngine *cx) {
    char **paths = NULL;
    size_t count = 0;
    pthread_mutex_lock(&cx->mu);
    for (size_t i = 0; i < cx->thread_count; i++) {
        if (cx->threads[i].running && cx->threads[i].rollout && cx->threads[i].rollout[0] != '\0') {
            char **grown = (char **)realloc(paths, (count + 1) * sizeof(char *));
            if (grown) {
                paths = grown;
                paths[count++] = cx_dup(cx->threads[i].rollout);
            }
        }
    }
    pthread_mutex_unlock(&cx->mu);

    bool changed = false;
    for (size_t i = 0; i < count; i++) {
        struct stat st;
        if (stat(paths[i], &st) == 0 && rollout_status_cache_changed(paths[i], &st)) {
            changed = true;
            break;
        }
    }
    string_list_free(paths, count);
    return changed;
}

typedef struct DbStamp {
    bool db_exists;
    struct stat db_st;
    bool wal_exists;
    struct stat wal_st;
} DbStamp;

static DbStamp cx_read_db_stamp(CodexEngine *cx) {
    DbStamp out;
    memset(&out, 0, sizeof(out));
    char db_path[768];
    if (!cx_copy_db_path(cx, db_path, sizeof(db_path))) {
        return out;
    }
    if (stat(db_path, &out.db_st) == 0) {
        out.db_exists = true;
    }
    char wal[800];
    snprintf(wal, sizeof(wal), "%s-wal", db_path);
    if (stat(wal, &out.wal_st) == 0) {
        out.wal_exists = true;
    }
    return out;
}

static bool cx_same_db_stamp(const DbStamp *a, const DbStamp *b) {
    if (a->db_exists != b->db_exists || a->wal_exists != b->wal_exists) {
        return false;
    }
    if (a->db_exists && !same_stat_exact(&a->db_st, &b->db_st)) {
        return false;
    }
    if (a->wal_exists && !same_stat_exact(&a->wal_st, &b->wal_st)) {
        return false;
    }
    return true;
}

static bool cx_has_active_work(CodexEngine *cx) {
    if (atomic_load(&cx->running_count) > 0u) {
        return true;
    }
    pthread_mutex_lock(&cx->mu);
    bool has_exec = (cx->execs != NULL);
    bool has_pending_complete = false;
    for (size_t i = 0; i < cx->prev_state_count; i++) {
        if (cx->prev_states[i].pending_complete) {
            has_pending_complete = true;
            break;
        }
    }
    pthread_mutex_unlock(&cx->mu);
    if (has_exec || has_pending_complete) {
        return true;
    }
    bool active_sess = false;
    pthread_mutex_lock(&cx->session_mu);
    if (cx->pending_reqs != NULL) {
        active_sess = true;
    } else {
        for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
            pthread_mutex_lock(&s->mu);
            bool busy = (s->sub_count > 0u) || s->watch || (s->waiters > 0) || s->running || s->attention;
            pthread_mutex_unlock(&s->mu);
            if (busy) {
                active_sess = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&cx->session_mu);
    return active_sess;
}

static void *list_thread_main(void *arg) {
    CodexEngine *cx = (CodexEngine *)arg;
    DbStamp last_stamp;
    memset(&last_stamp, 0, sizeof(last_stamp));
    bool has_stamp = false;
    uint64_t last_full_ms = 0;
    uint64_t last_daemon_probe_ms = 0;

    while (!cx_is_stopping(cx)) {
        /* True ActivityGate dormancy: zero SQLite stats and zero rollout reads when idle */
        if (cx->hub && !hub_is_active(cx->hub) && !cx_has_active_work(cx)) {
            if (!hub_wait_active(cx->hub, -1)) {
                break;
            }
            if (cx_is_stopping(cx)) {
                break;
            }
            /* Woke from dormancy: reset event baseline and force immediate refresh */
            pthread_mutex_lock(&cx->mu);
            for (size_t pi = 0; pi < cx->prev_state_count; pi++) {
                free(cx->prev_states[pi].id);
            }
            free(cx->prev_states);
            cx->prev_states = NULL;
            cx->prev_state_count = 0;
            cx->has_prev_states = false;
            pthread_mutex_unlock(&cx->mu);
            has_stamp = false;
            last_full_ms = 0;
        }

        uint64_t now = monotonic_ms();
        /* Opportunistically attach to Tier 1 shared daemon if it comes online */
        if (cx->app_server &&
            codex_appserver_mode(cx->app_server) == APPSRV_NONE &&
            (now - last_daemon_probe_ms) >= DAEMON_PROBE_MS) {
            last_daemon_probe_ms = now;
            if (codex_appserver_daemon_socket_exists(cx->app_server)) {
                (void)codex_appserver_connect_daemon(cx->app_server);
            }
        }

        pthread_mutex_lock(&cx->mu);
        bool has_pending_complete = false;
        for (size_t pi = 0; pi < cx->prev_state_count; pi++) {
            if (cx->prev_states[pi].pending_complete) {
                has_pending_complete = true;
                break;
            }
        }
        pthread_mutex_unlock(&cx->mu);

        DbStamp cur_stamp = cx_read_db_stamp(cx);
        bool requested = atomic_exchange(&cx->list_refresh_requested, false);
        bool stamp_changed = !has_stamp || !cx_same_db_stamp(&cur_stamp, &last_stamp);
        uint64_t refresh_interval = has_pending_complete ? 2000u : LIST_FULL_MS;
        if (requested || stamp_changed || last_full_ms == 0 ||
            (now - last_full_ms) >= refresh_interval || running_rollouts_changed(cx)) {
            last_stamp = cur_stamp;
            has_stamp = true;
            last_full_ms = now;
            codex_refresh_list(cx);
        }

        int64_t tick_ms = (atomic_load(&cx->running_count) > 0u || has_pending_complete)
                              ? (int64_t)LIST_TICK_ACTIVE_MS
                              : (int64_t)LIST_TICK_IDLE_MS;
        pthread_mutex_lock(&cx->list_wake_mu);
        if (!cx_is_stopping(cx) && !atomic_load(&cx->list_refresh_requested)) {
            struct timespec ts;
            cx_timespec_add_ms(&ts, tick_ms);
            (void)pthread_cond_timedwait(&cx->list_wake_cv, &cx->list_wake_mu, &ts);
        }
        pthread_mutex_unlock(&cx->list_wake_mu);
    }
    return NULL;
}

void codex_send_threads(CodexEngine *cx, Client *client) {
    if (!cx || !client) {
        return;
    }
    cx_register_client(cx, client);

    char *snap = NULL;
    size_t len = 0;
    pthread_mutex_lock(&cx->mu);
    if (cx->list_json && cx->list_json_len > 0) {
        snap = cx_dupn(cx->list_json, cx->list_json_len);
        len = cx->list_json_len;
    }
    pthread_mutex_unlock(&cx->mu);

    if (!snap) {
        codex_refresh_list(cx);
        pthread_mutex_lock(&cx->mu);
        if (cx->list_json && cx->list_json_len > 0) {
            snap = cx_dupn(cx->list_json, cx->list_json_len);
            len = cx->list_json_len;
        }
        pthread_mutex_unlock(&cx->mu);
    }

    if (snap) {
        cx_push_client(cx, client, snap, len);
        free(snap);
    }
    cx_request_list_refresh(cx);
}

/* ============================================================================
 * 3-Tier Live Control Helpers (Tier 1 Daemon WS -> Tier 2 IPC -> Tier 3 Stdio)
 * ============================================================================ */

typedef struct LiveInfo {
    SessionTransport transport;
    char owner[128];
    bool running;
    char turn_id[128];
    char rollout[768];
    size_t window;
} LiveInfo;

static bool session_snapshot_live(CodexEngine *cx, const char *id, LiveInfo *out) {
    memset(out, 0, sizeof(*out));
    out->window = WINDOW_TURNS;
    pthread_mutex_lock(&cx->session_mu);
    for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
        if (strcmp(s->id, id) == 0) {
            out->transport = s->transport;
            out->window = s->window;
            if (s->info.rollout) {
                snprintf(out->rollout, sizeof(out->rollout), "%s", s->info.rollout);
            }
            if (s->state_root && s->owner[0] != '\0') {
                snprintf(out->owner, sizeof(out->owner), "%s", s->owner);
                ThreadMeta m;
                desktop_meta_from_mut(s->state_root, s->info.title, &m);
                out->running = m.running;
                thread_meta_free(&m);
                (void)desktop_last_turn_id(s->state_root, out->turn_id, sizeof(out->turn_id));
                pthread_mutex_unlock(&cx->session_mu);
                return true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&cx->session_mu);
    return false;
}

static bool ensure_thread_live_3tier(CodexEngine *cx,
                                     const char *id,
                                     bool takeover,
                                     LiveInfo *out,
                                     CodexLockInfo *out_conflict,
                                     char *err_buf,
                                     size_t err_cap) {
    memset(out_conflict, 0, sizeof(*out_conflict));
    if (session_snapshot_live(cx, id, out)) {
        return true;
    }

    /* Tier 1: Shared local daemon over UDS WebSocket */
    if (cx->app_server) {
        if (codex_appserver_mode(cx->app_server) == APPSRV_NONE &&
            codex_appserver_daemon_socket_exists(cx->app_server)) {
            (void)codex_appserver_connect_daemon(cx->app_server);
        }
        if (codex_appserver_mode(cx->app_server) == APPSRV_DAEMON_WS) {
            if (appserver_resume_and_load(cx, id, out->window, SESS_DAEMON_WS, err_buf, err_cap)) {
                return session_snapshot_live(cx, id, out);
            }
            return false;
        }
    }

    /* Tier 2: Legacy Desktop ipc.sock (ONLY if IPC is connected) */
    if (cx->ipc && ipc_connected(cx->ipc)) {
        yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
        bool has_owner = false;
        if (pdoc) {
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_str(pdoc, p, "hostId", "local");
            yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", id);
            IpcResponse resp;
            if (ipc_request(cx->ipc, "thread-owner-discovery", p, NULL, 1500, -1, &resp) == STATUS_OK &&
                resp.handled_by[0] != '\0') {
                has_owner = true;
            }
            ipc_response_free(&resp);
            yyjson_mut_doc_free(pdoc);
        }
        if (has_owner) {
            uint64_t deadline = monotonic_ms() + 8000u;
            while (!cx_is_stopping(cx)) {
                if (session_snapshot_live(cx, id, out)) {
                    return true;
                }
                pthread_mutex_lock(&cx->session_mu);
                CodexSession *s = ensure_session_locked(cx, id, NULL);
                if (s) {
                    session_kick_try_follow_locked(cx, s);
                }
                pthread_mutex_unlock(&cx->session_mu);
                if (monotonic_ms() >= deadline) break;
                struct timespec ts = {0, 150000000L};
                (void)nanosleep(&ts, NULL);
            }
            if (session_snapshot_live(cx, id, out)) {
                return true;
            }
        }
    }

    /* Tier 3: Standalone persistent codex app-server --listen stdio:// with native lock check */
    if (cx->app_server && cx->codex_bin[0] != '\0') {
        if (out->rollout[0] == '\0') {
            ThreadInfo tmp_ti;
            if (find_cached_thread_info(cx, id, &tmp_ti)) {
                if (tmp_ti.rollout) {
                    snprintf(out->rollout, sizeof(out->rollout), "%s", tmp_ti.rollout);
                }
                thread_info_free(&tmp_ti);
            }
        }
        pid_t own_pid = codex_appserver_stdio_pid(cx->app_server);
        if (codex_check_writer_lock(cx->codex_home, id, out->rollout, out_conflict)) {
            if (!takeover && (own_pid <= 0 || out_conflict->owner_pid != own_pid)) {
                return false;
            }
            memset(out_conflict, 0, sizeof(*out_conflict));
        }
        if (codex_appserver_mode(cx->app_server) != APPSRV_STDIO) {
            if (codex_appserver_connect_stdio(cx->app_server) != STATUS_OK) {
                snprintf(err_buf, err_cap, "failed to launch codex app-server");
                return false;
            }
        }
        if (appserver_resume_and_load(cx, id, out->window, SESS_STDIO, err_buf, err_cap)) {
            return session_snapshot_live(cx, id, out);
        }
        return false;
    }

    /* Final legacy fallback only if neither Tier 1 nor Tier 3 binary exists */
    if (cx->ipc && ipc_connected(cx->ipc) && open_desktop_thread(id)) {
        uint64_t deadline = monotonic_ms() + 12000u;
        while (!cx_is_stopping(cx)) {
            if (session_snapshot_live(cx, id, out)) {
                return true;
            }
            pthread_mutex_lock(&cx->session_mu);
            CodexSession *s = ensure_session_locked(cx, id, NULL);
            if (s) session_kick_try_follow_locked(cx, s);
            pthread_mutex_unlock(&cx->session_mu);
            if (monotonic_ms() >= deadline) break;
            struct timespec ts = {0, 200000000L};
            (void)nanosleep(&ts, NULL);
        }
        if (session_snapshot_live(cx, id, out)) {
            return true;
        }
    }

    snprintf(err_buf, err_cap, "codex CLI or shared daemon not available");
    return false;
}

static bool check_uploads_list(const char *home_dir,
                               char *const *paths,
                               size_t count,
                               char *err_buf,
                               size_t err_cap) {
    char upload_dir[PATH_MAX];
    snprintf(upload_dir, sizeof(upload_dir), "%s/.fastcontrol/uploads", home_dir);
    size_t ulen = strlen(upload_dir);

    for (size_t i = 0; i < count; i++) {
        const char *p = paths[i];
        if (!p || p[0] != '/' || strstr(p, "/../") != NULL) {
            snprintf(err_buf, err_cap, "File Is Not An Upload");
            return false;
        }
        const char *slash = strrchr(p, '/');
        if (!slash || (size_t)(slash - p) != ulen || memcmp(p, upload_dir, ulen) != 0) {
            snprintf(err_buf, err_cap, "File Is Not An Upload");
            return false;
        }
        const char *base = slash + 1;
        struct stat st;
        if (base[0] == '\0' || base[0] == '.' || lstat(p, &st) != 0 ||
            !S_ISREG(st.st_mode) || st.st_size > (off_t)MAX_UPLOAD_BYTES) {
            snprintf(err_buf, err_cap, "Uploaded File Is Unavailable: %s", base);
            return false;
        }
    }
    return true;
}

static yyjson_mut_val *build_text_input(yyjson_mut_doc *doc,
                                        const char *text,
                                        char *const *images,
                                        size_t image_count,
                                        bool camel_case_elements) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (text && text[0] != '\0') {
        yyjson_mut_val *to = yyjson_mut_arr_add_obj(doc, arr);
        yyjson_mut_obj_add_str(doc, to, "type", "text");
        yyjson_mut_obj_add_strcpy(doc, to, "text", text);
        (void)yyjson_mut_obj_add_arr(doc, to, camel_case_elements ? "textElements" : "text_elements");
    }
    for (size_t i = 0; i < image_count; i++) {
        if (images[i]) {
            yyjson_mut_val *io = yyjson_mut_arr_add_obj(doc, arr);
            yyjson_mut_obj_add_str(doc, io, "type", "localImage");
            yyjson_mut_obj_add_strcpy(doc, io, "path", images[i]);
        }
    }
    return arr;
}

static yyjson_mut_val *build_headless_sandbox(yyjson_mut_doc *doc, const char *mode) {
    yyjson_mut_val *sp = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, sp, "type", mode);
    if (strcmp(mode, "readOnly") == 0 || strcmp(mode, "workspaceWrite") == 0) {
        yyjson_mut_obj_add_bool(doc, sp, "networkAccess", false);
    }
    if (strcmp(mode, "workspaceWrite") == 0) {
        (void)yyjson_mut_obj_add_arr(doc, sp, "writableRoots");
        yyjson_mut_obj_add_bool(doc, sp, "excludeTmpdirEnvVar", false);
        yyjson_mut_obj_add_bool(doc, sp, "excludeSlashTmp", false);
    }
    return sp;
}

static bool send_message_appserver(CodexEngine *cx,
                                   const char *id,
                                   const LiveInfo *li,
                                   const char *text,
                                   const char *send_mode,
                                   char *const *images,
                                   size_t image_count,
                                   char *err_buf,
                                   size_t err_cap) {
    char msg_id[37];
    random_uuid(msg_id);

    yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
    if (!pdoc) {
        snprintf(err_buf, err_cap, "out of memory");
        return false;
    }
    yyjson_mut_val *p = yyjson_mut_obj(pdoc);
    yyjson_mut_doc_set_root(pdoc, p);
    yyjson_mut_obj_add_strcpy(pdoc, p, "threadId", id);
    yyjson_mut_obj_add_val(pdoc, p, "input", build_text_input(pdoc, text, images, image_count, true));
    yyjson_mut_obj_add_strcpy(pdoc, p, "clientUserMessageId", msg_id);

    const char *method = "turn/start";
    if (send_mode && strcmp(send_mode, "queue") == 0) {
        method = "thread/queue/add";
    } else if (li->running && li->turn_id[0] != '\0') {
        method = "turn/steer";
        yyjson_mut_obj_add_strcpy(pdoc, p, "expectedTurnId", li->turn_id);
    } else {
        /* Copy active thread settings into turn/start */
        pthread_mutex_lock(&cx->session_mu);
        for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
            if (strcmp(s->id, id) == 0 && s->state_root) {
                yyjson_mut_val *ts = yyjson_mut_obj_get(s->state_root, "latestThreadSettings");
                if (ts && yyjson_mut_is_obj(ts)) {
                    yyjson_mut_obj_iter it;
                    yyjson_mut_obj_iter_init(ts, &it);
                    yyjson_mut_val *k = NULL;
                    while ((k = yyjson_mut_obj_iter_next(&it)) != NULL) {
                        yyjson_mut_val *v = yyjson_mut_obj_iter_get_val(k);
                        if (!v) {
                            break;
                        }
                        const char *ks = yyjson_mut_get_str(k);
                        if (ks && !yyjson_mut_is_null(v)) {
                            yyjson_mut_obj_put(p, yyjson_mut_strcpy(pdoc, ks),
                                               yyjson_mut_val_mut_copy(pdoc, v));
                        }
                    }
                }
                break;
            }
        }
        pthread_mutex_unlock(&cx->session_mu);
    }

    AppServerResponse resp;
    RelayStatus st = codex_appserver_call(cx->app_server, method, p, TURN_SUBMIT_TIMEOUT_MS, &resp);
    if (st != STATUS_OK) {
        snprintf(err_buf, err_cap, "%s", resp.error_msg[0] ? resp.error_msg : "send failed");
    } else if (strcmp(method, "thread/queue/add") != 0) {
        pthread_mutex_lock(&cx->session_mu);
        for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
            if (strcmp(s->id, id) != 0 || !s->state_root) {
                continue;
            }
            const char *turn_id = "";
            yyjson_val *turn_val = (resp.result && yyjson_is_obj(resp.result))
                                       ? yyjson_obj_get(resp.result, "turn")
                                       : NULL;
            if (turn_val && yyjson_is_obj(turn_val)) {
                state_put_appserver_turn_locked(s, turn_val);
                turn_id = jstr(turn_val, "id");
                if (turn_id[0] == '\0') {
                    turn_id = jstr(turn_val, "turnId");
                }
                if (strcmp(jstr(turn_val, "status"), "inProgress") == 0) {
                    yyjson_mut_val *rt = yyjson_mut_obj(s->state_doc);
                    if (rt) {
                        yyjson_mut_obj_add_str(s->state_doc, rt, "type", "active");
                        yyjson_mut_obj_put(s->state_root,
                                           yyjson_mut_str(s->state_doc, "threadRuntimeStatus"), rt);
                    }
                }
            } else if (resp.result && yyjson_is_obj(resp.result)) {
                turn_id = jstr(resp.result, "turnId");
            }
            if (turn_id[0] == '\0' && strcmp(method, "turn/steer") == 0) {
                turn_id = li->turn_id;
            }
            if (turn_id[0] != '\0') {
                yyjson_mut_val *ents = desktop_entities(s->state_root);
                yyjson_mut_val *cur_turn = ents ? yyjson_mut_obj_get(ents, turn_id) : NULL;
                if (cur_turn && yyjson_mut_is_obj(cur_turn)) {
                    yyjson_mut_val *items = yyjson_mut_obj_get(cur_turn, "items");
                    if (!items || !yyjson_mut_is_arr(items)) {
                        items = yyjson_mut_arr(s->state_doc);
                        yyjson_mut_obj_put(cur_turn, yyjson_mut_str(s->state_doc, "items"), items);
                    }
                    yyjson_mut_val *input_val = yyjson_mut_obj_get(p, "input");
                    char *input_json = input_val ? yyjson_mut_val_write(input_val, 0, NULL) : NULL;
                    bool found = false;
                    size_t ii = 0;
                    size_t imax = 0;
                    yyjson_mut_val *iv = NULL;
                    yyjson_mut_arr_foreach(items, ii, imax, iv) {
                        if (!yyjson_mut_is_obj(iv)) {
                            continue;
                        }
                        yyjson_mut_val *tv = yyjson_mut_obj_get(iv, "type");
                        if (!tv || !yyjson_mut_is_str(tv) ||
                            (strcmp(yyjson_mut_get_str(tv), "userMessage") != 0 &&
                             strcmp(yyjson_mut_get_str(tv), "steeringUserMessage") != 0)) {
                            continue;
                        }
                        yyjson_mut_val *idv = yyjson_mut_obj_get(iv, "id");
                        if (idv && yyjson_mut_is_str(idv) && strcmp(yyjson_mut_get_str(idv), msg_id) == 0) {
                            found = true;
                            break;
                        }
                        yyjson_mut_val *cv = yyjson_mut_obj_get(iv, "content");
                        if (!cv) {
                            cv = yyjson_mut_obj_get(iv, "input");
                        }
                        if (cv && input_json) {
                            char *cjson = yyjson_mut_val_write(cv, 0, NULL);
                            if (cjson && strcmp(cjson, input_json) == 0) {
                                found = true;
                            }
                            free(cjson);
                            if (found) {
                                break;
                            }
                        }
                    }
                    free(input_json);
                    if (!found) {
                        yyjson_mut_val *uitem = yyjson_mut_obj(s->state_doc);
                        if (uitem) {
                            yyjson_mut_obj_add_strcpy(s->state_doc, uitem, "id", msg_id);
                            yyjson_mut_obj_add_str(s->state_doc, uitem, "type", "userMessage");
                            yyjson_mut_val *ccopy = build_text_input(s->state_doc, text, images, image_count, true);
                            yyjson_mut_obj_add_val(s->state_doc, uitem, "content", ccopy);
                            if (strcmp(method, "turn/steer") == 0) {
                                (void)yyjson_mut_arr_append(items, uitem);
                            } else {
                                (void)yyjson_mut_arr_prepend(items, uitem);
                            }
                            DirtyTurn *dt = session_dirty_for(s, turn_id);
                            if (dt) {
                                dt->full_turn = true;
                            }
                            s->dirty_meta = true;
                            s->patch_count++;
                        }
                    }
                }
            }
            pthread_cond_signal(&cx->session_cv);
            break;
        }
        pthread_mutex_unlock(&cx->session_mu);
    }
    appserver_response_free(&resp);
    yyjson_mut_doc_free(pdoc);
    return st == STATUS_OK;
}

static bool send_message_sync(CodexEngine *cx,
                              const char *id,
                              const char *text,
                              const char *send_mode,
                              char *const *images,
                              size_t image_count,
                              bool takeover,
                              CodexLockInfo *out_conflict,
                              char *err_buf,
                              size_t err_cap) {
    if ((!text || text[0] == '\0') && image_count == 0) {
        snprintf(err_buf, err_cap, "empty message");
        return false;
    }
    if (!check_uploads_list(cx->cfg.home_dir, images, image_count, err_buf, err_cap)) {
        return false;
    }
    LiveInfo li;
    if (!ensure_thread_live_3tier(cx, id, takeover, &li, out_conflict, err_buf, err_cap)) {
        return false;
    }

    if (li.transport == SESS_DAEMON_WS || li.transport == SESS_STDIO) {
        return send_message_appserver(cx, id, &li, text, send_mode, images, image_count, err_buf, err_cap);
    }

    /* Tier 2: Legacy Desktop IPC */
    char msg_id[37];
    random_uuid(msg_id);
    yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
    if (!pdoc) {
        snprintf(err_buf, err_cap, "out of memory");
        return false;
    }
    yyjson_mut_val *p = yyjson_mut_obj(pdoc);
    yyjson_mut_doc_set_root(pdoc, p);
    const char *method = NULL;

    if (li.running) {
        method = "thread-follower-steer-turn";
        yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", id);
        yyjson_mut_obj_add_val(pdoc, p, "input", build_text_input(pdoc, text, images, image_count, false));
        yyjson_mut_val *rm = yyjson_mut_obj_add_obj(pdoc, p, "restoreMessage");
        yyjson_mut_obj_add_strcpy(pdoc, rm, "id", msg_id);
        yyjson_mut_obj_add_strcpy(pdoc, rm, "text", text ? text : "");
        (void)yyjson_mut_obj_add_obj(pdoc, rm, "context");
        (void)yyjson_mut_obj_add_arr(pdoc, p, "attachments");
        yyjson_mut_obj_add_strcpy(pdoc, p, "clientUserMessageId", msg_id);
    } else {
        method = "thread-follower-start-turn";
        yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", id);
        yyjson_mut_val *ts = yyjson_mut_obj_add_obj(pdoc, p, "turnStart");
        yyjson_mut_val *req = yyjson_mut_obj_add_obj(pdoc, ts, "request");
        yyjson_mut_obj_add_strcpy(pdoc, req, "threadId", id);
        yyjson_mut_obj_add_val(pdoc, req, "input", build_text_input(pdoc, text, images, image_count, false));
        yyjson_mut_obj_add_strcpy(pdoc, req, "clientUserMessageId", msg_id);
        (void)yyjson_mut_obj_add_obj(pdoc, ts, "context");
    }

    IpcResponse resp;
    RelayStatus st = ipc_request(cx->ipc, method, p, li.owner, TURN_SUBMIT_TIMEOUT_MS, -1, &resp);
    if (st != STATUS_OK) {
        snprintf(err_buf, err_cap, "%s", resp.error_msg[0] ? resp.error_msg : "send failed");
    }
    ipc_response_free(&resp);
    yyjson_mut_doc_free(pdoc);
    return st == STATUS_OK;
}

/* ============================================================================
 * Metadata RPC helper (uses shared daemon if connected, else isolated stdio)
 * ============================================================================ */

static bool codex_metadata_action(CodexEngine *cx,
                                  const char *method,
                                  yyjson_mut_val *params_val,
                                  char *out_fork_thread,
                                  size_t fork_cap,
                                  char *err_buf,
                                  size_t err_cap) {
    /* Fast path: reuse shared daemon or active persistent app-server */
    if (cx->app_server) {
        if (codex_appserver_mode(cx->app_server) == APPSRV_NONE &&
            codex_appserver_daemon_socket_exists(cx->app_server)) {
            (void)codex_appserver_connect_daemon(cx->app_server);
        }
        if (codex_appserver_mode(cx->app_server) != APPSRV_NONE) {
            AppServerResponse resp;
            RelayStatus st = codex_appserver_call(cx->app_server, method, params_val,
                                                  APPSRV_RPC_TIMEOUT_MS, &resp);
            if (st != STATUS_OK) {
                snprintf(err_buf, err_cap, "%s", resp.error_msg[0] ? resp.error_msg : "Codex error");
                appserver_response_free(&resp);
                return false;
            }
            if (out_fork_thread && fork_cap > 0 && resp.result && yyjson_is_obj(resp.result)) {
                yyjson_val *th = yyjson_obj_get(resp.result, "thread");
                snprintf(out_fork_thread, fork_cap, "%s", jstr(th, "id"));
            }
            appserver_response_free(&resp);
            return true;
        }
    }

    /* Isolated ephemeral stdio app-server so writer lock is released immediately */
    if (cx->codex_bin[0] == '\0') {
        snprintf(err_buf, err_cap, "codex CLI not found");
        return false;
    }
    CodexAppServer *tmp = codex_appserver_create("", cx->codex_bin, cx->cfg.home_dir,
                                                      NULL, NULL, NULL, NULL);
    if (!tmp) {
        snprintf(err_buf, err_cap, "out of memory");
        return false;
    }
    if (codex_appserver_connect_stdio(tmp) != STATUS_OK) {
        codex_appserver_destroy(tmp);
        snprintf(err_buf, err_cap, "failed to launch codex app-server");
        return false;
    }
    AppServerResponse resp;
    RelayStatus st = codex_appserver_call(tmp, method, params_val, APPSRV_RPC_TIMEOUT_MS, &resp);
    bool ok = (st == STATUS_OK);
    if (!ok) {
        snprintf(err_buf, err_cap, "%s", resp.error_msg[0] ? resp.error_msg : "Codex error");
    } else if (out_fork_thread && fork_cap > 0 && resp.result && yyjson_is_obj(resp.result)) {
        yyjson_val *th = yyjson_obj_get(resp.result, "thread");
        snprintf(out_fork_thread, fork_cap, "%s", jstr(th, "id"));
        if (strcmp(method, "thread/fork") == 0 && out_fork_thread[0] != '\0') {
            yyjson_mut_doc *udoc = yyjson_mut_doc_new(NULL);
            if (udoc) {
                yyjson_mut_val *up = yyjson_mut_obj(udoc);
                yyjson_mut_doc_set_root(udoc, up);
                yyjson_mut_obj_add_strcpy(udoc, up, "threadId", out_fork_thread);
                AppServerResponse uresp;
                (void)codex_appserver_call(tmp, "thread/unsubscribe", up, 5000, &uresp);
                appserver_response_free(&uresp);
                yyjson_mut_doc_free(udoc);
            }
        }
    }
    appserver_response_free(&resp);
    codex_appserver_destroy(tmp);
    return ok;
}

/* ============================================================================
 * Subagents & Group Queries
 * ============================================================================ */

static bool is_agent_control_op(const char *op) {
    return strcmp(op, "send") == 0 || strcmp(op, "stop") == 0 || strcmp(op, "wake") == 0 ||
           strcmp(op, "settings") == 0 || strcmp(op, "approve") == 0 || strcmp(op, "answer") == 0 ||
           strcmp(op, "compact") == 0 || strcmp(op, "archive") == 0 || strcmp(op, "unarchive") == 0 ||
           strcmp(op, "rename") == 0 || strcmp(op, "fork") == 0;
}

static bool cx_is_subagent(CodexEngine *cx, const char *id) {
    if (!id || id[0] == '\0') {
        return false;
    }
    ThreadInfo cached;
    if (find_cached_thread_info(cx, id, &cached)) {
        bool sub = cached.subagent;
        bool full = codex_full_child(&cached);
        bool has_kind = (cached.kind && cached.kind[0] != '\0');
        thread_info_free(&cached);
        if (sub) return true;
        if (full || has_kind) return false;
    }

    pthread_mutex_lock(&cx->session_mu);
    for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
        if (strcmp(s->id, id) == 0 && s->info.subagent) {
            pthread_mutex_unlock(&cx->session_mu);
            return true;
        }
    }
    pthread_mutex_unlock(&cx->session_mu);

    ThreadInfo *rows = NULL;
    size_t rcnt = 0;
    if (query_codex_threads(cx, "WHERE id=? LIMIT 1", id, NULL, &rows, &rcnt)) {
        if (rcnt == 1) {
            bool sub = rows[0].subagent;
            bool full = codex_full_child(&rows[0]);
            thread_list_free(rows, rcnt);
            if (sub) return true;
            if (full) return false;
        } else {
            thread_list_free(rows, rcnt);
        }
    }

    char db_path[768];
    if (!cx_copy_db_path(cx, db_path, sizeof(db_path))) {
        return false;
    }
    sqlite3 *db = open_codex_db_ro(db_path);
    if (!db) {
        return false;
    }
    bool found = false;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT child_thread_id FROM thread_spawn_edges WHERE child_thread_id=? LIMIT 1",
                           -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
        found = (sqlite3_step(stmt) == SQLITE_ROW);
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return found;
}

static bool list_subagents(CodexEngine *cx,
                           const char *parent,
                           ThreadInfo **out_agents,
                           size_t *out_count,
                           char *err_buf,
                           size_t err_cap) {
    *out_agents = NULL;
    *out_count = 0;
    if (!parent || parent[0] == '\0') {
        snprintf(err_buf, err_cap, "Choose A Parent Chat");
        return false;
    }

    ThreadInfo *raw = NULL;
    size_t rcnt = 0;
    const char *q1 =
        "WHERE (id IN (SELECT child_thread_id FROM thread_spawn_edges WHERE parent_thread_id=?) "
        "OR (CASE WHEN json_valid(source) THEN json_extract(source,'$.subagent.thread_spawn.parent_thread_id') END)=?) "
        "ORDER BY recency_at_ms DESC LIMIT 500";
    bool ok = query_codex_threads(cx, q1, parent, parent, &raw, &rcnt);
    if (!ok) {
        const char *q2 =
            "WHERE (CASE WHEN json_valid(source) THEN json_extract(source,'$.subagent.thread_spawn.parent_thread_id') END)=? "
            "ORDER BY recency_at_ms DESC LIMIT 500";
        ok = query_codex_threads(cx, q2, parent, NULL, &raw, &rcnt);
    }
    if (!ok) {
        snprintf(err_buf, err_cap, "Could Not List Subagents");
        return false;
    }

    size_t w = 0;
    for (size_t i = 0; i < rcnt; i++) {
        if (raw[i].subagent || !codex_full_child(&raw[i])) {
            if (w != i) {
                raw[w] = raw[i];
            }
            raw[w].subagent = true;
            free(raw[w].parent_id);
            raw[w].parent_id = cx_dup(parent);
            if (raw[w].rollout && raw[w].rollout[0] != '\0') {
                struct stat st;
                if (stat(raw[w].rollout, &st) == 0) {
                    RolloutStatus rs;
                    if (rollout_tail_status(raw[w].rollout, &st, &rs)) {
                        free(raw[w].last_msg);
                        raw[w].last_msg = rs.last_msg;
                        rs.last_msg = NULL;
                        free(raw[w].last_err);
                        raw[w].last_err = rs.last_err;
                        rs.last_err = NULL;
                        raw[w].turn_at = rs.turn_at;
                        free(raw[w].activity);
                        raw[w].activity = rs.activity;
                        rs.activity = NULL;
                        rollout_status_free(&rs);
                    }
                }
            }
            w++;
        } else {
            thread_info_free(&raw[i]);
        }
    }
    *out_agents = raw;
    *out_count = w;
    return true;
}

/* ============================================================================
 * Async WS Action Workers (so WS reader thread NEVER blocks!)
 * ============================================================================ */

typedef struct AsyncOpTask {
    CodexEngine *cx;
    Client *client;
    char op[32];
    char id[128];
    char nonce[128];
    char req_id[128];
    char method[128];
    char decision[64];
    char option_id[128];
    char turn_id[128];
    char query[512];
    char send_mode[32];
    char cwd[PATH_MAX];
    char *text;
    bool has_model;
    char model[128];
    bool has_effort;
    char effort[64];
    bool has_approval;
    char approval[64];
    bool has_sandbox;
    char sandbox[64];
    bool has_reviewer;
    char reviewer[64];
    char **images;
    size_t image_count;
    char *answers_json;
    bool takeover;
} AsyncOpTask;

static void async_op_task_free(AsyncOpTask *t) {
    if (!t) {
        return;
    }
    free(t->text);
    string_list_free(t->images, t->image_count);
    free(t->answers_json);
    free(t);
}

static bool validate_session_title(const char *val, char *out, size_t cap, char *err_buf, size_t err_cap) {
    if (!val) {
        snprintf(err_buf, err_cap, "Enter a chat title");
        return false;
    }
    const char *s = val;
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        len--;
    }
    if (len == 0) {
        snprintf(err_buf, err_cap, "Enter a chat title");
        return false;
    }
    if (len > 4096 || len >= cap) {
        snprintf(err_buf, err_cap, "Use a shorter chat title");
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 32 || c == 127) {
            snprintf(err_buf, err_cap, "Use a single line for the title");
            return false;
        }
    }
    memcpy(out, s, len);
    out[len] = '\0';
    return true;
}

typedef struct ExecMonitorTask {
    CodexEngine *cx;
    ExecRun *exec;
    int stdout_fd;
    int stderr_fd;
    Client *client;
    char nonce[128];
} ExecMonitorTask;

static void *exec_monitor_thread_main(void *arg) {
    ExecMonitorTask *mt = (ExecMonitorTask *)arg;
    CodexEngine *cx = mt->cx;
    ExecRun *x = mt->exec;

    (void)set_fd_nonblock(mt->stdout_fd);
    (void)set_fd_nonblock(mt->stderr_fd);

    StrBuf out_buf;
    StrBuf err_tail;
    strbuf_init(&out_buf);
    strbuf_init(&err_tail);

    bool sent_id = false;
    bool aborted_for_stop = false;
    char fail_msg[512];
    fail_msg[0] = '\0';
    uint64_t start_deadline = monotonic_ms() + 45000u;
    bool out_eof = false;
    bool err_eof = false;

    while (!out_eof || !err_eof) {
        if (cx_is_stopping(cx)) {
            aborted_for_stop = true;
            break;
        }
        if (!sent_id && monotonic_ms() >= start_deadline) {
            (void)kill(-x->pid, SIGKILL);
            snprintf(fail_msg, sizeof(fail_msg), "codex exec did not start a thread within 45 s");
            break;
        }
        struct pollfd pfds[2];
        int nfds = 0;
        if (!out_eof) {
            pfds[nfds].fd = mt->stdout_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (!err_eof) {
            pfds[nfds].fd = mt->stderr_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        int prc = poll(pfds, (nfds_t)nfds, 100);
        if (prc <= 0) {
            continue;
        }
        for (int i = 0; i < nfds; i++) {
            if (pfds[i].fd == mt->stdout_fd && (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                char tmp[8192];
                ssize_t n = read(mt->stdout_fd, tmp, sizeof(tmp));
                if (n > 0) {
                    (void)strbuf_append(&out_buf, tmp, (size_t)n);
                    for (;;) {
                        char *nl = out_buf.data ? (char *)memchr(out_buf.data, '\n', out_buf.len) : NULL;
                        if (!nl) break;
                        size_t llen = (size_t)(nl - out_buf.data);
                        yyjson_doc *doc = yyjson_read(out_buf.data, llen, 0);
                        size_t rem = out_buf.len - (llen + 1);
                        if (rem > 0) {
                            memmove(out_buf.data, nl + 1, rem);
                        }
                        out_buf.len = rem;
                        if (doc) {
                            yyjson_val *r = yyjson_doc_get_root(doc);
                            const char *et = jstr(r, "type");
                            if (strcmp(et, "thread.started") == 0 && !sent_id) {
                                const char *tid = jstr(r, "thread_id");
                                if (tid[0] != '\0') {
                                    sent_id = true;
                                    pthread_mutex_lock(&x->mu);
                                    snprintf(x->id, sizeof(x->id), "%s", tid);
                                    pthread_mutex_unlock(&x->mu);

                                    pthread_mutex_lock(&cx->mu);
                                    x->next = cx->execs;
                                    cx->execs = x;
                                    pthread_mutex_lock(&x->mu);
                                    x->refcount++;
                                    pthread_mutex_unlock(&x->mu);
                                    pthread_mutex_unlock(&cx->mu);

                                    char rpath[768];
                                    for (int w = 0; w < 80 && !cx_is_stopping(cx); w++) {
                                        if (rollout_find_by_id(cx->codex_home, tid, rpath, sizeof(rpath))) {
                                            break;
                                        }
                                        struct timespec ts = {0, 100000000L};
                                        (void)nanosleep(&ts, NULL);
                                    }
                                    cx_request_list_refresh(cx);

                                    yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
                                    if (adoc) {
                                        yyjson_mut_val *tv = yyjson_mut_strcpy(adoc, tid);
                                        cx_send_ack_extra(cx, mt->client, "new", "", mt->nonce,
                                                          true, NULL, "thread", tv, adoc);
                                        yyjson_mut_doc_free(adoc);
                                    }
                                }
                            } else if (strcmp(et, "turn.failed") == 0 && fail_msg[0] == '\0') {
                                yyjson_val *eo = yyjson_obj_get(r, "error");
                                if (eo && yyjson_is_obj(eo)) {
                                    char *em = error_text(jstr(eo, "message"));
                                    snprintf(fail_msg, sizeof(fail_msg), "%s", em ? em : "turn failed");
                                    free(em);
                                }
                            }
                            yyjson_doc_free(doc);
                        }
                    }
                } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                    out_eof = true;
                }
            } else if (pfds[i].fd == mt->stderr_fd && (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                char tmp[2048];
                ssize_t n = read(mt->stderr_fd, tmp, sizeof(tmp));
                if (n > 0) {
                    (void)strbuf_append(&err_tail, tmp, (size_t)n);
                    if (err_tail.len > 4096) {
                        size_t drop = err_tail.len - 4096;
                        memmove(err_tail.data, err_tail.data + drop, 4096);
                        err_tail.len = 4096;
                        err_tail.data[4096] = '\0';
                    }
                } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                    err_eof = true;
                }
            }
        }
    }

    close(mt->stdout_fd);
    close(mt->stderr_fd);

    int status = 0;
    if (aborted_for_stop) {
        /* Opus P1 #4: Immediate bounded shutdown without hanging on child exit */
        (void)kill(-x->pid, SIGTERM);
        uint64_t end_wait = monotonic_ms() + 200u;
        bool reaped = false;
        while (monotonic_ms() < end_wait) {
            pid_t w = waitpid(x->pid, &status, WNOHANG);
            if (w == x->pid || w < 0) {
                reaped = true;
                break;
            }
            struct timespec ts = {0, 20000000L};
            (void)nanosleep(&ts, NULL);
        }
        if (!reaped) {
            (void)kill(-x->pid, SIGKILL);
            while (waitpid(x->pid, &status, 0) < 0 && errno == EINTR) {}
        }
        pthread_mutex_lock(&x->mu);
        x->done = true;
        x->pid = -1;
        pthread_mutex_unlock(&x->mu);

        pthread_mutex_lock(&cx->mu);
        ExecRun **pp = &cx->execs;
        while (*pp) {
            if (*pp == x) {
                *pp = x->next;
                x->next = NULL;
                exec_run_unref(x);
                break;
            }
            pp = &(*pp)->next;
        }
        pthread_mutex_unlock(&cx->mu);

        strbuf_free(&out_buf);
        strbuf_free(&err_tail);
        exec_run_unref(x);
        free(mt);
        cx_job_leave(cx);
        return NULL;
    }

    while (waitpid(x->pid, &status, 0) < 0 && errno == EINTR) {}

    pthread_mutex_lock(&x->mu);
    x->pid = -1;
    pthread_mutex_unlock(&x->mu);

    if (!sent_id) {
        if (fail_msg[0] == '\0') {
            char *cl = clip_plain(err_tail.data ? err_tail.data : "process exited", 400);
            snprintf(fail_msg, sizeof(fail_msg), "codex exec exited: %s", cl ? cl : "");
            free(cl);
        }
        cx_send_ack(cx, mt->client, "new", "", mt->nonce, false, fail_msg);
        strbuf_free(&out_buf);
        strbuf_free(&err_tail);
        exec_run_unref(x);
        free(mt);
        cx_job_leave(cx);
        return NULL;
    }

    strbuf_free(&out_buf);
    strbuf_free(&err_tail);

    pthread_mutex_lock(&x->mu);
    x->done = true;
    QueuedMsg *queued = x->queued;
    size_t qcount = x->queued_count;
    x->queued = NULL;
    x->queued_count = 0;
    char tid[128];
    snprintf(tid, sizeof(tid), "%s", x->id);
    pthread_mutex_unlock(&x->mu);

    if (!cx_is_stopping(cx)) {
        struct timespec settle = {0, 300000000L};
        (void)nanosleep(&settle, NULL);
        codex_refresh_list(cx);

        pthread_mutex_lock(&cx->session_mu);
        for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
            if (strcmp(s->id, tid) == 0) {
                s->pending_send_meta = true;
                pthread_cond_signal(&cx->session_cv);
                break;
            }
        }
        pthread_mutex_unlock(&cx->session_mu);
    }

    if (qcount > 0) {
        StrBuf comb_text;
        strbuf_init(&comb_text);
        char **comb_imgs = NULL;
        size_t comb_icnt = 0;
        for (size_t i = 0; i < qcount; i++) {
            if (queued[i].text && queued[i].text[0] != '\0') {
                if (comb_text.len > 0) {
                    strbuf_append_str(&comb_text, "\n\n");
                }
                strbuf_append_str(&comb_text, queued[i].text);
            }
            for (size_t j = 0; j < queued[i].image_count; j++) {
                char **gi = (char **)realloc(comb_imgs, (comb_icnt + 1) * sizeof(char *));
                if (gi) {
                    comb_imgs = gi;
                    comb_imgs[comb_icnt++] = cx_dup(queued[i].images[j]);
                }
            }
            free(queued[i].text);
            string_list_free(queued[i].images, queued[i].image_count);
        }
        free(queued);

        if (!cx_is_stopping(cx)) {
            char send_err[512];
            send_err[0] = '\0';
            CodexLockInfo conflict;
            memset(&conflict, 0, sizeof(conflict));
            if (!send_message_sync(cx, tid, comb_text.data ? comb_text.data : "", "",
                                   comb_imgs, comb_icnt, false, &conflict, send_err, sizeof(send_err))) {
                yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
                if (adoc) {
                    yyjson_mut_val *ar = yyjson_mut_obj(adoc);
                    yyjson_mut_doc_set_root(adoc, ar);
                    yyjson_mut_obj_add_str(adoc, ar, "t", "ack");
                    yyjson_mut_obj_add_str(adoc, ar, "op", "send");
                    yyjson_mut_obj_add_strcpy(adoc, ar, "id", tid);
                    yyjson_mut_obj_add_bool(adoc, ar, "ok", false);
                    char msg[600];
                    snprintf(msg, sizeof(msg), "Queued message failed: %s", send_err);
                    char *clean = utf8_sanitize(msg, strlen(msg), NULL);
                    yyjson_mut_obj_add_strcpy(adoc, ar, "msg", clean ? clean : msg);
                    free(clean);
                    size_t alen = 0;
                    char *ajson = yyjson_mut_to_str(adoc, &alen);
                    yyjson_mut_doc_free(adoc);
                    if (ajson) {
                        hub_broadcast_thread(cx->hub, "codex", tid, ajson, alen);
                        free(ajson);
                    }
                }
            }
        }
        strbuf_free(&comb_text);
        string_list_free(comb_imgs, comb_icnt);
    }

    pthread_mutex_lock(&cx->mu);
    ExecRun **pp = &cx->execs;
    while (*pp) {
        if (*pp == x) {
            *pp = x->next;
            x->next = NULL;
            exec_run_unref(x);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&cx->mu);

    exec_run_unref(x);
    free(mt);
    cx_job_leave(cx);
    return NULL;
}

/* ============================================================================
 * Deep Full-Body On-Demand Search & Dynamic Approval Option Resolution
 * ============================================================================ */

static const char *cx_resolve_approve_decision(const char *option_id, const char *decision) {
    if (option_id && option_id[0] != '\0') {
        if (cx_streq_ci(option_id, "accept") || cx_streq_ci(option_id, "allow") ||
            cx_streq_ci(option_id, "allow_once") || cx_streq_ci(option_id, "approve") ||
            cx_streq_ci(option_id, "approved") || cx_streq_ci(option_id, "yes")) {
            return "accept";
        }
        if (cx_streq_ci(option_id, "acceptForSession") ||
            cx_streq_ci(option_id, "accept_for_session") ||
            cx_streq_ci(option_id, "allow_always") ||
            cx_streq_ci(option_id, "allow_session") ||
            cx_streq_ci(option_id, "always") ||
            cx_streq_ci(option_id, "allow_edits_for_session") ||
            cx_streq_ci(option_id, "enable_always_approve")) {
            return "acceptForSession";
        }
        if (cx_streq_ci(option_id, "decline") || cx_streq_ci(option_id, "deny") ||
            cx_streq_ci(option_id, "reject") || cx_streq_ci(option_id, "reject_once") ||
            cx_streq_ci(option_id, "reject_always") || cx_streq_ci(option_id, "abandoned") ||
            cx_streq_ci(option_id, "no")) {
            return "decline";
        }
        if (cx_streq_ci(option_id, "cancel") || cx_streq_ci(option_id, "cancelled")) {
            return "cancel";
        }
        return NULL;
    }
    if (decision && (strcmp(decision, "accept") == 0 ||
                     strcmp(decision, "acceptForSession") == 0 ||
                     strcmp(decision, "decline") == 0 ||
                     strcmp(decision, "cancel") == 0)) {
        return decision;
    }
    return NULL;
}

static bool cx_memcasestr_pos(const char *hay,
                              size_t hay_len,
                              const char *needle,
                              size_t needle_len,
                              size_t start_pos,
                              size_t *out_pos) {
    if (!hay || !needle || needle_len == 0 || hay_len < needle_len || start_pos > hay_len - needle_len) {
        return false;
    }
    unsigned char first = (unsigned char)tolower((unsigned char)needle[0]);
    size_t limit = hay_len - needle_len;
    for (size_t pos = start_pos; pos <= limit; pos++) {
        if ((unsigned char)tolower((unsigned char)hay[pos]) != first) {
            continue;
        }
        size_t j = 1u;
        while (j < needle_len &&
               tolower((unsigned char)hay[pos + j]) == tolower((unsigned char)needle[j])) {
            j++;
        }
        if (j == needle_len) {
            *out_pos = pos;
            return true;
        }
    }
    return false;
}

static bool cx_is_base64_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=' || c == '-' || c == '_';
}

static bool cx_is_base64_blob_at(const char *line, size_t len, size_t pos) {
    size_t left = pos;
    while (left > 0 && cx_is_base64_char((unsigned char)line[left - 1]) && (pos - left) < 220u) {
        left--;
    }
    size_t right = pos;
    while (right < len && cx_is_base64_char((unsigned char)line[right]) && (right - left) < 220u) {
        right++;
    }
    return (right - left) >= 200u;
}

static bool cx_is_unescaped_quote(const char *buf, size_t idx) {
    if (buf[idx] != '"') {
        return false;
    }
    size_t bs = 0u;
    size_t p = idx;
    while (p > 0 && buf[p - 1] == '\\') {
        bs++;
        p--;
    }
    return (bs & 1u) == 0u;
}

static bool cx_is_boilerplate_json_key(const char *key) {
    static const char *const k_skip[] = {
        "type", "role", "uuid", "parentUuid", "logicalParentUuid",
        "sessionId", "session_id", "signature", "encrypted_content",
        "data", "cwd", "gitBranch", "version", "slug", "id",
        "call_id", "tool_use_id", "requestId", "timestamp", "model",
        "turn_id", "item_id", "originator", "cli_version", "source"
    };
    if (!key || key[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < sizeof(k_skip) / sizeof(k_skip[0]); i++) {
        if (strcmp(key, k_skip[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool cx_match_is_body_string(const char *line,
                                    size_t len,
                                    size_t match_pos,
                                    size_t *out_val_start,
                                    size_t *out_val_end) {
    size_t open_q = match_pos;
    bool found_open = false;
    while (open_q > 0) {
        open_q--;
        if (cx_is_unescaped_quote(line, open_q)) {
            found_open = true;
            break;
        }
    }
    if (!found_open) {
        return false;
    }
    size_t close_q = match_pos;
    bool found_close = false;
    while (close_q < len) {
        if (cx_is_unescaped_quote(line, close_q)) {
            found_close = true;
            break;
        }
        close_q++;
    }
    if (!found_close) {
        close_q = len;
    }

    /* Skip if this quoted token is itself a JSON object key */
    size_t after = (close_q < len) ? (close_q + 1u) : len;
    while (after < len && (line[after] == ' ' || line[after] == '\t')) {
        after++;
    }
    if (after < len && line[after] == ':') {
        return false;
    }

    /* Inspect immediate preceding JSON key (if value is an object property) */
    if (open_q > 0) {
        size_t p = open_q;
        while (p > 0 && (line[p - 1] == ' ' || line[p - 1] == '\t')) {
            p--;
        }
        if (p > 0 && line[p - 1] == ':') {
            p--;
            while (p > 0 && (line[p - 1] == ' ' || line[p - 1] == '\t')) {
                p--;
            }
            if (p > 0 && line[p - 1] == '"') {
                size_t key_end = p - 1;
                size_t key_start = key_end;
                while (key_start > 0) {
                    key_start--;
                    if (cx_is_unescaped_quote(line, key_start)) {
                        size_t klen = key_end - (key_start + 1u);
                        if (klen > 0 && klen < 64u) {
                            char key_buf[64];
                            memcpy(key_buf, line + key_start + 1u, klen);
                            key_buf[klen] = '\0';
                            if (cx_is_boilerplate_json_key(key_buf)) {
                                return false;
                            }
                        }
                        break;
                    }
                }
            }
        }
    }

    *out_val_start = open_q + 1u;
    *out_val_end = close_q;
    return true;
}

static void cx_extract_body_snippet(const char *line,
                                    size_t val_start,
                                    size_t val_end,
                                    size_t match_pos,
                                    size_t qlen,
                                    char *out,
                                    size_t out_cap) {
    out[0] = '\0';
    if (out_cap < 16u || val_end <= val_start) {
        return;
    }
    size_t win_start = (match_pos > val_start + 50u) ? (match_pos - 50u) : val_start;
    if (win_start > val_start) {
        while (win_start > val_start && (((unsigned char)line[win_start] & 0xC0u) == 0x80u)) {
            win_start--;
        }
        if (win_start > val_start && line[win_start - 1] == '\\') {
            win_start++;
        }
    }
    size_t win_end = match_pos + qlen + 120u;
    if (win_end > val_end) {
        win_end = val_end;
    }
    if (win_end < val_end) {
        while (win_end > match_pos + qlen && (((unsigned char)line[win_end] & 0xC0u) == 0x80u)) {
            win_end--;
        }
    }

    char raw[320];
    size_t ri = 0u;
    bool prev_space = true;
    if (win_start > val_start && ri + 3u < sizeof(raw)) {
        raw[ri++] = '.';
        raw[ri++] = '.';
        raw[ri++] = '.';
        prev_space = false;
    }
    for (size_t p = win_start; p < win_end && ri + 4u < sizeof(raw); p++) {
        unsigned char c = (unsigned char)line[p];
        if (c == '\\' && p + 1u < win_end) {
            char nx = line[++p];
            if (nx == 'n' || nx == 'r' || nx == 't') {
                if (!prev_space) {
                    raw[ri++] = ' ';
                    prev_space = true;
                }
            } else if (nx == '"' || nx == '\\' || nx == '/') {
                raw[ri++] = nx;
                prev_space = false;
            } else if (nx == 'u' && p + 4u < win_end) {
                p += 4u;
                if (!prev_space) {
                    raw[ri++] = ' ';
                    prev_space = true;
                }
            }
            continue;
        }
        if (c < 0x20u || c == 0x7Fu) {
            if (!prev_space) {
                raw[ri++] = ' ';
                prev_space = true;
            }
            continue;
        }
        if (c == ' ') {
            if (!prev_space) {
                raw[ri++] = ' ';
                prev_space = true;
            }
            continue;
        }
        raw[ri++] = (char)c;
        prev_space = false;
    }
    while (ri > 0 && raw[ri - 1] == ' ') {
        ri--;
    }
    if (win_end < val_end && ri + 3u < sizeof(raw)) {
        raw[ri++] = '.';
        raw[ri++] = '.';
        raw[ri++] = '.';
    }
    raw[ri] = '\0';

    char *clean = utf8_sanitize(raw, ri, NULL);
    const char *src = clean ? clean : raw;
    char *clipped = clip_plain(src, 160u);
    snprintf(out, out_cap, "%s", clipped ? clipped : src);
    free(clipped);
    free(clean);
}

static bool cx_scan_line_for_body_match(const char *line,
                                        size_t len,
                                        const char *q,
                                        size_t qlen,
                                        char *out_snippet,
                                        size_t snippet_cap) {
    if (len < qlen || len > SEARCH_MAX_LINE_BYTES) {
        return false;
    }
    size_t pos = 0u;
    size_t found = 0u;
    while (cx_memcasestr_pos(line, len, q, qlen, pos, &found)) {
        if (!cx_is_base64_blob_at(line, len, found)) {
            size_t vs = 0u, ve = 0u;
            if (cx_match_is_body_string(line, len, found, &vs, &ve)) {
                /* Skip data:image/ and data:audio/ URI payloads */
                if ((ve - vs) > 11u &&
                    (strncmp(line + vs, "data:image/", 11u) == 0 ||
                     strncmp(line + vs, "data:audio/", 11u) == 0)) {
                    pos = ve;
                    continue;
                }
                cx_extract_body_snippet(line, vs, ve, found, qlen, out_snippet, snippet_cap);
                return true;
            }
        }
        pos = found + 1u;
    }
    return false;
}

static bool cx_scan_jsonl_body(const char *path,
                               const char *q,
                               size_t qlen,
                               char *chunk_buf,
                               size_t chunk_cap,
                               char *line_buf,
                               size_t line_cap,
                               char *out_snippet,
                               size_t snippet_cap) {
    if (!path || path[0] == '\0' || !q || qlen == 0) {
        return false;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return false;
    }

    size_t total_read = 0u;
    size_t line_len = 0u;
    bool skip_line = false;
    bool matched = false;

    while (total_read < SEARCH_MAX_FILE_BYTES && !matched) {
        size_t want = SEARCH_MAX_FILE_BYTES - total_read;
        if (want > chunk_cap) {
            want = chunk_cap;
        }
        ssize_t nr = read(fd, chunk_buf, want);
        if (nr <= 0) {
            break;
        }
        total_read += (size_t)nr;
        size_t off = 0u;
        while (off < (size_t)nr) {
            const char *nl = (const char *)memchr(chunk_buf + off, '\n', (size_t)nr - off);
            size_t seg = nl ? (size_t)(nl - (chunk_buf + off)) : ((size_t)nr - off);
            if (!skip_line) {
                if (line_len + seg <= line_cap) {
                    memcpy(line_buf + line_len, chunk_buf + off, seg);
                    line_len += seg;
                } else {
                    skip_line = true;
                    line_len = 0u;
                }
            }
            if (nl) {
                if (!skip_line && line_len > 0u) {
                    if (cx_scan_line_for_body_match(line_buf, line_len, q, qlen, out_snippet, snippet_cap)) {
                        matched = true;
                        break;
                    }
                }
                line_len = 0u;
                skip_line = false;
                off += seg + 1u;
            } else {
                off = (size_t)nr;
            }
        }
    }
    if (!matched && !skip_line && line_len > 0u) {
        if (cx_scan_line_for_body_match(line_buf, line_len, q, qlen, out_snippet, snippet_cap)) {
            matched = true;
        }
    }
    close(fd);
    return matched;
}

typedef struct CxSearchHit {
    ThreadInfo info;
    bool is_body_hit;
    char snippet[224];
} CxSearchHit;

static int cmp_cx_search_hit(const void *a, const void *b) {
    const CxSearchHit *ha = (const CxSearchHit *)a;
    const CxSearchHit *hb = (const CxSearchHit *)b;
    if (ha->is_body_hit != hb->is_body_hit) {
        return ha->is_body_hit ? 1 : -1;
    }
    if (ha->info.recency != hb->info.recency) {
        return (ha->info.recency > hb->info.recency) ? -1 : 1;
    }
    return strcmp(ha->info.id ? ha->info.id : "", hb->info.id ? hb->info.id : "");
}

static int cmp_cx_thread_recency(const void *a, const void *b) {
    const ThreadInfo *ta = (const ThreadInfo *)a;
    const ThreadInfo *tb = (const ThreadInfo *)b;
    if (ta->recency != tb->recency) {
        return (ta->recency > tb->recency) ? -1 : 1;
    }
    return strcmp(ta->id ? ta->id : "", tb->id ? tb->id : "");
}

static bool cx_thread_matches_group(const ThreadInfo *ti, const OrgSnapshot *org, const char *q) {
    if (!ti || !org || !q || q[0] == '\0' || ti->group_id_count == 0u || !ti->group_ids) {
        return false;
    }
    for (size_t gi = 0; gi < ti->group_id_count; gi++) {
        const char *gid = ti->group_ids[gi];
        if (!gid || gid[0] == '\0') {
            continue;
        }
        for (size_t oi = 0; oi < org->group_count; oi++) {
            if (org->groups[oi].id && strcmp(org->groups[oi].id, gid) == 0 &&
                org->groups[oi].name && strcasestr(org->groups[oi].name, q) != NULL) {
                return true;
            }
        }
    }
    return false;
}

static bool cx_thread_matches_meta(const ThreadInfo *ti, const OrgSnapshot *org, const char *q) {
    if (!ti || !q || q[0] == '\0') {
        return false;
    }
    if ((ti->title && strcasestr(ti->title, q) != NULL) ||
        (ti->display_title && strcasestr(ti->display_title, q) != NULL) ||
        (ti->preview && strcasestr(ti->preview, q) != NULL) ||
        (ti->cwd && strcasestr(ti->cwd, q) != NULL) ||
        (ti->last_msg && strcasestr(ti->last_msg, q) != NULL) ||
        (ti->id && strcasestr(ti->id, q) != NULL)) {
        return true;
    }
    return cx_thread_matches_group(ti, org, q);
}

static bool cx_hit_seen(const CxSearchHit *hits, size_t count, const char *id) {
    if (!id || id[0] == '\0') {
        return true;
    }
    for (size_t i = 0; i < count; i++) {
        if (hits[i].info.id && strcmp(hits[i].info.id, id) == 0) {
            return true;
        }
    }
    return false;
}

static bool cx_query_sqlite_lightweight(CodexEngine *cx,
                                        const char *sql_where,
                                        const char *like_pat,
                                        int limit,
                                        ThreadInfo **out_arr,
                                        size_t *out_count) {
    *out_arr = NULL;
    *out_count = 0;
    char db_path[768];
    if (!cx_copy_db_path(cx, db_path, sizeof(db_path))) {
        return false;
    }
    sqlite3 *db = open_codex_db_ro(db_path);
    if (!db) {
        return false;
    }
    StrBuf sql;
    strbuf_init(&sql);
    strbuf_append_str(&sql, k_thread_select_sql);
    strbuf_append(&sql, " ", 1);
    strbuf_append_str(&sql, sql_where);

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql.data, -1, &stmt, NULL);
    strbuf_free(&sql);
    if (rc != SQLITE_OK) {
        sqlite3_close(db);
        return false;
    }
    int param_idx = 1;
    if (like_pat) {
        sqlite3_bind_text(stmt, param_idx++, like_pat, -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int(stmt, param_idx, limit);

    ThreadInfo *arr = NULL;
    size_t count = 0;
    size_t cap = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (count == cap) {
            size_t ncap = cap ? (cap * 2u) : 64u;
            ThreadInfo *grown = (ThreadInfo *)realloc(arr, ncap * sizeof(ThreadInfo));
            if (!grown) {
                break;
            }
            arr = grown;
            cap = ncap;
        }
        ThreadInfo *ti = &arr[count++];
        memset(ti, 0, sizeof(*ti));
        ti->id = cx_dup(col_str(stmt, 0));
        ti->title = cx_dup(col_str(stmt, 1));
        ti->preview = cx_dup(col_str(stmt, 2));
        ti->cwd = cx_dup(col_str(stmt, 3));
        ti->source = cx_dup(col_str(stmt, 4));
        ti->origin = cx_dup(codex_origin_for_source(ti->source));
        ti->kind = cx_dup_nonempty(col_str(stmt, 5));
        ti->recency = sqlite3_column_int64(stmt, 6);
        ti->rollout = cx_dup(col_str(stmt, 7));
        ti->pinned = sqlite3_column_int(stmt, 8) != 0;
        ti->branch = cx_dup_nonempty(col_str(stmt, 9));
        ti->model = cx_dup_nonempty(col_str(stmt, 10));
        ti->effort = cx_dup_nonempty(col_str(stmt, 11));
        ti->approval = cx_dup_nonempty(col_str(stmt, 12));
        ti->sandbox = db_sandbox_map(col_str(stmt, 13));
        if (ti->kind && (strcmp(ti->kind, "subagent") == 0 || strcmp(ti->kind, "guardian_review") == 0)) {
            ti->subagent = true;
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    *out_arr = arr;
    *out_count = count;
    return true;
}

static void cx_handle_search_async(CodexEngine *cx, const AsyncOpTask *t) {
    /* Trim query */
    const char *qs = t->query;
    while (*qs && isspace((unsigned char)*qs)) {
        qs++;
    }
    size_t qlen = strlen(qs);
    while (qlen > 0 && isspace((unsigned char)qs[qlen - 1])) {
        qlen--;
    }
    char query[512];
    if (qlen >= sizeof(query)) {
        qlen = sizeof(query) - 1;
    }
    memcpy(query, qs, qlen);
    query[qlen] = '\0';

    if (qlen == 0u) {
        yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
        if (adoc) {
            yyjson_mut_val *tarr = yyjson_mut_arr(adoc);
            cx_send_ack_extra(cx, t->client, "search", t->id, t->nonce, true, NULL, "threads", tarr, adoc);
            yyjson_mut_doc_free(adoc);
        }
        return;
    }

    pthread_mutex_lock(&cx->mu);
    size_t init_cnt = cx->thread_count;
    pthread_mutex_unlock(&cx->mu);
    if (init_cnt == 0u) {
        codex_refresh_list(cx);
    }

    ThreadInfo *cached = NULL;
    size_t cached_cnt = 0;
    OrgSnapshot org;
    memset(&org, 0, sizeof(org));

    pthread_mutex_lock(&cx->mu);
    org_snapshot_clone(&org, &cx->org_state);
    if (cx->thread_count > 0u) {
        cached = (ThreadInfo *)calloc(cx->thread_count, sizeof(ThreadInfo));
        if (cached) {
            for (size_t i = 0; i < cx->thread_count; i++) {
                thread_info_copy(&cached[i], &cx->threads[i]);
            }
            cached_cnt = cx->thread_count;
        }
    }
    pthread_mutex_unlock(&cx->mu);

    CxSearchHit *hits = (CxSearchHit *)calloc(SEARCH_MAX_RESULTS, sizeof(CxSearchHit));
    size_t hit_cnt = 0u;

    /* Phase 1a: Metadata match across cached threads (title, displayTitle, preview, cwd, id, lastMsg, group names) */
    for (size_t i = 0; i < cached_cnt && hit_cnt < SEARCH_MAX_RESULTS && hits; i++) {
        if (cached[i].subagent) {
            continue;
        }
        if (cx_thread_matches_meta(&cached[i], &org, query) && !cx_hit_seen(hits, hit_cnt, cached[i].id)) {
            thread_info_copy(&hits[hit_cnt].info, &cached[i]);
            hits[hit_cnt].is_body_hit = false;
            hit_cnt++;
        }
    }

    /* Phase 1b: SQLite metadata match for older threads outside cached broadcast window */
    if (hit_cnt < SEARCH_MAX_RESULTS && hits) {
        char pat[520];
        pat[0] = '%';
        size_t pi = 1u;
        for (size_t i = 0; i < qlen && pi + 2u < sizeof(pat); i++) {
            pat[pi++] = (char)tolower((unsigned char)query[i]);
        }
        pat[pi++] = '%';
        pat[pi] = '\0';

        ThreadInfo *db_rows = NULL;
        size_t db_cnt = 0;
        const char *meta_where =
            "WHERE archived=0 AND preview<>'' AND coalesce(thread_source,'') NOT IN ('subagent','guardian_review') "
            "AND (lower(coalesce(name,'')) LIKE ?1 OR lower(coalesce(title,'')) LIKE ?1 "
            "OR lower(coalesce(first_user_message,'')) LIKE ?1 OR lower(coalesce(preview,'')) LIKE ?1 "
            "OR lower(coalesce(cwd,'')) LIKE ?1 OR lower(id) LIKE ?1) "
            "ORDER BY recency_at_ms DESC LIMIT ?2";
        if (cx_query_sqlite_lightweight(cx, meta_where, pat, (int)SEARCH_MAX_RESULTS, &db_rows, &db_cnt)) {
            apply_thread_organization(db_rows, db_cnt, &org);
            populate_codex_subagent_counts(cx, db_rows, db_cnt);
            for (size_t i = 0; i < db_cnt && hit_cnt < SEARCH_MAX_RESULTS; i++) {
                if (db_rows[i].subagent || cx_hit_seen(hits, hit_cnt, db_rows[i].id)) {
                    continue;
                }
                /* Overlay live cached entry if present */
                const ThreadInfo *src = &db_rows[i];
                for (size_t c = 0; c < cached_cnt; c++) {
                    if (cached[c].id && db_rows[i].id && strcmp(cached[c].id, db_rows[i].id) == 0) {
                        src = &cached[c];
                        break;
                    }
                }
                thread_info_copy(&hits[hit_cnt].info, src);
                hits[hit_cnt].is_body_hit = false;
                hit_cnt++;
            }
            thread_list_free(db_rows, db_cnt);
        }
    }

    /* Phase 2: Bounded on-demand streaming full-body scan across up to 250 remaining rollouts */
    if (hit_cnt < SEARCH_MAX_RESULTS && hits && !cx_is_stopping(cx)) {
        ThreadInfo *cands = NULL;
        size_t cand_cnt = 0;
        size_t cand_cap = 0;

        for (size_t i = 0; i < cached_cnt; i++) {
            if (cached[i].subagent || !cached[i].rollout || cached[i].rollout[0] == '\0') {
                continue;
            }
            if (cx_hit_seen(hits, hit_cnt, cached[i].id)) {
                continue;
            }
            if (cand_cnt == cand_cap) {
                size_t ncap = cand_cap ? (cand_cap * 2u) : 128u;
                ThreadInfo *grown = (ThreadInfo *)realloc(cands, ncap * sizeof(ThreadInfo));
                if (!grown) {
                    break;
                }
                cands = grown;
                cand_cap = ncap;
            }
            thread_info_copy(&cands[cand_cnt++], &cached[i]);
        }

        if (cand_cnt < SEARCH_MAX_SCAN_FILES) {
            ThreadInfo *extra = NULL;
            size_t extra_cnt = 0;
            const char *recent_where =
                "WHERE archived=0 AND preview<>'' AND coalesce(thread_source,'') NOT IN ('subagent','guardian_review') "
                "ORDER BY recency_at_ms DESC LIMIT ?1";
            if (cx_query_sqlite_lightweight(cx, recent_where, NULL, (int)SEARCH_MAX_SCAN_FILES, &extra, &extra_cnt)) {
                apply_thread_organization(extra, extra_cnt, &org);
                for (size_t i = 0; i < extra_cnt; i++) {
                    if (extra[i].subagent || !extra[i].rollout || extra[i].rollout[0] == '\0') {
                        continue;
                    }
                    if (cx_hit_seen(hits, hit_cnt, extra[i].id)) {
                        continue;
                    }
                    bool dup = false;
                    for (size_t j = 0; j < cand_cnt; j++) {
                        if (cands[j].id && extra[i].id && strcmp(cands[j].id, extra[i].id) == 0) {
                            dup = true;
                            break;
                        }
                    }
                    if (dup) {
                        continue;
                    }
                    if (cand_cnt == cand_cap) {
                        size_t ncap = cand_cap ? (cand_cap * 2u) : 128u;
                        ThreadInfo *grown = (ThreadInfo *)realloc(cands, ncap * sizeof(ThreadInfo));
                        if (!grown) {
                            break;
                        }
                        cands = grown;
                        cand_cap = ncap;
                    }
                    thread_info_copy(&cands[cand_cnt++], &extra[i]);
                }
                thread_list_free(extra, extra_cnt);
            }
        }

        if (cand_cnt > 1u) {
            qsort(cands, cand_cnt, sizeof(ThreadInfo), cmp_cx_thread_recency);
        }
        size_t scan_limit = (cand_cnt < SEARCH_MAX_SCAN_FILES) ? cand_cnt : SEARCH_MAX_SCAN_FILES;

        char *chunk_buf = (char *)malloc(SEARCH_CHUNK_BYTES);
        char *line_buf = (char *)malloc(SEARCH_MAX_LINE_BYTES);
        if (chunk_buf && line_buf) {
            for (size_t i = 0; i < scan_limit && hit_cnt < SEARCH_MAX_RESULTS && !cx_is_stopping(cx); i++) {
                char snip[224];
                snip[0] = '\0';
                if (cx_scan_jsonl_body(cands[i].rollout, query, qlen,
                                       chunk_buf, SEARCH_CHUNK_BYTES,
                                       line_buf, SEARCH_MAX_LINE_BYTES,
                                       snip, sizeof(snip))) {
                    thread_info_copy(&hits[hit_cnt].info, &cands[i]);
                    hits[hit_cnt].is_body_hit = true;
                    snprintf(hits[hit_cnt].snippet, sizeof(hits[hit_cnt].snippet), "%s", snip);
                    hit_cnt++;
                }
            }
        }
        free(line_buf);
        free(chunk_buf);
        thread_list_free(cands, cand_cnt);
    }

    if (hit_cnt > 1u) {
        qsort(hits, hit_cnt, sizeof(CxSearchHit), cmp_cx_search_hit);
    }

    yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
    if (adoc) {
        yyjson_mut_val *tarr = yyjson_mut_arr(adoc);
        for (size_t i = 0; i < hit_cnt && hits; i++) {
            yyjson_mut_val *tv = thread_info_to_yyjson(adoc, &hits[i].info);
            if (tv) {
                if (hits[i].is_body_hit && hits[i].snippet[0] != '\0') {
                    yyjson_mut_obj_add_strcpy(adoc, tv, "snippet", hits[i].snippet);
                }
                yyjson_mut_arr_append(tarr, tv);
            }
        }
        cx_send_ack_extra(cx, t->client, "search", t->id, t->nonce, true, NULL, "threads", tarr, adoc);
        yyjson_mut_doc_free(adoc);
    }

    if (hits) {
        for (size_t i = 0; i < hit_cnt; i++) {
            thread_info_free(&hits[i].info);
        }
        free(hits);
    }
    thread_list_free(cached, cached_cnt);
    org_snapshot_free(&org);
}

static void *async_op_thread_main(void *arg) {
    AsyncOpTask *t = (AsyncOpTask *)arg;
    CodexEngine *cx = t->cx;
    char err_buf[512];
    err_buf[0] = '\0';
    CodexLockInfo conflict;
    memset(&conflict, 0, sizeof(conflict));

    if (strcmp(t->op, "search") == 0) {
        cx_handle_search_async(cx, t);
    } else if (strcmp(t->op, "group") == 0) {
        OrgSnapshot org;
        memset(&org, 0, sizeof(org));
        ThreadInfo *fallback = NULL;
        size_t fb_count = 0;

        pthread_mutex_lock(&cx->mu);
        org_snapshot_clone(&org, &cx->org_state);
        if (cx->thread_count > 0) {
            fallback = (ThreadInfo *)calloc(cx->thread_count, sizeof(ThreadInfo));
            if (fallback) {
                for (size_t i = 0; i < cx->thread_count; i++) {
                    thread_info_copy(&fallback[i], &cx->threads[i]);
                }
                fb_count = cx->thread_count;
            }
        }
        pthread_mutex_unlock(&cx->mu);

        char db_path[768];
        if (cx_copy_db_path(cx, db_path, sizeof(db_path))) {
            char **all_ids = NULL;
            size_t all_cnt = 0;
            if (codex_org_all_ids(cx, fallback, fb_count, &all_ids, &all_cnt)) {
                OrgSnapshot fresh;
                if (load_codex_organization(cx, all_ids, all_cnt, &fresh)) {
                    org_snapshot_free(&org);
                    org = fresh;
                }
                string_list_free(all_ids, all_cnt);
            }
        }
        apply_fork_links(cx, &org);

        if (!org_has_group(&org, t->id)) {
            cx_send_ack(cx, t->client, "group", t->id, t->nonce, false, "This group is no longer available");
        } else {
            bool *in_group = (org.placement_count > 0) ? (bool *)calloc(org.placement_count, sizeof(bool)) : NULL;
            if (in_group) {
                for (size_t i = 0; i < org.placement_count; i++) {
                    const OrgPlacement *p = &org.placements[i];
                    if (p->archived || (p->relation && strcmp(p->relation, "subagent") == 0)) continue;
                    for (size_t g = 0; g < p->group_id_count; g++) {
                        if (strcmp(p->group_ids[g], t->id) == 0) {
                            in_group[i] = true;
                            break;
                        }
                    }
                }
                for (int pass = 0; pass < 32; pass++) {
                    bool chg = false;
                    for (size_t i = 0; i < org.placement_count; i++) {
                        const OrgPlacement *p = &org.placements[i];
                        if (in_group[i] || p->archived || !p->parent_id ||
                            (p->relation && strcmp(p->relation, "subagent") == 0)) continue;
                        for (size_t j = 0; j < org.placement_count; j++) {
                            if (in_group[j] && strcmp(org.placements[j].thread_id, p->parent_id) == 0) {
                                in_group[i] = true;
                                chg = true;
                                break;
                            }
                        }
                    }
                    if (!chg) break;
                }
                for (int pass = 0; pass < 32; pass++) {
                    bool chg = false;
                    for (size_t i = 0; i < org.placement_count; i++) {
                        if (!in_group[i] || !org.placements[i].parent_id) continue;
                        for (size_t j = 0; j < org.placement_count; j++) {
                            const OrgPlacement *par = &org.placements[j];
                            if (!in_group[j] && !par->archived &&
                                !(par->relation && strcmp(par->relation, "subagent") == 0) &&
                                strcmp(par->thread_id, org.placements[i].parent_id) == 0) {
                                in_group[j] = true;
                                chg = true;
                                break;
                            }
                        }
                    }
                    if (!chg) break;
                }
            }

            StrBuf where_sql;
            strbuf_init(&where_sql);
            size_t mem_cnt = 0;
            strbuf_append_str(&where_sql, "WHERE archived=0 AND preview<>'' AND id IN (");
            for (size_t i = 0; i < org.placement_count; i++) {
                if (!in_group || !in_group[i]) continue;
                if (valid_org_id(org.placements[i].thread_id)) {
                    if (mem_cnt > 0) strbuf_append(&where_sql, ",", 1);
                    strbuf_append(&where_sql, "'", 1);
                    for (const char *p = org.placements[i].thread_id; *p != '\0'; p++) {
                        if (*p == '\'') strbuf_append_str(&where_sql, "''");
                        else strbuf_append(&where_sql, p, 1);
                    }
                    strbuf_append(&where_sql, "'", 1);
                    mem_cnt++;
                }
            }
            strbuf_append_str(&where_sql, ") ORDER BY recency_at_ms DESC LIMIT 1000");

            ThreadInfo *gthreads = NULL;
            size_t gtcount = 0;
            if (mem_cnt > 0) {
                if (!query_codex_threads(cx, where_sql.data, NULL, NULL, &gthreads, &gtcount)) {
                    gthreads = (ThreadInfo *)calloc(fb_count, sizeof(ThreadInfo));
                    if (gthreads) {
                        for (size_t i = 0; i < fb_count; i++) {
                            for (size_t j = 0; j < org.placement_count; j++) {
                                if (in_group && in_group[j] &&
                                    strcmp(org.placements[j].thread_id, fallback[i].id) == 0) {
                                    thread_info_copy(&gthreads[gtcount++], &fallback[i]);
                                    break;
                                }
                            }
                        }
                    }
                } else {
                    populate_codex_subagent_counts(cx, gthreads, gtcount);
                }
                apply_thread_organization(gthreads, gtcount, &org);
            }
            strbuf_free(&where_sql);
            free(in_group);

            yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
            if (adoc) {
                yyjson_mut_val *tarr = yyjson_mut_arr(adoc);
                for (size_t i = 0; i < gtcount; i++) {
                    yyjson_mut_arr_append(tarr, thread_info_to_yyjson(adoc, &gthreads[i]));
                }
                cx_send_ack_extra(cx, t->client, "group", t->id, t->nonce, true, NULL, "threads", tarr, adoc);
                yyjson_mut_doc_free(adoc);
            }
            thread_list_free(gthreads, gtcount);
        }
        thread_list_free(fallback, fb_count);
        org_snapshot_free(&org);
    } else if (strcmp(t->op, "project") == 0) {
        ThreadInfo *ts = NULL;
        size_t tcnt = 0;
        if (!query_codex_threads(cx,
                                 "WHERE archived=0 AND preview<>'' AND cwd=? ORDER BY recency_at_ms DESC LIMIT 500",
                                 t->cwd, NULL, &ts, &tcnt)) {
            cx_send_ack(cx, t->client, "project", t->id, t->nonce, false, "Could not list project threads");
        } else {
            populate_codex_subagent_counts(cx, ts, tcnt);
            pthread_mutex_lock(&cx->mu);
            for (size_t i = 0; i < tcnt; i++) {
                for (size_t j = 0; j < cx->thread_count; j++) {
                    if (strcmp(cx->threads[j].id, ts[i].id) == 0) {
                        thread_info_free(&ts[i]);
                        thread_info_copy(&ts[i], &cx->threads[j]);
                        break;
                    }
                }
            }
            pthread_mutex_unlock(&cx->mu);

            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            if (doc) {
                yyjson_mut_val *r = yyjson_mut_obj(doc);
                yyjson_mut_doc_set_root(doc, r);
                yyjson_mut_obj_add_str(doc, r, "t", "project");
                yyjson_mut_obj_add_strcpy(doc, r, "cwd", t->cwd);
                yyjson_mut_val *tarr = yyjson_mut_obj_add_arr(doc, r, "threads");
                for (size_t i = 0; i < tcnt; i++) {
                    yyjson_mut_arr_append(tarr, thread_info_to_yyjson(doc, &ts[i]));
                }
                size_t jlen = 0;
                char *json = yyjson_mut_to_str(doc, &jlen);
                yyjson_mut_doc_free(doc);
                if (json) {
                    cx_push_client(cx, t->client, json, jlen);
                    free(json);
                }
            }
            thread_list_free(ts, tcnt);
        }
    } else if (strcmp(t->op, "archive") == 0 || strcmp(t->op, "unarchive") == 0) {
        if (t->id[0] == '\0') {
            cx_send_ack(cx, t->client, t->op, t->id, t->nonce, false, "missing thread id");
        } else if (cx->app_server && codex_appserver_mode(cx->app_server) == APPSRV_DAEMON_WS) {
            yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_strcpy(pdoc, p, "threadId", t->id);
            char mname[64];
            snprintf(mname, sizeof(mname), "thread/%s", t->op);
            AppServerResponse resp;
            RelayStatus st = codex_appserver_call(cx->app_server, mname, p, APPSRV_RPC_TIMEOUT_MS, &resp);
            if (st == STATUS_OK) {
                codex_refresh_list(cx);
                cx_send_ack(cx, t->client, t->op, t->id, t->nonce, true, NULL);
            } else {
                cx_send_ack(cx, t->client, t->op, t->id, t->nonce, false, resp.error_msg);
            }
            appserver_response_free(&resp);
            yyjson_mut_doc_free(pdoc);
        } else if (codex_check_writer_lock(cx->codex_home, t->id, NULL, &conflict)) {
            cx_send_owner_busy_ack(cx, t->client, t->op, t->id, t->nonce, &conflict);
        } else if (cx->codex_bin[0] == '\0') {
            cx_send_ack(cx, t->client, t->op, t->id, t->nonce, false, "codex CLI not found");
        } else {
            size_t ecnt = 0;
            char **envp = build_codex_env(cx->cfg.home_dir, &ecnt);
            char *argv[] = {cx->codex_bin, t->op, t->id, NULL};
            StrBuf out;
            int rc = spawn_capture_output(cx->codex_bin, argv, envp, 30000, true, 65536, &out);
            free_envp(envp, ecnt);
            if (rc == 0) {
                codex_refresh_list(cx);
                cx_send_ack(cx, t->client, t->op, t->id, t->nonce, true, NULL);
            } else {
                char *cl = clip_plain(out.data ? out.data : "command failed", 300);
                snprintf(err_buf, sizeof(err_buf), "codex %s: %s", t->op, cl ? cl : "");
                free(cl);
                cx_send_ack(cx, t->client, t->op, t->id, t->nonce, false, err_buf);
            }
            strbuf_free(&out);
        }
    } else if (strcmp(t->op, "rename") == 0) {
        char clean_title[4100];
        if (!validate_session_title(t->text, clean_title, sizeof(clean_title), err_buf, sizeof(err_buf))) {
            cx_send_ack(cx, t->client, "rename", t->id, t->nonce, false, err_buf);
        } else {
            yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_strcpy(pdoc, p, "threadId", t->id);
            yyjson_mut_obj_add_strcpy(pdoc, p, "name", clean_title);
            bool ok = codex_metadata_action(cx, "thread/name/set", p, NULL, 0, err_buf, sizeof(err_buf));
            yyjson_mut_doc_free(pdoc);
            if (ok) {
                cx_request_list_refresh(cx);
                yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *tv = yyjson_mut_strcpy(adoc, t->text ? t->text : "");
                cx_send_ack_extra(cx, t->client, "rename", t->id, t->nonce, true, NULL, "title", tv, adoc);
                yyjson_mut_doc_free(adoc);
            } else {
                cx_send_ack(cx, t->client, "rename", t->id, t->nonce, false, err_buf);
            }
        }
    } else if (strcmp(t->op, "fork") == 0) {
        char child_id[128];
        child_id[0] = '\0';
        yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *p = yyjson_mut_obj(pdoc);
        yyjson_mut_doc_set_root(pdoc, p);
        yyjson_mut_obj_add_strcpy(pdoc, p, "threadId", t->id);
        if (t->turn_id[0] != '\0') {
            yyjson_mut_obj_add_strcpy(pdoc, p, "lastTurnId", t->turn_id);
        }
        yyjson_mut_obj_add_bool(pdoc, p, "excludeTurns", true);
        yyjson_mut_obj_add_bool(pdoc, p, "deferGoalContinuation", true);
        bool ok = codex_metadata_action(cx, "thread/fork", p, child_id, sizeof(child_id), err_buf, sizeof(err_buf));
        yyjson_mut_doc_free(pdoc);
        if (ok && child_id[0] != '\0') {
            save_fork_link(cx, child_id, t->id);
            cx_request_list_refresh(cx);
            yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *tv = yyjson_mut_strcpy(adoc, child_id);
            cx_send_ack_extra(cx, t->client, "fork", t->id, t->nonce, true, NULL, "thread", tv, adoc);
            yyjson_mut_doc_free(adoc);
        } else {
            if (err_buf[0] == '\0') {
                snprintf(err_buf, sizeof(err_buf), "Codex did not return the new chat");
            }
            cx_send_ack(cx, t->client, "fork", t->id, t->nonce, false, err_buf);
        }
    } else if (strcmp(t->op, "new") == 0) {
        const char *raw_text = t->text ? t->text : "";
        while (*raw_text && isspace((unsigned char)*raw_text)) {
            raw_text++;
        }
        size_t tlen = strlen(raw_text);
        while (tlen > 0 && isspace((unsigned char)raw_text[tlen - 1])) {
            tlen--;
        }
        if (tlen == 0) {
            cx_send_ack(cx, t->client, "new", "", t->nonce, false, "empty prompt");
        } else {
            char cwd[PATH_MAX];
            if (t->cwd[0] == '\0') {
                snprintf(cwd, sizeof(cwd), "%s", cx->cfg.home_dir);
            } else if (strncmp(t->cwd, "~/", 2) == 0) {
                snprintf(cwd, sizeof(cwd), "%s/%s", cx->cfg.home_dir, t->cwd + 2);
            } else {
                snprintf(cwd, sizeof(cwd), "%s", t->cwd);
            }
            struct stat dst;
            if (stat(cwd, &dst) != 0 || !S_ISDIR(dst.st_mode)) {
                snprintf(err_buf, sizeof(err_buf), "folder %s does not exist", cwd);
                cx_send_ack(cx, t->client, "new", "", t->nonce, false, err_buf);
            } else if (!check_uploads_list(cx->cfg.home_dir, t->images, t->image_count, err_buf, sizeof(err_buf))) {
                cx_send_ack(cx, t->client, "new", "", t->nonce, false, err_buf);
            } else {
                /* Tier 1 / Tier 3 app-server thread/start + turn/start (instant live sync!) */
                bool handled_via_appserver = false;
                if (cx->app_server) {
                    if (codex_appserver_mode(cx->app_server) == APPSRV_NONE &&
                        codex_appserver_daemon_socket_exists(cx->app_server)) {
                        (void)codex_appserver_connect_daemon(cx->app_server);
                    }
                    if (codex_appserver_mode(cx->app_server) == APPSRV_NONE && cx->codex_bin[0] != '\0') {
                        (void)codex_appserver_connect_stdio(cx->app_server);
                    }
                    AppServerMode amode = codex_appserver_mode(cx->app_server);
                    if (amode == APPSRV_DAEMON_WS || amode == APPSRV_STDIO) {
                        char *trimmed = cx_dupn(raw_text, tlen);
                        yyjson_mut_doc *sdoc = yyjson_mut_doc_new(NULL);
                        yyjson_mut_val *sp = yyjson_mut_obj(sdoc);
                        yyjson_mut_doc_set_root(sdoc, sp);
                        yyjson_mut_obj_add_strcpy(sdoc, sp, "cwd", cwd);
                        if (t->has_model && t->model[0] != '\0') {
                            yyjson_mut_obj_add_strcpy(sdoc, sp, "model", t->model);
                        }
                        if (t->has_effort && t->effort[0] != '\0') {
                            yyjson_mut_val *cfg_o = yyjson_mut_obj_add_obj(sdoc, sp, "config");
                            yyjson_mut_obj_add_strcpy(sdoc, cfg_o, "model_reasoning_effort", t->effort);
                        }
                        AppServerResponse sresp;
                        RelayStatus sst = codex_appserver_call(cx->app_server, "thread/start", sp,
                                                               APPSRV_RPC_TIMEOUT_MS, &sresp);
                        yyjson_mut_doc_free(sdoc);
                        if (sst == STATUS_OK && sresp.result && yyjson_is_obj(sresp.result)) {
                            yyjson_val *th = yyjson_obj_get(sresp.result, "thread");
                            const char *new_id = jstr(th, "id");
                            if (new_id[0] != '\0') {
                                handled_via_appserver = true;
                                ThreadInfo info;
                                memset(&info, 0, sizeof(info));
                                info.id = cx_dup(new_id);
                                info.title = clip_plain(trimmed ? trimmed : "", 80);
                                info.cwd = cx_dup(cwd);
                                info.rollout = cx_dup(jstr(th, "path"));

                                SessionTransport tr = (amode == APPSRV_DAEMON_WS) ? SESS_DAEMON_WS : SESS_STDIO;
                                pthread_mutex_lock(&cx->session_mu);
                                CodexSession *s = ensure_session_locked(cx, new_id, &info);
                                if (s) {
                                    state_apply_resume_result_locked(cx, s, tr, sresp.result, NULL);
                                }
                                pthread_mutex_unlock(&cx->session_mu);
                                thread_info_free(&info);

                                LiveInfo li;
                                memset(&li, 0, sizeof(li));
                                li.transport = tr;
                                bool ok = send_message_appserver(cx, new_id, &li, trimmed ? trimmed : "",
                                                                 "", t->images, t->image_count,
                                                                 err_buf, sizeof(err_buf));
                                codex_refresh_list(cx);
                                if (ok) {
                                    yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
                                    yyjson_mut_val *tv = yyjson_mut_strcpy(adoc, new_id);
                                    cx_send_ack_extra(cx, t->client, "new", "", t->nonce, true, NULL, "thread", tv, adoc);
                                    yyjson_mut_doc_free(adoc);
                                } else {
                                    cx_send_ack(cx, t->client, "new", "", t->nonce, false, err_buf);
                                }
                            }
                        }
                        appserver_response_free(&sresp);
                        free(trimmed);
                    }
                }

                /* Last-resort fallback to codex exec if app-server unavailable */
                if (!handled_via_appserver) {
                    if (cx->codex_bin[0] == '\0') {
                        cx_send_ack(cx, t->client, "new", "", t->nonce, false, "codex CLI not found");
                    } else {
                        char *trimmed = cx_dupn(raw_text, tlen);
                        char effort_arg[128];
                        effort_arg[0] = '\0';
                        char **argv = (char **)calloc(16 + t->image_count * 2, sizeof(char *));
                        size_t argc = 0;
                        argv[argc++] = cx->codex_bin;
                        argv[argc++] = (char *)"exec";
                        argv[argc++] = (char *)"--json";
                        argv[argc++] = (char *)"--skip-git-repo-check";
                        argv[argc++] = (char *)"-C";
                        argv[argc++] = cwd;
                        if (t->has_model && t->model[0] != '\0') {
                            argv[argc++] = (char *)"-m";
                            argv[argc++] = t->model;
                        }
                        if (t->has_effort && t->effort[0] != '\0') {
                            snprintf(effort_arg, sizeof(effort_arg), "model_reasoning_effort=\"%s\"", t->effort);
                            argv[argc++] = (char *)"-c";
                            argv[argc++] = effort_arg;
                        }
                        for (size_t i = 0; i < t->image_count; i++) {
                            argv[argc++] = (char *)"-i";
                            argv[argc++] = t->images[i];
                        }
                        argv[argc++] = (char *)"--";
                        argv[argc++] = trimmed;
                        argv[argc] = NULL;

                        int out_p[2] = {-1, -1};
                        int err_p[2] = {-1, -1};
                        if (pipe(out_p) != 0 || pipe(err_p) != 0) {
                            if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
                            if (err_p[0] >= 0) { close(err_p[0]); close(err_p[1]); }
                            free(argv);
                            free(trimmed);
                            cx_send_ack(cx, t->client, "new", "", t->nonce, false, "pipe failed");
                        } else {
                            (void)set_fd_cloexec(out_p[0]);
                            (void)set_fd_cloexec(out_p[1]);
                            (void)set_fd_cloexec(err_p[0]);
                            (void)set_fd_cloexec(err_p[1]);

                            posix_spawn_file_actions_t actions;
                            (void)posix_spawn_file_actions_init(&actions);
                            (void)posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
                            (void)posix_spawn_file_actions_adddup2(&actions, out_p[1], STDOUT_FILENO);
                            (void)posix_spawn_file_actions_adddup2(&actions, err_p[1], STDERR_FILENO);
                            (void)posix_spawn_file_actions_addclose(&actions, out_p[0]);
                            (void)posix_spawn_file_actions_addclose(&actions, out_p[1]);
                            (void)posix_spawn_file_actions_addclose(&actions, err_p[0]);
                            (void)posix_spawn_file_actions_addclose(&actions, err_p[1]);
                            (void)SPAWN_ADDCHDIR(&actions, cwd);

                            posix_spawnattr_t attr;
                            (void)posix_spawnattr_init(&attr);
                            short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
                            flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
                            (void)posix_spawnattr_setflags(&attr, flags);
                            (void)posix_spawnattr_setpgroup(&attr, 0);

                            size_t ecnt = 0;
                            char **envp = build_codex_env(cx->cfg.home_dir, &ecnt);
                            pid_t pid = 0;
                            int rc = posix_spawn(&pid, cx->codex_bin, &actions, &attr, argv, envp ? envp : environ);
                            posix_spawnattr_destroy(&attr);
                            posix_spawn_file_actions_destroy(&actions);
                            free_envp(envp, ecnt);
                            free(argv);
                            close(out_p[1]);
                            close(err_p[1]);

                            if (rc != 0) {
                                close(out_p[0]);
                                close(err_p[0]);
                                free(trimmed);
                                cx_send_ack(cx, t->client, "new", "", t->nonce, false, "failed to launch codex exec");
                            } else {
                                ExecRun *x = (ExecRun *)calloc(1, sizeof(ExecRun));
                                ExecMonitorTask *mt = (ExecMonitorTask *)calloc(1, sizeof(ExecMonitorTask));
                                if (!x || !mt) {
                                    (void)kill(-pid, SIGKILL);
                                    int st_reap = 0;
                                    (void)waitpid(pid, &st_reap, 0);
                                    close(out_p[0]);
                                    close(err_p[0]);
                                    free(x);
                                    free(mt);
                                    free(trimmed);
                                    cx_send_ack(cx, t->client, "new", "", t->nonce, false, "out of memory");
                                } else {
                                    pthread_mutex_init(&x->mu, NULL);
                                    x->pid = pid;
                                    x->prompt = trimmed;
                                    x->refcount = 1;
                                    mt->cx = cx;
                                    mt->exec = x;
                                    mt->stdout_fd = out_p[0];
                                    mt->stderr_fd = err_p[0];
                                    mt->client = t->client;
                                    snprintf(mt->nonce, sizeof(mt->nonce), "%s", t->nonce);

                                    cx_job_enter(cx);
                                    pthread_t tid;
                                    if (pthread_create(&tid, NULL, exec_monitor_thread_main, mt) == 0) {
                                        (void)pthread_detach(tid);
                                    } else {
                                        cx_job_leave(cx);
                                        (void)kill(-pid, SIGKILL);
                                        int st_reap = 0;
                                        (void)waitpid(pid, &st_reap, 0);
                                        close(out_p[0]);
                                        close(err_p[0]);
                                        exec_run_unref(x);
                                        free(mt);
                                        cx_send_ack(cx, t->client, "new", "", t->nonce, false, "failed to monitor exec");
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    } else if (strcmp(t->op, "send") == 0) {
        bool ok = send_message_sync(cx, t->id, t->text ? t->text : "", t->send_mode,
                                    t->images, t->image_count, t->takeover,
                                    &conflict, err_buf, sizeof(err_buf));
        if (!ok && conflict.locked) {
            cx_send_owner_busy_ack(cx, t->client, "send", t->id, t->nonce, &conflict);
        } else {
            cx_send_ack(cx, t->client, "send", t->id, t->nonce, ok, ok ? NULL : err_buf);
        }
    } else if (strcmp(t->op, "stop") == 0) {
        LiveInfo li;
        if (!session_snapshot_live(cx, t->id, &li)) {
            cx_send_ack(cx, t->client, "stop", t->id, t->nonce, false, "thread is not open");
        } else if (li.transport == SESS_DAEMON_WS || li.transport == SESS_STDIO) {
            bool ok = true;
            for (int attempt = 0; attempt < 10; attempt++) {
                (void)session_snapshot_live(cx, t->id, &li);
                if (!li.running || li.turn_id[0] == '\0') {
                    ok = true;
                    break;
                }
                yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *p = yyjson_mut_obj(pdoc);
                yyjson_mut_doc_set_root(pdoc, p);
                yyjson_mut_obj_add_strcpy(pdoc, p, "threadId", t->id);
                yyjson_mut_obj_add_strcpy(pdoc, p, "turnId", li.turn_id);
                AppServerResponse resp;
                RelayStatus st = codex_appserver_call(cx->app_server, "turn/interrupt", p,
                                                      APPSRV_RPC_TIMEOUT_MS, &resp);
                yyjson_mut_doc_free(pdoc);
                if (st == STATUS_OK) {
                    appserver_response_free(&resp);
                    ok = true;
                    break;
                }
                snprintf(err_buf, sizeof(err_buf), "%s", resp.error_msg);
                appserver_response_free(&resp);
                bool starting = (strstr(err_buf, "no active turn") != NULL ||
                                 strstr(err_buf, "No active turn") != NULL ||
                                 strstr(err_buf, "expected active turn") != NULL);
                if (!starting || attempt == 9) {
                    ok = false;
                    break;
                }
                struct timespec ts = {0, 100000000L};
                (void)nanosleep(&ts, NULL);
            }
            cx_send_ack(cx, t->client, "stop", t->id, t->nonce, ok, ok ? NULL : err_buf);
        } else {
            yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", t->id);
            yyjson_mut_obj_add_str(pdoc, p, "mode", "user-stop");
            int ver_override = -1;
            if (li.turn_id[0] != '\0') {
                yyjson_mut_obj_add_strcpy(pdoc, p, "expectedTurnId", li.turn_id);
            } else {
                ver_override = 3;
            }
            IpcResponse resp;
            RelayStatus st = ipc_request(cx->ipc, "thread-follower-interrupt-turn", p,
                                         li.owner, IPC_TIMEOUT_MS, ver_override, &resp);
            cx_send_ack(cx, t->client, "stop", t->id, t->nonce, st == STATUS_OK, st == STATUS_OK ? NULL : resp.error_msg);
            ipc_response_free(&resp);
            yyjson_mut_doc_free(pdoc);
        }
    } else if (strcmp(t->op, "wake") == 0) {
        LiveInfo li;
        bool ok = ensure_thread_live_3tier(cx, t->id, t->takeover, &li, &conflict, err_buf, sizeof(err_buf));
        if (!ok && conflict.locked) {
            cx_send_owner_busy_ack(cx, t->client, "wake", t->id, t->nonce, &conflict);
        } else {
            cx_send_ack(cx, t->client, "wake", t->id, t->nonce, ok, ok ? NULL : err_buf);
        }
    } else if (strcmp(t->op, "compact") == 0) {
        LiveInfo li;
        if (!ensure_thread_live_3tier(cx, t->id, t->takeover, &li, &conflict, err_buf, sizeof(err_buf))) {
            if (conflict.locked) cx_send_owner_busy_ack(cx, t->client, "compact", t->id, t->nonce, &conflict);
            else cx_send_ack(cx, t->client, "compact", t->id, t->nonce, false, err_buf);
        } else if (li.transport == SESS_DAEMON_WS || li.transport == SESS_STDIO) {
            yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_strcpy(pdoc, p, "threadId", t->id);
            AppServerResponse resp;
            RelayStatus st = codex_appserver_call(cx->app_server, "thread/compact/start", p,
                                                  APPSRV_RPC_TIMEOUT_MS, &resp);
            cx_send_ack(cx, t->client, "compact", t->id, t->nonce, st == STATUS_OK, st == STATUS_OK ? NULL : resp.error_msg);
            appserver_response_free(&resp);
            yyjson_mut_doc_free(pdoc);
        } else {
            yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", t->id);
            IpcResponse resp;
            RelayStatus st = ipc_request(cx->ipc, "thread-follower-compact-thread", p,
                                         li.owner, IPC_TIMEOUT_MS, -1, &resp);
            cx_send_ack(cx, t->client, "compact", t->id, t->nonce, st == STATUS_OK, st == STATUS_OK ? NULL : resp.error_msg);
            ipc_response_free(&resp);
            yyjson_mut_doc_free(pdoc);
        }
    } else if (strcmp(t->op, "approve") == 0 || strcmp(t->op, "answer") == 0) {
        LiveInfo li;
        if (!session_snapshot_live(cx, t->id, &li)) {
            cx_send_ack(cx, t->client, t->op, t->id, t->nonce, false, "thread is not open");
        } else if (li.transport == SESS_DAEMON_WS || li.transport == SESS_STDIO) {
            /* Match stored AppServer ServerRequest and reply directly */
            yyjson_doc *req_copy = NULL;
            char req_method[128];
            req_method[0] = '\0';
            pthread_mutex_lock(&cx->session_mu);
            for (PendingServerReq *pr = cx->pending_reqs; pr != NULL; pr = pr->next) {
                if (strcmp(pr->thread_id, t->id) == 0 && strcmp(pr->req_id_str, t->req_id) == 0) {
                    snprintf(req_method, sizeof(req_method), "%s", pr->method);
                    if (pr->doc) {
                        size_t rlen = 0;
                        char *raw = yyjson_write(pr->doc, 0, &rlen);
                        if (raw) {
                            req_copy = yyjson_read(raw, rlen, 0);
                            free(raw);
                        }
                    }
                    break;
                }
            }
            pthread_mutex_unlock(&cx->session_mu);

            if (!req_copy) {
                cx_send_ack(cx, t->client, t->op, t->id, t->nonce, false, "This Request Is No Longer Pending");
            } else {
                yyjson_val *raw_id = yyjson_obj_get(yyjson_doc_get_root(req_copy), "id");
                yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *res = yyjson_mut_obj(rdoc);
                yyjson_mut_doc_set_root(rdoc, res);
                bool valid = false;

                if (strcmp(t->op, "answer") == 0 && strstr(req_method, "requestUserInput") != NULL) {
                    yyjson_mut_val *ans_out = yyjson_mut_obj_add_obj(rdoc, res, "answers");
                    if (t->answers_json) {
                        yyjson_doc *adoc = yyjson_read(t->answers_json, strlen(t->answers_json), 0);
                        if (adoc) {
                            yyjson_val *ar = yyjson_doc_get_root(adoc);
                            if (ar && yyjson_is_obj(ar)) {
                                size_t oi = 0, omax = 0;
                                yyjson_val *k = NULL, *v = NULL;
                                yyjson_obj_foreach(ar, oi, omax, k, v) {
                                    const char *qs = yyjson_get_str(k);
                                    if (!qs) continue;
                                    yyjson_mut_val *wrap = yyjson_mut_obj(rdoc);
                                    yyjson_mut_val *arr = yyjson_mut_obj_add_arr(rdoc, wrap, "answers");
                                    if (v && yyjson_is_arr(v)) {
                                        size_t ai = 0, amax = 0;
                                        yyjson_val *av = NULL;
                                        yyjson_arr_foreach(v, ai, amax, av) {
                                            if (yyjson_is_str(av)) yyjson_mut_arr_add_strcpy(rdoc, arr, yyjson_get_str(av));
                                        }
                                    }
                                    (void)yyjson_mut_obj_add(ans_out, yyjson_mut_strcpy(rdoc, qs), wrap);
                                }
                            }
                            yyjson_doc_free(adoc);
                        }
                    }
                    valid = true;
                } else if (strcmp(t->op, "approve") == 0 &&
                           (strstr(req_method, "commandExecution") != NULL ||
                            strstr(req_method, "fileChange") != NULL ||
                            strstr(req_method, "exitPlanMode") != NULL ||
                            strstr(req_method, "exit_plan_mode") != NULL)) {
                    const char *eff_dec = cx_resolve_approve_decision(t->option_id, t->decision);
                    if (eff_dec) {
                        yyjson_mut_obj_add_strcpy(rdoc, res, "decision", eff_dec);
                        valid = true;
                    } else {
                        snprintf(err_buf, sizeof(err_buf), "Unknown Approval Decision");
                    }
                } else {
                    snprintf(err_buf, sizeof(err_buf), "Unsupported Request Type");
                }

                if (!valid) {
                    cx_send_ack(cx, t->client, t->op, t->id, t->nonce, false, err_buf);
                } else {
                    RelayStatus st = codex_appserver_reply_raw_id(cx->app_server, raw_id, res);
                    if (st == STATUS_OK) {
                        pthread_mutex_lock(&cx->session_mu);
                        PendingServerReq **pp = &cx->pending_reqs;
                        while (*pp) {
                            if (strcmp((*pp)->thread_id, t->id) == 0 && strcmp((*pp)->req_id_str, t->req_id) == 0) {
                                PendingServerReq *rm = *pp;
                                *pp = rm->next;
                                yyjson_doc_free(rm->doc);
                                free(rm);
                                break;
                            }
                            pp = &(*pp)->next;
                        }
                        for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
                            if (strcmp(s->id, t->id) == 0 && s->state_root) {
                                state_sync_requests_locked(cx, s);
                                s->dirty_meta = true;
                                pthread_cond_signal(&cx->session_cv);
                                break;
                            }
                        }
                        pthread_mutex_unlock(&cx->session_mu);
                        cx_send_ack(cx, t->client, t->op, t->id, t->nonce, true, NULL);
                    } else {
                        cx_send_ack(cx, t->client, t->op, t->id, t->nonce, false, "failed to send response");
                    }
                }
                yyjson_mut_doc_free(rdoc);
                yyjson_doc_free(req_copy);
            }
        } else if (strcmp(t->op, "approve") == 0) {
            const char *eff_dec = cx_resolve_approve_decision(t->option_id, t->decision);
            const char *ipc_method = NULL;
            if (strstr(t->method, "commandExecution") != NULL) {
                ipc_method = "thread-follower-command-approval-decision";
            } else if (strstr(t->method, "fileChange") != NULL) {
                ipc_method = "thread-follower-file-approval-decision";
            }
            if (!eff_dec) {
                snprintf(err_buf, sizeof(err_buf), "Unknown Approval Decision");
                cx_send_ack(cx, t->client, "approve", t->id, t->nonce, false, err_buf);
            } else if (!ipc_method) {
                snprintf(err_buf, sizeof(err_buf), "unsupported request type: %s", t->method);
                cx_send_ack(cx, t->client, "approve", t->id, t->nonce, false, err_buf);
            } else {
                yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *p = yyjson_mut_obj(pdoc);
                yyjson_mut_doc_set_root(pdoc, p);
                yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", t->id);
                char *end = NULL;
                errno = 0;
                long long num_id = strtoll(t->req_id, &end, 10);
                if (t->req_id[0] != '\0' && errno == 0 && end && *end == '\0') {
                    yyjson_mut_obj_add_sint(pdoc, p, "requestId", (int64_t)num_id);
                } else {
                    yyjson_mut_obj_add_strcpy(pdoc, p, "requestId", t->req_id);
                }
                yyjson_mut_obj_add_strcpy(pdoc, p, "decision", eff_dec);
                IpcResponse resp;
                RelayStatus st = ipc_request(cx->ipc, ipc_method, p, li.owner, IPC_TIMEOUT_MS, -1, &resp);
                cx_send_ack(cx, t->client, "approve", t->id, t->nonce, st == STATUS_OK, st == STATUS_OK ? NULL : resp.error_msg);
                ipc_response_free(&resp);
                yyjson_mut_doc_free(pdoc);
            }
        } else {
            yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *p = yyjson_mut_obj(pdoc);
            yyjson_mut_doc_set_root(pdoc, p);
            yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", t->id);
            char *end = NULL;
            errno = 0;
            long long num_id = strtoll(t->req_id, &end, 10);
            if (t->req_id[0] != '\0' && errno == 0 && end && *end == '\0') {
                yyjson_mut_obj_add_sint(pdoc, p, "requestId", (int64_t)num_id);
            } else {
                yyjson_mut_obj_add_strcpy(pdoc, p, "requestId", t->req_id);
            }
            yyjson_mut_val *resp_obj = yyjson_mut_obj_add_obj(pdoc, p, "response");
            yyjson_mut_val *ans_out = yyjson_mut_obj_add_obj(pdoc, resp_obj, "answers");
            if (t->answers_json) {
                yyjson_doc *adoc = yyjson_read(t->answers_json, strlen(t->answers_json), 0);
                if (adoc) {
                    yyjson_val *ar = yyjson_doc_get_root(adoc);
                    if (ar && yyjson_is_obj(ar)) {
                        size_t oi = 0, omax = 0;
                        yyjson_val *k = NULL, *v = NULL;
                        yyjson_obj_foreach(ar, oi, omax, k, v) {
                            const char *qs = yyjson_get_str(k);
                            if (!qs) continue;
                            yyjson_mut_val *wrap = yyjson_mut_obj(pdoc);
                            yyjson_mut_val *arr = yyjson_mut_obj_add_arr(pdoc, wrap, "answers");
                            if (v && yyjson_is_arr(v)) {
                                size_t ai = 0, amax = 0;
                                yyjson_val *av = NULL;
                                yyjson_arr_foreach(v, ai, amax, av) {
                                    if (yyjson_is_str(av)) yyjson_mut_arr_add_strcpy(pdoc, arr, yyjson_get_str(av));
                                }
                            }
                            (void)yyjson_mut_obj_add(ans_out, yyjson_mut_strcpy(pdoc, qs), wrap);
                        }
                    }
                    yyjson_doc_free(adoc);
                }
            }
            IpcResponse resp;
            RelayStatus st = ipc_request(cx->ipc, "thread-follower-submit-user-input", p,
                                         li.owner, IPC_TIMEOUT_MS, -1, &resp);
            cx_send_ack(cx, t->client, "answer", t->id, t->nonce, st == STATUS_OK, st == STATUS_OK ? NULL : resp.error_msg);
            ipc_response_free(&resp);
            yyjson_mut_doc_free(pdoc);
        }
    } else if (strcmp(t->op, "settings") == 0) {
        bool valid = true;
        int changes = 0;
        if (t->has_model && t->model[0] != '\0') changes++;
        if (t->has_effort && t->effort[0] != '\0') changes++;
        if (t->has_approval && t->approval[0] != '\0') {
            if (strcmp(t->approval, "never") != 0 &&
                strcmp(t->approval, "on-request") != 0 &&
                strcmp(t->approval, "untrusted") != 0) {
                snprintf(err_buf, sizeof(err_buf), "unknown approval policy \"%s\"", t->approval);
                valid = false;
            } else {
                changes++;
            }
        }
        if (valid && t->has_sandbox && t->sandbox[0] != '\0') {
            if (strcmp(t->sandbox, "dangerFullAccess") != 0 &&
                strcmp(t->sandbox, "workspaceWrite") != 0 &&
                strcmp(t->sandbox, "readOnly") != 0) {
                snprintf(err_buf, sizeof(err_buf), "unknown sandbox \"%s\"", t->sandbox);
                valid = false;
            } else {
                changes++;
            }
        }
        if (valid && t->has_reviewer && t->reviewer[0] != '\0') {
            if (strcmp(t->reviewer, "user") != 0 && strcmp(t->reviewer, "auto_review") != 0) {
                snprintf(err_buf, sizeof(err_buf), "unknown reviewer \"%s\"", t->reviewer);
                valid = false;
            } else {
                changes++;
            }
        }
        if (valid && changes == 0) {
            snprintf(err_buf, sizeof(err_buf), "nothing to change");
            valid = false;
        }

        if (!valid) {
            cx_send_ack(cx, t->client, "settings", t->id, t->nonce, false, err_buf);
        } else {
            LiveInfo li;
            if (!ensure_thread_live_3tier(cx, t->id, t->takeover, &li, &conflict, err_buf, sizeof(err_buf))) {
                if (conflict.locked) cx_send_owner_busy_ack(cx, t->client, "settings", t->id, t->nonce, &conflict);
                else cx_send_ack(cx, t->client, "settings", t->id, t->nonce, false, err_buf);
            } else if (li.transport == SESS_DAEMON_WS || li.transport == SESS_STDIO) {
                /* Update session settings locally + notify daemon via thread/settings/update */
                pthread_mutex_lock(&cx->session_mu);
                for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
                    if (strcmp(s->id, t->id) == 0 && s->state_root) {
                        yyjson_mut_val *ts = yyjson_mut_obj_get(s->state_root, "latestThreadSettings");
                        if (!ts || !yyjson_mut_is_obj(ts)) {
                            ts = yyjson_mut_obj(s->state_doc);
                            yyjson_mut_obj_put(s->state_root, yyjson_mut_str(s->state_doc, "latestThreadSettings"), ts);
                        }
                        if (t->has_model && t->model[0]) {
                            yyjson_mut_obj_put(ts, yyjson_mut_str(s->state_doc, "model"), yyjson_mut_strcpy(s->state_doc, t->model));
                        }
                        if (t->has_effort && t->effort[0]) {
                            yyjson_mut_obj_put(ts, yyjson_mut_str(s->state_doc, "effort"), yyjson_mut_strcpy(s->state_doc, t->effort));
                        }
                        if (t->has_approval && t->approval[0]) {
                            yyjson_mut_obj_put(ts, yyjson_mut_str(s->state_doc, "approvalPolicy"), yyjson_mut_strcpy(s->state_doc, t->approval));
                        }
                        if (t->has_reviewer && t->reviewer[0]) {
                            yyjson_mut_obj_put(ts, yyjson_mut_str(s->state_doc, "approvalsReviewer"), yyjson_mut_strcpy(s->state_doc, t->reviewer));
                        }
                        if (t->has_sandbox && t->sandbox[0]) {
                            yyjson_mut_obj_put(ts, yyjson_mut_str(s->state_doc, "sandboxPolicy"),
                                               build_headless_sandbox(s->state_doc, t->sandbox));
                        }
                        s->dirty_meta = true;
                        pthread_cond_signal(&cx->session_cv);
                        break;
                    }
                }
                pthread_mutex_unlock(&cx->session_mu);

                yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
                if (pdoc) {
                    yyjson_mut_val *p = yyjson_mut_obj(pdoc);
                    yyjson_mut_doc_set_root(pdoc, p);
                    yyjson_mut_obj_add_strcpy(pdoc, p, "threadId", t->id);
                    yyjson_mut_val *ts = yyjson_mut_obj_add_obj(pdoc, p, "threadSettings");
                    if (t->has_model && t->model[0]) yyjson_mut_obj_add_strcpy(pdoc, ts, "model", t->model);
                    if (t->has_effort && t->effort[0]) yyjson_mut_obj_add_strcpy(pdoc, ts, "effort", t->effort);
                    if (t->has_approval && t->approval[0]) yyjson_mut_obj_add_strcpy(pdoc, ts, "approvalPolicy", t->approval);
                    if (t->has_reviewer && t->reviewer[0]) yyjson_mut_obj_add_strcpy(pdoc, ts, "approvalsReviewer", t->reviewer);
                    if (t->has_sandbox && t->sandbox[0]) yyjson_mut_obj_add_val(pdoc, ts, "sandboxPolicy", build_headless_sandbox(pdoc, t->sandbox));
                    AppServerResponse resp;
                    (void)codex_appserver_call(cx->app_server, "thread/settings/update", p, 5000, &resp);
                    appserver_response_free(&resp);
                    yyjson_mut_doc_free(pdoc);
                }
                cx_send_ack(cx, t->client, "settings", t->id, t->nonce, true, NULL);
            } else {
                yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *p = yyjson_mut_obj(pdoc);
                yyjson_mut_doc_set_root(pdoc, p);
                yyjson_mut_obj_add_strcpy(pdoc, p, "conversationId", t->id);
                yyjson_mut_val *ts = yyjson_mut_obj_add_obj(pdoc, p, "threadSettings");
                if (t->has_model && t->model[0]) yyjson_mut_obj_add_strcpy(pdoc, ts, "model", t->model);
                if (t->has_effort && t->effort[0]) yyjson_mut_obj_add_strcpy(pdoc, ts, "effort", t->effort);
                if (t->has_approval && t->approval[0]) yyjson_mut_obj_add_strcpy(pdoc, ts, "approvalPolicy", t->approval);
                if (t->has_reviewer && t->reviewer[0]) yyjson_mut_obj_add_strcpy(pdoc, ts, "approvalsReviewer", t->reviewer);
                if (t->has_sandbox && t->sandbox[0]) {
                    yyjson_mut_val *sp = yyjson_mut_obj_add_obj(pdoc, ts, "sandboxPolicy");
                    yyjson_mut_obj_add_strcpy(pdoc, sp, "type", t->sandbox);
                }
                IpcResponse resp;
                RelayStatus st = ipc_request(cx->ipc, "thread-follower-update-thread-settings", p,
                                             li.owner, IPC_TIMEOUT_MS, -1, &resp);
                bool ok = (st == STATUS_OK);
                if (ok && resp.result && yyjson_is_obj(resp.result)) {
                    yyjson_val *app = yyjson_obj_get(resp.result, "applied");
                    if (app && yyjson_is_bool(app) && !yyjson_get_bool(app)) {
                        ok = false;
                        snprintf(err_buf, sizeof(err_buf), "the desktop app did not apply the change");
                    }
                } else if (!ok) {
                    snprintf(err_buf, sizeof(err_buf), "%s", resp.error_msg);
                }
                cx_send_ack(cx, t->client, "settings", t->id, t->nonce, ok, ok ? NULL : err_buf);
                ipc_response_free(&resp);
                yyjson_mut_doc_free(pdoc);
            }
        }
    }

    async_op_task_free(t);
    cx_job_leave(cx);
    return NULL;
}

static bool spawn_async_op(CodexEngine *cx, AsyncOpTask *task) {
    if (cx_is_stopping(cx)) {
        async_op_task_free(task);
        return false;
    }
    cx_job_enter(cx);
    pthread_t tid;
    if (pthread_create(&tid, NULL, async_op_thread_main, task) == 0) {
        (void)pthread_detach(tid);
        return true;
    }
    cx_job_leave(cx);
    async_op_task_free(task);
    return false;
}

static AsyncOpTask *make_async_task(CodexEngine *cx,
                                      Client *client,
                                      const char *op,
                                      yyjson_val *root) {
    AsyncOpTask *t = (AsyncOpTask *)calloc(1, sizeof(AsyncOpTask));
    if (!t) {
        return NULL;
    }
    t->cx = cx;
    t->client = client;
    snprintf(t->op, sizeof(t->op), "%s", op);
    snprintf(t->id, sizeof(t->id), "%s", jstr(root, "id"));
    snprintf(t->nonce, sizeof(t->nonce), "%s", jstr(root, "nonce"));
    snprintf(t->req_id, sizeof(t->req_id), "%s", jstr(root, "reqId"));
    snprintf(t->method, sizeof(t->method), "%s", jstr(root, "method"));
    snprintf(t->decision, sizeof(t->decision), "%s", jstr(root, "decision"));
    snprintf(t->option_id, sizeof(t->option_id), "%s", jstr(root, "optionId"));
    const char *qval = jstr(root, "query");
    if (qval[0] == '\0') {
        qval = jstr(root, "q");
    }
    snprintf(t->query, sizeof(t->query), "%s", qval);
    snprintf(t->turn_id, sizeof(t->turn_id), "%s", jstr(root, "turnId"));
    snprintf(t->send_mode, sizeof(t->send_mode), "%s", jstr(root, "mode"));
    snprintf(t->cwd, sizeof(t->cwd), "%s", jstr(root, "cwd"));
    t->text = cx_dup(jstr(root, "text"));

    yyjson_val *v = NULL;
    if ((v = yyjson_obj_get(root, "model")) && yyjson_is_str(v)) {
        t->has_model = true;
        snprintf(t->model, sizeof(t->model), "%s", yyjson_get_str(v));
    }
    if ((v = yyjson_obj_get(root, "effort")) && yyjson_is_str(v)) {
        t->has_effort = true;
        snprintf(t->effort, sizeof(t->effort), "%s", yyjson_get_str(v));
    }
    if ((v = yyjson_obj_get(root, "approvalPolicy")) && yyjson_is_str(v)) {
        t->has_approval = true;
        snprintf(t->approval, sizeof(t->approval), "%s", yyjson_get_str(v));
    }
    if ((v = yyjson_obj_get(root, "sandbox")) && yyjson_is_str(v)) {
        t->has_sandbox = true;
        snprintf(t->sandbox, sizeof(t->sandbox), "%s", yyjson_get_str(v));
    }
    if ((v = yyjson_obj_get(root, "reviewer")) && yyjson_is_str(v)) {
        t->has_reviewer = true;
        snprintf(t->reviewer, sizeof(t->reviewer), "%s", yyjson_get_str(v));
    }
    if ((v = yyjson_obj_get(root, "takeover")) && yyjson_is_true(v)) {
        t->takeover = true;
    }

    yyjson_val *imgs = yyjson_obj_get(root, "images");
    if (imgs && yyjson_is_arr(imgs) && yyjson_arr_size(imgs) > 0) {
        size_t n = yyjson_arr_size(imgs);
        t->images = (char **)calloc(n, sizeof(char *));
        if (t->images) {
            size_t ii = 0, imax = 0;
            yyjson_val *iv = NULL;
            yyjson_arr_foreach(imgs, ii, imax, iv) {
                if (yyjson_is_str(iv)) {
                    t->images[t->image_count++] = cx_dup(yyjson_get_str(iv));
                }
            }
        }
    }

    yyjson_val *ans = yyjson_obj_get(root, "answers");
    if (ans && yyjson_is_obj(ans)) {
        t->answers_json = yyjson_val_write(ans, 0, NULL);
    }
    return t;
}

typedef struct KillExecTask {
    CodexEngine *cx;
    ExecRun *x;
} KillExecTask;

static void *kill_exec_delayed(void *arg) {
    KillExecTask *kt = (KillExecTask *)arg;
    CodexEngine *cx = kt->cx;
    ExecRun *x = kt->x;
    free(kt);

    for (int i = 0; i < 50; i++) {
        if (cx_is_stopping(cx) || !exec_run_is_running(x)) {
            break;
        }
        struct timespec ts = {0, 100000000L};
        (void)nanosleep(&ts, NULL);
    }
    pthread_mutex_lock(&x->mu);
    if (!x->done && x->pid > 0) {
        (void)kill(-x->pid, SIGKILL);
    }
    pthread_mutex_unlock(&x->mu);
    exec_run_unref(x);
    cx_job_leave(cx);
    return NULL;
}

/* ============================================================================
 * Public WebSocket Handler (codex_handle_ws)
 * ============================================================================ */

bool codex_handle_ws(CodexEngine *cx,
                        Client *client,
                        const char *msg_type,
                        yyjson_val *root) {
    if (!cx || !client || !msg_type || !root) {
        return false;
    }
    cx_register_client(cx, client);

    const char *id = jstr(root, "id");
    const char *nonce = jstr(root, "nonce");

    if (is_agent_control_op(msg_type) && cx_is_subagent(cx, id)) {
        cx_send_ack(cx, client, msg_type, id, nonce, false,
                    "Subagent Chats Are Read Only. Use The Parent Chat To Direct The Agent");
        return true;
    }

    if (strcmp(msg_type, "agents") == 0 || strcmp(msg_type, "agentOpen") == 0) {
        const char *parent = (strcmp(msg_type, "agentOpen") == 0) ? jstr(root, "parent") : id;
        ThreadInfo *agents = NULL;
        size_t acnt = 0;
        char err_buf[256];
        err_buf[0] = '\0';
        if (!list_subagents(cx, parent, &agents, &acnt, err_buf, sizeof(err_buf))) {
            cx_send_ack(cx, client, msg_type, id, nonce, false, err_buf);
            return true;
        }
        if (strcmp(msg_type, "agents") == 0) {
            yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
            if (adoc) {
                yyjson_mut_val *aarr = yyjson_mut_arr(adoc);
                for (size_t i = 0; i < acnt; i++) {
                    yyjson_mut_arr_append(aarr, thread_info_to_yyjson(adoc, &agents[i]));
                }
                cx_send_ack_extra(cx, client, "agents", id, nonce, true, NULL, "agents", aarr, adoc);
                yyjson_mut_doc_free(adoc);
            }
            thread_list_free(agents, acnt);
            return true;
        }

        ssize_t found_idx = -1;
        for (size_t i = 0; i < acnt; i++) {
            if (strcmp(agents[i].id, id) == 0) {
                found_idx = (ssize_t)i;
                break;
            }
        }
        if (found_idx < 0) {
            cx_send_ack(cx, client, "agentOpen", id, nonce, false, "Subagent Does Not Belong To This Chat");
            thread_list_free(agents, acnt);
            return true;
        }
        struct stat rst;
        if (!agents[found_idx].rollout || stat(agents[found_idx].rollout, &rst) != 0 || !S_ISREG(rst.st_mode)) {
            cx_send_ack(cx, client, "agentOpen", id, nonce, false, "Subagent Transcript Is Unavailable");
            thread_list_free(agents, acnt);
            return true;
        }

        pthread_mutex_lock(&cx->session_mu);
        CodexSession *s = ensure_session_locked(cx, id, &agents[found_idx]);
        if (s) {
            pthread_mutex_lock(&s->mu);
            bool already = false;
            for (size_t i = 0; i < s->sub_count; i++) {
                if (s->subs[i] == client) { already = true; break; }
            }
            if (!already) {
                Client **grown = (Client **)realloc(s->subs, (s->sub_count + 1) * sizeof(Client *));
                if (grown) {
                    s->subs = grown;
                    s->subs[s->sub_count++] = client;
                }
            }
            pthread_mutex_unlock(&s->mu);
            size_t open_len = 0;
            char *open_json = session_build_open_json(cx, s, &open_len);
            /* Opus P2 #34: Enqueue open BEFORE releasing session_mu */
            if (open_json) {
                cx_push_client(cx, client, open_json, open_len);
                free(open_json);
            }
        }
        pthread_mutex_unlock(&cx->session_mu);

        yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
        if (adoc) {
            yyjson_mut_val *av = thread_info_to_yyjson(adoc, &agents[found_idx]);
            cx_send_ack_extra(cx, client, "agentOpen", id, nonce, true, NULL, "agent", av, adoc);
            yyjson_mut_doc_free(adoc);
        }
        thread_list_free(agents, acnt);
        return true;
    }

    if (strcmp(msg_type, "threads") == 0) {
        codex_send_threads(cx, client);
        return true;
    }
    if (strcmp(msg_type, "models") == 0) {
        codex_send_models(cx, client);
        return true;
    }
    if (strcmp(msg_type, "projects") == 0) {
        codex_send_projects(cx, client);
        return true;
    }
    if (strcmp(msg_type, "search") == 0) {
        AsyncOpTask *task = make_async_task(cx, client, "search", root);
        if (!task || !spawn_async_op(cx, task)) {
            cx_send_ack(cx, client, "search", id, nonce, false, "could not start search");
        }
        return true;
    }

    if (strcmp(msg_type, "open") == 0) {
        ThreadInfo tmp;
        bool has_cached = find_cached_thread_info(cx, id, &tmp);
        char open_cwd[PATH_MAX];
        open_cwd[0] = '\0';
        if (has_cached && tmp.cwd && tmp.cwd[0] != '\0') {
            snprintf(open_cwd, sizeof(open_cwd), "%s", tmp.cwd);
        }
        thread_info_free(&tmp);
        if (!has_cached) {
            codex_refresh_list(cx);
            if (find_cached_thread_info(cx, id, &tmp)) {
                if (tmp.cwd && tmp.cwd[0] != '\0') {
                    snprintf(open_cwd, sizeof(open_cwd), "%s", tmp.cwd);
                }
                thread_info_free(&tmp);
            }
        }
        cx_refresh_commands_unlocked(cx, open_cwd[0] != '\0' ? open_cwd : NULL);

        pthread_mutex_lock(&cx->session_mu);
        CodexSession *s = ensure_session_locked(cx, id, NULL);
        if (!s) {
            pthread_mutex_unlock(&cx->session_mu);
            cx_send_ack(cx, client, "open", id, nonce, false, "thread not found");
            return true;
        }
        pthread_mutex_lock(&s->mu);
        bool already = false;
        for (size_t i = 0; i < s->sub_count; i++) {
            if (s->subs[i] == client) { already = true; break; }
        }
        if (!already) {
            Client **grown = (Client **)realloc(s->subs, (s->sub_count + 1) * sizeof(Client *));
            if (grown) {
                s->subs = grown;
                s->subs[s->sub_count++] = client;
            }
        }
        pthread_mutex_unlock(&s->mu);
        size_t olen = 0;
        char *ojson = session_build_open_json(cx, s, &olen);
        /* Opus P2 #34: Push open snapshot BEFORE releasing session_mu so deltas cannot overtake it */
        if (ojson) {
            cx_push_client(cx, client, ojson, olen);
            free(ojson);
        }
        pthread_mutex_unlock(&cx->session_mu);
        return true;
    }

    if (strcmp(msg_type, "close") == 0) {
        pthread_mutex_lock(&cx->session_mu);
        for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
            if (strcmp(s->id, id) == 0) {
                pthread_mutex_lock(&s->mu);
                for (size_t i = 0; i < s->sub_count; i++) {
                    if (s->subs[i] == client) {
                        s->subs[i] = s->subs[s->sub_count - 1];
                        s->sub_count--;
                        break;
                    }
                }
                pthread_mutex_unlock(&s->mu);
                break;
            }
        }
        pthread_mutex_unlock(&cx->session_mu);
        return true;
    }

    if (strcmp(msg_type, "more") == 0) {
        pthread_mutex_lock(&cx->session_mu);
        CodexSession *s = ensure_session_locked(cx, id, NULL);
        if (!s) {
            pthread_mutex_unlock(&cx->session_mu);
            cx_send_ack(cx, client, "more", id, nonce, false, "thread not found");
            return true;
        }
        s->pending_more = true;
        pthread_cond_signal(&cx->session_cv);
        pthread_mutex_unlock(&cx->session_mu);
        return true;
    }

    if (strcmp(msg_type, "diff") == 0) {
        const char *req_key = jstr(root, "key");
        pthread_mutex_lock(&cx->session_mu);
        CodexSession *s = ensure_session_locked(cx, id, NULL);
        if (!s) {
            pthread_mutex_unlock(&cx->session_mu);
            cx_send_ack(cx, client, "diff", id, nonce, false, "thread not found");
            return true;
        }
        char *diff_str = NULL;
        char resolved_key[128];
        snprintf(resolved_key, sizeof(resolved_key), "%s", req_key);

        if (s->state_root) {
            if (resolved_key[0] == '\0') {
                char **keys = NULL;
                size_t kcnt = 0;
                (void)desktop_turn_order(s->state_root, &keys, &kcnt);
                for (size_t i = kcnt; i > 0; i--) {
                    char *d = desktop_turn_diff(s->state_root, keys[i - 1]);
                    if (d && d[0] != '\0') {
                        diff_str = d;
                        snprintf(resolved_key, sizeof(resolved_key), "%s", keys[i - 1]);
                        break;
                    }
                    free(d);
                }
                string_list_free(keys, kcnt);
            } else {
                diff_str = desktop_turn_diff(s->state_root, resolved_key);
            }
        } else if (s->rv) {
            if (resolved_key[0] == '\0') {
                size_t tcnt = rollout_turn_count(s->rv);
                for (size_t i = tcnt; i > 0; i--) {
                    const Turn *turn = rollout_turn_at(s->rv, i - 1);
                    if (!turn || !turn->key) continue;
                    const char *d = rollout_diff(s->rv, turn->key);
                    if (d && d[0] != '\0') {
                        diff_str = cx_dup(d);
                        snprintf(resolved_key, sizeof(resolved_key), "%s", turn->key);
                        break;
                    }
                }
            } else {
                diff_str = cx_dup(rollout_diff(s->rv, resolved_key));
            }
        }
        pthread_mutex_unlock(&cx->session_mu);

        char *clipped = clip_head(diff_str ? diff_str : "", MAX_DIFF_WIRE);
        free(diff_str);
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "diff");
            yyjson_mut_obj_add_strcpy(doc, r, "id", id);
            yyjson_mut_obj_add_strcpy(doc, r, "key", resolved_key);
            yyjson_mut_obj_add_strcpy(doc, r, "diff", clipped ? clipped : "");
            size_t jlen = 0;
            char *json = yyjson_mut_to_str(doc, &jlen);
            yyjson_mut_doc_free(doc);
            if (json) {
                cx_push_client(cx, client, json, jlen);
                free(json);
            }
        }
        free(clipped);
        return true;
    }

    if (strcmp(msg_type, "send") == 0) {
        ExecRun *x = cx_exec_for_ref(cx, id);
        if (x) {
            AsyncOpTask *tmp = make_async_task(cx, client, "send", root);
            if (tmp && exec_run_queue(x, tmp->text, tmp->images, tmp->image_count)) {
                async_op_task_free(tmp);
                exec_run_unref(x);
                yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
                if (adoc) {
                    yyjson_mut_val *qv = yyjson_mut_bool(adoc, true);
                    cx_send_ack_extra(cx, client, "send", id, nonce, true, NULL, "queued", qv, adoc);
                    yyjson_mut_doc_free(adoc);
                }
                return true;
            }
            async_op_task_free(tmp);
            exec_run_unref(x);
        }
    } else if (strcmp(msg_type, "stop") == 0) {
        ExecRun *x = cx_exec_for_ref(cx, id);
        if (x) {
            if (exec_run_is_running(x)) {
                pthread_mutex_lock(&x->mu);
                for (size_t i = 0; i < x->queued_count; i++) {
                    free(x->queued[i].text);
                    string_list_free(x->queued[i].images, x->queued[i].image_count);
                }
                free(x->queued);
                x->queued = NULL;
                x->queued_count = 0;
                pid_t pid = x->pid;
                x->refcount++;
                pthread_mutex_unlock(&x->mu);
                if (pid > 0) {
                    (void)kill(-pid, SIGINT);
                    KillExecTask *kt = (KillExecTask *)calloc(1, sizeof(*kt));
                    if (kt) {
                        kt->cx = cx;
                        kt->x = x;
                        cx_job_enter(cx);
                        pthread_t ktid;
                        if (pthread_create(&ktid, NULL, kill_exec_delayed, kt) == 0) {
                            (void)pthread_detach(ktid);
                        } else {
                            cx_job_leave(cx);
                            free(kt);
                            exec_run_unref(x);
                        }
                    } else {
                        exec_run_unref(x);
                    }
                } else {
                    exec_run_unref(x);
                }
                exec_run_unref(x);
                cx_send_ack(cx, client, "stop", id, nonce, true, NULL);
                return true;
            }
            exec_run_unref(x);
        }
    }

    if (strcmp(msg_type, "group") == 0 || strcmp(msg_type, "project") == 0 ||
        strcmp(msg_type, "archive") == 0 || strcmp(msg_type, "unarchive") == 0 ||
        strcmp(msg_type, "new") == 0 || strcmp(msg_type, "rename") == 0 ||
        strcmp(msg_type, "fork") == 0 || strcmp(msg_type, "send") == 0 ||
        strcmp(msg_type, "stop") == 0 || strcmp(msg_type, "approve") == 0 ||
        strcmp(msg_type, "answer") == 0 || strcmp(msg_type, "settings") == 0 ||
        strcmp(msg_type, "compact") == 0 || strcmp(msg_type, "wake") == 0) {
        if (strcmp(msg_type, "send") == 0 || strcmp(msg_type, "stop") == 0 ||
            strcmp(msg_type, "approve") == 0 || strcmp(msg_type, "answer") == 0 ||
            strcmp(msg_type, "settings") == 0 || strcmp(msg_type, "compact") == 0 ||
            strcmp(msg_type, "wake") == 0) {
            ThreadInfo tmp;
            bool has = find_cached_thread_info(cx, id, &tmp);
            thread_info_free(&tmp);
            if (!has) {
                codex_refresh_list(cx);
            }
            pthread_mutex_lock(&cx->session_mu);
            CodexSession *s = ensure_session_locked(cx, id, NULL);
            pthread_mutex_unlock(&cx->session_mu);
            if (!s) {
                cx_send_ack(cx, client, msg_type, id, nonce, false, "thread not found");
                return true;
            }
        }
        AsyncOpTask *task = make_async_task(cx, client, msg_type, root);
        if (!task || !spawn_async_op(cx, task)) {
            cx_send_ack(cx, client, msg_type, id, nonce, false, "could not start operation");
        }
        return true;
    }

    return false;
}

void codex_client_closed(CodexEngine *cx, Client *client) {
    if (!cx || !client) {
        return;
    }

    pthread_mutex_lock(&cx->session_mu);
    for (CodexSession *s = cx->sessions; s != NULL; s = s->next) {
        pthread_mutex_lock(&s->mu);
        for (size_t i = 0; i < s->sub_count; i++) {
            if (s->subs[i] == client) {
                s->subs[i] = s->subs[s->sub_count - 1];
                s->sub_count--;
                break;
            }
        }
        pthread_mutex_unlock(&s->mu);
    }
    pthread_mutex_unlock(&cx->session_mu);

    pthread_mutex_lock(&cx->client_mu);
    for (size_t i = 0; i < cx->client_count; i++) {
        if (cx->clients[i].client == client) {
            cx->clients[i].closed = true;
            while (cx->clients[i].in_flight > 0) {
                pthread_cond_wait(&cx->client_cv, &cx->client_mu);
                bool found = false;
                for (size_t j = 0; j < cx->client_count; j++) {
                    if (cx->clients[j].client == client) {
                        i = j;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    pthread_mutex_unlock(&cx->client_mu);
                    return;
                }
            }
            cx->clients[i] = cx->clients[cx->client_count - 1];
            cx->client_count--;
            break;
        }
    }
    pthread_mutex_unlock(&cx->client_mu);
}

/* ============================================================================
 * Engine lifecycle: create / start / stop / destroy / status
 * ============================================================================ */

CodexEngine *codex_create(Hub *hub, const RelayConfig *cfg) {
    if (!cfg) {
        return NULL;
    }
    CodexEngine *cx = (CodexEngine *)calloc(1, sizeof(CodexEngine));
    if (!cx) {
        return NULL;
    }
    cx->hub = hub;
    cx->cfg = *cfg;

    const char *env_codex = getenv("CODEX_HOME");
    if (env_codex && env_codex[0] != '\0') {
        snprintf(cx->codex_home, sizeof(cx->codex_home), "%s", env_codex);
    } else {
        snprintf(cx->codex_home, sizeof(cx->codex_home), "%s/.codex", cfg->home_dir);
    }
    (void)find_state_db_path(cx->codex_home, cx->db_path, sizeof(cx->db_path));
    (void)find_codex_bin(cfg->home_dir, cx->codex_bin, sizeof(cx->codex_bin));
    snprintf(cx->forks_path, sizeof(cx->forks_path), "%s/.fastcontrol/codex-forks.json", cfg->home_dir);

    const char *env_sock = getenv("CODEX_APP_SERVER_SOCK");
    if (env_sock && env_sock[0] != '\0') {
        snprintf(cx->daemon_sock_path, sizeof(cx->daemon_sock_path), "%s", env_sock);
    } else {
        snprintf(cx->daemon_sock_path, sizeof(cx->daemon_sock_path),
                 "%s/app-server-control/app-server-control.sock", cx->codex_home);
    }

    char ipc_path[512];
    if (cfg->ipc_path[0] != '\0') {
        snprintf(ipc_path, sizeof(ipc_path), "%s", cfg->ipc_path);
    } else {
        snprintf(ipc_path, sizeof(ipc_path), "%s/ipc/ipc.sock", cx->codex_home);
    }

    pthread_mutex_init(&cx->client_mu, NULL);
    pthread_cond_init(&cx->client_cv, NULL);
    pthread_mutex_init(&cx->list_mu, NULL);
    pthread_mutex_init(&cx->mu, NULL);
    pthread_mutex_init(&cx->org_cache_mu, NULL);
    pthread_mutex_init(&cx->links_mu, NULL);
    pthread_mutex_init(&cx->cmd_mu, NULL);
    pthread_mutex_init(&cx->owner_mu, NULL);
    pthread_cond_init(&cx->owner_probe_cv, NULL);
    pthread_mutex_init(&cx->session_mu, NULL);
    pthread_cond_init(&cx->session_cv, NULL);
    pthread_mutex_init(&cx->list_wake_mu, NULL);
    pthread_cond_init(&cx->list_wake_cv, NULL);
    pthread_mutex_init(&cx->jobs_mu, NULL);
    pthread_cond_init(&cx->jobs_cv, NULL);

    atomic_init(&cx->stopping, false);
    atomic_init(&cx->list_refresh_requested, false);

    load_fork_links(cx);
    cx_refresh_commands_unlocked(cx, NULL);
    cx->ipc = ipc_create(ipc_path, on_ipc_broadcast, on_ipc_reset, cx);
    if (cx->ipc && hub) {
        ipc_set_hub(cx->ipc, hub);
    }
    cx->app_server = codex_appserver_create(
        cx->daemon_sock_path, cx->codex_bin, cfg->home_dir,
        on_appserver_notify, on_appserver_request, on_appserver_reset, cx);
    return cx;
}

void codex_start(CodexEngine *cx) {
    if (!cx) {
        return;
    }
    pthread_mutex_lock(&cx->mu);
    if (cx->started) {
        pthread_mutex_unlock(&cx->mu);
        return;
    }
    cx->started = true;
    atomic_store(&cx->stopping, false);
    pthread_mutex_unlock(&cx->mu);

    if (cx->app_server && codex_appserver_daemon_socket_exists(cx->app_server)) {
        (void)codex_appserver_connect_daemon(cx->app_server);
    }
    if (cx->ipc) {
        ipc_start(cx->ipc);
    }
    codex_refresh_list(cx);

    if (pthread_create(&cx->session_thread, NULL, session_thread_main, cx) == 0) {
        cx->session_thread_started = true;
    }
    if (pthread_create(&cx->list_thread, NULL, list_thread_main, cx) == 0) {
        cx->list_thread_started = true;
    }
}

void codex_stop(CodexEngine *cx) {
    if (!cx) {
        return;
    }
    atomic_store(&cx->stopping, true);
    if (cx->hub) {
        hub_wake_waiters(cx->hub);
    }

    if (cx->ipc) {
        ipc_stop(cx->ipc);
    }
    if (cx->app_server) {
        codex_appserver_stop(cx->app_server);
    }

    pthread_mutex_lock(&cx->list_wake_mu);
    pthread_cond_broadcast(&cx->list_wake_cv);
    pthread_mutex_unlock(&cx->list_wake_mu);

    pthread_mutex_lock(&cx->session_mu);
    pthread_cond_broadcast(&cx->session_cv);
    pthread_mutex_unlock(&cx->session_mu);

    if (cx->list_thread_started) {
        (void)pthread_join(cx->list_thread, NULL);
        cx->list_thread_started = false;
    }
    if (cx->session_thread_started) {
        (void)pthread_join(cx->session_thread, NULL);
        cx->session_thread_started = false;
    }

    pthread_mutex_lock(&cx->jobs_mu);
    while (cx->active_jobs > 0) {
        pthread_cond_wait(&cx->jobs_cv, &cx->jobs_mu);
    }
    pthread_mutex_unlock(&cx->jobs_mu);

    if (cx->app_server) {
        codex_appserver_stop(cx->app_server);
    }

    pthread_mutex_lock(&cx->mu);
    cx->started = false;
    pthread_mutex_unlock(&cx->mu);
}

void codex_destroy(CodexEngine *cx) {
    if (!cx) {
        return;
    }
    codex_stop(cx);

    if (cx->app_server) {
        codex_appserver_destroy(cx->app_server);
        cx->app_server = NULL;
    }
    if (cx->ipc) {
        ipc_destroy(cx->ipc);
        cx->ipc = NULL;
    }

    while (cx->ipc_q_head) {
        IpcFrameQueueItem *qi = cx->ipc_q_head;
        cx->ipc_q_head = qi->next;
        yyjson_doc_free(qi->doc);
        free(qi);
    }
    cx->ipc_q_tail = NULL;

    while (cx->as_q_head) {
        AppSrvEventItem *ev = cx->as_q_head;
        cx->as_q_head = ev->next;
        yyjson_doc_free(ev->doc);
        free(ev);
    }
    cx->as_q_tail = NULL;

    while (cx->pending_reqs) {
        PendingServerReq *pr = cx->pending_reqs;
        cx->pending_reqs = pr->next;
        yyjson_doc_free(pr->doc);
        free(pr);
    }

    while (cx->sessions) {
        CodexSession *s = cx->sessions;
        cx->sessions = s->next;
        session_destroy(s);
    }

    while (cx->execs) {
        ExecRun *x = cx->execs;
        cx->execs = x->next;
        x->next = NULL;
        exec_run_unref(x);
    }

    thread_list_free(cx->threads, cx->thread_count);
    org_snapshot_free(&cx->org_state);
    org_snapshot_free(&cx->org_cache_snap);
    free(cx->list_json);

    for (size_t i = 0; i < cx->prev_state_count; i++) {
        free(cx->prev_states[i].id);
    }
    free(cx->prev_states);

    for (size_t i = 0; i < cx->link_count; i++) {
        free(cx->links[i].child);
        free(cx->links[i].parent);
    }
    free(cx->links);
    cx_cmd_list_free(cx->cached_cmds, cx->cached_cmd_count);
    cx_cmd_list_free(cx->local_cmds, cx->local_cmd_count);

    for (size_t i = 0; i < cx->owner_cache_count; i++) {
        free(cx->owner_cache[i].path);
    }
    free(cx->owner_cache);
    free(cx->clients);

    rollout_caches_clear();

    pthread_cond_destroy(&cx->jobs_cv);
    pthread_mutex_destroy(&cx->jobs_mu);
    pthread_cond_destroy(&cx->list_wake_cv);
    pthread_mutex_destroy(&cx->list_wake_mu);
    pthread_cond_destroy(&cx->session_cv);
    pthread_mutex_destroy(&cx->session_mu);
    pthread_cond_destroy(&cx->owner_probe_cv);
    pthread_mutex_destroy(&cx->owner_mu);
    pthread_mutex_destroy(&cx->cmd_mu);
    pthread_mutex_destroy(&cx->links_mu);
    pthread_mutex_destroy(&cx->org_cache_mu);
    pthread_mutex_destroy(&cx->mu);
    pthread_mutex_destroy(&cx->list_mu);
    pthread_cond_destroy(&cx->client_cv);
    pthread_mutex_destroy(&cx->client_mu);
    free(cx);
}

bool codex_available(const CodexEngine *cx) {
    char db_path[768];
    if (cx_copy_db_path(cx, db_path, sizeof(db_path))) {
        return true;
    }
    return cx && cx->codex_bin[0] != '\0';
}

bool codex_desktop_connected(const CodexEngine *cx) {
    if (!cx) {
        return false;
    }
    if (cx->app_server && codex_appserver_mode(cx->app_server) == APPSRV_DAEMON_WS) {
        return true;
    }
    return cx->ipc && ipc_connected(cx->ipc);
}

const char *codex_sync_mode(CodexEngine *cx) {
    if (!cx) {
        return "standalone";
    }
    if (cx->app_server && codex_appserver_mode(cx->app_server) == APPSRV_DAEMON_WS) {
        return "shared-daemon";
    }
    if (cx->ipc && ipc_connected(cx->ipc)) {
        return "legacy-ipc";
    }
    return "standalone";
}

size_t codex_running_count(const CodexManager *cx) {
    return cx ? atomic_load(&cx->running_count) : 0u;
}

void codex_append_active_sessions(CodexEngine *cx, yyjson_mut_doc *doc, yyjson_mut_val *arr) {
    if (!cx || !doc || !arr) return;
    pthread_mutex_lock(&cx->mu);
    for (size_t i = 0u; i < cx->thread_count; i++) {
        const ThreadInfo *t = &cx->threads[i];
        if (t->running || t->attention) {
            yyjson_mut_val *o = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, o, "provider", "codex");
            yyjson_mut_obj_add_strcpy(doc, o, "id", t->id ? t->id : "");
            yyjson_mut_obj_add_strcpy(doc, o, "title", (t->title && t->title[0]) ? t->title : "Codex");
            yyjson_mut_obj_add_bool(doc, o, "running", t->running);
            yyjson_mut_obj_add_bool(doc, o, "needsYou", t->attention);
            yyjson_mut_obj_add_bool(doc, o, "hasSwarm", false);
            yyjson_mut_obj_add_bool(doc, o, "swarmActive", false);
            yyjson_mut_obj_add_int(doc, o, "swarmWorking", 0);
            yyjson_mut_obj_add_int(doc, o, "swarmTotal", 0);
            yyjson_mut_obj_add_sint(doc, o, "updatedAt", t->recency);
            yyjson_mut_arr_add_val(arr, o);
        }
    }
    pthread_mutex_unlock(&cx->mu);
}
