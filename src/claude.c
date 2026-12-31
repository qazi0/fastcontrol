#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "types.h"
#include "claude_registry.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#ifndef _WIN32
#include <dirent.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <openssl/evp.h>

#ifndef _WIN32
extern char **environ;
#endif

/* --- Internal declarations matching src/claude_transcript.c --- */

typedef struct CtQuestion {
    char *id;
    char *header;
    char *question;
    char **options;
    size_t option_count;
    char **descriptions;
    size_t desc_count;
    bool other;
    bool secret;
    bool multi_select;
    bool free_text;
} CtQuestion;

typedef struct CtCommand {
    char *name;
    char *description;
    char *input_hint;
} CtCommand;

typedef struct CtRequestOption {
    char *id;
    char *label;
    char *kind;
} CtRequestOption;

typedef struct CtRequest {
    char *id;
    char *method;
    char *kind;
    char *title;
    char *body;
    CtRequestOption *options;
    size_t option_count;
    CtQuestion *questions;
    size_t question_count;
} CtRequest;

typedef struct CtMeta {
    char *provider;
    char *permission_mode;
    char *title;
    char *cwd;
    char *branch;
    char *model;
    char *effort;
    int64_t ctx_used;
    int64_t ctx_max;
    int64_t turn_at;
    bool has_older;
    char *mode;
    bool running;
    bool read_only;
    char *agent_state;
    CtRequest *requests;
    size_t request_count;
    CtCommand *commands;
    size_t command_count;
} CtMeta;

typedef struct CtItem {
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
} CtItem;

typedef struct CtTurn {
    char *key;
    char *turn_id;
    char *status;
    int64_t started_at;
    int64_t duration_ms;
    char *error;
    bool has_diff;
    CtItem *items;
    size_t item_count;
    size_t item_cap;
} CtTurn;

typedef struct CtDiff {
    char *key;
    char *text;
} CtDiff;

typedef struct CtToolPos {
    char *tool_id;
    size_t turn_idx;
    size_t item_idx;
} CtToolPos;

typedef struct CtTranscript {
    CtMeta meta;
    CtTurn *turns;
    size_t turn_count;
    size_t turn_cap;
    char *first;
    char *parent_id;
    bool more;
    CtDiff *diffs;
    size_t diff_count;
    size_t diff_cap;
    int cur;
    CtToolPos *tools;
    size_t tool_count;
    size_t tool_cap;
    bool agent;
    char *origin;
} CtTranscript;

typedef struct CtWorkRef {
    char *id;
    char *tool_id;
    char *title;
    char *kind;
    char *state;
    char *output;
    char *directory;
    int64_t at;
} CtWorkRef;

typedef struct CtWorkSummary {
    char *activity;
    char *model;
    bool finished;
} CtWorkSummary;

typedef struct CtWorkIndex {
    dev_t dev;
    ino_t ino;
    int64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t offset;
    uint8_t checkpoint[32];
    bool has_file;
    CtWorkRef *refs;
    size_t ref_count;
    size_t ref_cap;
    CtWorkRef *tools;
    size_t tool_count;
    size_t tool_cap;
} CtWorkIndex;

extern CtTranscript *ct_new(void);
extern void ct_free(CtTranscript *tr);
extern void ct_meta_free(CtMeta *m);
extern void ct_meta_copy(CtMeta *dst, const CtMeta *src);
extern void ct_meta_merge_commands(CtMeta *m, yyjson_val *arr);
extern void ct_item_free(CtItem *it);
extern void ct_turn_free(CtTurn *t);
extern void ct_turn_copy(CtTurn *dst, const CtTurn *src);
extern char *ct_clip_plain(const char *s, size_t n);
extern char *ct_compact_json(yyjson_val *v, size_t max_bytes);
extern const char *ct_image_mime(const uint8_t *buf, size_t len);
extern char *ct_base64_encode(const uint8_t *src, size_t len, size_t *out_len);
extern CtTurn *ct_ensure_turn(CtTranscript *tr, const char *key, int64_t at_ms);
extern CtTurn *ct_current_turn(CtTranscript *tr);
extern void ct_upsert_item(CtTranscript *tr, const CtItem *it);
extern void ct_reindex(CtTranscript *tr);
extern void ct_trim_turns(CtTranscript *tr, size_t max_turns);
extern void ct_block_to_item(yyjson_val *block, const char *id, const char *home_dir, CtItem *out);
extern void ct_apply_record(CtTranscript *tr, yyjson_val *r, const char *home_dir);
extern CtTranscript *ct_read_file(const char *path, int window, int64_t tail_bytes,
                                       bool agent, const char *home_dir);
extern void ct_diff_append(CtTranscript *tr, const char *key, const char *diff_text);
extern const char *ct_diff_get(const CtTranscript *tr, const char *key);
extern char *ct_diff_all(const CtTranscript *tr);
extern yyjson_mut_val *ct_meta_to_json(yyjson_mut_doc *doc, const CtMeta *m);
extern yyjson_mut_val *ct_turn_to_json(yyjson_mut_doc *doc, const CtTurn *t);
extern yyjson_mut_val *ct_turns_to_json(yyjson_mut_doc *doc, const CtTurn *turns, size_t count);
extern void ct_work_index_free(CtWorkIndex *idx);
extern bool ct_work_index_scan(CtWorkIndex *idx, const char *path);
extern void ct_work_summary_free(CtWorkSummary *s);
extern bool ct_work_summary_read(const char *path, CtWorkSummary *out);
extern bool ct_fork_file(const char *path, const char *source_id, const char *title,
                            char out_child[37], char *err_buf, size_t err_cap);
extern bool ct_fork_file_at(const char *path, const char *source_id, const char *title,
                            const char *up_to_turn_key,
                            char out_child[37], char *err_buf, size_t err_cap);

/* --- Constants --- */

#define CLAUDE_WORK_PREFIX "claude-work:"
#define CLAUDE_WORK_PREFIX_LEN 12u
#define CLAUDE_SCAN_THREADS 4
#define CLAUDE_MAX_QUEUE 20u
#define CLAUDE_MAX_LINE (192u * 1024u * 1024u)

/* --- Data structures --- */

typedef struct ClaudePref {
    char *id;
    char *title;
    char *parent_id;
    char *model;
    char *effort;
    char *permission;
    bool archived;
} ClaudePref;

typedef struct ClaudeThreadInfo {
    char *provider;
    char *id;
    char *title;
    char *preview;
    char *cwd;
    char *source;
    char *kind;
    int64_t recency;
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
    char *last_msg;
    int64_t turn_at;
    char *branch;
    char *display_title;
    char *relation;
    char *model;
    char *effort;
    char *rollout;
    char *origin;
    int subagent_count;
    char **group_ids;
    size_t group_id_count;
} ClaudeThreadInfo;

typedef struct ClaudeOrgGroup {
    char *id;
    char *name;
    char *kind;
    int order;
} ClaudeOrgGroup;

typedef struct ClaudeOrgPlacement {
    char *id;
    char *display_title;
    char **group_ids;
    size_t group_id_count;
    char *parent_id;
    char *relation;
    bool archived;
    bool detached;
} ClaudeOrgPlacement;

typedef struct ClaudeOrgSnapshot {
    ClaudeOrgGroup *groups;
    size_t group_count;
    ClaudeOrgPlacement *placements;
    size_t placement_count;
} ClaudeOrgSnapshot;

typedef struct ClaudeEntry {
    char *id;
    ClaudeThreadInfo info;
    CtMeta meta;
    char *path;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t size;
    int64_t sub_mtime_sec;
    int64_t sub_mtime_nsec;
} ClaudeEntry;

#define CL_COMPLETE_SETTLE_MS 6000u
#define CL_COMPLETE_MIN_IDLE_POLLS 2u

typedef struct ClaudeActive {
    char *id;
    char *session_id;
    char *cwd;
    char *state;
} ClaudeActive;

typedef struct ClaudePrevActive {
    char *session_id;
    char *cwd;
    bool running;
    bool blocked;
    bool pending_complete;
    uint64_t idle_since_ms;
    uint32_t idle_polls;
} ClaudePrevActive;

typedef struct ClaudeModel {
    char *resolved;
    char *slug;
    char *name;
    char *description;
    char *default_effort;
    char **efforts;
    size_t effort_count;
} ClaudeModel;

typedef struct ClaudeWatch {
    Client *client;
    char *id;
    int window;
    uint64_t generation;
    /* For claude-work: subagent watches */
    bool is_work;
    char *parent;
    bool has_file;
    int64_t last_size;
    int64_t last_mtime_sec;
    int64_t last_mtime_nsec;
    char *last_state;
    uint8_t last_digest[32];
    bool has_digest;
} ClaudeWatch;

typedef struct ClaudeWorkIndexEntry {
    char *path;
    CtWorkIndex idx;
} ClaudeWorkIndexEntry;

typedef struct ClaudePermission {
    char *req_id;
    char *tool;
    char *input_json;
    char *suggestions_json;
    int64_t at_ms;
} ClaudePermission;

typedef struct ClaudeControlWaiter {
    char *req_id;
    bool done;
    char *response_json;
} ClaudeControlWaiter;

typedef struct ClaudeQueuedMsg {
    char id[37];
    char *text;
    char **images;
    size_t image_count;
    char *content_json; /* pre-encoded JSON array for user message content */
} ClaudeQueuedMsg;

typedef struct ClaudeStreamBlock {
    int block_idx;
    char *item_id;
    char *item_kind;
    StrBuf arg_buf;
    char *def_json;
    bool finalized;
} ClaudeStreamBlock;

typedef struct ClaudePublishedTurn {
    char *key;
    char *json;
} ClaudePublishedTurn;

typedef struct ClaudeRun {
    ClaudeManager *cm;
    char id[64];
    char cwd[PATH_MAX];
    pid_t pid;
    int stdin_fd;
    int stdout_fd;
    int refcount; /* guarded by cm->mu */

    pthread_mutex_t write_mu;
    pthread_mutex_t send_mu;
    pthread_mutex_t mu;
    pthread_cond_t cv;

    CtTranscript *view;
    ClaudePref options;

    ClaudeQueuedMsg *queue;
    size_t queue_len;
    size_t queue_cap;

    ClaudeControlWaiter *controls;
    size_t control_count;
    size_t control_cap;

    ClaudePermission *perms;
    size_t perm_count;
    size_t perm_cap;

    bool ready;
    bool done;
    bool alive;
    bool running;
    bool streamed;
    bool interrupted;
    bool dirty_pending;

    char *reply_id;
    ClaudeStreamBlock *blocks;
    size_t block_count;
    size_t block_cap;

    ClaudePublishedTurn *published;
    size_t published_count;
    size_t published_cap;
    char *last_meta_json;
    uint64_t last_flush_ms;
    uint64_t idle_since_ms;
} ClaudeRun;

typedef struct ClaudeWorkEntry {
    ClaudeThreadInfo info;
    char *root;
    char *path;
    char *directory;
} ClaudeWorkEntry;

typedef struct ClaudeWatchedMod {
    char *id;
    int64_t mtime_sec;
    int64_t mtime_nsec;
} ClaudeWatchedMod;

struct ClaudeManager {
    Hub *hub;
    char home_dir[512];
    char bin[PATH_MAX];
    char root_dir[PATH_MAX];
    char prefs_path[PATH_MAX];

    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_mutex_t client_mu;
    pthread_mutex_t refresh_mu;
    pthread_mutex_t models_mu;
    pthread_cond_t models_cv;
    bool models_busy;
    pthread_mutex_t work_mu;

    bool started;
    bool stopping;
    bool refresh_pending;
    int active_workers;
    atomic_size_t running_count;
    atomic_bool list_dirty;
    pthread_t bg_thread;
    bool bg_started;

    /* Stamp cache for cl_load_desktop_org (guarded by refresh_mu) */
    bool org_stamp_valid;
    uint64_t org_stamp_hash;
    size_t org_stamp_count;

    /* Routine CLI throttle for `claude agents --json` (45s matching v0.2.35) */
    atomic_uint_least64_t last_agents_cli_ms;

    /* Connected Client* registry (guarded by client_mu) */
    Client **clients;
    size_t client_count;
    size_t client_cap;

    /* Guarded by mu */
    ClaudeEntry *entries;
    size_t entry_count;
    size_t entry_cap;

    ClaudeRun **runs;
    size_t run_count;
    size_t run_cap;

    ClaudePref *prefs;
    size_t pref_count;
    size_t pref_cap;

    ClaudeActive *active;
    size_t active_count;

    ClaudePrevActive *prev_active;
    size_t prev_active_count;
    bool has_active_baseline;

    ClaudeRegistry registry;
    ClaudeOrgSnapshot org_state;

    ClaudeModel *models;
    size_t model_count;
    int64_t models_at_sec;

    ClaudeWatch *watches;
    size_t watch_count;
    size_t watch_cap;

    ClaudeWatchedMod *watched_mods;
    size_t watched_mod_count;
    size_t watched_mod_cap;

    char *last_list_json;
    size_t last_list_len;

    /* Guarded by work_mu (individually heap-allocated entries prevent realloc UAF) */
    ClaudeWorkIndexEntry **work_indexes;
    size_t work_index_count;
    size_t work_index_cap;
};

/* --- Small helpers --- */

static char *cl_strdup_n(const char *s, size_t n) {
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    if (n > 0) memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static char *cl_strdup(const char *s) {
    if (!s) return NULL;
    return cl_strdup_n(s, strlen(s));
}

static void cl_set_str(char **slot, const char *val) {
    if (!val) {
        free(*slot);
        *slot = NULL;
        return;
    }
    char *copy = cl_strdup(val);
    if (!copy) return;
    free(*slot);
    *slot = copy;
}

static const char *cl_jstr(yyjson_val *obj, const char *key) {
    if (!obj || !yyjson_is_obj(obj)) return "";
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_str(v)) return "";
    return yyjson_get_str(v);
}

static bool cl_jbool(yyjson_val *obj, const char *key) {
    if (!obj || !yyjson_is_obj(obj)) return false;
    yyjson_val *v = yyjson_obj_get(obj, key);
    return v && yyjson_is_true(v);
}

static bool cl_jnum(yyjson_val *obj, const char *key, int64_t *out) {
    if (!obj || !yyjson_is_obj(obj)) return false;
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_num(v)) return false;
    if (yyjson_is_sint(v)) {
        *out = yyjson_get_sint(v);
        return true;
    }
    if (yyjson_is_uint(v)) {
        *out = (int64_t)yyjson_get_uint(v);
        return true;
    }
    *out = (int64_t)yyjson_get_real(v);
    return true;
}

static bool cl_is_uuid36(const char *s) {
    if (!s || strlen(s) != 36) return false;
    for (size_t i = 0; i < 36; i++) {
        char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

static bool cl_valid_perm(const char *p) {
    if (!p || !p[0]) return true;
    return strcmp(p, "default") == 0 || strcmp(p, "acceptEdits") == 0 ||
           strcmp(p, "plan") == 0 || strcmp(p, "auto") == 0 ||
           strcmp(p, "manual") == 0 ||
           strcmp(p, "bypassPermissions") == 0 || strcmp(p, "dontAsk") == 0;
}

static bool cl_valid_effort(const char *e) {
    if (!e || !e[0]) return true;
    return strcmp(e, "low") == 0 || strcmp(e, "medium") == 0 ||
           strcmp(e, "high") == 0 || strcmp(e, "xhigh") == 0 ||
           strcmp(e, "max") == 0;
}

static bool cl_is_work_id(const char *id) {
    return id && strncmp(id, CLAUDE_WORK_PREFIX, CLAUDE_WORK_PREFIX_LEN) == 0;
}

static bool cl_is_agent_control_op(const char *op) {
    if (!op) return false;
    static const char *const kOps[] = {
        "send", "stop", "wake", "settings", "approve", "answer",
        "compact", "archive", "unarchive", "rename", "fork",
        "release", "openDesktop"
    };
    for (size_t i = 0; i < sizeof(kOps) / sizeof(kOps[0]); i++) {
        if (strcmp(op, kOps[i]) == 0) return true;
    }
    return false;
}

/* --- Safe client push tracking --- */

static void cl_register_client(ClaudeManager *cm, Client *client) {
    if (!cm || !client) return;
    pthread_mutex_lock(&cm->client_mu);
    for (size_t i = 0; i < cm->client_count; i++) {
        if (cm->clients[i] == client) {
            pthread_mutex_unlock(&cm->client_mu);
            return;
        }
    }
    if (cm->client_count >= cm->client_cap) {
        size_t ncap = cm->client_cap ? cm->client_cap * 2 : 16;
        Client **nc = (Client **)realloc(cm->clients, ncap * sizeof(Client *));
        if (nc) {
            cm->clients = nc;
            cm->client_cap = ncap;
        }
    }
    if (cm->client_count < cm->client_cap) {
        cm->clients[cm->client_count++] = client;
    }
    pthread_mutex_unlock(&cm->client_mu);
}

/* Caller holds cm->client_mu */
static bool cl_client_is_alive_locked(const ClaudeManager *cm, Client *client) {
    for (size_t i = 0; i < cm->client_count; i++) {
        if (cm->clients[i] == client) return true;
    }
    return false;
}

/*
 * Lock hierarchy: client_mu -> cm->mu.
 * Atomically checks client liveness before inserting/updating a watch so a
 * concurrent claude_client_closed() cannot leave behind a zombie watch.
 */
static bool cl_upsert_watch(ClaudeManager *cm, Client *client, const char *id,
                            bool is_work, const char *parent, bool more,
                            int *out_window, uint64_t *out_gen) {
    if (!cm || !client || !id || !id[0]) return false;
    pthread_mutex_lock(&cm->client_mu);
    if (!cl_client_is_alive_locked(cm, client)) {
        pthread_mutex_unlock(&cm->client_mu);
        return false;
    }
    pthread_mutex_lock(&cm->mu);
    ClaudeWatch *w = NULL;
    for (size_t i = 0; i < cm->watch_count; i++) {
        if (cm->watches[i].client == client && strcmp(cm->watches[i].id, id) == 0) {
            w = &cm->watches[i];
            if (more) w->window += 15;
            w->generation++;
            if (is_work) {
                w->is_work = true;
                if (parent && parent[0]) cl_set_str(&w->parent, parent);
            }
            break;
        }
    }
    if (!w) {
        if (cm->watch_count >= cm->watch_cap) {
            size_t ncap = cm->watch_cap ? cm->watch_cap * 2 : 16;
            ClaudeWatch *nw = (ClaudeWatch *)realloc(cm->watches, ncap * sizeof(ClaudeWatch));
            if (nw) {
                cm->watches = nw;
                cm->watch_cap = ncap;
            }
        }
        if (cm->watch_count < cm->watch_cap) {
            w = &cm->watches[cm->watch_count++];
            memset(w, 0, sizeof(*w));
            w->client = client;
            w->id = cl_strdup(id);
            w->window = more ? 30 : 15;
            w->generation = 1;
            w->is_work = is_work;
            if (is_work && parent && parent[0]) w->parent = cl_strdup(parent);
        }
    }
    bool ok = (w != NULL);
    if (ok) {
        if (out_window) *out_window = w->window;
        if (out_gen) *out_gen = w->generation;
    }
    pthread_mutex_unlock(&cm->mu);
    pthread_mutex_unlock(&cm->client_mu);
    return ok;
}

static void cl_push_safe(ClaudeManager *cm, Client *client, const char *json, size_t len) {
    if (!cm || !client || !json || len == 0) return;
    pthread_mutex_lock(&cm->client_mu);
    if (cl_client_is_alive_locked(cm, client)) {
        (void)client_push(client, json, len);
    }
    pthread_mutex_unlock(&cm->client_mu);
}

static void cl_emit_doc(ClaudeManager *cm, Client *client, yyjson_mut_doc *doc) {
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    if (root && yyjson_mut_is_obj(root)) {
        yyjson_mut_obj_put(root, yyjson_mut_str(doc, "provider"), yyjson_mut_str(doc, "claude"));
    }
    size_t len = 0;
    char *s = yyjson_mut_to_str(doc, &len);
    if (s) {
        cl_push_safe(cm, client, s, len);
        free(s);
    }
}

static void cl_send_ack(ClaudeManager *cm, Client *client, const char *op,
                        const char *id, const char *nonce, bool ok, const char *msg,
                        const char *extra_key, const char *extra_str,
                        bool has_queued, bool queued) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "ack");
    yyjson_mut_obj_add_str(doc, root, "provider", "claude");
    yyjson_mut_obj_add_strcpy(doc, root, "op", op ? op : "");
    yyjson_mut_obj_add_strcpy(doc, root, "id", id ? id : "");
    if (nonce && nonce[0]) {
        yyjson_mut_obj_add_strcpy(doc, root, "nonce", nonce);
    }
    yyjson_mut_obj_add_bool(doc, root, "ok", ok);
    if (!ok && msg && msg[0]) {
        yyjson_mut_obj_add_strcpy(doc, root, "msg", msg);
    }
    if (extra_key && extra_str) {
        yyjson_mut_obj_add_strcpy(doc, root, extra_key, extra_str);
    }
    if (has_queued) {
        yyjson_mut_obj_add_bool(doc, root, "queued", queued);
    }
    cl_emit_doc(cm, client, doc);
    yyjson_mut_doc_free(doc);
}

typedef struct ClaudeHandoffConflict {
    bool is_owner_busy;
    char owner_kind[32];
    pid_t owner_pid;
    char status[32];
    bool can_take_over;
} ClaudeHandoffConflict;

static void cl_send_owner_busy_ack(ClaudeManager *cm, Client *client, const char *op,
                                   const char *id, const char *nonce, const char *msg,
                                   const ClaudeHandoffConflict *conflict) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "ack");
    yyjson_mut_obj_add_str(doc, root, "provider", "claude");
    yyjson_mut_obj_add_strcpy(doc, root, "op", op ? op : "");
    yyjson_mut_obj_add_strcpy(doc, root, "id", id ? id : "");
    if (nonce && nonce[0]) {
        yyjson_mut_obj_add_strcpy(doc, root, "nonce", nonce);
    }
    yyjson_mut_obj_add_bool(doc, root, "ok", false);
    yyjson_mut_obj_add_strcpy(doc, root, "msg", (msg && msg[0]) ? msg : "Session Is Busy On The Mac");
    yyjson_mut_obj_add_str(doc, root, "code", "owner_busy");
    yyjson_mut_obj_add_strcpy(doc, root, "ownerKind", conflict->owner_kind);
    yyjson_mut_obj_add_sint(doc, root, "ownerPid", (int64_t)conflict->owner_pid);
    yyjson_mut_obj_add_strcpy(doc, root, "status", conflict->status);
    yyjson_mut_obj_add_bool(doc, root, "canTakeOver", conflict->can_take_over);
    yyjson_mut_obj_add_bool(doc, root, "needsTakeover", true);
    cl_emit_doc(cm, client, doc);
    yyjson_mut_doc_free(doc);
}

static void cl_broadcast_event(ClaudeManager *cm, const char *id, const char *kind,
                               const char *title, const char *text, const char *cwd) {
    if (!cm || !cm->hub) return;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "event");
    yyjson_mut_obj_add_str(doc, root, "provider", "claude");
    yyjson_mut_obj_add_strcpy(doc, root, "id", id ? id : "");
    yyjson_mut_obj_add_strcpy(doc, root, "kind", kind ? kind : "");
    yyjson_mut_obj_add_strcpy(doc, root, "title", title ? title : "");
    yyjson_mut_obj_add_strcpy(doc, root, "text", text ? text : "");
    yyjson_mut_obj_add_strcpy(doc, root, "cwd", cwd ? cwd : "");
    size_t len = 0;
    char *s = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (s) {
        hub_broadcast_events(cm->hub, s, len);
        free(s);
    }
}

static const char *cl_normalize_state(const char *s) {
    if (!s || !s[0]) return "idle";
    if (strcmp(s, "busy") == 0) return "running";
    return s;
}

static bool cl_state_is_running(const char *s) {
    return s && (strcmp(s, "running") == 0 || strcmp(s, "busy") == 0);
}

static bool cl_state_is_blocked(const char *s) {
    return s && strcmp(s, "blocked") == 0;
}

static void cl_prev_active_free(ClaudePrevActive *p) {
    if (!p) return;
    free(p->session_id);
    free(p->cwd);
    memset(p, 0, sizeof(*p));
}

/* Pure state-machine helper for Claude external session completion confirmation.
 * Normalizes "busy" == "running", suppresses "completed" on "blocked" (attention),
 * and requires >= CL_COMPLETE_MIN_IDLE_POLLS consecutive idle polls over >= CL_COMPLETE_SETTLE_MS. */
bool claude_eval_completion_transition(
    bool seen,
    bool prev_running,
    bool prev_blocked,
    bool prev_pending_complete,
    uint64_t prev_idle_since_ms,
    uint32_t prev_idle_polls,
    const char *cur_state,
    uint64_t now_ms,
    bool *out_next_running,
    bool *out_next_blocked,
    bool *out_next_pending_complete,
    uint64_t *out_next_idle_since_ms,
    uint32_t *out_next_idle_polls,
    bool *out_emit_completed,
    bool *out_emit_attention
) {
    bool cur_run = cl_state_is_running(cur_state);
    bool cur_blk = cl_state_is_blocked(cur_state);
    bool next_run = false;
    bool next_blk = cur_blk;
    bool next_pending = false;
    uint64_t next_idle_since = 0u;
    uint32_t next_idle_polls = 0u;
    bool emit_completed = false;
    bool emit_attention = false;

    if (cur_blk) {
        if (!seen || !prev_blocked) {
            emit_attention = true;
        }
    } else if (cur_run) {
        next_run = true;
    } else {
        if (seen && (prev_running || prev_blocked)) {
            next_pending = true;
            next_idle_since = now_ms;
            next_idle_polls = 1u;
        } else if (seen && prev_pending_complete) {
            uint32_t polls = prev_idle_polls + 1u;
            if (polls >= CL_COMPLETE_MIN_IDLE_POLLS &&
                now_ms >= prev_idle_since_ms &&
                (now_ms - prev_idle_since_ms) >= CL_COMPLETE_SETTLE_MS) {
                emit_completed = true;
            } else {
                next_pending = true;
                next_idle_since = prev_idle_since_ms;
                next_idle_polls = polls;
            }
        }
    }

    if (out_next_running) *out_next_running = next_run;
    if (out_next_blocked) *out_next_blocked = next_blk;
    if (out_next_pending_complete) *out_next_pending_complete = next_pending;
    if (out_next_idle_since_ms) *out_next_idle_since_ms = next_idle_since;
    if (out_next_idle_polls) *out_next_idle_polls = next_idle_polls;
    if (out_emit_completed) *out_emit_completed = emit_completed;
    if (out_emit_attention) *out_emit_attention = emit_attention;
    return emit_completed;
}

static void cl_update_running_activity(ClaudeManager *cm) {
    if (!cm) return;
    size_t count = 0;
    pthread_mutex_lock(&cm->mu);
    for (size_t i = 0; i < cm->run_count; i++) {
        ClaudeRun *run = cm->runs[i];
        pthread_mutex_lock(&run->mu);
        bool r = run->running;
        pthread_mutex_unlock(&run->mu);
        if (r) count++;
    }
    for (size_t a = 0; a < cm->active_count; a++) {
        const char *sid = cm->active[a].session_id;
        if (!sid || !sid[0]) continue;
        if (!cl_state_is_running(cm->active[a].state)) continue;
        /* Skip duplicates in cm->active or sessions already counted in cm->runs */
        bool dup = false;
        for (size_t prev = 0; prev < a; prev++) {
            if (cm->active[prev].session_id && strcmp(cm->active[prev].session_id, sid) == 0 &&
                cl_state_is_running(cm->active[prev].state)) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        bool in_runs = false;
        for (size_t i = 0; i < cm->run_count; i++) {
            if (strcmp(cm->runs[i]->id, sid) == 0) {
                in_runs = true;
                break;
            }
        }
        if (in_runs) continue;
        bool archived = false;
        for (size_t p = 0; p < cm->pref_count; p++) {
            if (cm->prefs[p].id && strcmp(cm->prefs[p].id, sid) == 0) {
                archived = cm->prefs[p].archived;
                break;
            }
        }
        if (!archived) count++;
    }
    pthread_mutex_unlock(&cm->mu);

    size_t prev = atomic_exchange(&cm->running_count, count);
    if (prev != count && cm->hub) {
        hub_notify_activity(cm->hub);
    }
}

/* --- Struct cleanup helpers --- */

static void cl_pref_free(ClaudePref *p) {
    free(p->id);
    free(p->title);
    free(p->parent_id);
    free(p->model);
    free(p->effort);
    free(p->permission);
    memset(p, 0, sizeof(*p));
}

static void cl_pref_copy(ClaudePref *dst, const ClaudePref *src) {
    cl_pref_free(dst);
    if (!src) return;
    dst->id = cl_strdup(src->id);
    dst->title = cl_strdup(src->title);
    dst->parent_id = cl_strdup(src->parent_id);
    dst->model = cl_strdup(src->model);
    dst->effort = cl_strdup(src->effort);
    dst->permission = cl_strdup(src->permission);
    dst->archived = src->archived;
}

static void cl_thread_info_free(ClaudeThreadInfo *t) {
    free(t->provider);
    free(t->id);
    free(t->title);
    free(t->preview);
    free(t->cwd);
    free(t->source);
    free(t->kind);
    free(t->parent_id);
    free(t->agent_path);
    free(t->agent_name);
    free(t->agent_id);
    free(t->agent_tool_id);
    free(t->agent_state);
    free(t->activity);
    free(t->last_msg);
    free(t->branch);
    free(t->display_title);
    free(t->relation);
    free(t->model);
    free(t->effort);
    free(t->rollout);
    free(t->origin);
    for (size_t i = 0; i < t->group_id_count; i++) free(t->group_ids[i]);
    free(t->group_ids);
    memset(t, 0, sizeof(*t));
}

static void cl_org_snapshot_free(ClaudeOrgSnapshot *s) {
    if (!s) return;
    for (size_t i = 0; i < s->group_count; i++) {
        free(s->groups[i].id);
        free(s->groups[i].name);
        free(s->groups[i].kind);
    }
    free(s->groups);
    for (size_t i = 0; i < s->placement_count; i++) {
        free(s->placements[i].id);
        free(s->placements[i].display_title);
        for (size_t j = 0; j < s->placements[i].group_id_count; j++) {
            free(s->placements[i].group_ids[j]);
        }
        free(s->placements[i].group_ids);
        free(s->placements[i].parent_id);
        free(s->placements[i].relation);
    }
    free(s->placements);
    memset(s, 0, sizeof(*s));
}

static void cl_org_snapshot_copy(ClaudeOrgSnapshot *dst, const ClaudeOrgSnapshot *src) {
    cl_org_snapshot_free(dst);
    if (!src) return;
    if (src->group_count > 0) {
        dst->groups = (ClaudeOrgGroup *)calloc(src->group_count, sizeof(ClaudeOrgGroup));
        if (dst->groups) {
            dst->group_count = src->group_count;
            for (size_t i = 0; i < src->group_count; i++) {
                dst->groups[i].id = cl_strdup(src->groups[i].id);
                dst->groups[i].name = cl_strdup(src->groups[i].name);
                dst->groups[i].kind = cl_strdup(src->groups[i].kind);
                dst->groups[i].order = src->groups[i].order;
            }
        }
    }
    if (src->placement_count > 0) {
        dst->placements = (ClaudeOrgPlacement *)calloc(src->placement_count, sizeof(ClaudeOrgPlacement));
        if (dst->placements) {
            dst->placement_count = src->placement_count;
            for (size_t i = 0; i < src->placement_count; i++) {
                dst->placements[i].id = cl_strdup(src->placements[i].id);
                dst->placements[i].display_title = cl_strdup(src->placements[i].display_title);
                dst->placements[i].parent_id = cl_strdup(src->placements[i].parent_id);
                dst->placements[i].relation = cl_strdup(src->placements[i].relation);
                dst->placements[i].archived = src->placements[i].archived;
                dst->placements[i].detached = src->placements[i].detached;
                if (src->placements[i].group_id_count > 0) {
                    dst->placements[i].group_ids = (char **)calloc(src->placements[i].group_id_count, sizeof(char *));
                    if (dst->placements[i].group_ids) {
                        dst->placements[i].group_id_count = src->placements[i].group_id_count;
                        for (size_t j = 0; j < src->placements[i].group_id_count; j++) {
                            dst->placements[i].group_ids[j] = cl_strdup(src->placements[i].group_ids[j]);
                        }
                    }
                }
            }
        }
    }
}

static void cl_thread_info_copy(ClaudeThreadInfo *dst, const ClaudeThreadInfo *src) {
    cl_thread_info_free(dst);
    dst->provider = cl_strdup(src->provider);
    dst->id = cl_strdup(src->id);
    dst->title = cl_strdup(src->title);
    dst->preview = cl_strdup(src->preview);
    dst->cwd = cl_strdup(src->cwd);
    dst->source = cl_strdup(src->source);
    dst->kind = cl_strdup(src->kind);
    dst->recency = src->recency;
    dst->active = src->active;
    dst->live = src->live;
    dst->running = src->running;
    dst->attention = src->attention;
    dst->subagent = src->subagent;
    dst->parent_id = cl_strdup(src->parent_id);
    dst->agent_path = cl_strdup(src->agent_path);
    dst->agent_name = cl_strdup(src->agent_name);
    dst->agent_id = cl_strdup(src->agent_id);
    dst->agent_tool_id = cl_strdup(src->agent_tool_id);
    dst->agent_state = cl_strdup(src->agent_state);
    dst->activity = cl_strdup(src->activity);
    dst->last_msg = cl_strdup(src->last_msg);
    dst->turn_at = src->turn_at;
    dst->branch = cl_strdup(src->branch);
    dst->display_title = cl_strdup(src->display_title);
    dst->relation = cl_strdup(src->relation);
    dst->model = cl_strdup(src->model);
    dst->effort = cl_strdup(src->effort);
    dst->rollout = cl_strdup(src->rollout);
    dst->origin = cl_strdup(src->origin);
    dst->subagent_count = src->subagent_count;
    if (src->group_id_count > 0 && src->group_ids) {
        dst->group_ids = (char **)calloc(src->group_id_count, sizeof(char *));
        if (dst->group_ids) {
            dst->group_id_count = src->group_id_count;
            for (size_t i = 0; i < src->group_id_count; i++) {
                dst->group_ids[i] = cl_strdup(src->group_ids[i]);
            }
        }
    }
}

static void cl_entry_free(ClaudeEntry *e) {
    free(e->id);
    cl_thread_info_free(&e->info);
    ct_meta_free(&e->meta);
    free(e->path);
    memset(e, 0, sizeof(*e));
}

static void cl_model_free(ClaudeModel *m) {
    free(m->resolved);
    free(m->slug);
    free(m->name);
    free(m->description);
    free(m->default_effort);
    for (size_t i = 0; i < m->effort_count; i++) free(m->efforts[i]);
    free(m->efforts);
    memset(m, 0, sizeof(*m));
}

static void cl_active_free(ClaudeActive *a) {
    free(a->id);
    free(a->session_id);
    free(a->cwd);
    free(a->state);
    memset(a, 0, sizeof(*a));
}

static void cl_watch_free(ClaudeWatch *w) {
    free(w->id);
    free(w->parent);
    free(w->last_state);
    memset(w, 0, sizeof(*w));
}

static void cl_work_entry_free(ClaudeWorkEntry *w) {
    cl_thread_info_free(&w->info);
    free(w->root);
    free(w->path);
    free(w->directory);
    memset(w, 0, sizeof(*w));
}

static yyjson_mut_val *cl_thread_info_to_json(yyjson_mut_doc *doc, const ClaudeThreadInfo *t) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (t->provider && t->provider[0]) yyjson_mut_obj_add_strcpy(doc, o, "provider", t->provider);
    yyjson_mut_obj_add_strcpy(doc, o, "id", t->id ? t->id : "");
    yyjson_mut_obj_add_strcpy(doc, o, "title", t->title ? t->title : "");
    yyjson_mut_obj_add_strcpy(doc, o, "preview", t->preview ? t->preview : "");
    yyjson_mut_obj_add_strcpy(doc, o, "cwd", t->cwd ? t->cwd : "");
    yyjson_mut_obj_add_strcpy(doc, o, "source", t->source ? t->source : "claude");
    if (t->kind && t->kind[0]) yyjson_mut_obj_add_strcpy(doc, o, "kind", t->kind);
    yyjson_mut_obj_add_sint(doc, o, "recency", t->recency);
    yyjson_mut_obj_add_bool(doc, o, "active", t->active);
    yyjson_mut_obj_add_bool(doc, o, "live", t->live);
    yyjson_mut_obj_add_bool(doc, o, "running", t->running);
    if (t->attention) yyjson_mut_obj_add_bool(doc, o, "attention", true);
    if (t->subagent) yyjson_mut_obj_add_bool(doc, o, "subagent", true);
    if (t->parent_id && t->parent_id[0]) yyjson_mut_obj_add_strcpy(doc, o, "parentId", t->parent_id);
    if (t->agent_path && t->agent_path[0]) yyjson_mut_obj_add_strcpy(doc, o, "agentPath", t->agent_path);
    if (t->agent_name && t->agent_name[0]) yyjson_mut_obj_add_strcpy(doc, o, "agentName", t->agent_name);
    if (t->agent_id && t->agent_id[0]) yyjson_mut_obj_add_strcpy(doc, o, "agentId", t->agent_id);
    if (t->agent_tool_id && t->agent_tool_id[0]) yyjson_mut_obj_add_strcpy(doc, o, "toolId", t->agent_tool_id);
    if (t->agent_state && t->agent_state[0]) yyjson_mut_obj_add_strcpy(doc, o, "agentState", t->agent_state);
    if (t->activity && t->activity[0]) yyjson_mut_obj_add_strcpy(doc, o, "activity", t->activity);
    if (t->last_msg && t->last_msg[0]) yyjson_mut_obj_add_strcpy(doc, o, "lastMsg", t->last_msg);
    if (t->turn_at != 0) yyjson_mut_obj_add_sint(doc, o, "turnAt", t->turn_at);
    if (t->branch && t->branch[0]) yyjson_mut_obj_add_strcpy(doc, o, "branch", t->branch);
    if (t->display_title && t->display_title[0]) yyjson_mut_obj_add_strcpy(doc, o, "displayTitle", t->display_title);
    if (t->relation && t->relation[0]) yyjson_mut_obj_add_strcpy(doc, o, "relation", t->relation);
    if (t->model && t->model[0]) yyjson_mut_obj_add_strcpy(doc, o, "model", t->model);
    yyjson_mut_obj_add_strcpy(doc, o, "origin", (t->origin && t->origin[0]) ? t->origin : "app");
    yyjson_mut_obj_add_int(doc, o, "subagentCount", t->subagent_count);
    if (t->group_id_count > 0 && t->group_ids) {
        yyjson_mut_val *ga = yyjson_mut_arr(doc);
        for (size_t i = 0; i < t->group_id_count; i++) {
            if (t->group_ids[i] && t->group_ids[i][0]) {
                yyjson_mut_arr_add_strcpy(doc, ga, t->group_ids[i]);
            }
        }
        if (yyjson_mut_arr_size(ga) > 0) {
            yyjson_mut_obj_add_val(doc, o, "groupIds", ga);
        }
    }
    return o;
}

/* --- Binary discovery & child env --- */

static void cl_find_binary(const char *home_dir, char out[PATH_MAX]) {
    out[0] = '\0';
#ifdef _WIN32
    static const char *const kWinNames[] = {"claude.exe", "claude.cmd", "claude.bat"};
    if (home_dir && home_dir[0] != '\0') {
        char cand[PATH_MAX];
        for (size_t ni = 0; ni < sizeof(kWinNames) / sizeof(kWinNames[0]); ni++) {
            snprintf(cand, sizeof(cand), "%s\\.local\\bin\\%s", home_dir, kWinNames[ni]);
            struct stat st;
            if (stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
                snprintf(out, PATH_MAX, "%s", cand);
                return;
            }
            snprintf(cand, sizeof(cand), "%s\\AppData\\Roaming\\npm\\%s", home_dir, kWinNames[ni]);
            if (stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
                snprintf(out, PATH_MAX, "%s", cand);
                return;
            }
        }
    }
    const char *path_env = getenv("PATH");
    if (!path_env) return;
    const char *p = path_env;
    while (*p) {
        const char *sep = strchr(p, ';');
        size_t dlen = sep ? (size_t)(sep - p) : strlen(p);
        while (dlen > 0 && (p[dlen - 1] == '\\' || p[dlen - 1] == '/')) dlen--;
        if (dlen > 0 && dlen + 16 < PATH_MAX) {
            for (size_t ni = 0; ni < sizeof(kWinNames) / sizeof(kWinNames[0]); ni++) {
                char cand[PATH_MAX];
                snprintf(cand, sizeof(cand), "%.*s\\%s", (int)dlen, p, kWinNames[ni]);
                struct stat st;
                if (stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
                    snprintf(out, PATH_MAX, "%s", cand);
                    return;
                }
            }
        }
        if (!sep) break;
        p = sep + 1;
    }
#else
    char candidates[3][PATH_MAX];
    snprintf(candidates[0], sizeof(candidates[0]), "%s/.local/bin/claude", home_dir);
    snprintf(candidates[1], sizeof(candidates[1]), "/opt/homebrew/bin/claude");
    snprintf(candidates[2], sizeof(candidates[2]), "/usr/local/bin/claude");
    for (int i = 0; i < 3; i++) {
        struct stat st;
        if (stat(candidates[i], &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0) {
            snprintf(out, PATH_MAX, "%s", candidates[i]);
            return;
        }
    }
    const char *path_env = getenv("PATH");
    if (!path_env) return;
    const char *p = path_env;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen > 0 && dlen + 8 < PATH_MAX) {
            char cand[PATH_MAX];
            memcpy(cand, p, dlen);
            memcpy(cand + dlen, "/claude", 8);
            struct stat st;
            if (stat(cand, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0) {
                snprintf(out, PATH_MAX, "%s", cand);
                return;
            }
        }
        if (!colon) break;
        p = colon + 1;
    }
#endif
}

static char **cl_build_child_env(const char *home_dir) {
    size_t count = 0;
    if (environ) {
        while (environ[count]) count++;
    }
    char **envp = (char **)calloc(count + 3, sizeof(char *));
    if (!envp) return NULL;
    size_t out_i = 0;
    bool has_path = false;
    for (size_t i = 0; i < count; i++) {
#ifdef _WIN32
        if (strncasecmp(environ[i], "CLAUDECODE=", 11) == 0) continue;
        if (strncasecmp(environ[i], "PATH=", 5) == 0) {
            has_path = true;
            StrBuf pb;
            strbuf_init(&pb);
            strbuf_append_str(&pb, environ[i]);
            char extra[PATH_MAX];
            snprintf(extra, sizeof(extra), ";%s\\.local\\bin;%s\\AppData\\Roaming\\npm", home_dir, home_dir);
            strbuf_append_str(&pb, extra);
            envp[out_i++] = pb.data;
        } else {
            envp[out_i++] = cl_strdup(environ[i]);
        }
#else
        if (strncmp(environ[i], "CLAUDECODE=", 11) == 0) continue;
        if (strncmp(environ[i], "PATH=", 5) == 0) {
            has_path = true;
            StrBuf pb;
            strbuf_init(&pb);
            strbuf_append_str(&pb, environ[i]);
            char extra[PATH_MAX];
            snprintf(extra, sizeof(extra), ":%s/.local/bin:/opt/homebrew/bin:/usr/local/bin", home_dir);
            strbuf_append_str(&pb, extra);
            envp[out_i++] = pb.data;
        } else {
            envp[out_i++] = cl_strdup(environ[i]);
        }
#endif
    }
    if (!has_path) {
        char pbuf[PATH_MAX];
#ifdef _WIN32
        snprintf(pbuf, sizeof(pbuf), "PATH=%s\\.local\\bin;%s\\AppData\\Roaming\\npm", home_dir, home_dir);
#else
        snprintf(pbuf, sizeof(pbuf), "PATH=%s/.local/bin:/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin", home_dir);
#endif
        envp[out_i++] = cl_strdup(pbuf);
    }
    envp[out_i] = NULL;
    return envp;
}

static void cl_free_env(char **envp) {
    if (!envp) return;
    for (size_t i = 0; envp[i]; i++) free(envp[i]);
    free(envp);
}

/* --- Preferences persistence (~/.fastcontrol/claude-state.json) --- */

static void cl_load_prefs(ClaudeManager *cm) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (!read_file_bounded(cm->prefs_path, 4u * 1024u * 1024u, &raw, &len)) return;
    yyjson_doc *doc = yyjson_read((const char *)raw, len, 0);
    free(raw);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (root && yyjson_is_obj(root)) {
        size_t idx, max_i;
        yyjson_val *k, *v;
        yyjson_obj_foreach(root, idx, max_i, k, v) {
            if (!yyjson_is_str(k) || !yyjson_is_obj(v)) continue;
            if (cm->pref_count >= cm->pref_cap) {
                size_t ncap = cm->pref_cap ? cm->pref_cap * 2 : 32;
                ClaudePref *np = (ClaudePref *)realloc(cm->prefs, ncap * sizeof(ClaudePref));
                if (!np) break;
                cm->prefs = np;
                cm->pref_cap = ncap;
            }
            ClaudePref *p = &cm->prefs[cm->pref_count++];
            memset(p, 0, sizeof(*p));
            p->id = cl_strdup(yyjson_get_str(k));
            const char *s = cl_jstr(v, "title");
            if (s[0]) p->title = cl_strdup(s);
            s = cl_jstr(v, "parentId");
            if (s[0]) p->parent_id = cl_strdup(s);
            s = cl_jstr(v, "model");
            if (s[0]) p->model = cl_strdup(s);
            s = cl_jstr(v, "effort");
            if (s[0]) p->effort = cl_strdup(s);
            s = cl_jstr(v, "permission");
            if (s[0]) p->permission = cl_strdup(s);
            p->archived = cl_jbool(v, "archived");
        }
    }
    yyjson_doc_free(doc);
}

static void cl_get_pref(ClaudeManager *cm, const char *id, ClaudePref *out) {
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&cm->mu);
    for (size_t i = 0; i < cm->pref_count; i++) {
        if (cm->prefs[i].id && strcmp(cm->prefs[i].id, id) == 0) {
            cl_pref_copy(out, &cm->prefs[i]);
            break;
        }
    }
    pthread_mutex_unlock(&cm->mu);
}

static bool cl_opt_streq(const char *a, const char *b) {
    const char *sa = a ? a : "";
    const char *sb = b ? b : "";
    return strcmp(sa, sb) == 0;
}

static bool cl_set_pref(ClaudeManager *cm, const char *id, const ClaudePref *p) {
    pthread_mutex_lock(&cm->mu);
    bool found = false;
    bool unchanged = false;
    for (size_t i = 0; i < cm->pref_count; i++) {
        if (cm->prefs[i].id && strcmp(cm->prefs[i].id, id) == 0) {
            if (cl_opt_streq(cm->prefs[i].title, p->title) &&
                cl_opt_streq(cm->prefs[i].parent_id, p->parent_id) &&
                cl_opt_streq(cm->prefs[i].model, p->model) &&
                cl_opt_streq(cm->prefs[i].effort, p->effort) &&
                cl_opt_streq(cm->prefs[i].permission, p->permission) &&
                cm->prefs[i].archived == p->archived) {
                unchanged = true;
            } else {
                cl_pref_copy(&cm->prefs[i], p);
                cl_set_str(&cm->prefs[i].id, id);
            }
            found = true;
            break;
        }
    }
    if (unchanged) {
        pthread_mutex_unlock(&cm->mu);
        return true;
    }
    if (!found) {
        if (cm->pref_count >= cm->pref_cap) {
            size_t ncap = cm->pref_cap ? cm->pref_cap * 2 : 32;
            ClaudePref *np = (ClaudePref *)realloc(cm->prefs, ncap * sizeof(ClaudePref));
            if (!np) {
                pthread_mutex_unlock(&cm->mu);
                return false;
            }
            cm->prefs = np;
            cm->pref_cap = ncap;
        }
        memset(&cm->prefs[cm->pref_count], 0, sizeof(ClaudePref));
        cl_pref_copy(&cm->prefs[cm->pref_count], p);
        cl_set_str(&cm->prefs[cm->pref_count].id, id);
        cm->pref_count++;
    }
    atomic_store(&cm->list_dirty, true);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        pthread_mutex_unlock(&cm->mu);
        return false;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    for (size_t i = 0; i < cm->pref_count; i++) {
        const ClaudePref *pr = &cm->prefs[i];
        if (!pr->id || !pr->id[0]) continue;
        yyjson_mut_val *o = yyjson_mut_obj(doc);
        if (pr->title && pr->title[0]) yyjson_mut_obj_add_strcpy(doc, o, "title", pr->title);
        if (pr->parent_id && pr->parent_id[0]) yyjson_mut_obj_add_strcpy(doc, o, "parentId", pr->parent_id);
        if (pr->model && pr->model[0]) yyjson_mut_obj_add_strcpy(doc, o, "model", pr->model);
        if (pr->effort && pr->effort[0]) yyjson_mut_obj_add_strcpy(doc, o, "effort", pr->effort);
        if (pr->permission && pr->permission[0]) yyjson_mut_obj_add_strcpy(doc, o, "permission", pr->permission);
        if (pr->archived) yyjson_mut_obj_add_bool(doc, o, "archived", true);
        yyjson_mut_obj_add(root, yyjson_mut_strcpy(doc, pr->id), o);
    }
    size_t len = 0;
    char *json = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    pthread_mutex_unlock(&cm->mu);

    if (!json) return false;
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/.fastcontrol", cm->home_dir);
    (void)mkdir(dir, 0700);
    bool ok = write_file_atomic(cm->prefs_path, json, len, 0600);
    free(json);
    return ok;
}

/* --- Subprocess helper via posix_spawn --- */

static bool cl_spawn_capture(ClaudeManager *cm, const char *exe, char *const argv[],
                             const char *cwd, const char *stdin_data, size_t stdin_len,
                             int timeout_ms, StrBuf *out_buf) {
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) return false;
    (void)fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_pipe[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);

    if (stdin_data && stdin_len > 0) {
        if (pipe(in_pipe) != 0) {
            close(out_pipe[0]);
            close(out_pipe[1]);
            return false;
        }
        (void)fcntl(in_pipe[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(in_pipe[1], F_SETFD, FD_CLOEXEC);
    }

    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (cwd && cwd[0]) {
        SPAWN_ADDCHDIR(&fa, cwd);
    }
    if (in_pipe[0] >= 0) {
        posix_spawn_file_actions_adddup2(&fa, in_pipe[0], STDIN_FILENO);
    } else if (devnull >= 0) {
        posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO);
    }
    posix_spawn_file_actions_adddup2(&fa, out_pipe[1], STDOUT_FILENO);
    if (devnull >= 0) {
        posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
    }

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short sflags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    sflags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    (void)posix_spawnattr_setflags(&attr, sflags);
    (void)posix_spawnattr_setpgroup(&attr, 0);

    char **envp = cl_build_child_env(cm->home_dir);
    pid_t pid = -1;
    int rc = posix_spawn(&pid, exe, &fa, &attr, argv, envp ? envp : environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    cl_free_env(envp);
    if (devnull >= 0) close(devnull);
    close(out_pipe[1]);
    if (in_pipe[0] >= 0) close(in_pipe[0]);

    if (rc != 0) {
        close(out_pipe[0]);
        if (in_pipe[1] >= 0) close(in_pipe[1]);
        return false;
    }

    if (in_pipe[1] >= 0) {
        size_t written = 0;
        while (written < stdin_len) {
            ssize_t w = write(in_pipe[1], stdin_data + written, stdin_len - written);
            if (w < 0) {
                if (errno == EINTR) continue;
                break;
            }
            written += (size_t)w;
        }
        close(in_pipe[1]);
    }

    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    bool timed_out = false;
    char tmp[8192];
    for (;;) {
        pthread_mutex_lock(&cm->mu);
        bool stop = cm->stopping;
        pthread_mutex_unlock(&cm->mu);
        if (stop) {
            timed_out = true;
            break;
        }
        uint64_t now_ms = monotonic_ms();
        if (now_ms >= deadline) {
            timed_out = true;
            break;
        }
        int wait_ms = (int)(deadline - now_ms);
        if (wait_ms > 150) wait_ms = 150;
        struct pollfd pfd;
        pfd.fd = out_pipe[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        ssize_t n = read(out_pipe[0], tmp, sizeof(tmp));
        if (n > 0) {
            if (out_buf->len + (size_t)n > 4u * 1024u * 1024u) {
                timed_out = true;
                break;
            }
            if (!strbuf_append(out_buf, tmp, (size_t)n)) {
                timed_out = true;
                break;
            }
        } else if (n == 0) {
            break;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            break;
        }
    }

    close(out_pipe[0]);
    if (timed_out && pid > 1) {
        kill(-pid, SIGKILL);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return !timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* --- Model catalog --- */

static void cl_set_models_from_val(ClaudeManager *cm, yyjson_val *arr) {
    if (!arr || !yyjson_is_arr(arr) || yyjson_arr_size(arr) == 0) return;
    size_t count = yyjson_arr_size(arr);
    ClaudeModel *models = (ClaudeModel *)calloc(count, sizeof(ClaudeModel));
    if (!models) return;
    size_t out_n = 0;
    size_t idx, max_i;
    yyjson_val *el;
    yyjson_arr_foreach(arr, idx, max_i, el) {
        if (!yyjson_is_obj(el)) continue;
        ClaudeModel *m = &models[out_n++];
        m->slug = cl_strdup(cl_jstr(el, "value"));
        const char *res = cl_jstr(el, "resolvedModel");
        if (res[0]) m->resolved = cl_strdup(res);
        m->name = cl_strdup(cl_jstr(el, "displayName"));
        const char *desc = cl_jstr(el, "description");
        if (desc[0]) m->description = cl_strdup(desc);

        yyjson_val *se = yyjson_obj_get(el, "supportsEffort");
        bool se_known = (se && yyjson_is_bool(se));
        bool se_val = (se && yyjson_is_true(se));
        yyjson_val *levels = yyjson_obj_get(el, "supportedEffortLevels");
        if (levels && yyjson_is_arr(levels) && (!se_known || se_val)) {
            size_t lc = yyjson_arr_size(levels);
            if (lc > 0) {
                m->efforts = (char **)calloc(lc, sizeof(char *));
                if (m->efforts) {
                    size_t li, lmax;
                    yyjson_val *lv;
                    yyjson_arr_foreach(levels, li, lmax, lv) {
                        if (yyjson_is_str(lv)) {
                            m->efforts[m->effort_count++] = cl_strdup(yyjson_get_str(lv));
                        }
                    }
                }
            }
        }
        if (m->effort_count == 0 && se_val) {
            m->efforts = (char **)calloc(1, sizeof(char *));
            if (m->efforts) {
                m->efforts[0] = cl_strdup("low");
                m->effort_count = 1;
            }
        }
        if (m->effort_count > 0) {
            m->default_effort = cl_strdup(m->efforts[0]);
        } else {
            m->default_effort = cl_strdup("");
        }
    }

    pthread_mutex_lock(&cm->mu);
    for (size_t i = 0; i < cm->model_count; i++) cl_model_free(&cm->models[i]);
    free(cm->models);
    cm->models = models;
    cm->model_count = out_n;
    cm->models_at_sec = unix_time_s();
    pthread_mutex_unlock(&cm->mu);
}

static char *cl_resolved_model(ClaudeManager *cm, const char *val) {
    if (!val || !val[0]) return cl_strdup("");
    pthread_mutex_lock(&cm->mu);
    for (size_t i = 0; i < cm->model_count; i++) {
        if (cm->models[i].slug && strcmp(cm->models[i].slug, val) == 0 &&
            cm->models[i].resolved && cm->models[i].resolved[0]) {
            char *r = cl_strdup(cm->models[i].resolved);
            pthread_mutex_unlock(&cm->mu);
            return r;
        }
    }
    pthread_mutex_unlock(&cm->mu);
    return cl_strdup(val);
}

static bool cl_discover_models(ClaudeManager *cm, char *err_buf, size_t err_cap) {
    pthread_mutex_lock(&cm->models_mu);
    while (cm->models_busy) {
        pthread_cond_wait(&cm->models_cv, &cm->models_mu);
    }
    cm->models_busy = true;
    pthread_mutex_unlock(&cm->models_mu);

    bool result = false;
    pthread_mutex_lock(&cm->mu);
    bool fresh = (cm->model_count > 0 && (unix_time_s() - cm->models_at_sec) < 60);
    pthread_mutex_unlock(&cm->mu);
    if (fresh) {
        result = true;
        goto done;
    }
    if (!cm->bin[0]) {
        snprintf(err_buf, err_cap, "Install Claude Code On This Mac");
        goto done;
    }

    char base_dir[PATH_MAX];
    snprintf(base_dir, sizeof(base_dir), "%s/.fastcontrol", cm->home_dir);
    (void)mkdir(base_dir, 0700);
    char cwd[PATH_MAX];
    snprintf(cwd, sizeof(cwd), "%s/.fastcontrol/model-catalog", cm->home_dir);
    (void)mkdir(cwd, 0700);

    int in_p[2] = {-1, -1};
    int out_p[2] = {-1, -1};
    if (pipe(in_p) != 0 || pipe(out_p) != 0) {
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        snprintf(err_buf, err_cap, "Could Not Read Claude Models");
        goto done;
    }
    (void)fcntl(in_p[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(in_p[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_p[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_p[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_p[0], F_SETFL, O_NONBLOCK);

    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    SPAWN_ADDCHDIR(&fa, cwd);
    posix_spawn_file_actions_adddup2(&fa, in_p[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, out_p[1], STDOUT_FILENO);
    if (devnull >= 0) posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);

    char *argv[] = {
        cm->bin,
        (char *)"-p",
        (char *)"--safe-mode",
        (char *)"--input-format", (char *)"stream-json",
        (char *)"--output-format", (char *)"stream-json",
        (char *)"--verbose",
        (char *)"--model", (char *)"claude-haiku-5-5",
        (char *)"--effort", (char *)"low",
        NULL
    };
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short sflags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    sflags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    (void)posix_spawnattr_setflags(&attr, sflags);
    (void)posix_spawnattr_setpgroup(&attr, 0);

    char **envp = cl_build_child_env(cm->home_dir);
    pid_t pid = -1;
    int rc = posix_spawn(&pid, cm->bin, &fa, &attr, argv, envp ? envp : environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    cl_free_env(envp);
    if (devnull >= 0) close(devnull);
    close(in_p[0]);
    close(out_p[1]);

    if (rc != 0) {
        close(in_p[1]);
        close(out_p[0]);
        snprintf(err_buf, err_cap, "Could Not Read Claude Models");
        goto done;
    }

    yyjson_mut_doc *idoc = yyjson_mut_doc_new(NULL);
    if (idoc) {
        yyjson_mut_val *ir = yyjson_mut_obj(idoc);
        yyjson_mut_doc_set_root(idoc, ir);
        yyjson_mut_obj_add_str(idoc, ir, "type", "control_request");
        yyjson_mut_obj_add_str(idoc, ir, "request_id", "models");
        yyjson_mut_val *rq = yyjson_mut_obj(idoc);
        yyjson_mut_obj_add_str(idoc, rq, "subtype", "initialize");
        yyjson_mut_obj_add_val(idoc, ir, "request", rq);
        size_t ilen = 0;
        char *istr = yyjson_mut_to_str(idoc, &ilen);
        yyjson_mut_doc_free(idoc);
        if (istr) {
            ssize_t nw1 = write(in_p[1], istr, ilen);
            ssize_t nw2 = write(in_p[1], "\n", 1);
            (void)nw1;
            (void)nw2;
            free(istr);
        }
    }

    uint64_t deadline = monotonic_ms() + 20000u;
    StrBuf lbuf;
    strbuf_init(&lbuf);
    bool got = false;
    bool got_err = false;
    char rbuf[8192];

    while (!got && !got_err && monotonic_ms() < deadline) {
        pthread_mutex_lock(&cm->mu);
        bool stop = cm->stopping;
        pthread_mutex_unlock(&cm->mu);
        if (stop) break;

        struct pollfd pfd = {out_p[0], POLLIN, 0};
        int pr = poll(&pfd, 1, 150);
        if (pr <= 0) continue;
        ssize_t n = read(out_p[0], rbuf, sizeof(rbuf));
        if (n <= 0) {
            if (n == 0) break;
            if (errno == EAGAIN || errno == EINTR) continue;
            break;
        }
        size_t pos = 0;
        while (pos < (size_t)n) {
            const char *nl = (const char *)memchr(rbuf + pos, '\n', (size_t)n - pos);
            size_t seg = nl ? (size_t)(nl - (rbuf + pos)) : ((size_t)n - pos);
            if (lbuf.len + seg < 4u * 1024u * 1024u) strbuf_append(&lbuf, rbuf + pos, seg);
            if (nl) {
                yyjson_doc *pdoc = yyjson_read(lbuf.data, lbuf.len, 0);
                if (pdoc) {
                    yyjson_val *pr_root = yyjson_doc_get_root(pdoc);
                    if (strcmp(cl_jstr(pr_root, "type"), "control_response") == 0) {
                        yyjson_val *resp = yyjson_obj_get(pr_root, "response");
                        if (strcmp(cl_jstr(resp, "subtype"), "error") == 0) {
                            snprintf(err_buf, err_cap, "%s", cl_jstr(resp, "error"));
                            got_err = true;
                        } else {
                            yyjson_val *inner = resp ? yyjson_obj_get(resp, "response") : NULL;
                            yyjson_val *mods = inner ? yyjson_obj_get(inner, "models") : NULL;
                            if (mods && yyjson_is_arr(mods) && yyjson_arr_size(mods) > 0) {
                                cl_set_models_from_val(cm, mods);
                                got = true;
                            }
                        }
                    }
                    yyjson_doc_free(pdoc);
                }
                lbuf.len = 0;
                pos += seg + 1;
            } else {
                pos = (size_t)n;
            }
        }
    }

    strbuf_free(&lbuf);
    close(in_p[1]);
    close(out_p[0]);
    if (pid > 1) {
        kill(-pid, SIGKILL);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }

    if (!got && !got_err) {
        snprintf(err_buf, err_cap, "Could Not Read Claude Models");
    }
    result = got;

done:
    pthread_mutex_lock(&cm->models_mu);
    cm->models_busy = false;
    pthread_cond_signal(&cm->models_cv);
    pthread_mutex_unlock(&cm->models_mu);
    return result;
}

/* --- ClaudeRun refcount & lifecycle --- */

static void cl_run_free(ClaudeRun *r) {
    if (!r) return;
    if (r->stdin_fd >= 0) close(r->stdin_fd);
    if (r->stdout_fd >= 0) close(r->stdout_fd);
    ct_free(r->view);
    cl_pref_free(&r->options);
    for (size_t i = 0; i < r->queue_len; i++) {
        free(r->queue[i].text);
        for (size_t j = 0; j < r->queue[i].image_count; j++) free(r->queue[i].images[j]);
        free(r->queue[i].images);
        free(r->queue[i].content_json);
    }
    free(r->queue);
    for (size_t i = 0; i < r->control_count; i++) {
        free(r->controls[i].req_id);
        free(r->controls[i].response_json);
    }
    free(r->controls);
    for (size_t i = 0; i < r->perm_count; i++) {
        free(r->perms[i].req_id);
        free(r->perms[i].tool);
        free(r->perms[i].input_json);
        free(r->perms[i].suggestions_json);
    }
    free(r->perms);
    free(r->reply_id);
    for (size_t i = 0; i < r->block_count; i++) {
        free(r->blocks[i].item_id);
        free(r->blocks[i].item_kind);
        strbuf_free(&r->blocks[i].arg_buf);
        free(r->blocks[i].def_json);
    }
    free(r->blocks);
    for (size_t i = 0; i < r->published_count; i++) {
        free(r->published[i].key);
        free(r->published[i].json);
    }
    free(r->published);
    free(r->last_meta_json);
    pthread_cond_destroy(&r->cv);
    pthread_mutex_destroy(&r->mu);
    pthread_mutex_destroy(&r->send_mu);
    pthread_mutex_destroy(&r->write_mu);
    free(r);
}

/* Caller holds cm->mu */
static ClaudeRun *cl_find_run_locked(ClaudeManager *cm, const char *id) {
    for (size_t i = 0; i < cm->run_count; i++) {
        if (strcmp(cm->runs[i]->id, id) == 0) return cm->runs[i];
    }
    return NULL;
}

static ClaudeRun *cl_get_run_ref(ClaudeManager *cm, const char *id) {
    pthread_mutex_lock(&cm->mu);
    ClaudeRun *r = cl_find_run_locked(cm, id);
    if (r) r->refcount++;
    pthread_mutex_unlock(&cm->mu);
    return r;
}

static void cl_run_unref(ClaudeRun *r) {
    if (!r) return;
    ClaudeManager *cm = r->cm;
    pthread_mutex_lock(&cm->mu);
    r->refcount--;
    bool do_free = (r->refcount <= 0);
    pthread_mutex_unlock(&cm->mu);
    if (do_free) cl_run_free(r);
}

static bool cl_run_write_json(ClaudeRun *r, yyjson_mut_doc *doc) {
    size_t len = 0;
    char *s = yyjson_mut_to_str(doc, &len);
    if (!s) return false;
    pthread_mutex_lock(&r->write_mu);
    bool ok = false;
    if (r->stdin_fd >= 0) {
        size_t pos = 0;
        ok = true;
        while (pos < len) {
            ssize_t w = write(r->stdin_fd, s + pos, len - pos);
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            pos += (size_t)w;
        }
        if (ok) {
            ssize_t wn = write(r->stdin_fd, "\n", 1);
            if (wn != 1) ok = false;
        }
    }
    pthread_mutex_unlock(&r->write_mu);
    free(s);
    return ok;
}

static void cl_run_close_stdin(ClaudeRun *r) {
    if (!r) return;
    pthread_mutex_lock(&r->write_mu);
    if (r->stdin_fd >= 0) {
        close(r->stdin_fd);
        r->stdin_fd = -1;
    }
    pthread_mutex_unlock(&r->write_mu);
}

static void cl_run_kill(ClaudeRun *r) {
    if (!r) return;
    cl_run_close_stdin(r);
    pthread_mutex_lock(&r->mu);
    pid_t pid = r->pid;
    pthread_mutex_unlock(&r->mu);
    if (pid > 1) {
        kill(-pid, SIGTERM);
    }
}

static void cl_run_sigkill(ClaudeRun *r) {
    if (!r) return;
    cl_run_close_stdin(r);
    pthread_mutex_lock(&r->mu);
    pid_t pid = r->pid;
    pthread_mutex_unlock(&r->mu);
    if (pid > 1) {
        kill(-pid, SIGKILL);
    }
}

/* Build Meta snapshot (caller holds r->mu) */
static void cl_run_snapshot_locked(ClaudeRun *r, CtMeta *out_meta,
                                   CtTurn **out_turns, size_t *out_turn_count) {
    ct_meta_copy(out_meta, &r->view->meta);
    cl_set_str(&out_meta->provider, "claude");
    cl_set_str(&out_meta->cwd, r->cwd);
    if (r->options.effort) cl_set_str(&out_meta->effort, r->options.effort);
    if (r->options.permission) cl_set_str(&out_meta->permission_mode, r->options.permission);
    out_meta->running = r->running;
    cl_set_str(&out_meta->mode, r->alive ? "live" : "tail");

    /* Replace requests with pending permissions sorted by timestamp */
    for (size_t i = 0; i < out_meta->request_count; i++) {
        free(out_meta->requests[i].id);
        free(out_meta->requests[i].method);
        free(out_meta->requests[i].kind);
        free(out_meta->requests[i].title);
        free(out_meta->requests[i].body);
        for (size_t ro = 0; ro < out_meta->requests[i].option_count; ro++) {
            free(out_meta->requests[i].options[ro].id);
            free(out_meta->requests[i].options[ro].label);
            free(out_meta->requests[i].options[ro].kind);
        }
        free(out_meta->requests[i].options);
        for (size_t q = 0; q < out_meta->requests[i].question_count; q++) {
            free(out_meta->requests[i].questions[q].id);
            free(out_meta->requests[i].questions[q].header);
            free(out_meta->requests[i].questions[q].question);
            for (size_t o = 0; o < out_meta->requests[i].questions[q].option_count; o++) {
                free(out_meta->requests[i].questions[q].options[o]);
            }
            free(out_meta->requests[i].questions[q].options);
            for (size_t d = 0; d < out_meta->requests[i].questions[q].desc_count; d++) {
                free(out_meta->requests[i].questions[q].descriptions[d]);
            }
            free(out_meta->requests[i].questions[q].descriptions);
        }
        free(out_meta->requests[i].questions);
    }
    free(out_meta->requests);
    out_meta->requests = NULL;
    out_meta->request_count = 0;

    if (r->perm_count > 0) {
        out_meta->requests = (CtRequest *)calloc(r->perm_count, sizeof(CtRequest));
        if (out_meta->requests) {
            out_meta->request_count = r->perm_count;
            for (size_t i = 0; i < r->perm_count; i++) {
                const ClaudePermission *p = &r->perms[i];
                CtRequest *q = &out_meta->requests[i];
                q->id = cl_strdup(p->req_id);
                q->method = cl_strdup("claude");
                q->kind = cl_strdup("command");
                q->title = cl_strdup(p->tool ? p->tool : "");

                yyjson_doc *idoc = p->input_json ? yyjson_read(p->input_json, strlen(p->input_json), 0) : NULL;
                yyjson_val *inp = idoc ? yyjson_doc_get_root(idoc) : NULL;
                if (p->tool && strcmp(p->tool, "Bash") == 0) {
                    cl_set_str(&q->title, "Run Command?");
                    q->body = cl_strdup(cl_jstr(inp, "command"));
                } else if (p->tool && (strcmp(p->tool, "Edit") == 0 ||
                                       strcmp(p->tool, "Write") == 0 ||
                                       strcmp(p->tool, "MultiEdit") == 0)) {
                    cl_set_str(&q->kind, "file");
                    cl_set_str(&q->title, "Apply File Changes?");
                    q->body = ct_compact_json(inp, 2000);
                } else if (p->tool && (strcmp(p->tool, "ExitPlanMode") == 0 ||
                                       strcmp(p->tool, "exit_plan_mode") == 0)) {
                    cl_set_str(&q->kind, "plan");
                    cl_set_str(&q->title, "Review Plan");
                    const char *plan = cl_jstr(inp, "plan");
                    if (!plan[0]) plan = cl_jstr(inp, "planContent");
                    if (!plan[0]) plan = cl_jstr(inp, "content");
                    if (plan[0]) {
                        q->body = cl_strdup(plan);
                    } else if (inp && yyjson_is_obj(inp) && yyjson_obj_size(inp) > 0) {
                        q->body = ct_compact_json(inp, 4000);
                    }
                } else if (p->tool && strcmp(p->tool, "AskUserQuestion") == 0) {
                    cl_set_str(&q->kind, "question");
                    cl_set_str(&q->title, "Claude Has a Question");
                    yyjson_val *qs = inp ? yyjson_obj_get(inp, "questions") : NULL;
                    if (qs && yyjson_is_arr(qs)) {
                        size_t qc = yyjson_arr_size(qs);
                        q->questions = (CtQuestion *)calloc(qc, sizeof(CtQuestion));
                        if (q->questions) {
                            q->question_count = qc;
                            size_t qi, qmax;
                            yyjson_val *qv;
                            yyjson_arr_foreach(qs, qi, qmax, qv) {
                                char qid[32];
                                snprintf(qid, sizeof(qid), "%zu", qi);
                                q->questions[qi].id = cl_strdup(qid);
                                q->questions[qi].header = cl_strdup(cl_jstr(qv, "header"));
                                q->questions[qi].question = cl_strdup(cl_jstr(qv, "question"));
                                q->questions[qi].other = true;
                                q->questions[qi].multi_select =
                                    cl_jbool(qv, "multiSelect") || cl_jbool(qv, "multi_select");
                                yyjson_val *ft_v = yyjson_obj_get(qv, "freeText");
                                if (ft_v && yyjson_is_bool(ft_v)) {
                                    q->questions[qi].free_text = yyjson_is_true(ft_v);
                                } else {
                                    q->questions[qi].free_text = true;
                                }
                                yyjson_val *opts = yyjson_obj_get(qv, "options");
                                if (opts && yyjson_is_arr(opts)) {
                                    size_t oc = yyjson_arr_size(opts);
                                    q->questions[qi].options = (char **)calloc(oc, sizeof(char *));
                                    q->questions[qi].descriptions = (char **)calloc(oc, sizeof(char *));
                                    if (q->questions[qi].options && q->questions[qi].descriptions) {
                                        size_t oi, omax;
                                        yyjson_val *ov;
                                        yyjson_arr_foreach(opts, oi, omax, ov) {
                                            q->questions[qi].options[oi] = cl_strdup(cl_jstr(ov, "label"));
                                            q->questions[qi].descriptions[oi] = cl_strdup(cl_jstr(ov, "description"));
                                        }
                                        q->questions[qi].option_count = oc;
                                        q->questions[qi].desc_count = oc;
                                    }
                                }
                            }
                        }
                    }
                } else {
                    q->body = ct_compact_json(inp, 2000);
                }

                /* Expose dynamic approval options for non-question permission requests */
                if (q->kind && strcmp(q->kind, "plan") == 0) {
                    q->options = (CtRequestOption *)calloc(2u, sizeof(CtRequestOption));
                    if (q->options) {
                        q->options[0].id = cl_strdup("accept");
                        q->options[0].label = cl_strdup("Approve Plan");
                        q->options[0].kind = cl_strdup("allow_once");
                        q->options[1].id = cl_strdup("decline");
                        q->options[1].label = cl_strdup("Decline");
                        q->options[1].kind = cl_strdup("reject_once");
                        q->option_count = 2u;
                    }
                } else if (q->kind && strcmp(q->kind, "question") != 0) {
                    q->options = (CtRequestOption *)calloc(3u, sizeof(CtRequestOption));
                    if (q->options) {
                        q->options[0].id = cl_strdup("accept");
                        q->options[0].label = cl_strdup("Approve");
                        q->options[0].kind = cl_strdup("allow_once");
                        q->options[1].id = cl_strdup("acceptForSession");
                        q->options[1].label = cl_strdup("Always");
                        q->options[1].kind = cl_strdup("allow_always");
                        q->options[2].id = cl_strdup("decline");
                        q->options[2].label = cl_strdup("Decline");
                        q->options[2].kind = cl_strdup("reject_once");
                        q->option_count = 3u;
                    }
                }

                if (idoc) yyjson_doc_free(idoc);
            }
        }
    }

    if (out_turns && out_turn_count) {
        *out_turns = NULL;
        *out_turn_count = 0;
        if (r->view->turn_count > 0) {
            *out_turns = (CtTurn *)calloc(r->view->turn_count, sizeof(CtTurn));
            if (*out_turns) {
                *out_turn_count = r->view->turn_count;
                for (size_t i = 0; i < r->view->turn_count; i++) {
                    ct_turn_copy(&(*out_turns)[i], &r->view->turns[i]);
                }
            }
        }
    }
}

static void cl_run_publish(ClaudeRun *r, bool force) {
    char **msgs = NULL;
    size_t *lens = NULL;
    size_t msg_count = 0;

    pthread_mutex_lock(&r->mu);
    uint64_t now = monotonic_ms();
    if (!force && r->last_flush_ms > 0 && now - r->last_flush_ms < 60u) {
        r->dirty_pending = true;
        pthread_mutex_unlock(&r->mu);
        return;
    }
    r->dirty_pending = false;
    r->last_flush_ms = now;

    CtMeta meta = {0};
    CtTurn *turns = NULL;
    size_t turn_count = 0;
    cl_run_snapshot_locked(r, &meta, &turns, &turn_count);

    msgs = (char **)calloc(turn_count + 1, sizeof(char *));
    lens = (size_t *)calloc(turn_count + 1, sizeof(size_t));

    for (size_t i = 0; i < turn_count; i++) {
        yyjson_mut_doc *tdoc = yyjson_mut_doc_new(NULL);
        if (!tdoc) continue;
        yyjson_mut_val *tval = ct_turn_to_json(tdoc, &turns[i]);
        yyjson_mut_doc_set_root(tdoc, tval);
        size_t tlen = 0;
        char *tjson = yyjson_mut_to_str(tdoc, &tlen);
        yyjson_mut_doc_free(tdoc);
        if (!tjson) continue;

        bool changed = true;
        ClaudePublishedTurn *slot = NULL;
        for (size_t j = 0; j < r->published_count; j++) {
            if (strcmp(r->published[j].key, turns[i].key) == 0) {
                slot = &r->published[j];
                if (strcmp(slot->json, tjson) == 0) changed = false;
                break;
            }
        }
        if (changed) {
            if (slot) {
                free(slot->json);
                slot->json = tjson;
            } else {
                if (r->published_count >= r->published_cap) {
                    size_t ncap = r->published_cap ? r->published_cap * 2 : 16;
                    ClaudePublishedTurn *np = (ClaudePublishedTurn *)realloc(
                        r->published, ncap * sizeof(ClaudePublishedTurn));
                    if (np) {
                        r->published = np;
                        r->published_cap = ncap;
                    }
                }
                if (r->published_count < r->published_cap) {
                    r->published[r->published_count].key = cl_strdup(turns[i].key);
                    r->published[r->published_count].json = tjson;
                    r->published_count++;
                } else {
                    free(tjson);
                }
            }
            yyjson_mut_doc *wdoc = yyjson_mut_doc_new(NULL);
            if (wdoc) {
                yyjson_mut_val *wr = yyjson_mut_obj(wdoc);
                yyjson_mut_doc_set_root(wdoc, wr);
                yyjson_mut_obj_add_str(wdoc, wr, "t", "turn");
                yyjson_mut_obj_add_str(wdoc, wr, "provider", "claude");
                yyjson_mut_obj_add_strcpy(wdoc, wr, "id", r->id);
                yyjson_mut_obj_add_val(wdoc, wr, "turn", ct_turn_to_json(wdoc, &turns[i]));
                size_t wlen = 0;
                char *wstr = yyjson_mut_to_str(wdoc, &wlen);
                yyjson_mut_doc_free(wdoc);
                if (wstr && msgs && lens) {
                    msgs[msg_count] = wstr;
                    lens[msg_count] = wlen;
                    msg_count++;
                } else {
                    free(wstr);
                }
            }
        } else {
            free(tjson);
        }
    }

    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (mdoc) {
        yyjson_mut_val *mval = ct_meta_to_json(mdoc, &meta);
        yyjson_mut_doc_set_root(mdoc, mval);
        size_t mlen = 0;
        char *mjson = yyjson_mut_to_str(mdoc, &mlen);
        yyjson_mut_doc_free(mdoc);
        if (mjson) {
            if (!r->last_meta_json || strcmp(r->last_meta_json, mjson) != 0) {
                free(r->last_meta_json);
                r->last_meta_json = mjson;
                yyjson_mut_doc *wdoc = yyjson_mut_doc_new(NULL);
                if (wdoc) {
                    yyjson_mut_val *wr = yyjson_mut_obj(wdoc);
                    yyjson_mut_doc_set_root(wdoc, wr);
                    yyjson_mut_obj_add_str(wdoc, wr, "t", "meta");
                    yyjson_mut_obj_add_str(wdoc, wr, "provider", "claude");
                    yyjson_mut_obj_add_strcpy(wdoc, wr, "id", r->id);
                    yyjson_mut_obj_add_val(wdoc, wr, "meta", ct_meta_to_json(wdoc, &meta));
                    size_t wlen = 0;
                    char *wstr = yyjson_mut_to_str(wdoc, &wlen);
                    yyjson_mut_doc_free(wdoc);
                    if (wstr && msgs && lens) {
                        msgs[msg_count] = wstr;
                        lens[msg_count] = wlen;
                        msg_count++;
                    } else {
                        free(wstr);
                    }
                }
            } else {
                free(mjson);
            }
        }
    }
    pthread_mutex_unlock(&r->mu);

    ct_meta_free(&meta);
    for (size_t i = 0; i < turn_count; i++) ct_turn_free(&turns[i]);
    free(turns);

    for (size_t i = 0; i < msg_count; i++) {
        hub_broadcast_thread(r->cm->hub, "claude", r->id, msgs[i], lens[i]);
        free(msgs[i]);
    }
    free(msgs);
    free(lens);
}

static bool cl_run_control(ClaudeRun *r, yyjson_mut_doc *req_doc, int timeout_sec,
                           char *err_buf, size_t err_cap) {
    char req_id[37];
    random_uuid(req_id);

    pthread_mutex_lock(&r->mu);
    if (!r->alive) {
        pthread_mutex_unlock(&r->mu);
        snprintf(err_buf, err_cap, "Claude Process Has Stopped");
        return false;
    }
    if (r->control_count >= r->control_cap) {
        size_t ncap = r->control_cap ? r->control_cap * 2 : 8;
        ClaudeControlWaiter *nc = (ClaudeControlWaiter *)realloc(
            r->controls, ncap * sizeof(ClaudeControlWaiter));
        if (!nc) {
            pthread_mutex_unlock(&r->mu);
            snprintf(err_buf, err_cap, "Out Of Memory");
            return false;
        }
        r->controls = nc;
        r->control_cap = ncap;
    }
    size_t idx = r->control_count++;
    r->controls[idx].req_id = cl_strdup(req_id);
    r->controls[idx].done = false;
    r->controls[idx].response_json = NULL;
    pthread_mutex_unlock(&r->mu);

    yyjson_mut_doc *env = yyjson_mut_doc_new(NULL);
    if (!env) return false;
    yyjson_mut_val *er = yyjson_mut_obj(env);
    yyjson_mut_doc_set_root(env, er);
    yyjson_mut_obj_add_str(env, er, "type", "control_request");
    yyjson_mut_obj_add_strcpy(env, er, "request_id", req_id);
    yyjson_mut_val *req_copy = yyjson_mut_val_mut_copy(env, yyjson_mut_doc_get_root(req_doc));
    yyjson_mut_obj_add_val(env, er, "request", req_copy);
    bool wrote = cl_run_write_json(r, env);
    yyjson_mut_doc_free(env);

    if (!wrote) {
        pthread_mutex_lock(&r->mu);
        for (size_t i = 0; i < r->control_count; i++) {
            if (strcmp(r->controls[i].req_id, req_id) == 0) {
                free(r->controls[i].req_id);
                free(r->controls[i].response_json);
                r->controls[i] = r->controls[--r->control_count];
                break;
            }
        }
        pthread_mutex_unlock(&r->mu);
        snprintf(err_buf, err_cap, "Claude Process Has Stopped");
        return false;
    }

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_sec;

    bool ok = false;
    char *resp_json = NULL;
    pthread_mutex_lock(&r->mu);
    for (;;) {
        size_t pos = r->control_count;
        for (size_t i = 0; i < r->control_count; i++) {
            if (strcmp(r->controls[i].req_id, req_id) == 0) {
                pos = i;
                break;
            }
        }
        if (pos == r->control_count) break;
        if (r->controls[pos].done) {
            resp_json = r->controls[pos].response_json;
            r->controls[pos].response_json = NULL;
            free(r->controls[pos].req_id);
            r->controls[pos] = r->controls[--r->control_count];
            ok = true;
            break;
        }
        if (r->done) {
            free(r->controls[pos].req_id);
            free(r->controls[pos].response_json);
            r->controls[pos] = r->controls[--r->control_count];
            snprintf(err_buf, err_cap, "Claude Process Has Stopped");
            break;
        }
        if (pthread_cond_timedwait(&r->cv, &r->mu, &ts) == ETIMEDOUT) {
            for (size_t i = 0; i < r->control_count; i++) {
                if (strcmp(r->controls[i].req_id, req_id) == 0) {
                    free(r->controls[i].req_id);
                    free(r->controls[i].response_json);
                    r->controls[i] = r->controls[--r->control_count];
                    break;
                }
            }
            snprintf(err_buf, err_cap, "Claude Control Request Timed Out");
            break;
        }
    }
    pthread_mutex_unlock(&r->mu);

    if (ok && resp_json) {
        yyjson_doc *rdoc = yyjson_read(resp_json, strlen(resp_json), 0);
        if (rdoc) {
            yyjson_val *rr = yyjson_doc_get_root(rdoc);
            if (strcmp(cl_jstr(rr, "subtype"), "error") == 0) {
                snprintf(err_buf, err_cap, "%s", cl_jstr(rr, "error"));
                ok = false;
            }
            yyjson_doc_free(rdoc);
        }
        free(resp_json);
    }
    return ok;
}

/* Caller holds r->send_mu */
static bool cl_run_dispatch_next(ClaudeRun *r, char *err_buf, size_t err_cap) {
    pthread_mutex_lock(&r->mu);
    if (r->running || r->queue_len == 0 || !r->alive) {
        pthread_mutex_unlock(&r->mu);
        return true;
    }
    ClaudeQueuedMsg next = r->queue[0];
    if (r->queue_len > 1) {
        memmove(&r->queue[0], &r->queue[1], (r->queue_len - 1) * sizeof(ClaudeQueuedMsg));
    }
    r->queue_len--;
    r->running = true;
    r->interrupted = false;
    r->idle_since_ms = 0;

    if (r->view->turn_count >= 1000) {
        ct_trim_turns(r->view, 999);
    }
    int64_t now_ms = unix_time_ms();
    CtTurn *cur = ct_ensure_turn(r->view, next.id, now_ms);
    if (cur) cl_set_str(&cur->status, "inProgress");
    r->view->meta.turn_at = now_ms;
    r->streamed = false;

    CtItem uitem = {0};
    uitem.id = cl_strdup(next.id);
    uitem.k = cl_strdup("user");
    uitem.text = cl_strdup(next.text ? next.text : "");
    if (next.image_count > 0) {
        uitem.images = (char **)calloc(next.image_count, sizeof(char *));
        if (uitem.images) {
            uitem.image_count = next.image_count;
            for (size_t i = 0; i < next.image_count; i++) {
                uitem.images[i] = cl_strdup(next.images[i]);
            }
        }
    }
    ct_upsert_item(r->view, &uitem);
    ct_item_free(&uitem);

    if (!r->view->meta.title || !r->view->meta.title[0]) {
        free(r->view->meta.title);
        r->view->meta.title = ct_clip_plain(next.text ? next.text : "", 120);
    }
    pthread_mutex_unlock(&r->mu);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    bool wrote = false;
    if (doc) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "type", "user");
        yyjson_mut_obj_add_strcpy(doc, root, "uuid", next.id);
        yyjson_mut_obj_add_strcpy(doc, root, "session_id", r->id);
        yyjson_mut_val *msg = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, msg, "role", "user");
        yyjson_doc *cdoc = next.content_json ? yyjson_read(next.content_json, strlen(next.content_json), 0) : NULL;
        if (cdoc) {
            yyjson_mut_obj_add_val(doc, msg, "content", yyjson_val_mut_copy(doc, yyjson_doc_get_root(cdoc)));
            yyjson_doc_free(cdoc);
        } else {
            yyjson_mut_obj_add_val(doc, msg, "content", yyjson_mut_arr(doc));
        }
        yyjson_mut_obj_add_val(doc, root, "message", msg);
        yyjson_mut_obj_add_null(doc, root, "parent_tool_use_id");
        wrote = cl_run_write_json(r, doc);
        yyjson_mut_doc_free(doc);
    }

    if (!wrote) {
        pthread_mutex_lock(&r->mu);
        r->running = false;
        if (r->queue_len == 0 && r->perm_count == 0) {
            r->idle_since_ms = monotonic_ms();
        }
        CtTurn *t = ct_current_turn(r->view);
        if (t) {
            cl_set_str(&t->status, "failed");
            cl_set_str(&t->error, "Could Not Send To Claude");
        }
        pthread_mutex_unlock(&r->mu);
        if (err_buf) snprintf(err_buf, err_cap, "Could Not Send To Claude");
    }

    cl_run_publish(r, true);
    if (wrote) {
        char *title = ct_clip_plain(next.text ? next.text : "", 120);
        cl_broadcast_event(r->cm, r->id, "started", title ? title : "", "", r->cwd);
        free(title);
    }

    free(next.text);
    for (size_t i = 0; i < next.image_count; i++) free(next.images[i]);
    free(next.images);
    free(next.content_json);
    return wrote;
}

static void cl_run_consume_line(ClaudeRun *r, const char *line, size_t len) {
    yyjson_doc *doc = yyjson_read(line, len, 0);
    if (!doc) return;
    yyjson_val *m = yyjson_doc_get_root(doc);
    if (!m || !yyjson_is_obj(m)) {
        yyjson_doc_free(doc);
        return;
    }

    const char *rtype = cl_jstr(m, "type");
    bool is_result = (strcmp(rtype, "result") == 0);
    if (is_result) {
        pthread_mutex_lock(&r->send_mu);
    }

    if (strcmp(rtype, "control_response") == 0) {
        yyjson_val *resp = yyjson_obj_get(m, "response");
        const char *rid = cl_jstr(resp, "request_id");
        size_t rlen = 0;
        char *rjson = resp ? yyjson_val_write(resp, 0, &rlen) : NULL;

        pthread_mutex_lock(&r->mu);
        for (size_t i = 0; i < r->control_count; i++) {
            if (strcmp(r->controls[i].req_id, rid) == 0) {
                r->controls[i].response_json = rjson;
                rjson = NULL;
                r->controls[i].done = true;
                pthread_cond_broadcast(&r->cv);
                break;
            }
        }
        pthread_mutex_unlock(&r->mu);
        free(rjson);

        yyjson_val *payload = resp ? yyjson_obj_get(resp, "response") : NULL;
        yyjson_val *models = payload ? yyjson_obj_get(payload, "models") : NULL;
        if (models && yyjson_is_arr(models) && yyjson_arr_size(models) > 0) {
            cl_set_models_from_val(r->cm, models);
        }
        yyjson_val *cmds = payload ? yyjson_obj_get(payload, "commands") : NULL;
        if (cmds && yyjson_is_arr(cmds) && yyjson_arr_size(cmds) > 0) {
            pthread_mutex_lock(&r->mu);
            ct_meta_merge_commands(&r->view->meta, cmds);
            pthread_mutex_unlock(&r->mu);
            cl_run_publish(r, true);
        }
        yyjson_doc_free(doc);
        return;
    }

    if (strcmp(rtype, "control_request") == 0) {
        yyjson_val *req = yyjson_obj_get(m, "request");
        const char *rid = cl_jstr(m, "request_id");
        if (strcmp(cl_jstr(req, "subtype"), "can_use_tool") == 0) {
            yyjson_val *inp = yyjson_obj_get(req, "input");
            yyjson_val *sug = yyjson_obj_get(req, "permission_suggestions");
            char *ijson = inp ? yyjson_val_write(inp, 0, NULL) : cl_strdup("{}");
            char *sjson = sug ? yyjson_val_write(sug, 0, NULL) : NULL;
            char *attn_title = NULL;
            pthread_mutex_lock(&r->mu);
            if (r->perm_count >= r->perm_cap) {
                size_t ncap = r->perm_cap ? r->perm_cap * 2 : 4;
                ClaudePermission *np = (ClaudePermission *)realloc(
                    r->perms, ncap * sizeof(ClaudePermission));
                if (np) {
                    r->perms = np;
                    r->perm_cap = ncap;
                }
            }
            if (r->perm_count < r->perm_cap) {
                ClaudePermission *p = &r->perms[r->perm_count++];
                p->req_id = cl_strdup(rid);
                p->tool = cl_strdup(cl_jstr(req, "tool_name"));
                p->input_json = ijson;
                p->suggestions_json = sjson;
                p->at_ms = unix_time_ms();
                r->idle_since_ms = 0;
                ijson = NULL;
                sjson = NULL;
            }
            if (r->view && r->view->meta.title && r->view->meta.title[0]) {
                attn_title = cl_strdup(r->view->meta.title);
            }
            pthread_mutex_unlock(&r->mu);
            free(ijson);
            free(sjson);
            cl_run_publish(r, true);
            cl_broadcast_event(r->cm, r->id, "attention",
                               (attn_title && attn_title[0]) ? attn_title : r->id,
                               "Approval Required", r->cwd);
            free(attn_title);
        } else {
            yyjson_mut_doc *edoc = yyjson_mut_doc_new(NULL);
            if (edoc) {
                yyjson_mut_val *er = yyjson_mut_obj(edoc);
                yyjson_mut_doc_set_root(edoc, er);
                yyjson_mut_obj_add_str(edoc, er, "type", "control_response");
                yyjson_mut_val *rs = yyjson_mut_obj(edoc);
                yyjson_mut_obj_add_str(edoc, rs, "subtype", "error");
                yyjson_mut_obj_add_strcpy(edoc, rs, "request_id", rid);
                yyjson_mut_obj_add_str(edoc, rs, "error", "Unsupported Relay Control Request");
                yyjson_mut_obj_add_val(edoc, er, "response", rs);
                (void)cl_run_write_json(r, edoc);
                yyjson_mut_doc_free(edoc);
            }
        }
        yyjson_doc_free(doc);
        return;
    }

    if (strcmp(rtype, "control_cancel_request") == 0) {
        const char *rid = cl_jstr(m, "request_id");
        pthread_mutex_lock(&r->mu);
        for (size_t i = 0; i < r->perm_count; i++) {
            if (strcmp(r->perms[i].req_id, rid) == 0) {
                free(r->perms[i].req_id);
                free(r->perms[i].tool);
                free(r->perms[i].input_json);
                free(r->perms[i].suggestions_json);
                if (i + 1 < r->perm_count) {
                    memmove(&r->perms[i], &r->perms[i + 1],
                            (r->perm_count - i - 1) * sizeof(ClaudePermission));
                }
                r->perm_count--;
                break;
            }
        }
        pthread_mutex_unlock(&r->mu);
        cl_run_publish(r, true);
        yyjson_doc_free(doc);
        return;
    }

    char *ev_kind = NULL;
    char *ev_title = NULL;
    char *ev_text = NULL;
    bool force_pub = is_result;

    pthread_mutex_lock(&r->mu);
    if (strcmp(rtype, "system") == 0) {
        if (strcmp(cl_jstr(m, "subtype"), "init") == 0) {
            const char *mod = cl_jstr(m, "model");
            if (mod[0]) cl_set_str(&r->view->meta.model, mod);
            const char *pm = cl_jstr(m, "permissionMode");
            if (pm[0]) cl_set_str(&r->options.permission, pm);
            yyjson_val *sc = yyjson_obj_get(m, "slash_commands");
            if (sc) ct_meta_merge_commands(&r->view->meta, sc);
            yyjson_val *cmds = yyjson_obj_get(m, "commands");
            if (cmds) ct_meta_merge_commands(&r->view->meta, cmds);
            force_pub = true;
        }
    } else if (strcmp(rtype, "stream_event") == 0) {
        yyjson_val *ev = yyjson_obj_get(m, "event");
        const char *et = cl_jstr(ev, "type");
        int64_t bidx64 = 0;
        (void)cl_jnum(ev, "index", &bidx64);
        int bidx = (int)bidx64;
        if (strcmp(et, "message_start") == 0) {
            yyjson_val *em = yyjson_obj_get(ev, "message");
            cl_set_str(&r->reply_id, cl_jstr(em, "id"));
            const char *mod = cl_jstr(em, "model");
            if (mod[0]) cl_set_str(&r->view->meta.model, mod);
            for (size_t i = 0; i < r->block_count; i++) {
                free(r->blocks[i].item_id);
                free(r->blocks[i].item_kind);
                strbuf_free(&r->blocks[i].arg_buf);
                free(r->blocks[i].def_json);
            }
            r->block_count = 0;
        } else if (strcmp(et, "content_block_start") == 0) {
            char bid[256];
            snprintf(bid, sizeof(bid), "%s:%d", r->reply_id ? r->reply_id : "", bidx);
            yyjson_val *blk = yyjson_obj_get(ev, "content_block");
            CtItem it;
            ct_block_to_item(blk, bid, r->cm->home_dir, &it);
            if (it.k && it.k[0]) {
                ct_upsert_item(r->view, &it);
                if (strcmp(it.k, "file") == 0) {
                    CtTurn *cur_t = ct_current_turn(r->view);
                    if (cur_t) cur_t->has_diff = true;
                }
                if (r->block_count >= r->block_cap) {
                    size_t ncap = r->block_cap ? r->block_cap * 2 : 8;
                    ClaudeStreamBlock *nb = (ClaudeStreamBlock *)realloc(
                        r->blocks, ncap * sizeof(ClaudeStreamBlock));
                    if (nb) {
                        r->blocks = nb;
                        r->block_cap = ncap;
                    }
                }
                if (r->block_count < r->block_cap) {
                    ClaudeStreamBlock *sb = &r->blocks[r->block_count++];
                    sb->block_idx = bidx;
                    sb->item_id = cl_strdup(it.id);
                    sb->item_kind = cl_strdup(it.k);
                    strbuf_init(&sb->arg_buf);
                    sb->def_json = blk ? yyjson_val_write(blk, 0, NULL) : NULL;
                    sb->finalized = false;
                }
            }
            ct_item_free(&it);
            r->streamed = true;
        } else if (strcmp(et, "content_block_delta") == 0) {
            ClaudeStreamBlock *sb = NULL;
            for (size_t i = 0; i < r->block_count; i++) {
                if (r->blocks[i].block_idx == bidx) {
                    sb = &r->blocks[i];
                    break;
                }
            }
            if (sb) {
                yyjson_val *delta = yyjson_obj_get(ev, "delta");
                const char *dt = cl_jstr(delta, "type");
                if (strcmp(dt, "input_json_delta") == 0) {
                    const char *pj = cl_jstr(delta, "partial_json");
                    strbuf_append_str(&sb->arg_buf, pj);
                    if (sb->arg_buf.data && sb->def_json) {
                        yyjson_doc *inp_doc = yyjson_read(sb->arg_buf.data, sb->arg_buf.len, 0);
                        if (inp_doc && yyjson_is_obj(yyjson_doc_get_root(inp_doc))) {
                            yyjson_doc *bdoc = yyjson_read(sb->def_json, strlen(sb->def_json), 0);
                            if (bdoc) {
                                yyjson_mut_doc *mdoc = yyjson_doc_mut_copy(bdoc, NULL);
                                if (mdoc) {
                                    yyjson_mut_val *mr = yyjson_mut_doc_get_root(mdoc);
                                    yyjson_mut_obj_put(
                                        mr, yyjson_mut_str(mdoc, "input"),
                                        yyjson_val_mut_copy(mdoc, yyjson_doc_get_root(inp_doc)));
                                    size_t mlen = 0;
                                    char *mstr = yyjson_mut_to_str(mdoc, &mlen);
                                    yyjson_mut_doc_free(mdoc);
                                    if (mstr) {
                                        yyjson_doc *final_doc = yyjson_read(mstr, mlen, 0);
                                        free(mstr);
                                        if (final_doc) {
                                            CtItem it;
                                            ct_block_to_item(yyjson_doc_get_root(final_doc),
                                                                sb->item_id, r->cm->home_dir, &it);
                                            if (it.k && it.k[0]) {
                                                ct_upsert_item(r->view, &it);
                                                if (strcmp(it.k, "file") == 0) {
                                                    CtTurn *cur_t = ct_current_turn(r->view);
                                                    if (cur_t) cur_t->has_diff = true;
                                                }
                                            }
                                            ct_item_free(&it);
                                            yyjson_doc_free(final_doc);
                                        }
                                    }
                                }
                                yyjson_doc_free(bdoc);
                            }
                        }
                        if (inp_doc) yyjson_doc_free(inp_doc);
                    }
                } else if (strcmp(dt, "text_delta") == 0 || strcmp(dt, "thinking_delta") == 0) {
                    const char *add = (strcmp(dt, "text_delta") == 0)
                                          ? cl_jstr(delta, "text")
                                          : cl_jstr(delta, "thinking");
                    CtTurn *cur = ct_current_turn(r->view);
                    if (cur && add[0]) {
                        for (size_t i = 0; i < cur->item_count; i++) {
                            if (cur->items[i].id && strcmp(cur->items[i].id, sb->item_id) == 0) {
                                size_t olen = cur->items[i].text ? strlen(cur->items[i].text) : 0;
                                size_t alen = strlen(add);
                                char *nt = (char *)realloc(cur->items[i].text, olen + alen + 1);
                                if (nt) {
                                    memcpy(nt + olen, add, alen + 1);
                                    cur->items[i].text = nt;
                                }
                                break;
                            }
                        }
                    }
                }
            }
        }
    } else if (strcmp(rtype, "assistant") == 0) {
        /*
         * Claude CLI stream-json emits one "assistant" record per content block
         * without apiBlockIndex. Match single-block records against the active
         * streamed blocks for r->reply_id so block 1 (text) updates msg:1 in place
         * instead of overwriting msg:0 (thinking) and duplicating the text.
         */
        bool handled_streamed = false;
        yyjson_val *amsg = yyjson_obj_get(m, "message");
        const char *amid = cl_jstr(amsg, "id");
        int64_t a_api_idx = 0;
        bool a_has_api_idx = cl_jnum(m, "apiBlockIndex", &a_api_idx);
        yyjson_val *acontent = (amsg && yyjson_is_obj(amsg)) ? yyjson_obj_get(amsg, "content") : NULL;
        if (!a_has_api_idx && amid[0] && r->reply_id && strcmp(amid, r->reply_id) == 0 &&
            r->block_count > 0 && acontent && yyjson_is_arr(acontent) && yyjson_arr_size(acontent) == 1) {
            const char *amod = cl_jstr(amsg, "model");
            if (amod[0]) cl_set_str(&r->view->meta.model, amod);
            yyjson_val *ausg = yyjson_obj_get(amsg, "usage");
            if (ausg && yyjson_is_obj(ausg)) {
                int64_t inp = 0, rd = 0, cr = 0;
                (void)cl_jnum(ausg, "input_tokens", &inp);
                (void)cl_jnum(ausg, "cache_read_input_tokens", &rd);
                (void)cl_jnum(ausg, "cache_creation_input_tokens", &cr);
                if (inp + rd + cr > 0) r->view->meta.ctx_used = inp + rd + cr;
            }
            yyjson_val *blk = yyjson_arr_get(acontent, 0);
            CtItem it;
            ct_block_to_item(blk, "", r->cm->home_dir, &it);
            if (it.k && it.k[0]) {
                ClaudeStreamBlock *match = NULL;
                if (it.id && it.id[0]) {
                    for (size_t i = 0; i < r->block_count; i++) {
                        if (r->blocks[i].item_id && strcmp(r->blocks[i].item_id, it.id) == 0) {
                            match = &r->blocks[i];
                            break;
                        }
                    }
                } else {
                    for (size_t i = 0; i < r->block_count; i++) {
                        if (!r->blocks[i].finalized && r->blocks[i].item_kind &&
                            strcmp(r->blocks[i].item_kind, it.k) == 0) {
                            match = &r->blocks[i];
                            break;
                        }
                    }
                    if (!match) {
                        for (size_t i = r->block_count; i > 0; i--) {
                            if (r->blocks[i - 1].item_kind &&
                                strcmp(r->blocks[i - 1].item_kind, it.k) == 0) {
                                match = &r->blocks[i - 1];
                                break;
                            }
                        }
                    }
                }
                if (match && match->item_id && match->item_id[0]) {
                    cl_set_str(&it.id, match->item_id);
                    match->finalized = true;
                    ct_upsert_item(r->view, &it);
                    if (strcmp(it.k, "file") == 0) {
                        CtTurn *cur_t = ct_current_turn(r->view);
                        if (cur_t) {
                            cur_t->has_diff = true;
                            ct_diff_append(r->view, cur_t->key, it.body ? it.body : "");
                        }
                    }
                    handled_streamed = true;
                }
            }
            ct_item_free(&it);
        }
        if (!handled_streamed) {
            ct_apply_record(r->view, m, r->cm->home_dir);
        }
    } else if (strcmp(rtype, "user") == 0) {
        yyjson_val *msg = yyjson_obj_get(m, "message");
        yyjson_val *content = msg ? yyjson_obj_get(msg, "content") : NULL;
        bool has_tr = false;
        if (content && yyjson_is_arr(content)) {
            size_t bi, bmax;
            yyjson_val *b;
            yyjson_arr_foreach(content, bi, bmax, b) {
                if (strcmp(cl_jstr(b, "type"), "tool_result") == 0) {
                    has_tr = true;
                    break;
                }
            }
        }
        if (has_tr) {
            ct_apply_record(r->view, m, r->cm->home_dir);
            force_pub = true;
        }
    } else if (is_result) {
        r->running = false;
        for (size_t i = 0; i < r->perm_count; i++) {
            free(r->perms[i].req_id);
            free(r->perms[i].tool);
            free(r->perms[i].input_json);
            free(r->perms[i].suggestions_json);
        }
        r->perm_count = 0;
        if (r->queue_len == 0) {
            r->idle_since_ms = monotonic_ms();
        }

        CtTurn *t = ct_current_turn(r->view);
        if (t) {
            cl_set_str(&t->status, "completed");
            int64_t dur = 0;
            if (cl_jnum(m, "duration_ms", &dur)) t->duration_ms = dur;
            if (cl_jbool(m, "is_error")) {
                cl_set_str(&t->status, "failed");
                free(t->error);
                t->error = ct_clip_plain(cl_jstr(m, "result"), 200);
            }
            if (r->interrupted) {
                cl_set_str(&t->status, "interrupted");
                cl_set_str(&t->error, "");
            }
        }
        const char *res_txt = cl_jstr(m, "result");
        if (!r->streamed && !r->interrupted && res_txt[0]) {
            char uid[37];
            random_uuid(uid);
            CtItem it = {0};
            it.id = cl_strdup(uid);
            it.k = cl_strdup("assistant");
            it.text = cl_strdup(res_txt);
            ct_upsert_item(r->view, &it);
            ct_item_free(&it);
        }
        yyjson_val *mu = yyjson_obj_get(m, "modelUsage");
        if (mu && yyjson_is_obj(mu)) {
            size_t ui, umax;
            yyjson_val *k, *uv;
            yyjson_obj_foreach(mu, ui, umax, k, uv) {
                (void)k;
                int64_t cw = 0;
                if (cl_jnum(uv, "contextWindow", &cw)) r->view->meta.ctx_max = cw;
            }
        }
        bool bad = cl_jbool(m, "is_error");
        if (bad && !r->interrupted) {
            ev_kind = cl_strdup("failed");
        } else if (!r->interrupted && r->queue_len == 0u) {
            ev_kind = cl_strdup("completed");
        }
        if (ev_kind) {
            ev_title = cl_strdup(r->view->meta.title ? r->view->meta.title : "");
            ev_text = ct_clip_plain(res_txt, 160);
        }
    }
    pthread_mutex_unlock(&r->mu);

    cl_run_publish(r, force_pub);
    if (ev_kind) {
        cl_broadcast_event(r->cm, r->id, ev_kind, ev_title ? ev_title : "", ev_text ? ev_text : "", r->cwd);
        free(ev_kind);
        free(ev_title);
        free(ev_text);
    }

    if (is_result) {
        (void)cl_run_dispatch_next(r, NULL, 0);
        pthread_mutex_unlock(&r->send_mu);
        atomic_store(&r->cm->list_dirty, true);
        cl_update_running_activity(r->cm);
    }
    yyjson_doc_free(doc);
}

static void *cl_run_init_thread(void *arg) {
    ClaudeRun *r = (ClaudeRun *)arg;
    yyjson_mut_doc *idoc = yyjson_mut_doc_new(NULL);
    bool ok = false;
    char err_buf[256] = {0};
    if (idoc) {
        yyjson_mut_val *ir = yyjson_mut_obj(idoc);
        yyjson_mut_doc_set_root(idoc, ir);
        yyjson_mut_obj_add_str(idoc, ir, "subtype", "initialize");
        ok = cl_run_control(r, idoc, 60, err_buf, sizeof(err_buf));
        yyjson_mut_doc_free(idoc);
    }
    pthread_mutex_lock(&r->mu);
    if (!ok) r->alive = false;
    r->ready = true;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
    if (!ok) cl_run_kill(r);

    ClaudeManager *cm = r->cm;
    cl_run_unref(r);
    pthread_mutex_lock(&cm->mu);
    cm->active_workers--;
    pthread_cond_broadcast(&cm->cv);
    pthread_mutex_unlock(&cm->mu);
    return NULL;
}

static void *cl_run_read_thread(void *arg) {
    ClaudeRun *r = (ClaudeRun *)arg;
    ClaudeManager *cm = r->cm;

    char *rbuf = (char *)malloc(65536);
    StrBuf lbuf;
    strbuf_init(&lbuf);
    bool oversized = false;

    while (rbuf && r->stdout_fd >= 0) {
        int poll_ms = 200;
        bool flush_now = false;
        pthread_mutex_lock(&r->mu);
        if (r->dirty_pending) {
            uint64_t now_m = monotonic_ms();
            if (r->last_flush_ms == 0 || now_m - r->last_flush_ms >= 60u) {
                flush_now = true;
            } else {
                uint64_t rem = 60u - (now_m - r->last_flush_ms);
                poll_ms = (int)(rem > 0 ? rem : 1u);
            }
        }
        pthread_mutex_unlock(&r->mu);
        if (flush_now) {
            cl_run_publish(r, true);
        }

        struct pollfd pfd = {r->stdout_fd, POLLIN, 0};
        int pr = poll(&pfd, 1, poll_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            bool do_flush = false;
            pthread_mutex_lock(&r->mu);
            if (r->dirty_pending && (r->last_flush_ms == 0 || monotonic_ms() - r->last_flush_ms >= 60u)) {
                do_flush = true;
            }
            pthread_mutex_unlock(&r->mu);
            if (do_flush) {
                cl_run_publish(r, true);
            }
            pthread_mutex_lock(&cm->mu);
            bool stop = cm->stopping;
            pthread_mutex_unlock(&cm->mu);
            if (stop) {
                cl_run_kill(r);
                break;
            }
            continue;
        }
        ssize_t n = read(r->stdout_fd, rbuf, 65536);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        if (n == 0) break;
        size_t pos = 0;
        while (pos < (size_t)n) {
            const char *nl = (const char *)memchr(rbuf + pos, '\n', (size_t)n - pos);
            size_t seg = nl ? (size_t)(nl - (rbuf + pos)) : ((size_t)n - pos);
            if (!oversized) {
                if (lbuf.len + seg > CLAUDE_MAX_LINE) {
                    oversized = true;
                    lbuf.len = 0;
                } else {
                    strbuf_append(&lbuf, rbuf + pos, seg);
                }
            }
            if (nl) {
                if (!oversized && lbuf.len > 0) {
                    cl_run_consume_line(r, lbuf.data, lbuf.len);
                }
                lbuf.len = 0;
                oversized = false;
                pos += seg + 1;
            } else {
                pos = (size_t)n;
            }
        }
    }

    strbuf_free(&lbuf);
    free(rbuf);
    if (r->stdout_fd >= 0) {
        close(r->stdout_fd);
        r->stdout_fd = -1;
    }
    pthread_mutex_lock(&r->mu);
    pid_t pid = r->pid;
    pthread_mutex_unlock(&r->mu);
    if (pid > 0) {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        pthread_mutex_lock(&r->mu);
        r->pid = 0;
        pthread_mutex_unlock(&r->mu);
    }

    pthread_mutex_lock(&r->mu);
    bool was_running = r->running;
    r->alive = false;
    r->running = false;
    r->done = true;
    for (size_t i = 0; i < r->perm_count; i++) {
        free(r->perms[i].req_id);
        free(r->perms[i].tool);
        free(r->perms[i].input_json);
        free(r->perms[i].suggestions_json);
    }
    r->perm_count = 0;
    if (was_running) {
        CtTurn *t = ct_current_turn(r->view);
        if (t) {
            cl_set_str(&t->status, "failed");
            cl_set_str(&t->error, "Claude Process Stopped");
        }
    }
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);

    cl_run_publish(r, true);

    pthread_mutex_lock(&cm->mu);
    for (size_t i = 0; i < cm->run_count; i++) {
        if (cm->runs[i] == r) {
            cm->runs[i] = cm->runs[--cm->run_count];
            r->refcount--; /* drop table ownership ref */
            break;
        }
    }
    r->refcount--; /* drop reader thread ref */
    bool do_free = (r->refcount <= 0);
    pthread_mutex_unlock(&cm->mu);

    if (do_free) cl_run_free(r);
    atomic_store(&cm->list_dirty, true);
    if (was_running) {
        cl_update_running_activity(cm);
    }

    pthread_mutex_lock(&cm->mu);
    cm->active_workers--;
    pthread_cond_broadcast(&cm->cv);
    pthread_mutex_unlock(&cm->mu);
    return NULL;
}

static ClaudeRun *cl_start_run(ClaudeManager *cm, const char *id, const char *cwd,
                               const ClaudePref *pref_in, bool resume,
                               char *err_buf, size_t err_cap) {
    if (!cm->bin[0]) {
        snprintf(err_buf, err_cap, "Install Claude Code On This Mac");
        return NULL;
    }
    if (!cl_valid_perm(pref_in->permission)) {
        snprintf(err_buf, err_cap, "Unknown Claude Permission Mode");
        return NULL;
    }
    if (!cl_valid_effort(pref_in->effort)) {
        snprintf(err_buf, err_cap, "Unknown Claude Effort");
        return NULL;
    }
    struct stat st;
    if (!cwd || !cwd[0] || stat(cwd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err_buf, err_cap, "Project Folder Is Unavailable");
        return NULL;
    }

    pthread_mutex_lock(&cm->mu);
    ClaudeRun *existing = cl_find_run_locked(cm, id);
    if (existing) {
        existing->refcount++;
        pthread_mutex_unlock(&cm->mu);
        return existing;
    }
    char entry_path[PATH_MAX] = {0};
    if (resume) {
        for (size_t i = 0; i < cm->entry_count; i++) {
            if (strcmp(cm->entries[i].id, id) == 0 && cm->entries[i].path) {
                snprintf(entry_path, sizeof(entry_path), "%s", cm->entries[i].path);
                break;
            }
        }
    }
    pthread_mutex_unlock(&cm->mu);

    CtTranscript *view = NULL;
    if (resume && entry_path[0]) {
        view = ct_read_file(entry_path, 15, 2 * 1024 * 1024, false, cm->home_dir);
    }
    if (!view) view = ct_new();
    cl_set_str(&view->meta.cwd, cwd);
    if (pref_in->model && pref_in->model[0]) cl_set_str(&view->meta.model, pref_in->model);
    if (pref_in->effort && pref_in->effort[0]) cl_set_str(&view->meta.effort, pref_in->effort);
    cl_set_str(&view->meta.mode, "live");

    const char *perm = (pref_in->permission && pref_in->permission[0]) ? pref_in->permission : "default";

    const char *argv_build[32];
    int argc = 0;
    argv_build[argc++] = cm->bin;
    argv_build[argc++] = "-p";
    argv_build[argc++] = "--input-format";
    argv_build[argc++] = "stream-json";
    argv_build[argc++] = "--output-format";
    argv_build[argc++] = "stream-json";
    argv_build[argc++] = "--verbose";
    argv_build[argc++] = "--include-partial-messages";
    argv_build[argc++] = "--replay-user-messages";
    argv_build[argc++] = "--permission-prompt-tool";
    argv_build[argc++] = "stdio";
    if (strcmp(perm, "default") != 0) {
        argv_build[argc++] = "--permission-mode";
        argv_build[argc++] = perm;
    }
    argv_build[argc++] = "--allow-dangerously-skip-permissions";
    argv_build[argc++] = resume ? "--resume" : "--session-id";
    argv_build[argc++] = id;
    if (pref_in->model && pref_in->model[0]) {
        argv_build[argc++] = "--model";
        argv_build[argc++] = pref_in->model;
    }
    if (pref_in->effort && pref_in->effort[0]) {
        argv_build[argc++] = "--effort";
        argv_build[argc++] = pref_in->effort;
    }
    argv_build[argc] = NULL;

    int in_p[2] = {-1, -1};
    int out_p[2] = {-1, -1};
    if (pipe(in_p) != 0 || pipe(out_p) != 0) {
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        ct_free(view);
        snprintf(err_buf, err_cap, "Could Not Start Claude");
        return NULL;
    }
    (void)fcntl(in_p[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(in_p[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_p[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_p[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_p[0], F_SETFL, O_NONBLOCK);

    ClaudeRun *r = (ClaudeRun *)calloc(1, sizeof(*r));
    if (!r) {
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        ct_free(view);
        return NULL;
    }
    r->cm = cm;
    snprintf(r->id, sizeof(r->id), "%s", id);
    snprintf(r->cwd, sizeof(r->cwd), "%s", cwd);
    r->stdin_fd = in_p[1];
    r->stdout_fd = out_p[0];
    r->view = view;
    cl_pref_copy(&r->options, pref_in);
    cl_set_str(&r->options.permission, perm);
    r->alive = true;
    r->idle_since_ms = monotonic_ms();
    pthread_mutex_init(&r->write_mu, NULL);
    pthread_mutex_init(&r->send_mu, NULL);
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);

    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    SPAWN_ADDCHDIR(&fa, cwd);
    posix_spawn_file_actions_adddup2(&fa, in_p[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, out_p[1], STDOUT_FILENO);
    if (devnull >= 0) posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    short sflags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    sflags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    (void)posix_spawnattr_setflags(&attr, sflags);
    (void)posix_spawnattr_setpgroup(&attr, 0);

    /* Check stopping before spawning child process */
    pthread_mutex_lock(&cm->mu);
    bool stopping_before = cm->stopping;
    pthread_mutex_unlock(&cm->mu);
    if (stopping_before) {
        cl_run_free(r);
        snprintf(err_buf, err_cap, "Relay Is Shutting Down");
        return NULL;
    }

    char **envp = cl_build_child_env(cm->home_dir);
    pid_t pid = -1;
    int rc = posix_spawn(&pid, cm->bin, &fa, &attr, (char *const *)argv_build, envp ? envp : environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    cl_free_env(envp);
    if (devnull >= 0) close(devnull);
    close(in_p[0]);
    close(out_p[1]);

    if (rc != 0) {
        cl_run_free(r);
        snprintf(err_buf, err_cap, "Could Not Start Claude");
        return NULL;
    }
    r->pid = pid;

    pthread_mutex_lock(&cm->mu);
    if (cm->stopping || cl_find_run_locked(cm, id) != NULL) {
        bool was_stopping = cm->stopping;
        pthread_mutex_unlock(&cm->mu);
        cl_run_kill(r);
        int st_w = 0;
        bool reaped = false;
        for (int wi = 0; wi < 20; wi++) {
            pid_t wr = waitpid(pid, &st_w, WNOHANG);
            if (wr == pid || (wr < 0 && errno == ECHILD)) { reaped = true; break; }
            struct timespec rts = {0, 10000000L};
            nanosleep(&rts, NULL);
        }
        if (!reaped) {
            cl_run_sigkill(r);
            while (waitpid(pid, &st_w, 0) < 0 && errno == EINTR) {}
        }
        cl_run_free(r);
        snprintf(err_buf, err_cap, "%s",
                 was_stopping ? "Relay Is Shutting Down" : "Claude Session Is Already Starting");
        return NULL;
    }
    if (cm->run_count >= cm->run_cap) {
        size_t ncap = cm->run_cap ? cm->run_cap * 2 : 8;
        ClaudeRun **nr = (ClaudeRun **)realloc(cm->runs, ncap * sizeof(ClaudeRun *));
        if (!nr) {
            pthread_mutex_unlock(&cm->mu);
            cl_run_kill(r);
            cl_run_sigkill(r);
            int st_w = 0;
            while (waitpid(pid, &st_w, 0) < 0 && errno == EINTR) {}
            cl_run_free(r);
            return NULL;
        }
        cm->runs = nr;
        cm->run_cap = ncap;
    }
    cm->runs[cm->run_count++] = r;
    atomic_store(&cm->list_dirty, true);
    /* 1 table ref + 1 caller ref + 1 read thread + 1 init thread */
    r->refcount = 4;
    cm->active_workers += 2;
    pthread_mutex_unlock(&cm->mu);

    pthread_t rt, it;
    if (pthread_create(&rt, NULL, cl_run_read_thread, r) == 0) {
        pthread_detach(rt);
    } else {
        /* Read thread failed: unlink, terminate & reap child so zero zombie/table entry leaks */
        pthread_mutex_lock(&cm->mu);
        for (size_t ri = 0; ri < cm->run_count; ri++) {
            if (cm->runs[ri] == r) {
                cm->runs[ri] = cm->runs[--cm->run_count];
                break;
            }
        }
        cm->active_workers -= 2;
        pthread_cond_broadcast(&cm->cv);
        pthread_mutex_unlock(&cm->mu);
        cl_run_kill(r);
        cl_run_sigkill(r);
        int st_w = 0;
        while (waitpid(pid, &st_w, 0) < 0 && errno == EINTR) {}
        cl_run_free(r);
        snprintf(err_buf, err_cap, "Could Not Start Claude Reader Thread");
        return NULL;
    }
    if (pthread_create(&it, NULL, cl_run_init_thread, r) == 0) {
        pthread_detach(it);
    } else {
        pthread_mutex_lock(&cm->mu);
        cm->active_workers--;
        r->refcount--;
        pthread_cond_broadcast(&cm->cv);
        pthread_mutex_unlock(&cm->mu);
    }
    return r;
}

static bool cl_check_upload_img(const char *home_dir, const char *path, char *err_buf, size_t err_cap) {
    if (!path || path[0] != '/' || strstr(path, "/../") != NULL) {
        snprintf(err_buf, err_cap, "File Is Not An Upload");
        return false;
    }
    char udir[PATH_MAX];
    snprintf(udir, sizeof(udir), "%s/.fastcontrol/uploads/", home_dir);
    size_t ulen = strlen(udir);
    if (strncmp(path, udir, ulen) != 0 || strchr(path + ulen, '/') != NULL) {
        snprintf(err_buf, err_cap, "File Is Not An Upload");
        return false;
    }
    const char *base = path + ulen;
    struct stat st;
    if (base[0] == '\0' || base[0] == '.' ||
        lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > (off_t)MAX_UPLOAD_BYTES) {
        snprintf(err_buf, err_cap, "Uploaded File Is Unavailable");
        return false;
    }
    return true;
}

static bool cl_run_send(ClaudeRun *r, const char *text, char *const *images, size_t img_count,
                        bool *out_queued, char *err_buf, size_t err_cap) {
    *out_queued = false;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 60;
    pthread_mutex_lock(&r->mu);
    while (!r->ready && !r->done) {
        if (pthread_cond_timedwait(&r->cv, &r->mu, &ts) == ETIMEDOUT) {
            pthread_mutex_unlock(&r->mu);
            snprintf(err_buf, err_cap, "Claude Is Still Starting");
            return false;
        }
    }
    bool done = r->done;
    pthread_mutex_unlock(&r->mu);
    if (done) {
        snprintf(err_buf, err_cap, "Claude Could Not Start");
        return false;
    }

    if ((!text || !text[0]) && img_count == 0) {
        snprintf(err_buf, err_cap, "Message Is Empty");
        return false;
    }

    yyjson_mut_doc *cdoc = yyjson_mut_doc_new(NULL);
    if (!cdoc) return false;
    yyjson_mut_val *carr = yyjson_mut_arr(cdoc);
    yyjson_mut_doc_set_root(cdoc, carr);
    if (text && text[0]) {
        yyjson_mut_val *to = yyjson_mut_obj(cdoc);
        yyjson_mut_obj_add_str(cdoc, to, "type", "text");
        yyjson_mut_obj_add_strcpy(cdoc, to, "text", text);
        yyjson_mut_arr_append(carr, to);
    }
    for (size_t i = 0; i < img_count; i++) {
        if (!cl_check_upload_img(r->cm->home_dir, images[i], err_buf, err_cap)) {
            yyjson_mut_doc_free(cdoc);
            return false;
        }
        uint8_t *raw = NULL;
        size_t rlen = 0;
        if (!read_file_bounded(images[i], MAX_UPLOAD_BYTES, &raw, &rlen)) {
            yyjson_mut_doc_free(cdoc);
            snprintf(err_buf, err_cap, "Uploaded File Is Unavailable");
            return false;
        }
        const char *mime = ct_image_mime(raw, rlen);
        if (!mime[0]) {
            free(raw);
            yyjson_mut_doc_free(cdoc);
            snprintf(err_buf, err_cap, "Unsupported Image Format");
            return false;
        }
        size_t b64_len = 0;
        char *b64 = ct_base64_encode(raw, rlen, &b64_len);
        free(raw);
        if (!b64) {
            yyjson_mut_doc_free(cdoc);
            return false;
        }
        yyjson_mut_val *io = yyjson_mut_obj(cdoc);
        yyjson_mut_obj_add_str(cdoc, io, "type", "image");
        yyjson_mut_val *so = yyjson_mut_obj(cdoc);
        yyjson_mut_obj_add_str(cdoc, so, "type", "base64");
        yyjson_mut_obj_add_strcpy(cdoc, so, "media_type", mime);
        yyjson_mut_obj_add_strncpy(cdoc, so, "data", b64, b64_len);
        yyjson_mut_obj_add_val(cdoc, io, "source", so);
        yyjson_mut_arr_append(carr, io);
        free(b64);
    }
    char *cjson = yyjson_mut_to_str(cdoc, NULL);
    yyjson_mut_doc_free(cdoc);
    if (!cjson) return false;

    pthread_mutex_lock(&r->send_mu);
    pthread_mutex_lock(&r->mu);
    if (!r->alive) {
        pthread_mutex_unlock(&r->mu);
        pthread_mutex_unlock(&r->send_mu);
        free(cjson);
        snprintf(err_buf, err_cap, "Claude Process Has Stopped");
        return false;
    }
    if (r->queue_len >= CLAUDE_MAX_QUEUE) {
        pthread_mutex_unlock(&r->mu);
        pthread_mutex_unlock(&r->send_mu);
        free(cjson);
        snprintf(err_buf, err_cap, "Follow-Up Queue Is Full");
        return false;
    }
    if (r->queue_len >= r->queue_cap) {
        size_t ncap = r->queue_cap ? r->queue_cap * 2 : 8;
        ClaudeQueuedMsg *nq = (ClaudeQueuedMsg *)realloc(r->queue, ncap * sizeof(ClaudeQueuedMsg));
        if (!nq) {
            pthread_mutex_unlock(&r->mu);
            pthread_mutex_unlock(&r->send_mu);
            free(cjson);
            return false;
        }
        r->queue = nq;
        r->queue_cap = ncap;
    }
    *out_queued = r->running;
    ClaudeQueuedMsg *qm = &r->queue[r->queue_len++];
    memset(qm, 0, sizeof(*qm));
    random_uuid(qm->id);
    qm->text = cl_strdup(text ? text : "");
    qm->content_json = cjson;
    if (img_count > 0) {
        qm->images = (char **)calloc(img_count, sizeof(char *));
        if (qm->images) {
            qm->image_count = img_count;
            for (size_t i = 0; i < img_count; i++) qm->images[i] = cl_strdup(images[i]);
        }
    }
    pthread_mutex_unlock(&r->mu);

    bool ok = cl_run_dispatch_next(r, err_buf, err_cap);
    pthread_mutex_unlock(&r->send_mu);
    if (ok) {
        atomic_store(&r->cm->list_dirty, true);
        cl_update_running_activity(r->cm);
    }
    return ok;
}

/* --- Pure-C17 Read-Only LevelDB + Snappy Reader for Claude Sidebar Groups --- */

#define ORG_FILE_LIMIT  (8u * 1024u * 1024u)
#define ORG_STORE_LIMIT (64u * 1024u * 1024u)
#define ORG_ROW_LIMIT   20000u

static uint16_t cl_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t cl_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t cl_u64_le(const uint8_t *p) {
    return (uint64_t)cl_u32_le(p) | ((uint64_t)cl_u32_le(p + 4) << 32);
}

static uint32_t cl_crc32c_update(uint32_t crc, const uint8_t *buf, size_t len) {
    crc ^= 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)buf[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint32_t cl_crc32c_mask(uint32_t crc) {
    return ((crc >> 15) | (crc << 17)) + 0xa282ead8u;
}

static bool cl_read_varint64(const uint8_t **pp, const uint8_t *end, uint64_t *out) {
    const uint8_t *p = *pp;
    uint64_t res = 0;
    unsigned shift = 0;
    while (p < end && shift < 64u) {
        uint8_t byte = *p++;
        res |= (uint64_t)(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            *pp = p;
            *out = res;
            return true;
        }
        shift += 7u;
    }
    return false;
}

static bool cl_read_varint32(const uint8_t **pp, const uint8_t *end, uint32_t *out) {
    uint64_t v = 0;
    if (!cl_read_varint64(pp, end, &v) || v > UINT32_MAX) return false;
    *out = (uint32_t)v;
    return true;
}

static bool cl_read_slice(const uint8_t **pp, const uint8_t *end,
                          const uint8_t **out_ptr, size_t *out_len) {
    uint64_t slen = 0;
    if (!cl_read_varint64(pp, end, &slen)) return false;
    if (slen > (uint64_t)(end - *pp)) return false;
    *out_ptr = *pp;
    *out_len = (size_t)slen;
    *pp += (size_t)slen;
    return true;
}

static bool cl_snappy_decompress(const uint8_t *src, size_t src_len,
                                 uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    const uint8_t *p = src;
    const uint8_t *end = src + src_len;
    uint32_t ulen = 0;
    if (!cl_read_varint32(&p, end, &ulen) || ulen > 16u * 1024u * 1024u) {
        return false;
    }
    uint8_t *dst = (uint8_t *)malloc(ulen > 0 ? (size_t)ulen : 1u);
    if (!dst) return false;
    size_t dpos = 0;
    while (p < end) {
        uint8_t tag = *p++;
        uint8_t tt = tag & 0x03u;
        if (tt == 0u) {
            uint32_t lcode = (uint32_t)(tag >> 2);
            uint32_t llen = 0;
            if (lcode < 60u) {
                llen = lcode + 1u;
            } else {
                uint32_t nbytes = lcode - 59u;
                if ((size_t)(end - p) < (size_t)nbytes) goto fail;
                uint32_t raw_l = 0;
                for (uint32_t b = 0; b < nbytes; b++) {
                    raw_l |= ((uint32_t)p[b]) << (b * 8u);
                }
                p += nbytes;
                if (raw_l == UINT32_MAX) goto fail;
                llen = raw_l + 1u;
            }
            if ((size_t)(end - p) < (size_t)llen || dpos + (size_t)llen > (size_t)ulen) {
                goto fail;
            }
            memcpy(dst + dpos, p, (size_t)llen);
            p += llen;
            dpos += (size_t)llen;
        } else {
            uint32_t clen = 0;
            uint32_t coff = 0;
            if (tt == 1u) {
                if (p >= end) goto fail;
                clen = ((uint32_t)(tag >> 2) & 0x07u) + 4u;
                coff = ((uint32_t)(tag & 0xE0u) << 3) | (uint32_t)(*p++);
            } else if (tt == 2u) {
                if ((size_t)(end - p) < 2u) goto fail;
                clen = (uint32_t)(tag >> 2) + 1u;
                coff = (uint32_t)cl_u16_le(p);
                p += 2;
            } else {
                if ((size_t)(end - p) < 4u) goto fail;
                clen = (uint32_t)(tag >> 2) + 1u;
                coff = cl_u32_le(p);
                p += 4;
            }
            if (coff == 0 || (size_t)coff > dpos || dpos + (size_t)clen > (size_t)ulen) {
                goto fail;
            }
            for (uint32_t k = 0; k < clen; k++) {
                dst[dpos + k] = dst[dpos + k - coff];
            }
            dpos += (size_t)clen;
        }
    }
    if (dpos != (size_t)ulen) goto fail;
    *out_buf = dst;
    *out_len = (size_t)ulen;
    return true;

fail:
    free(dst);
    return false;
}

typedef enum ClLdbFileType {
    CL_LDB_NONE = 0,
    CL_LDB_CURRENT = 1,
    CL_LDB_MANIFEST = 2,
    CL_LDB_JOURNAL = 3,
    CL_LDB_TABLE = 4
} ClLdbFileType;

typedef struct ClLdbStamp {
    char *path;
    char *name;
    ClLdbFileType ftype;
    uint64_t fnum;
    dev_t dev;
    ino_t ino;
    int64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    uint8_t *data;
    size_t data_len;
} ClLdbStamp;

static bool cl_ldb_parse_filename(const char *name, ClLdbFileType *out_type, uint64_t *out_num) {
    *out_type = CL_LDB_NONE;
    *out_num = 0;
    if (!name || !name[0]) return false;
    if (strcmp(name, "CURRENT") == 0) {
        *out_type = CL_LDB_CURRENT;
        return true;
    }
    const char *num_s = NULL;
    size_t num_len = 0;
    if (strncmp(name, "MANIFEST-", 9) == 0) {
        *out_type = CL_LDB_MANIFEST;
        num_s = name + 9;
        num_len = strlen(num_s);
    } else {
        size_t nlen = strlen(name);
        if (nlen > 4 && strcmp(name + nlen - 4, ".log") == 0) {
            *out_type = CL_LDB_JOURNAL;
            num_s = name;
            num_len = nlen - 4;
        } else if (nlen > 4 && (strcmp(name + nlen - 4, ".ldb") == 0 ||
                                strcmp(name + nlen - 4, ".sst") == 0)) {
            *out_type = CL_LDB_TABLE;
            num_s = name;
            num_len = nlen - 4;
        } else {
            return false;
        }
    }
    if (num_len == 0 || num_len > 20) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < num_len; i++) {
        if (num_s[i] < '0' || num_s[i] > '9') return false;
        if (v > (UINT64_MAX - 9u) / 10u) return false;
        v = v * 10u + (uint64_t)(num_s[i] - '0');
    }
    *out_num = v;
    return true;
}

static int cl_ldb_stamp_cmp(const void *a, const void *b) {
    const ClLdbStamp *sa = (const ClLdbStamp *)a;
    const ClLdbStamp *sb = (const ClLdbStamp *)b;
    return strcmp(sa->path, sb->path);
}

static void cl_ldb_stamps_free(ClLdbStamp *arr, size_t cnt) {
    for (size_t i = 0; i < cnt; i++) {
        free(arr[i].path);
        free(arr[i].name);
        free(arr[i].data);
    }
    free(arr);
}

static bool cl_ldb_list_stamps(const char *dir_path, ClLdbStamp **out_arr, size_t *out_cnt,
                               bool *out_missing) {
    *out_arr = NULL;
    *out_cnt = 0;
    if (out_missing) *out_missing = false;
    struct stat dst;
    if (lstat(dir_path, &dst) != 0) {
        if (errno == ENOENT && out_missing) *out_missing = true;
        return false;
    }
    if (S_ISLNK(dst.st_mode) || !S_ISDIR(dst.st_mode)) return false;

    DIR *d = opendir(dir_path);
    if (!d) return false;
    ClLdbStamp *arr = NULL;
    size_t cnt = 0, cap = 0;
    bool ok = true;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        ClLdbFileType ft = CL_LDB_NONE;
        uint64_t fn = 0;
        if (!cl_ldb_parse_filename(ent->d_name, &ft, &fn)) continue;
        char full[PATH_MAX];
        int nw = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        if (nw <= 0 || (size_t)nw >= sizeof(full)) {
            ok = false;
            break;
        }
        struct stat st;
        if (lstat(full, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
            ok = false;
            break;
        }
        if (cnt >= cap) {
            size_t ncap = cap ? cap * 2 : 16;
            ClLdbStamp *na = (ClLdbStamp *)realloc(arr, ncap * sizeof(ClLdbStamp));
            if (!na) {
                ok = false;
                break;
            }
            arr = na;
            cap = ncap;
        }
        ClLdbStamp *s = &arr[cnt++];
        memset(s, 0, sizeof(*s));
        s->path = cl_strdup(full);
        s->name = cl_strdup(ent->d_name);
        s->ftype = ft;
        s->fnum = fn;
        s->dev = st.st_dev;
        s->ino = st.st_ino;
        s->size = (int64_t)st.st_size;
        s->mtime_sec = STAT_MTIME_SEC(st);
        s->mtime_nsec = STAT_MTIME_NSEC(st);
    }
    closedir(d);
    if (!ok) {
        cl_ldb_stamps_free(arr, cnt);
        return false;
    }
    if (cnt > 1) qsort(arr, cnt, sizeof(ClLdbStamp), cl_ldb_stamp_cmp);
    *out_arr = arr;
    *out_cnt = cnt;
    return true;
}

static bool cl_ldb_same_stamps(const ClLdbStamp *a, size_t na, const ClLdbStamp *b, size_t nb) {
    if (na != nb) return false;
    for (size_t i = 0; i < na; i++) {
        if (strcmp(a[i].path, b[i].path) != 0) return false;
        if (a[i].dev != b[i].dev || a[i].ino != b[i].ino ||
            a[i].size != b[i].size || a[i].mtime_sec != b[i].mtime_sec ||
            a[i].mtime_nsec != b[i].mtime_nsec) {
            return false;
        }
    }
    return true;
}

typedef bool (*ClLdbRecordCb)(const uint8_t *rec, size_t len, void *ctx);

static bool cl_ldb_iter_journal(const uint8_t *data, size_t data_len, ClLdbRecordCb cb, void *ctx) {
    size_t pos = 0;
    StrBuf rec;
    strbuf_init(&rec);
    bool in_frag = false;
    bool ok = true;

    while (pos < data_len) {
        size_t rem = 32768u - (pos & 32767u);
        if (rem < 7u) {
            pos += rem;
            continue;
        }
        if (pos + 7u > data_len) {
            /* Check if trailing bytes are zero padding */
            for (size_t k = pos; k < data_len; k++) {
                if (data[k] != 0) {
                    ok = false;
                    break;
                }
            }
            break;
        }
        uint32_t crc_stored = cl_u32_le(data + pos);
        uint16_t flen = cl_u16_le(data + pos + 4);
        uint8_t ftype = data[pos + 6];
        if (crc_stored == 0 && flen == 0 && ftype == 0) {
            pos += rem;
            continue;
        }
        if ((size_t)flen + 7u > rem || pos + 7u + (size_t)flen > data_len) {
            ok = false;
            break;
        }
        uint32_t crc_calc = cl_crc32c_mask(cl_crc32c_update(0, data + pos + 6, 1u + (size_t)flen));
        if (crc_calc != crc_stored) {
            ok = false;
            break;
        }
        const uint8_t *payload = data + pos + 7;
        pos += 7u + (size_t)flen;

        if (ftype == 1u) { /* FULL */
            if (in_frag) { ok = false; break; }
            if (!cb(payload, (size_t)flen, ctx)) { ok = false; break; }
        } else if (ftype == 2u) { /* FIRST */
            if (in_frag) { ok = false; break; }
            rec.len = 0;
            if (!strbuf_append(&rec, payload, (size_t)flen)) { ok = false; break; }
            in_frag = true;
        } else if (ftype == 3u) { /* MIDDLE */
            if (!in_frag || rec.len + (size_t)flen > ORG_STORE_LIMIT) { ok = false; break; }
            if (!strbuf_append(&rec, payload, (size_t)flen)) { ok = false; break; }
        } else if (ftype == 4u) { /* LAST */
            if (!in_frag || rec.len + (size_t)flen > ORG_STORE_LIMIT) { ok = false; break; }
            if (!strbuf_append(&rec, payload, (size_t)flen)) { ok = false; break; }
            in_frag = false;
            if (!cb((const uint8_t *)rec.data, rec.len, ctx)) { ok = false; break; }
            rec.len = 0;
        } else {
            ok = false;
            break;
        }
    }
    if (in_frag) ok = false;
    strbuf_free(&rec);
    return ok;
}

typedef struct ClLdbManifestState {
    uint64_t log_num;
    uint64_t prev_log_num;
    bool has_prev_log;
    uint64_t *tables;
    size_t table_count;
    size_t table_cap;
} ClLdbManifestState;

static bool cl_ldb_manifest_cb(const uint8_t *rec, size_t len, void *ctx) {
    ClLdbManifestState *ms = (ClLdbManifestState *)ctx;
    const uint8_t *p = rec;
    const uint8_t *end = rec + len;
    while (p < end) {
        uint32_t tag = 0;
        if (!cl_read_varint32(&p, end, &tag)) return false;
        const uint8_t *sp = NULL;
        size_t sl = 0;
        uint64_t v64 = 0;
        uint32_t v32 = 0;
        switch (tag) {
            case 1u: /* kComparator */
                if (!cl_read_slice(&p, end, &sp, &sl)) return false;
                break;
            case 2u: /* kLogNumber */
                if (!cl_read_varint64(&p, end, &ms->log_num)) return false;
                break;
            case 3u: /* kNextFileNumber */
            case 4u: /* kLastSequence */
                if (!cl_read_varint64(&p, end, &v64)) return false;
                break;
            case 5u: /* kCompactPointer */
                if (!cl_read_varint32(&p, end, &v32) || !cl_read_slice(&p, end, &sp, &sl)) return false;
                break;
            case 6u: /* kDeletedFile */
                if (!cl_read_varint32(&p, end, &v32) || !cl_read_varint64(&p, end, &v64)) return false;
                for (size_t i = 0; i < ms->table_count; i++) {
                    if (ms->tables[i] == v64) {
                        ms->tables[i] = ms->tables[--ms->table_count];
                        break;
                    }
                }
                break;
            case 7u: { /* kNewFile */
                uint64_t fnum = 0, fsize = 0;
                if (!cl_read_varint32(&p, end, &v32) ||
                    !cl_read_varint64(&p, end, &fnum) ||
                    !cl_read_varint64(&p, end, &fsize) ||
                    !cl_read_slice(&p, end, &sp, &sl) ||
                    !cl_read_slice(&p, end, &sp, &sl)) {
                    return false;
                }
                bool exists = false;
                for (size_t i = 0; i < ms->table_count; i++) {
                    if (ms->tables[i] == fnum) { exists = true; break; }
                }
                if (!exists) {
                    if (ms->table_count >= ms->table_cap) {
                        size_t ncap = ms->table_cap ? ms->table_cap * 2 : 32;
                        uint64_t *nt = (uint64_t *)realloc(ms->tables, ncap * sizeof(uint64_t));
                        if (!nt) return false;
                        ms->tables = nt;
                        ms->table_cap = ncap;
                    }
                    ms->tables[ms->table_count++] = fnum;
                }
                break;
            }
            case 9u: /* kPrevLogNumber */
                if (!cl_read_varint64(&p, end, &ms->prev_log_num)) return false;
                ms->has_prev_log = true;
                break;
            default:
                return false;
        }
    }
    return true;
}

typedef struct ClLdbBest {
    const uint8_t *target_key;
    size_t target_len;
    bool apply_entries;
    bool has;
    uint64_t seq;
    uint8_t vtype;
    uint8_t *val;
    size_t val_len;
} ClLdbBest;

static void cl_ldb_best_update(ClLdbBest *best, uint64_t seq, uint8_t vtype,
                               const uint8_t *val, size_t val_len) {
    if (!best->has || seq > best->seq || (seq == best->seq && vtype > best->vtype)) {
        uint8_t *copy = NULL;
        if (vtype == 1u && val_len > 0) {
            copy = (uint8_t *)malloc(val_len);
            if (!copy) return;
            memcpy(copy, val, val_len);
        }
        free(best->val);
        best->val = copy;
        best->val_len = (vtype == 1u) ? val_len : 0;
        best->has = true;
        best->seq = seq;
        best->vtype = vtype;
    }
}

static bool cl_ldb_wal_cb(const uint8_t *rec, size_t len, void *ctx) {
    ClLdbBest *best = (ClLdbBest *)ctx;
    if (len < 12u || len > ORG_STORE_LIMIT) return false;
    uint64_t seq = cl_u64_le(rec);
    uint32_t count = cl_u32_le(rec + 8);
    uint64_t max_seq = (1ULL << 56) - 1ULL;
    if (seq > max_seq || (uint64_t)count > max_seq - seq) return false;

    const uint8_t *p = rec + 12;
    const uint8_t *end = rec + len;
    for (uint32_t i = 0; i < count; i++) {
        if (p >= end) return false;
        uint8_t tag = *p++;
        const uint8_t *kp = NULL, *vp = NULL;
        size_t kl = 0, vl = 0;
        if (tag == 1u) {
            if (!cl_read_slice(&p, end, &kp, &kl) || !cl_read_slice(&p, end, &vp, &vl)) {
                return false;
            }
        } else if (tag == 0u) {
            if (!cl_read_slice(&p, end, &kp, &kl)) return false;
        } else {
            return false;
        }
        if (best->apply_entries && kl == best->target_len &&
            memcmp(kp, best->target_key, best->target_len) == 0) {
            cl_ldb_best_update(best, seq + (uint64_t)i, tag, vp, vl);
        }
    }
    return p == end;
}

static bool cl_ldb_read_block(const uint8_t *tbl, size_t tbl_len,
                              uint64_t off, uint64_t sz,
                              uint8_t **out_data, size_t *out_len) {
    *out_data = NULL;
    *out_len = 0;
    if (sz > ORG_STORE_LIMIT || off > tbl_len || sz + 5u > tbl_len - off) return false;
    const uint8_t *bptr = tbl + off;
    uint8_t comp = bptr[sz];
    uint32_t crc_stored = cl_u32_le(bptr + sz + 1u);
    uint32_t crc_calc = cl_crc32c_mask(cl_crc32c_update(0, bptr, (size_t)sz + 1u));
    if (crc_calc != crc_stored) return false;

    if (comp == 0u) {
        uint8_t *copy = (uint8_t *)malloc((size_t)sz > 0 ? (size_t)sz : 1u);
        if (!copy) return false;
        if (sz > 0) memcpy(copy, bptr, (size_t)sz);
        *out_data = copy;
        *out_len = (size_t)sz;
        return true;
    }
    if (comp == 1u) {
        return cl_snappy_decompress(bptr, (size_t)sz, out_data, out_len);
    }
    return false;
}

static int cl_mem_cmp_slices(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) {
    size_t minl = alen < blen ? alen : blen;
    int c = minl > 0 ? memcmp(a, b, minl) : 0;
    if (c != 0) return c;
    if (alen == blen) return 0;
    return alen < blen ? -1 : 1;
}

static bool cl_ldb_scan_datablock(const uint8_t *blk, size_t blk_len, ClLdbBest *best) {
    if (blk_len < 4u) return false;
    uint32_t nrestarts = cl_u32_le(blk + blk_len - 4u);
    if ((uint64_t)nrestarts * 4u + 4u > (uint64_t)blk_len) return false;
    size_t limit = blk_len - 4u - (size_t)nrestarts * 4u;

    const uint8_t *p = blk;
    const uint8_t *end = blk + limit;
    StrBuf cur_key;
    strbuf_init(&cur_key);
    bool ok = true;

    while (p < end) {
        uint32_t shared = 0, non_shared = 0, vlen = 0;
        if (!cl_read_varint32(&p, end, &shared) ||
            !cl_read_varint32(&p, end, &non_shared) ||
            !cl_read_varint32(&p, end, &vlen)) {
            ok = false;
            break;
        }
        if ((size_t)shared > cur_key.len ||
            (size_t)non_shared + (size_t)vlen > (size_t)(end - p)) {
            ok = false;
            break;
        }
        cur_key.len = (size_t)shared;
        if (!strbuf_append(&cur_key, p, (size_t)non_shared)) {
            ok = false;
            break;
        }
        p += non_shared;
        const uint8_t *val = p;
        p += vlen;

        if (cur_key.len == best->target_len + 8u &&
            memcmp(cur_key.data, best->target_key, best->target_len) == 0) {
            uint64_t tag = cl_u64_le((const uint8_t *)cur_key.data + best->target_len);
            uint8_t vtype = (uint8_t)(tag & 0xFFu);
            uint64_t seq = tag >> 8;
            cl_ldb_best_update(best, seq, vtype, val, (size_t)vlen);
        }
    }
    strbuf_free(&cur_key);
    return ok;
}

static bool cl_ldb_scan_table(const uint8_t *tbl, size_t tbl_len, ClLdbBest *best) {
    if (tbl_len < 48u) return false;
    uint64_t magic = cl_u64_le(tbl + tbl_len - 8u);
    if (magic != 0xdb4775248b80fb57ULL) return false;

    const uint8_t *fp = tbl + tbl_len - 48u;
    const uint8_t *fend = tbl + tbl_len - 8u;
    uint64_t meta_off = 0, meta_sz = 0, idx_off = 0, idx_sz = 0;
    if (!cl_read_varint64(&fp, fend, &meta_off) ||
        !cl_read_varint64(&fp, fend, &meta_sz) ||
        !cl_read_varint64(&fp, fend, &idx_off) ||
        !cl_read_varint64(&fp, fend, &idx_sz)) {
        return false;
    }

    uint8_t *idx_blk = NULL;
    size_t idx_len = 0;
    if (!cl_ldb_read_block(tbl, tbl_len, idx_off, idx_sz, &idx_blk, &idx_len)) {
        return false;
    }
    if (idx_len < 4u) {
        free(idx_blk);
        return false;
    }
    uint32_t nrestarts = cl_u32_le(idx_blk + idx_len - 4u);
    if ((uint64_t)nrestarts * 4u + 4u > (uint64_t)idx_len) {
        free(idx_blk);
        return false;
    }
    size_t limit = idx_len - 4u - (size_t)nrestarts * 4u;
    const uint8_t *p = idx_blk;
    const uint8_t *end = idx_blk + limit;
    StrBuf sep_key;
    strbuf_init(&sep_key);
    bool ok = true;

    while (p < end) {
        uint32_t shared = 0, non_shared = 0, vlen = 0;
        if (!cl_read_varint32(&p, end, &shared) ||
            !cl_read_varint32(&p, end, &non_shared) ||
            !cl_read_varint32(&p, end, &vlen)) {
            ok = false;
            break;
        }
        if ((size_t)shared > sep_key.len ||
            (size_t)non_shared + (size_t)vlen > (size_t)(end - p)) {
            ok = false;
            break;
        }
        sep_key.len = (size_t)shared;
        if (!strbuf_append(&sep_key, p, (size_t)non_shared)) {
            ok = false;
            break;
        }
        p += non_shared;
        const uint8_t *hp = p;
        const uint8_t *hend = p + vlen;
        p += vlen;

        uint64_t doff = 0, dsz = 0;
        if (!cl_read_varint64(&hp, hend, &doff) || !cl_read_varint64(&hp, hend, &dsz)) {
            ok = false;
            break;
        }
        /* Separator is an InternalKey (>= 8 bytes); user key is prefix */
        size_t ulen = sep_key.len >= 8u ? sep_key.len - 8u : sep_key.len;
        int cmp = cl_mem_cmp_slices((const uint8_t *)sep_key.data, ulen,
                                    best->target_key, best->target_len);
        if (cmp < 0) continue;

        uint8_t *dblk = NULL;
        size_t dlen = 0;
        if (!cl_ldb_read_block(tbl, tbl_len, doff, dsz, &dblk, &dlen)) {
            ok = false;
            break;
        }
        bool dok = cl_ldb_scan_datablock(dblk, dlen, best);
        free(dblk);
        if (!dok) {
            ok = false;
            break;
        }
        if (cmp > 0) break;
    }

    strbuf_free(&sep_key);
    free(idx_blk);
    return ok;
}

static bool cl_decode_claude_storage_val(const uint8_t *val, size_t val_len,
                                         char **out_json, size_t *out_len) {
    *out_json = NULL;
    *out_len = 0;
    if (!val || val_len < 1u || val_len > ORG_FILE_LIMIT) return false;

    if (val[0] == '{') {
        char *copy = cl_strdup_n((const char *)val, val_len);
        if (!copy) return false;
        *out_json = copy;
        *out_len = val_len;
        return true;
    }
    if (val[0] == 1u) {
        /* Latin-1 bytes -> UTF-8 */
        StrBuf out;
        strbuf_init(&out);
        for (size_t i = 1; i < val_len; i++) {
            uint8_t b = val[i];
            if (b < 0x80u) {
                char c = (char)b;
                if (!strbuf_append(&out, &c, 1)) { strbuf_free(&out); return false; }
            } else {
                uint8_t u[2] = { (uint8_t)(0xC0u | (b >> 6)), (uint8_t)(0x80u | (b & 0x3Fu)) };
                if (!strbuf_append(&out, u, 2)) { strbuf_free(&out); return false; }
            }
        }
        *out_json = out.data ? out.data : cl_strdup("");
        *out_len = out.len;
        return *out_json != NULL;
    }
    if (val[0] == 0u) {
        /* UTF-16LE -> UTF-8 */
        if (((val_len - 1u) % 2u) != 0) return false;
        size_t nunits = (val_len - 1u) / 2u;
        StrBuf out;
        strbuf_init(&out);
        for (size_t i = 0; i < nunits; i++) {
            uint32_t cp = (uint32_t)cl_u16_le(val + 1u + i * 2u);
            if (cp >= 0xD800u && cp <= 0xDBFFu) {
                if (i + 1 < nunits) {
                    uint32_t lo = (uint32_t)cl_u16_le(val + 1u + (i + 1) * 2u);
                    if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                        i++;
                    } else {
                        cp = 0xFFFDu;
                    }
                } else {
                    cp = 0xFFFDu;
                }
            } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                cp = 0xFFFDu;
            }
            uint8_t u[4];
            size_t ulen = 0;
            if (cp < 0x80u) {
                u[0] = (uint8_t)cp;
                ulen = 1;
            } else if (cp < 0x800u) {
                u[0] = (uint8_t)(0xC0u | (cp >> 6));
                u[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
                ulen = 2;
            } else if (cp < 0x10000u) {
                u[0] = (uint8_t)(0xE0u | (cp >> 12));
                u[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
                u[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
                ulen = 3;
            } else {
                u[0] = (uint8_t)(0xF0u | (cp >> 18));
                u[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
                u[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
                u[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
                ulen = 4;
            }
            if (!strbuf_append(&out, u, ulen)) { strbuf_free(&out); return false; }
        }
        *out_json = out.data ? out.data : cl_strdup("");
        *out_len = out.len;
        return *out_json != NULL;
    }
    return false;
}

static bool cl_read_claude_sidebar_snapshot(const char *leveldb_dir,
                                            char **out_json, size_t *out_len,
                                            bool *out_missing) {
    *out_json = NULL;
    *out_len = 0;
    if (out_missing) *out_missing = false;

    ClLdbStamp *before = NULL;
    size_t nbefore = 0;
    if (!cl_ldb_list_stamps(leveldb_dir, &before, &nbefore, out_missing)) {
        return false;
    }

    size_t total_bytes = 0;
    const ClLdbStamp *cur_stamp = NULL;
    for (size_t i = 0; i < nbefore; i++) {
        uint8_t *raw = NULL;
        size_t rlen = 0;
        size_t lim = (before[i].ftype == CL_LDB_CURRENT) ? 4096u : ORG_STORE_LIMIT;
        if (!read_file_bounded(before[i].path, lim, &raw, &rlen)) {
            cl_ldb_stamps_free(before, nbefore);
            return false;
        }
        total_bytes += rlen;
        if (total_bytes > ORG_STORE_LIMIT) {
            free(raw);
            cl_ldb_stamps_free(before, nbefore);
            return false;
        }
        before[i].data = raw;
        before[i].data_len = rlen;
        if (before[i].ftype == CL_LDB_CURRENT) cur_stamp = &before[i];
    }

    ClLdbStamp *after = NULL;
    size_t nafter = 0;
    bool after_ok = cl_ldb_list_stamps(leveldb_dir, &after, &nafter, NULL) &&
                    cl_ldb_same_stamps(before, nbefore, after, nafter);
    cl_ldb_stamps_free(after, nafter);
    if (!after_ok || !cur_stamp || !cur_stamp->data || cur_stamp->data_len == 0) {
        cl_ldb_stamps_free(before, nbefore);
        return false;
    }

    /* Trim CURRENT filename */
    char manifest_name[128] = {0};
    size_t mpos = 0;
    for (size_t i = 0; i < cur_stamp->data_len && mpos + 1 < sizeof(manifest_name); i++) {
        unsigned char c = cur_stamp->data[i];
        if (isspace(c)) {
            if (mpos > 0) break;
            continue;
        }
        manifest_name[mpos++] = (char)c;
    }
    manifest_name[mpos] = '\0';

    ClLdbFileType mtype = CL_LDB_NONE;
    uint64_t mnum = 0;
    if (!cl_ldb_parse_filename(manifest_name, &mtype, &mnum) || mtype != CL_LDB_MANIFEST) {
        cl_ldb_stamps_free(before, nbefore);
        return false;
    }

    const ClLdbStamp *manifest_s = NULL;
    for (size_t i = 0; i < nbefore; i++) {
        if (before[i].ftype == CL_LDB_MANIFEST && before[i].fnum == mnum) {
            manifest_s = &before[i];
            break;
        }
    }
    if (!manifest_s) {
        cl_ldb_stamps_free(before, nbefore);
        return false;
    }

    ClLdbManifestState ms;
    memset(&ms, 0, sizeof(ms));
    bool ok = cl_ldb_iter_journal(manifest_s->data, manifest_s->data_len, cl_ldb_manifest_cb, &ms);

    static const uint8_t kSidebarKey[32] = {
        '_','h','t','t','p','s',':','/','/','c','l','a','u','d','e','.','a','i',
        0x00, 0x01,
        'd','f','r','a','m','e','-','s','t','o','r','e'
    };
    ClLdbBest best;
    memset(&best, 0, sizeof(best));
    best.target_key = kSidebarKey;
    best.target_len = sizeof(kSidebarKey);

    if (ok) {
        /* Scan live SSTables listed in manifest */
        for (size_t i = 0; i < nbefore && ok; i++) {
            if (before[i].ftype != CL_LDB_TABLE) continue;
            bool live = false;
            for (size_t t = 0; t < ms.table_count; t++) {
                if (ms.tables[t] == before[i].fnum) { live = true; break; }
            }
            if (!live) continue;
            if (!cl_ldb_scan_table(before[i].data, before[i].data_len, &best)) {
                ok = false;
            }
        }
    }

    if (ok) {
        /* Validate all journals and apply active WAL journals */
        for (size_t i = 0; i < nbefore && ok; i++) {
            if (before[i].ftype != CL_LDB_JOURNAL) continue;
            best.apply_entries = (before[i].fnum >= ms.log_num ||
                                  (ms.has_prev_log && before[i].fnum == ms.prev_log_num));
            if (!cl_ldb_iter_journal(before[i].data, before[i].data_len, cl_ldb_wal_cb, &best)) {
                ok = false;
            }
        }
    }

    free(ms.tables);
    cl_ldb_stamps_free(before, nbefore);

    if (ok && best.has && best.vtype == 1u && best.val && best.val_len > 0) {
        ok = cl_decode_claude_storage_val(best.val, best.val_len, out_json, out_len);
    }
    free(best.val);
    return ok;
}

static bool cl_read_claude_sidebar_store(const char *home_dir, char **out_json, size_t *out_len) {
    *out_json = NULL;
    *out_len = 0;
    char ldb_dir[PATH_MAX];
    snprintf(ldb_dir, sizeof(ldb_dir),
             "%s/Library/Application Support/Claude/Local Storage/leveldb", home_dir);
    for (int attempt = 0; attempt < 3; attempt++) {
        bool missing = false;
        if (cl_read_claude_sidebar_snapshot(ldb_dir, out_json, out_len, &missing)) {
            return true;
        }
        if (missing) return false;
    }
    return false;
}

/* --- Desktop organization enrichment + sidebar groups (claude_organization.go parity) --- */

static bool cl_org_valid_id(const char *id) {
    if (!id || !id[0]) return false;
    size_t n = strlen(id);
    if (n > 256u) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)id[i];
        if (c < 33u || c == '/' || c == '\\' || c == 127u) return false;
    }
    return true;
}

static char *cl_org_text(const char *val) {
    if (!val || !val[0]) return cl_strdup("");
    size_t len = strlen(val);
    char *buf = (char *)calloc(1, len + 1u);
    if (!buf) return cl_strdup("");
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)val[i];
        buf[i] = (c < 32u || c == 127u) ? ' ' : (char)c;
    }
    buf[len] = '\0';
    char *s = buf;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t slen = strlen(s);
    while (slen > 0 && isspace((unsigned char)s[slen - 1])) slen--;
    /* Truncate to at most 1024 UTF-8 code points */
    size_t cp = 0, byte_lim = 0;
    while (byte_lim < slen && cp < 1024u) {
        unsigned char c = (unsigned char)s[byte_lim];
        size_t step = 1u;
        if ((c & 0xE0u) == 0xC0u) step = 2u;
        else if ((c & 0xF0u) == 0xE0u) step = 3u;
        else if ((c & 0xF8u) == 0xF0u) step = 4u;
        if (byte_lim + step > slen) break;
        byte_lim += step;
        cp++;
    }
    char *res = cl_strdup_n(s, byte_lim);
    free(buf);
    return res ? res : cl_strdup("");
}

static void cl_org_scoped_id(const char *provider, const char *scope, const char *id,
                             char *out, size_t cap) {
    unsigned char digest[32];
    unsigned int dlen = 0;
    (void)EVP_Digest(scope, strlen(scope), digest, &dlen, EVP_sha256(), NULL);
    static const char hex[] = "0123456789abcdef";
    char h[17];
    for (int i = 0; i < 8; i++) {
        h[i * 2] = hex[(digest[i] >> 4) & 0x0F];
        h[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    h[16] = '\0';
    snprintf(out, cap, "%s:%s:%s", provider, h, id);
}

typedef struct OrgPlacement {
    char *cli_id;
    char *session_id;
    char *scope;
    char *title;
    char *parent_session_id;
    char *parent_cli_id;
    char *relation;
    char **bridge_ids;
    size_t bridge_count;
    bool archived;
    bool detached;
    bool ambiguous;
} OrgPlacement;

typedef struct OrgMemberMapEntry {
    char *key;
    char *cli_id; /* "!ambiguous" when colliding */
} OrgMemberMapEntry;

static int cl_org_group_cmp(const void *a, const void *b) {
    const ClaudeOrgGroup *ga = (const ClaudeOrgGroup *)a;
    const ClaudeOrgGroup *gb = (const ClaudeOrgGroup *)b;
    if (ga->order != gb->order) return ga->order < gb->order ? -1 : 1;
    return strcmp(ga->id ? ga->id : "", gb->id ? gb->id : "");
}

static int cl_cstr_cmp(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa ? sa : "", sb ? sb : "");
}

static void cl_org_add_group_member(ClaudeOrgSnapshot *snap, const char *cli_id, const char *gid) {
    if (!cli_id || !cli_id[0] || strcmp(cli_id, "!ambiguous") == 0) return;
    for (size_t i = 0; i < snap->placement_count; i++) {
        ClaudeOrgPlacement *pl = &snap->placements[i];
        if (!pl->id || strcmp(pl->id, cli_id) != 0) continue;
        if (pl->archived) return;
        for (size_t g = 0; g < pl->group_id_count; g++) {
            if (strcmp(pl->group_ids[g], gid) == 0) return;
        }
        char **ng = (char **)realloc(pl->group_ids, (pl->group_id_count + 1u) * sizeof(char *));
        if (!ng) return;
        pl->group_ids = ng;
        pl->group_ids[pl->group_id_count++] = cl_strdup(gid);
        return;
    }
}

static void cl_org_apply_section(ClaudeOrgSnapshot *snap, const char *scope,
                                 const char *sec_id, const char *sec_name, const char *sec_kind,
                                 int sec_order, char *const *members, size_t member_count,
                                 const OrgMemberMapEntry *bmap, size_t bmap_count) {
    if (!sec_kind || strcmp(sec_kind, "manual") != 0 || !cl_org_valid_id(sec_id) ||
        member_count > ORG_ROW_LIMIT) {
        return;
    }
    char *clean_name = cl_org_text(sec_name);
    if (!clean_name || !clean_name[0]) {
        free(clean_name);
        return;
    }
    char gid[512];
    cl_org_scoped_id("claude", scope, sec_id, gid, sizeof(gid));
    if (strlen(gid) > 512u) {
        free(clean_name);
        return;
    }

    bool dup = false;
    for (size_t i = 0; i < snap->group_count; i++) {
        if (strcmp(snap->groups[i].id, gid) == 0) { dup = true; break; }
    }
    if (!dup) {
        ClaudeOrgGroup *ng = (ClaudeOrgGroup *)realloc(
            snap->groups, (snap->group_count + 1u) * sizeof(ClaudeOrgGroup));
        if (ng) {
            snap->groups = ng;
            ClaudeOrgGroup *g = &snap->groups[snap->group_count++];
            g->id = cl_strdup(gid);
            g->name = clean_name;
            g->kind = cl_strdup("group");
            g->order = sec_order;
            clean_name = NULL;
        }
    }
    free(clean_name);

    for (size_t m = 0; m < member_count; m++) {
        if (!members[m] || !members[m][0]) continue;
        char mkey[512];
        snprintf(mkey, sizeof(mkey), "%s/%s", scope, members[m]);
        for (size_t b = 0; b < bmap_count; b++) {
            if (strcmp(bmap[b].key, mkey) == 0) {
                cl_org_add_group_member(snap, bmap[b].cli_id, gid);
                break;
            }
        }
    }
}

static void cl_normalize_org_snapshot(ClaudeOrgSnapshot *snap) {
    if (!snap) return;
    if (snap->group_count > 1) {
        qsort(snap->groups, snap->group_count, sizeof(ClaudeOrgGroup), cl_org_group_cmp);
    }
    /* Validate parent edges and drop cycles */
    for (size_t i = 0; i < snap->placement_count; i++) {
        ClaudeOrgPlacement *p = &snap->placements[i];
        char *dt = cl_org_text(p->display_title);
        free(p->display_title);
        p->display_title = dt;
        if (!p->parent_id || !p->parent_id[0] || p->archived) {
            cl_set_str(&p->parent_id, NULL);
            cl_set_str(&p->relation, NULL);
            continue;
        }
        if (strcmp(p->parent_id, p->id) == 0) {
            cl_set_str(&p->parent_id, NULL);
            cl_set_str(&p->relation, NULL);
            continue;
        }
        bool found_parent = false;
        for (size_t j = 0; j < snap->placement_count; j++) {
            if (strcmp(snap->placements[j].id, p->parent_id) == 0 && !snap->placements[j].archived) {
                found_parent = true;
                break;
            }
        }
        if (!found_parent) {
            cl_set_str(&p->parent_id, NULL);
            cl_set_str(&p->relation, NULL);
        }
    }
    /* Cycle detection (max chain depth 128) */
    for (size_t i = 0; i < snap->placement_count; i++) {
        const char *cur = snap->placements[i].id;
        const char *visited[129];
        size_t vcnt = 0;
        bool cycle = false;
        while (cur && cur[0]) {
            if (vcnt >= 128u) { cycle = true; break; }
            for (size_t k = 0; k < vcnt; k++) {
                if (strcmp(visited[k], cur) == 0) { cycle = true; break; }
            }
            if (cycle) break;
            visited[vcnt++] = cur;
            const char *next = NULL;
            for (size_t j = 0; j < snap->placement_count; j++) {
                if (strcmp(snap->placements[j].id, cur) == 0) {
                    next = snap->placements[j].parent_id;
                    break;
                }
            }
            cur = next;
        }
        if (cycle) {
            cl_set_str(&snap->placements[i].parent_id, NULL);
            cl_set_str(&snap->placements[i].relation, NULL);
        }
    }
}

static uint64_t cl_fnv1a_step(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t cl_fnv1a_u64(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        h ^= (v >> (i * 8)) & 0xffULL;
        h *= 1099511628211ULL;
    }
    return h;
}

static void cl_stamp_mix(uint64_t *sum, uint64_t *xacc, size_t *cnt,
                         const char *path, const struct stat *st) {
    uint64_t h = 14695981039346656037ULL;
    h = cl_fnv1a_step(h, path, strlen(path));
    h = cl_fnv1a_u64(h, (uint64_t)STAT_MTIME_SEC(*st));
    h = cl_fnv1a_u64(h, (uint64_t)STAT_MTIME_NSEC(*st));
    h = cl_fnv1a_u64(h, (uint64_t)st->st_size);
    *sum += h;
    *xacc ^= (h * 0x9e3779b97f4a7c15ULL);
    (*cnt)++;
}

static void cl_desktop_org_stamp(const char *home_dir, uint64_t *out_hash, size_t *out_count) {
    uint64_t sum = 0, xacc = 0;
    size_t cnt = 0;
    char root[PATH_MAX];
    snprintf(root, sizeof(root), "%s/Library/Application Support/Claude/claude-code-sessions", home_dir);
    struct stat st;
    memset(&st, 0, sizeof(st));
    if (stat(root, &st) == 0) {
        cl_stamp_mix(&sum, &xacc, &cnt, root, &st);
        DIR *d1 = opendir(root);
        if (d1) {
            struct dirent *e1;
            while ((e1 = readdir(d1)) != NULL) {
                if (!cl_is_uuid36(e1->d_name)) continue;
                char p1[PATH_MAX];
                snprintf(p1, sizeof(p1), "%s/%s", root, e1->d_name);
                DIR *d2 = opendir(p1);
                if (!d2) continue;
                struct dirent *e2;
                while ((e2 = readdir(d2)) != NULL) {
                    if (!cl_is_uuid36(e2->d_name)) continue;
                    char p2[PATH_MAX];
                    snprintf(p2, sizeof(p2), "%s/%s", p1, e2->d_name);
                    if (stat(p2, &st) == 0) cl_stamp_mix(&sum, &xacc, &cnt, p2, &st);
                    DIR *d3 = opendir(p2);
                    if (!d3) continue;
                    struct dirent *e3;
                    while ((e3 = readdir(d3)) != NULL) {
                        const char *fn = e3->d_name;
                        size_t flen = strlen(fn);
                        bool is_local = (flen == 47 && strncmp(fn, "local_", 6) == 0 &&
                                         strcmp(fn + flen - 5, ".json") == 0);
                        bool is_del = (flen == 44 && strncmp(fn, "deleted_", 8) == 0);
                        if (!is_local && !is_del) continue;
                        char fpath[PATH_MAX];
                        snprintf(fpath, sizeof(fpath), "%s/%s", p2, fn);
                        if (lstat(fpath, &st) == 0) {
                            cl_stamp_mix(&sum, &xacc, &cnt, fpath, &st);
                        }
                    }
                    closedir(d3);
                }
                closedir(d2);
            }
            closedir(d1);
        }
    }

    char store[PATH_MAX];
    snprintf(store, sizeof(store), "%s/Library/Application Support/Claude/Local Storage/leveldb", home_dir);
    if (stat(store, &st) == 0) {
        cl_stamp_mix(&sum, &xacc, &cnt, store, &st);
        DIR *sd = opendir(store);
        if (sd) {
            struct dirent *se;
            while ((se = readdir(sd)) != NULL) {
                const char *fn = se->d_name;
                size_t flen = strlen(fn);
                bool want = (strcmp(fn, "CURRENT") == 0 ||
                             strncmp(fn, "MANIFEST-", 9) == 0 ||
                             (flen > 4 && strcmp(fn + flen - 4, ".ldb") == 0) ||
                             (flen > 4 && strcmp(fn + flen - 4, ".sst") == 0) ||
                             (flen > 4 && strcmp(fn + flen - 4, ".log") == 0));
                if (!want) continue;
                char fpath[PATH_MAX];
                snprintf(fpath, sizeof(fpath), "%s/%s", store, fn);
                if (stat(fpath, &st) == 0) {
                    cl_stamp_mix(&sum, &xacc, &cnt, fpath, &st);
                }
            }
            closedir(sd);
        }
    }
    *out_hash = sum ^ (xacc << 1 | xacc >> 63);
    *out_count = cnt;
}

static void cl_load_desktop_org(const char *home_dir, ClaudeOrgSnapshot *out_snap) {
    memset(out_snap, 0, sizeof(*out_snap));
    char root[PATH_MAX];
    snprintf(root, sizeof(root), "%s/Library/Application Support/Claude/claude-code-sessions", home_dir);
    DIR *d1 = opendir(root);
    if (!d1) return;

    OrgPlacement *list = NULL;
    size_t count = 0, cap = 0;
    size_t total_read = 0;
    struct dirent *e1;
    while ((e1 = readdir(d1)) != NULL) {
        if (!cl_is_uuid36(e1->d_name)) continue;
        char p1[PATH_MAX];
        snprintf(p1, sizeof(p1), "%s/%s", root, e1->d_name);
        DIR *d2 = opendir(p1);
        if (!d2) continue;
        struct dirent *e2;
        while ((e2 = readdir(d2)) != NULL) {
            if (!cl_is_uuid36(e2->d_name)) continue;
            char p2[PATH_MAX];
            snprintf(p2, sizeof(p2), "%s/%s", p1, e2->d_name);
            DIR *d3 = opendir(p2);
            if (!d3) continue;
            struct dirent *e3;
            while ((e3 = readdir(d3)) != NULL) {
                const char *fn = e3->d_name;
                size_t flen = strlen(fn);
                if (flen != 47 || strncmp(fn, "local_", 6) != 0 || strcmp(fn + flen - 5, ".json") != 0) {
                    continue;
                }
                char sid_no_prefix[37];
                memcpy(sid_no_prefix, fn + 6, 36);
                sid_no_prefix[36] = '\0';
                if (!cl_is_uuid36(sid_no_prefix)) continue;

                char tomb[PATH_MAX];
                snprintf(tomb, sizeof(tomb), "%s/deleted_%s", p2, sid_no_prefix);
                struct stat tst;
                if (lstat(tomb, &tst) == 0) continue;

                char fpath[PATH_MAX];
                snprintf(fpath, sizeof(fpath), "%s/%s", p2, fn);
                uint8_t *raw = NULL;
                size_t rlen = 0;
                if (!read_file_bounded(fpath, ORG_FILE_LIMIT, &raw, &rlen)) continue;
                total_read += rlen;
                if (total_read > ORG_STORE_LIMIT) {
                    free(raw);
                    break;
                }
                yyjson_doc *doc = yyjson_read((const char *)raw, rlen, 0);
                free(raw);
                if (!doc) continue;
                yyjson_val *r = yyjson_doc_get_root(doc);
                const char *cli = cl_jstr(r, "cliSessionId");
                const char *sess = cl_jstr(r, "sessionId");
                if (cl_is_uuid36(cli) && strncmp(sess, "local_", 6) == 0 &&
                    strncmp(sess, fn, 42) == 0) {
                    if (count >= cap) {
                        size_t ncap = cap ? cap * 2 : 64;
                        OrgPlacement *nl = (OrgPlacement *)realloc(list, ncap * sizeof(OrgPlacement));
                        if (!nl) {
                            yyjson_doc_free(doc);
                            break;
                        }
                        list = nl;
                        cap = ncap;
                    }
                    OrgPlacement *op = &list[count++];
                    memset(op, 0, sizeof(*op));
                    op->cli_id = cl_strdup(cli);
                    op->session_id = cl_strdup(sess);
                    char sc[96];
                    snprintf(sc, sizeof(sc), "%s/%s", e1->d_name, e2->d_name);
                    op->scope = cl_strdup(sc);
                    const char *t = cl_jstr(r, "title");
                    if (t[0]) op->title = cl_strdup(t);
                    op->archived = cl_jbool(r, "isArchived");
                    op->detached = cl_jbool(r, "lineageDetached");
                    yyjson_val *bids = yyjson_obj_get(r, "bridgeSessionIds");
                    if (bids && yyjson_is_arr(bids) && yyjson_arr_size(bids) <= 1000u) {
                        size_t bc = yyjson_arr_size(bids);
                        if (bc > 0) {
                            op->bridge_ids = (char **)calloc(bc, sizeof(char *));
                            if (op->bridge_ids) {
                                size_t bi, bmax;
                                yyjson_val *bv;
                                yyjson_arr_foreach(bids, bi, bmax, bv) {
                                    if (yyjson_is_str(bv) && cl_org_valid_id(yyjson_get_str(bv))) {
                                        op->bridge_ids[op->bridge_count++] = cl_strdup(yyjson_get_str(bv));
                                    }
                                }
                            }
                        }
                    }
                    if (!op->detached) {
                        yyjson_val *lin = yyjson_obj_get(r, "lineage");
                        yyjson_val *spw = yyjson_obj_get(r, "spawnedFrom");
                        const char *fk = cl_jstr(r, "forkedFromSessionId");
                        if (lin && yyjson_is_obj(lin) && cl_jstr(lin, "sessionId")[0]) {
                            op->parent_session_id = cl_strdup(cl_jstr(lin, "sessionId"));
                            const char *lk = cl_jstr(lin, "kind");
                            op->relation = cl_strdup(
                                (strcmp(lk, "fork") == 0 || strcmp(lk, "user_fork") == 0)
                                    ? "fork" : "delegated");
                        } else if (spw && yyjson_is_obj(spw) && cl_jstr(spw, "sessionId")[0] &&
                                   yyjson_is_null(yyjson_obj_get(spw, "deletedParent"))) {
                            op->parent_session_id = cl_strdup(cl_jstr(spw, "sessionId"));
                            bool uf = cl_jbool(spw, "userFork");
                            op->relation = cl_strdup(
                                (uf || strcmp(fk, op->parent_session_id) == 0) ? "fork" : "delegated");
                        } else if (fk[0]) {
                            op->parent_session_id = cl_strdup(fk);
                            op->relation = cl_strdup("fork");
                        }
                    }
                }
                yyjson_doc_free(doc);
            }
            closedir(d3);
        }
        closedir(d2);
    }
    closedir(d1);

    /* Mark ambiguous cli_id duplicates and resolve parent_session_id -> parent_cli_id */
    for (size_t i = 0; i < count; i++) {
        for (size_t j = i + 1; j < count; j++) {
            if (strcmp(list[i].cli_id, list[j].cli_id) == 0) {
                list[i].ambiguous = true;
                list[j].ambiguous = true;
            }
        }
    }
    for (size_t i = 0; i < count; i++) {
        if (list[i].ambiguous || !list[i].parent_session_id) continue;
        for (size_t j = 0; j < count; j++) {
            if (!list[j].ambiguous && !list[j].archived &&
                strcmp(list[j].scope, list[i].scope) == 0 &&
                strcmp(list[j].session_id, list[i].parent_session_id) == 0) {
                list[i].parent_cli_id = cl_strdup(list[j].cli_id);
                break;
            }
        }
    }

    /* Populate placements and member lookup map */
    if (count > 0) {
        out_snap->placements = (ClaudeOrgPlacement *)calloc(count, sizeof(ClaudeOrgPlacement));
    }
    OrgMemberMapEntry *bmap = NULL;
    size_t bmap_count = 0, bmap_cap = 0;

    for (size_t i = 0; i < count; i++) {
        if (list[i].ambiguous) continue;
        if (out_snap->placements) {
            ClaudeOrgPlacement *pl = &out_snap->placements[out_snap->placement_count++];
            pl->id = cl_strdup(list[i].cli_id);
            pl->display_title = cl_strdup(list[i].title);
            pl->parent_id = cl_strdup(list[i].parent_cli_id);
            pl->relation = cl_strdup(list[i].relation);
            pl->archived = list[i].archived;
            pl->detached = list[i].detached;
        }
        if (list[i].archived) continue;

        /* Map scope/code:<sessionId> and scope/code:<bridgeId> -> cli_id */
        size_t keys_n = 1u + list[i].bridge_count;
        for (size_t k = 0; k < keys_n; k++) {
            const char *id_part = (k == 0) ? list[i].session_id : list[i].bridge_ids[k - 1];
            char mkey[512];
            snprintf(mkey, sizeof(mkey), "%s/code:%s", list[i].scope, id_part);
            bool found_m = false;
            for (size_t b = 0; b < bmap_count; b++) {
                if (strcmp(bmap[b].key, mkey) == 0) {
                    if (strcmp(bmap[b].cli_id, list[i].cli_id) != 0) {
                        cl_set_str(&bmap[b].cli_id, "!ambiguous");
                    }
                    found_m = true;
                    break;
                }
            }
            if (!found_m) {
                if (bmap_count >= bmap_cap) {
                    size_t ncap = bmap_cap ? bmap_cap * 2 : 64;
                    OrgMemberMapEntry *nb = (OrgMemberMapEntry *)realloc(
                        bmap, ncap * sizeof(OrgMemberMapEntry));
                    if (!nb) break;
                    bmap = nb;
                    bmap_cap = ncap;
                }
                bmap[bmap_count].key = cl_strdup(mkey);
                bmap[bmap_count].cli_id = cl_strdup(list[i].cli_id);
                bmap_count++;
            }
        }
    }

    /* Read LevelDB dframe-store for sidebar groups */
    char *sb_json = NULL;
    size_t sb_len = 0;
    if (count > 0 && cl_read_claude_sidebar_store(home_dir, &sb_json, &sb_len) && sb_json && sb_len > 0) {
        yyjson_doc *sdoc = yyjson_read(sb_json, sb_len, 0);
        if (sdoc) {
            yyjson_val *sr = yyjson_doc_get_root(sdoc);
            yyjson_val *st = sr ? yyjson_obj_get(sr, "state") : NULL;
            yyjson_val *cur_scopes = st ? yyjson_obj_get(st, "codeSidebarByScope") : NULL;
            yyjson_val *leg_scopes = st ? yyjson_obj_get(st, "customGroupsByScope") : NULL;

            if (cur_scopes && yyjson_is_obj(cur_scopes) && yyjson_obj_size(cur_scopes) <= 1000u) {
                size_t si, smax;
                yyjson_val *sk, *sv;
                yyjson_obj_foreach(cur_scopes, si, smax, sk, sv) {
                    const char *scope = yyjson_get_str(sk);
                    bool known_sc = false;
                    for (size_t i = 0; i < count; i++) {
                        if (!list[i].ambiguous && strcmp(list[i].scope, scope) == 0) {
                            known_sc = true;
                            break;
                        }
                    }
                    if (!known_sc || !yyjson_is_obj(sv)) continue;
                    yyjson_val *secs = yyjson_obj_get(sv, "sections");
                    if (!secs || !yyjson_is_arr(secs) || yyjson_arr_size(secs) > 1000u) continue;
                    size_t ei, emax;
                    yyjson_val *sec;
                    yyjson_arr_foreach(secs, ei, emax, sec) {
                        if (!yyjson_is_obj(sec)) continue;
                        int64_t ord = 0;
                        (void)cl_jnum(sec, "order", &ord);
                        size_t mc = 0;
                        char **mems = NULL;
                        yyjson_val *marr = yyjson_obj_get(sec, "members");
                        if (marr && yyjson_is_arr(marr) && yyjson_arr_size(marr) <= ORG_ROW_LIMIT) {
                            size_t mn = yyjson_arr_size(marr);
                            mems = mn > 0 ? (char **)calloc(mn, sizeof(char *)) : NULL;
                            if (mems) {
                                size_t mi, mmax;
                                yyjson_val *mv;
                                yyjson_arr_foreach(marr, mi, mmax, mv) {
                                    if (yyjson_is_str(mv)) mems[mc++] = cl_strdup(yyjson_get_str(mv));
                                }
                            }
                        }
                        cl_org_apply_section(out_snap, scope,
                                             cl_jstr(sec, "id"), cl_jstr(sec, "name"),
                                             cl_jstr(sec, "kind"), (int)ord,
                                             mems, mc, bmap, bmap_count);
                        for (size_t m = 0; m < mc; m++) free(mems[m]);
                        free(mems);
                    }
                }
            }

            if (leg_scopes && yyjson_is_obj(leg_scopes) && yyjson_obj_size(leg_scopes) <= 1000u) {
                size_t si, smax;
                yyjson_val *sk, *sv;
                yyjson_obj_foreach(leg_scopes, si, smax, sk, sv) {
                    const char *scope = yyjson_get_str(sk);
                    if (cur_scopes && yyjson_is_obj(cur_scopes) && yyjson_obj_get(cur_scopes, scope)) {
                        continue;
                    }
                    bool known_sc = false;
                    for (size_t i = 0; i < count; i++) {
                        if (!list[i].ambiguous && strcmp(list[i].scope, scope) == 0) {
                            known_sc = true;
                            break;
                        }
                    }
                    if (!known_sc || !yyjson_is_obj(sv)) continue;
                    yyjson_val *grps = yyjson_obj_get(sv, "groups");
                    yyjson_val *asgn = yyjson_obj_get(sv, "assignments");
                    if (!grps || !yyjson_is_arr(grps) || yyjson_arr_size(grps) > 1000u) continue;
                    if (asgn && yyjson_is_obj(asgn) && yyjson_obj_size(asgn) > ORG_ROW_LIMIT) continue;

                    size_t gi, gmax;
                    yyjson_val *gv;
                    yyjson_arr_foreach(grps, gi, gmax, gv) {
                        if (!yyjson_is_obj(gv)) continue;
                        const char *lgid = cl_jstr(gv, "id");
                        const char *lgname = cl_jstr(gv, "name");
                        char **mems = NULL;
                        size_t mc = 0, mcap = 0;
                        if (asgn && yyjson_is_obj(asgn)) {
                            size_t ai, amax;
                            yyjson_val *ak, *av;
                            yyjson_obj_foreach(asgn, ai, amax, ak, av) {
                                if (yyjson_is_str(av) && strcmp(yyjson_get_str(av), lgid) == 0) {
                                    if (mc >= mcap) {
                                        size_t ncap = mcap ? mcap * 2 : 16;
                                        char **nm = (char **)realloc(mems, ncap * sizeof(char *));
                                        if (!nm) break;
                                        mems = nm;
                                        mcap = ncap;
                                    }
                                    mems[mc++] = cl_strdup(yyjson_get_str(ak));
                                }
                            }
                        }
                        if (mc > 1) qsort(mems, mc, sizeof(char *), cl_cstr_cmp);
                        cl_org_apply_section(out_snap, scope, lgid, lgname, "manual", (int)gi,
                                             mems, mc, bmap, bmap_count);
                        for (size_t m = 0; m < mc; m++) free(mems[m]);
                        free(mems);
                    }
                }
            }
            yyjson_doc_free(sdoc);
        }
    }
    free(sb_json);

    cl_normalize_org_snapshot(out_snap);

    for (size_t b = 0; b < bmap_count; b++) {
        free(bmap[b].key);
        free(bmap[b].cli_id);
    }
    free(bmap);

    for (size_t i = 0; i < count; i++) {
        free(list[i].cli_id);
        free(list[i].session_id);
        free(list[i].scope);
        free(list[i].title);
        free(list[i].parent_session_id);
        free(list[i].parent_cli_id);
        free(list[i].relation);
        for (size_t j = 0; j < list[i].bridge_count; j++) free(list[i].bridge_ids[j]);
        free(list[i].bridge_ids);
    }
    free(list);
}

/* Compute organizationMembers + addOrganizationParents closure for op: "group" */
static bool cl_org_group_member_ids(const ClaudeOrgSnapshot *snap, const char *group_id,
                                    char ***out_ids, size_t *out_count) {
    *out_ids = NULL;
    *out_count = 0;
    if (!snap || !group_id || !group_id[0]) return false;
    bool group_exists = false;
    for (size_t i = 0; i < snap->group_count; i++) {
        if (snap->groups[i].id && strcmp(snap->groups[i].id, group_id) == 0) {
            group_exists = true;
            break;
        }
    }
    if (!group_exists) return false;
    if (snap->placement_count == 0) return true;

    bool *in_set = (bool *)calloc(snap->placement_count, sizeof(bool));
    if (!in_set) return false;

    for (size_t i = 0; i < snap->placement_count; i++) {
        const ClaudeOrgPlacement *p = &snap->placements[i];
        if (p->archived || (p->relation && strcmp(p->relation, "subagent") == 0)) continue;
        for (size_t g = 0; g < p->group_id_count; g++) {
            if (strcmp(p->group_ids[g], group_id) == 0) {
                in_set[i] = true;
                break;
            }
        }
    }

    /* Children inherit parent's membership (up to 32 passes) */
    for (int pass = 0; pass < 32; pass++) {
        bool changed = false;
        for (size_t i = 0; i < snap->placement_count; i++) {
            const ClaudeOrgPlacement *p = &snap->placements[i];
            if (in_set[i] || p->archived || !p->parent_id || !p->parent_id[0] ||
                (p->relation && strcmp(p->relation, "subagent") == 0)) {
                continue;
            }
            for (size_t j = 0; j < snap->placement_count; j++) {
                if (in_set[j] && strcmp(snap->placements[j].id, p->parent_id) == 0) {
                    in_set[i] = true;
                    changed = true;
                    break;
                }
            }
        }
        if (!changed) break;
    }

    /* addOrganizationParents (up to 32 passes) */
    for (int pass = 0; pass < 32; pass++) {
        bool changed = false;
        for (size_t i = 0; i < snap->placement_count; i++) {
            if (!in_set[i]) continue;
            const char *pid = snap->placements[i].parent_id;
            if (!pid || !pid[0]) continue;
            for (size_t j = 0; j < snap->placement_count; j++) {
                if (!in_set[j] && strcmp(snap->placements[j].id, pid) == 0 &&
                    !snap->placements[j].archived &&
                    !(snap->placements[j].relation && strcmp(snap->placements[j].relation, "subagent") == 0)) {
                    in_set[j] = true;
                    changed = true;
                    break;
                }
            }
        }
        if (!changed) break;
    }

    size_t cnt = 0;
    for (size_t i = 0; i < snap->placement_count; i++) {
        if (in_set[i]) cnt++;
    }
    if (cnt > 0) {
        char **ids = (char **)calloc(cnt, sizeof(char *));
        if (ids) {
            size_t pos = 0;
            for (size_t i = 0; i < snap->placement_count; i++) {
                if (in_set[i]) ids[pos++] = cl_strdup(snap->placements[i].id);
            }
            *out_ids = ids;
            *out_count = pos;
        }
    }
    free(in_set);
    return true;
}

/* --- Fast subagent file count helper --- */

static int cl_count_subagents_dir(const char *dir, int depth) {
    if (!dir || !dir[0] || depth > 4) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int total = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.') continue;
        char full[PATH_MAX];
        int nw = snprintf(full, sizeof(full), "%s/%s", dir, name);
        if (nw <= 0 || (size_t)nw >= sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0 || S_ISLNK(st.st_mode)) continue;
        if (S_ISDIR(st.st_mode)) {
            total += cl_count_subagents_dir(full, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            size_t nlen = strlen(name);
            if (nlen > 12 && strncmp(name, "agent-", 6) == 0 && strcmp(name + nlen - 6, ".jsonl") == 0) {
                total++;
            }
        }
    }
    closedir(d);
    return total;
}

static bool cl_subagents_dir_stat(const char *session_jsonl, char out_dir[PATH_MAX],
                                  int64_t *out_sec, int64_t *out_nsec) {
    *out_sec = 0;
    *out_nsec = 0;
    out_dir[0] = '\0';
    if (!session_jsonl) return false;
    size_t plen = strlen(session_jsonl);
    if (plen <= 6) return false;
    int nw = snprintf(out_dir, PATH_MAX, "%.*s/subagents", (int)(plen - 6), session_jsonl);
    if (nw <= 0 || (size_t)nw >= PATH_MAX) {
        out_dir[0] = '\0';
        return false;
    }
    struct stat st;
    if (stat(out_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    *out_sec = STAT_MTIME_SEC(st);
    *out_nsec = STAT_MTIME_NSEC(st);
    return true;
}

static int cl_count_subagent_files(const char *session_jsonl,
                                   int64_t *out_sec, int64_t *out_nsec) {
    char sub_dir[PATH_MAX];
    if (!cl_subagents_dir_stat(session_jsonl, sub_dir, out_sec, out_nsec)) {
        return 0;
    }
    return cl_count_subagents_dir(sub_dir, 0);
}

/* --- Parallel session list refresh --- */

typedef struct SessionScanJob {
    char id[37];
    char path[PATH_MAX];
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t size;
    int64_t sub_mtime_sec;
    int64_t sub_mtime_nsec;
    bool reuse;
    ClaudeEntry parsed;
    bool ok;
} SessionScanJob;

typedef struct SessionScanPool {
    SessionScanJob *jobs;
    size_t count;
    const char *home_dir;
    pthread_mutex_t mu;
    size_t next_idx;
} SessionScanPool;

static void *cl_scan_worker(void *arg) {
    SessionScanPool *pool = (SessionScanPool *)arg;
    for (;;) {
        pthread_mutex_lock(&pool->mu);
        size_t i = pool->next_idx;
        while (i < pool->count && pool->jobs[i].reuse) i++;
        if (i < pool->count) pool->next_idx = i + 1;
        else pool->next_idx = pool->count;
        pthread_mutex_unlock(&pool->mu);
        if (i >= pool->count) break;

        SessionScanJob *job = &pool->jobs[i];
        CtTranscript *v = ct_read_file(job->path, 1, 128 * 1024, false, pool->home_dir);
        if (!v) continue;

        ClaudeEntry *e = &job->parsed;
        memset(e, 0, sizeof(*e));
        e->id = cl_strdup(job->id);
        e->path = cl_strdup(job->path);
        e->mtime_sec = job->mtime_sec;
        e->mtime_nsec = job->mtime_nsec;
        e->size = job->size;
        ct_meta_copy(&e->meta, &v->meta);

        e->info.id = cl_strdup(job->id);
        e->info.provider = cl_strdup("claude");
        e->info.title = ct_clip_plain(v->meta.title ? v->meta.title : "", 120);
        e->info.preview = ct_clip_plain(v->first ? v->first : "", 160);
        e->info.cwd = cl_strdup(v->meta.cwd ? v->meta.cwd : "");
        e->info.model = cl_strdup(v->meta.model ? v->meta.model : "");
        e->info.effort = cl_strdup(v->meta.effort ? v->meta.effort : "");
        e->info.recency = job->mtime_sec * 1000LL + job->mtime_nsec / 1000000LL;
        e->info.branch = cl_strdup(v->meta.branch ? v->meta.branch : "");
        e->info.source = cl_strdup("claude");
        e->info.origin = cl_strdup((v->origin && v->origin[0]) ? v->origin : "app");
        e->info.subagent_count = cl_count_subagent_files(job->path, &e->sub_mtime_sec, &e->sub_mtime_nsec);
        if (v->parent_id && v->parent_id[0]) {
            e->info.parent_id = cl_strdup(v->parent_id);
            e->info.relation = cl_strdup("fork");
        }
        if (v->turn_count > 0) {
            const CtTurn *last_t = &v->turns[v->turn_count - 1];
            for (size_t k = 0; k < last_t->item_count; k++) {
                if (last_t->items[k].k && strcmp(last_t->items[k].k, "assistant") == 0) {
                    free(e->info.last_msg);
                    e->info.last_msg = ct_clip_plain(
                        last_t->items[k].text ? last_t->items[k].text : "", 160);
                }
            }
        }
        ct_free(v);
        job->ok = true;
    }
    return NULL;
}

static int cl_thread_cmp_recency(const void *a, const void *b) {
    const ClaudeThreadInfo *ta = (const ClaudeThreadInfo *)a;
    const ClaudeThreadInfo *tb = (const ClaudeThreadInfo *)b;
    if (ta->recency != tb->recency) return ta->recency > tb->recency ? -1 : 1;
    return strcmp(ta->id ? ta->id : "", tb->id ? tb->id : "");
}

static void cl_refresh_list_impl(ClaudeManager *cm, bool from_bg_tick) {
    if (!cm) return;
    pthread_mutex_lock(&cm->refresh_mu);

    uint64_t cur_org_hash = 0;
    size_t cur_org_cnt = 0;
    cl_desktop_org_stamp(cm->home_dir, &cur_org_hash, &cur_org_cnt);
    bool org_changed = (!cm->org_stamp_valid ||
                        cur_org_hash != cm->org_stamp_hash ||
                        cur_org_cnt != cm->org_stamp_count);

    SessionScanJob *jobs = NULL;
    size_t job_count = 0, job_cap = 0;

    DIR *root_d = opendir(cm->root_dir);
    if (root_d) {
        struct dirent *proj;
        while ((proj = readdir(root_d)) != NULL) {
            if (proj->d_name[0] == '.') continue;
            char pdir[PATH_MAX];
            int pn = snprintf(pdir, sizeof(pdir), "%s/%s", cm->root_dir, proj->d_name);
            if (pn <= 0 || (size_t)pn >= sizeof(pdir)) continue;
            DIR *sub = opendir(pdir);
            if (!sub) continue;
            struct dirent *ent;
            while ((ent = readdir(sub)) != NULL) {
                const char *fn = ent->d_name;
                size_t flen = strlen(fn);
                if (flen != 42 || strcmp(fn + 36, ".jsonl") != 0) continue;
                char id[37];
                memcpy(id, fn, 36);
                id[36] = '\0';
                if (!cl_is_uuid36(id)) continue;
                char fpath[PATH_MAX];
                int fn_w = snprintf(fpath, sizeof(fpath), "%s/%s", pdir, fn);
                if (fn_w <= 0 || (size_t)fn_w >= sizeof(fpath)) continue;
                struct stat st;
                if (stat(fpath, &st) != 0 || !S_ISREG(st.st_mode)) continue;

                if (job_count >= job_cap) {
                    size_t ncap = job_cap ? job_cap * 2 : 128;
                    SessionScanJob *nj = (SessionScanJob *)realloc(jobs, ncap * sizeof(SessionScanJob));
                    if (!nj) break;
                    jobs = nj;
                    job_cap = ncap;
                }
                SessionScanJob *j = &jobs[job_count++];
                memset(j, 0, sizeof(*j));
                memcpy(j->id, id, 37);
                snprintf(j->path, sizeof(j->path), "%s", fpath);
                j->mtime_sec = STAT_MTIME_SEC(st);
                j->mtime_nsec = STAT_MTIME_NSEC(st);
                j->size = (int64_t)st.st_size;
            }
            closedir(sub);
        }
        closedir(root_d);
    }

    /* Zero-alloc idle fast path for background ticks when nothing on disk or in state changed */
    bool was_dirty = atomic_exchange(&cm->list_dirty, false);
    if (from_bg_tick && !was_dirty && !org_changed) {
        bool can_skip = false;
        pthread_mutex_lock(&cm->mu);
        if (cm->last_list_json != NULL && cm->run_count == 0 && job_count == cm->entry_count) {
            can_skip = true;
            for (size_t i = 0; i < job_count; i++) {
                bool hit = false;
                for (size_t k = 0; k < cm->entry_count; k++) {
                    const ClaudeEntry *old = &cm->entries[k];
                    if (strcmp(old->id, jobs[i].id) == 0 &&
                        old->mtime_sec == jobs[i].mtime_sec &&
                        old->mtime_nsec == jobs[i].mtime_nsec &&
                        old->size == jobs[i].size) {
                        char sub_dir[PATH_MAX];
                        int64_t ssec = 0, snsec = 0;
                        (void)cl_subagents_dir_stat(jobs[i].path, sub_dir, &ssec, &snsec);
                        if (ssec == old->sub_mtime_sec && snsec == old->sub_mtime_nsec) {
                            hit = true;
                        }
                        break;
                    }
                }
                if (!hit) {
                    can_skip = false;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&cm->mu);
        if (can_skip) {
            free(jobs);
            pthread_mutex_unlock(&cm->refresh_mu);
            return;
        }
    }

    /* Check cache for unchanged files */
    size_t to_parse = 0;
    pthread_mutex_lock(&cm->mu);
    for (size_t i = 0; i < job_count; i++) {
        for (size_t k = 0; k < cm->entry_count; k++) {
            const ClaudeEntry *old = &cm->entries[k];
            if (strcmp(old->id, jobs[i].id) == 0 &&
                old->mtime_sec == jobs[i].mtime_sec &&
                old->mtime_nsec == jobs[i].mtime_nsec &&
                old->size == jobs[i].size) {
                jobs[i].reuse = true;
                jobs[i].ok = true;
                jobs[i].parsed.id = cl_strdup(old->id);
                jobs[i].parsed.path = cl_strdup(old->path);
                jobs[i].parsed.mtime_sec = old->mtime_sec;
                jobs[i].parsed.mtime_nsec = old->mtime_nsec;
                jobs[i].parsed.size = old->size;
                jobs[i].parsed.sub_mtime_sec = old->sub_mtime_sec;
                jobs[i].parsed.sub_mtime_nsec = old->sub_mtime_nsec;
                cl_thread_info_copy(&jobs[i].parsed.info, &old->info);
                ct_meta_copy(&jobs[i].parsed.meta, &old->meta);
                break;
            }
        }
        if (!jobs[i].reuse) to_parse++;
    }
    pthread_mutex_unlock(&cm->mu);

    /* Refresh subagent counts for reused entries whose subagents dir changed */
    for (size_t i = 0; i < job_count; i++) {
        if (!jobs[i].reuse) continue;
        char sub_dir[PATH_MAX];
        int64_t ssec = 0, snsec = 0;
        bool has_sub = cl_subagents_dir_stat(jobs[i].path, sub_dir, &ssec, &snsec);
        if (ssec != jobs[i].parsed.sub_mtime_sec || snsec != jobs[i].parsed.sub_mtime_nsec) {
            jobs[i].parsed.sub_mtime_sec = ssec;
            jobs[i].parsed.sub_mtime_nsec = snsec;
            jobs[i].parsed.info.subagent_count = has_sub ? cl_count_subagents_dir(sub_dir, 0) : 0;
        }
    }

    /* Parallel parse for new/modified session transcripts */
    if (to_parse > 0) {
        SessionScanPool pool;
        pool.jobs = jobs;
        pool.count = job_count;
        pool.home_dir = cm->home_dir;
        pool.next_idx = 0;
        pthread_mutex_init(&pool.mu, NULL);
        size_t nthreads = to_parse < CLAUDE_SCAN_THREADS ? to_parse : CLAUDE_SCAN_THREADS;
        if (nthreads <= 1) {
            cl_scan_worker(&pool);
        } else {
            pthread_t tids[CLAUDE_SCAN_THREADS];
            size_t started = 0;
            for (size_t t = 0; t < nthreads; t++) {
                if (pthread_create(&tids[started], NULL, cl_scan_worker, &pool) == 0) started++;
            }
            if (started == 0) cl_scan_worker(&pool);
            for (size_t t = 0; t < started; t++) pthread_join(tids[t], NULL);
        }
        pthread_mutex_destroy(&pool.mu);
    }

    /* Install new entries snapshot and copy active + runs snapshots */
    ClaudeEntry *next_entries = NULL;
    size_t next_count = 0;
    if (job_count > 0) {
        next_entries = (ClaudeEntry *)calloc(job_count, sizeof(ClaudeEntry));
        if (next_entries) {
            for (size_t i = 0; i < job_count; i++) {
                if (jobs[i].ok) {
                    next_entries[next_count++] = jobs[i].parsed;
                    memset(&jobs[i].parsed, 0, sizeof(ClaudeEntry));
                }
            }
        }
    }
    free(jobs);

    ClaudeOrgSnapshot org_snap;
    memset(&org_snap, 0, sizeof(org_snap));
    if (org_changed) {
        cl_load_desktop_org(cm->home_dir, &org_snap);
        cm->org_stamp_hash = cur_org_hash;
        cm->org_stamp_count = cur_org_cnt;
        cm->org_stamp_valid = true;
    }

    pthread_mutex_lock(&cm->mu);
    for (size_t i = 0; i < cm->entry_count; i++) cl_entry_free(&cm->entries[i]);
    free(cm->entries);
    cm->entries = next_entries;
    cm->entry_count = next_count;
    cm->entry_cap = job_count;

    if (org_changed) {
        cl_org_snapshot_free(&cm->org_state);
        cm->org_state = org_snap;
    }

    ClaudeThreadInfo *list = (ClaudeThreadInfo *)calloc(next_count + cm->run_count + 1, sizeof(ClaudeThreadInfo));
    size_t list_count = 0;

    for (size_t i = 0; i < cm->entry_count; i++) {
        const ClaudeEntry *e = &cm->entries[i];
        bool archived = false;
        const ClaudePref *pref = NULL;
        for (size_t p = 0; p < cm->pref_count; p++) {
            if (cm->prefs[p].id && strcmp(cm->prefs[p].id, e->id) == 0) {
                pref = &cm->prefs[p];
                archived = pref->archived;
                break;
            }
        }
        if (archived) continue;

        ClaudeThreadInfo *ti = &list[list_count++];
        cl_thread_info_copy(ti, &e->info);

        /* Active external state (from native registry + agents --json) */
        for (size_t a = 0; a < cm->active_count; a++) {
            if (cm->active[a].session_id && strcmp(cm->active[a].session_id, e->id) == 0) {
                ti->running = cl_state_is_running(cm->active[a].state);
                ti->attention = cl_state_is_blocked(cm->active[a].state);
                ti->active = true;
                break;
            }
        }
        /* Live managed run state */
        ClaudeRun *run = cl_find_run_locked(cm, e->id);
        if (run) {
            pthread_mutex_lock(&run->mu);
            ti->running = run->running;
            ti->attention = (run->perm_count > 0);
            ti->live = true;
            ti->turn_at = run->view->meta.turn_at;
            pthread_mutex_unlock(&run->mu);
        }

        /* Apply desktop org + sidebar groups + local preferences */
        bool detached = false;
        for (size_t o = 0; o < cm->org_state.placement_count; o++) {
            const ClaudeOrgPlacement *pl = &cm->org_state.placements[o];
            if (pl->id && strcmp(pl->id, e->id) == 0) {
                cl_set_str(&ti->origin, "app");
                if (pl->display_title && pl->display_title[0]) {
                    cl_set_str(&ti->display_title, pl->display_title);
                }
                detached = pl->detached;
                if (!detached && pl->parent_id && pl->parent_id[0]) {
                    cl_set_str(&ti->parent_id, pl->parent_id);
                    cl_set_str(&ti->relation, pl->relation ? pl->relation : "fork");
                }
                if (pl->group_id_count > 0 && pl->group_ids) {
                    for (size_t g = 0; g < ti->group_id_count; g++) free(ti->group_ids[g]);
                    free(ti->group_ids);
                    ti->group_ids = (char **)calloc(pl->group_id_count, sizeof(char *));
                    ti->group_id_count = 0;
                    if (ti->group_ids) {
                        for (size_t g = 0; g < pl->group_id_count; g++) {
                            ti->group_ids[ti->group_id_count++] = cl_strdup(pl->group_ids[g]);
                        }
                    }
                }
                break;
            }
        }
        if (pref) {
            if (pref->title && pref->title[0]) cl_set_str(&ti->display_title, pref->title);
            if (pref->parent_id && pref->parent_id[0] && !detached) {
                cl_set_str(&ti->parent_id, pref->parent_id);
                cl_set_str(&ti->relation, "fork");
            }
        }
    }

    /* Include newly started live runs not yet on disk */
    int64_t now_ms = unix_time_ms();
    for (size_t i = 0; i < cm->run_count; i++) {
        ClaudeRun *run = cm->runs[i];
        bool in_entries = false;
        for (size_t e = 0; e < cm->entry_count; e++) {
            if (strcmp(cm->entries[e].id, run->id) == 0) {
                in_entries = true;
                break;
            }
        }
        if (in_entries) continue;
        ClaudeThreadInfo *ti = &list[list_count++];
        memset(ti, 0, sizeof(*ti));
        pthread_mutex_lock(&run->mu);
        ti->id = cl_strdup(run->id);
        ti->provider = cl_strdup("claude");
        ti->title = cl_strdup(run->view->meta.title ? run->view->meta.title : "");
        ti->preview = cl_strdup("");
        ti->cwd = cl_strdup(run->cwd);
        ti->source = cl_strdup("claude");
        ti->origin = cl_strdup("app");
        if (run->view && run->view->meta.model && run->view->meta.model[0]) {
            ti->model = cl_strdup(run->view->meta.model);
        }
        ti->live = true;
        ti->running = run->running;
        ti->attention = (run->perm_count > 0);
        ti->recency = now_ms;
        pthread_mutex_unlock(&run->mu);
    }

    /* Copy groups array for JSON serialization outside cm->mu */
    ClaudeOrgGroup *groups_copy = NULL;
    size_t group_count = cm->org_state.group_count;
    if (group_count > 0) {
        groups_copy = (ClaudeOrgGroup *)calloc(group_count, sizeof(ClaudeOrgGroup));
        if (groups_copy) {
            for (size_t i = 0; i < group_count; i++) {
                groups_copy[i].id = cl_strdup(cm->org_state.groups[i].id);
                groups_copy[i].name = cl_strdup(cm->org_state.groups[i].name);
                groups_copy[i].kind = cl_strdup(cm->org_state.groups[i].kind);
                groups_copy[i].order = cm->org_state.groups[i].order;
            }
        } else {
            group_count = 0;
        }
    }
    pthread_mutex_unlock(&cm->mu);

    if (list_count > 1) {
        qsort(list, list_count, sizeof(ClaudeThreadInfo), cl_thread_cmp_recency);
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    char *json = NULL;
    size_t jlen = 0;
    if (doc) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "t", "threads");
        yyjson_mut_obj_add_str(doc, root, "provider", "claude");
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < list_count; i++) {
            yyjson_mut_arr_append(arr, cl_thread_info_to_json(doc, &list[i]));
        }
        yyjson_mut_obj_add_val(doc, root, "threads", arr);
        yyjson_mut_val *garr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < group_count; i++) {
            yyjson_mut_val *go = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, go, "id", groups_copy[i].id ? groups_copy[i].id : "");
            yyjson_mut_obj_add_strcpy(doc, go, "name", groups_copy[i].name ? groups_copy[i].name : "");
            yyjson_mut_obj_add_strcpy(doc, go, "kind", groups_copy[i].kind ? groups_copy[i].kind : "group");
            yyjson_mut_obj_add_int(doc, go, "order", groups_copy[i].order);
            bool has_member = false;
            bool has_app = false;
            if (groups_copy[i].id && groups_copy[i].id[0]) {
                for (size_t ti = 0; ti < list_count; ti++) {
                    bool in_g = false;
                    for (size_t gi = 0; gi < list[ti].group_id_count; gi++) {
                        if (list[ti].group_ids[gi] && strcmp(list[ti].group_ids[gi], groups_copy[i].id) == 0) {
                            in_g = true;
                            break;
                        }
                    }
                    if (in_g) {
                        has_member = true;
                        if (!list[ti].origin || strcmp(list[ti].origin, "cli") != 0) {
                            has_app = true;
                            break;
                        }
                    }
                }
            }
            yyjson_mut_obj_add_str(doc, go, "origin", (has_member && !has_app) ? "cli" : "app");
            yyjson_mut_arr_append(garr, go);
        }
        yyjson_mut_obj_add_val(doc, root, "groups", garr);
        json = yyjson_mut_to_str(doc, &jlen);
        yyjson_mut_doc_free(doc);
    }
    for (size_t i = 0; i < list_count; i++) cl_thread_info_free(&list[i]);
    free(list);
    for (size_t i = 0; i < group_count; i++) {
        free(groups_copy[i].id);
        free(groups_copy[i].name);
        free(groups_copy[i].kind);
    }
    free(groups_copy);

    bool changed = false;
    if (json) {
        pthread_mutex_lock(&cm->mu);
        if (!cm->last_list_json || cm->last_list_len != jlen ||
            memcmp(cm->last_list_json, json, jlen) != 0) {
            free(cm->last_list_json);
            cm->last_list_json = json;
            cm->last_list_len = jlen;
            changed = true;
        } else {
            free(json);
        }
        pthread_mutex_unlock(&cm->mu);
    }

    if (changed && cm->hub) {
        pthread_mutex_lock(&cm->mu);
        char *bcast = cl_strdup_n(cm->last_list_json, cm->last_list_len);
        size_t blen = cm->last_list_len;
        pthread_mutex_unlock(&cm->mu);
        if (bcast) {
            hub_broadcast_all(cm->hub, bcast, blen);
            free(bcast);
        }
    }

    pthread_mutex_unlock(&cm->refresh_mu);
    cl_update_running_activity(cm);
}

void claude_refresh_list(ClaudeManager *cm) {
    cl_refresh_list_impl(cm, false);
}

static void cl_refresh_active_impl(ClaudeManager *cm, bool routine) {
    ClaudeRegistry reg;
    memset(&reg, 0, sizeof(reg));

    /* 1. Native PID/procStart-validated scan of ~/.claude/sessions (never reads .key files) */
    char sess_dir[PATH_MAX];
    snprintf(sess_dir, sizeof(sess_dir), "%s/.claude/sessions", cm->home_dir);
    (void)claude_registry_scan_dir(sess_dir, true, &reg);

    /* 2. Merge background + interactive entries from `claude agents --json`
     *    Routine ticks throttle CLI spawns to 45s and skip them completely when
     *    no foreground client is active or no Claude sessions/runs exist. */
    bool run_cli = false;
    if (cm->bin[0]) {
        if (!routine) {
            run_cli = true;
        } else if (!cm->hub || hub_is_active(cm->hub)) {
            uint64_t now_ms = monotonic_ms();
            uint64_t prev_cli = atomic_load(&cm->last_agents_cli_ms);
            if (prev_cli == 0u || (now_ms - prev_cli) >= 45000u) {
                bool has_claude_activity = (reg.count > 0u);
                if (!has_claude_activity) {
                    pthread_mutex_lock(&cm->mu);
                    has_claude_activity = (cm->active_count > 0u || cm->run_count > 0u || cm->watch_count > 0u);
                    pthread_mutex_unlock(&cm->mu);
                }
                run_cli = has_claude_activity;
            }
        }
    }

    bool agents_ok = false;
    if (run_cli) {
        atomic_store(&cm->last_agents_cli_ms, monotonic_ms());
        char *argv[] = {cm->bin, (char *)"agents", (char *)"--json", NULL};
        StrBuf out;
        strbuf_init(&out);
        bool ok = cl_spawn_capture(cm, cm->bin, argv, NULL, NULL, 0, 4000, &out);
        if (ok && out.len > 0) {
            claude_registry_merge_agents_json(&reg, out.data, out.len);
            agents_ok = true;
        }
        strbuf_free(&out);
    }

    ClaudeActive *next = NULL;
    size_t n = 0;
    size_t next_cap = reg.count;

    typedef struct EvItem { char *id; char *kind; char *title; char *text; char *cwd; } EvItem;
    EvItem *evs = NULL;
    size_t ev_cnt = 0;

    pthread_mutex_lock(&cm->mu);
    if (!agents_ok && cm->active_count > 0u) {
        next_cap += cm->active_count;
    }
    if (next_cap > 0u) {
        next = (ClaudeActive *)calloc(next_cap, sizeof(ClaudeActive));
    }
    if (next) {
        for (size_t i = 0; i < reg.count; i++) {
            const ClaudeOwner *ow = &reg.owners[i];
            if (!ow->session_id[0]) continue;
            next[n].id = cl_strdup(ow->bg_id);
            next[n].session_id = cl_strdup(ow->session_id);
            next[n].cwd = cl_strdup(ow->cwd);
            next[n].state = cl_strdup(cl_normalize_state(ow->status));
            n++;
        }
        if (!agents_ok) {
            for (size_t j = 0; j < cm->active_count; j++) {
                const ClaudeActive *old_a = &cm->active[j];
                if (!old_a->session_id || !old_a->session_id[0]) {
                    continue;
                }
                const char *old_st = cl_normalize_state(old_a->state);
                bool old_busy = cl_state_is_running(old_st) || cl_state_is_blocked(old_st);
                bool is_bg = (old_a->id != NULL && old_a->id[0] != '\0');
                size_t match_idx = n;
                for (size_t k = 0; k < n; k++) {
                    if (next[k].session_id && strcmp(next[k].session_id, old_a->session_id) == 0) {
                        match_idx = k;
                        break;
                    }
                }
                if (match_idx < n) {
                    /* Preserve prior running/blocked state when agents --json failed/timed out
                     * or for background agents skipped during the 45s throttle window. */
                    const char *cur_st = cl_normalize_state(next[match_idx].state);
                    if (old_busy && (run_cli || is_bg) &&
                        !cl_state_is_running(cur_st) && !cl_state_is_blocked(cur_st)) {
                        cl_set_str(&next[match_idx].state, old_st);
                        if (is_bg && (!next[match_idx].id || !next[match_idx].id[0])) {
                            cl_set_str(&next[match_idx].id, old_a->id);
                        }
                    }
                } else if (n < next_cap && (is_bg || (run_cli && old_busy))) {
                    next[n].id = cl_strdup(old_a->id ? old_a->id : "");
                    next[n].session_id = cl_strdup(old_a->session_id);
                    next[n].cwd = cl_strdup(old_a->cwd ? old_a->cwd : "");
                    next[n].state = cl_strdup(old_st);
                    n++;
                }
            }
        }
    }

    ClaudeRegistry old_reg = cm->registry;
    cm->registry = reg;

    ClaudeActive *prev = cm->active;
    size_t prev_cnt = cm->active_count;
    bool active_changed = (prev_cnt != n);
    if (!active_changed) {
        for (size_t i = 0; i < n; i++) {
            bool matched = false;
            for (size_t j = 0; j < prev_cnt; j++) {
                if (prev[j].session_id && next[i].session_id &&
                    strcmp(prev[j].session_id, next[i].session_id) == 0 &&
                    strcmp(prev[j].state ? prev[j].state : "", next[i].state ? next[i].state : "") == 0) {
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                active_changed = true;
                break;
            }
        }
    }
    if (active_changed) {
        atomic_store(&cm->list_dirty, true);
    }
    cm->active = next;
    cm->active_count = n;

    uint64_t now_ms = monotonic_ms();
    size_t max_tracked = n + cm->prev_active_count + 1u;
    ClaudePrevActive *next_prev = (ClaudePrevActive *)calloc(max_tracked, sizeof(ClaudePrevActive));
    size_t next_prev_cnt = 0u;
    evs = (EvItem *)calloc(max_tracked * 2u, sizeof(EvItem));
    if (next_prev && evs) {
        /* 1. Evaluate all currently listed external sessions */
        for (size_t i = 0; i < n; i++) {
            const char *sid = next[i].session_id;
            if (!sid || !sid[0] || cl_find_run_locked(cm, sid) != NULL) continue;
            /* Deduplicate multiple active rows for the same session_id */
            bool dup_sid = false;
            for (size_t d = 0; d < next_prev_cnt; d++) {
                if (next_prev[d].session_id && strcmp(next_prev[d].session_id, sid) == 0) {
                    dup_sid = true;
                    break;
                }
            }
            if (dup_sid) continue;

            const char *cur_st = cl_normalize_state(next[i].state);
            bool seen = false, old_run = false, old_blk = false, old_pend = false;
            uint64_t old_idle_since = 0u;
            uint32_t old_idle_polls = 0u;
            for (size_t p = 0; p < cm->prev_active_count; p++) {
                if (cm->prev_active[p].session_id && strcmp(cm->prev_active[p].session_id, sid) == 0) {
                    seen = true;
                    old_run = cm->prev_active[p].running;
                    old_blk = cm->prev_active[p].blocked;
                    old_pend = cm->prev_active[p].pending_complete;
                    old_idle_since = cm->prev_active[p].idle_since_ms;
                    old_idle_polls = cm->prev_active[p].idle_polls;
                    break;
                }
            }
            bool next_run = cl_state_is_running(cur_st);
            bool next_blk = cl_state_is_blocked(cur_st);
            bool next_pend = false;
            uint64_t next_idle_since = 0u;
            uint32_t next_idle_polls = 0u;
            bool emit_completed = false;
            bool emit_attention = false;
            if (cm->has_active_baseline) {
                (void)claude_eval_completion_transition(
                    seen, old_run, old_blk, old_pend, old_idle_since, old_idle_polls,
                    cur_st, now_ms,
                    &next_run, &next_blk, &next_pend, &next_idle_since, &next_idle_polls,
                    &emit_completed, &emit_attention
                );
            }
            if (next_run || next_blk || next_pend) {
                next_prev[next_prev_cnt].session_id = cl_strdup(sid);
                next_prev[next_prev_cnt].cwd = cl_strdup(next[i].cwd ? next[i].cwd : "");
                next_prev[next_prev_cnt].running = next_run;
                next_prev[next_prev_cnt].blocked = next_blk;
                next_prev[next_prev_cnt].pending_complete = next_pend;
                next_prev[next_prev_cnt].idle_since_ms = next_idle_since;
                next_prev[next_prev_cnt].idle_polls = next_idle_polls;
                next_prev_cnt++;
            }
            if (emit_attention || emit_completed) {
                const char *title = "", *last_m = "";
                const char *ecwd = next[i].cwd ? next[i].cwd : "";
                for (size_t e = 0; e < cm->entry_count; e++) {
                    if (strcmp(cm->entries[e].id, sid) == 0) {
                        title = cm->entries[e].info.title ? cm->entries[e].info.title : "";
                        last_m = cm->entries[e].info.last_msg ? cm->entries[e].info.last_msg : "";
                        if (cm->entries[e].info.cwd && cm->entries[e].info.cwd[0]) {
                            ecwd = cm->entries[e].info.cwd;
                        }
                        break;
                    }
                }
                if (emit_attention) {
                    evs[ev_cnt].id = cl_strdup(sid);
                    evs[ev_cnt].kind = cl_strdup("attention");
                    evs[ev_cnt].title = cl_strdup(title);
                    evs[ev_cnt].text = cl_strdup("Needs Your Attention");
                    evs[ev_cnt].cwd = cl_strdup(ecwd);
                    ev_cnt++;
                }
                if (emit_completed) {
                    evs[ev_cnt].id = cl_strdup(sid);
                    evs[ev_cnt].kind = cl_strdup("completed");
                    evs[ev_cnt].title = cl_strdup(title);
                    evs[ev_cnt].text = cl_strdup(last_m);
                    evs[ev_cnt].cwd = cl_strdup(ecwd);
                    ev_cnt++;
                }
            }
        }
        /* 2. Evaluate previously busy/pending sessions that disappeared from next[] */
        for (size_t p = 0; p < cm->prev_active_count; p++) {
            const char *sid = cm->prev_active[p].session_id;
            if (!sid || !sid[0] || cl_find_run_locked(cm, sid) != NULL) continue;
            bool in_next = false;
            for (size_t i = 0; i < n; i++) {
                if (next[i].session_id && strcmp(next[i].session_id, sid) == 0) {
                    in_next = true;
                    break;
                }
            }
            if (in_next) continue;
            bool next_run = false, next_blk = false, next_pend = false;
            uint64_t next_idle_since = 0u;
            uint32_t next_idle_polls = 0u;
            bool emit_completed = false, emit_attention = false;
            if (cm->has_active_baseline) {
                (void)claude_eval_completion_transition(
                    true, cm->prev_active[p].running, cm->prev_active[p].blocked,
                    cm->prev_active[p].pending_complete, cm->prev_active[p].idle_since_ms,
                    cm->prev_active[p].idle_polls, "idle", now_ms,
                    &next_run, &next_blk, &next_pend, &next_idle_since, &next_idle_polls,
                    &emit_completed, &emit_attention
                );
            }
            if (next_pend && next_prev_cnt < max_tracked) {
                next_prev[next_prev_cnt].session_id = cl_strdup(sid);
                next_prev[next_prev_cnt].cwd = cl_strdup(cm->prev_active[p].cwd ? cm->prev_active[p].cwd : "");
                next_prev[next_prev_cnt].running = false;
                next_prev[next_prev_cnt].blocked = false;
                next_prev[next_prev_cnt].pending_complete = true;
                next_prev[next_prev_cnt].idle_since_ms = next_idle_since;
                next_prev[next_prev_cnt].idle_polls = next_idle_polls;
                next_prev_cnt++;
            }
            if (emit_completed) {
                const char *title = "", *last_m = "";
                const char *ecwd = cm->prev_active[p].cwd ? cm->prev_active[p].cwd : "";
                for (size_t e = 0; e < cm->entry_count; e++) {
                    if (strcmp(cm->entries[e].id, sid) == 0) {
                        title = cm->entries[e].info.title ? cm->entries[e].info.title : "";
                        last_m = cm->entries[e].info.last_msg ? cm->entries[e].info.last_msg : "";
                        if (cm->entries[e].info.cwd && cm->entries[e].info.cwd[0]) {
                            ecwd = cm->entries[e].info.cwd;
                        }
                        break;
                    }
                }
                evs[ev_cnt].id = cl_strdup(sid);
                evs[ev_cnt].kind = cl_strdup("completed");
                evs[ev_cnt].title = cl_strdup(title);
                evs[ev_cnt].text = cl_strdup(last_m);
                evs[ev_cnt].cwd = cl_strdup(ecwd);
                ev_cnt++;
            }
        }
        for (size_t p = 0; p < cm->prev_active_count; p++) cl_prev_active_free(&cm->prev_active[p]);
        free(cm->prev_active);
        cm->prev_active = next_prev;
        cm->prev_active_count = next_prev_cnt;
        cm->has_active_baseline = true;
    } else {
        free(next_prev);
    }
    pthread_mutex_unlock(&cm->mu);

    claude_registry_free(&old_reg);
    for (size_t i = 0; i < prev_cnt; i++) cl_active_free(&prev[i]);
    free(prev);

    for (size_t i = 0; i < ev_cnt; i++) {
        cl_broadcast_event(cm, evs[i].id, evs[i].kind, evs[i].title, evs[i].text, evs[i].cwd);
        free(evs[i].id);
        free(evs[i].kind);
        free(evs[i].title);
        free(evs[i].text);
        free(evs[i].cwd);
    }
    free(evs);
    cl_update_running_activity(cm);
}

static void cl_refresh_active(ClaudeManager *cm) {
    cl_refresh_active_impl(cm, false);
}

/* --- Subagent / background work discovery (claude_agents.go parity) --- */

static void cl_work_id(const char *root_id, const char *key, char out[128]) {
    unsigned char digest[32];
    unsigned int dlen = 0;
    (void)EVP_Digest(key, strlen(key), digest, &dlen, EVP_sha256(), NULL);
    static const char hex[] = "0123456789abcdef";
    char h[33];
    for (int i = 0; i < 16; i++) {
        h[i * 2] = hex[(digest[i] >> 4) & 0x0F];
        h[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    h[32] = '\0';
    snprintf(out, 128, "%s%s:%s", CLAUDE_WORK_PREFIX, root_id, h);
}

/* Individually heap-allocated work index entries (P1 #2: realloc never invalidates entry pointers) */
static void cl_work_refs_free(CtWorkRef *refs, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(refs[i].id);
        free(refs[i].tool_id);
        free(refs[i].title);
        free(refs[i].kind);
        free(refs[i].state);
        free(refs[i].output);
        free(refs[i].directory);
    }
    free(refs);
}

static void cl_snapshot_work_refs(ClaudeManager *cm, const char *path,
                                  CtWorkRef **out_refs, size_t *out_count) {
    *out_refs = NULL;
    *out_count = 0;
    pthread_mutex_lock(&cm->work_mu);
    ClaudeWorkIndexEntry *entry = NULL;
    for (size_t i = 0; i < cm->work_index_count; i++) {
        if (strcmp(cm->work_indexes[i]->path, path) == 0) {
            entry = cm->work_indexes[i];
            break;
        }
    }
    if (!entry) {
        if (cm->work_index_count >= cm->work_index_cap) {
            size_t ncap = cm->work_index_cap ? cm->work_index_cap * 2 : 16;
            ClaudeWorkIndexEntry **nw = (ClaudeWorkIndexEntry **)realloc(
                cm->work_indexes, ncap * sizeof(ClaudeWorkIndexEntry *));
            if (nw) {
                cm->work_indexes = nw;
                cm->work_index_cap = ncap;
            }
        }
        if (cm->work_index_count < cm->work_index_cap) {
            entry = (ClaudeWorkIndexEntry *)calloc(1, sizeof(ClaudeWorkIndexEntry));
            if (entry) {
                entry->path = cl_strdup(path);
                cm->work_indexes[cm->work_index_count++] = entry;
            }
        }
    }
    if (entry) {
        (void)ct_work_index_scan(&entry->idx, path);
        if (entry->idx.ref_count > 0) {
            CtWorkRef *copy = (CtWorkRef *)calloc(entry->idx.ref_count, sizeof(CtWorkRef));
            if (copy) {
                for (size_t i = 0; i < entry->idx.ref_count; i++) {
                    copy[i].id = cl_strdup(entry->idx.refs[i].id);
                    copy[i].tool_id = cl_strdup(entry->idx.refs[i].tool_id);
                    copy[i].title = cl_strdup(entry->idx.refs[i].title);
                    copy[i].kind = cl_strdup(entry->idx.refs[i].kind);
                    copy[i].state = cl_strdup(entry->idx.refs[i].state);
                    copy[i].output = cl_strdup(entry->idx.refs[i].output);
                    copy[i].directory = cl_strdup(entry->idx.refs[i].directory);
                    copy[i].at = entry->idx.refs[i].at;
                }
                *out_refs = copy;
                *out_count = entry->idx.ref_count;
            }
        }
    }
    pthread_mutex_unlock(&cm->work_mu);
}

typedef struct WorkVec {
    ClaudeWorkEntry *items;
    size_t count;
    size_t cap;
} WorkVec;

static void cl_walk_subagents(const char *dir, const char *root_id, const char *parent_id,
                              const char *cwd, bool parent_running,
                              const CtWorkRef *refs, size_t ref_count,
                              WorkVec *out, int depth) {
    if (depth > 8) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.') continue;
        char full[PATH_MAX];
        int nw = snprintf(full, sizeof(full), "%s/%s", dir, name);
        if (nw <= 0 || (size_t)nw >= sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0 || S_ISLNK(st.st_mode)) continue;
        if (S_ISDIR(st.st_mode)) {
            cl_walk_subagents(full, root_id, parent_id, cwd, parent_running, refs, ref_count, out, depth + 1);
            continue;
        }
        size_t nlen = strlen(name);
        if (!S_ISREG(st.st_mode) || nlen <= 12 || strncmp(name, "agent-", 6) != 0 ||
            strcmp(name + nlen - 6, ".jsonl") != 0) {
            continue;
        }

        char raw_id[256];
        size_t rlen = nlen - 12;
        if (rlen >= sizeof(raw_id)) rlen = sizeof(raw_id) - 1;
        memcpy(raw_id, name + 6, rlen);
        raw_id[rlen] = '\0';

        char meta_path[PATH_MAX];
        snprintf(meta_path, sizeof(meta_path), "%.*s.meta.json", (int)(strlen(full) - 6), full);
        char m_desc[256] = {0}, m_type[128] = {0}, m_tool[128] = {0};
        uint8_t *mraw = NULL;
        size_t mlen = 0;
        if (read_file_bounded(meta_path, 65536, &mraw, &mlen)) {
            yyjson_doc *mdoc = yyjson_read((const char *)mraw, mlen, 0);
            free(mraw);
            if (mdoc) {
                yyjson_val *mr = yyjson_doc_get_root(mdoc);
                snprintf(m_desc, sizeof(m_desc), "%s", cl_jstr(mr, "description"));
                snprintf(m_type, sizeof(m_type), "%s", cl_jstr(mr, "agentType"));
                snprintf(m_tool, sizeof(m_tool), "%s", cl_jstr(mr, "toolUseId"));
                yyjson_doc_free(mdoc);
            }
        }

        const CtWorkRef *ref = NULL;
        for (size_t i = 0; i < ref_count; i++) {
            if ((refs[i].id && strcmp(refs[i].id, raw_id) == 0) ||
                (m_tool[0] && refs[i].tool_id && strcmp(refs[i].tool_id, m_tool) == 0)) {
                ref = &refs[i];
                break;
            }
        }

        const char *title = m_desc[0] ? m_desc : ((ref && ref->title && ref->title[0]) ? ref->title : "Subagent");
        const char *state = (ref && ref->state && ref->state[0]) ? ref->state : "saved";
        if (strcmp(state, "running") == 0 && !parent_running) state = "saved";

        CtWorkSummary sum;
        ct_work_summary_read(full, &sum);
        int64_t mtime_ms = STAT_MTIME_SEC(st) * 1000LL + STAT_MTIME_NSEC(st) / 1000000LL;
        if ((strcmp(state, "saved") == 0 || strcmp(state, "running") == 0) &&
            sum.finished && (!ref || mtime_ms >= ref->at)) {
            state = "completed";
        }

        if (out->count >= out->cap) {
            size_t ncap = out->cap ? out->cap * 2 : 16;
            ClaudeWorkEntry *nw_arr = (ClaudeWorkEntry *)realloc(out->items, ncap * sizeof(ClaudeWorkEntry));
            if (!nw_arr) {
                ct_work_summary_free(&sum);
                continue;
            }
            out->items = nw_arr;
            out->cap = ncap;
        }
        ClaudeWorkEntry *we = &out->items[out->count++];
        memset(we, 0, sizeof(*we));
        char wid[128];
        cl_work_id(root_id, full, wid);
        we->info.id = cl_strdup(wid);
        we->info.provider = cl_strdup("claude");
        we->info.parent_id = cl_strdup(parent_id);
        we->info.subagent = true;
        we->info.title = ct_clip_plain(title, 240);
        we->info.agent_name = ct_clip_plain(title, 240);
        we->info.agent_path = cl_strdup(m_type);
        we->info.agent_id = cl_strdup(raw_id);
        we->info.agent_tool_id = cl_strdup(m_tool);
        we->info.agent_state = cl_strdup(state);
        we->info.kind = cl_strdup("agent");
        we->info.recency = mtime_ms;
        we->info.cwd = cl_strdup(cwd);
        we->info.source = cl_strdup("claude");
        we->info.preview = cl_strdup("");
        we->info.running = (strcmp(state, "running") == 0);
        if (sum.activity && sum.activity[0]) we->info.activity = cl_strdup(sum.activity);
        we->root = cl_strdup(root_id);
        we->path = cl_strdup(full);
        ct_work_summary_free(&sum);
    }
    closedir(d);
}

static int cl_work_cmp(const void *a, const void *b) {
    const ClaudeWorkEntry *wa = (const ClaudeWorkEntry *)a;
    const ClaudeWorkEntry *wb = (const ClaudeWorkEntry *)b;
    if (wa->info.running != wb->info.running) return wa->info.running ? -1 : 1;
    if (wa->info.recency != wb->info.recency) return wa->info.recency > wb->info.recency ? -1 : 1;
    return strcmp(wa->info.id ? wa->info.id : "", wb->info.id ? wb->info.id : "");
}

static bool cl_list_work_entries(ClaudeManager *cm, const char *parent,
                                 ClaudeWorkEntry **out_arr, size_t *out_count,
                                 char *err_buf, size_t err_cap) {
    *out_arr = NULL;
    *out_count = 0;
    char root_id[64] = {0};
    if (cl_is_work_id(parent)) {
        const char *rest = parent + CLAUDE_WORK_PREFIX_LEN;
        const char *colon = strchr(rest, ':');
        size_t rlen = colon ? (size_t)(colon - rest) : strlen(rest);
        if (rlen >= sizeof(root_id)) rlen = sizeof(root_id) - 1;
        memcpy(root_id, rest, rlen);
        root_id[rlen] = '\0';
    } else {
        snprintf(root_id, sizeof(root_id), "%s", parent);
    }

    char entry_path[PATH_MAX] = {0};
    char cwd[PATH_MAX] = {0};
    bool parent_running = false;
    pthread_mutex_lock(&cm->mu);
    for (size_t i = 0; i < cm->entry_count; i++) {
        if (strcmp(cm->entries[i].id, root_id) == 0) {
            snprintf(entry_path, sizeof(entry_path), "%s", cm->entries[i].path);
            snprintf(cwd, sizeof(cwd), "%s", cm->entries[i].info.cwd ? cm->entries[i].info.cwd : "");
            break;
        }
    }
    for (size_t a = 0; a < cm->active_count; a++) {
        if (cm->active[a].session_id && strcmp(cm->active[a].session_id, root_id) == 0) {
            parent_running = true;
            break;
        }
    }
    ClaudeRun *run = cl_find_run_locked(cm, root_id);
    if (run) {
        pthread_mutex_lock(&run->mu);
        parent_running = run->alive;
        pthread_mutex_unlock(&run->mu);
    }
    pthread_mutex_unlock(&cm->mu);

    if (!entry_path[0]) {
        snprintf(err_buf, err_cap, "Claude Session Not Found");
        return false;
    }

    CtWorkRef *refs = NULL;
    size_t ref_count = 0;
    cl_snapshot_work_refs(cm, entry_path, &refs, &ref_count);

    char sub_dir[PATH_MAX];
    size_t plen = strlen(entry_path);
    if (plen > 6) {
        snprintf(sub_dir, sizeof(sub_dir), "%.*s/subagents", (int)(plen - 6), entry_path);
    } else {
        sub_dir[0] = '\0';
    }

    WorkVec vec = {0};
    if (sub_dir[0]) {
        cl_walk_subagents(sub_dir, root_id, parent, cwd, parent_running, refs, ref_count, &vec, 0);
        for (size_t i = 0; i < ref_count; i++) {
            const CtWorkRef *ref = &refs[i];
            if (!ref->kind || (strcmp(ref->kind, "command") != 0 && strcmp(ref->kind, "workflow") != 0)) {
                continue;
            }
            if (vec.count >= vec.cap) {
                size_t ncap = vec.cap ? vec.cap * 2 : 16;
                ClaudeWorkEntry *nw = (ClaudeWorkEntry *)realloc(vec.items, ncap * sizeof(ClaudeWorkEntry));
                if (!nw) break;
                vec.items = nw;
                vec.cap = ncap;
            }
            ClaudeWorkEntry *we = &vec.items[vec.count++];
            memset(we, 0, sizeof(*we));
            char key[320];
            snprintf(key, sizeof(key), "task:%s", ref->id ? ref->id : "");
            char wid[128];
            cl_work_id(root_id, key, wid);
            const char *st = (ref->state && ref->state[0]) ? ref->state : "saved";
            if (strcmp(st, "running") == 0 && !parent_running) st = "saved";
            we->info.id = cl_strdup(wid);
            we->info.provider = cl_strdup("claude");
            we->info.parent_id = cl_strdup(parent);
            we->info.subagent = true;
            we->info.title = cl_strdup(ref->title ? ref->title : "");
            we->info.agent_name = cl_strdup(ref->title ? ref->title : "");
            we->info.agent_id = cl_strdup(ref->id ? ref->id : "");
            we->info.agent_tool_id = cl_strdup(ref->tool_id ? ref->tool_id : "");
            we->info.agent_state = cl_strdup(st);
            we->info.kind = cl_strdup(ref->kind);
            we->info.cwd = cl_strdup(cwd);
            we->info.source = cl_strdup("claude");
            we->info.preview = cl_strdup("");
            we->info.running = (strcmp(st, "running") == 0);
            we->root = cl_strdup(root_id);
            if (ref->output && ref->output[0]) {
                struct stat ost;
                if (stat(ref->output, &ost) == 0 && S_ISREG(ost.st_mode)) {
                    we->path = cl_strdup(ref->output);
                    we->info.recency = STAT_MTIME_SEC(ost) * 1000LL;
                }
            }
        }
    }
    cl_work_refs_free(refs, ref_count);

    if (vec.count > 1) {
        qsort(vec.items, vec.count, sizeof(ClaudeWorkEntry), cl_work_cmp);
    }
    *out_arr = vec.items;
    *out_count = vec.count;
    return true;
}

/* --- Open session or subagent --- */

static bool cl_open_session(ClaudeManager *cm, Client *client, const char *id, bool more,
                            char *err_buf, size_t err_cap) {
    int window = 15;
    char entry_path[PATH_MAX] = {0};
    int64_t entry_size = 0;
    char entry_model[160] = {0};
    bool has_entry = false;
    bool ext_active = false;
    bool ext_running = false;

    pthread_mutex_lock(&cm->mu);
    ClaudeRun *run = cl_find_run_locked(cm, id);
    if (run) run->refcount++;
    for (size_t i = 0; i < cm->entry_count; i++) {
        if (strcmp(cm->entries[i].id, id) == 0) {
            has_entry = true;
            snprintf(entry_path, sizeof(entry_path), "%s", cm->entries[i].path);
            entry_size = cm->entries[i].size;
            if (cm->entries[i].meta.model) {
                snprintf(entry_model, sizeof(entry_model), "%s", cm->entries[i].meta.model);
            }
            break;
        }
    }
    if (!run && !has_entry) {
        pthread_mutex_unlock(&cm->mu);
        snprintf(err_buf, err_cap, "Claude Session Not Found");
        return false;
    }

    for (size_t a = 0; a < cm->active_count; a++) {
        if (cm->active[a].session_id && strcmp(cm->active[a].session_id, id) == 0) {
            ext_active = true;
            ext_running = (cl_state_is_running(cm->active[a].state) ||
                           cl_state_is_blocked(cm->active[a].state));
            break;
        }
    }
    pthread_mutex_unlock(&cm->mu);

    /* Atomically verify client liveness and update watch window (client_mu -> cm->mu) */
    (void)cl_upsert_watch(cm, client, id, false, NULL, more, &window, NULL);

    if (run) {
        if (more && has_entry) {
            int64_t sz = 2 * 1024 * 1024;
            CtTranscript *hist = NULL;
            for (;;) {
                ct_free(hist);
                hist = ct_read_file(entry_path, window, sz, false, cm->home_dir);
                if (!hist) break;
                if ((int)hist->turn_count >= window || sz >= entry_size || sz >= 64 * 1024 * 1024) {
                    break;
                }
                sz *= 2;
            }
            if (hist) {
                pthread_mutex_lock(&run->mu);
                /* Overlay live turns on top of loaded history */
                for (size_t li = 0; li < run->view->turn_count; li++) {
                    bool replaced = false;
                    for (size_t hi = 0; hi < hist->turn_count; hi++) {
                        if (strcmp(hist->turns[hi].key, run->view->turns[li].key) == 0) {
                            ct_turn_copy(&hist->turns[hi], &run->view->turns[li]);
                            replaced = true;
                            break;
                        }
                    }
                    if (!replaced) {
                        CtTurn *nt = ct_ensure_turn(hist, run->view->turns[li].key,
                                                         run->view->turns[li].started_at);
                        if (nt) ct_turn_copy(nt, &run->view->turns[li]);
                    }
                }
                /* Preserve live diffs from run->view onto hist before freeing run->view */
                for (size_t di = 0; di < run->view->diff_count; di++) {
                    const char *dk = run->view->diffs[di].key;
                    const char *dt = run->view->diffs[di].text;
                    if (!dk || !dt || !dt[0]) continue;
                    const char *existing = ct_diff_get(hist, dk);
                    if (!existing || !existing[0]) {
                        size_t dlen = strlen(dt);
                        if (dlen > 0 && dt[dlen - 1] == '\n') {
                            char *trimmed_d = cl_strdup_n(dt, dlen - 1);
                            if (trimmed_d) {
                                ct_diff_append(hist, dk, trimmed_d);
                                free(trimmed_d);
                            }
                        } else {
                            ct_diff_append(hist, dk, dt);
                        }
                    } else if (strlen(dt) > strlen(existing)) {
                        for (size_t hd = 0; hd < hist->diff_count; hd++) {
                            if (strcmp(hist->diffs[hd].key, dk) == 0) {
                                cl_set_str(&hist->diffs[hd].text, dt);
                                break;
                            }
                        }
                    }
                }
                ct_meta_copy(&hist->meta, &run->view->meta);
                hist->meta.has_older = hist->more;
                ct_reindex(hist);
                ct_free(run->view);
                run->view = hist;
                pthread_mutex_unlock(&run->mu);
            }
        }
        CtMeta meta = {0};
        CtTurn *turns = NULL;
        size_t tcnt = 0;
        pthread_mutex_lock(&run->mu);
        if (!run->running && run->queue_len == 0 && run->perm_count == 0) {
            run->idle_since_ms = monotonic_ms();
        }
        cl_run_snapshot_locked(run, &meta, &turns, &tcnt);
        pthread_mutex_unlock(&run->mu);
        cl_run_unref(run);

        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "open");
            yyjson_mut_obj_add_str(doc, r, "provider", "claude");
            yyjson_mut_obj_add_strcpy(doc, r, "id", id);
            yyjson_mut_obj_add_val(doc, r, "meta", ct_meta_to_json(doc, &meta));
            yyjson_mut_obj_add_val(doc, r, "turns", ct_turns_to_json(doc, turns, tcnt));
            yyjson_mut_obj_add_bool(doc, r, "more", more);
            cl_emit_doc(cm, client, doc);
            yyjson_mut_doc_free(doc);
        }
        ct_meta_free(&meta);
        for (size_t i = 0; i < tcnt; i++) ct_turn_free(&turns[i]);
        free(turns);
        return true;
    }

    int64_t sz = 2 * 1024 * 1024;
    CtTranscript *v = NULL;
    for (;;) {
        ct_free(v);
        v = ct_read_file(entry_path, window, sz, false, cm->home_dir);
        if (!v) {
            snprintf(err_buf, err_cap, "Claude Session Not Found");
            return false;
        }
        if ((int)v->turn_count >= window || sz >= entry_size || sz >= 64 * 1024 * 1024) {
            break;
        }
        sz *= 2;
    }
    if (entry_model[0]) cl_set_str(&v->meta.model, entry_model);
    if (ext_active) {
        cl_set_str(&v->meta.mode, "external");
        v->meta.running = ext_running;
    }
    ClaudePref p;
    cl_get_pref(cm, id, &p);
    if (p.model && p.model[0]) {
        char *res = cl_resolved_model(cm, p.model);
        if (res && strncmp(res, "claude-", 7) == 0) {
            cl_set_str(&v->meta.model, res);
        }
        free(res);
    }
    if (p.effort && p.effort[0]) cl_set_str(&v->meta.effort, p.effort);
    if (p.permission && p.permission[0]) cl_set_str(&v->meta.permission_mode, p.permission);
    cl_pref_free(&p);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc) {
        yyjson_mut_val *r = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, r);
        yyjson_mut_obj_add_str(doc, r, "t", "open");
        yyjson_mut_obj_add_str(doc, r, "provider", "claude");
        yyjson_mut_obj_add_strcpy(doc, r, "id", id);
        yyjson_mut_obj_add_val(doc, r, "meta", ct_meta_to_json(doc, &v->meta));
        yyjson_mut_obj_add_val(doc, r, "turns", ct_turns_to_json(doc, v->turns, v->turn_count));
        yyjson_mut_obj_add_bool(doc, r, "more", more);
        cl_emit_doc(cm, client, doc);
        yyjson_mut_doc_free(doc);
    }
    ct_free(v);
    return true;
}

static bool cl_refresh_work(ClaudeManager *cm, Client *client, const char *parent,
                            const char *id, int window, uint64_t gen, bool more,
                            char *err_buf, size_t err_cap) {
    ClaudeWorkEntry *entries = NULL;
    size_t count = 0;
    if (!cl_list_work_entries(cm, parent, &entries, &count, err_buf, err_cap)) {
        return false;
    }
    ClaudeWorkEntry *target = NULL;
    for (size_t i = 0; i < count; i++) {
        if (entries[i].info.id && strcmp(entries[i].info.id, id) == 0) {
            target = &entries[i];
            break;
        }
    }
    if (!target) {
        for (size_t i = 0; i < count; i++) cl_work_entry_free(&entries[i]);
        free(entries);
        snprintf(err_buf, err_cap, "Subagent Does Not Belong To This Chat");
        return false;
    }

    const char *cur_state = target->info.agent_state ? target->info.agent_state : "";
    bool has_file = false;
    int64_t f_size = 0, f_m_sec = 0, f_m_nsec = 0;
    if (target->path && target->path[0]) {
        struct stat st;
        if (stat(target->path, &st) == 0 && S_ISREG(st.st_mode)) {
            has_file = true;
            f_size = (int64_t)st.st_size;
            f_m_sec = STAT_MTIME_SEC(st);
            f_m_nsec = STAT_MTIME_NSEC(st);
        }
    }

    /* Fast-path skip when polling unchanged stat + state */
    if (!more) {
        bool unchanged = false;
        pthread_mutex_lock(&cm->mu);
        for (size_t i = 0; i < cm->watch_count; i++) {
            const ClaudeWatch *w = &cm->watches[i];
            if (w->client == client && strcmp(w->id, id) == 0 && w->generation == gen) {
                if (w->has_digest && w->has_file == has_file &&
                    w->last_size == f_size &&
                    w->last_mtime_sec == f_m_sec &&
                    w->last_mtime_nsec == f_m_nsec &&
                    w->last_state && strcmp(w->last_state, cur_state) == 0) {
                    unchanged = true;
                }
                break;
            }
        }
        pthread_mutex_unlock(&cm->mu);
        if (unchanged) {
            for (size_t i = 0; i < count; i++) cl_work_entry_free(&entries[i]);
            free(entries);
            return true;
        }
    }

    CtMeta meta = {0};
    meta.provider = cl_strdup("claude");
    meta.read_only = true;
    meta.mode = cl_strdup("tail");
    meta.title = cl_strdup(target->info.title ? target->info.title : "");
    meta.cwd = cl_strdup(target->info.cwd ? target->info.cwd : "");
    meta.running = target->info.running;
    meta.agent_state = cl_strdup(cur_state);

    char *payload = NULL;
    size_t payload_len = 0;
    bool ok = true;

    if (target->info.kind && strcmp(target->info.kind, "agent") == 0) {
        int64_t sz = (int64_t)(window / 15) * (2 * 1024 * 1024);
        if (sz < 2 * 1024 * 1024) sz = 2 * 1024 * 1024;
        CtTranscript *v = ct_read_file(target->path, window, sz, true, cm->home_dir);
        if (!v) {
            ok = false;
            snprintf(err_buf, err_cap, "This Background Output Is No Longer Available");
        } else {
            if (v->meta.model) cl_set_str(&meta.model, v->meta.model);
            if (v->meta.effort) cl_set_str(&meta.effort, v->meta.effort);
            meta.ctx_used = v->meta.ctx_used;
            meta.ctx_max = v->meta.ctx_max;
            meta.has_older = v->more;
            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            if (doc) {
                yyjson_mut_val *r = yyjson_mut_obj(doc);
                yyjson_mut_doc_set_root(doc, r);
                yyjson_mut_obj_add_str(doc, r, "t", "open");
                yyjson_mut_obj_add_str(doc, r, "provider", "claude");
                yyjson_mut_obj_add_strcpy(doc, r, "id", id);
                yyjson_mut_obj_add_val(doc, r, "meta", ct_meta_to_json(doc, &meta));
                yyjson_mut_obj_add_val(doc, r, "turns", ct_turns_to_json(doc, v->turns, v->turn_count));
                yyjson_mut_obj_add_bool(doc, r, "more", more);
                payload = yyjson_mut_to_str(doc, &payload_len);
                yyjson_mut_doc_free(doc);
            }
            ct_free(v);
        }
    } else {
        char *text = cl_strdup(target->info.title ? target->info.title : "");
        if (has_file && target->path && target->path[0]) {
            int fd = open(target->path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                int64_t max_b = (int64_t)window * 65536LL;
                int64_t start = f_size - max_b;
                if (start < 0) start = 0;
                size_t to_read = (size_t)(f_size - start);
                if (to_read > (size_t)max_b) to_read = (size_t)max_b;
                char *raw = (char *)malloc(to_read + 1u);
                if (raw) {
                    size_t got = 0;
                    while (got < to_read) {
                        ssize_t n = pread(fd, raw + got, to_read - got, (off_t)(start + (int64_t)got));
                        if (n <= 0) break;
                        got += (size_t)n;
                    }
                    raw[got] = '\0';
                    size_t san_len = 0;
                    char *san = utf8_sanitize(raw, got, &san_len);
                    free(raw);
                    if (san) {
                        free(text);
                        text = san;
                        meta.has_older = (start > 0);
                    }
                }
                close(fd);
            }
        }
        CtTurn t = {0};
        t.key = cl_strdup("background-output");
        t.status = cl_strdup(cur_state);
        CtItem it = {0};
        it.id = cl_strdup("output");
        it.k = cl_strdup("cmd");
        it.title = cl_strdup(target->info.title ? target->info.title : "");
        it.body = text;
        t.items = &it;
        t.item_count = 1;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "open");
            yyjson_mut_obj_add_str(doc, r, "provider", "claude");
            yyjson_mut_obj_add_strcpy(doc, r, "id", id);
            yyjson_mut_obj_add_val(doc, r, "meta", ct_meta_to_json(doc, &meta));
            yyjson_mut_obj_add_val(doc, r, "turns", ct_turns_to_json(doc, &t, 1));
            yyjson_mut_obj_add_bool(doc, r, "more", more);
            payload = yyjson_mut_to_str(doc, &payload_len);
            yyjson_mut_doc_free(doc);
        }
        ct_item_free(&it);
        free(t.key);
        free(t.status);
    }

    if (ok && payload && payload_len > 0) {
        unsigned char digest[32];
        unsigned int dlen = 0;
        (void)EVP_Digest(payload, payload_len, digest, &dlen, EVP_sha256(), NULL);

        bool should_push = false;
        pthread_mutex_lock(&cm->client_mu);
        bool alive = cl_client_is_alive_locked(cm, client);
        if (alive) {
            pthread_mutex_lock(&cm->mu);
            for (size_t i = 0; i < cm->watch_count; i++) {
                ClaudeWatch *w = &cm->watches[i];
                if (w->client == client && strcmp(w->id, id) == 0 && w->generation == gen) {
                    if (more || !w->has_digest || memcmp(w->last_digest, digest, 32) != 0) {
                        should_push = true;
                    }
                    memcpy(w->last_digest, digest, 32);
                    w->has_digest = true;
                    w->has_file = has_file;
                    w->last_size = f_size;
                    w->last_mtime_sec = f_m_sec;
                    w->last_mtime_nsec = f_m_nsec;
                    cl_set_str(&w->last_state, cur_state);
                    break;
                }
            }
            pthread_mutex_unlock(&cm->mu);
        }
        pthread_mutex_unlock(&cm->client_mu);

        if (should_push) {
            cl_push_safe(cm, client, payload, payload_len);
        }
    }

    free(payload);
    ct_meta_free(&meta);
    for (size_t i = 0; i < count; i++) cl_work_entry_free(&entries[i]);
    free(entries);
    return ok;
}

static void cl_unavailable_work(ClaudeManager *cm, Client *client, const char *id, uint64_t gen) {
    bool emit = false;
    pthread_mutex_lock(&cm->client_mu);
    bool alive = cl_client_is_alive_locked(cm, client);
    if (alive) {
        pthread_mutex_lock(&cm->mu);
        for (size_t i = 0; i < cm->watch_count; i++) {
            ClaudeWatch *w = &cm->watches[i];
            if (w->client == client && strcmp(w->id, id) == 0 && w->generation == gen) {
                if (!w->last_state || strcmp(w->last_state, "unavailable") != 0) {
                    w->has_file = false;
                    w->last_size = 0;
                    w->last_mtime_sec = 0;
                    w->last_mtime_nsec = 0;
                    cl_set_str(&w->last_state, "unavailable");
                    emit = true;
                }
                break;
            }
        }
        pthread_mutex_unlock(&cm->mu);
    }
    pthread_mutex_unlock(&cm->client_mu);

    if (emit) {
        CtMeta meta = {0};
        meta.provider = cl_strdup("claude");
        meta.title = cl_strdup("Background work");
        meta.read_only = true;
        meta.mode = cl_strdup("tail");
        meta.agent_state = cl_strdup("unavailable");
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "meta");
            yyjson_mut_obj_add_str(doc, r, "provider", "claude");
            yyjson_mut_obj_add_strcpy(doc, r, "id", id);
            yyjson_mut_obj_add_val(doc, r, "meta", ct_meta_to_json(doc, &meta));
            cl_emit_doc(cm, client, doc);
            yyjson_mut_doc_free(doc);
        }
        ct_meta_free(&meta);
    }
}

static void cl_poll_work(ClaudeManager *cm) {
    typedef struct WorkSub {
        Client *client;
        char *id;
        char *parent;
        int window;
        uint64_t gen;
    } WorkSub;

    WorkSub *subs = NULL;
    size_t sub_cnt = 0;
    pthread_mutex_lock(&cm->mu);
    if (cm->watch_count > 0) {
        subs = (WorkSub *)calloc(cm->watch_count, sizeof(WorkSub));
        if (subs) {
            for (size_t i = 0; i < cm->watch_count; i++) {
                const ClaudeWatch *w = &cm->watches[i];
                if (!w->is_work || !w->id || !w->parent) continue;
                subs[sub_cnt].client = w->client;
                subs[sub_cnt].id = cl_strdup(w->id);
                subs[sub_cnt].parent = cl_strdup(w->parent);
                subs[sub_cnt].window = w->window;
                subs[sub_cnt].gen = w->generation;
                sub_cnt++;
            }
        }
    }
    pthread_mutex_unlock(&cm->mu);

    for (size_t i = 0; i < sub_cnt; i++) {
        char ign[128] = {0};
        if (!cl_refresh_work(cm, subs[i].client, subs[i].parent, subs[i].id,
                             subs[i].window, subs[i].gen, false, ign, sizeof(ign))) {
            cl_unavailable_work(cm, subs[i].client, subs[i].id, subs[i].gen);
        }
        free(subs[i].id);
        free(subs[i].parent);
    }
    free(subs);
}

static bool cl_open_work(ClaudeManager *cm, Client *client, const char *parent,
                         const char *id, bool more, char *err_buf, size_t err_cap) {
    int window = 15;
    uint64_t gen = 0;
    if (!cl_upsert_watch(cm, client, id, true, parent, more, &window, &gen)) {
        snprintf(err_buf, err_cap, "Client Disconnected");
        return false;
    }
    return cl_refresh_work(cm, client, parent, id, window, gen, more, err_buf, err_cap);
}

/* --- Session title validation & rename --- */

static bool cl_validate_title(const char *raw, char *out, size_t cap, char *err_buf, size_t err_cap) {
    if (!raw) {
        snprintf(err_buf, err_cap, "Enter a chat title");
        return false;
    }
    while (*raw && isspace((unsigned char)*raw)) raw++;
    size_t len = strlen(raw);
    while (len > 0 && isspace((unsigned char)raw[len - 1])) len--;
    if (len == 0) {
        snprintf(err_buf, err_cap, "Enter a chat title");
        return false;
    }
    if (len >= cap || len > 4096) {
        snprintf(err_buf, err_cap, "Use a shorter chat title");
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c < 32 || c == 127) {
            snprintf(err_buf, err_cap, "Use a single line for the title");
            return false;
        }
    }
    memcpy(out, raw, len);
    out[len] = '\0';
    return true;
}

static bool cl_rename_session(ClaudeManager *cm, const char *id, const char *raw_title,
                              char *err_buf, size_t err_cap) {
    char title[4097];
    if (!cl_validate_title(raw_title, title, sizeof(title), err_buf, err_cap)) return false;

    char path[PATH_MAX] = {0};
    pthread_mutex_lock(&cm->mu);
    ClaudeRun *run = cl_find_run_locked(cm, id);
    if (run) run->refcount++;
    for (size_t i = 0; i < cm->entry_count; i++) {
        if (strcmp(cm->entries[i].id, id) == 0) {
            snprintf(path, sizeof(path), "%s", cm->entries[i].path);
            break;
        }
    }
    pthread_mutex_unlock(&cm->mu);

    if (!path[0]) {
        if (run) cl_run_unref(run);
        snprintf(err_buf, err_cap, "Claude session not found");
        return false;
    }

    int fd = open(path, O_RDWR | O_APPEND | O_CLOEXEC);
    if (fd < 0) {
        if (run) cl_run_unref(run);
        snprintf(err_buf, err_cap, "Chat transcript is unavailable");
        return false;
    }
    struct stat st;
    bool need_nl = false;
    if (fstat(fd, &st) == 0 && st.st_size > 0) {
        char tail = '\n';
        if (pread(fd, &tail, 1, st.st_size - 1) == 1 && tail != '\n') need_nl = true;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    bool ok = false;
    if (doc) {
        yyjson_mut_val *r = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, r);
        yyjson_mut_obj_add_str(doc, r, "type", "custom-title");
        yyjson_mut_obj_add_strcpy(doc, r, "customTitle", title);
        yyjson_mut_obj_add_strcpy(doc, r, "sessionId", id);
        size_t jlen = 0;
        char *jstr = yyjson_mut_to_str(doc, &jlen);
        yyjson_mut_doc_free(doc);
        if (jstr) {
            StrBuf wb;
            strbuf_init(&wb);
            if (need_nl) strbuf_append(&wb, "\n", 1);
            strbuf_append(&wb, jstr, jlen);
            strbuf_append(&wb, "\n", 1);
            free(jstr);
            ssize_t w = write(fd, wb.data, wb.len);
            ok = (w == (ssize_t)wb.len);
            strbuf_free(&wb);
        }
    }
    if (close(fd) != 0) ok = false;
    if (!ok) {
        if (run) cl_run_unref(run);
        snprintf(err_buf, err_cap, "Could not rename Claude session");
        return false;
    }

    ClaudePref p;
    cl_get_pref(cm, id, &p);
    cl_set_str(&p.title, title);
    ok = cl_set_pref(cm, id, &p);
    cl_pref_free(&p);

    if (run) {
        pthread_mutex_lock(&run->mu);
        cl_set_str(&run->view->meta.title, title);
        pthread_mutex_unlock(&run->mu);
        cl_run_publish(run, true);
        cl_run_unref(run);
    }
    claude_refresh_list(cm);
    return ok;
}

/* --- Background monitor loop --- */

static void *cl_bg_thread_main(void *arg) {
    ClaudeManager *cm = (ClaudeManager *)arg;
    bool did_initial = false;
    uint64_t last_active_ms = 0u;
    uint64_t last_list_ms = 0u;

    for (;;) {
        pthread_mutex_lock(&cm->mu);
        bool stop = cm->stopping;
        bool has_watches = (cm->watch_count > 0u);
        bool has_runs = (cm->run_count > 0u);
        bool has_pending_complete = false;
        for (size_t p = 0; p < cm->prev_active_count; p++) {
            if (cm->prev_active[p].pending_complete) {
                has_pending_complete = true;
                break;
            }
        }
        pthread_mutex_unlock(&cm->mu);
        if (stop) break;

        /* True ActivityGate dormancy: zero CLI spawns, zero dir scans, 0.0% CPU */
        if (cm->hub && !hub_is_active(cm->hub) &&
            !has_watches && !has_runs && !has_pending_complete &&
            atomic_load(&cm->running_count) == 0u) {
            if (!hub_wait_active(cm->hub, -1)) {
                break;
            }
            pthread_mutex_lock(&cm->mu);
            stop = cm->stopping;
            /* Reset event baseline on dormancy wake so dormant gaps never burst stale toasts */
            for (size_t p = 0; p < cm->prev_active_count; p++) {
                cl_prev_active_free(&cm->prev_active[p]);
            }
            free(cm->prev_active);
            cm->prev_active = NULL;
            cm->prev_active_count = 0u;
            cm->has_active_baseline = false;
            pthread_mutex_unlock(&cm->mu);
            if (stop) break;
            /* Immediately refresh active registry and thread list upon waking */
            cl_refresh_active(cm);
            cl_refresh_list_impl(cm, false);
            did_initial = true;
            last_active_ms = monotonic_ms();
            last_list_ms = last_active_ms;
            continue;
        }

        if (!did_initial) {
            cl_refresh_active_impl(cm, true);
            cl_refresh_list_impl(cm, false);
            did_initial = true;
            last_active_ms = monotonic_ms();
            last_list_ms = last_active_ms;
        }

        pthread_mutex_lock(&cm->mu);
        if (cm->stopping) {
            pthread_mutex_unlock(&cm->mu);
            break;
        }
        has_watches = (cm->watch_count > 0u);
        has_runs = (cm->run_count > 0u);
        bool has_clients = (cm->hub && hub_client_count(cm->hub) > 0u);
        bool busy_mode = has_clients || has_runs || has_watches || (atomic_load(&cm->running_count) > 0u);
        long sleep_ms = has_watches ? 500L : (busy_mode ? 1000L : 2000L);
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += sleep_ms / 1000L;
        ts.tv_nsec += (sleep_ms % 1000L) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        (void)pthread_cond_timedwait(&cm->cv, &cm->mu, &ts);
        stop = cm->stopping;
        has_watches = (cm->watch_count > 0u);
        has_runs = (cm->run_count > 0u);
        pthread_mutex_unlock(&cm->mu);
        if (stop) break;

        /* Re-check dormancy immediately after wake before doing any poll work */
        bool hub_dormant = (cm->hub && !hub_is_active(cm->hub));
        if (hub_dormant && !has_watches && !has_runs &&
            atomic_load(&cm->running_count) == 0u) {
            continue;
        }

        has_clients = (cm->hub && hub_client_count(cm->hub) > 0u);
        busy_mode = has_clients || has_watches || (atomic_load(&cm->running_count) > 0u);

        /* 500 ms subagent/work watch polling (P1 #7) */
        if (has_watches) {
            cl_poll_work(cm);
        }

        uint64_t now_ms = monotonic_ms();
        if (!hub_dormant) {
            pthread_mutex_lock(&cm->mu);
            bool has_pending_now = false;
            for (size_t p = 0; p < cm->prev_active_count; p++) {
                if (cm->prev_active[p].pending_complete) {
                    has_pending_now = true;
                    break;
                }
            }
            pthread_mutex_unlock(&cm->mu);
            uint64_t active_interval = has_pending_now ? 3000u : (busy_mode ? 5000u : 15000u);
            if (now_ms - last_active_ms >= active_interval) {
                cl_refresh_active_impl(cm, true);
                last_active_ms = now_ms;
            }

            uint64_t list_interval = busy_mode ? 1500u : 5000u;
            if (now_ms - last_list_ms >= list_interval) {
                last_list_ms = now_ms;
                cl_refresh_list_impl(cm, true);
            }
        }

        /* Idle auto-release for unwatched live managed runs (180s active, immediate when dormant) */
        uint64_t idle_cutoff_ms = hub_dormant ? 5000u : 180000u;
        ClaudeRun **idle_runs = NULL;
        size_t idle_cnt = 0;
        pthread_mutex_lock(&cm->mu);
        if (cm->run_count > 0u) {
            idle_runs = (ClaudeRun **)calloc(cm->run_count, sizeof(ClaudeRun *));
            if (idle_runs) {
                for (size_t i = 0; i < cm->run_count; i++) {
                    ClaudeRun *r = cm->runs[i];
                    bool watched_now = false;
                    if (!hub_dormant) {
                        for (size_t wi = 0; wi < cm->watch_count; wi++) {
                            if (!cm->watches[wi].is_work && strcmp(cm->watches[wi].id, r->id) == 0) {
                                watched_now = true;
                                break;
                            }
                        }
                    }
                    if (watched_now) continue;
                    pthread_mutex_lock(&r->mu);
                    bool should_rel = r->alive && r->ready && !r->running &&
                                      r->queue_len == 0 && r->perm_count == 0 &&
                                      r->idle_since_ms > 0 &&
                                      (now_ms - r->idle_since_ms) >= idle_cutoff_ms;
                    pthread_mutex_unlock(&r->mu);
                    if (should_rel) {
                        r->refcount++;
                        idle_runs[idle_cnt++] = r;
                    }
                }
            }
        }
        pthread_mutex_unlock(&cm->mu);
        for (size_t i = 0; i < idle_cnt; i++) {
            cl_run_close_stdin(idle_runs[i]);
            if (hub_dormant) {
                cl_run_kill(idle_runs[i]);
            }
            cl_run_unref(idle_runs[i]);
        }
        free(idle_runs);
        if (hub_dormant) {
            continue;
        }

        /* Re-emit open for watched non-live sessions whose transcript mtime changed */
        typedef struct ReopenPair { Client *c; char *id; } ReopenPair;
        ReopenPair *reopens = NULL;
        size_t reopen_cnt = 0;

        pthread_mutex_lock(&cm->mu);
        for (size_t i = 0; i < cm->watch_count; i++) {
            ClaudeWatch *w = &cm->watches[i];
            if (w->is_work) continue;
            if (cl_find_run_locked(cm, w->id) != NULL) continue;
            const ClaudeEntry *ent = NULL;
            for (size_t e = 0; e < cm->entry_count; e++) {
                if (strcmp(cm->entries[e].id, w->id) == 0) {
                    ent = &cm->entries[e];
                    break;
                }
            }
            if (!ent) continue;
            ClaudeWatchedMod *wm = NULL;
            for (size_t m = 0; m < cm->watched_mod_count; m++) {
                if (strcmp(cm->watched_mods[m].id, w->id) == 0) {
                    wm = &cm->watched_mods[m];
                    break;
                }
            }
            if (!wm) {
                if (cm->watched_mod_count >= cm->watched_mod_cap) {
                    size_t ncap = cm->watched_mod_cap ? cm->watched_mod_cap * 2 : 16;
                    ClaudeWatchedMod *nm = (ClaudeWatchedMod *)realloc(
                        cm->watched_mods, ncap * sizeof(ClaudeWatchedMod));
                    if (nm) {
                        cm->watched_mods = nm;
                        cm->watched_mod_cap = ncap;
                    }
                }
                if (cm->watched_mod_count < cm->watched_mod_cap) {
                    wm = &cm->watched_mods[cm->watched_mod_count++];
                    wm->id = cl_strdup(w->id);
                    wm->mtime_sec = ent->mtime_sec;
                    wm->mtime_nsec = ent->mtime_nsec;
                }
                continue;
            }
            if (wm->mtime_sec != ent->mtime_sec || wm->mtime_nsec != ent->mtime_nsec) {
                wm->mtime_sec = ent->mtime_sec;
                wm->mtime_nsec = ent->mtime_nsec;
                ReopenPair *nr = (ReopenPair *)realloc(reopens, (reopen_cnt + 1) * sizeof(ReopenPair));
                if (nr) {
                    reopens = nr;
                    reopens[reopen_cnt].c = w->client;
                    reopens[reopen_cnt].id = cl_strdup(w->id);
                    reopen_cnt++;
                }
            }
        }
        pthread_mutex_unlock(&cm->mu);

        for (size_t i = 0; i < reopen_cnt; i++) {
            char ignore_err[128];
            (void)cl_open_session(cm, reopens[i].c, reopens[i].id, false, ignore_err, sizeof(ignore_err));
            free(reopens[i].id);
        }
        free(reopens);
    }
    return NULL;
}

/* --- Projects & Models public helpers --- */

typedef struct ProjAccum {
    char *cwd;
    int threads;
    int64_t recency;
    bool has_app;
} ProjAccum;

static int cl_proj_cmp(const void *a, const void *b) {
    const ProjAccum *pa = (const ProjAccum *)a;
    const ProjAccum *pb = (const ProjAccum *)b;
    if (pa->recency != pb->recency) return pa->recency > pb->recency ? -1 : 1;
    return strcmp(pa->cwd, pb->cwd);
}

static void cl_send_projects_for(ClaudeManager *cm, Client *client, const char *cwd) {
    cl_register_client(cm, client);

    pthread_mutex_lock(&cm->mu);
    if (cwd && cwd[0]) {
        ClaudeThreadInfo *threads = (ClaudeThreadInfo *)calloc(cm->entry_count + 1, sizeof(ClaudeThreadInfo));
        size_t tcnt = 0;
        for (size_t i = 0; i < cm->entry_count; i++) {
            const ClaudeEntry *e = &cm->entries[i];
            if (!e->info.cwd || strcmp(e->info.cwd, cwd) != 0) continue;
            bool archived = false;
            for (size_t p = 0; p < cm->pref_count; p++) {
                if (cm->prefs[p].id && strcmp(cm->prefs[p].id, e->id) == 0) {
                    archived = cm->prefs[p].archived;
                    break;
                }
            }
            if (archived) continue;
            cl_thread_info_copy(&threads[tcnt++], &e->info);
        }
        pthread_mutex_unlock(&cm->mu);
        if (tcnt > 1) qsort(threads, tcnt, sizeof(ClaudeThreadInfo), cl_thread_cmp_recency);

        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "project");
            yyjson_mut_obj_add_str(doc, r, "provider", "claude");
            yyjson_mut_obj_add_strcpy(doc, r, "cwd", cwd);
            yyjson_mut_val *arr = yyjson_mut_arr(doc);
            for (size_t i = 0; i < tcnt; i++) yyjson_mut_arr_append(arr, cl_thread_info_to_json(doc, &threads[i]));
            yyjson_mut_obj_add_val(doc, r, "threads", arr);
            cl_emit_doc(cm, client, doc);
            yyjson_mut_doc_free(doc);
        }
        for (size_t i = 0; i < tcnt; i++) cl_thread_info_free(&threads[i]);
        free(threads);
        return;
    }

    ProjAccum *projs = NULL;
    size_t pcnt = 0, pcap = 0;
    for (size_t i = 0; i < cm->entry_count; i++) {
        const ClaudeEntry *e = &cm->entries[i];
        bool archived = false;
        for (size_t p = 0; p < cm->pref_count; p++) {
            if (cm->prefs[p].id && strcmp(cm->prefs[p].id, e->id) == 0) {
                archived = cm->prefs[p].archived;
                break;
            }
        }
        if (archived) continue;
        const char *ecwd = e->info.cwd ? e->info.cwd : "";
        ProjAccum *slot = NULL;
        for (size_t j = 0; j < pcnt; j++) {
            if (strcmp(projs[j].cwd, ecwd) == 0) {
                slot = &projs[j];
                break;
            }
        }
        if (!slot) {
            if (pcnt >= pcap) {
                size_t ncap = pcap ? pcap * 2 : 16;
                ProjAccum *np = (ProjAccum *)realloc(projs, ncap * sizeof(ProjAccum));
                if (!np) break;
                projs = np;
                pcap = ncap;
            }
            slot = &projs[pcnt++];
            slot->cwd = cl_strdup(ecwd);
            slot->threads = 0;
            slot->recency = 0;
            slot->has_app = false;
        }
        slot->threads++;
        if (e->info.recency > slot->recency) slot->recency = e->info.recency;
        bool is_app = (!e->info.origin || strcmp(e->info.origin, "cli") != 0);
        if (!is_app) {
            for (size_t o = 0; o < cm->org_state.placement_count; o++) {
                if (cm->org_state.placements[o].id && strcmp(cm->org_state.placements[o].id, e->id) == 0) {
                    is_app = true;
                    break;
                }
            }
        }
        if (is_app) slot->has_app = true;
    }
    pthread_mutex_unlock(&cm->mu);

    if (pcnt > 1) qsort(projs, pcnt, sizeof(ProjAccum), cl_proj_cmp);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc) {
        yyjson_mut_val *r = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, r);
        yyjson_mut_obj_add_str(doc, r, "t", "projects");
        yyjson_mut_obj_add_str(doc, r, "provider", "claude");
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        for (size_t i = 0; i < pcnt; i++) {
            yyjson_mut_val *po = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, po, "cwd", projs[i].cwd);
            yyjson_mut_obj_add_int(doc, po, "threads", projs[i].threads);
            yyjson_mut_obj_add_sint(doc, po, "recency", projs[i].recency);
            yyjson_mut_obj_add_str(doc, po, "origin", projs[i].has_app ? "app" : "cli");
            yyjson_mut_arr_append(arr, po);
        }
        yyjson_mut_obj_add_val(doc, r, "projects", arr);
        yyjson_mut_obj_add_strcpy(doc, r, "home", cm->home_dir);
        cl_emit_doc(cm, client, doc);
        yyjson_mut_doc_free(doc);
    }
    for (size_t i = 0; i < pcnt; i++) free(projs[i].cwd);
    free(projs);
}

/* --- Async WS worker dispatcher --- */

typedef struct ClaudeAsyncOp {
    ClaudeManager *cm;
    Client *client;
    char *op;
    char *json_str;
} ClaudeAsyncOp;

static bool cl_wait_pid_exit(const char *home_dir, pid_t pid, uint64_t timeout_ms) {
    if (pid <= 1) return true;
    char sess_file[PATH_MAX];
    snprintf(sess_file, sizeof(sess_file), "%s/.claude/sessions/%d.json", home_dir, (int)pid);
    uint64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        if (kill(pid, 0) != 0 && errno == ESRCH) {
            struct stat st;
            if (lstat(sess_file, &st) != 0 && errno == ENOENT) {
                return true;
            }
            /* Process exited even if stale file remains; wait up to 200ms more */
            usleep(50000);
            return true;
        }
        usleep(50000);
    }
    return (kill(pid, 0) != 0 && errno == ESRCH);
}

static bool cl_release_run_graceful(ClaudeManager *cm, const char *id,
                                    char *err_buf, size_t err_cap) {
    ClaudeRun *run = cl_get_run_ref(cm, id);
    if (!run) return true;

    pthread_mutex_lock(&run->send_mu);
    pthread_mutex_lock(&run->mu);
    bool running = run->running;
    pthread_mutex_unlock(&run->mu);
    if (running) {
        pthread_mutex_unlock(&run->send_mu);
        cl_run_unref(run);
        snprintf(err_buf, err_cap, "Stop This Session Before Releasing");
        return false;
    }

    cl_run_close_stdin(run);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    pthread_mutex_lock(&run->mu);
    while (!run->done) {
        if (pthread_cond_timedwait(&run->cv, &run->mu, &ts) == ETIMEDOUT) break;
    }
    bool done = run->done;
    pthread_mutex_unlock(&run->mu);
    if (!done) {
        cl_run_kill(run);
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 2;
        pthread_mutex_lock(&run->mu);
        while (!run->done) {
            if (pthread_cond_timedwait(&run->cv, &run->mu, &ts) == ETIMEDOUT) break;
        }
        pthread_mutex_unlock(&run->mu);
    }
    pthread_mutex_unlock(&run->send_mu);
    cl_run_unref(run);
    return true;
}

static ClaudeRun *cl_get_or_resume_run(ClaudeManager *cm, const char *id, bool takeover,
                                       ClaudeHandoffConflict *out_conflict,
                                       char *err_buf, size_t err_cap) {
    if (out_conflict) memset(out_conflict, 0, sizeof(*out_conflict));
    cl_refresh_active(cm);
    pthread_mutex_lock(&cm->mu);
    ClaudeRun *run = cl_find_run_locked(cm, id);
    if (run) {
        run->refcount++;
        pthread_mutex_unlock(&cm->mu);
        return run;
    }
    char cwd[PATH_MAX] = {0};
    char entry_path[PATH_MAX] = {0};
    char emodel[160] = {0}, eeffort[64] = {0}, eperm[64] = {0};
    bool has_entry = false;
    for (size_t i = 0; i < cm->entry_count; i++) {
        if (strcmp(cm->entries[i].id, id) == 0) {
            has_entry = true;
            snprintf(cwd, sizeof(cwd), "%s", cm->entries[i].info.cwd ? cm->entries[i].info.cwd : "");
            if (cm->entries[i].path) snprintf(entry_path, sizeof(entry_path), "%s", cm->entries[i].path);
            if (cm->entries[i].meta.model) snprintf(emodel, sizeof(emodel), "%s", cm->entries[i].meta.model);
            if (cm->entries[i].meta.effort) snprintf(eeffort, sizeof(eeffort), "%s", cm->entries[i].meta.effort);
            if (cm->entries[i].meta.permission_mode) snprintf(eperm, sizeof(eperm), "%s", cm->entries[i].meta.permission_mode);
            break;
        }
    }
    ClaudeOwner owner_copy;
    memset(&owner_copy, 0, sizeof(owner_copy));
    const ClaudeOwner *found_owner = claude_registry_find(&cm->registry, id);
    bool has_owner = (found_owner != NULL);
    if (has_owner) owner_copy = *found_owner;
    pthread_mutex_unlock(&cm->mu);

    if (!has_entry) {
        snprintf(err_buf, err_cap, "Claude Session Not Found");
        return NULL;
    }

    if (has_owner) {
        if (!owner_copy.has_active_helpers && entry_path[0]) {
            int64_t owner_start_sec = owner_copy.proc_start_sec > 0
                                          ? owner_copy.proc_start_sec
                                          : (owner_copy.started_at_ms / 1000LL);
            int64_t owner_start_ms = owner_copy.started_at_ms > 0
                                         ? owner_copy.started_at_ms
                                         : (owner_start_sec * 1000LL);
            CtWorkRef *refs = NULL;
            size_t ref_count = 0;
            cl_snapshot_work_refs(cm, entry_path, &refs, &ref_count);
            for (size_t ri = 0; ri < ref_count; ri++) {
                if (refs[ri].state && strcmp(refs[ri].state, "running") == 0 &&
                    (owner_start_ms <= 0 || refs[ri].at == 0 || refs[ri].at + 5000 >= owner_start_ms)) {
                    owner_copy.has_active_helpers = true;
                    break;
                }
            }
            cl_work_refs_free(refs, ref_count);
            if (!owner_copy.has_active_helpers &&
                claude_session_has_active_helpers(entry_path, owner_start_sec, 0)) {
                owner_copy.has_active_helpers = true;
            }
        }

        ClaudeHandoffAction act = claude_decide_handoff(&owner_copy, takeover);
        if (act == CLAUDE_HANDOFF_OWNER_BUSY) {
            if (out_conflict) {
                out_conflict->is_owner_busy = true;
                snprintf(out_conflict->owner_kind, sizeof(out_conflict->owner_kind), "%s",
                         owner_copy.kind == CLAUDE_OWNER_BG ? "background" : "interactive");
                out_conflict->owner_pid = owner_copy.pid;
                snprintf(out_conflict->status, sizeof(out_conflict->status), "%s",
                         owner_copy.has_active_helpers
                             ? "helpers_running"
                             : (owner_copy.status[0] ? owner_copy.status : "running"));
                out_conflict->can_take_over = true;
            }
            if (owner_copy.has_active_helpers) {
                snprintf(err_buf, err_cap,
                         "This Claude Session Has Active Background Helpers On This Computer. "
                         "Taking Over Will Restart It And Stop Those Helpers");
            } else {
                snprintf(err_buf, err_cap, "This Session Is Active On The Mac. Stop And Take Over To Continue");
            }
            return NULL;
        }
        if (act == CLAUDE_HANDOFF_STOP_BG ||
            (act == CLAUDE_HANDOFF_FORCE_TAKEOVER && owner_copy.bg_id[0])) {
            if (!cm->bin[0]) {
                snprintf(err_buf, err_cap, "Install Claude Code On This Mac");
                return NULL;
            }
            char *argv[] = {cm->bin, (char *)"stop", owner_copy.bg_id, NULL};
            StrBuf ignore;
            strbuf_init(&ignore);
            bool stopped = cl_spawn_capture(cm, cm->bin, argv, NULL, NULL, 0, 10000, &ignore);
            strbuf_free(&ignore);
            if (!stopped) {
                snprintf(err_buf, err_cap, "Could Not Stop The Existing Claude Process");
                return NULL;
            }
            if (owner_copy.pid > 1) {
                (void)cl_wait_pid_exit(cm->home_dir, owner_copy.pid, 3000u);
            }
            usleep(150000); /* 150ms JSONL settle */
            cl_refresh_active(cm);
            pthread_mutex_lock(&cm->mu);
            bool still = (claude_registry_find(&cm->registry, id) != NULL);
            pthread_mutex_unlock(&cm->mu);
            if (still) {
                snprintf(err_buf, err_cap, "Claude Is Still Stopping. Try Again");
                return NULL;
            }
        } else if (act == CLAUDE_HANDOFF_STOP_DESKTOP_CHILD ||
                   act == CLAUDE_HANDOFF_FORCE_TAKEOVER) {
            if (owner_copy.pid > 1) {
                if (!claude_pid_safe_to_signal(owner_copy.pid)) {
                    snprintf(err_buf, err_cap, "Refusing To Signal Protected Process");
                    return NULL;
                }
                int64_t live_start = 0;
                char comm[64] = {0};
                if (claude_pid_info(owner_copy.pid, &live_start, comm, sizeof(comm))) {
                    if (owner_copy.proc_start_sec > 0 &&
                        llabs(live_start - owner_copy.proc_start_sec) > 2) {
                        /* PID was already recycled; proceed without signaling */
                    } else {
                        (void)kill(owner_copy.pid, SIGTERM);
                        if (!cl_wait_pid_exit(cm->home_dir, owner_copy.pid, 3000u)) {
                            snprintf(err_buf, err_cap, "Claude Is Still Stopping. Try Again");
                            return NULL;
                        }
                        usleep(150000); /* 150ms JSONL settle */
                    }
                }
            }
            cl_refresh_active(cm);
        }
    }

    ClaudePref p;
    cl_get_pref(cm, id, &p);
    if (!p.model || !p.model[0]) cl_set_str(&p.model, emodel);
    if (!p.effort || !p.effort[0]) cl_set_str(&p.effort, eeffort);
    if (!p.permission || !p.permission[0]) cl_set_str(&p.permission, eperm);

    ClaudeRun *started = cl_start_run(cm, id, cwd, &p, true, err_buf, err_cap);
    cl_pref_free(&p);
    return started;
}

static char **cl_extract_str_array(yyjson_val *arr, size_t *out_count) {
    *out_count = 0;
    if (!arr || !yyjson_is_arr(arr)) return NULL;
    size_t n = yyjson_arr_size(arr);
    if (n == 0) return NULL;
    char **out = (char **)calloc(n, sizeof(char *));
    if (!out) return NULL;
    size_t idx, max_i;
    yyjson_val *el;
    yyjson_arr_foreach(arr, idx, max_i, el) {
        if (yyjson_is_str(el)) {
            out[(*out_count)++] = cl_strdup(yyjson_get_str(el));
        }
    }
    return out;
}

/* --- Deep full-body on-demand search & dynamic optionId approval helpers --- */

#define CL_SEARCH_MAX_RESULTS 50u
#define CL_SEARCH_MAX_SCAN_FILES 250u
#define CL_SEARCH_CHUNK_BYTES (64u * 1024u)
#define CL_SEARCH_MAX_FILE_BYTES (4u * 1024u * 1024u)
#define CL_SEARCH_MAX_LINE_BYTES (32u * 1024u)

static bool cl_streq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static const char *cl_resolve_approve_decision(const char *option_id, const char *decision) {
    if (option_id && option_id[0] != '\0') {
        if (cl_streq_ci(option_id, "accept") || cl_streq_ci(option_id, "allow") ||
            cl_streq_ci(option_id, "allow_once") || cl_streq_ci(option_id, "approve") ||
            cl_streq_ci(option_id, "approved") || cl_streq_ci(option_id, "yes")) {
            return "accept";
        }
        if (cl_streq_ci(option_id, "acceptForSession") ||
            cl_streq_ci(option_id, "accept_for_session") ||
            cl_streq_ci(option_id, "allow_always") ||
            cl_streq_ci(option_id, "allow_session") ||
            cl_streq_ci(option_id, "always") ||
            cl_streq_ci(option_id, "allow_edits_for_session") ||
            cl_streq_ci(option_id, "enable_always_approve")) {
            return "acceptForSession";
        }
        if (cl_streq_ci(option_id, "decline") || cl_streq_ci(option_id, "deny") ||
            cl_streq_ci(option_id, "reject") || cl_streq_ci(option_id, "reject_once") ||
            cl_streq_ci(option_id, "reject_always") || cl_streq_ci(option_id, "abandoned") ||
            cl_streq_ci(option_id, "no")) {
            return "decline";
        }
        if (cl_streq_ci(option_id, "cancel") || cl_streq_ci(option_id, "cancelled")) {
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

static bool cl_memcasestr_pos(const char *hay,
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
        if ((unsigned char)tolower((unsigned char)hay[pos]) != first) continue;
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

static bool cl_is_b64_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=' || c == '-' || c == '_';
}

static bool cl_is_b64_blob_at(const char *line, size_t len, size_t pos) {
    size_t left = pos;
    while (left > 0 && cl_is_b64_char((unsigned char)line[left - 1]) && (pos - left) < 220u) left--;
    size_t right = pos;
    while (right < len && cl_is_b64_char((unsigned char)line[right]) && (right - left) < 220u) right++;
    return (right - left) >= 200u;
}

static bool cl_is_unescaped_quote(const char *buf, size_t idx) {
    if (buf[idx] != '"') return false;
    size_t bs = 0u;
    size_t p = idx;
    while (p > 0 && buf[p - 1] == '\\') {
        bs++;
        p--;
    }
    return (bs & 1u) == 0u;
}

static bool cl_is_boilerplate_json_key(const char *key) {
    static const char *const k_skip[] = {
        "type", "role", "uuid", "parentUuid", "logicalParentUuid",
        "sessionId", "session_id", "signature", "encrypted_content",
        "data", "cwd", "gitBranch", "version", "slug", "id",
        "call_id", "tool_use_id", "requestId", "timestamp", "model",
        "entrypoint", "permissionMode", "service_tier", "stop_reason"
    };
    if (!key || !key[0]) return false;
    for (size_t i = 0; i < sizeof(k_skip) / sizeof(k_skip[0]); i++) {
        if (strcmp(key, k_skip[i]) == 0) return true;
    }
    return false;
}

static bool cl_match_is_body_string(const char *line,
                                    size_t len,
                                    size_t match_pos,
                                    size_t *out_vs,
                                    size_t *out_ve) {
    size_t open_q = match_pos;
    bool found_open = false;
    while (open_q > 0) {
        open_q--;
        if (cl_is_unescaped_quote(line, open_q)) {
            found_open = true;
            break;
        }
    }
    if (!found_open) return false;
    size_t close_q = match_pos;
    bool found_close = false;
    while (close_q < len) {
        if (cl_is_unescaped_quote(line, close_q)) {
            found_close = true;
            break;
        }
        close_q++;
    }
    if (!found_close) close_q = len;

    size_t after = (close_q < len) ? (close_q + 1u) : len;
    while (after < len && (line[after] == ' ' || line[after] == '\t')) after++;
    if (after < len && line[after] == ':') return false;

    if (open_q > 0) {
        size_t p = open_q;
        while (p > 0 && (line[p - 1] == ' ' || line[p - 1] == '\t')) p--;
        if (p > 0 && line[p - 1] == ':') {
            p--;
            while (p > 0 && (line[p - 1] == ' ' || line[p - 1] == '\t')) p--;
            if (p > 0 && line[p - 1] == '"') {
                size_t key_end = p - 1;
                size_t key_start = key_end;
                while (key_start > 0) {
                    key_start--;
                    if (cl_is_unescaped_quote(line, key_start)) {
                        size_t klen = key_end - (key_start + 1u);
                        if (klen > 0 && klen < 64u) {
                            char key_buf[64];
                            memcpy(key_buf, line + key_start + 1u, klen);
                            key_buf[klen] = '\0';
                            if (cl_is_boilerplate_json_key(key_buf)) return false;
                        }
                        break;
                    }
                }
            }
        }
    }

    *out_vs = open_q + 1u;
    *out_ve = close_q;
    return true;
}

static void cl_extract_body_snippet(const char *line,
                                    size_t vs,
                                    size_t ve,
                                    size_t match_pos,
                                    size_t qlen,
                                    char *out,
                                    size_t out_cap) {
    out[0] = '\0';
    if (out_cap < 16u || ve <= vs) return;
    size_t ws = (match_pos > vs + 50u) ? (match_pos - 50u) : vs;
    if (ws > vs) {
        while (ws > vs && (((unsigned char)line[ws] & 0xC0u) == 0x80u)) ws--;
        if (ws > vs && line[ws - 1] == '\\') ws++;
    }
    size_t we = match_pos + qlen + 120u;
    if (we > ve) we = ve;
    if (we < ve) {
        while (we > match_pos + qlen && (((unsigned char)line[we] & 0xC0u) == 0x80u)) we--;
    }

    char raw[320];
    size_t ri = 0u;
    bool prev_sp = true;
    if (ws > vs && ri + 3u < sizeof(raw)) {
        raw[ri++] = '.';
        raw[ri++] = '.';
        raw[ri++] = '.';
        prev_sp = false;
    }
    for (size_t p = ws; p < we && ri + 4u < sizeof(raw); p++) {
        unsigned char c = (unsigned char)line[p];
        if (c == '\\' && p + 1u < we) {
            char nx = line[++p];
            if (nx == 'n' || nx == 'r' || nx == 't') {
                if (!prev_sp) {
                    raw[ri++] = ' ';
                    prev_sp = true;
                }
            } else if (nx == '"' || nx == '\\' || nx == '/') {
                raw[ri++] = nx;
                prev_sp = false;
            } else if (nx == 'u' && p + 4u < we) {
                p += 4u;
                if (!prev_sp) {
                    raw[ri++] = ' ';
                    prev_sp = true;
                }
            }
            continue;
        }
        if (c < 0x20u || c == 0x7Fu || c == ' ') {
            if (!prev_sp) {
                raw[ri++] = ' ';
                prev_sp = true;
            }
            continue;
        }
        raw[ri++] = (char)c;
        prev_sp = false;
    }
    while (ri > 0 && raw[ri - 1] == ' ') ri--;
    if (we < ve && ri + 3u < sizeof(raw)) {
        raw[ri++] = '.';
        raw[ri++] = '.';
        raw[ri++] = '.';
    }
    raw[ri] = '\0';

    char *clean = utf8_sanitize(raw, ri, NULL);
    const char *src = clean ? clean : raw;
    char *clipped = ct_clip_plain(src, 160u);
    snprintf(out, out_cap, "%s", clipped ? clipped : src);
    free(clipped);
    free(clean);
}

static bool cl_scan_line_for_body_match(const char *line,
                                        size_t len,
                                        const char *q,
                                        size_t qlen,
                                        char *out_snippet,
                                        size_t snippet_cap) {
    if (len < qlen || len > CL_SEARCH_MAX_LINE_BYTES) return false;
    size_t pos = 0u;
    size_t found = 0u;
    while (cl_memcasestr_pos(line, len, q, qlen, pos, &found)) {
        if (!cl_is_b64_blob_at(line, len, found)) {
            size_t vs = 0u, ve = 0u;
            if (cl_match_is_body_string(line, len, found, &vs, &ve)) {
                if ((ve - vs) > 11u &&
                    (strncmp(line + vs, "data:image/", 11u) == 0 ||
                     strncmp(line + vs, "data:audio/", 11u) == 0)) {
                    pos = ve;
                    continue;
                }
                cl_extract_body_snippet(line, vs, ve, found, qlen, out_snippet, snippet_cap);
                return true;
            }
        }
        pos = found + 1u;
    }
    return false;
}

static bool cl_scan_jsonl_body(const char *path,
                               const char *q,
                               size_t qlen,
                               char *chunk_buf,
                               size_t chunk_cap,
                               char *line_buf,
                               size_t line_cap,
                               char *out_snippet,
                               size_t snippet_cap) {
    if (!path || !path[0] || !q || qlen == 0u) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return false;
    }

    size_t total_read = 0u;
    size_t line_len = 0u;
    bool skip_line = false;
    bool matched = false;

    while (total_read < CL_SEARCH_MAX_FILE_BYTES && !matched) {
        size_t want = CL_SEARCH_MAX_FILE_BYTES - total_read;
        if (want > chunk_cap) want = chunk_cap;
        ssize_t nr = read(fd, chunk_buf, want);
        if (nr <= 0) break;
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
                    if (cl_scan_line_for_body_match(line_buf, line_len, q, qlen, out_snippet, snippet_cap)) {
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
        if (cl_scan_line_for_body_match(line_buf, line_len, q, qlen, out_snippet, snippet_cap)) {
            matched = true;
        }
    }
    close(fd);
    return matched;
}

typedef struct ClSearchCand {
    ClaudeThreadInfo info;
    char *path;
    bool matched_meta;
    bool matched_body;
    char snippet[224];
} ClSearchCand;

static int cl_search_cand_cmp_recency(const void *a, const void *b) {
    const ClSearchCand *ca = (const ClSearchCand *)a;
    const ClSearchCand *cb = (const ClSearchCand *)b;
    if (ca->info.recency != cb->info.recency) {
        return (ca->info.recency > cb->info.recency) ? -1 : 1;
    }
    return strcmp(ca->info.id ? ca->info.id : "", cb->info.id ? cb->info.id : "");
}

static bool cl_cand_matches_meta(const ClaudeThreadInfo *ti,
                                 const ClaudeOrgSnapshot *org,
                                 const char *q) {
    if (!ti || !q || !q[0]) return false;
    if ((ti->title && strcasestr(ti->title, q) != NULL) ||
        (ti->display_title && strcasestr(ti->display_title, q) != NULL) ||
        (ti->preview && strcasestr(ti->preview, q) != NULL) ||
        (ti->cwd && strcasestr(ti->cwd, q) != NULL) ||
        (ti->last_msg && strcasestr(ti->last_msg, q) != NULL) ||
        (ti->id && strcasestr(ti->id, q) != NULL)) {
        return true;
    }
    if (org && ti->group_id_count > 0u && ti->group_ids) {
        for (size_t gi = 0; gi < ti->group_id_count; gi++) {
            const char *gid = ti->group_ids[gi];
            if (!gid || !gid[0]) continue;
            for (size_t oi = 0; oi < org->group_count; oi++) {
                if (org->groups[oi].id && strcmp(org->groups[oi].id, gid) == 0 &&
                    org->groups[oi].name && strcasestr(org->groups[oi].name, q) != NULL) {
                    return true;
                }
            }
        }
    }
    return false;
}

static void cl_handle_search_async(ClaudeManager *cm,
                                   Client *client,
                                   const char *id,
                                   const char *nonce,
                                   yyjson_val *v) {
    const char *raw_q = cl_jstr(v, "query");
    if (!raw_q[0]) raw_q = cl_jstr(v, "q");
    while (*raw_q && isspace((unsigned char)*raw_q)) raw_q++;
    size_t qlen = strlen(raw_q);
    while (qlen > 0 && isspace((unsigned char)raw_q[qlen - 1])) qlen--;
    char query[512];
    if (qlen >= sizeof(query)) qlen = sizeof(query) - 1;
    memcpy(query, raw_q, qlen);
    query[qlen] = '\0';

    if (qlen == 0u) {
        yyjson_mut_doc *sdoc = yyjson_mut_doc_new(NULL);
        if (sdoc) {
            yyjson_mut_val *r = yyjson_mut_obj(sdoc);
            yyjson_mut_doc_set_root(sdoc, r);
            yyjson_mut_obj_add_str(sdoc, r, "t", "ack");
            yyjson_mut_obj_add_str(sdoc, r, "op", "search");
            yyjson_mut_obj_add_str(sdoc, r, "provider", "claude");
            yyjson_mut_obj_add_strcpy(sdoc, r, "id", id ? id : "");
            if (nonce && nonce[0]) yyjson_mut_obj_add_strcpy(sdoc, r, "nonce", nonce);
            yyjson_mut_obj_add_bool(sdoc, r, "ok", true);
            yyjson_mut_obj_add_val(sdoc, r, "threads", yyjson_mut_arr(sdoc));
            cl_emit_doc(cm, client, sdoc);
            yyjson_mut_doc_free(sdoc);
        }
        return;
    }

    pthread_mutex_lock(&cm->mu);
    size_t init_entries = cm->entry_count;
    pthread_mutex_unlock(&cm->mu);
    if (init_entries == 0u) {
        cl_refresh_list_impl(cm, false);
    }

    ClaudeOrgSnapshot org;
    memset(&org, 0, sizeof(org));
    ClSearchCand *cands = NULL;
    size_t cand_cnt = 0u;

    pthread_mutex_lock(&cm->mu);
    cl_org_snapshot_copy(&org, &cm->org_state);
    if (cm->entry_count > 0u) {
        cands = (ClSearchCand *)calloc(cm->entry_count, sizeof(ClSearchCand));
        if (cands) {
            for (size_t i = 0; i < cm->entry_count; i++) {
                const ClaudeEntry *e = &cm->entries[i];
                const ClaudePref *pref = NULL;
                for (size_t p = 0; p < cm->pref_count; p++) {
                    if (cm->prefs[p].id && strcmp(cm->prefs[p].id, e->id) == 0) {
                        pref = &cm->prefs[p];
                        break;
                    }
                }
                if (pref && pref->archived) continue;

                ClSearchCand *c = &cands[cand_cnt++];
                cl_thread_info_copy(&c->info, &e->info);
                c->path = cl_strdup(e->path);

                /* Apply organization placement (displayTitle, groupIds) and user pref title */
                for (size_t pl = 0; pl < org.placement_count; pl++) {
                    const ClaudeOrgPlacement *op = &org.placements[pl];
                    if (op->id && strcmp(op->id, e->id) == 0) {
                        if (op->display_title && op->display_title[0]) {
                            cl_set_str(&c->info.display_title, op->display_title);
                        }
                        if (op->group_id_count > 0u && op->group_ids && c->info.group_id_count == 0u) {
                            c->info.group_ids = (char **)calloc(op->group_id_count, sizeof(char *));
                            if (c->info.group_ids) {
                                for (size_t gi = 0; gi < op->group_id_count; gi++) {
                                    c->info.group_ids[gi] = cl_strdup(op->group_ids[gi]);
                                }
                                c->info.group_id_count = op->group_id_count;
                            }
                        }
                        break;
                    }
                }
                if (pref && pref->title && pref->title[0]) {
                    cl_set_str(&c->info.display_title, pref->title);
                }
                for (size_t a = 0; a < cm->active_count; a++) {
                    if (cm->active[a].session_id && strcmp(cm->active[a].session_id, e->id) == 0) {
                        c->info.running = cl_state_is_running(cm->active[a].state);
                        c->info.attention = cl_state_is_blocked(cm->active[a].state);
                        c->info.active = true;
                        break;
                    }
                }
                ClaudeRun *run = cl_find_run_locked(cm, e->id);
                if (run) {
                    pthread_mutex_lock(&run->mu);
                    c->info.live = true;
                    c->info.running = run->running;
                    c->info.attention = (run->perm_count > 0u);
                    pthread_mutex_unlock(&run->mu);
                }
            }
        }
    }
    pthread_mutex_unlock(&cm->mu);

    if (cand_cnt > 1u) {
        qsort(cands, cand_cnt, sizeof(ClSearchCand), cl_search_cand_cmp_recency);
    }

    size_t matched = 0u;
    /* Phase 1: Metadata match first */
    for (size_t i = 0; i < cand_cnt && matched < CL_SEARCH_MAX_RESULTS; i++) {
        if (cl_cand_matches_meta(&cands[i].info, &org, query)) {
            cands[i].matched_meta = true;
            matched++;
        }
    }

    /* Phase 2: Bounded on-demand streaming body scan across up to 250 remaining files */
    if (matched < CL_SEARCH_MAX_RESULTS && cand_cnt > 0u) {
        char *chunk_buf = (char *)malloc(CL_SEARCH_CHUNK_BYTES);
        char *line_buf = (char *)malloc(CL_SEARCH_MAX_LINE_BYTES);
        if (chunk_buf && line_buf) {
            size_t scanned = 0u;
            for (size_t i = 0; i < cand_cnt && scanned < CL_SEARCH_MAX_SCAN_FILES &&
                               matched < CL_SEARCH_MAX_RESULTS; i++) {
                if (cands[i].matched_meta || !cands[i].path || !cands[i].path[0]) continue;
                pthread_mutex_lock(&cm->mu);
                bool stop = cm->stopping;
                pthread_mutex_unlock(&cm->mu);
                if (stop) break;
                scanned++;
                if (cl_scan_jsonl_body(cands[i].path, query, qlen,
                                       chunk_buf, CL_SEARCH_CHUNK_BYTES,
                                       line_buf, CL_SEARCH_MAX_LINE_BYTES,
                                       cands[i].snippet, sizeof(cands[i].snippet))) {
                    cands[i].matched_body = true;
                    matched++;
                }
            }
        }
        free(line_buf);
        free(chunk_buf);
    }

    yyjson_mut_doc *sdoc = yyjson_mut_doc_new(NULL);
    if (sdoc) {
        yyjson_mut_val *r = yyjson_mut_obj(sdoc);
        yyjson_mut_doc_set_root(sdoc, r);
        yyjson_mut_obj_add_str(sdoc, r, "t", "ack");
        yyjson_mut_obj_add_str(sdoc, r, "op", "search");
        yyjson_mut_obj_add_str(sdoc, r, "provider", "claude");
        yyjson_mut_obj_add_strcpy(sdoc, r, "id", id ? id : "");
        if (nonce && nonce[0]) yyjson_mut_obj_add_strcpy(sdoc, r, "nonce", nonce);
        yyjson_mut_obj_add_bool(sdoc, r, "ok", true);
        yyjson_mut_val *tarr = yyjson_mut_arr(sdoc);
        /* Emit metadata matches first (recency order), then body matches (recency order) */
        for (size_t i = 0; i < cand_cnt; i++) {
            if (cands[i].matched_meta) {
                yyjson_mut_arr_append(tarr, cl_thread_info_to_json(sdoc, &cands[i].info));
            }
        }
        for (size_t i = 0; i < cand_cnt; i++) {
            if (cands[i].matched_body) {
                yyjson_mut_val *tv = cl_thread_info_to_json(sdoc, &cands[i].info);
                if (tv && cands[i].snippet[0] != '\0') {
                    yyjson_mut_obj_add_strcpy(sdoc, tv, "snippet", cands[i].snippet);
                }
                yyjson_mut_arr_append(tarr, tv);
            }
        }
        yyjson_mut_obj_add_val(sdoc, r, "threads", tarr);
        cl_emit_doc(cm, client, sdoc);
        yyjson_mut_doc_free(sdoc);
    }

    for (size_t i = 0; i < cand_cnt; i++) {
        cl_thread_info_free(&cands[i].info);
        free(cands[i].path);
    }
    free(cands);
    cl_org_snapshot_free(&org);
}

static void *cl_async_op_thread(void *arg) {
    ClaudeAsyncOp *task = (ClaudeAsyncOp *)arg;
    ClaudeManager *cm = task->cm;
    Client *client = task->client;
    const char *op = task->op;

    yyjson_doc *doc = task->json_str ? yyjson_read(task->json_str, strlen(task->json_str), 0) : NULL;
    yyjson_val *v = doc ? yyjson_doc_get_root(doc) : NULL;
    const char *id = cl_jstr(v, "id");
    const char *nonce = cl_jstr(v, "nonce");
    char err_buf[256] = {0};

    if (strcmp(op, "search") == 0) {
        cl_handle_search_async(cm, client, id, nonce, v);
    } else if (strcmp(op, "models") == 0) {
        bool ok = cl_discover_models(cm, err_buf, sizeof(err_buf));
        yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
        if (mdoc) {
            yyjson_mut_val *r = yyjson_mut_obj(mdoc);
            yyjson_mut_doc_set_root(mdoc, r);
            yyjson_mut_obj_add_str(mdoc, r, "t", "models");
            yyjson_mut_obj_add_str(mdoc, r, "provider", "claude");
            yyjson_mut_val *arr = yyjson_mut_arr(mdoc);
            pthread_mutex_lock(&cm->mu);
            for (size_t i = 0; i < cm->model_count; i++) {
                const ClaudeModel *m = &cm->models[i];
                yyjson_mut_val *mo = yyjson_mut_obj(mdoc);
                if (m->resolved && m->resolved[0]) yyjson_mut_obj_add_strcpy(mdoc, mo, "resolved", m->resolved);
                yyjson_mut_obj_add_strcpy(mdoc, mo, "slug", m->slug ? m->slug : "");
                yyjson_mut_obj_add_strcpy(mdoc, mo, "name", m->name ? m->name : "");
                if (m->description && m->description[0]) yyjson_mut_obj_add_strcpy(mdoc, mo, "description", m->description);
                yyjson_mut_obj_add_strcpy(mdoc, mo, "defaultEffort", m->default_effort ? m->default_effort : "");
                yyjson_mut_val *ea = yyjson_mut_arr(mdoc);
                for (size_t e = 0; e < m->effort_count; e++) {
                    yyjson_mut_arr_add_strcpy(mdoc, ea, m->efforts[e]);
                }
                yyjson_mut_obj_add_val(mdoc, mo, "efforts", ea);
                yyjson_mut_arr_append(arr, mo);
            }
            pthread_mutex_unlock(&cm->mu);
            yyjson_mut_obj_add_val(mdoc, r, "models", arr);
            yyjson_mut_val *def = yyjson_mut_obj(mdoc);
            yyjson_mut_obj_add_str(mdoc, def, "model", "default");
            yyjson_mut_obj_add_str(mdoc, def, "effort", "low");
            yyjson_mut_obj_add_val(mdoc, r, "default", def);
            if (!ok && err_buf[0]) yyjson_mut_obj_add_strcpy(mdoc, r, "error", err_buf);
            cl_emit_doc(cm, client, mdoc);
            yyjson_mut_doc_free(mdoc);
        }
    } else if (strcmp(op, "agents") == 0) {
        ClaudeWorkEntry *entries = NULL;
        size_t count = 0;
        bool ok = cl_list_work_entries(cm, id, &entries, &count, err_buf, sizeof(err_buf));
        yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
        if (adoc) {
            yyjson_mut_val *r = yyjson_mut_obj(adoc);
            yyjson_mut_doc_set_root(adoc, r);
            yyjson_mut_obj_add_str(adoc, r, "t", "ack");
            yyjson_mut_obj_add_str(adoc, r, "provider", "claude");
            yyjson_mut_obj_add_str(adoc, r, "op", "agents");
            yyjson_mut_obj_add_strcpy(adoc, r, "id", id);
            if (nonce[0]) yyjson_mut_obj_add_strcpy(adoc, r, "nonce", nonce);
            yyjson_mut_obj_add_bool(adoc, r, "ok", ok);
            if (!ok && err_buf[0]) yyjson_mut_obj_add_strcpy(adoc, r, "msg", err_buf);
            yyjson_mut_val *arr = yyjson_mut_arr(adoc);
            for (size_t i = 0; i < count; i++) {
                yyjson_mut_arr_append(arr, cl_thread_info_to_json(adoc, &entries[i].info));
            }
            yyjson_mut_obj_add_val(adoc, r, "agents", arr);
            cl_emit_doc(cm, client, adoc);
            yyjson_mut_doc_free(adoc);
        }
        for (size_t i = 0; i < count; i++) cl_work_entry_free(&entries[i]);
        free(entries);
    } else if (strcmp(op, "group") == 0) {
        claude_refresh_list(cm);
        ClaudeOrgSnapshot snap_copy;
        memset(&snap_copy, 0, sizeof(snap_copy));
        char *list_json = NULL;
        size_t list_len = 0;
        pthread_mutex_lock(&cm->mu);
        cl_org_snapshot_copy(&snap_copy, &cm->org_state);
        if (cm->last_list_json && cm->last_list_len > 0) {
            list_json = cl_strdup_n(cm->last_list_json, cm->last_list_len);
            list_len = cm->last_list_len;
        }
        pthread_mutex_unlock(&cm->mu);

        char **member_ids = NULL;
        size_t member_cnt = 0;
        bool ok = cl_org_group_member_ids(&snap_copy, id, &member_ids, &member_cnt);
        cl_org_snapshot_free(&snap_copy);

        if (!ok) {
            free(list_json);
            cl_send_ack(cm, client, op, id, nonce, false, "This group is no longer available",
                        NULL, NULL, false, false);
        } else if (!list_json) {
            for (size_t i = 0; i < member_cnt; i++) free(member_ids[i]);
            free(member_ids);
            cl_send_ack(cm, client, op, id, nonce, false, "Sessions are still loading",
                        NULL, NULL, false, false);
        } else {
            yyjson_doc *ldoc = yyjson_read(list_json, list_len, 0);
            free(list_json);
            yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
            if (adoc) {
                yyjson_mut_val *r = yyjson_mut_obj(adoc);
                yyjson_mut_doc_set_root(adoc, r);
                yyjson_mut_obj_add_str(adoc, r, "t", "ack");
                yyjson_mut_obj_add_str(adoc, r, "provider", "claude");
                yyjson_mut_obj_add_str(adoc, r, "op", "group");
                yyjson_mut_obj_add_strcpy(adoc, r, "id", id);
                if (nonce[0]) yyjson_mut_obj_add_strcpy(adoc, r, "nonce", nonce);
                yyjson_mut_obj_add_bool(adoc, r, "ok", true);
                yyjson_mut_val *tarr = yyjson_mut_arr(adoc);
                if (ldoc) {
                    yyjson_val *lr = yyjson_doc_get_root(ldoc);
                    yyjson_val *lt = lr ? yyjson_obj_get(lr, "threads") : NULL;
                    if (lt && yyjson_is_arr(lt)) {
                        size_t ti, tmax;
                        yyjson_val *tv;
                        yyjson_arr_foreach(lt, ti, tmax, tv) {
                            const char *tid = cl_jstr(tv, "id");
                            for (size_t m = 0; m < member_cnt; m++) {
                                if (member_ids[m] && strcmp(member_ids[m], tid) == 0) {
                                    yyjson_mut_arr_append(tarr, yyjson_val_mut_copy(adoc, tv));
                                    break;
                                }
                            }
                        }
                    }
                }
                yyjson_mut_obj_add_val(adoc, r, "threads", tarr);
                cl_emit_doc(cm, client, adoc);
                yyjson_mut_doc_free(adoc);
            }
            if (ldoc) yyjson_doc_free(ldoc);
            for (size_t i = 0; i < member_cnt; i++) free(member_ids[i]);
            free(member_ids);
        }
    } else if (strcmp(op, "release") == 0) {
        bool ok = cl_release_run_graceful(cm, id, err_buf, sizeof(err_buf));
        cl_send_ack(cm, client, op, id, nonce, ok, err_buf, NULL, NULL, false, false);
        if (ok) claude_refresh_list(cm);
    } else if (strcmp(op, "openDesktop") == 0) {
        bool ok = false;
        char cwd[PATH_MAX] = {0};
        bool has_entry = false;
        pthread_mutex_lock(&cm->mu);
        for (size_t i = 0; i < cm->entry_count; i++) {
            if (strcmp(cm->entries[i].id, id) == 0) {
                has_entry = true;
                snprintf(cwd, sizeof(cwd), "%s", cm->entries[i].info.cwd ? cm->entries[i].info.cwd : "");
                break;
            }
        }
        pthread_mutex_unlock(&cm->mu);
        if (!cm->bin[0]) {
            snprintf(err_buf, sizeof(err_buf), "Install Claude Code On This Mac");
        } else if (!has_entry || !cl_is_uuid36(id)) {
            snprintf(err_buf, sizeof(err_buf), "Claude Session Not Found");
        } else if (cl_release_run_graceful(cm, id, err_buf, sizeof(err_buf))) {
            usleep(150000);
            char *argv[] = {cm->bin, (char *)"--desktop", (char *)"--resume", (char *)id, NULL};
            StrBuf ignore;
            strbuf_init(&ignore);
            ok = cl_spawn_capture(cm, cm->bin, argv, cwd[0] ? cwd : NULL, NULL, 0, 10000, &ignore);
            strbuf_free(&ignore);
            if (!ok) snprintf(err_buf, sizeof(err_buf), "Could Not Open Session In Claude Desktop");
        }
        cl_send_ack(cm, client, op, id, nonce, ok, err_buf, NULL, NULL, false, false);
        if (ok) {
            cl_refresh_active(cm);
            claude_refresh_list(cm);
        }
    } else if (strcmp(op, "new") == 0) {
        char sid[37];
        random_uuid(sid);
        const char *raw_cwd = cl_jstr(v, "cwd");
        char cwd_buf[PATH_MAX];
        if (!raw_cwd[0] || strcmp(raw_cwd, "~") == 0) {
            snprintf(cwd_buf, sizeof(cwd_buf), "%s", cm->home_dir);
        } else if (strncmp(raw_cwd, "~/", 2) == 0) {
            snprintf(cwd_buf, sizeof(cwd_buf), "%s/%s", cm->home_dir, raw_cwd + 2);
        } else {
            snprintf(cwd_buf, sizeof(cwd_buf), "%s", raw_cwd);
        }
        const char *prompt = cl_jstr(v, "text");
        const char *p_trim = prompt;
        while (*p_trim && isspace((unsigned char)*p_trim)) p_trim++;
        size_t img_cnt = 0;
        char **imgs = cl_extract_str_array(yyjson_obj_get(v, "images"), &img_cnt);
        bool valid_req = true;
        if (!p_trim[0] && img_cnt == 0) {
            snprintf(err_buf, sizeof(err_buf), "Message Is Empty");
            valid_req = false;
        }
        for (size_t i = 0; valid_req && i < img_cnt; i++) {
            if (!cl_check_upload_img(cm->home_dir, imgs[i], err_buf, sizeof(err_buf))) {
                valid_req = false;
            }
        }
        bool ok = false;
        if (valid_req) {
            ClaudePref p = {0};
            p.model = cl_strdup(cl_jstr(v, "model"));
            p.effort = cl_strdup(cl_jstr(v, "effort"));
            const char *pm = cl_jstr(v, "permissionMode");
            p.permission = cl_strdup(pm[0] ? pm : "default");
            ClaudeRun *run = cl_start_run(cm, sid, cwd_buf, &p, false, err_buf, sizeof(err_buf));
            cl_pref_free(&p);
            if (run) {
                bool queued = false;
                ok = cl_run_send(run, prompt, imgs, img_cnt, &queued, err_buf, sizeof(err_buf));
                cl_run_unref(run);
            }
        }
        for (size_t i = 0; i < img_cnt; i++) free(imgs[i]);
        free(imgs);
        cl_send_ack(cm, client, op, id, nonce, ok, err_buf,
                    ok ? "thread" : NULL, ok ? sid : NULL, false, false);
        if (ok) claude_refresh_list(cm);
    } else if (strcmp(op, "rename") == 0) {
        bool ok = cl_rename_session(cm, id, cl_jstr(v, "text"), err_buf, sizeof(err_buf));
        cl_send_ack(cm, client, op, id, nonce, ok, err_buf, NULL, NULL, false, false);
    } else if (strcmp(op, "fork") == 0) {
        char path[PATH_MAX] = {0};
        char base_title[256] = {0};
        pthread_mutex_lock(&cm->mu);
        for (size_t i = 0; i < cm->entry_count; i++) {
            if (strcmp(cm->entries[i].id, id) == 0) {
                snprintf(path, sizeof(path), "%s", cm->entries[i].path);
                snprintf(base_title, sizeof(base_title), "%s",
                         cm->entries[i].info.title ? cm->entries[i].info.title : "");
                break;
            }
        }
        pthread_mutex_unlock(&cm->mu);
        char child[37] = {0};
        bool ok = false;
        if (!path[0]) {
            snprintf(err_buf, sizeof(err_buf), "Claude session not found");
        } else {
            ClaudePref p;
            cl_get_pref(cm, id, &p);
            const char *t0 = (p.title && p.title[0]) ? p.title : (base_title[0] ? base_title : "Chat");
            const char *turn_key = cl_jstr(v, "turnKey");
            char ftitle[512];
            snprintf(ftitle, sizeof(ftitle), "%s (fork)", t0);
            ok = ct_fork_file_at(path, id, ftitle, turn_key, child, err_buf, sizeof(err_buf));
            if (ok) {
                cl_set_str(&p.title, ftitle);
                cl_set_str(&p.parent_id, id);
                p.archived = false;
                (void)cl_set_pref(cm, child, &p);
                claude_refresh_list(cm);
            }
            cl_pref_free(&p);
        }
        cl_send_ack(cm, client, op, id, nonce, ok, err_buf,
                    ok ? "thread" : NULL, ok ? child : NULL, false, false);
    } else if (strcmp(op, "wake") == 0 || strcmp(op, "send") == 0 || strcmp(op, "compact") == 0) {
        bool takeover = cl_jbool(v, "takeover") || strcmp(op, "wake") == 0;
        ClaudeHandoffConflict conflict;
        memset(&conflict, 0, sizeof(conflict));
        ClaudeRun *run = cl_get_or_resume_run(cm, id, takeover, &conflict, err_buf, sizeof(err_buf));
        bool ok = false;
        bool queued = false;
        if (run) {
            if (strcmp(op, "send") == 0) {
                size_t img_cnt = 0;
                char **imgs = cl_extract_str_array(yyjson_obj_get(v, "images"), &img_cnt);
                ok = cl_run_send(run, cl_jstr(v, "text"), imgs, img_cnt, &queued, err_buf, sizeof(err_buf));
                for (size_t i = 0; i < img_cnt; i++) free(imgs[i]);
                free(imgs);
            } else if (strcmp(op, "compact") == 0) {
                ok = cl_run_send(run, "/compact", NULL, 0, &queued, err_buf, sizeof(err_buf));
            } else {
                ok = cl_open_session(cm, client, id, false, err_buf, sizeof(err_buf));
            }
            cl_run_unref(run);
        }
        if (!ok && conflict.is_owner_busy) {
            cl_send_owner_busy_ack(cm, client, op, id, nonce, err_buf, &conflict);
        } else {
            cl_send_ack(cm, client, op, id, nonce, ok, err_buf, NULL, NULL, true, queued);
        }
    } else if (strcmp(op, "stop") == 0) {
        ClaudeRun *run = cl_get_run_ref(cm, id);
        bool ok = false;
        if (run) {
            pthread_mutex_lock(&run->send_mu);
            pthread_mutex_lock(&run->mu);
            run->interrupted = true;
            for (size_t i = 0; i < run->queue_len; i++) {
                free(run->queue[i].text);
                for (size_t j = 0; j < run->queue[i].image_count; j++) free(run->queue[i].images[j]);
                free(run->queue[i].images);
                free(run->queue[i].content_json);
            }
            run->queue_len = 0;
            pthread_mutex_unlock(&run->mu);
            pthread_mutex_unlock(&run->send_mu);

            yyjson_mut_doc *cdoc = yyjson_mut_doc_new(NULL);
            if (cdoc) {
                yyjson_mut_val *cr = yyjson_mut_obj(cdoc);
                yyjson_mut_doc_set_root(cdoc, cr);
                yyjson_mut_obj_add_str(cdoc, cr, "subtype", "interrupt");
                ok = cl_run_control(run, cdoc, 10, err_buf, sizeof(err_buf));
                yyjson_mut_doc_free(cdoc);
            }
            cl_run_unref(run);
        } else {
            char active_id[128] = {0};
            pthread_mutex_lock(&cm->mu);
            for (size_t a = 0; a < cm->active_count; a++) {
                if (cm->active[a].session_id && strcmp(cm->active[a].session_id, id) == 0) {
                    snprintf(active_id, sizeof(active_id), "%s", cm->active[a].id ? cm->active[a].id : "");
                    break;
                }
            }
            pthread_mutex_unlock(&cm->mu);
            if (active_id[0] && cm->bin[0]) {
                char *argv[] = {cm->bin, (char *)"stop", active_id, NULL};
                StrBuf ignore;
                strbuf_init(&ignore);
                ok = cl_spawn_capture(cm, cm->bin, argv, NULL, NULL, 0, 10000, &ignore);
                strbuf_free(&ignore);
                if (!ok) snprintf(err_buf, sizeof(err_buf), "Could Not Stop Claude");
            } else {
                snprintf(err_buf, sizeof(err_buf), "Claude Is Not Running");
            }
        }
        cl_send_ack(cm, client, op, id, nonce, ok, err_buf, NULL, NULL, false, false);
    } else if (strcmp(op, "approve") == 0 || strcmp(op, "answer") == 0) {
        ClaudeRun *run = cl_get_run_ref(cm, id);
        bool ok = false;
        const char *req_id = cl_jstr(v, "reqId");
        const char *decision = cl_jstr(v, "decision");
        const char *option_id = cl_jstr(v, "optionId");
        bool is_answer = (strcmp(op, "answer") == 0);
        const char *eff_dec = is_answer ? NULL : cl_resolve_approve_decision(option_id, decision);
        if (!run) {
            snprintf(err_buf, sizeof(err_buf), "Claude Session Is Not Managed Here");
        } else if (!is_answer && !eff_dec) {
            snprintf(err_buf, sizeof(err_buf), "Unknown Approval Decision");
        } else {
            ClaudePermission perm = {0};
            bool found_p = false;
            bool answer_invalid = false;
            pthread_mutex_lock(&run->mu);
            for (size_t i = 0; i < run->perm_count; i++) {
                if (strcmp(run->perms[i].req_id, req_id) == 0) {
                    if (is_answer) {
                        if (!run->perms[i].tool || strcmp(run->perms[i].tool, "AskUserQuestion") != 0) {
                            snprintf(err_buf, sizeof(err_buf), "Request Is Not A Question");
                            answer_invalid = true;
                            break;
                        }
                        yyjson_val *ans_obj = yyjson_obj_get(v, "answers");
                        yyjson_doc *qdoc = run->perms[i].input_json
                                               ? yyjson_read(run->perms[i].input_json,
                                                             strlen(run->perms[i].input_json), 0)
                                               : NULL;
                        yyjson_val *qs = qdoc ? yyjson_obj_get(yyjson_doc_get_root(qdoc), "questions") : NULL;
                        size_t qcnt = (qs && yyjson_is_arr(qs)) ? yyjson_arr_size(qs) : 0;
                        bool all_valid = (ans_obj && yyjson_is_obj(ans_obj) &&
                                          yyjson_obj_size(ans_obj) == qcnt);
                        for (size_t qi = 0; all_valid && qi < qcnt; qi++) {
                            char qk[32];
                            snprintf(qk, sizeof(qk), "%zu", qi);
                            yyjson_val *av = yyjson_obj_get(ans_obj, qk);
                            size_t str_cnt = 0;
                            if (av && yyjson_is_arr(av)) {
                                size_t ai, amax;
                                yyjson_val *ae;
                                yyjson_arr_foreach(av, ai, amax, ae) {
                                    if (yyjson_is_str(ae) && yyjson_get_str(ae)[0] != '\0') str_cnt++;
                                }
                            }
                            if (str_cnt == 0) all_valid = false;
                        }
                        if (qdoc) yyjson_doc_free(qdoc);
                        if (!all_valid) {
                            snprintf(err_buf, sizeof(err_buf), "Answer Every Question");
                            answer_invalid = true;
                            break;
                        }
                    }
                    perm = run->perms[i];
                    if (i + 1 < run->perm_count) {
                        memmove(&run->perms[i], &run->perms[i + 1],
                                (run->perm_count - i - 1) * sizeof(ClaudePermission));
                    }
                    run->perm_count--;
                    if (!run->running && run->queue_len == 0 && run->perm_count == 0) {
                        run->idle_since_ms = monotonic_ms();
                    }
                    found_p = true;
                    break;
                }
            }
            pthread_mutex_unlock(&run->mu);

            if (answer_invalid) {
                /* err_buf already populated; permission left pending */
            } else if (!found_p) {
                snprintf(err_buf, sizeof(err_buf), "Request Is No Longer Pending");
            } else {
                yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
                if (rdoc) {
                    yyjson_mut_val *rr = yyjson_mut_obj(rdoc);
                    yyjson_mut_doc_set_root(rdoc, rr);
                    yyjson_mut_obj_add_str(rdoc, rr, "type", "control_response");
                    yyjson_mut_val *outer = yyjson_mut_obj(rdoc);
                    yyjson_mut_obj_add_str(rdoc, outer, "subtype", "success");
                    yyjson_mut_obj_add_strcpy(rdoc, outer, "request_id", req_id);
                    yyjson_mut_val *inner = yyjson_mut_obj(rdoc);

                    if (is_answer || (eff_dec && (strcmp(eff_dec, "accept") == 0 ||
                                                  strcmp(eff_dec, "acceptForSession") == 0))) {
                        yyjson_mut_obj_add_str(rdoc, inner, "behavior", "allow");
                        yyjson_doc *idoc = perm.input_json
                                               ? yyjson_read(perm.input_json, strlen(perm.input_json), 0)
                                               : NULL;
                        yyjson_mut_val *uinput = idoc
                                                     ? yyjson_val_mut_copy(rdoc, yyjson_doc_get_root(idoc))
                                                     : yyjson_mut_obj(rdoc);
                        if (is_answer && idoc) {
                            yyjson_val *ans_obj = yyjson_obj_get(v, "answers");
                            yyjson_val *qs = yyjson_obj_get(yyjson_doc_get_root(idoc), "questions");
                            yyjson_mut_val *vals = yyjson_mut_obj(rdoc);
                            if (qs && yyjson_is_arr(qs) && ans_obj && yyjson_is_obj(ans_obj)) {
                                size_t qi, qmax;
                                yyjson_val *qv;
                                yyjson_arr_foreach(qs, qi, qmax, qv) {
                                    char qk[32];
                                    snprintf(qk, sizeof(qk), "%zu", qi);
                                    yyjson_val *av = yyjson_obj_get(ans_obj, qk);
                                    StrBuf jb;
                                    strbuf_init(&jb);
                                    if (av && yyjson_is_arr(av)) {
                                        size_t ai, amax;
                                        yyjson_val *ae;
                                        yyjson_arr_foreach(av, ai, amax, ae) {
                                            if (yyjson_is_str(ae)) {
                                                if (jb.len > 0) strbuf_append_str(&jb, ", ");
                                                strbuf_append_str(&jb, yyjson_get_str(ae));
                                            }
                                        }
                                    }
                                    yyjson_mut_obj_add(vals,
                                                       yyjson_mut_strcpy(rdoc, cl_jstr(qv, "question")),
                                                       yyjson_mut_strcpy(rdoc, jb.data ? jb.data : ""));
                                    strbuf_free(&jb);
                                }
                            }
                            yyjson_mut_obj_put(uinput, yyjson_mut_str(rdoc, "answers"), vals);
                        }
                        yyjson_mut_obj_add_val(rdoc, inner, "updatedInput", uinput);
                        if (idoc) yyjson_doc_free(idoc);

                        if (eff_dec && strcmp(eff_dec, "acceptForSession") == 0 && perm.suggestions_json) {
                            yyjson_doc *sdoc = yyjson_read(perm.suggestions_json, strlen(perm.suggestions_json), 0);
                            if (sdoc && yyjson_is_arr(yyjson_doc_get_root(sdoc))) {
                                yyjson_mut_val *sarr = yyjson_mut_arr(rdoc);
                                size_t si, smax;
                                yyjson_val *sv;
                                yyjson_arr_foreach(yyjson_doc_get_root(sdoc), si, smax, sv) {
                                    if (yyjson_is_obj(sv)) {
                                        yyjson_mut_val *sc = yyjson_val_mut_copy(rdoc, sv);
                                        yyjson_mut_obj_put(sc, yyjson_mut_str(rdoc, "destination"),
                                                           yyjson_mut_str(rdoc, "session"));
                                        yyjson_mut_arr_append(sarr, sc);
                                    }
                                }
                                yyjson_mut_obj_add_val(rdoc, inner, "updatedPermissions", sarr);
                            }
                            if (sdoc) yyjson_doc_free(sdoc);
                        }
                    } else {
                        yyjson_mut_obj_add_str(rdoc, inner, "behavior", "deny");
                        yyjson_mut_obj_add_str(rdoc, inner, "message", "Declined By The User");
                    }
                    yyjson_mut_obj_add_val(rdoc, outer, "response", inner);
                    yyjson_mut_obj_add_val(rdoc, rr, "response", outer);
                    ok = cl_run_write_json(run, rdoc);
                    yyjson_mut_doc_free(rdoc);
                }
                free(perm.req_id);
                free(perm.tool);
                free(perm.input_json);
                free(perm.suggestions_json);
                cl_run_publish(run, true);
            }
        }
        if (run) cl_run_unref(run);
        cl_send_ack(cm, client, op, id, nonce, ok, err_buf, NULL, NULL, false, false);
    } else if (strcmp(op, "settings") == 0) {
        ClaudePref p;
        cl_get_pref(cm, id, &p);
        const char *mod = cl_jstr(v, "model");
        const char *eff = cl_jstr(v, "effort");
        const char *pm = cl_jstr(v, "permissionMode");
        bool ok = true;
        if (eff[0] && !cl_valid_effort(eff)) {
            ok = false;
            snprintf(err_buf, sizeof(err_buf), "Unknown Claude Effort");
        } else if (pm[0] && !cl_valid_perm(pm)) {
            ok = false;
            snprintf(err_buf, sizeof(err_buf), "Unknown Claude Permission Mode");
        } else {
            if (mod[0]) cl_set_str(&p.model, mod);
            if (eff[0]) cl_set_str(&p.effort, eff);
            if (pm[0]) cl_set_str(&p.permission, pm);

            ClaudeRun *run = cl_get_run_ref(cm, id);
            if (run) {
                pthread_mutex_lock(&run->send_mu);
                pthread_mutex_lock(&run->mu);
                bool running = run->running;
                char old_eff[64];
                snprintf(old_eff, sizeof(old_eff), "%s", run->options.effort ? run->options.effort : "");
                pthread_mutex_unlock(&run->mu);

                if (running) {
                    ok = false;
                    snprintf(err_buf, sizeof(err_buf), "Change Settings After The Turn Finishes");
                } else if (p.effort && strcmp(p.effort, old_eff) != 0) {
                    /* P1 #8: Graceful stdin close + wait up to 5s on run->cv before kill */
                    cl_run_close_stdin(run);
                    struct timespec ts_w;
                    clock_gettime(CLOCK_REALTIME, &ts_w);
                    ts_w.tv_sec += 5;
                    pthread_mutex_lock(&run->mu);
                    while (!run->done) {
                        if (pthread_cond_timedwait(&run->cv, &run->mu, &ts_w) == ETIMEDOUT) break;
                    }
                    bool done_now = run->done;
                    pthread_mutex_unlock(&run->mu);
                    if (!done_now) {
                        cl_run_kill(run);
                        clock_gettime(CLOCK_REALTIME, &ts_w);
                        ts_w.tv_sec += 2;
                        pthread_mutex_lock(&run->mu);
                        while (!run->done) {
                            if (pthread_cond_timedwait(&run->cv, &run->mu, &ts_w) == ETIMEDOUT) break;
                        }
                        pthread_mutex_unlock(&run->mu);
                    }
                } else {
                    if (p.model && p.model[0]) {
                        yyjson_mut_doc *cdoc = yyjson_mut_doc_new(NULL);
                        if (cdoc) {
                            yyjson_mut_val *cr = yyjson_mut_obj(cdoc);
                            yyjson_mut_doc_set_root(cdoc, cr);
                            yyjson_mut_obj_add_str(cdoc, cr, "subtype", "set_model");
                            yyjson_mut_obj_add_strcpy(cdoc, cr, "model", p.model);
                            ok = cl_run_control(run, cdoc, 10, err_buf, sizeof(err_buf));
                            yyjson_mut_doc_free(cdoc);
                        }
                    }
                    if (ok && p.permission && p.permission[0]) {
                        yyjson_mut_doc *cdoc = yyjson_mut_doc_new(NULL);
                        if (cdoc) {
                            yyjson_mut_val *cr = yyjson_mut_obj(cdoc);
                            yyjson_mut_doc_set_root(cdoc, cr);
                            yyjson_mut_obj_add_str(cdoc, cr, "subtype", "set_permission_mode");
                            yyjson_mut_obj_add_strcpy(cdoc, cr, "mode", p.permission);
                            ok = cl_run_control(run, cdoc, 10, err_buf, sizeof(err_buf));
                            yyjson_mut_doc_free(cdoc);
                        }
                    }
                    if (ok) {
                        char *res_mod = (p.model && p.model[0]) ? cl_resolved_model(cm, p.model) : NULL;
                        pthread_mutex_lock(&run->mu);
                        cl_pref_copy(&run->options, &p);
                        if (res_mod && res_mod[0]) cl_set_str(&run->view->meta.model, res_mod);
                        pthread_mutex_unlock(&run->mu);
                        free(res_mod);
                        cl_run_publish(run, true);
                    }
                }
                pthread_mutex_unlock(&run->send_mu);
                cl_run_unref(run);
            }
            if (ok) {
                ok = cl_set_pref(cm, id, &p);
                if (!ok) snprintf(err_buf, sizeof(err_buf), "Could Not Save Settings");
            }
        }
        cl_pref_free(&p);
        cl_send_ack(cm, client, op, id, nonce, ok, err_buf, NULL, NULL, false, false);
        if (ok) {
            char ign[128];
            (void)cl_open_session(cm, client, id, false, ign, sizeof(ign));
        }
    } else if (strcmp(op, "archive") == 0 || strcmp(op, "unarchive") == 0) {
        bool busy = false;
        pthread_mutex_lock(&cm->mu);
        for (size_t a = 0; a < cm->active_count; a++) {
            if (cm->active[a].session_id && strcmp(cm->active[a].session_id, id) == 0) {
                busy = true;
                break;
            }
        }
        ClaudeRun *run = cl_find_run_locked(cm, id);
        if (run) {
            pthread_mutex_lock(&run->mu);
            if (run->running) busy = true;
            pthread_mutex_unlock(&run->mu);
        }
        pthread_mutex_unlock(&cm->mu);
        bool ok = false;
        if (busy) {
            snprintf(err_buf, sizeof(err_buf), "Stop This Session Before Archiving");
        } else {
            ClaudePref p;
            cl_get_pref(cm, id, &p);
            p.archived = (strcmp(op, "archive") == 0);
            ok = cl_set_pref(cm, id, &p);
            cl_pref_free(&p);
            if (!ok) snprintf(err_buf, sizeof(err_buf), "Could Not Update Archive State");
            claude_refresh_list(cm);
        }
        cl_send_ack(cm, client, op, id, nonce, ok, err_buf, NULL, NULL, false, false);
    }

    if (doc) yyjson_doc_free(doc);
    free(task->op);
    free(task->json_str);
    free(task);

    pthread_mutex_lock(&cm->mu);
    cm->active_workers--;
    pthread_cond_broadcast(&cm->cv);
    pthread_mutex_unlock(&cm->mu);
    return NULL;
}

static bool cl_spawn_async_op(ClaudeManager *cm, Client *client, const char *op, yyjson_val *root) {
    pthread_mutex_lock(&cm->mu);
    if (cm->stopping) {
        pthread_mutex_unlock(&cm->mu);
        return false;
    }
    ClaudeAsyncOp *task = (ClaudeAsyncOp *)calloc(1, sizeof(*task));
    if (!task) {
        pthread_mutex_unlock(&cm->mu);
        return false;
    }
    task->cm = cm;
    task->client = client;
    task->op = cl_strdup(op);
    task->json_str = root ? yyjson_val_write(root, 0, NULL) : NULL;
    cm->active_workers++;
    pthread_mutex_unlock(&cm->mu);

    pthread_t tid;
    if (pthread_create(&tid, NULL, cl_async_op_thread, task) == 0) {
        pthread_detach(tid);
        return true;
    }
    pthread_mutex_lock(&cm->mu);
    cm->active_workers--;
    pthread_cond_broadcast(&cm->cv);
    pthread_mutex_unlock(&cm->mu);
    free(task->op);
    free(task->json_str);
    free(task);
    return false;
}

static void *cl_async_refresh_thread(void *arg) {
    ClaudeManager *cm = (ClaudeManager *)arg;
    claude_refresh_list(cm);
    pthread_mutex_lock(&cm->mu);
    cm->refresh_pending = false;
    cm->active_workers--;
    pthread_cond_broadcast(&cm->cv);
    pthread_mutex_unlock(&cm->mu);
    return NULL;
}

static void cl_request_refresh(ClaudeManager *cm) {
    pthread_mutex_lock(&cm->mu);
    if (cm->stopping || cm->refresh_pending) {
        pthread_mutex_unlock(&cm->mu);
        return;
    }
    cm->refresh_pending = true;
    cm->active_workers++;
    pthread_mutex_unlock(&cm->mu);
    pthread_t tid;
    if (pthread_create(&tid, NULL, cl_async_refresh_thread, cm) == 0) {
        pthread_detach(tid);
    } else {
        pthread_mutex_lock(&cm->mu);
        cm->refresh_pending = false;
        cm->active_workers--;
        pthread_cond_broadcast(&cm->cv);
        pthread_mutex_unlock(&cm->mu);
    }
}

/* --- Public API (include/types.h) --- */

ClaudeManager *claude_create(Hub *hub, const RelayConfig *cfg) {
    ClaudeManager *cm = (ClaudeManager *)calloc(1, sizeof(*cm));
    if (!cm) return NULL;
    cm->hub = hub;
    const char *home = (cfg && cfg->home_dir[0]) ? cfg->home_dir : NULL;
#ifdef _WIN32
    if (!home || !home[0]) home = getenv("USERPROFILE");
#endif
    if (!home || !home[0]) home = getenv("HOME");
    snprintf(cm->home_dir, sizeof(cm->home_dir), "%s", home ? home : "");
    snprintf(cm->root_dir, sizeof(cm->root_dir), "%s/.claude/projects", cm->home_dir);
    snprintf(cm->prefs_path, sizeof(cm->prefs_path), "%s/.fastcontrol/claude-state.json", cm->home_dir);
    cl_find_binary(cm->home_dir, cm->bin);

    pthread_mutex_init(&cm->mu, NULL);
    pthread_cond_init(&cm->cv, NULL);
    pthread_mutex_init(&cm->client_mu, NULL);
    pthread_mutex_init(&cm->refresh_mu, NULL);
    pthread_mutex_init(&cm->models_mu, NULL);
    pthread_cond_init(&cm->models_cv, NULL);
    pthread_mutex_init(&cm->work_mu, NULL);
    atomic_init(&cm->list_dirty, true);
    atomic_init(&cm->last_agents_cli_ms, 0u);

    cl_load_prefs(cm);
    return cm;
}

void claude_start(ClaudeManager *cm) {
    if (!cm) return;
    pthread_mutex_lock(&cm->mu);
    if (cm->started || cm->stopping) {
        pthread_mutex_unlock(&cm->mu);
        return;
    }
    cm->started = true;
    pthread_mutex_unlock(&cm->mu);

    if (pthread_create(&cm->bg_thread, NULL, cl_bg_thread_main, cm) == 0) {
        cm->bg_started = true;
    }
}

void claude_stop(ClaudeManager *cm) {
    if (!cm) return;
    ClaudeRun **to_kill = NULL;
    size_t kill_cnt = 0;

    pthread_mutex_lock(&cm->mu);
    cm->stopping = true;
    pthread_cond_broadcast(&cm->cv);
    if (cm->run_count > 0) {
        to_kill = (ClaudeRun **)calloc(cm->run_count, sizeof(ClaudeRun *));
        if (to_kill) {
            for (size_t i = 0; i < cm->run_count; i++) {
                cm->runs[i]->refcount++;
                to_kill[kill_cnt++] = cm->runs[i];
            }
        }
    }
    pthread_mutex_unlock(&cm->mu);

    if (cm->hub) {
        hub_wake_waiters(cm->hub);
    }

    /* Never hold cm->mu while locking run->write_mu / run->mu (P2 #22) */
    for (size_t i = 0; i < kill_cnt; i++) {
        cl_run_kill(to_kill[i]);
        cl_run_unref(to_kill[i]);
    }
    free(to_kill);

    if (cm->bg_started) {
        pthread_join(cm->bg_thread, NULL);
        cm->bg_started = false;
    }

    /* Wait up to 5s for active workers, then escalate remaining child PIDs to SIGKILL */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    bool escalate = false;
    pthread_mutex_lock(&cm->mu);
    while (cm->active_workers > 0) {
        if (pthread_cond_timedwait(&cm->cv, &cm->mu, &ts) == ETIMEDOUT) {
            escalate = true;
            break;
        }
    }
    ClaudeRun **rem = NULL;
    size_t rem_cnt = 0;
    if (escalate && cm->run_count > 0) {
        rem = (ClaudeRun **)calloc(cm->run_count, sizeof(ClaudeRun *));
        if (rem) {
            for (size_t i = 0; i < cm->run_count; i++) {
                cm->runs[i]->refcount++;
                rem[rem_cnt++] = cm->runs[i];
            }
        }
    }
    pthread_mutex_unlock(&cm->mu);

    for (size_t i = 0; i < rem_cnt; i++) {
        cl_run_sigkill(rem[i]);
        cl_run_unref(rem[i]);
    }
    free(rem);

    pthread_mutex_lock(&cm->mu);
    while (cm->active_workers > 0) {
        pthread_cond_wait(&cm->cv, &cm->mu);
    }
    pthread_mutex_unlock(&cm->mu);
}

void claude_destroy(ClaudeManager *cm) {
    if (!cm) return;
    claude_stop(cm);

    for (size_t i = 0; i < cm->run_count; i++) {
        cl_run_free(cm->runs[i]);
    }
    free(cm->runs);
    for (size_t i = 0; i < cm->entry_count; i++) cl_entry_free(&cm->entries[i]);
    free(cm->entries);
    for (size_t i = 0; i < cm->pref_count; i++) cl_pref_free(&cm->prefs[i]);
    free(cm->prefs);
    for (size_t i = 0; i < cm->active_count; i++) cl_active_free(&cm->active[i]);
    free(cm->active);
    for (size_t i = 0; i < cm->prev_active_count; i++) cl_prev_active_free(&cm->prev_active[i]);
    free(cm->prev_active);
    claude_registry_free(&cm->registry);
    cl_org_snapshot_free(&cm->org_state);
    for (size_t i = 0; i < cm->model_count; i++) cl_model_free(&cm->models[i]);
    free(cm->models);
    for (size_t i = 0; i < cm->watch_count; i++) cl_watch_free(&cm->watches[i]);
    free(cm->watches);
    for (size_t i = 0; i < cm->watched_mod_count; i++) free(cm->watched_mods[i].id);
    free(cm->watched_mods);
    for (size_t i = 0; i < cm->work_index_count; i++) {
        if (cm->work_indexes[i]) {
            free(cm->work_indexes[i]->path);
            ct_work_index_free(&cm->work_indexes[i]->idx);
            free(cm->work_indexes[i]);
        }
    }
    free(cm->work_indexes);
    free(cm->clients);
    free(cm->last_list_json);

    pthread_mutex_destroy(&cm->work_mu);
    pthread_cond_destroy(&cm->models_cv);
    pthread_mutex_destroy(&cm->models_mu);
    pthread_mutex_destroy(&cm->refresh_mu);
    pthread_mutex_destroy(&cm->client_mu);
    pthread_cond_destroy(&cm->cv);
    pthread_mutex_destroy(&cm->mu);
    free(cm);
}

bool claude_available(const ClaudeManager *cm) {
    return cm != NULL && cm->bin[0] != '\0';
}

size_t claude_running_count(const ClaudeManager *cm) {
    return cm ? atomic_load(&cm->running_count) : 0u;
}

void claude_append_active_sessions(ClaudeManager *cm, yyjson_mut_doc *doc, yyjson_mut_val *arr) {
    if (!cm || !doc || !arr) return;
    pthread_mutex_lock(&cm->mu);
    for (size_t i = 0u; i < cm->run_count; i++) {
        ClaudeRun *r = cm->runs[i];
        if (!r) continue;
        pthread_mutex_lock(&r->mu);
        bool running = r->alive && r->running;
        bool needs_you = r->alive && r->perm_count > 0u;
        if (running || needs_you) {
            const char *title = (r->view && r->view->meta.title && r->view->meta.title[0])
                ? r->view->meta.title : "Claude";
            yyjson_mut_val *o = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, o, "provider", "claude");
            yyjson_mut_obj_add_strcpy(doc, o, "id", r->id);
            yyjson_mut_obj_add_strcpy(doc, o, "title", title);
            yyjson_mut_obj_add_bool(doc, o, "running", running);
            yyjson_mut_obj_add_bool(doc, o, "needsYou", needs_you);
            yyjson_mut_obj_add_bool(doc, o, "hasSwarm", false);
            yyjson_mut_obj_add_bool(doc, o, "swarmActive", false);
            yyjson_mut_obj_add_int(doc, o, "swarmWorking", 0);
            yyjson_mut_obj_add_int(doc, o, "swarmTotal", 0);
            yyjson_mut_obj_add_sint(doc, o, "updatedAt", (int64_t)unix_time_ms());
            yyjson_mut_arr_add_val(arr, o);
        }
        pthread_mutex_unlock(&r->mu);
    }
    pthread_mutex_unlock(&cm->mu);
}

static char *cl_turn_file_items_diff(const CtTranscript *tr, const char *key) {
    if (!tr) return cl_strdup("");
    StrBuf b;
    strbuf_init(&b);
    for (size_t ti = 0; ti < tr->turn_count; ti++) {
        const CtTurn *t = &tr->turns[ti];
        if (key && key[0] && (!t->key || strcmp(t->key, key) != 0)) {
            continue;
        }
        for (size_t ii = 0; ii < t->item_count; ii++) {
            const CtItem *it = &t->items[ii];
            if (it->k && strcmp(it->k, "file") == 0 && it->body && it->body[0]) {
                strbuf_append_str(&b, it->body);
                if (b.len == 0 || b.data[b.len - 1] != '\n') {
                    strbuf_append(&b, "\n", 1);
                }
            }
        }
    }
    return b.data ? b.data : cl_strdup("");
}

void claude_send_threads(ClaudeManager *cm, Client *client) {
    if (!cm || !client) return;
    cl_register_client(cm, client);

    pthread_mutex_lock(&cm->mu);
    char *copy = cm->last_list_json ? cl_strdup_n(cm->last_list_json, cm->last_list_len) : NULL;
    size_t len = copy ? cm->last_list_len : 0;
    pthread_mutex_unlock(&cm->mu);

    if (!copy) {
        claude_refresh_list(cm);
        pthread_mutex_lock(&cm->mu);
        copy = cm->last_list_json ? cl_strdup_n(cm->last_list_json, cm->last_list_len) : NULL;
        len = copy ? cm->last_list_len : 0;
        pthread_mutex_unlock(&cm->mu);
    } else {
        cl_request_refresh(cm);
    }

    if (copy) {
        cl_push_safe(cm, client, copy, len);
        free(copy);
    }
}

void claude_send_models(ClaudeManager *cm, Client *client) {
    if (!cm || !client) return;
    cl_register_client(cm, client);
    (void)cl_spawn_async_op(cm, client, "models", NULL);
}

void claude_send_projects(ClaudeManager *cm, Client *client) {
    if (!cm || !client) return;
    cl_send_projects_for(cm, client, "");
}

void claude_client_closed(ClaudeManager *cm, Client *client) {
    if (!cm || !client) return;
    /* Strict lock hierarchy: client_mu -> cm->mu (prevents zombie watch insertion race) */
    pthread_mutex_lock(&cm->client_mu);
    for (size_t i = 0; i < cm->client_count; i++) {
        if (cm->clients[i] == client) {
            cm->clients[i] = cm->clients[--cm->client_count];
            break;
        }
    }
    pthread_mutex_lock(&cm->mu);
    size_t wi = 0;
    for (size_t i = 0; i < cm->watch_count; i++) {
        if (cm->watches[i].client == client) {
            cl_watch_free(&cm->watches[i]);
        } else {
            if (wi != i) cm->watches[wi] = cm->watches[i];
            wi++;
        }
    }
    cm->watch_count = wi;
    pthread_mutex_unlock(&cm->mu);
    pthread_mutex_unlock(&cm->client_mu);
}

bool claude_handle_ws(ClaudeManager *cm, Client *client, const char *msg_type, yyjson_val *root) {
    if (!cm || !client || !msg_type) return false;
    cl_register_client(cm, client);

    const char *id = cl_jstr(root, "id");
    const char *nonce = cl_jstr(root, "nonce");
    char err_buf[256] = {0};

    if (cl_is_work_id(id) && cl_is_agent_control_op(msg_type)) {
        cl_send_ack(cm, client, msg_type, id, nonce, false,
                    "Subagent Chats Are Read Only. Use The Parent Chat To Direct The Agent",
                    NULL, NULL, false, false);
        return true;
    }

    if (strcmp(msg_type, "threads") == 0) {
        claude_send_threads(cm, client);
        return true;
    }
    if (strcmp(msg_type, "models") == 0) {
        claude_send_models(cm, client);
        return true;
    }
    if (strcmp(msg_type, "projects") == 0) {
        cl_send_projects_for(cm, client, "");
        return true;
    }
    if (strcmp(msg_type, "project") == 0) {
        cl_send_projects_for(cm, client, cl_jstr(root, "cwd"));
        return true;
    }
    if (strcmp(msg_type, "search") == 0) {
        if (!cl_spawn_async_op(cm, client, "search", root)) {
            cl_send_ack(cm, client, "search", id, nonce, false, "Claude Manager Is Stopping",
                        NULL, NULL, false, false);
        }
        return true;
    }
    if (strcmp(msg_type, "open") == 0 || strcmp(msg_type, "more") == 0) {
        bool is_more = (strcmp(msg_type, "more") == 0);
        bool ok = false;
        if (cl_is_work_id(id)) {
            char parent[128] = {0};
            pthread_mutex_lock(&cm->mu);
            for (size_t i = 0; i < cm->watch_count; i++) {
                if (cm->watches[i].client == client && strcmp(cm->watches[i].id, id) == 0 &&
                    cm->watches[i].parent) {
                    snprintf(parent, sizeof(parent), "%s", cm->watches[i].parent);
                    break;
                }
            }
            pthread_mutex_unlock(&cm->mu);
            if (!parent[0]) {
                snprintf(err_buf, sizeof(err_buf), "Open This Subagent From Its Parent Chat");
            } else {
                ok = cl_open_work(cm, client, parent, id, is_more, err_buf, sizeof(err_buf));
            }
        } else {
            ok = cl_open_session(cm, client, id, is_more, err_buf, sizeof(err_buf));
        }
        cl_send_ack(cm, client, msg_type, id, nonce, ok, err_buf, NULL, NULL, false, false);
        return true;
    }
    if (strcmp(msg_type, "agentOpen") == 0) {
        bool ok = cl_open_work(cm, client, cl_jstr(root, "parent"), id, false, err_buf, sizeof(err_buf));
        cl_send_ack(cm, client, msg_type, id, nonce, ok, err_buf, NULL, NULL, false, false);
        return true;
    }
    if (strcmp(msg_type, "close") == 0) {
        pthread_mutex_lock(&cm->mu);
        size_t wi = 0;
        for (size_t i = 0; i < cm->watch_count; i++) {
            if (cm->watches[i].client == client && strcmp(cm->watches[i].id, id) == 0) {
                cl_watch_free(&cm->watches[i]);
            } else {
                if (wi != i) cm->watches[wi] = cm->watches[i];
                wi++;
            }
        }
        cm->watch_count = wi;
        pthread_mutex_unlock(&cm->mu);
        return true;
    }
    if (strcmp(msg_type, "diff") == 0) {
        const char *key = cl_jstr(root, "key");
        char *text = NULL;
        if (cl_is_work_id(id)) {
            char parent[128] = {0};
            int win = 15;
            pthread_mutex_lock(&cm->mu);
            for (size_t i = 0; i < cm->watch_count; i++) {
                if (cm->watches[i].client == client && strcmp(cm->watches[i].id, id) == 0 &&
                    cm->watches[i].parent) {
                    snprintf(parent, sizeof(parent), "%s", cm->watches[i].parent);
                    if (cm->watches[i].window > 0) win = cm->watches[i].window;
                    break;
                }
            }
            pthread_mutex_unlock(&cm->mu);
            if (!parent[0]) {
                cl_send_ack(cm, client, "diff", id, nonce, false,
                            "Open This Subagent From Its Parent Chat", NULL, NULL, false, false);
                return true;
            }
            ClaudeWorkEntry *entries = NULL;
            size_t count = 0;
            if (!cl_list_work_entries(cm, parent, &entries, &count, err_buf, sizeof(err_buf))) {
                cl_send_ack(cm, client, "diff", id, nonce, false, err_buf, NULL, NULL, false, false);
                return true;
            }
            ClaudeWorkEntry *target = NULL;
            for (size_t i = 0; i < count; i++) {
                if (entries[i].info.id && strcmp(entries[i].info.id, id) == 0) {
                    target = &entries[i];
                    break;
                }
            }
            if (!target) {
                for (size_t i = 0; i < count; i++) cl_work_entry_free(&entries[i]);
                free(entries);
                cl_send_ack(cm, client, "diff", id, nonce, false,
                            "Subagent Does Not Belong To This Chat", NULL, NULL, false, false);
                return true;
            }
            if (target->info.kind && strcmp(target->info.kind, "agent") == 0) {
                CtTranscript *v = ct_read_file(target->path, win, 8 * 1024 * 1024, true, cm->home_dir);
                if (!v) {
                    for (size_t i = 0; i < count; i++) cl_work_entry_free(&entries[i]);
                    free(entries);
                    cl_send_ack(cm, client, "diff", id, nonce, false,
                                "This Background Output Is No Longer Available", NULL, NULL, false, false);
                    return true;
                }
                text = key[0] ? cl_strdup(ct_diff_get(v, key)) : ct_diff_all(v);
                if (!text || !text[0]) {
                    free(text);
                    text = cl_turn_file_items_diff(v, key);
                }
                ct_free(v);
            }
            for (size_t i = 0; i < count; i++) cl_work_entry_free(&entries[i]);
            free(entries);
        } else {
            ClaudeRun *run = cl_get_run_ref(cm, id);
            if (run) {
                pthread_mutex_lock(&run->mu);
                text = key[0] ? cl_strdup(ct_diff_get(run->view, key)) : ct_diff_all(run->view);
                if (!text || !text[0]) {
                    free(text);
                    text = cl_turn_file_items_diff(run->view, key);
                }
                pthread_mutex_unlock(&run->mu);
                cl_run_unref(run);
            } else {
                char path[PATH_MAX] = {0};
                pthread_mutex_lock(&cm->mu);
                for (size_t i = 0; i < cm->entry_count; i++) {
                    if (strcmp(cm->entries[i].id, id) == 0) {
                        snprintf(path, sizeof(path), "%s", cm->entries[i].path);
                        break;
                    }
                }
                pthread_mutex_unlock(&cm->mu);
                if (path[0]) {
                    CtTranscript *v = ct_read_file(path, 100, 8 * 1024 * 1024, false, cm->home_dir);
                    if (v) {
                        text = key[0] ? cl_strdup(ct_diff_get(v, key)) : ct_diff_all(v);
                        if (!text || !text[0]) {
                            free(text);
                            text = cl_turn_file_items_diff(v, key);
                        }
                        ct_free(v);
                    }
                }
            }
        }
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "diff");
            yyjson_mut_obj_add_str(doc, r, "provider", "claude");
            yyjson_mut_obj_add_strcpy(doc, r, "id", id);
            yyjson_mut_obj_add_strcpy(doc, r, "text", text ? text : "");
            yyjson_mut_obj_add_strcpy(doc, r, "key", key);
            cl_emit_doc(cm, client, doc);
            yyjson_mut_doc_free(doc);
        }
        free(text);
        return true;
    }
    if (strcmp(msg_type, "agents") == 0 || strcmp(msg_type, "group") == 0 ||
        strcmp(msg_type, "new") == 0 || strcmp(msg_type, "rename") == 0 ||
        strcmp(msg_type, "fork") == 0 || strcmp(msg_type, "wake") == 0 ||
        strcmp(msg_type, "send") == 0 || strcmp(msg_type, "compact") == 0 ||
        strcmp(msg_type, "stop") == 0 || strcmp(msg_type, "approve") == 0 ||
        strcmp(msg_type, "answer") == 0 || strcmp(msg_type, "settings") == 0 ||
        strcmp(msg_type, "archive") == 0 || strcmp(msg_type, "unarchive") == 0 ||
        strcmp(msg_type, "release") == 0 || strcmp(msg_type, "openDesktop") == 0) {
        if (!cl_spawn_async_op(cm, client, msg_type, root)) {
            cl_send_ack(cm, client, msg_type, id, nonce, false, "Claude Manager Is Stopping",
                        NULL, NULL, false, false);
        }
        return true;
    }

    cl_send_ack(cm, client, msg_type, id, nonce, false, "Unsupported Claude Operation",
                NULL, NULL, false, false);
    return true;
}
