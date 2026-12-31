/*
 * fastcontrol: Antigravity Direct Hub Live Session Sync Engine
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "antigravity_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/evp.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifndef _WIN32
#include <dirent.h>
#include <poll.h>
#include <pthread.h>
#include <strings.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <malloc/malloc.h>
#endif

#define AGY_POLL_INTERVAL_MS          3000
#define AGY_COMPLETE_SETTLE_MS        6000u
#define AGY_COMPLETE_MIN_IDLE_POLLS   2u
#define AGY_PENDING_OFFLINE_EXPIRE_MS 30000u
#define AGY_FLUSH_THROTTLE_MS         60u
#define AGY_MODELS_TTL_MS             60000u
#define AGY_MODELS_UNKNOWN_REFRESH_MS 15000u
#define AGY_TX_MODEL_TAIL_BYTES       (131072u)
#define AGY_TX_MODEL_NEG_TTL_MS       2000u
#define AGY_MAX_THREADS               400u
#define AGY_MAX_CMD_TITLE             800u
#define AGY_MAX_CMD_OUTPUT            1500u
#define AGY_MAX_DIFF_BYTES            4000u
#define AGY_MAX_TOOL_BODY             600u
#define AGY_MAX_IMAGE_CACHE_BYTES     (25u * 1024u * 1024u)
#define AGY_MAX_AUDIO_CACHE_BYTES     (128u * 1024u * 1024u)
#define AGY_MAX_MEDIA_PER_ITEM        12u
#define AGY_MAX_STATE_FILE_BYTES      (4u * 1024u * 1024u)
#define AGY_OFFLINE_DEFAULT_WINDOW    15
#define AGY_OFFLINE_TAIL_STEP_BYTES   (2u * 1024u * 1024u)
#define AGY_OFFLINE_MAX_TAIL_BYTES    (32u * 1024u * 1024u)
#define AGY_OFFLINE_MAX_LINE_BYTES    (4u * 1024u * 1024u)
#define AGY_FULL_TRANSCRIPT_MAX_SCAN  (16u * 1024u * 1024u)
#define AGY_SEARCH_MAX_RESULTS        50u
#define AGY_SEARCH_MAX_SCAN_FILES     200u
#define AGY_SEARCH_MAX_FILE_BYTES     (2u * 1024u * 1024u)
#define AGY_SEARCH_BUDGET_MS          4000u
#define AGY_ACP_IDLE_TIMEOUT_MS       180000u
#define AGY_COMMANDS_TTL_MS           60000u
#define AGY_MAX_COMMANDS              128u
#define AGY_SWARM_META_MAX_BYTES      (4u * 1024u)
#define AGY_SWARM_MEMBERS_MAX_BYTES   (512u * 1024u)
#define AGY_SWARM_PLAN_MAX_BYTES      (256u * 1024u)
#define AGY_SWARM_BOARD_MAX_BYTES     (8u * 1024u * 1024u)
#define AGY_SWARM_TRANSCRIPT_TAIL     (16u * 1024u)
#define AGY_SWARM_DEFAULT_LIMIT       60
#define AGY_SWARM_MAX_LIMIT           200

/* --- Local utility helpers --- */

static char *agy_strdup(const char *s) {
    if (!s) {
        return NULL;
    }
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1u);
    if (!p) {
        return NULL;
    }
    memcpy(p, s, n + 1u);
    return p;
}

static char *agy_strdup_n(const char *s, size_t n) {
    if (!s) {
        return NULL;
    }
    char *p = (char *)malloc(n + 1u);
    if (!p) {
        return NULL;
    }
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static const char *agy_jstr(yyjson_val *obj, const char *key) {
    if (!yyjson_is_obj(obj) || !key) {
        return "";
    }
    yyjson_val *v = yyjson_obj_get(obj, key);
    return yyjson_is_str(v) ? yyjson_get_str(v) : "";
}

static int64_t agy_jint(yyjson_val *obj, const char *key, int64_t def_val) {
    if (!yyjson_is_obj(obj) || !key) {
        return def_val;
    }
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (yyjson_is_int(v)) {
        return yyjson_get_sint(v);
    }
    if (yyjson_is_str(v)) {
        const char *s = yyjson_get_str(v);
        if (s && s[0] != '\0') {
            char *endp = NULL;
            long long parsed = strtoll(s, &endp, 10);
            if (endp && *endp == '\0') {
                return (int64_t)parsed;
            }
        }
    }
    return def_val;
}

static bool agy_jbool(yyjson_val *obj, const char *key, bool def_val) {
    if (!yyjson_is_obj(obj) || !key) {
        return def_val;
    }
    yyjson_val *v = yyjson_obj_get(obj, key);
    return yyjson_is_bool(v) ? yyjson_get_bool(v) : def_val;
}

static void agy_wake_signal(int write_fd) {
    if (write_fd >= 0) {
        uint8_t b = 1u;
        ssize_t ignored = write(write_fd, &b, 1u);
        (void)ignored;
    }
}

static void agy_wake_drain(int read_fd) {
    if (read_fd < 0) {
        return;
    }
    uint8_t drain[64];
    for (;;) {
        ssize_t n = read(read_fd, drain, sizeof(drain));
        if (n <= 0) {
            break;
        }
    }
}

static bool agy_create_wake_pipe(int fds[2]) {
    fds[0] = -1;
    fds[1] = -1;
#ifdef _WIN32
    if (fc_wakeup_pipe(fds) != 0) {
        return false;
    }
#else
    if (pipe(fds) != 0) {
        return false;
    }
#endif
    for (int i = 0; i < 2; i++) {
        int fdfl = fcntl(fds[i], F_GETFD, 0);
        if (fdfl >= 0) {
            (void)fcntl(fds[i], F_SETFD, fdfl | FD_CLOEXEC);
        }
        int fl = fcntl(fds[i], F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(fds[i], F_SETFL, fl | O_NONBLOCK);
        }
    }
    return true;
}

static void agy_close_wake_pipe(int fds[2]) {
    if (fds[0] >= 0) {
        close(fds[0]);
        fds[0] = -1;
    }
    if (fds[1] >= 0) {
        close(fds[1]);
        fds[1] = -1;
    }
}

static bool agy_is_utf8_cont(unsigned char c) {
    return (c & 0xc0u) == 0x80u;
}

static char *agy_clip_head(const char *s, size_t max_bytes) {
    if (!s) {
        return agy_strdup("");
    }
    size_t san_len = 0u;
    char *san = utf8_sanitize(s, strlen(s), &san_len);
    if (!san) {
        return agy_strdup("");
    }
    if (san_len <= max_bytes) {
        return san;
    }
    size_t cut = max_bytes;
    while (cut > 0u && agy_is_utf8_cont((unsigned char)san[cut])) {
        cut--;
    }
    char suffix[64];
    int sn = snprintf(suffix, sizeof(suffix), "\n... (%zu more bytes)", san_len - cut);
    if (sn < 0) {
        sn = 0;
    }
    char *out = (char *)malloc(cut + (size_t)sn + 1u);
    if (!out) {
        free(san);
        return agy_strdup("");
    }
    memcpy(out, san, cut);
    memcpy(out + cut, suffix, (size_t)sn);
    out[cut + (size_t)sn] = '\0';
    free(san);
    return out;
}

static char *agy_clip_tail(const char *s, size_t max_bytes) {
    if (!s) {
        return agy_strdup("");
    }
    size_t san_len = 0u;
    char *san = utf8_sanitize(s, strlen(s), &san_len);
    if (!san) {
        return agy_strdup("");
    }
    if (san_len <= max_bytes) {
        return san;
    }
    size_t cut = san_len - max_bytes;
    while (cut < san_len && agy_is_utf8_cont((unsigned char)san[cut])) {
        cut++;
    }
    char prefix[64];
    int pn = snprintf(prefix, sizeof(prefix), "... (%zu earlier bytes)\n", cut);
    if (pn < 0) {
        pn = 0;
    }
    size_t tail_len = san_len - cut;
    char *out = (char *)malloc((size_t)pn + tail_len + 1u);
    if (!out) {
        free(san);
        return agy_strdup("");
    }
    memcpy(out, prefix, (size_t)pn);
    memcpy(out + pn, san + cut, tail_len);
    out[(size_t)pn + tail_len] = '\0';
    free(san);
    return out;
}

static char *agy_clip_plain(const char *s, size_t max_bytes) {
    if (!s) {
        return agy_strdup("");
    }
    size_t san_len = 0u;
    char *san = utf8_sanitize(s, strlen(s), &san_len);
    if (!san) {
        return agy_strdup("");
    }
    /* Collapse newlines/tabs into single spaces for previews and titles */
    StrBuf b;
    strbuf_init(&b);
    bool prev_space = true;
    for (size_t i = 0u; i < san_len; i++) {
        unsigned char c = (unsigned char)san[i];
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_space) {
                (void)strbuf_append(&b, " ", 1u);
                prev_space = true;
            }
        } else {
            (void)strbuf_append(&b, &san[i], 1u);
            prev_space = false;
        }
    }
    free(san);
    while (b.len > 0u && b.data[b.len - 1u] == ' ') {
        b.data[--b.len] = '\0';
    }
    if (!b.data) {
        return agy_strdup("");
    }
    if (b.len <= max_bytes) {
        return b.data;
    }
    size_t cut = max_bytes;
    while (cut > 0u && agy_is_utf8_cont((unsigned char)b.data[cut])) {
        cut--;
    }
    while (cut > 0u && b.data[cut - 1u] == ' ') {
        cut--;
    }
    char *out = (char *)malloc(cut + 4u);
    if (!out) {
        strbuf_free(&b);
        return agy_strdup("");
    }
    memcpy(out, b.data, cut);
    memcpy(out + cut, "...", 4u);
    strbuf_free(&b);
    return out;
}

static void agy_uri_to_path(const char *uri, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) {
        return;
    }
    out[0] = '\0';
    if (!uri || uri[0] == '\0') {
        return;
    }
    const char *p = uri;
    if (strncmp(p, "file://", 7u) == 0) {
        p += 7;
        if (strncmp(p, "localhost/", 10u) == 0) {
            p += 9;
        }
    }
    if (!url_decode(p, strlen(p), out, out_cap)) {
        (void)snprintf(out, out_cap, "%s", p);
    }
}

static bool agy_parse_digits(const char *s, size_t count, int *out) {
    int val = 0;
    for (size_t i = 0u; i < count; i++) {
        if (!isdigit((unsigned char)s[i])) {
            return false;
        }
        val = val * 10 + (s[i] - '0');
    }
    *out = val;
    return true;
}

static int64_t agy_parse_rfc3339_ms(const char *s) {
    if (!s || strlen(s) < 19u) {
        return 0;
    }
    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
    if (!agy_parse_digits(s + 0, 4u, &yr) || s[4] != '-' ||
        !agy_parse_digits(s + 5, 2u, &mo) || s[7] != '-' ||
        !agy_parse_digits(s + 8, 2u, &dy) || (s[10] != 'T' && s[10] != 't' && s[10] != ' ') ||
        !agy_parse_digits(s + 11, 2u, &hr) || s[13] != ':' ||
        !agy_parse_digits(s + 14, 2u, &mn) || s[16] != ':' ||
        !agy_parse_digits(s + 17, 2u, &sc)) {
        return 0;
    }

    const char *p = s + 19;
    int ms = 0;
    if (*p == '.') {
        p++;
        int scale = 100;
        while (isdigit((unsigned char)*p)) {
            if (scale > 0) {
                ms += (*p - '0') * scale;
                scale /= 10;
            }
            p++;
        }
    }

    int tz_offset_s = 0;
    if (*p == '+' || *p == '-') {
        int sign = (*p == '+') ? 1 : -1;
        p++;
        int tzh = 0, tzm = 0;
        if (strlen(p) >= 5u && agy_parse_digits(p, 2u, &tzh) && p[2] == ':' &&
            agy_parse_digits(p + 3, 2u, &tzm)) {
            tz_offset_s = sign * (tzh * 3600 + tzm * 60);
        }
    }

    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = yr - 1900;
    tmv.tm_mon = mo - 1;
    tmv.tm_mday = dy;
    tmv.tm_hour = hr;
    tmv.tm_min = mn;
    tmv.tm_sec = sc;

    time_t sec = timegm(&tmv);
    if (sec < 0) {
        return 0;
    }
    return ((int64_t)sec - (int64_t)tz_offset_s) * 1000LL + (int64_t)ms;
}

static void agy_humanize_step_type(const char *step_type, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) {
        return;
    }
    const char *p = step_type ? step_type : "";
    if (strncmp(p, "CORTEX_STEP_TYPE_", 17u) == 0) {
        p += 17;
    }
    size_t o = 0u;
    bool cap_next = true;
    for (; *p != '\0' && o + 1u < out_cap; p++) {
        if (*p == '_') {
            out[o++] = ' ';
            cap_next = true;
        } else {
            out[o++] = cap_next ? (char)toupper((unsigned char)*p)
                                : (char)tolower((unsigned char)*p);
            cap_next = false;
        }
    }
    out[o] = '\0';
    if (o == 0u) {
        (void)snprintf(out, out_cap, "Step");
    }
}

/* --- Data models for threads, views, watches, and preferences --- */

typedef struct AgyThread {
    char id[128];
    char trajectory_id[128];
    char title[256];
    char preview[256];
    char cwd[PATH_MAX];
    char project_id[128];
    char parent_id[128];
    char model[128];
    char app_data_dir[64];
    int64_t recency_ms;
    int64_t turn_at_ms;
    int step_count;
    int subagent_count;
    bool running;
    bool active;
    bool attention;
    bool pinned;
    bool subagent;
    bool archived;
    bool is_cli;
    bool not_fully_idle;
    bool has_swarm;
    bool swarm_active;
    int swarm_working;
    int swarm_total;
} AgyThread;

typedef struct AgyPrevState {
    char id[128];
    bool running;
    bool attention;
    bool pending_complete;
    uint64_t idle_since_ms;
    uint32_t idle_polls;
} AgyPrevState;

typedef struct AgyPref {
    char id[128];
    char model[128];
    char effort[32];
    bool has_effort;
    char permission_mode[32];
} AgyPref;

typedef struct AgyModelVariant {
    char raw_model[128];
    char base_slug[128];
    char base_name[128];
    char effort[24];
    bool is_alias;
} AgyModelVariant;

typedef struct AgyGroupedModel {
    char slug[128];
    char name[128];
    char desc[256];
    char efforts[8][24];
    size_t effort_count;
} AgyGroupedModel;

typedef struct AgyModelHint {
    char exec_model[128];
    int exec_step;
    char plan_model[128];
    int plan_step;
    bool plan_is_explicit;
} AgyModelHint;

typedef struct AgyTxModelCache {
    char raw_model[128];
    int step_index;
    char slug[128];
    char effort[32];
    uint64_t attempted_ms;
    bool attempted;
} AgyTxModelCache;

typedef struct AgyStoredStep {
    int index;
    char *raw_json;
    size_t raw_len;
} AgyStoredStep;

typedef struct AgyRequestOption {
    char *id;
    char *name;
    char *kind;
} AgyRequestOption;

typedef struct AgyCommand {
    char *name;
    char *description;
    char *input_hint;
} AgyCommand;

typedef struct AgyQuestion {
    char *id;
    char *header;
    char *question;
    char *field_type;
    char **options;
    size_t option_count;
    char **option_values;
    size_t option_value_count;
    char **descriptions;
    size_t desc_count;
    bool other;
    bool secret;
    bool multi_select;
    bool free_text;
    bool required;
} AgyQuestion;

typedef struct AgyRequest {
    char *id;
    char *method;
    char *kind;
    char *title;
    char *body;
    int step_index;
    AgyRequestOption *options;
    size_t option_count;
    AgyQuestion *questions;
    size_t question_count;
} AgyRequest;

typedef struct AgyItem {
    char *id;
    char *k;
    char *text;
    char *title;
    char *body;
    char *status;
    bool has_exit;
    int exit_code;
    char **images;
    size_t image_count;
    char **audio;
    size_t audio_count;
} AgyItem;

typedef struct AgyTurn {
    char *key;
    char *turn_id;
    char *status;
    int64_t started_at;
    int64_t duration_ms;
    char *error;
    bool has_diff;
    AgyItem *items;
    size_t item_count;
    size_t item_cap;
} AgyTurn;

typedef struct AgyMeta {
    char title[256];
    char cwd[PATH_MAX];
    char model[128];
    char effort[32];
    char permission_mode[32];
    char agent_state[24];
    char mode[16];
    int64_t ctx_used;
    int64_t ctx_max;
    int64_t turn_at;
    bool has_older;
    bool running;
    bool connecting;
    bool read_only;
    bool has_swarm;
    AgyRequest *requests;
    size_t request_count;
    AgyCommand *commands;
    size_t command_count;
} AgyMeta;

typedef enum AgyWatchMode {
    AGY_WATCH_HUB = 0,
    AGY_WATCH_OFFLINE = 1,
    AGY_WATCH_ACP = 2
} AgyWatchMode;

typedef struct AgyAcpDaemonSlot {
    AgyAcpClient *client;
    char app_data_dir[64];
    bool skip_permissions;
    uint64_t idle_since_ms;
    int in_use;
} AgyAcpDaemonSlot;

typedef struct AgyLiveSubagent {
    char id[128];
    char parent_id[128];
    char title[256];
    char preview[256];
    char cwd[PATH_MAX];
    int64_t recency_ms;
    bool running;
    bool attention;
    bool has_error;
} AgyLiveSubagent;

typedef struct AgyPubTurn {
    char *key;
    char *head_json;
    char **item_jsons;
    size_t item_count;
} AgyPubTurn;

typedef struct AgyPendingSend {
    char *text;
    char **images;
    size_t image_count;
    int64_t sent_at_ms;
    int min_step_index;
} AgyPendingSend;

typedef struct AgyWatch {
    AntigravityManager *ag;
    char id[128];
    char trajectory_id[128];
    bool is_subagent;
    char title_hint[256];
    char cwd_hint[PATH_MAX];
    char app_data_dir[64];
    AgyWatchMode watch_mode;
    int offline_window;

    pthread_mutex_t mu;
    atomic_bool stop;
    int wake_pipe[2];
    pthread_t thread;
    bool thread_started;

    Client **clients;
    size_t client_count;
    size_t client_cap;

    int total_steps;
    int window_start;
    int window_size;
    bool pending_more;
    bool have_snapshot;
    bool running;
    bool pub_running;
    bool attention;
    bool dirty_pending;
    int refcount; /* guarded by ag->mu */
    char attn_msg[256];
    char last_assistant_msg[320];
    char last_err_msg[320];
    int64_t ctx_used;
    int64_t ctx_max;
    char stream_model[128];
    char stream_effort[32];
    AgyTxModelCache tx_model_cache;
    bool swarm_db_checked;
    char swarm_parent_id[128];

    AgyStoredStep *steps;
    size_t step_count;
    size_t step_cap;

    AgyStoredStep *queued_steps;
    size_t queued_step_count;
    size_t queued_step_cap;

    AgyPendingSend *pending_sends;
    size_t pending_send_count;
    size_t pending_send_cap;

    /* Pending interaction lookup for approve / answer (Hub path) */
    int pending_req_step;
    char pending_req_method[64];
    char pending_req_cmd[512];

    /* ACP live session state (used ONLY when Desktop Hub LS is closed) */
    bool acp_session_loaded;
    bool acp_loading;
    bool acp_cancelled;
    bool acp_skip_permissions;
    bool acp_has_older;
    int acp_active_prompts;
    int64_t acp_turn_seq;
    char acp_active_turn_key[48];
    int acp_stream_msg_idx;
    int acp_stream_thought_idx;
    char acp_stream_user_raw[4096];
    AgyTurn *acp_disk_turns;
    size_t acp_disk_turn_count;
    AgyTurn *acp_live_turns;
    size_t acp_live_turn_count;
    size_t acp_live_turn_cap;
    AgyCommand *acp_commands;
    size_t acp_command_count;
    AgyRequest *acp_requests;
    size_t acp_request_count;
    char acp_permission_mode[32];
    int64_t acp_recency_ms;

    /* Published diff state for incremental turn/head/item/meta deltas */
    AgyPubTurn *pub_turns;
    size_t pub_turn_count;
    char *last_open_json;
    size_t last_open_len;
    char *last_meta_json;
    uint64_t last_flush_ms;
    uint64_t idle_since_ms;
} AgyWatch;

typedef struct AgyDbChild {
    char id[64];
    char parent_id[64];
} AgyDbChild;

typedef struct AgyDbSubCount {
    char parent_id[64];
    int count;
} AgyDbSubCount;

struct AntigravityManager {
    Hub *hub;
    char home_dir[PATH_MAX];
    char daemon_dir[PATH_MAX];
    char agy_bin[PATH_MAX];

    pthread_mutex_t mu;
    pthread_mutex_t refresh_mu;
    pthread_mutex_t acp_dial_mu;
    AgyDaemonInfo daemon;
    bool daemon_valid;

    /* Stamp-cached conversation_summaries.db snapshot (desktop + CLI, guarded by refresh_mu) */
    bool db_cache_valid;
    int64_t db_mtime_sec;
    int64_t db_mtime_nsec;
    int64_t db_size;
    int64_t wal_mtime_sec;
    int64_t wal_mtime_nsec;
    int64_t wal_size;
    bool cli_db_exists;
    int64_t cli_db_mtime_sec;
    int64_t cli_db_mtime_nsec;
    int64_t cli_db_size;
    int64_t cli_wal_mtime_sec;
    int64_t cli_wal_mtime_nsec;
    int64_t cli_wal_size;
    AgyDbChild *db_children;
    size_t db_child_count;
    AgyThread *db_top_threads;
    size_t db_top_count;
    AgyDbSubCount *db_sub_counts;
    size_t db_sub_count_n;
    uint64_t last_traj_hash;
    size_t last_traj_len;
    uint64_t last_conv_rpc_ms;

    AgyThread *threads;
    size_t thread_count;
    char *last_list_json;
    size_t last_list_len;

    char **subagent_ids;
    size_t subagent_id_count;

    AgyLiveSubagent *live_subagents;
    size_t live_subagent_count;

    AgyPrevState *prev_states;
    size_t prev_count;
    bool has_prev_snapshot;

    char *models_json;
    size_t models_len;
    uint64_t models_fetched_ms;
    uint64_t models_unknown_refresh_ms;
    AgyModelVariant *model_variants;
    size_t model_variant_count;

    AgyPref *prefs;
    size_t pref_count;
    size_t pref_cap;
    char *last_state_json;
    size_t last_state_len;

    /* Cached global workflows/skills commands (guarded by mu) */
    AgyCommand *cached_commands;
    size_t cached_command_count;
    uint64_t cached_commands_ms;

    /* Lazy agy acp daemon pool (guarded by mu; dialing serialized by acp_dial_mu) */
    AgyAcpDaemonSlot acp_slots[2];
    AgyAcpClient **acp_dead_clients;
    size_t acp_dead_count;
    size_t acp_dead_cap;
    int acp_dead_in_use;

    AgyWatch **watches;
    size_t watch_count;
    size_t watch_cap;
    pthread_cond_t watch_ref_cv;

    /* Tracked connected clients (leaf-adjacent lock) */
    pthread_mutex_t client_mu;
    Client **clients;
    size_t client_count;
    size_t client_cap;

    /* Poller thread & wake pipe */
    atomic_bool stopping;
    atomic_bool available;
    atomic_size_t running_count;
    int wake_pipe[2];
    pthread_t poller_thread;
    bool poller_started;

    /* Detached async WS op tracker for clean teardown */
    pthread_mutex_t jobs_mu;
    pthread_cond_t jobs_cv;
    int active_jobs;
};

/* --- Struct cleanup helpers --- */

static void agy_commands_free(AgyCommand *cmds, size_t count) {
    if (!cmds) {
        return;
    }
    for (size_t i = 0u; i < count; i++) {
        free(cmds[i].name);
        free(cmds[i].description);
        free(cmds[i].input_hint);
    }
    free(cmds);
}

static void agy_question_free(AgyQuestion *q) {
    if (!q) {
        return;
    }
    free(q->id);
    free(q->header);
    free(q->question);
    free(q->field_type);
    for (size_t i = 0u; i < q->option_count; i++) {
        free(q->options[i]);
    }
    free(q->options);
    for (size_t i = 0u; i < q->option_value_count; i++) {
        free(q->option_values[i]);
    }
    free(q->option_values);
    for (size_t i = 0u; i < q->desc_count; i++) {
        free(q->descriptions[i]);
    }
    free(q->descriptions);
    memset(q, 0, sizeof(*q));
}

static void agy_request_free(AgyRequest *r) {
    if (!r) {
        return;
    }
    free(r->id);
    free(r->method);
    free(r->kind);
    free(r->title);
    free(r->body);
    for (size_t i = 0u; i < r->option_count; i++) {
        free(r->options[i].id);
        free(r->options[i].name);
        free(r->options[i].kind);
    }
    free(r->options);
    for (size_t i = 0u; i < r->question_count; i++) {
        agy_question_free(&r->questions[i]);
    }
    free(r->questions);
    memset(r, 0, sizeof(*r));
}

static void agy_meta_free(AgyMeta *m) {
    if (!m) {
        return;
    }
    for (size_t i = 0u; i < m->request_count; i++) {
        agy_request_free(&m->requests[i]);
    }
    free(m->requests);
    m->requests = NULL;
    m->request_count = 0u;
    agy_commands_free(m->commands, m->command_count);
    m->commands = NULL;
    m->command_count = 0u;
}

static void agy_item_free(AgyItem *it) {
    if (!it) {
        return;
    }
    free(it->id);
    free(it->k);
    free(it->text);
    free(it->title);
    free(it->body);
    free(it->status);
    for (size_t i = 0u; i < it->image_count; i++) {
        free(it->images[i]);
    }
    free(it->images);
    for (size_t i = 0u; i < it->audio_count; i++) {
        free(it->audio[i]);
    }
    free(it->audio);
    memset(it, 0, sizeof(*it));
}

static void agy_turn_free(AgyTurn *t) {
    if (!t) {
        return;
    }
    free(t->key);
    free(t->turn_id);
    free(t->status);
    free(t->error);
    for (size_t i = 0u; i < t->item_count; i++) {
        agy_item_free(&t->items[i]);
    }
    free(t->items);
    memset(t, 0, sizeof(*t));
}

static void agy_pub_turns_free(AgyPubTurn *pts, size_t count) {
    if (!pts) {
        return;
    }
    for (size_t i = 0u; i < count; i++) {
        free(pts[i].key);
        free(pts[i].head_json);
        for (size_t j = 0u; j < pts[i].item_count; j++) {
            free(pts[i].item_jsons[j]);
        }
        free(pts[i].item_jsons);
    }
    free(pts);
}

static void agy_pending_send_free(AgyPendingSend *ps) {
    if (!ps) {
        return;
    }
    free(ps->text);
    for (size_t i = 0u; i < ps->image_count; i++) {
        free(ps->images[i]);
    }
    free(ps->images);
    memset(ps, 0, sizeof(*ps));
}

static void agy_watch_free_queued_steps(AgyWatch *w) {
    for (size_t i = 0u; i < w->queued_step_count; i++) {
        free(w->queued_steps[i].raw_json);
    }
    free(w->queued_steps);
    w->queued_steps = NULL;
    w->queued_step_count = 0u;
    w->queued_step_cap = 0u;
}

static void agy_watch_free_steps(AgyWatch *w) {
    for (size_t i = 0u; i < w->step_count; i++) {
        free(w->steps[i].raw_json);
    }
    free(w->steps);
    w->steps = NULL;
    w->step_count = 0u;
    w->step_cap = 0u;
}

static void agy_watch_destroy(AgyWatch *w) {
    if (!w) {
        return;
    }
    atomic_store_explicit(&w->stop, true, memory_order_release);
    agy_wake_signal(w->wake_pipe[1]);
    if (w->thread_started) {
        (void)pthread_join(w->thread, NULL);
        w->thread_started = false;
    }
    agy_close_wake_pipe(w->wake_pipe);
    agy_watch_free_steps(w);
    agy_watch_free_queued_steps(w);
    for (size_t i = 0u; i < w->pending_send_count; i++) {
        agy_pending_send_free(&w->pending_sends[i]);
    }
    free(w->pending_sends);
    for (size_t i = 0u; i < w->acp_disk_turn_count; i++) {
        agy_turn_free(&w->acp_disk_turns[i]);
    }
    free(w->acp_disk_turns);
    for (size_t i = 0u; i < w->acp_live_turn_count; i++) {
        agy_turn_free(&w->acp_live_turns[i]);
    }
    free(w->acp_live_turns);
    agy_commands_free(w->acp_commands, w->acp_command_count);
    for (size_t i = 0u; i < w->acp_request_count; i++) {
        agy_request_free(&w->acp_requests[i]);
    }
    free(w->acp_requests);
    agy_pub_turns_free(w->pub_turns, w->pub_turn_count);
    free(w->last_open_json);
    free(w->last_meta_json);
    free(w->clients);
    pthread_mutex_destroy(&w->mu);
    free(w);
#ifdef __APPLE__
    malloc_zone_pressure_relief(NULL, 0);
#endif
}

/* --- Client tracking and safe JSON pushes --- */

static void agy_register_client(AntigravityManager *ag, Client *client) {
    if (!ag || !client) {
        return;
    }
    pthread_mutex_lock(&ag->client_mu);
    for (size_t i = 0u; i < ag->client_count; i++) {
        if (ag->clients[i] == client) {
            pthread_mutex_unlock(&ag->client_mu);
            return;
        }
    }
    if (ag->client_count == ag->client_cap) {
        size_t ncap = ag->client_cap > 0u ? ag->client_cap * 2u : 8u;
        Client **grown = (Client **)realloc(ag->clients, ncap * sizeof(Client *));
        if (!grown) {
            pthread_mutex_unlock(&ag->client_mu);
            return;
        }
        ag->clients = grown;
        ag->client_cap = ncap;
    }
    ag->clients[ag->client_count++] = client;
    pthread_mutex_unlock(&ag->client_mu);
}

static bool agy_push_safe(AntigravityManager *ag, Client *client, const char *json, size_t len) {
    if (!ag || !client || !json || len == 0u) {
        return false;
    }
    bool ok = false;
    pthread_mutex_lock(&ag->client_mu);
    for (size_t i = 0u; i < ag->client_count; i++) {
        if (ag->clients[i] == client) {
            ok = client_push(client, json, len);
            break;
        }
    }
    pthread_mutex_unlock(&ag->client_mu);
    return ok;
}

static void agy_emit_doc(AntigravityManager *ag, Client *client, yyjson_mut_doc *doc) {
    size_t len = 0u;
    char *s = yyjson_mut_to_str(doc, &len);
    if (s) {
        (void)agy_push_safe(ag, client, s, len);
        free(s);
    }
}

static void agy_send_ack(
    AntigravityManager *ag,
    Client *client,
    const char *op,
    const char *id,
    const char *nonce,
    bool ok,
    const char *msg,
    const char *extra_key,
    const char *extra_val
) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "ack");
    yyjson_mut_obj_add_str(doc, root, "provider", "antigravity");
    yyjson_mut_obj_add_strcpy(doc, root, "op", op ? op : "");
    if (id && id[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "id", id);
    }
    yyjson_mut_obj_add_strcpy(doc, root, "nonce", nonce ? nonce : "");
    yyjson_mut_obj_add_bool(doc, root, "ok", ok);
    if (!ok && msg && msg[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "msg", msg);
    }
    if (extra_key && extra_val && extra_val[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, extra_key, extra_val);
    }
    agy_emit_doc(ag, client, doc);
    yyjson_mut_doc_free(doc);
}

static void agy_broadcast_event(
    AntigravityManager *ag,
    const char *id,
    const char *kind,
    const char *title,
    const char *text,
    const char *cwd
) {
    if (!ag || !ag->hub || !id || !kind) {
        return;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "event");
    yyjson_mut_obj_add_str(doc, root, "provider", "antigravity");
    yyjson_mut_obj_add_strcpy(doc, root, "id", id);
    yyjson_mut_obj_add_strcpy(doc, root, "kind", kind);
    yyjson_mut_obj_add_strcpy(doc, root, "title", title ? title : "");
    if (text && text[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "text", text);
    }
    if (cwd && cwd[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "cwd", cwd);
    }
    size_t len = 0u;
    char *s = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (s) {
        hub_broadcast_events(ag->hub, s, len);
        free(s);
    }
}

/* --- Daemon discovery, offline availability, and RPC retry helpers --- */

static bool agy_find_cli_cached(AntigravityManager *ag, char *out, size_t out_cap) {
    if (out && out_cap > 0u) {
        out[0] = '\0';
    }
    if (!ag) {
        return false;
    }
    char cur[PATH_MAX];
    char home_copy[PATH_MAX];
    pthread_mutex_lock(&ag->mu);
    (void)snprintf(cur, sizeof(cur), "%s", ag->agy_bin);
    (void)snprintf(home_copy, sizeof(home_copy), "%s", ag->home_dir);
    pthread_mutex_unlock(&ag->mu);

    if (cur[0] != '\0') {
        struct stat st;
        if (stat(cur, &st) == 0 && S_ISREG(st.st_mode) && access(cur, X_OK) == 0) {
            if (out && out_cap > 0u) {
                (void)snprintf(out, out_cap, "%s", cur);
            }
            return true;
        }
    }

    char found[PATH_MAX];
    if (agy_find_cli_binary(home_copy, found, sizeof(found))) {
        pthread_mutex_lock(&ag->mu);
        (void)snprintf(ag->agy_bin, sizeof(ag->agy_bin), "%s", found);
        pthread_mutex_unlock(&ag->mu);
        if (out && out_cap > 0u) {
            (void)snprintf(out, out_cap, "%s", found);
        }
        return true;
    }

    if (cur[0] != '\0') {
        pthread_mutex_lock(&ag->mu);
        ag->agy_bin[0] = '\0';
        pthread_mutex_unlock(&ag->mu);
    }
    return false;
}

static bool agy_recompute_available(AntigravityManager *ag) {
    if (!ag) {
        return false;
    }
    char home_copy[PATH_MAX];
    pthread_mutex_lock(&ag->mu);
    bool avail = ag->daemon_valid || (ag->thread_count > 0u);
    (void)snprintf(home_copy, sizeof(home_copy), "%s", ag->home_dir);
    pthread_mutex_unlock(&ag->mu);

    if (!avail && agy_has_summaries_db(home_copy)) {
        avail = true;
    }
    if (!avail && agy_find_cli_cached(ag, NULL, 0u)) {
        avail = true;
    }
    atomic_store_explicit(&ag->available, avail, memory_order_release);
    return avail;
}

static bool agy_rediscover_daemon(AntigravityManager *ag, int connect_timeout_ms) {
    if (!ag) {
        return false;
    }
    char dir_copy[PATH_MAX];
    pthread_mutex_lock(&ag->mu);
    (void)snprintf(dir_copy, sizeof(dir_copy), "%s", ag->daemon_dir);
    pthread_mutex_unlock(&ag->mu);

    AgyDaemonInfo found;
    memset(&found, 0, sizeof(found));
    bool ok = agy_discover_daemon_dir(dir_copy, connect_timeout_ms, &found);

    pthread_mutex_lock(&ag->mu);
    agy_daemon_info_clear(&ag->daemon);
    if (ok) {
        ag->daemon = found;
        ag->daemon_valid = true;
    } else {
        ag->daemon_valid = false;
    }
    pthread_mutex_unlock(&ag->mu);

    (void)agy_recompute_available(ag);
    return ok;
}

static bool agy_hub_is_live(AntigravityManager *ag, bool try_rediscover) {
    if (!ag) {
        return false;
    }
    pthread_mutex_lock(&ag->mu);
    bool valid = ag->daemon_valid;
    pid_t pid = valid ? ag->daemon.pid : 0;
    pthread_mutex_unlock(&ag->mu);

    if (valid && pid > 0 && kill(pid, 0) == 0) {
        return true;
    }
    if (valid) {
        pthread_mutex_lock(&ag->mu);
        if (ag->daemon_valid && ag->daemon.pid == pid) {
            agy_daemon_info_clear(&ag->daemon);
            ag->daemon_valid = false;
        }
        pthread_mutex_unlock(&ag->mu);
    }
    if (try_rediscover) {
        return agy_rediscover_daemon(ag, 250);
    }
    return false;
}

static bool agy_snapshot_daemon(AntigravityManager *ag, AgyDaemonInfo *out) {
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&ag->mu);
    bool valid = ag->daemon_valid;
    bool copied = valid && agy_daemon_info_copy(out, &ag->daemon);
    pthread_mutex_unlock(&ag->mu);
    return copied;
}

static void agy_invalidate_daemon_if_match(AntigravityManager *ag, pid_t pid, uint16_t port) {
    pthread_mutex_lock(&ag->mu);
    if (ag->daemon_valid && ag->daemon.pid == pid && ag->daemon.http_port == port) {
        agy_daemon_info_clear(&ag->daemon);
        ag->daemon_valid = false;
    }
    pthread_mutex_unlock(&ag->mu);
}

static RelayStatus agy_rpc_unary_retry(
    AntigravityManager *ag,
    const char *service,
    const char *method,
    const char *csrf_header,
    const char *req_json,
    size_t req_len,
    int timeout_ms,
    AgyRpcResponse *out_resp
) {
    memset(out_resp, 0, sizeof(*out_resp));
    AgyDaemonInfo snap;
    memset(&snap, 0, sizeof(snap));

    if (!agy_snapshot_daemon(ag, &snap)) {
        if (!agy_rediscover_daemon(ag, 400) || !agy_snapshot_daemon(ag, &snap)) {
            out_resp->status = STATUS_ERR_IO;
            (void)snprintf(out_resp->err_msg, sizeof(out_resp->err_msg),
                           "Antigravity Desktop is not running");
            return STATUS_ERR_IO;
        }
    }

    RelayStatus st = agy_rpc_unary(
        &snap, service, method, csrf_header,
        req_json, req_len, timeout_ms,
        ag->wake_pipe[0], &ag->stopping, out_resp
    );

    if ((st == STATUS_ERR_IO || st == STATUS_ERR_AUTH) &&
        !atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        pid_t old_pid = snap.pid;
        uint16_t old_port = snap.http_port;
        agy_daemon_info_clear(&snap);
        agy_rpc_response_free(out_resp);

        agy_invalidate_daemon_if_match(ag, old_pid, old_port);
        if (agy_rediscover_daemon(ag, 400) && agy_snapshot_daemon(ag, &snap)) {
            st = agy_rpc_unary(
                &snap, service, method, csrf_header,
                req_json, req_len, timeout_ms,
                ag->wake_pipe[0], &ag->stopping, out_resp
            );
        } else {
            out_resp->status = STATUS_ERR_IO;
            (void)snprintf(out_resp->err_msg, sizeof(out_resp->err_msg),
                           "Antigravity Desktop is not running");
            st = STATUS_ERR_IO;
        }
    }

    agy_daemon_info_clear(&snap);
    return st;
}

/* --- Model catalog grouping & effort mapping (base slug + effort <-> raw Hub LS model) --- */

static bool agy_is_placeholder_model(const char *s) {
    return s != NULL && strncmp(s, "MODEL_PLACEHOLDER_", 18u) == 0;
}

static int agy_effort_rank(const char *effort) {
    if (!effort || effort[0] == '\0') return 0;
    if (strcmp(effort, "minimal") == 0) return 1;
    if (strcmp(effort, "low") == 0) return 2;
    if (strcmp(effort, "medium") == 0) return 3;
    if (strcmp(effort, "high") == 0) return 4;
    if (strcmp(effort, "xhigh") == 0) return 5;
    if (strcmp(effort, "max") == 0) return 6;
    return 7;
}

static void agy_slugify_model_name(const char *name, char *out_slug, size_t out_cap) {
    if (!out_slug || out_cap == 0u) return;
    out_slug[0] = '\0';
    if (!name || name[0] == '\0') return;
    if (strcasecmp(name, "Gemini Neon") == 0 || strcasecmp(name, "Gemini 4 Neon") == 0) {
        (void)snprintf(out_slug, out_cap, "gemini-4-neon");
        return;
    }
    if (strcasecmp(name, "Gemini Carbon") == 0 || strcasecmp(name, "Gemini 4 Carbon") == 0) {
        (void)snprintf(out_slug, out_cap, "gemini-4-carbon");
        return;
    }
    if (strcasecmp(name, "Gemini Helium") == 0 || strcasecmp(name, "Gemini 4 Helium") == 0) {
        (void)snprintf(out_slug, out_cap, "gemini-helium");
        return;
    }
    if (strcasecmp(name, "Gemini Hydrogen") == 0 || strcasecmp(name, "Gemini 4 Hydrogen") == 0) {
        (void)snprintf(out_slug, out_cap, "gemini-4-hydrogen");
        return;
    }
    if (strcasecmp(name, "Orchestrator (Neon)") == 0) {
        (void)snprintf(out_slug, out_cap, "gemini-pro-orchestrator-neon");
        return;
    }
    if (strcasecmp(name, "Orchestrator (Carbon)") == 0) {
        (void)snprintf(out_slug, out_cap, "gemini-pro-orchestrator");
        return;
    }
    size_t o = 0u;
    bool prev_dash = true;
    for (const unsigned char *p = (const unsigned char *)name; *p && o + 1u < out_cap; p++) {
        if (isalnum(*p)) {
            out_slug[o++] = (char)tolower(*p);
            prev_dash = false;
        } else if (!prev_dash) {
            out_slug[o++] = '-';
            prev_dash = true;
        }
    }
    while (o > 0u && out_slug[o - 1u] == '-') {
        o--;
    }
    out_slug[o] = '\0';
}

static void agy_split_model_effort_slug(
    const char *slug,
    char *out_base,
    size_t base_cap,
    char *out_effort,
    size_t effort_cap
) {
    if (out_base && base_cap > 0u) out_base[0] = '\0';
    if (out_effort && effort_cap > 0u) out_effort[0] = '\0';
    if (!slug || slug[0] == '\0') {
        return;
    }
    static const char *const kSuffixes[] = {
        "-persistent", "-minimal", "-medium", "-xhigh", "-ultra", "-high", "-low", "-max"
    };
    size_t slen = strlen(slug);
    size_t blen = slen;
    for (size_t i = 0u; i < sizeof(kSuffixes) / sizeof(kSuffixes[0]); i++) {
        size_t suflen = strlen(kSuffixes[i]);
        if (slen > suflen && strcasecmp(slug + slen - suflen, kSuffixes[i]) == 0) {
            blen = slen - suflen;
            if (out_effort && effort_cap > 0u) {
                (void)snprintf(out_effort, effort_cap, "%s", kSuffixes[i] + 1);
            }
            break;
        }
    }
    /* Strip internal "-tiered" routing suffix (e.g. gemini-helium-tiered-xhigh -> gemini-helium) */
    if (blen > 7u && strncasecmp(slug + blen - 7u, "-tiered", 7u) == 0) {
        blen -= 7u;
    }
    if (out_base && base_cap > 0u) {
        if (blen >= base_cap) blen = base_cap - 1u;
        memcpy(out_base, slug, blen);
        out_base[blen] = '\0';
    }
}

static void agy_parse_model_label(
    const char *label,
    const char *raw_model,
    char *out_base_name,
    size_t name_cap,
    char *out_base_slug,
    size_t slug_cap,
    char *out_effort,
    size_t effort_cap
) {
    out_base_name[0] = '\0';
    out_base_slug[0] = '\0';
    out_effort[0] = '\0';
    if (!label || label[0] == '\0') {
        (void)snprintf(out_base_name, name_cap, "%s", raw_model ? raw_model : "");
        (void)snprintf(out_base_slug, slug_cap, "%s", raw_model ? raw_model : "");
        return;
    }

    size_t len = strlen(label);
    const char *detected_effort = "";
    size_t trim_len = len;
    if (len >= 5u && label[len - 1u] == ')') {
        const char *lp = strrchr(label, '(');
        if (lp && lp > label && *(lp - 1) == ' ') {
            size_t inner_len = (size_t)((label + len - 1u) - (lp + 1));
            char inner[32];
            if (inner_len > 0u && inner_len < sizeof(inner)) {
                memcpy(inner, lp + 1, inner_len);
                inner[inner_len] = '\0';
                if (strcasecmp(inner, "minimal") == 0) {
                    detected_effort = "minimal";
                } else if (strcasecmp(inner, "low") == 0) {
                    detected_effort = "low";
                } else if (strcasecmp(inner, "medium") == 0) {
                    detected_effort = "medium";
                } else if (strcasecmp(inner, "high") == 0) {
                    detected_effort = "high";
                } else if (strcasecmp(inner, "xhigh") == 0 || strcasecmp(inner, "extra high") == 0) {
                    detected_effort = "xhigh";
                } else if (strcasecmp(inner, "max") == 0) {
                    detected_effort = "max";
                }
                if (detected_effort[0] != '\0') {
                    trim_len = (size_t)((lp - 1) - label);
                    while (trim_len > 0u && label[trim_len - 1u] == ' ') {
                        trim_len--;
                    }
                }
            }
        }
    }

    if (trim_len >= name_cap) {
        trim_len = name_cap - 1u;
    }
    memcpy(out_base_name, label, trim_len);
    out_base_name[trim_len] = '\0';
    (void)snprintf(out_effort, effort_cap, "%s", detected_effort);
    agy_slugify_model_name(out_base_name, out_base_slug, slug_cap);
    if (out_base_slug[0] == '\0' && raw_model) {
        (void)snprintf(out_base_slug, slug_cap, "%s", raw_model);
    }
}

typedef struct AgyGroupedAlias {
    char slug[128];
    char display_name[128];
} AgyGroupedAlias;

static void agy_parse_model_catalog_doc(
    yyjson_val *root,
    AgyModelVariant **out_variants,
    size_t *out_vcount,
    AgyGroupedModel **out_groups,
    size_t *out_gcount,
    char *out_def_slug,
    size_t def_slug_cap,
    char *out_def_effort,
    size_t def_effort_cap
) {
    if (out_variants) *out_variants = NULL;
    if (out_vcount) *out_vcount = 0u;
    if (out_groups) *out_groups = NULL;
    if (out_gcount) *out_gcount = 0u;
    if (out_def_slug && def_slug_cap > 0u) out_def_slug[0] = '\0';
    if (out_def_effort && def_effort_cap > 0u) out_def_effort[0] = '\0';
    if (!yyjson_is_obj(root)) {
        return;
    }

    AgyModelVariant *variants = NULL;
    size_t vcount = 0u;
    size_t vcap = 0u;

    AgyGroupedModel *groups = NULL;
    size_t gcount = 0u;
    size_t gcap = 0u;

    /* Parse authoritative groupedModels (slug -> displayName) so new models map without hardcoding */
    AgyGroupedAlias *galiases = NULL;
    size_t gacount = 0u;
    size_t gacap = 0u;
    yyjson_val *gmodels = yyjson_obj_get(root, "groupedModels");
    if (yyjson_is_obj(gmodels)) {
        size_t gi = 0u, gmax = 0u;
        yyjson_val *gk = NULL, *gv = NULL;
        yyjson_obj_foreach(gmodels, gi, gmax, gk, gv) {
            const char *gslug = yyjson_get_str(gk);
            const char *gname = yyjson_is_obj(gv) ? agy_jstr(gv, "displayName") : "";
            if (!gslug || gslug[0] == '\0' || gname[0] == '\0') {
                continue;
            }
            if (gacount == gacap) {
                size_t ncap = gacap > 0u ? gacap * 2u : 16u;
                AgyGroupedAlias *ga = (AgyGroupedAlias *)realloc(galiases, ncap * sizeof(*galiases));
                if (ga) {
                    galiases = ga;
                    gacap = ncap;
                }
            }
            if (gacount < gacap) {
                AgyGroupedAlias *a = &galiases[gacount++];
                memset(a, 0, sizeof(*a));
                (void)snprintf(a->slug, sizeof(a->slug), "%s", gslug);
                (void)snprintf(a->display_name, sizeof(a->display_name), "%s", gname);
            }
        }
    }

    char def_raw[128] = "";
    yyjson_val *def_cfg = yyjson_obj_get(root, "defaultOverrideModelConfig");
    yyjson_val *def_moa = yyjson_obj_get(def_cfg, "modelOrAlias");
    const char *dm = agy_jstr(def_moa, "model");
    if (dm[0] != '\0') {
        (void)snprintf(def_raw, sizeof(def_raw), "%s", dm);
    }

    yyjson_val *cfgs = yyjson_obj_get(root, "clientModelConfigs");
    if (yyjson_is_arr(cfgs)) {
        size_t i = 0u;
        size_t max = 0u;
        yyjson_val *mv = NULL;
        yyjson_arr_foreach(cfgs, i, max, mv) {
            const char *label = agy_jstr(mv, "label");
            yyjson_val *moa = yyjson_obj_get(mv, "modelOrAlias");
            const char *raw_id = agy_jstr(moa, "model");
            if (raw_id[0] == '\0') {
                raw_id = agy_jstr(moa, "alias");
            }
            if (raw_id[0] == '\0' || label[0] == '\0') {
                continue;
            }

            char base_name[128];
            char base_slug[128];
            char eff[24];
            agy_parse_model_label(
                label, raw_id,
                base_name, sizeof(base_name),
                base_slug, sizeof(base_slug),
                eff, sizeof(eff)
            );
            for (size_t ai = 0u; ai < gacount; ai++) {
                if (strcasecmp(galiases[ai].display_name, base_name) == 0) {
                    (void)snprintf(base_slug, sizeof(base_slug), "%s", galiases[ai].slug);
                    break;
                }
            }

            if (vcount == vcap) {
                size_t ncap = vcap > 0u ? vcap * 2u : 32u;
                AgyModelVariant *gv = (AgyModelVariant *)realloc(variants, ncap * sizeof(*variants));
                if (gv) {
                    variants = gv;
                    vcap = ncap;
                }
            }
            if (vcount < vcap) {
                AgyModelVariant *v = &variants[vcount++];
                memset(v, 0, sizeof(*v));
                (void)snprintf(v->raw_model, sizeof(v->raw_model), "%s", raw_id);
                (void)snprintf(v->base_slug, sizeof(v->base_slug), "%s", base_slug);
                (void)snprintf(v->base_name, sizeof(v->base_name), "%s", base_name);
                (void)snprintf(v->effort, sizeof(v->effort), "%s", eff);
                v->is_alias = false;
            }

            if (out_groups) {
                AgyGroupedModel *gm = NULL;
                for (size_t gi = 0u; gi < gcount; gi++) {
                    if (strcmp(groups[gi].slug, base_slug) == 0) {
                        gm = &groups[gi];
                        break;
                    }
                }
                if (!gm) {
                    if (gcount == gcap) {
                        size_t ncap = gcap > 0u ? gcap * 2u : 16u;
                        AgyGroupedModel *gg = (AgyGroupedModel *)realloc(groups, ncap * sizeof(*groups));
                        if (gg) {
                            groups = gg;
                            gcap = ncap;
                        }
                    }
                    if (gcount < gcap) {
                        gm = &groups[gcount++];
                        memset(gm, 0, sizeof(*gm));
                        (void)snprintf(gm->slug, sizeof(gm->slug), "%s", base_slug);
                        (void)snprintf(gm->name, sizeof(gm->name), "%s", base_name);
                        const char *desc = agy_jstr(mv, "tagDescription");
                        if (desc[0] != '\0') {
                            (void)snprintf(gm->desc, sizeof(gm->desc), "%s", desc);
                        }
                    }
                }
                if (gm && eff[0] != '\0') {
                    bool dup = false;
                    for (size_t ei = 0u; ei < gm->effort_count; ei++) {
                        if (strcmp(gm->efforts[ei], eff) == 0) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup && gm->effort_count < 8u) {
                        (void)snprintf(gm->efforts[gm->effort_count++], 24u, "%s", eff);
                    }
                }
            }
        }
    }

    /* Parse deprecatedModelReplacements (oldModelEnum -> newModelEnum / newModelId) as inbound aliases */
    yyjson_val *depreps = yyjson_obj_get(root, "deprecatedModelReplacements");
    if (yyjson_is_obj(depreps)) {
        size_t di = 0u, dmax = 0u;
        yyjson_val *dk = NULL, *dv = NULL;
        yyjson_obj_foreach(depreps, di, dmax, dk, dv) {
            (void)dk;
            if (!yyjson_is_obj(dv)) {
                continue;
            }
            const char *old_enum = agy_jstr(dv, "oldModelEnum");
            const char *new_enum = agy_jstr(dv, "newModelEnum");
            const char *new_id = agy_jstr(dv, "newModelId");
            if (old_enum[0] == '\0') {
                continue;
            }

            bool exists = false;
            for (size_t vi = 0u; vi < vcount; vi++) {
                if (strcmp(variants[vi].raw_model, old_enum) == 0) {
                    exists = true;
                    break;
                }
            }
            if (exists) {
                continue;
            }

            char rep_slug[128] = "";
            char rep_name[128] = "";
            char rep_eff[24] = "";
            if (new_enum[0] != '\0') {
                for (size_t vi = 0u; vi < vcount; vi++) {
                    if (!variants[vi].is_alias && strcmp(variants[vi].raw_model, new_enum) == 0) {
                        (void)snprintf(rep_slug, sizeof(rep_slug), "%s", variants[vi].base_slug);
                        (void)snprintf(rep_name, sizeof(rep_name), "%s", variants[vi].base_name);
                        (void)snprintf(rep_eff, sizeof(rep_eff), "%s", variants[vi].effort);
                        break;
                    }
                }
            }
            if (rep_slug[0] == '\0' && new_id[0] != '\0') {
                agy_split_model_effort_slug(new_id, rep_slug, sizeof(rep_slug), rep_eff, sizeof(rep_eff));
                for (size_t vi = 0u; vi < vcount; vi++) {
                    if (!variants[vi].is_alias && strcmp(variants[vi].base_slug, rep_slug) == 0) {
                        (void)snprintf(rep_name, sizeof(rep_name), "%s", variants[vi].base_name);
                        break;
                    }
                }
                if (rep_name[0] == '\0') {
                    for (size_t ai = 0u; ai < gacount; ai++) {
                        if (strcmp(galiases[ai].slug, rep_slug) == 0) {
                            (void)snprintf(rep_name, sizeof(rep_name), "%s", galiases[ai].display_name);
                            break;
                        }
                    }
                }
                if (rep_name[0] == '\0') {
                    (void)snprintf(rep_name, sizeof(rep_name), "%s", rep_slug);
                }
            }
            if (rep_slug[0] == '\0') {
                continue;
            }

            if (vcount == vcap) {
                size_t ncap = vcap > 0u ? vcap * 2u : 32u;
                AgyModelVariant *gv = (AgyModelVariant *)realloc(variants, ncap * sizeof(*variants));
                if (gv) {
                    variants = gv;
                    vcap = ncap;
                }
            }
            if (vcount < vcap) {
                AgyModelVariant *v = &variants[vcount++];
                memset(v, 0, sizeof(*v));
                (void)snprintf(v->raw_model, sizeof(v->raw_model), "%s", old_enum);
                (void)snprintf(v->base_slug, sizeof(v->base_slug), "%s", rep_slug);
                (void)snprintf(v->base_name, sizeof(v->base_name), "%s", rep_name);
                (void)snprintf(v->effort, sizeof(v->effort), "%s", rep_eff);
                v->is_alias = true;
            }
        }
    }

    if (def_raw[0] != '\0') {
        for (size_t vi = 0u; vi < vcount; vi++) {
            if (strcmp(variants[vi].raw_model, def_raw) == 0) {
                if (out_def_slug && def_slug_cap > 0u) {
                    (void)snprintf(out_def_slug, def_slug_cap, "%s", variants[vi].base_slug);
                }
                if (out_def_effort && def_effort_cap > 0u) {
                    (void)snprintf(out_def_effort, def_effort_cap, "%s", variants[vi].effort);
                }
                break;
            }
        }
    }

    free(galiases);
    if (out_variants) {
        *out_variants = variants;
        if (out_vcount) *out_vcount = vcount;
    } else {
        free(variants);
    }
    if (out_groups) {
        *out_groups = groups;
        if (out_gcount) *out_gcount = gcount;
    } else {
        free(groups);
    }
}

static bool agy_refresh_model_catalog_sync(AntigravityManager *ag, char **out_json_copy, size_t *out_len_copy);

static bool agy_resolve_raw_to_canonical_locked(
    const AntigravityManager *ag,
    const char *raw_model,
    char *out_slug,
    size_t slug_cap,
    char *out_effort,
    size_t effort_cap
) {
    if (!raw_model || raw_model[0] == '\0') {
        return false;
    }
    for (size_t i = 0u; i < ag->model_variant_count; i++) {
        if (strcmp(ag->model_variants[i].raw_model, raw_model) == 0) {
            if (out_slug && slug_cap > 0u) {
                (void)snprintf(out_slug, slug_cap, "%s", ag->model_variants[i].base_slug);
            }
            if (out_effort && effort_cap > 0u && ag->model_variants[i].effort[0] != '\0') {
                (void)snprintf(out_effort, effort_cap, "%s", ag->model_variants[i].effort);
            }
            return true;
        }
    }
    if (agy_is_placeholder_model(raw_model)) {
        if (out_slug && slug_cap > 0u) {
            (void)snprintf(out_slug, slug_cap, "%s", raw_model);
        }
        return false;
    }

    /* Non-placeholder slug or label: check direct catalog match, then split effort / -tiered suffix */
    for (size_t i = 0u; i < ag->model_variant_count; i++) {
        if (strcasecmp(ag->model_variants[i].base_slug, raw_model) == 0 ||
            strcasecmp(ag->model_variants[i].base_name, raw_model) == 0) {
            if (out_slug && slug_cap > 0u) {
                (void)snprintf(out_slug, slug_cap, "%s", ag->model_variants[i].base_slug);
            }
            return true;
        }
    }

    char base[128];
    char split_eff[32];
    agy_split_model_effort_slug(raw_model, base, sizeof(base), split_eff, sizeof(split_eff));
    for (size_t i = 0u; i < ag->model_variant_count; i++) {
        if (strcasecmp(ag->model_variants[i].base_slug, base) == 0 ||
            strcasecmp(ag->model_variants[i].base_name, base) == 0) {
            (void)snprintf(base, sizeof(base), "%s", ag->model_variants[i].base_slug);
            break;
        }
    }
    if (out_slug && slug_cap > 0u) {
        (void)snprintf(out_slug, slug_cap, "%s", base);
    }
    if (out_effort && effort_cap > 0u && out_effort[0] == '\0' && split_eff[0] != '\0') {
        (void)snprintf(out_effort, effort_cap, "%s", split_eff);
    }
    return true;
}

static bool agy_has_variant_locked(const AntigravityManager *ag, const char *raw_model) {
    if (!ag || !raw_model || raw_model[0] == '\0') {
        return false;
    }
    for (size_t i = 0u; i < ag->model_variant_count; i++) {
        if (strcmp(ag->model_variants[i].raw_model, raw_model) == 0) {
            return true;
        }
    }
    return false;
}

static bool agy_claim_catalog_refresh_locked(AntigravityManager *ag, bool when_empty_only) {
    uint64_t now = monotonic_ms();
    bool empty_cat = (ag->model_variant_count == 0u);
    bool unknown_stale = (ag->models_unknown_refresh_ms == 0u ||
                          (now >= ag->models_unknown_refresh_ms &&
                           now - ag->models_unknown_refresh_ms >= AGY_MODELS_UNKNOWN_REFRESH_MS));
    if (!unknown_stale) {
        return false;
    }
    if (when_empty_only) {
        if (!empty_cat) {
            return false;
        }
        ag->models_unknown_refresh_ms = now;
        return true;
    }
    bool fetched_stale = (ag->models_fetched_ms == 0u ||
                          (now >= ag->models_fetched_ms &&
                           now - ag->models_fetched_ms >= AGY_MODELS_UNKNOWN_REFRESH_MS));
    if (empty_cat || fetched_stale) {
        ag->models_unknown_refresh_ms = now;
        return true;
    }
    return false;
}

static void agy_maybe_refresh_catalog_for_unknown(
    AntigravityManager *ag,
    const char *cand1,
    const char *cand2,
    bool allow_hub_refresh
) {
    if (!ag || !allow_hub_refresh) {
        return;
    }
    bool need_refresh = false;
    pthread_mutex_lock(&ag->mu);
    bool unknown1 = agy_is_placeholder_model(cand1) && !agy_has_variant_locked(ag, cand1);
    bool unknown2 = agy_is_placeholder_model(cand2) && !agy_has_variant_locked(ag, cand2);
    if (unknown1 || unknown2) {
        need_refresh = agy_claim_catalog_refresh_locked(ag, false);
    }
    pthread_mutex_unlock(&ag->mu);
    if (need_refresh) {
        (void)agy_refresh_model_catalog_sync(ag, NULL, NULL);
    }
}

static bool agy_match_non_alias_locked(
    const AntigravityManager *ag,
    const char *lookup,
    const char *want_effort,
    char *out_raw,
    size_t out_cap
) {
    const char *fallback_match = NULL;
    for (size_t i = 0u; i < ag->model_variant_count; i++) {
        const AgyModelVariant *v = &ag->model_variants[i];
        if (v->is_alias) {
            continue;
        }
        if (strcmp(v->base_slug, lookup) == 0 || strcasecmp(v->base_name, lookup) == 0) {
            if (!fallback_match) {
                fallback_match = v->raw_model;
            }
            if (v->effort[0] == '\0' || strcasecmp(v->effort, want_effort) == 0) {
                (void)snprintf(out_raw, out_cap, "%s", v->raw_model);
                return true;
            }
        }
    }
    if (fallback_match) {
        (void)snprintf(out_raw, out_cap, "%s", fallback_match);
        return true;
    }
    return false;
}

static bool agy_resolve_canonical_to_raw(
    AntigravityManager *ag,
    const char *model_or_slug,
    const char *effort,
    char *out_raw,
    size_t out_cap
) {
    if (!out_raw || out_cap == 0u) return false;
    out_raw[0] = '\0';
    if (!ag || !model_or_slug || model_or_slug[0] == '\0') return false;

    bool need_load = false;
    if (agy_hub_is_live(ag, false)) {
        pthread_mutex_lock(&ag->mu);
        need_load = agy_claim_catalog_refresh_locked(ag, true);
        pthread_mutex_unlock(&ag->mu);
    }
    if (need_load) {
        (void)agy_refresh_model_catalog_sync(ag, NULL, NULL);
    }

    const char *want_effort = (effort && effort[0] != '\0') ? effort : "high";
    pthread_mutex_lock(&ag->mu);
    const char *lookup = model_or_slug;
    for (size_t i = 0u; i < ag->model_variant_count; i++) {
        const AgyModelVariant *v = &ag->model_variants[i];
        if (strcmp(v->raw_model, lookup) == 0) {
            if (!v->is_alias && (!effort || effort[0] == '\0' || strcmp(v->effort, effort) == 0)) {
                (void)snprintf(out_raw, out_cap, "%s", v->raw_model);
                pthread_mutex_unlock(&ag->mu);
                return true;
            }
            /* Rewrite deprecated alias or effort-shifted raw model to its canonical base_slug */
            if ((!effort || effort[0] == '\0') && v->effort[0] != '\0') {
                want_effort = v->effort;
            }
            lookup = v->base_slug;
            break;
        }
    }
    if (agy_match_non_alias_locked(ag, lookup, want_effort, out_raw, out_cap)) {
        pthread_mutex_unlock(&ag->mu);
        return true;
    }
    if (!agy_is_placeholder_model(lookup)) {
        char split_base[128];
        char split_eff[32];
        agy_split_model_effort_slug(lookup, split_base, sizeof(split_base), split_eff, sizeof(split_eff));
        if (split_base[0] != '\0' && strcmp(split_base, lookup) != 0) {
            const char *eff_use = (effort && effort[0] != '\0') ? effort :
                                  (split_eff[0] != '\0' ? split_eff : "high");
            if (agy_match_non_alias_locked(ag, split_base, eff_use, out_raw, out_cap)) {
                pthread_mutex_unlock(&ag->mu);
                return true;
            }
        }
    }
    (void)snprintf(out_raw, out_cap, "%s", model_or_slug);
    pthread_mutex_unlock(&ag->mu);
    return false;
}

static bool agy_resolve_outbound_model(
    AntigravityManager *ag,
    const char *pref_model,
    const char *pref_effort,
    bool pref_has_effort,
    const char *watch_model,
    const char *watch_effort,
    char *out_raw,
    size_t out_cap
) {
    if (!out_raw || out_cap == 0u) return false;
    out_raw[0] = '\0';
    if (pref_model && pref_model[0] != '\0') {
        if (!agy_resolve_canonical_to_raw(ag, pref_model, pref_effort, out_raw, out_cap)) {
            out_raw[0] = '\0';
        }
    }
    if (out_raw[0] == '\0' && watch_model && watch_model[0] != '\0' &&
        !agy_is_placeholder_model(watch_model)) {
        const char *eff_use = pref_has_effort ? pref_effort : watch_effort;
        if (!agy_resolve_canonical_to_raw(ag, watch_model, eff_use, out_raw, out_cap)) {
            out_raw[0] = '\0';
        }
    }
    return out_raw[0] != '\0';
}

/* --- Persisted preferences (~/.fastcontrol/antigravity-state.json) --- */

static void agy_state_save(AntigravityManager *ag) {
    if (!ag || ag->home_dir[0] == '\0') {
        return;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *prefs_obj = yyjson_mut_obj(doc);

    char home_copy[PATH_MAX];
    pthread_mutex_lock(&ag->mu);
    (void)snprintf(home_copy, sizeof(home_copy), "%s", ag->home_dir);
    for (size_t i = 0u; i < ag->pref_count; i++) {
        const AgyPref *p = &ag->prefs[i];
        if (p->id[0] == '\0') {
            continue;
        }
        bool has_m = (p->model[0] != '\0');
        bool has_e = (p->has_effort && p->effort[0] != '\0');
        bool has_pm = (p->permission_mode[0] != '\0');
        if (!has_m && !has_e && !has_pm) {
            continue;
        }
        yyjson_mut_val *entry = yyjson_mut_obj(doc);
        if (has_m) {
            yyjson_mut_obj_add_strcpy(doc, entry, "model", p->model);
        }
        if (has_e) {
            yyjson_mut_obj_add_strcpy(doc, entry, "effort", p->effort);
        }
        if (has_pm) {
            yyjson_mut_obj_add_strcpy(doc, entry, "permissionMode", p->permission_mode);
        }
        yyjson_mut_val *k = yyjson_mut_strcpy(doc, p->id);
        if (k) {
            (void)yyjson_mut_obj_add(prefs_obj, k, entry);
        }
    }
    pthread_mutex_unlock(&ag->mu);

    yyjson_mut_obj_add_val(doc, root, "prefs", prefs_obj);
    size_t jlen = 0u;
    char *json = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES, &jlen);
    yyjson_mut_doc_free(doc);
    if (!json) {
        return;
    }

    /* SSD write hygiene: skip rewriting antigravity-state.json if content is identical */
    pthread_mutex_lock(&ag->mu);
    bool unchanged = (ag->last_state_json != NULL &&
                      ag->last_state_len == jlen &&
                      memcmp(ag->last_state_json, json, jlen) == 0);
    pthread_mutex_unlock(&ag->mu);
    if (unchanged) {
        free(json);
        return;
    }

    char dir[PATH_MAX];
    char path[PATH_MAX];
    int dn = snprintf(dir, sizeof(dir), "%s/.fastcontrol", home_copy);
    int pn = snprintf(path, sizeof(path), "%s/.fastcontrol/antigravity-state.json", home_copy);
    if (dn > 0 && (size_t)dn < sizeof(dir) && pn > 0 && (size_t)pn < sizeof(path)) {
        (void)mkdir(dir, 0700);
        if (write_file_atomic(path, json, jlen, 0600u)) {
            char *cache_copy = agy_strdup_n(json, jlen);
            if (cache_copy) {
                pthread_mutex_lock(&ag->mu);
                free(ag->last_state_json);
                ag->last_state_json = cache_copy;
                ag->last_state_len = jlen;
                pthread_mutex_unlock(&ag->mu);
            }
        }
    }
    free(json);
}

static void agy_state_load(AntigravityManager *ag) {
    if (!ag || ag->home_dir[0] == '\0') {
        return;
    }
    char path[PATH_MAX];
    int pn = snprintf(path, sizeof(path), "%s/.fastcontrol/antigravity-state.json", ag->home_dir);
    if (pn < 0 || (size_t)pn >= sizeof(path)) {
        return;
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    if (!read_file_bounded(path, AGY_MAX_STATE_FILE_BYTES, &raw, &raw_len) || !raw || raw_len == 0u) {
        free(raw);
        return;
    }
    yyjson_doc *doc = yyjson_read((const char *)raw, raw_len, 0);
    if (!doc) {
        free(raw);
        return;
    }
    pthread_mutex_lock(&ag->mu);
    free(ag->last_state_json);
    ag->last_state_json = agy_strdup_n((const char *)raw, raw_len);
    ag->last_state_len = ag->last_state_json ? raw_len : 0u;
    pthread_mutex_unlock(&ag->mu);
    free(raw);
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *prefs_val = yyjson_obj_get(root, "prefs");
    if (yyjson_is_obj(prefs_val)) {
        pthread_mutex_lock(&ag->mu);
        size_t idx = 0u;
        size_t max = 0u;
        yyjson_val *k = NULL;
        yyjson_val *v = NULL;
        yyjson_obj_foreach(prefs_val, idx, max, k, v) {
            const char *cid = yyjson_get_str(k);
            if (!cid || cid[0] == '\0' || !yyjson_is_obj(v)) {
                continue;
            }
            const char *model = agy_jstr(v, "model");
            const char *effort = agy_jstr(v, "effort");
            const char *pm = agy_jstr(v, "permissionMode");
            if (model[0] == '\0' && effort[0] == '\0' && pm[0] == '\0') {
                continue;
            }
            if (ag->pref_count == ag->pref_cap) {
                size_t ncap = ag->pref_cap > 0u ? ag->pref_cap * 2u : 16u;
                AgyPref *grown = (AgyPref *)realloc(ag->prefs, ncap * sizeof(AgyPref));
                if (!grown) {
                    break;
                }
                ag->prefs = grown;
                ag->pref_cap = ncap;
            }
            AgyPref *p = &ag->prefs[ag->pref_count++];
            memset(p, 0, sizeof(*p));
            (void)snprintf(p->id, sizeof(p->id), "%s", cid);
            if (model[0] != '\0') {
                (void)snprintf(p->model, sizeof(p->model), "%s", model);
            }
            if (effort[0] != '\0') {
                p->has_effort = true;
                (void)snprintf(p->effort, sizeof(p->effort), "%s", effort);
            }
            if (pm[0] != '\0') {
                (void)snprintf(p->permission_mode, sizeof(p->permission_mode), "%s", pm);
            }
        }
        pthread_mutex_unlock(&ag->mu);
    }
    yyjson_doc_free(doc);
}

/* --- Per-conversation preferences --- */

static void agy_pref_update(
    AntigravityManager *ag,
    const char *id,
    const char *model,
    const char *effort,
    bool has_effort,
    const char *perm_mode
) {
    if (!ag || !id || id[0] == '\0') {
        return;
    }
    pthread_mutex_lock(&ag->mu);
    AgyPref *p = NULL;
    for (size_t i = 0u; i < ag->pref_count; i++) {
        if (strcmp(ag->prefs[i].id, id) == 0) {
            p = &ag->prefs[i];
            break;
        }
    }
    bool dirty = false;
    if (!p) {
        if (ag->pref_count == ag->pref_cap) {
            size_t ncap = ag->pref_cap > 0u ? ag->pref_cap * 2u : 16u;
            AgyPref *grown = (AgyPref *)realloc(ag->prefs, ncap * sizeof(AgyPref));
            if (!grown) {
                pthread_mutex_unlock(&ag->mu);
                return;
            }
            ag->prefs = grown;
            ag->pref_cap = ncap;
        }
        p = &ag->prefs[ag->pref_count++];
        memset(p, 0, sizeof(*p));
        (void)snprintf(p->id, sizeof(p->id), "%s", id);
        dirty = true;
    }
    if (model && model[0] != '\0') {
        char norm_model[128] = "";
        char norm_eff[32] = "";
        bool ok_m = agy_resolve_raw_to_canonical_locked(
            ag, model, norm_model, sizeof(norm_model), norm_eff, sizeof(norm_eff)
        );
        if (ok_m && norm_model[0] != '\0' && strcmp(p->model, norm_model) != 0) {
            (void)snprintf(p->model, sizeof(p->model), "%s", norm_model);
            dirty = true;
        }
    }
    if (has_effort) {
        const char *eff_val = effort ? effort : "";
        if (!p->has_effort || strcmp(p->effort, eff_val) != 0) {
            p->has_effort = true;
            (void)snprintf(p->effort, sizeof(p->effort), "%s", eff_val);
            dirty = true;
        }
    }
    if (perm_mode && perm_mode[0] != '\0' && strcmp(p->permission_mode, perm_mode) != 0) {
        (void)snprintf(p->permission_mode, sizeof(p->permission_mode), "%s", perm_mode);
        dirty = true;
    }
    pthread_mutex_unlock(&ag->mu);
    if (dirty) {
        agy_state_save(ag);
    }
}

static void agy_pref_get(
    AntigravityManager *ag,
    const char *id,
    char *out_model,
    size_t model_cap,
    char *out_effort,
    size_t effort_cap,
    bool *out_has_effort,
    char *out_perm,
    size_t perm_cap
) {
    if (out_model && model_cap > 0u) out_model[0] = '\0';
    if (out_effort && effort_cap > 0u) out_effort[0] = '\0';
    if (out_has_effort) *out_has_effort = false;
    if (out_perm && perm_cap > 0u) out_perm[0] = '\0';
    if (!ag || !id || id[0] == '\0') {
        return;
    }
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->pref_count; i++) {
        if (strcmp(ag->prefs[i].id, id) == 0) {
            if (out_model && model_cap > 0u) {
                (void)snprintf(out_model, model_cap, "%s", ag->prefs[i].model);
            }
            if (out_effort && effort_cap > 0u) {
                (void)snprintf(out_effort, effort_cap, "%s", ag->prefs[i].effort);
            }
            if (out_has_effort) {
                *out_has_effort = ag->prefs[i].has_effort;
            }
            if (out_perm && perm_cap > 0u) {
                (void)snprintf(out_perm, perm_cap, "%s", ag->prefs[i].permission_mode);
            }
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);
}

/* --- Subagent lookup, running-count tracking, and prev-state sync --- */

static bool agy_is_subagent_id_locked(const AntigravityManager *ag, const char *id) {
    if (!ag || !id || id[0] == '\0') {
        return false;
    }
    for (size_t i = 0u; i < ag->subagent_id_count; i++) {
        if (ag->subagent_ids[i] && strcmp(ag->subagent_ids[i], id) == 0) {
            return true;
        }
    }
    for (size_t i = 0u; i < ag->live_subagent_count; i++) {
        if (strcmp(ag->live_subagents[i].id, id) == 0) {
            return true;
        }
    }
    return false;
}

static bool agy_is_subagent_id(AntigravityManager *ag, const char *id) {
    if (!ag || !id || id[0] == '\0') {
        return false;
    }
    char db_path[PATH_MAX];
    pthread_mutex_lock(&ag->mu);
    if (agy_is_subagent_id_locked(ag, id)) {
        pthread_mutex_unlock(&ag->mu);
        return true;
    }
    for (size_t i = 0u; i < ag->thread_count; i++) {
        if (strcmp(ag->threads[i].id, id) == 0) {
            bool sub = ag->threads[i].subagent;
            pthread_mutex_unlock(&ag->mu);
            return sub;
        }
    }
    (void)snprintf(db_path, sizeof(db_path),
                   "%s/.gemini/antigravity/conversation_summaries.db", ag->home_dir);
    pthread_mutex_unlock(&ag->mu);

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK || !db) {
        if (db) sqlite3_close(db);
        return false;
    }
    sqlite3_busy_timeout(db, 150);
    bool found_sub = false;
    const char *sql =
        "SELECT 1 FROM conversation_summaries "
        "WHERE conversation_id = ?1 "
        "AND (non_top_level <> 0 OR parent_conversation_id <> '' "
        "OR spawner_conversation_id <> '' OR nesting_depth > 0) LIMIT 1";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            found_sub = true;
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return found_sub;
}

/* Caller holds ag->mu. Counts live running top-level conversations. */
static bool agy_update_running_count_locked(AntigravityManager *ag) {
    if (!ag) {
        return false;
    }
    size_t run_cnt = 0u;
    for (size_t i = 0u; i < ag->thread_count; i++) {
        if (ag->threads[i].subagent || ag->threads[i].archived) {
            continue;
        }
        bool is_run = ag->threads[i].running;
        for (size_t wi = 0u; wi < ag->watch_count; wi++) {
            AgyWatch *w = ag->watches[wi];
            if (strcmp(w->id, ag->threads[i].id) == 0) {
                pthread_mutex_lock(&w->mu);
                if (w->have_snapshot) {
                    is_run = w->running;
                }
                pthread_mutex_unlock(&w->mu);
                break;
            }
        }
        if (is_run) {
            run_cnt++;
        }
    }
    for (size_t wi = 0u; wi < ag->watch_count; wi++) {
        AgyWatch *w = ag->watches[wi];
        if (w->is_subagent || agy_is_subagent_id_locked(ag, w->id)) {
            continue;
        }
        bool in_threads = false;
        for (size_t i = 0u; i < ag->thread_count; i++) {
            if (strcmp(ag->threads[i].id, w->id) == 0) {
                in_threads = true;
                break;
            }
        }
        if (in_threads) {
            continue;
        }
        pthread_mutex_lock(&w->mu);
        bool is_run = w->have_snapshot && w->running;
        pthread_mutex_unlock(&w->mu);
        if (is_run) {
            run_cnt++;
        }
    }
    size_t prev = atomic_exchange_explicit(&ag->running_count, run_cnt, memory_order_acq_rel);
    return prev != run_cnt;
}

/* Pure state-machine transition helper for Antigravity completion confirmation.
 * Requires continuous idle across >= AGY_COMPLETE_MIN_IDLE_POLLS polls and
 * >= AGY_COMPLETE_SETTLE_MS ms, and never emits completed while attention is active. */
bool agy_eval_completion_transition(
    bool seen,
    bool prev_running,
    bool prev_attention,
    bool prev_pending_complete,
    uint64_t prev_idle_since_ms,
    uint32_t prev_idle_polls,
    bool cur_effective_running,
    bool cur_attention,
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

    if (cur_effective_running && !cur_attention) {
        next_running = true;
        if (!seen || (!prev_running && !prev_pending_complete)) {
            emit_started = true;
        }
    } else if (cur_attention) {
        /* Waiting for user approval/input: suppress completion completely. */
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
            } else if (polls >= AGY_COMPLETE_MIN_IDLE_POLLS &&
                       now_ms >= prev_idle_since_ms &&
                       (now_ms - prev_idle_since_ms) >= AGY_COMPLETE_SETTLE_MS) {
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

/* Pure helper for StreamAgentStateUpdates frames: partial deltas omitting status/executableStatus
 * or carrying CASCADE_RUN_STATUS_UNSPECIFIED preserve the existing running flag. */
bool agy_stream_update_running_state(
    bool cur_running,
    const char *st_str,
    const char *ex_str,
    bool *out_changed
) {
    bool has_st = (st_str != NULL && st_str[0] != '\0' &&
                   strcmp(st_str, "CASCADE_RUN_STATUS_UNSPECIFIED") != 0);
    bool has_ex = (ex_str != NULL && ex_str[0] != '\0' &&
                   strcmp(ex_str, "CASCADE_RUN_STATUS_UNSPECIFIED") != 0);
    if (!has_st && !has_ex) {
        if (out_changed) *out_changed = false;
        return cur_running;
    }
    bool next_running =
        (has_st && strcmp(st_str, "CASCADE_RUN_STATUS_RUNNING") == 0) ||
        (has_ex && strcmp(ex_str, "CASCADE_RUN_STATUS_RUNNING") == 0);
    if (out_changed) *out_changed = (next_running != cur_running);
    return next_running;
}

bool agy_should_expire_offline_pending(
    bool pending_complete,
    uint64_t idle_since_ms,
    uint64_t now_ms
) {
    return pending_complete &&
           now_ms >= idle_since_ms &&
           (now_ms - idle_since_ms) >= AGY_PENDING_OFFLINE_EXPIRE_MS;
}

/* Caller holds ag->mu. Expires stale pending_complete flags when LS stays unreachable
 * so hub dormancy always re-engages without emitting false completion toasts. */
static void agy_expire_offline_pending_locked(AntigravityManager *ag, uint64_t now_ms) {
    if (!ag || !ag->prev_states) {
        return;
    }
    for (size_t pi = 0u; pi < ag->prev_count; pi++) {
        if (agy_should_expire_offline_pending(ag->prev_states[pi].pending_complete,
                                              ag->prev_states[pi].idle_since_ms,
                                              now_ms)) {
            ag->prev_states[pi].pending_complete = false;
            ag->prev_states[pi].idle_since_ms = 0u;
            ag->prev_states[pi].idle_polls = 0u;
        }
    }
}

/* Caller holds ag->mu. Updates prev_states entry so watch and poller never duplicate events. */
static void agy_prev_state_sync_locked(
    AntigravityManager *ag,
    const char *id,
    bool set_run,
    bool running,
    bool set_attn,
    bool attention
) {
    if (!ag || !id || id[0] == '\0') {
        return;
    }
    for (size_t i = 0u; i < ag->prev_count; i++) {
        if (strcmp(ag->prev_states[i].id, id) == 0) {
            if (set_run) {
                ag->prev_states[i].running = running;
                ag->prev_states[i].pending_complete = false;
                ag->prev_states[i].idle_since_ms = 0u;
                ag->prev_states[i].idle_polls = 0u;
            }
            if (set_attn) {
                ag->prev_states[i].attention = attention;
                if (attention) {
                    ag->prev_states[i].pending_complete = false;
                    ag->prev_states[i].idle_since_ms = 0u;
                    ag->prev_states[i].idle_polls = 0u;
                }
            }
            return;
        }
    }
    if (!ag->has_prev_snapshot) {
        return;
    }
    AgyPrevState *grown = (AgyPrevState *)realloc(ag->prev_states, (ag->prev_count + 1u) * sizeof(AgyPrevState));
    if (!grown) {
        return;
    }
    ag->prev_states = grown;
    AgyPrevState *ps = &ag->prev_states[ag->prev_count++];
    memset(ps, 0, sizeof(*ps));
    (void)snprintf(ps->id, sizeof(ps->id), "%s", id);
    if (set_run) {
        ps->running = running;
    }
    if (set_attn) {
        ps->attention = attention;
    }
}

/* --- Outbound media caching & extraction (images and audio) --- */

static bool agy_mem_contains_bytes(const uint8_t *haystack, size_t hlen, const uint8_t *needle, size_t nlen) {
    if (!haystack || !needle || nlen == 0u || hlen < nlen) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= hlen; i++) {
        if (memcmp(haystack + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static bool agy_is_image_magic(const uint8_t *b, size_t n) {
    if (!b || n < 3u) {
        return false;
    }
    if (n >= 8u && memcmp(b, "\x89PNG\r\n\x1a\n", 8u) == 0) {
        return true;
    }
    if (b[0] == 0xffu && b[1] == 0xd8u && b[2] == 0xffu) {
        return true;
    }
    if (n >= 6u && (memcmp(b, "GIF87a", 6u) == 0 || memcmp(b, "GIF89a", 6u) == 0)) {
        return true;
    }
    if (n >= 12u && memcmp(b, "RIFF", 4u) == 0 && memcmp(b + 8, "WEBP", 4u) == 0) {
        return true;
    }
    return false;
}

static bool agy_is_audio_magic(const uint8_t *b, size_t n) {
    if (!b || n < 3u) {
        return false;
    }
    if (n >= 12u && memcmp(b, "RIFF", 4u) == 0 && memcmp(b + 8, "WAVE", 4u) == 0) {
        return true;
    }
    if (n >= 12u && memcmp(b, "FORM", 4u) == 0 && memcmp(b + 8, "AIFF", 4u) == 0) {
        return true;
    }
    if (memcmp(b, "ID3", 3u) == 0) {
        return true;
    }
    if (n >= 4u && memcmp(b, "OggS", 4u) == 0) {
        static const uint8_t opus_tag[8] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd'};
        static const uint8_t vorbis_tag[7] = {0x01, 'v', 'o', 'r', 'b', 'i', 's'};
        size_t probe = n < 512u ? n : 512u;
        if (agy_mem_contains_bytes(b, probe, opus_tag, sizeof(opus_tag)) ||
            agy_mem_contains_bytes(b, probe, vorbis_tag, sizeof(vorbis_tag))) {
            return true;
        }
    }
    if (n >= 4u && memcmp(b, "fLaC", 4u) == 0) {
        return true;
    }
    if (n >= 12u && memcmp(b + 4, "ftyp", 4u) == 0) {
        return true;
    }
    if (n >= 4u && b[0] == 0xffu) {
        if ((b[1] & 0xf6u) == 0xf0u) {
            return true;
        }
        if ((b[1] & 0xe0u) == 0xe0u && (b[1] & 0x06u) != 0u &&
            (b[2] & 0xf0u) != 0xf0u && (b[2] & 0xf0u) != 0u &&
            (b[2] & 0x0cu) != 0x0cu) {
            return true;
        }
    }
    return false;
}

static bool agy_is_http_url(const char *s) {
    return s && (strncmp(s, "http://", 7u) == 0 || strncmp(s, "https://", 8u) == 0);
}

static bool agy_is_64_lower_hex(const char *s) {
    if (!s || strlen(s) != 64u) {
        return false;
    }
    for (size_t i = 0u; i < 64u; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

static bool agy_file_is_regular_nonempty(const char *path, size_t max_bytes) {
    if (!path || path[0] != '/') {
        return false;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
           st.st_size > 0 && (uint64_t)st.st_size <= (uint64_t)max_bytes;
}

static bool agy_file_matches_media(const char *path, bool is_audio) {
    if (!path || path[0] != '/') {
        return false;
    }
    size_t max_bytes = is_audio ? AGY_MAX_AUDIO_CACHE_BYTES : AGY_MAX_IMAGE_CACHE_BYTES;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || (uint64_t)st.st_size > (uint64_t)max_bytes) {
        close(fd);
        return false;
    }
    uint8_t head[512];
    ssize_t n = pread(fd, head, sizeof(head), 0);
    close(fd);
    if (n <= 0) {
        return false;
    }
    return is_audio ? agy_is_audio_magic(head, (size_t)n) : agy_is_image_magic(head, (size_t)n);
}

static int agy_b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a') + 26;
    if (c >= '0' && c <= '9') return (int)(c - '0') + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static uint8_t *agy_base64_decode(const char *src, size_t max_bytes, size_t *out_len) {
    if (out_len) {
        *out_len = 0u;
    }
    if (!src || src[0] == '\0') {
        return NULL;
    }
    const char *p = src;
    if (strncmp(p, "data:", 5u) == 0) {
        const char *comma = strchr(p, ',');
        if (!comma || (size_t)(comma - p) < 12u || memcmp(comma - 7, ";base64", 7u) != 0) {
            return NULL;
        }
        p = comma + 1;
    }
    size_t slen = strlen(p);
    if (slen == 0u) {
        return NULL;
    }
    size_t est = (slen / 4u + 1u) * 3u;
    if (est > max_bytes + 4u) {
        est = max_bytes + 4u;
    }
    uint8_t *out = (uint8_t *)malloc(est);
    if (!out) {
        return NULL;
    }
    uint32_t accum = 0u;
    int bits = 0;
    size_t pos = 0u;
    for (size_t i = 0u; i < slen; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        if (c == '=') {
            break;
        }
        int v = agy_b64_val(c);
        if (v < 0) {
            free(out);
            return NULL;
        }
        accum = (accum << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (pos >= max_bytes) {
                free(out);
                return NULL;
            }
            out[pos++] = (uint8_t)((accum >> bits) & 0xffu);
        }
    }
    if (pos == 0u) {
        free(out);
        return NULL;
    }
    if (out_len) {
        *out_len = pos;
    }
    return out;
}

static char *agy_cache_media_bytes(
    const char *home_dir,
    const uint8_t *raw,
    size_t raw_len,
    bool is_audio
) {
    if (!home_dir || home_dir[0] == '\0' || !raw || raw_len == 0u) {
        return NULL;
    }
    size_t max_bytes = is_audio ? AGY_MAX_AUDIO_CACHE_BYTES : AGY_MAX_IMAGE_CACHE_BYTES;
    if (raw_len > max_bytes) {
        return NULL;
    }
    bool magic_ok = is_audio ? agy_is_audio_magic(raw, raw_len) : agy_is_image_magic(raw, raw_len);
    if (!magic_ok) {
        return NULL;
    }

    unsigned char digest[32];
    unsigned int dlen = 0u;
    if (EVP_Digest(raw, raw_len, digest, &dlen, EVP_sha256(), NULL) != 1 || dlen != 32u) {
        return NULL;
    }
    static const char kHex[] = "0123456789abcdef";
    char hex_s[65];
    for (size_t i = 0u; i < 32u; i++) {
        hex_s[i * 2u] = kHex[(digest[i] >> 4) & 0x0fu];
        hex_s[i * 2u + 1u] = kHex[digest[i] & 0x0fu];
    }
    hex_s[64] = '\0';

    char base_dir[PATH_MAX];
    char media_dir[PATH_MAX];
    char path[PATH_MAX];
    int bn = snprintf(base_dir, sizeof(base_dir), "%s/.fastcontrol", home_dir);
    int mn = snprintf(media_dir, sizeof(media_dir), "%s/.fastcontrol/%s",
                      home_dir, is_audio ? "audio" : "images");
    int pn = snprintf(path, sizeof(path), "%s/.fastcontrol/%s/%s",
                      home_dir, is_audio ? "audio" : "images", hex_s);
    if (bn < 0 || (size_t)bn >= sizeof(base_dir) ||
        mn < 0 || (size_t)mn >= sizeof(media_dir) ||
        pn < 0 || (size_t)pn >= sizeof(path)) {
        return NULL;
    }
    /* SSD write hygiene: stat first and skip mkdir/rewrite if SHA-256 file already exists */
    struct stat st;
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size == raw_len) {
        return agy_strdup(path);
    }
    (void)mkdir(base_dir, 0700);
    (void)mkdir(media_dir, 0700);
    if (!write_file_atomic(path, raw, raw_len, 0600u)) {
        return NULL;
    }
    return agy_strdup(path);
}

typedef struct AgyMediaBag {
    char *images[AGY_MAX_MEDIA_PER_ITEM];
    size_t image_count;
    char *audio[AGY_MAX_MEDIA_PER_ITEM];
    size_t audio_count;
} AgyMediaBag;

static void agy_media_bag_free(AgyMediaBag *bag) {
    if (!bag) {
        return;
    }
    for (size_t i = 0u; i < bag->image_count; i++) {
        free(bag->images[i]);
    }
    for (size_t i = 0u; i < bag->audio_count; i++) {
        free(bag->audio[i]);
    }
    memset(bag, 0, sizeof(*bag));
}

static void agy_media_bag_add(AgyMediaBag *bag, const char *val, bool is_audio) {
    if (!bag || !val || val[0] == '\0') {
        return;
    }
    if (val[0] != '/' && !agy_is_http_url(val)) {
        return;
    }
    char **arr = is_audio ? bag->audio : bag->images;
    size_t *cnt = is_audio ? &bag->audio_count : &bag->image_count;
    if (*cnt >= AGY_MAX_MEDIA_PER_ITEM) {
        return;
    }
    for (size_t i = 0u; i < *cnt; i++) {
        if (strcmp(arr[i], val) == 0) {
            return;
        }
    }
    char *copy = agy_strdup(val);
    if (copy) {
        arr[(*cnt)++] = copy;
    }
}

static void agy_media_bag_move_to_item(AgyMediaBag *bag, AgyItem *it) {
    if (!bag || !it) {
        return;
    }
    if (bag->image_count > 0u) {
        it->images = (char **)calloc(bag->image_count, sizeof(char *));
        if (it->images) {
            for (size_t i = 0u; i < bag->image_count; i++) {
                it->images[i] = bag->images[i];
                bag->images[i] = NULL;
            }
            it->image_count = bag->image_count;
            bag->image_count = 0u;
        }
    }
    if (bag->audio_count > 0u) {
        it->audio = (char **)calloc(bag->audio_count, sizeof(char *));
        if (it->audio) {
            for (size_t i = 0u; i < bag->audio_count; i++) {
                it->audio[i] = bag->audio[i];
                bag->audio[i] = NULL;
            }
            it->audio_count = bag->audio_count;
            bag->audio_count = 0u;
        }
    }
    agy_media_bag_free(bag);
}

static bool agy_url_ext_is_audio(const char *u) {
    if (!u) return false;
    const char *q = strpbrk(u, "?#");
    size_t len = q ? (size_t)(q - u) : strlen(u);
    static const char *const kAudExts[] = {".mp3", ".wav", ".m4a", ".aac", ".ogg", ".opus", ".flac", ".aif", ".aiff"};
    for (size_t i = 0u; i < sizeof(kAudExts) / sizeof(kAudExts[0]); i++) {
        size_t el = strlen(kAudExts[i]);
        if (len >= el && strncasecmp(u + len - el, kAudExts[i], el) == 0) {
            return true;
        }
    }
    return false;
}

static bool agy_url_ext_is_image(const char *u) {
    if (!u) return false;
    const char *q = strpbrk(u, "?#");
    size_t len = q ? (size_t)(q - u) : strlen(u);
    static const char *const kImgExts[] = {".png", ".jpg", ".jpeg", ".gif", ".webp"};
    for (size_t i = 0u; i < sizeof(kImgExts) / sizeof(kImgExts[0]); i++) {
        size_t el = strlen(kImgExts[i]);
        if (len >= el && strncasecmp(u + len - el, kImgExts[i], el) == 0) {
            return true;
        }
    }
    return false;
}

static void agy_collect_media_obj(yyjson_val *m, const char *home_dir, AgyMediaBag *bag) {
    if (!yyjson_is_obj(m) || !bag) {
        return;
    }
    const char *mime = agy_jstr(m, "mimeType");
    bool is_img_mime = (strncasecmp(mime, "image/", 6u) == 0);
    bool is_aud_mime = (strncasecmp(mime, "audio/", 6u) == 0);
    bool mime_unspecified = (mime[0] == '\0');
    if (!is_img_mime && !is_aud_mime && !mime_unspecified) {
        return;
    }

    /* 1) uri (http/https passthrough, or local regular non-empty file) */
    const char *uri = agy_jstr(m, "uri");
    if (uri[0] != '\0') {
        if (agy_is_http_url(uri)) {
            if (is_img_mime || (mime_unspecified && agy_url_ext_is_image(uri))) {
                agy_media_bag_add(bag, uri, false);
                return;
            }
            if (is_aud_mime || (mime_unspecified && agy_url_ext_is_audio(uri))) {
                agy_media_bag_add(bag, uri, true);
                return;
            }
        } else {
            char path[PATH_MAX];
            agy_uri_to_path(uri, path, sizeof(path));
            if (path[0] == '/') {
                if (is_img_mime && agy_file_is_regular_nonempty(path, AGY_MAX_IMAGE_CACHE_BYTES)) {
                    agy_media_bag_add(bag, path, false);
                    return;
                }
                if (is_aud_mime && agy_file_is_regular_nonempty(path, AGY_MAX_AUDIO_CACHE_BYTES)) {
                    agy_media_bag_add(bag, path, true);
                    return;
                }
                if (mime_unspecified) {
                    if (agy_file_matches_media(path, false)) {
                        agy_media_bag_add(bag, path, false);
                        return;
                    }
                    if (agy_file_matches_media(path, true)) {
                        agy_media_bag_add(bag, path, true);
                        return;
                    }
                }
            }
        }
    }

    /* 2) blobref.blobId -> ~/.gemini/antigravity/media_cas/cas/<id[0..1]>/<id> fallback cas/<id> */
    yyjson_val *br = yyjson_obj_get(m, "blobref");
    const char *bid = agy_jstr(br, "blobId");
    if (agy_is_64_lower_hex(bid) && home_dir && home_dir[0] != '\0') {
        char cas_paths[2][PATH_MAX];
        (void)snprintf(cas_paths[0], sizeof(cas_paths[0]),
                       "%s/.gemini/antigravity/media_cas/cas/%c%c/%s",
                       home_dir, bid[0], bid[1], bid);
        (void)snprintf(cas_paths[1], sizeof(cas_paths[1]),
                       "%s/.gemini/antigravity/media_cas/cas/%s",
                       home_dir, bid);
        for (size_t ci = 0u; ci < 2u; ci++) {
            const char *cp = cas_paths[ci];
            if (is_img_mime && agy_file_is_regular_nonempty(cp, AGY_MAX_IMAGE_CACHE_BYTES)) {
                agy_media_bag_add(bag, cp, false);
                return;
            }
            if (is_aud_mime && agy_file_is_regular_nonempty(cp, AGY_MAX_AUDIO_CACHE_BYTES)) {
                agy_media_bag_add(bag, cp, true);
                return;
            }
            if (mime_unspecified) {
                if (agy_file_matches_media(cp, false)) {
                    agy_media_bag_add(bag, cp, false);
                    return;
                }
                if (agy_file_matches_media(cp, true)) {
                    agy_media_bag_add(bag, cp, true);
                    return;
                }
            }
        }
    }

    /* 3) inlineData -> base64 decode + magic check -> SHA-256 cache */
    const char *idata = agy_jstr(m, "inlineData");
    if (idata[0] != '\0' && home_dir && home_dir[0] != '\0') {
        size_t dec_max = is_img_mime ? AGY_MAX_IMAGE_CACHE_BYTES : AGY_MAX_AUDIO_CACHE_BYTES;
        size_t raw_len = 0u;
        uint8_t *raw = agy_base64_decode(idata, dec_max, &raw_len);
        if (raw && raw_len > 0u) {
            char *cached = NULL;
            bool cached_audio = false;
            if (is_img_mime || (mime_unspecified && agy_is_image_magic(raw, raw_len))) {
                cached = agy_cache_media_bytes(home_dir, raw, raw_len, false);
                cached_audio = false;
            } else if (is_aud_mime || (mime_unspecified && agy_is_audio_magic(raw, raw_len))) {
                cached = agy_cache_media_bytes(home_dir, raw, raw_len, true);
                cached_audio = true;
            }
            free(raw);
            if (cached) {
                agy_media_bag_add(bag, cached, cached_audio);
                free(cached);
                return;
            }
        } else {
            free(raw);
        }
    }

    /* 4) sourceUri -> regular non-empty file + magic-byte check matching image/audio */
    const char *suri = agy_jstr(m, "sourceUri");
    if (suri[0] != '\0') {
        char path[PATH_MAX];
        agy_uri_to_path(suri, path, sizeof(path));
        if (path[0] == '/') {
            if ((is_img_mime || mime_unspecified) && agy_file_matches_media(path, false)) {
                agy_media_bag_add(bag, path, false);
                return;
            }
            if ((is_aud_mime || mime_unspecified) && agy_file_matches_media(path, true)) {
                agy_media_bag_add(bag, path, true);
                return;
            }
        }
    }

    /* 5) thumbnail (for image MIME types only -> base64 decode + image magic check -> cache) */
    if ((is_img_mime || mime_unspecified) && home_dir && home_dir[0] != '\0') {
        const char *thumb = agy_jstr(m, "thumbnail");
        if (thumb[0] != '\0') {
            size_t raw_len = 0u;
            uint8_t *raw = agy_base64_decode(thumb, AGY_MAX_IMAGE_CACHE_BYTES, &raw_len);
            if (raw && raw_len > 0u) {
                char *cached = agy_cache_media_bytes(home_dir, raw, raw_len, false);
                free(raw);
                if (cached) {
                    agy_media_bag_add(bag, cached, false);
                    free(cached);
                    return;
                }
            } else {
                free(raw);
            }
        }
    }
}

static void agy_collect_media_arr(yyjson_val *arr, const char *home_dir, AgyMediaBag *bag) {
    if (!yyjson_is_arr(arr) || !bag) {
        return;
    }
    size_t idx = 0u;
    size_t max = 0u;
    yyjson_val *v = NULL;
    yyjson_arr_foreach(arr, idx, max, v) {
        agy_collect_media_obj(v, home_dir, bag);
    }
}

static void agy_collect_image_data_obj(yyjson_val *img, const char *home_dir, AgyMediaBag *bag) {
    if (!yyjson_is_obj(img) || !bag) {
        return;
    }
    const char *uri = agy_jstr(img, "uri");
    if (uri[0] != '\0') {
        if (agy_is_http_url(uri)) {
            agy_media_bag_add(bag, uri, false);
            return;
        }
        char path[PATH_MAX];
        agy_uri_to_path(uri, path, sizeof(path));
        if (agy_file_is_regular_nonempty(path, AGY_MAX_IMAGE_CACHE_BYTES)) {
            agy_media_bag_add(bag, path, false);
            return;
        }
    }
    const char *b64 = agy_jstr(img, "base64Data");
    if (b64[0] != '\0' && home_dir && home_dir[0] != '\0') {
        size_t raw_len = 0u;
        uint8_t *raw = agy_base64_decode(b64, AGY_MAX_IMAGE_CACHE_BYTES, &raw_len);
        if (raw && raw_len > 0u) {
            char *cached = agy_cache_media_bytes(home_dir, raw, raw_len, false);
            free(raw);
            if (cached) {
                agy_media_bag_add(bag, cached, false);
                free(cached);
            }
        } else {
            free(raw);
        }
    }
}

static void agy_collect_image_data_arr(yyjson_val *arr, const char *home_dir, AgyMediaBag *bag) {
    if (!yyjson_is_arr(arr) || !bag) {
        return;
    }
    size_t idx = 0u;
    size_t max = 0u;
    yyjson_val *v = NULL;
    yyjson_arr_foreach(arr, idx, max, v) {
        agy_collect_image_data_obj(v, home_dir, bag);
    }
}

static void agy_collect_content_blocks(yyjson_val *blocks, const char *home_dir, AgyMediaBag *bag) {
    if (!yyjson_is_arr(blocks) || !bag) {
        return;
    }
    size_t idx = 0u;
    size_t max = 0u;
    yyjson_val *bv = NULL;
    yyjson_arr_foreach(blocks, idx, max, bv) {
        if (!yyjson_is_obj(bv)) {
            continue;
        }
        yyjson_val *mr = yyjson_obj_get(bv, "media");
        if (yyjson_is_obj(mr)) {
            agy_collect_media_obj(mr, home_dir, bag);
        }
    }
}

static void agy_collect_browser_step_media(
    yyjson_val *step,
    const char *stype,
    const char *home_dir,
    AgyMediaBag *bag
) {
    if (!step || !stype || !bag) {
        return;
    }
    if (strcmp(stype, "CORTEX_STEP_TYPE_BROWSER_SUBAGENT") == 0) {
        yyjson_val *bs = yyjson_obj_get(step, "browserSubagent");
        agy_collect_media_arr(yyjson_obj_get(bs, "media"), home_dir, bag);
    } else if (strcmp(stype, "CORTEX_STEP_TYPE_CAPTURE_BROWSER_SCREENSHOT") == 0) {
        yyjson_val *cs = yyjson_obj_get(step, "captureBrowserScreenshot");
        agy_collect_media_obj(yyjson_obj_get(cs, "mediaScreenshot"), home_dir, bag);
        agy_collect_image_data_obj(yyjson_obj_get(cs, "screenshot"), home_dir, bag);
    } else if (strcmp(stype, "CORTEX_STEP_TYPE_OPEN_BROWSER_URL") == 0) {
        yyjson_val *ob = yyjson_obj_get(step, "openBrowserUrl");
        agy_collect_media_obj(yyjson_obj_get(ob, "mediaScreenshot"), home_dir, bag);
        agy_collect_image_data_obj(yyjson_obj_get(ob, "screenshot"), home_dir, bag);
    } else if (strcmp(stype, "CORTEX_STEP_TYPE_CLICK_BROWSER_PIXEL") == 0) {
        yyjson_val *cb = yyjson_obj_get(step, "clickBrowserPixel");
        agy_collect_media_obj(yyjson_obj_get(cb, "screenshotWithClickFeedback"), home_dir, bag);
    } else if (strcmp(stype, "CORTEX_STEP_TYPE_BROWSER_DRAG_PIXEL_TO_PIXEL") == 0) {
        yyjson_val *bd = yyjson_obj_get(step, "browserDragPixelToPixel");
        agy_collect_media_arr(yyjson_obj_get(bd, "screenshotsWithDragFeedback"), home_dir, bag);
    } else if (strcmp(stype, "CORTEX_STEP_TYPE_EXECUTE_BROWSER_JAVASCRIPT") == 0) {
        yyjson_val *ej = yyjson_obj_get(step, "executeBrowserJavascript");
        agy_collect_media_obj(yyjson_obj_get(ej, "mediaScreenshotEnd"), home_dir, bag);
        agy_collect_image_data_obj(yyjson_obj_get(ej, "screenshotEnd"), home_dir, bag);
    }
}

/* --- Step-to-Turn converter (CORTEX_STEP_TYPE_* -> unified fastcontrol wire schema) --- */

static AgyTurn *agy_turns_push(AgyTurn **turns, size_t *count, size_t *cap, const char *key, int64_t started_at) {
    if (*count == *cap) {
        size_t ncap = *cap > 0u ? *cap * 2u : 16u;
        AgyTurn *grown = (AgyTurn *)realloc(*turns, ncap * sizeof(AgyTurn));
        if (!grown) {
            return NULL;
        }
        *turns = grown;
        *cap = ncap;
    }
    AgyTurn *t = &(*turns)[(*count)++];
    memset(t, 0, sizeof(*t));
    t->key = agy_strdup(key);
    t->turn_id = agy_strdup(key);
    t->started_at = started_at;
    return t;
}

static bool agy_turn_add_item(AgyTurn *t, AgyItem *it) {
    if (!t || !it) {
        return false;
    }
    if (t->item_count == t->item_cap) {
        size_t ncap = t->item_cap > 0u ? t->item_cap * 2u : 8u;
        AgyItem *grown = (AgyItem *)realloc(t->items, ncap * sizeof(AgyItem));
        if (!grown) {
            agy_item_free(it);
            return false;
        }
        t->items = grown;
        t->item_cap = ncap;
    }
    t->items[t->item_count++] = *it;
    memset(it, 0, sizeof(*it));
    return true;
}

static const char *agy_map_step_status(const char *s) {
    if (!s || s[0] == '\0') {
        return "";
    }
    if (strcmp(s, "CORTEX_STEP_STATUS_RUNNING") == 0 ||
        strcmp(s, "CORTEX_STEP_STATUS_GENERATING") == 0 ||
        strcmp(s, "CORTEX_STEP_STATUS_WAITING") == 0 ||
        strcmp(s, "CORTEX_STEP_STATUS_PENDING") == 0) {
        return "inProgress";
    }
    if (strcmp(s, "CORTEX_STEP_STATUS_ERROR") == 0 ||
        strcmp(s, "CORTEX_STEP_STATUS_FAILED") == 0) {
        return "failed";
    }
    if (strcmp(s, "CORTEX_STEP_STATUS_CANCELED") == 0 ||
        strcmp(s, "CORTEX_STEP_STATUS_CANCELLED") == 0) {
        return "interrupted";
    }
    if (strcmp(s, "CORTEX_STEP_STATUS_DONE") == 0 ||
        strcmp(s, "CORTEX_STEP_STATUS_CLEARED") == 0) {
        return "completed";
    }
    return "";
}

static void agy_request_add_option(AgyRequest *req, const char *opt_id, const char *name, const char *kind) {
    if (!req || !opt_id || opt_id[0] == '\0') {
        return;
    }
    AgyRequestOption *grown = (AgyRequestOption *)realloc(
        req->options, (req->option_count + 1u) * sizeof(AgyRequestOption)
    );
    if (!grown) {
        return;
    }
    req->options = grown;
    AgyRequestOption *o = &req->options[req->option_count++];
    memset(o, 0, sizeof(*o));
    o->id = agy_strdup(opt_id);
    o->name = agy_strdup((name && name[0] != '\0') ? name : opt_id);
    o->kind = agy_strdup(kind ? kind : "");
}

static void agy_request_add_default_options(AgyRequest *req, const char *method) {
    if (!req) {
        return;
    }
    if (method && strcmp(method, "runCommand") == 0) {
        agy_request_add_option(req, "allow_once", "Run Command", "allow_once");
        agy_request_add_option(req, "allow_always", "Always Allow", "allow_always");
        agy_request_add_option(req, "reject_once", "Decline", "reject_once");
    } else if (method && strcmp(method, "filePermission") == 0) {
        agy_request_add_option(req, "allow_once", "Allow File Access", "allow_once");
        agy_request_add_option(req, "allow_always", "Always Allow", "allow_always");
        agy_request_add_option(req, "reject_once", "Decline", "reject_once");
    } else {
        agy_request_add_option(req, "allow_once", "Approve", "allow_once");
        agy_request_add_option(req, "allow_always", "Always Allow", "allow_always");
        agy_request_add_option(req, "reject_once", "Decline", "reject_once");
    }
}

static void agy_meta_add_request(
    AgyMeta *meta,
    int step_index,
    const char *method,
    const char *kind,
    const char *title,
    const char *body,
    yyjson_val *questions_arr,
    yyjson_val *options_arr
) {
    AgyRequest *grown = (AgyRequest *)realloc(meta->requests, (meta->request_count + 1u) * sizeof(AgyRequest));
    if (!grown) {
        return;
    }
    meta->requests = grown;
    AgyRequest *req = &meta->requests[meta->request_count++];
    memset(req, 0, sizeof(*req));

    char id_buf[32];
    (void)snprintf(id_buf, sizeof(id_buf), "%d", step_index);
    req->id = agy_strdup(id_buf);
    req->method = agy_strdup(method ? method : "permission");
    req->kind = agy_strdup(kind ? kind : "other");
    req->title = agy_clip_plain(title ? title : "Approval Required", 200u);
    if (body && body[0] != '\0') {
        req->body = agy_clip_head(body, 600u);
    }
    req->step_index = step_index;

    if (!kind || strcmp(kind, "question") != 0) {
        if (yyjson_is_arr(options_arr)) {
            size_t oi = 0u;
            size_t omax = 0u;
            yyjson_val *ov = NULL;
            yyjson_arr_foreach(options_arr, oi, omax, ov) {
                if (!yyjson_is_obj(ov)) {
                    continue;
                }
                const char *oid = agy_jstr(ov, "optionId");
                if (oid[0] == '\0') oid = agy_jstr(ov, "id");
                const char *oname = agy_jstr(ov, "name");
                if (oname[0] == '\0') oname = agy_jstr(ov, "label");
                const char *okind = agy_jstr(ov, "kind");
                if (oid[0] != '\0') {
                    agy_request_add_option(req, oid, oname, okind);
                }
            }
        }
        if (req->option_count == 0u) {
            agy_request_add_default_options(req, method);
        }
    }

    if (yyjson_is_arr(questions_arr)) {
        size_t qn = yyjson_arr_size(questions_arr);
        if (qn > 0u) {
            req->questions = (AgyQuestion *)calloc(qn, sizeof(AgyQuestion));
            if (req->questions) {
                size_t qi = 0u;
                size_t qmax = 0u;
                yyjson_val *qv = NULL;
                yyjson_arr_foreach(questions_arr, qi, qmax, qv) {
                    if (!yyjson_is_obj(qv)) {
                        continue;
                    }
                    AgyQuestion *q = &req->questions[req->question_count++];
                    const char *qid = agy_jstr(qv, "id");
                    char fallback_id[32];
                    if (qid[0] == '\0') {
                        (void)snprintf(fallback_id, sizeof(fallback_id), "q%zu", qi);
                        qid = fallback_id;
                    }
                    q->id = agy_strdup(qid);
                    q->header = agy_strdup(agy_jstr(qv, "header"));
                    const char *qtxt = agy_jstr(qv, "question");
                    if (qtxt[0] == '\0') {
                        qtxt = agy_jstr(qv, "text");
                    }
                    q->question = agy_strdup(qtxt);
                    q->other = true;

                    yyjson_val *opts = yyjson_obj_get(qv, "options");
                    if (yyjson_is_arr(opts)) {
                        size_t on = yyjson_arr_size(opts);
                        if (on > 0u) {
                            q->options = (char **)calloc(on, sizeof(char *));
                            q->descriptions = (char **)calloc(on, sizeof(char *));
                            if (q->options && q->descriptions) {
                                size_t oi = 0u;
                                size_t omax = 0u;
                                yyjson_val *ov = NULL;
                                yyjson_arr_foreach(opts, oi, omax, ov) {
                                    if (yyjson_is_str(ov)) {
                                        q->options[q->option_count++] = agy_strdup(yyjson_get_str(ov));
                                        q->descriptions[q->desc_count++] = agy_strdup("");
                                    } else if (yyjson_is_obj(ov)) {
                                        const char *lbl = agy_jstr(ov, "label");
                                        if (lbl[0] == '\0') {
                                            lbl = agy_jstr(ov, "text");
                                        }
                                        q->options[q->option_count++] = agy_strdup(lbl);
                                        q->descriptions[q->desc_count++] = agy_strdup(agy_jstr(ov, "description"));
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

static void agy_extract_waiting_request(
    yyjson_val *step,
    int step_index,
    const char *step_type,
    AgyMeta *meta,
    int *out_req_step,
    char *out_req_method,
    size_t method_cap,
    char *out_req_cmd,
    size_t cmd_cap
) {
    const char *status = agy_jstr(step, "status");
    yyjson_val *ri = yyjson_obj_get(step, "requestedInteraction");
    bool is_waiting = (strcmp(status, "CORTEX_STEP_STATUS_WAITING") == 0) || yyjson_is_obj(ri);
    if (!is_waiting) {
        return;
    }

    const char *method = "permission";
    const char *kind = "other";
    char title[256] = "Approval Required";
    char body[512] = "";
    yyjson_val *questions = NULL;

    if (strcmp(step_type, "CORTEX_STEP_TYPE_RUN_COMMAND") == 0 ||
        (yyjson_is_obj(ri) && yyjson_obj_get(ri, "runCommand") != NULL)) {
        method = "runCommand";
        kind = "command";
        yyjson_val *rc = yyjson_obj_get(step, "runCommand");
        const char *cmd = agy_jstr(rc, "proposedCommandLine");
        if (cmd[0] == '\0') {
            cmd = agy_jstr(rc, "commandLine");
        }
        (void)snprintf(title, sizeof(title), "Run Command");
        (void)snprintf(body, sizeof(body), "%s", cmd);
        if (out_req_cmd && cmd_cap > 0u) {
            (void)snprintf(out_req_cmd, cmd_cap, "%s", cmd);
        }
    } else if (yyjson_is_obj(ri) && yyjson_obj_get(ri, "askQuestion") != NULL) {
        method = "askQuestion";
        kind = "question";
        yyjson_val *aq = yyjson_obj_get(ri, "askQuestion");
        questions = yyjson_obj_get(aq, "questions");
        (void)snprintf(title, sizeof(title), "Question");
    } else if (yyjson_is_obj(ri) && yyjson_obj_get(ri, "elicitation") != NULL) {
        method = "elicitation";
        kind = "question";
        yyjson_val *el = yyjson_obj_get(ri, "elicitation");
        const char *msg = agy_jstr(el, "message");
        (void)snprintf(title, sizeof(title), "%s", msg[0] ? msg : "Input Requested");
    } else if (yyjson_is_obj(ri) && yyjson_obj_get(ri, "filePermission") != NULL) {
        method = "filePermission";
        kind = "file";
        yyjson_val *fp = yyjson_obj_get(ri, "filePermission");
        char path[PATH_MAX];
        agy_uri_to_path(agy_jstr(fp, "absolutePathUri"), path, sizeof(path));
        (void)snprintf(title, sizeof(title), "File Access");
        (void)snprintf(body, sizeof(body), "%s", path);
    } else if (yyjson_is_obj(ri) && yyjson_obj_get(ri, "permission") != NULL) {
        method = "permission";
        kind = "other";
        yyjson_val *pm = yyjson_obj_get(ri, "permission");
        const char *msg = agy_jstr(pm, "message");
        (void)snprintf(title, sizeof(title), "%s", msg[0] ? msg : "Permission Required");
    } else {
        char hbuf[96];
        agy_humanize_step_type(step_type, hbuf, sizeof(hbuf));
        (void)snprintf(title, sizeof(title), "Waiting: %s", hbuf);
    }

    yyjson_val *opts_arr = yyjson_is_obj(ri) ? yyjson_obj_get(ri, "options") : NULL;
    if (!yyjson_is_arr(opts_arr) && yyjson_is_obj(ri)) {
        yyjson_val *pm_sub = yyjson_obj_get(ri, "permission");
        if (yyjson_is_obj(pm_sub)) {
            opts_arr = yyjson_obj_get(pm_sub, "options");
        }
    }

    agy_meta_add_request(meta, step_index, method, kind, title, body, questions, opts_arr);
    if (out_req_step) {
        *out_req_step = step_index;
    }
    if (out_req_method && method_cap > 0u) {
        (void)snprintf(out_req_method, method_cap, "%s", method);
    }
}

static void agy_build_diff_text(yyjson_val *diff_obj, StrBuf *out) {
    if (!yyjson_is_obj(diff_obj)) {
        return;
    }
    yyjson_val *ud = yyjson_obj_get(diff_obj, "unifiedDiff");
    if (yyjson_is_str(ud)) {
        (void)strbuf_append_str(out, yyjson_get_str(ud));
        return;
    }
    if (yyjson_is_obj(ud)) {
        yyjson_val *lines = yyjson_obj_get(ud, "lines");
        if (yyjson_is_arr(lines)) {
            size_t idx = 0u;
            size_t max = 0u;
            yyjson_val *lv = NULL;
            yyjson_arr_foreach(lines, idx, max, lv) {
                if (out->len > AGY_MAX_DIFF_BYTES + 256u) {
                    break;
                }
                if (yyjson_is_str(lv)) {
                    (void)strbuf_append_str(out, yyjson_get_str(lv));
                    (void)strbuf_append(out, "\n", 1u);
                } else if (yyjson_is_obj(lv)) {
                    const char *lt = agy_jstr(lv, "type");
                    const char *txt = agy_jstr(lv, "text");
                    if (strstr(lt, "INSERT") != NULL || strstr(lt, "ADD") != NULL) {
                        (void)strbuf_append(out, "+", 1u);
                    } else if (strstr(lt, "DELETE") != NULL || strstr(lt, "REMOVE") != NULL) {
                        (void)strbuf_append(out, "-", 1u);
                    } else {
                        (void)strbuf_append(out, " ", 1u);
                    }
                    (void)strbuf_append_str(out, txt);
                    (void)strbuf_append(out, "\n", 1u);
                }
            }
        }
    }
}

static bool agy_extract_live_tool_info(
    yyjson_val *step,
    const char *stype,
    char *out_title,
    size_t title_cap,
    char *out_body,
    size_t body_cap,
    bool *out_is_cmd
) {
    if (!step || !out_title || title_cap == 0u) {
        return false;
    }
    out_title[0] = '\0';
    if (out_body && body_cap > 0u) {
        out_body[0] = '\0';
    }
    if (out_is_cmd) {
        *out_is_cmd = false;
    }

    yyjson_val *smeta = yyjson_obj_get(step, "metadata");
    yyjson_val *tc = yyjson_obj_get(smeta, "toolCall");
    const char *tool_name = agy_jstr(tc, "name");
    const char *args_json_str = agy_jstr(tc, "argumentsJson");

    yyjson_doc *args_doc = NULL;
    yyjson_val *args_obj = NULL;
    if (stype && strcmp(stype, "CORTEX_STEP_TYPE_GENERIC") == 0) {
        yyjson_val *gen = yyjson_obj_get(step, "generic");
        yyjson_val *ga = yyjson_obj_get(gen, "args");
        if (yyjson_is_obj(ga)) {
            args_obj = ga;
        }
    }
    if (!args_obj && args_json_str[0] != '\0') {
        args_doc = yyjson_read(args_json_str, strlen(args_json_str), 0);
        if (args_doc) {
            yyjson_val *r = yyjson_doc_get_root(args_doc);
            if (yyjson_is_obj(r)) {
                args_obj = r;
            }
        }
    }

    const char *summary = agy_jstr(args_obj, "toolSummary");
    const char *cmd_line = agy_jstr(args_obj, "CommandLine");
    const char *path_arg = agy_jstr(args_obj, "Path");
    const char *query_arg = agy_jstr(args_obj, "query");
    const char *desc_arg = agy_jstr(args_obj, "Description");
    const char *role_arg = agy_jstr(args_obj, "Role");
    const char *mcp_tool = agy_jstr(args_obj, "ToolName");

    bool is_cmd = (strcmp(tool_name, "run_command") == 0 || cmd_line[0] != '\0');
    if (out_is_cmd) {
        *out_is_cmd = is_cmd;
    }

    if (summary[0] != '\0') {
        (void)snprintf(out_title, title_cap, "%s", summary);
    } else if (cmd_line[0] != '\0') {
        (void)snprintf(out_title, title_cap, "%s", cmd_line);
    } else if (path_arg[0] != '\0') {
        const char *base = strrchr(path_arg, '/');
        base = base ? base + 1 : path_arg;
        const char *verb = "Inspect";
        if (strcmp(tool_name, "read_file") == 0) {
            verb = "Read";
        } else if (strcmp(tool_name, "edit_file") == 0) {
            verb = "Edit";
        } else if (strcmp(tool_name, "write_file") == 0) {
            verb = "Write";
        }
        (void)snprintf(out_title, title_cap, "%s %s", verb, base[0] ? base : path_arg);
    } else if (query_arg[0] != '\0') {
        (void)snprintf(out_title, title_cap, "Search %s", query_arg);
    } else if (mcp_tool[0] != '\0') {
        (void)snprintf(out_title, title_cap, "MCP %s", mcp_tool);
    } else if (role_arg[0] != '\0') {
        (void)snprintf(out_title, title_cap, "Subagent %s", role_arg);
    } else if (desc_arg[0] != '\0') {
        (void)snprintf(out_title, title_cap, "%s", desc_arg);
    } else if (tool_name[0] != '\0') {
        (void)snprintf(out_title, title_cap, "%s", tool_name);
    }

    if (out_body && body_cap > 0u) {
        if (cmd_line[0] != '\0') {
            (void)snprintf(out_body, body_cap, "%s", cmd_line);
        } else if (path_arg[0] != '\0') {
            (void)snprintf(out_body, body_cap, "%s", path_arg);
        }
    }

    if (args_doc) {
        yyjson_doc_free(args_doc);
    }
    return out_title[0] != '\0';
}

static void agy_extract_user_input_text(yyjson_val *ui, StrBuf *utxt) {
    yyjson_val *u_items = yyjson_obj_get(ui, "items");
    if (yyjson_is_arr(u_items)) {
        size_t ui_i = 0u;
        size_t ui_max = 0u;
        yyjson_val *uv = NULL;
        yyjson_arr_foreach(u_items, ui_i, ui_max, uv) {
            const char *t = agy_jstr(uv, "text");
            if (t[0] != '\0') {
                if (utxt->len > 0u) {
                    (void)strbuf_append(utxt, "\n", 1u);
                }
                (void)strbuf_append_str(utxt, t);
            }
        }
    }
    if (utxt->len == 0u) {
        const char *ur = agy_jstr(ui, "userResponse");
        if (ur[0] != '\0') {
            (void)strbuf_append_str(utxt, ur);
        }
    }
}

static bool agy_text_matches_pending(const char *step_text, const AgyPendingSend *ps) {
    if (!ps) {
        return false;
    }
    const char *pt = ps->text ? ps->text : "";
    const char *st = step_text ? step_text : "";
    while (*pt == ' ' || *pt == '\n' || *pt == '\r' || *pt == '\t') pt++;
    while (*st == ' ' || *st == '\n' || *st == '\r' || *st == '\t') st++;
    if (pt[0] == '\0') {
        return ps->image_count > 0u;
    }
    size_t plen = strlen(pt);
    return (strncmp(st, pt, plen) == 0 || strstr(st, pt) != NULL);
}

static bool agy_is_internal_agent_wakeup_msg(const char *s) {
    if (!s) return false;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    if (*s == '\0') return false;
    if (strncasecmp(s, "The following is a <SYSTEM_MESSAGE>", 35u) == 0 ||
        strncasecmp(s, "<SYSTEM_MESSAGE>", 16u) == 0) {
        return true;
    }
    if (strncmp(s, "[Message]", 9u) == 0 && (s[9] == ' ' || s[9] == '\t')) {
        const char *p = s + 10;
        if (strncmp(p, "timestamp=", 10u) == 0 ||
            strstr(p, "sender=") != NULL ||
            strstr(p, "priority=MESSAGE_PRIORITY_") != NULL) {
            return true;
        }
    }
    return false;
}

static void agy_convert_steps_to_view(
    const AgyWatch *w,
    const char *title_hint,
    const char *cwd_hint,
    const char *pref_model,
    AgyMeta *out_meta,
    AgyTurn **out_turns,
    size_t *out_turn_count,
    char *out_last_msg,
    size_t last_msg_cap,
    char *out_last_err,
    size_t last_err_cap,
    int *out_req_step,
    char *out_req_method,
    size_t req_method_cap,
    char *out_req_cmd,
    size_t req_cmd_cap,
    AgyModelHint *out_model_hint
) {
    memset(out_meta, 0, sizeof(*out_meta));
    *out_turns = NULL;
    *out_turn_count = 0u;
    if (out_model_hint) {
        memset(out_model_hint, 0, sizeof(*out_model_hint));
        out_model_hint->exec_step = -1;
        out_model_hint->plan_step = -1;
    }
    if (out_last_msg && last_msg_cap > 0u) {
        out_last_msg[0] = '\0';
    }
    if (out_last_err && last_err_cap > 0u) {
        out_last_err[0] = '\0';
    }
    if (out_req_step) {
        *out_req_step = -1;
    }
    if (out_req_method && req_method_cap > 0u) {
        out_req_method[0] = '\0';
    }
    if (out_req_cmd && req_cmd_cap > 0u) {
        out_req_cmd[0] = '\0';
    }

    (void)snprintf(out_meta->title, sizeof(out_meta->title), "%s",
                   (title_hint && title_hint[0]) ? title_hint : "Antigravity Conversation");
    (void)snprintf(out_meta->cwd, sizeof(out_meta->cwd), "%s", cwd_hint ? cwd_hint : "");
    if (pref_model && pref_model[0] != '\0') {
        (void)snprintf(out_meta->model, sizeof(out_meta->model), "%s", pref_model);
    } else if (w->stream_model[0] != '\0') {
        (void)snprintf(out_meta->model, sizeof(out_meta->model), "%s", w->stream_model);
    }
    out_meta->ctx_used = w->ctx_used;
    out_meta->ctx_max = w->ctx_max;
    out_meta->has_older = (w->window_start > 0);
    out_meta->running = w->running;
    out_meta->connecting = false;
    const char *home_dir = (w && w->ag) ? w->ag->home_dir : "";

    AgyTurn *turns = NULL;
    size_t turn_count = 0u;
    size_t turn_cap = 0u;
    AgyTurn *cur = NULL;
    int64_t cur_last_ts = 0;
    bool ps_matched[16];
    memset(ps_matched, 0, sizeof(ps_matched));
    size_t ps_n = w->pending_send_count < 16u ? w->pending_send_count : 16u;

    for (size_t i = 0u; i < w->step_count; i++) {
        const AgyStoredStep *ss = &w->steps[i];
        if (!ss->raw_json || ss->raw_len == 0u) {
            continue;
        }
        yyjson_doc *doc = yyjson_read(ss->raw_json, ss->raw_len, 0);
        if (!doc) {
            continue;
        }
        yyjson_val *step = yyjson_doc_get_root(doc);
        if (!yyjson_is_obj(step)) {
            yyjson_doc_free(doc);
            continue;
        }

        const char *stype = agy_jstr(step, "type");
        const char *sstat = agy_jstr(step, "status");
        const char *mapped_stat = agy_map_step_status(sstat);
        yyjson_val *smeta = yyjson_obj_get(step, "metadata");
        int64_t created_ms = agy_parse_rfc3339_ms(agy_jstr(smeta, "createdAt"));
        int64_t completed_ms = agy_parse_rfc3339_ms(agy_jstr(smeta, "completedAt"));
        if (completed_ms == 0) {
            completed_ms = created_ms;
        }

        /* Track latest non-empty model in the step window */
        if (yyjson_is_obj(smeta)) {
            yyjson_val *mu = yyjson_obj_get(smeta, "modelUsage");
            const char *mname = agy_jstr(mu, "model");
            if (mname[0] == '\0') {
                mname = agy_jstr(smeta, "generatorModel");
            }
            if (mname[0] != '\0') {
                if (!pref_model || pref_model[0] == '\0') {
                    (void)snprintf(out_meta->model, sizeof(out_meta->model), "%s", mname);
                }
                if (out_model_hint) {
                    (void)snprintf(out_model_hint->exec_model, sizeof(out_model_hint->exec_model), "%s", mname);
                    out_model_hint->exec_step = ss->index;
                }
            }
        }

        agy_extract_waiting_request(
            step, ss->index, stype, out_meta,
            out_req_step, out_req_method, req_method_cap,
            out_req_cmd, req_cmd_cap
        );

        char key_buf[32];
        (void)snprintf(key_buf, sizeof(key_buf), "step-%d", ss->index);

        if (strcmp(stype, "CORTEX_STEP_TYPE_USER_INPUT") == 0) {
            yyjson_val *ui_step = yyjson_obj_get(step, "userInput");
            if (out_model_hint && yyjson_is_obj(ui_step)) {
                yyjson_val *uc = yyjson_obj_get(ui_step, "userConfig");
                yyjson_val *upc = yyjson_obj_get(uc, "plannerConfig");
                const char *pm = agy_jstr(upc, "planModel");
                if (pm[0] == '\0') {
                    pm = agy_jstr(yyjson_obj_get(upc, "requestedModel"), "model");
                }
                if (pm[0] != '\0') {
                    (void)snprintf(out_model_hint->plan_model, sizeof(out_model_hint->plan_model), "%s", pm);
                    out_model_hint->plan_step = ss->index;
                    out_model_hint->plan_is_explicit = true;
                } else {
                    yyjson_val *luc = yyjson_obj_get(ui_step, "lastUserConfig");
                    yyjson_val *lpc = yyjson_obj_get(luc, "plannerConfig");
                    const char *lpm = agy_jstr(lpc, "planModel");
                    if (lpm[0] == '\0') {
                        lpm = agy_jstr(yyjson_obj_get(lpc, "requestedModel"), "model");
                    }
                    if (lpm[0] != '\0') {
                        (void)snprintf(out_model_hint->plan_model, sizeof(out_model_hint->plan_model), "%s", lpm);
                        out_model_hint->plan_step = ss->index;
                        out_model_hint->plan_is_explicit = false;
                    }
                }
            }
            if (cur && cur->started_at > 0 && cur_last_ts >= cur->started_at) {
                cur->duration_ms = cur_last_ts - cur->started_at;
            }
            cur = agy_turns_push(&turns, &turn_count, &turn_cap, key_buf, created_ms);
            cur_last_ts = completed_ms;
            if (cur) {
                if (created_ms > 0) {
                    out_meta->turn_at = created_ms;
                }
                yyjson_val *ui = yyjson_obj_get(step, "userInput");
                StrBuf utxt;
                strbuf_init(&utxt);
                agy_extract_user_input_text(ui, &utxt);
                for (size_t pi = 0u; pi < ps_n; pi++) {
                    if (!ps_matched[pi] && ss->index >= w->pending_sends[pi].min_step_index &&
                        agy_text_matches_pending(utxt.data ? utxt.data : "", &w->pending_sends[pi])) {
                        ps_matched[pi] = true;
                        break;
                    }
                }
                AgyMediaBag bag;
                memset(&bag, 0, sizeof(bag));
                agy_collect_media_arr(yyjson_obj_get(ui, "media"), home_dir, &bag);
                agy_collect_image_data_arr(yyjson_obj_get(ui, "images"), home_dir, &bag);

                AgyItem it;
                memset(&it, 0, sizeof(it));
                char iid[48];
                (void)snprintf(iid, sizeof(iid), "s%d:user", ss->index);
                it.id = agy_strdup(iid);
                it.k = agy_strdup("user");
                it.text = agy_strdup(utxt.data ? utxt.data : "");
                strbuf_free(&utxt);
                agy_media_bag_move_to_item(&bag, &it);
                (void)agy_turn_add_item(cur, &it);
            }
            yyjson_doc_free(doc);
            continue;
        }

        if (!cur) {
            cur = agy_turns_push(&turns, &turn_count, &turn_cap, key_buf, created_ms);
            cur_last_ts = completed_ms;
            if (created_ms > 0) {
                out_meta->turn_at = created_ms;
            }
        } else if (completed_ms > cur_last_ts) {
            cur_last_ts = completed_ms;
        }

        if (!cur) {
            yyjson_doc_free(doc);
            continue;
        }

        if (strcmp(stype, "CORTEX_STEP_TYPE_PLANNER_RESPONSE") == 0) {
            yyjson_val *pr = yyjson_obj_get(step, "plannerResponse");
            const char *thinking = agy_jstr(pr, "thinking");
            const char *resp = agy_jstr(pr, "modifiedResponse");
            if (resp[0] == '\0') {
                resp = agy_jstr(pr, "response");
            }
            if (thinking[0] != '\0') {
                AgyItem it;
                memset(&it, 0, sizeof(it));
                char iid[48];
                (void)snprintf(iid, sizeof(iid), "s%d:think", ss->index);
                it.id = agy_strdup(iid);
                it.k = agy_strdup("reasoning");
                it.text = agy_clip_head(thinking, 4000u);
                it.status = agy_strdup(mapped_stat);
                (void)agy_turn_add_item(cur, &it);
            }
            AgyMediaBag bag;
            memset(&bag, 0, sizeof(bag));
            agy_collect_media_arr(yyjson_obj_get(pr, "media"), home_dir, &bag);
            if (resp[0] != '\0' || bag.image_count > 0u || bag.audio_count > 0u) {
                AgyItem it;
                memset(&it, 0, sizeof(it));
                char iid[48];
                (void)snprintf(iid, sizeof(iid), "s%d:resp", ss->index);
                it.id = agy_strdup(iid);
                it.k = agy_strdup("assistant");
                size_t slen = 0u;
                it.text = resp[0] != '\0' ? utf8_sanitize(resp, strlen(resp), &slen) : agy_strdup("");
                it.status = agy_strdup(mapped_stat);
                agy_media_bag_move_to_item(&bag, &it);
                if (resp[0] != '\0' && out_last_msg && last_msg_cap > 0u) {
                    char *clipped = agy_clip_plain(resp, last_msg_cap - 1u);
                    if (clipped) {
                        (void)snprintf(out_last_msg, last_msg_cap, "%s", clipped);
                        free(clipped);
                    }
                }
                (void)agy_turn_add_item(cur, &it);
            } else {
                agy_media_bag_free(&bag);
            }
        } else if (strcmp(stype, "CORTEX_STEP_TYPE_RUN_COMMAND") == 0) {
            yyjson_val *rc = yyjson_obj_get(step, "runCommand");
            const char *cmd = agy_jstr(rc, "commandLine");
            if (cmd[0] == '\0') {
                cmd = agy_jstr(rc, "proposedCommandLine");
            }
            yyjson_val *co = yyjson_obj_get(rc, "combinedOutput");
            const char *out_txt = agy_jstr(co, "full");
            if (out_txt[0] == '\0') {
                out_txt = agy_jstr(co, "output");
            }
            char live_title[256];
            bool live_is_cmd = true;
            bool has_summary = agy_extract_live_tool_info(
                step, stype, live_title, sizeof(live_title), NULL, 0u, &live_is_cmd
            );
            (void)live_is_cmd;
            AgyItem it;
            memset(&it, 0, sizeof(it));
            char iid[48];
            (void)snprintf(iid, sizeof(iid), "s%d:cmd", ss->index);
            it.id = agy_strdup(iid);
            it.k = agy_strdup("cmd");
            it.title = agy_clip_head(has_summary ? live_title : cmd, AGY_MAX_CMD_TITLE);
            if (out_txt[0] != '\0') {
                it.body = agy_clip_tail(out_txt, AGY_MAX_CMD_OUTPUT);
            } else if (has_summary && cmd[0] != '\0') {
                it.body = agy_clip_head(cmd, AGY_MAX_TOOL_BODY);
            }
            it.status = agy_strdup(mapped_stat);
            yyjson_val *ec = yyjson_obj_get(rc, "exitCode");
            if (yyjson_is_int(ec)) {
                it.has_exit = true;
                it.exit_code = (int)yyjson_get_sint(ec);
            }
            (void)agy_turn_add_item(cur, &it);
        } else if (strcmp(stype, "CORTEX_STEP_TYPE_CODE_ACTION") == 0) {
            yyjson_val *ca = yyjson_obj_get(step, "codeAction");
            yyjson_val *ar = yyjson_obj_get(ca, "actionResult");
            yyjson_val *ed = yyjson_obj_get(ar, "edit");
            yyjson_val *sp = yyjson_obj_get(ca, "actionSpec");
            yyjson_val *cmd = yyjson_obj_get(sp, "command");

            const char *uri = agy_jstr(ed, "absoluteUri");
            if (uri[0] == '\0') {
                uri = agy_jstr(cmd, "file");
            }
            char fpath[PATH_MAX];
            agy_uri_to_path(uri, fpath, sizeof(fpath));

            StrBuf diff_buf;
            strbuf_init(&diff_buf);
            agy_build_diff_text(yyjson_obj_get(ed, "diff"), &diff_buf);

            AgyItem it;
            memset(&it, 0, sizeof(it));
            char iid[48];
            (void)snprintf(iid, sizeof(iid), "s%d:file", ss->index);
            it.id = agy_strdup(iid);
            it.k = agy_strdup("file");
            char title_buf[PATH_MAX + 8];
            (void)snprintf(title_buf, sizeof(title_buf), "M %s", fpath[0] ? fpath : "file");
            it.title = agy_strdup(title_buf);
            if (diff_buf.len > 0u) {
                it.body = agy_clip_head(diff_buf.data, AGY_MAX_DIFF_BYTES);
            }
            strbuf_free(&diff_buf);
            it.status = agy_strdup(mapped_stat);
            cur->has_diff = true;
            (void)agy_turn_add_item(cur, &it);
        } else if (strcmp(stype, "CORTEX_STEP_TYPE_VIEW_FILE") == 0) {
            yyjson_val *vf = yyjson_obj_get(step, "viewFile");
            char fpath[PATH_MAX];
            agy_uri_to_path(agy_jstr(vf, "absolutePathUri"), fpath, sizeof(fpath));
            const char *base = strrchr(fpath, '/');
            base = base ? base + 1 : fpath;
            int64_t sl = agy_jint(vf, "startLine", 0);
            int64_t el = agy_jint(vf, "endLine", 0);
            char tbuf[320];
            if (sl > 0 && el >= sl) {
                (void)snprintf(tbuf, sizeof(tbuf), "View %s:%lld-%lld",
                               base[0] ? base : "file", (long long)sl, (long long)el);
            } else {
                (void)snprintf(tbuf, sizeof(tbuf), "View %s", base[0] ? base : "file");
            }
            AgyMediaBag bag;
            memset(&bag, 0, sizeof(bag));
            agy_collect_media_obj(yyjson_obj_get(vf, "mediaData"), home_dir, &bag);
            agy_collect_image_data_obj(yyjson_obj_get(vf, "binaryData"), home_dir, &bag);
            AgyItem it;
            memset(&it, 0, sizeof(it));
            char iid[48];
            (void)snprintf(iid, sizeof(iid), "s%d:view", ss->index);
            it.id = agy_strdup(iid);
            it.k = agy_strdup("tool");
            it.title = agy_strdup(tbuf);
            if (fpath[0] != '\0') {
                it.body = agy_clip_head(fpath, AGY_MAX_TOOL_BODY);
            }
            it.status = agy_strdup(mapped_stat);
            agy_media_bag_move_to_item(&bag, &it);
            (void)agy_turn_add_item(cur, &it);
        } else if (strcmp(stype, "CORTEX_STEP_TYPE_GENERATE_IMAGE") == 0) {
            yyjson_val *gi = yyjson_obj_get(step, "generateImage");
            AgyMediaBag bag;
            memset(&bag, 0, sizeof(bag));
            agy_collect_media_obj(yyjson_obj_get(gi, "generatedMedia"), home_dir, &bag);
            agy_collect_image_data_obj(yyjson_obj_get(gi, "generatedImage"), home_dir, &bag);
            yyjson_val *ipaths = yyjson_obj_get(gi, "imagePaths");
            if (yyjson_is_arr(ipaths)) {
                size_t pi = 0u;
                size_t pmax = 0u;
                yyjson_val *pv = NULL;
                yyjson_arr_foreach(ipaths, pi, pmax, pv) {
                    if (!yyjson_is_str(pv)) {
                        continue;
                    }
                    const char *ps = yyjson_get_str(pv);
                    if (agy_is_http_url(ps)) {
                        agy_media_bag_add(&bag, ps, false);
                    } else {
                        char ipath[PATH_MAX];
                        agy_uri_to_path(ps, ipath, sizeof(ipath));
                        if (agy_file_is_regular_nonempty(ipath, AGY_MAX_IMAGE_CACHE_BYTES)) {
                            agy_media_bag_add(&bag, ipath, false);
                        }
                    }
                }
            }
            const char *iname = agy_jstr(gi, "imageName");
            const char *prompt = agy_jstr(gi, "prompt");
            AgyItem it;
            memset(&it, 0, sizeof(it));
            char iid[48];
            (void)snprintf(iid, sizeof(iid), "s%d:image", ss->index);
            it.id = agy_strdup(iid);
            it.k = agy_strdup("image");
            it.title = iname[0] != '\0' ? agy_clip_plain(iname, 180u) : agy_strdup("Generated Image");
            if (prompt[0] != '\0') {
                it.body = agy_clip_head(prompt, AGY_MAX_TOOL_BODY);
            }
            it.status = agy_strdup(mapped_stat);
            agy_media_bag_move_to_item(&bag, &it);
            (void)agy_turn_add_item(cur, &it);
        } else if (strcmp(stype, "CORTEX_STEP_TYPE_SEARCH_WEB") == 0) {
            yyjson_val *sw = yyjson_obj_get(step, "searchWeb");
            AgyItem it;
            memset(&it, 0, sizeof(it));
            char iid[48];
            (void)snprintf(iid, sizeof(iid), "s%d:search", ss->index);
            it.id = agy_strdup(iid);
            it.k = agy_strdup("search");
            it.title = agy_clip_plain(agy_jstr(sw, "query"), 240u);
            const char *sum = agy_jstr(sw, "summary");
            if (sum[0] != '\0') {
                it.body = agy_clip_head(sum, AGY_MAX_TOOL_BODY);
            }
            it.status = agy_strdup(mapped_stat);
            (void)agy_turn_add_item(cur, &it);
        } else if (strcmp(stype, "CORTEX_STEP_TYPE_ERROR_MESSAGE") == 0) {
            yyjson_val *em = yyjson_obj_get(step, "errorMessage");
            yyjson_val *err = yyjson_obj_get(em, "error");
            const char *msg = agy_jstr(err, "shortError");
            if (msg[0] == '\0') {
                msg = agy_jstr(err, "userErrorMessage");
            }
            if (msg[0] == '\0') {
                msg = agy_jstr(err, "fullError");
            }
            AgyItem it;
            memset(&it, 0, sizeof(it));
            char iid[48];
            (void)snprintf(iid, sizeof(iid), "s%d:err", ss->index);
            it.id = agy_strdup(iid);
            it.k = agy_strdup("error");
            it.text = agy_clip_head(msg[0] ? msg : "Error", 800u);
            if (out_last_err && last_err_cap > 0u) {
                char *clipped = agy_clip_plain(msg[0] ? msg : "Error", last_err_cap - 1u);
                if (clipped) {
                    (void)snprintf(out_last_err, last_err_cap, "%s", clipped);
                    free(clipped);
                }
            }
            if (!cur->error) {
                cur->error = agy_clip_plain(msg[0] ? msg : "Error", 240u);
            }
            (void)agy_turn_add_item(cur, &it);
        } else if (strcmp(stype, "CORTEX_STEP_TYPE_SYSTEM_MESSAGE") == 0) {
            yyjson_val *sm = yyjson_obj_get(step, "systemMessage");
            yyjson_val *ri = yyjson_obj_get(sm, "renderInfo");
            yyjson_val *am = yyjson_obj_get(sm, "agentMessage");
            bool hidden = agy_jbool(ri, "hidden", false) || agy_jbool(am, "hideFromUser", false);
            if (!hidden) {
                const char *msg = agy_jstr(sm, "message");
                const char *rt = agy_jstr(ri, "title");
                AgyMediaBag bag;
                memset(&bag, 0, sizeof(bag));
                agy_collect_media_arr(yyjson_obj_get(sm, "media"), home_dir, &bag);
                agy_collect_content_blocks(yyjson_obj_get(ri, "contentBlocks"), home_dir, &bag);
                bool suppress_wakeup = agy_is_internal_agent_wakeup_msg(msg) &&
                                       rt[0] == '\0' &&
                                       bag.image_count == 0u &&
                                       bag.audio_count == 0u;
                if (!suppress_wakeup &&
                    (msg[0] != '\0' || rt[0] != '\0' || bag.image_count > 0u || bag.audio_count > 0u)) {
                    AgyItem it;
                    memset(&it, 0, sizeof(it));
                    char iid[48];
                    (void)snprintf(iid, sizeof(iid), "s%d:sys", ss->index);
                    it.id = agy_strdup(iid);
                    it.k = agy_strdup("info");
                    if (rt[0] != '\0') {
                        it.title = agy_clip_plain(rt, 160u);
                    }
                    if (msg[0] != '\0' && !agy_is_internal_agent_wakeup_msg(msg)) {
                        it.text = agy_clip_head(msg, AGY_MAX_TOOL_BODY);
                    }
                    agy_media_bag_move_to_item(&bag, &it);
                    (void)agy_turn_add_item(cur, &it);
                } else {
                    agy_media_bag_free(&bag);
                }
            }
        } else if (strcmp(stype, "CORTEX_STEP_TYPE_NOTIFY_USER") == 0) {
            yyjson_val *nu = yyjson_obj_get(step, "notifyUser");
            const char *msg = agy_jstr(nu, "notificationContent");
            if (msg[0] == '\0') {
                msg = agy_jstr(nu, "message");
            }
            if (msg[0] != '\0') {
                AgyItem it;
                memset(&it, 0, sizeof(it));
                char iid[48];
                (void)snprintf(iid, sizeof(iid), "s%d:notify", ss->index);
                it.id = agy_strdup(iid);
                it.k = agy_strdup("assistant");
                size_t slen = 0u;
                it.text = utf8_sanitize(msg, strlen(msg), &slen);
                it.status = agy_strdup(mapped_stat);
                if (out_last_msg && last_msg_cap > 0u) {
                    char *clipped = agy_clip_plain(msg, last_msg_cap - 1u);
                    if (clipped) {
                        (void)snprintf(out_last_msg, last_msg_cap, "%s", clipped);
                        free(clipped);
                    }
                }
                (void)agy_turn_add_item(cur, &it);
            }
        } else if (strcmp(stype, "CORTEX_STEP_TYPE_CHECKPOINT") == 0) {
            /* Internal checkpoint step, omit from chat feed */
        } else {
            /* Generic / MCP / Find / Grep / ListDir / Browser / Other tool step */
            char tbuf[256];
            char bbuf[512];
            bool is_cmd_tool = false;
            tbuf[0] = '\0';
            bbuf[0] = '\0';
            AgyMediaBag bag;
            memset(&bag, 0, sizeof(bag));
            (void)agy_extract_live_tool_info(
                step, stype, tbuf, sizeof(tbuf), bbuf, sizeof(bbuf), &is_cmd_tool
            );
            if (strcmp(stype, "CORTEX_STEP_TYPE_MCP_TOOL") == 0) {
                yyjson_val *mt = yyjson_obj_get(step, "mcpTool");
                agy_collect_media_arr(yyjson_obj_get(mt, "media"), home_dir, &bag);
                agy_collect_image_data_arr(yyjson_obj_get(mt, "images"), home_dir, &bag);
                yyjson_val *mri = yyjson_obj_get(mt, "renderInfo");
                agy_collect_content_blocks(yyjson_obj_get(mri, "contentBlocks"), home_dir, &bag);
                if (tbuf[0] == '\0') {
                    const char *rt = agy_jstr(mri, "title");
                    if (rt[0] != '\0') {
                        (void)snprintf(tbuf, sizeof(tbuf), "%s", rt);
                    } else {
                        yyjson_val *mtc = yyjson_obj_get(mt, "toolCall");
                        const char *tname = agy_jstr(mtc, "name");
                        if (tname[0] != '\0') {
                            (void)snprintf(tbuf, sizeof(tbuf), "MCP %s", tname);
                        }
                    }
                }
            } else if (strcmp(stype, "CORTEX_STEP_TYPE_GENERIC") == 0) {
                yyjson_val *gen = yyjson_obj_get(step, "generic");
                yyjson_val *res = yyjson_obj_get(gen, "result");
                yyjson_val *sri = yyjson_obj_get(res, "stepRenderInfo");
                agy_collect_media_arr(yyjson_obj_get(res, "media"), home_dir, &bag);
                agy_collect_content_blocks(yyjson_obj_get(sri, "contentBlocks"), home_dir, &bag);
                if (tbuf[0] == '\0') {
                    const char *rt = agy_jstr(sri, "title");
                    if (rt[0] != '\0') {
                        (void)snprintf(tbuf, sizeof(tbuf), "%s", rt);
                    }
                }
            } else {
                agy_collect_browser_step_media(step, stype, home_dir, &bag);
            }
            if (tbuf[0] == '\0') {
                agy_humanize_step_type(stype, tbuf, sizeof(tbuf));
            }
            AgyItem it;
            memset(&it, 0, sizeof(it));
            char iid[48];
            (void)snprintf(iid, sizeof(iid), "s%d:%s", ss->index, is_cmd_tool ? "cmd" : "tool");
            it.id = agy_strdup(iid);
            it.k = agy_strdup(is_cmd_tool ? "cmd" : "tool");
            it.title = agy_clip_plain(tbuf, 180u);
            if (bbuf[0] != '\0') {
                it.body = agy_clip_head(bbuf, AGY_MAX_TOOL_BODY);
            }
            it.status = agy_strdup(mapped_stat);
            agy_media_bag_move_to_item(&bag, &it);
            (void)agy_turn_add_item(cur, &it);
        }

        yyjson_doc_free(doc);
    }

    /* Render live queued steering steps from Antigravity's queuedStepsUpdate */
    for (size_t qi = 0u; qi < w->queued_step_count; qi++) {
        const AgyStoredStep *qs = &w->queued_steps[qi];
        if (!qs->raw_json || qs->raw_len == 0u) {
            continue;
        }
        yyjson_doc *qdoc = yyjson_read(qs->raw_json, qs->raw_len, 0);
        if (!qdoc) {
            continue;
        }
        yyjson_val *qstep = yyjson_doc_get_root(qdoc);
        yyjson_val *qui = yyjson_obj_get(qstep, "userInput");
        if (yyjson_is_obj(qui)) {
            StrBuf qtxt;
            strbuf_init(&qtxt);
            agy_extract_user_input_text(qui, &qtxt);
            AgyMediaBag qbag;
            memset(&qbag, 0, sizeof(qbag));
            agy_collect_media_arr(yyjson_obj_get(qui, "media"), home_dir, &qbag);
            agy_collect_image_data_arr(yyjson_obj_get(qui, "images"), home_dir, &qbag);
            for (size_t pi = 0u; pi < ps_n; pi++) {
                if (!ps_matched[pi] &&
                    agy_text_matches_pending(qtxt.data ? qtxt.data : "", &w->pending_sends[pi])) {
                    ps_matched[pi] = true;
                    break;
                }
            }
            if ((qtxt.data && qtxt.data[0] != '\0') || qbag.image_count > 0u || qbag.audio_count > 0u) {
                if (!cur) {
                    char qkey[32];
                    (void)snprintf(qkey, sizeof(qkey), "queued-%d", qs->index);
                    cur = agy_turns_push(&turns, &turn_count, &turn_cap, qkey, unix_time_ms());
                }
                if (cur) {
                    AgyItem qit;
                    memset(&qit, 0, sizeof(qit));
                    char qid[48];
                    (void)snprintf(qid, sizeof(qid), "q%d:user", qs->index);
                    qit.id = agy_strdup(qid);
                    qit.k = agy_strdup("user");
                    qit.text = agy_strdup(qtxt.data ? qtxt.data : "");
                    agy_media_bag_move_to_item(&qbag, &qit);
                    (void)agy_turn_add_item(cur, &qit);
                } else {
                    agy_media_bag_free(&qbag);
                }
            } else {
                agy_media_bag_free(&qbag);
            }
            strbuf_free(&qtxt);
        }
        yyjson_doc_free(qdoc);
    }

    /* Render accepted pending sends immediately so steering clears .u.pending in <30 ms */
    int64_t now_ms_view = unix_time_ms();
    for (size_t pi = 0u; pi < ps_n; pi++) {
        const AgyPendingSend *ps = &w->pending_sends[pi];
        if (ps_matched[pi] || (now_ms_view - ps->sent_at_ms > 120000LL)) {
            continue;
        }
        if (!cur || !w->running) {
            char pkey[48];
            (void)snprintf(pkey, sizeof(pkey), "pending-%lld-%zu", (long long)ps->sent_at_ms, pi);
            cur = agy_turns_push(&turns, &turn_count, &turn_cap, pkey, ps->sent_at_ms);
            out_meta->running = true;
        }
        if (cur) {
            AgyItem pit;
            memset(&pit, 0, sizeof(pit));
            char pid[64];
            (void)snprintf(pid, sizeof(pid), "steer-%lld-%zu:user", (long long)ps->sent_at_ms, pi);
            pit.id = agy_strdup(pid);
            pit.k = agy_strdup("user");
            pit.text = agy_strdup(ps->text ? ps->text : "");
            if (ps->image_count > 0u && ps->images) {
                pit.images = (char **)calloc(ps->image_count, sizeof(char *));
                if (pit.images) {
                    for (size_t ii = 0u; ii < ps->image_count; ii++) {
                        pit.images[pit.image_count++] = agy_strdup(ps->images[ii]);
                    }
                }
            }
            (void)agy_turn_add_item(cur, &pit);
        }
    }

    if (cur && cur->started_at > 0 && cur_last_ts >= cur->started_at) {
        cur->duration_ms = cur_last_ts - cur->started_at;
    }

    for (size_t i = 0u; i < turn_count; i++) {
        bool is_last = (i + 1u == turn_count);
        if (is_last && out_meta->running) {
            turns[i].status = agy_strdup("inProgress");
        } else if (turns[i].error && turns[i].error[0] != '\0') {
            turns[i].status = agy_strdup("failed");
        } else {
            turns[i].status = agy_strdup("completed");
        }
    }

    *out_turns = turns;
    *out_turn_count = turn_count;
}

/* --- Wire JSON serializers matching fastcontrol schema --- */

static yyjson_mut_val *agy_meta_to_json(yyjson_mut_doc *doc, const AgyMeta *m) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, o, "provider", "antigravity");
    yyjson_mut_obj_add_strcpy(doc, o, "permissionMode",
                              m->permission_mode[0] ? m->permission_mode : "default");
    if (m->connecting) {
        yyjson_mut_obj_add_bool(doc, o, "connecting", true);
    }
    yyjson_mut_obj_add_strcpy(doc, o, "title", m->title);
    if (m->cwd[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "cwd", m->cwd);
    }
    if (m->model[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "model", m->model);
    }
    if (m->effort[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "effort", m->effort);
    }
    if (m->ctx_used > 0) {
        yyjson_mut_obj_add_sint(doc, o, "ctxUsed", m->ctx_used);
    }
    if (m->ctx_max > 0) {
        yyjson_mut_obj_add_sint(doc, o, "ctxMax", m->ctx_max);
    }
    if (m->turn_at > 0) {
        yyjson_mut_obj_add_sint(doc, o, "turnAt", m->turn_at);
    }
    if (m->has_older) {
        yyjson_mut_obj_add_bool(doc, o, "hasOlder", true);
    }
    yyjson_mut_obj_add_strcpy(doc, o, "mode", m->mode[0] ? m->mode : "live");
    yyjson_mut_obj_add_bool(doc, o, "running", m->running);
    if (m->read_only) {
        yyjson_mut_obj_add_bool(doc, o, "readOnly", true);
    }
    if (m->has_swarm) {
        yyjson_mut_obj_add_bool(doc, o, "hasSwarm", true);
    }
    if (m->agent_state[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "agentState", m->agent_state);
    }

    if (m->command_count > 0u && m->commands) {
        yyjson_mut_val *carr = yyjson_mut_arr(doc);
        for (size_t i = 0u; i < m->command_count; i++) {
            const AgyCommand *cmd = &m->commands[i];
            if (!cmd->name || cmd->name[0] == '\0') {
                continue;
            }
            yyjson_mut_val *co = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, co, "name", cmd->name);
            if (cmd->description && cmd->description[0] != '\0') {
                yyjson_mut_obj_add_strcpy(doc, co, "description", cmd->description);
            }
            if (cmd->input_hint && cmd->input_hint[0] != '\0') {
                yyjson_mut_obj_add_strcpy(doc, co, "inputHint", cmd->input_hint);
            }
            yyjson_mut_arr_add_val(carr, co);
        }
        yyjson_mut_obj_add_val(doc, o, "commands", carr);
    }

    if (m->request_count > 0u) {
        yyjson_mut_val *rarr = yyjson_mut_arr(doc);
        for (size_t i = 0u; i < m->request_count; i++) {
            const AgyRequest *r = &m->requests[i];
            yyjson_mut_val *ro = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, ro, "id", r->id ? r->id : "");
            yyjson_mut_obj_add_strcpy(doc, ro, "method", r->method ? r->method : "");
            yyjson_mut_obj_add_strcpy(doc, ro, "kind", r->kind ? r->kind : "other");
            yyjson_mut_obj_add_strcpy(doc, ro, "title", r->title ? r->title : "");
            if (r->body && r->body[0] != '\0') {
                yyjson_mut_obj_add_strcpy(doc, ro, "body", r->body);
            }
            if (r->option_count > 0u && r->options) {
                yyjson_mut_val *opts_j = yyjson_mut_arr(doc);
                for (size_t oi = 0u; oi < r->option_count; oi++) {
                    const AgyRequestOption *opt = &r->options[oi];
                    const char *oid = opt->id ? opt->id : "";
                    const char *oname = (opt->name && opt->name[0] != '\0') ? opt->name : oid;
                    yyjson_mut_val *oo = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, oo, "id", oid);
                    yyjson_mut_obj_add_strcpy(doc, oo, "optionId", oid);
                    yyjson_mut_obj_add_strcpy(doc, oo, "label", oname);
                    yyjson_mut_obj_add_strcpy(doc, oo, "name", oname);
                    if (opt->kind && opt->kind[0] != '\0') {
                        yyjson_mut_obj_add_strcpy(doc, oo, "kind", opt->kind);
                    }
                    yyjson_mut_arr_add_val(opts_j, oo);
                }
                yyjson_mut_obj_add_val(doc, ro, "options", opts_j);
            }
            if (r->question_count > 0u) {
                yyjson_mut_val *qarr = yyjson_mut_arr(doc);
                for (size_t qi = 0u; qi < r->question_count; qi++) {
                    const AgyQuestion *q = &r->questions[qi];
                    yyjson_mut_val *qo = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, qo, "id", q->id ? q->id : "");
                    yyjson_mut_obj_add_strcpy(doc, qo, "header", q->header ? q->header : "");
                    yyjson_mut_obj_add_strcpy(doc, qo, "question", q->question ? q->question : "");
                    if (q->option_count > 0u) {
                        yyjson_mut_val *oarr = yyjson_mut_arr(doc);
                        yyjson_mut_val *darr = yyjson_mut_arr(doc);
                        for (size_t oi = 0u; oi < q->option_count; oi++) {
                            yyjson_mut_arr_add_strcpy(doc, oarr, q->options[oi] ? q->options[oi] : "");
                            const char *desc = (oi < q->desc_count && q->descriptions[oi])
                                ? q->descriptions[oi] : "";
                            yyjson_mut_arr_add_strcpy(doc, darr, desc);
                        }
                        yyjson_mut_obj_add_val(doc, qo, "options", oarr);
                        yyjson_mut_obj_add_val(doc, qo, "descriptions", darr);
                    }
                    if (q->other) {
                        yyjson_mut_obj_add_bool(doc, qo, "other", true);
                    }
                    if (q->secret) {
                        yyjson_mut_obj_add_bool(doc, qo, "secret", true);
                    }
                    if (q->multi_select) {
                        yyjson_mut_obj_add_bool(doc, qo, "multiSelect", true);
                    }
                    if (q->free_text) {
                        yyjson_mut_obj_add_bool(doc, qo, "freeText", true);
                    }
                    yyjson_mut_arr_add_val(qarr, qo);
                }
                yyjson_mut_obj_add_val(doc, ro, "questions", qarr);
            }
            yyjson_mut_arr_add_val(rarr, ro);
        }
        yyjson_mut_obj_add_val(doc, o, "requests", rarr);
    }
    return o;
}

static yyjson_mut_val *agy_item_to_json(yyjson_mut_doc *doc, const AgyItem *it) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, o, "id", it->id ? it->id : "");
    yyjson_mut_obj_add_strcpy(doc, o, "k", it->k ? it->k : "info");
    if (it->text && it->text[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "text", it->text);
    }
    if (it->title && it->title[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "title", it->title);
    }
    if (it->body && it->body[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "body", it->body);
    }
    if (it->status && it->status[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "status", it->status);
    }
    if (it->has_exit) {
        yyjson_mut_obj_add_int(doc, o, "exit", it->exit_code);
    }
    if (it->image_count > 0u && it->images) {
        yyjson_mut_val *iarr = yyjson_mut_arr(doc);
        for (size_t i = 0u; i < it->image_count; i++) {
            if (it->images[i] && it->images[i][0] != '\0') {
                yyjson_mut_arr_add_strcpy(doc, iarr, it->images[i]);
            }
        }
        yyjson_mut_obj_add_val(doc, o, "images", iarr);
    }
    if (it->audio_count > 0u && it->audio) {
        yyjson_mut_val *aarr = yyjson_mut_arr(doc);
        for (size_t i = 0u; i < it->audio_count; i++) {
            if (it->audio[i] && it->audio[i][0] != '\0') {
                yyjson_mut_arr_add_strcpy(doc, aarr, it->audio[i]);
            }
        }
        yyjson_mut_obj_add_val(doc, o, "audio", aarr);
    }
    return o;
}

static yyjson_mut_val *agy_turn_to_json(yyjson_mut_doc *doc, const AgyTurn *t) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, o, "key", t->key ? t->key : "");
    if (t->has_diff) {
        yyjson_mut_obj_add_bool(doc, o, "hasDiff", true);
    }
    if (t->turn_id && t->turn_id[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "turnId", t->turn_id);
    }
    if (t->status && t->status[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "status", t->status);
    }
    if (t->started_at > 0) {
        yyjson_mut_obj_add_sint(doc, o, "startedAt", t->started_at);
    }
    if (t->duration_ms > 0) {
        yyjson_mut_obj_add_sint(doc, o, "durationMs", t->duration_ms);
    }
    if (t->error && t->error[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "error", t->error);
    }
    yyjson_mut_val *items = yyjson_mut_arr(doc);
    for (size_t i = 0u; i < t->item_count; i++) {
        yyjson_mut_arr_add_val(items, agy_item_to_json(doc, &t->items[i]));
    }
    yyjson_mut_obj_add_val(doc, o, "items", items);
    return o;
}

static char *agy_serialize_head_sig(const AgyTurn *t) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, o);
    yyjson_mut_obj_add_strcpy(doc, o, "status", t->status ? t->status : "");
    yyjson_mut_obj_add_sint(doc, o, "durationMs", t->duration_ms);
    yyjson_mut_obj_add_strcpy(doc, o, "error", t->error ? t->error : "");
    yyjson_mut_obj_add_bool(doc, o, "hasDiff", t->has_diff);
    char *s = yyjson_mut_to_str(doc, NULL);
    yyjson_mut_doc_free(doc);
    return s;
}

static char *agy_serialize_item(const AgyItem *it) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_doc_set_root(doc, agy_item_to_json(doc, it));
    char *s = yyjson_mut_to_str(doc, NULL);
    yyjson_mut_doc_free(doc);
    return s;
}

/* --- Conversation ID validation, XML envelope stripping, and commands discovery --- */

static bool agy_valid_conv_id(const char *id) {
    if (!id || id[0] == '\0') {
        return false;
    }
    size_t len = strlen(id);
    if (len == 0u || len >= 128u) {
        return false;
    }
    if (strcmp(id, ".") == 0 || strcmp(id, "..") == 0 || strstr(id, "..") != NULL) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)id[i];
        bool ok = (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool agy_valid_app_dir(const char *dir) {
    if (!dir || dir[0] == '\0' || dir[0] == '.' || dir[0] == '-') {
        return false;
    }
    size_t len = strlen(dir);
    if (len >= 64u || strstr(dir, "..") != NULL) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)dir[i];
        bool ok = (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

/* Fast stat-only swarm discovery (zero file opens or reads during list/open). */
static bool agy_conv_has_swarm(const char *home_dir, const char *conv_id) {
    if (!home_dir || home_dir[0] == '\0' || !agy_valid_conv_id(conv_id)) {
        return false;
    }
    if (strchr(conv_id, '/') != NULL || strstr(conv_id, "..") != NULL) {
        return false;
    }
    char dir_path[PATH_MAX];
    int dn = snprintf(dir_path, sizeof(dir_path),
                      "%s/.gemini/antigravity/brain/%s/.system_generated/swarm",
                      home_dir, conv_id);
    if (dn <= 0 || (size_t)dn >= sizeof(dir_path)) {
        return false;
    }
    struct stat st;
    if (stat(dir_path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    char file_path[PATH_MAX];
    int mn = snprintf(file_path, sizeof(file_path), "%s/members.json", dir_path);
    if (mn > 0 && (size_t)mn < sizeof(file_path) &&
        stat(file_path, &st) == 0 && S_ISREG(st.st_mode)) {
        return true;
    }
    int sn = snprintf(file_path, sizeof(file_path), "%s/swarm.json", dir_path);
    if (sn > 0 && (size_t)sn < sizeof(file_path) &&
        stat(file_path, &st) == 0 && S_ISREG(st.st_mode)) {
        return true;
    }
    return false;
}

static bool agy_lookup_parent_id_db(
    const char *home_dir,
    const char *conv_id,
    char *out_parent,
    size_t out_parent_cap,
    char *out_spawner,
    size_t out_spawner_cap
) {
    if (out_parent && out_parent_cap > 0u) out_parent[0] = '\0';
    if (out_spawner && out_spawner_cap > 0u) out_spawner[0] = '\0';
    if (!home_dir || home_dir[0] == '\0' || !agy_valid_conv_id(conv_id)) {
        return false;
    }
    char db_path[PATH_MAX];
    int dn = snprintf(db_path, sizeof(db_path),
                      "%s/.gemini/antigravity/conversation_summaries.db", home_dir);
    if (dn <= 0 || (size_t)dn >= sizeof(db_path)) {
        return false;
    }
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK || !db) {
        if (db) sqlite3_close(db);
        return false;
    }
    sqlite3_busy_timeout(db, 150);
    bool found = false;
    const char *sql =
        "SELECT parent_conversation_id, spawner_conversation_id "
        "FROM conversation_summaries WHERE conversation_id = ?1 LIMIT 1";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, conv_id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *pc = (const char *)sqlite3_column_text(stmt, 0);
            const char *sc = (const char *)sqlite3_column_text(stmt, 1);
            if (pc && pc[0] != '\0' && out_parent && out_parent_cap > 0u) {
                (void)snprintf(out_parent, out_parent_cap, "%s", pc);
                found = true;
            }
            if (sc && sc[0] != '\0' && out_spawner && out_spawner_cap > 0u) {
                (void)snprintf(out_spawner, out_spawner_cap, "%s", sc);
                found = true;
            }
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return found;
}

static bool agy_resolve_swarm_coord(
    AntigravityManager *ag,
    const char *home_dir,
    const char *conv_id,
    bool allow_db,
    char *out_coord,
    size_t out_coord_cap
) {
    if (out_coord && out_coord_cap > 0u) out_coord[0] = '\0';
    if (!home_dir || home_dir[0] == '\0' || !agy_valid_conv_id(conv_id)) {
        return false;
    }
    char cur[128];
    (void)snprintf(cur, sizeof(cur), "%s", conv_id);
    for (int depth = 0; depth < 3; depth++) {
        if (agy_conv_has_swarm(home_dir, cur)) {
            if (out_coord && out_coord_cap > 0u) {
                (void)snprintf(out_coord, out_coord_cap, "%s", cur);
            }
            return true;
        }
        char parent[128] = "";
        if (ag) {
            pthread_mutex_lock(&ag->mu);
            for (size_t i = 0u; i < ag->live_subagent_count; i++) {
                if (strcmp(ag->live_subagents[i].id, cur) == 0 &&
                    ag->live_subagents[i].parent_id[0] != '\0') {
                    (void)snprintf(parent, sizeof(parent), "%s", ag->live_subagents[i].parent_id);
                    break;
                }
            }
            if (parent[0] == '\0') {
                for (size_t i = 0u; i < ag->thread_count; i++) {
                    if (strcmp(ag->threads[i].id, cur) == 0 &&
                        ag->threads[i].parent_id[0] != '\0') {
                        (void)snprintf(parent, sizeof(parent), "%s", ag->threads[i].parent_id);
                        break;
                    }
                }
            }
            pthread_mutex_unlock(&ag->mu);
        }
        if (parent[0] == '\0' && allow_db) {
            char db_parent[128] = "";
            char db_spawner[128] = "";
            if (agy_lookup_parent_id_db(home_dir, cur, db_parent, sizeof(db_parent),
                                        db_spawner, sizeof(db_spawner))) {
                if (db_parent[0] != '\0' && strcmp(db_parent, cur) != 0) {
                    if (agy_conv_has_swarm(home_dir, db_parent)) {
                        if (out_coord && out_coord_cap > 0u) {
                            (void)snprintf(out_coord, out_coord_cap, "%s", db_parent);
                        }
                        return true;
                    }
                    (void)snprintf(parent, sizeof(parent), "%s", db_parent);
                }
                if (db_spawner[0] != '\0' && strcmp(db_spawner, cur) != 0 &&
                    strcmp(db_spawner, db_parent) != 0) {
                    if (agy_conv_has_swarm(home_dir, db_spawner)) {
                        if (out_coord && out_coord_cap > 0u) {
                            (void)snprintf(out_coord, out_coord_cap, "%s", db_spawner);
                        }
                        return true;
                    }
                    if (parent[0] == '\0') {
                        (void)snprintf(parent, sizeof(parent), "%s", db_spawner);
                    }
                }
            }
        }
        if (parent[0] == '\0' || strcmp(parent, cur) == 0 || !agy_valid_conv_id(parent)) {
            break;
        }
        (void)snprintf(cur, sizeof(cur), "%s", parent);
    }
    return false;
}

static bool agy_is_drop_block_tag(const char *tag_upper) {
    static const char *const kDrop[] = {
        "ADDITIONAL_METADATA", "USER_SETTINGS_CHANGE", "SYSTEM_MESSAGE",
        "EPHEMERAL_MESSAGE", "ATTACHED_FILES", "CURRENT_EDITOR",
        "OPEN_FILES", "USER_CONTEXT", "CONTEXT", "SKILL"
    };
    for (size_t i = 0u; i < sizeof(kDrop) / sizeof(kDrop[0]); i++) {
        if (strcmp(tag_upper, kDrop[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool agy_is_boundary_tag(const char *tag_upper) {
    return strcmp(tag_upper, "BEGIN_CHAT") == 0 ||
           strcmp(tag_upper, "END_CHAT") == 0 ||
           strcmp(tag_upper, "BEGIN-CHAT") == 0 ||
           strcmp(tag_upper, "END-CHAT") == 0;
}

static bool agy_parse_xml_tag_at(
    const char *s,
    size_t slen,
    size_t pos,
    char *out_upper,
    size_t upper_cap,
    bool *out_closing,
    size_t *out_end
) {
    if (pos >= slen || s[pos] != '<') {
        return false;
    }
    size_t i = pos + 1u;
    bool closing = false;
    if (i < slen && s[i] == '/') {
        closing = true;
        i++;
    }
    if (i >= slen || !isalpha((unsigned char)s[i])) {
        return false;
    }
    size_t u = 0u;
    while (i < slen && (isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '-')) {
        if (u + 1u < upper_cap) {
            out_upper[u++] = (char)toupper((unsigned char)s[i]);
        } else {
            return false;
        }
        i++;
    }
    out_upper[u] = '\0';
    if (closing) {
        while (i < slen && (s[i] == ' ' || s[i] == '\t')) {
            i++;
        }
        if (i < slen && s[i] == '>') {
            *out_closing = true;
            *out_end = i + 1u;
            return true;
        }
        return false;
    }
    size_t lim = pos + 256u;
    if (lim > slen) lim = slen;
    while (i < lim) {
        if (s[i] == '>') {
            *out_closing = false;
            *out_end = i + 1u;
            return true;
        }
        if (s[i] == '<' || s[i] == '\n' || s[i] == '\r') {
            return false;
        }
        i++;
    }
    return false;
}

static bool agy_find_closing_xml_tag(
    const char *s,
    size_t slen,
    size_t start,
    const char *target_upper,
    size_t *out_close_start,
    size_t *out_close_end
) {
    size_t pos = start;
    char fence = '\0';
    int depth = 1;
    while (pos < slen) {
        const char *nl = (const char *)memchr(s + pos, '\n', slen - pos);
        size_t line_end = nl ? (size_t)(nl - s) : slen;
        size_t next_line = nl ? line_end + 1u : slen;

        size_t ls = pos;
        while (ls < line_end && ls < pos + 3u && s[ls] == ' ') ls++;
        if (ls + 3u <= line_end && (s[ls] == '`' || s[ls] == '~') &&
            s[ls + 1u] == s[ls] && s[ls + 2u] == s[ls]) {
            if (fence == '\0') {
                fence = s[ls];
                pos = next_line;
                continue;
            } else if (fence == s[ls]) {
                fence = '\0';
                pos = next_line;
                continue;
            }
        }
        if (fence != '\0') {
            pos = next_line;
            continue;
        }
        for (size_t i = pos; i < line_end; i++) {
            if (s[i] == '<') {
                char tag_u[64];
                bool closing = false;
                size_t tend = 0u;
                if (agy_parse_xml_tag_at(s, slen, i, tag_u, sizeof(tag_u), &closing, &tend) &&
                    strcmp(tag_u, target_upper) == 0) {
                    if (!closing) {
                        depth++;
                    } else if (depth > 1) {
                        depth--;
                    } else {
                        *out_close_start = i;
                        *out_close_end = tend;
                        return true;
                    }
                    i = tend - 1u;
                }
            }
        }
        pos = next_line;
    }
    return false;
}

/* Strip Antigravity XML prompt envelopes (<USER_REQUEST>, <ADDITIONAL_METADATA>,
 * <SYSTEM_MESSAGE>, etc.) while preserving markdown code fences and normal text. */
static char *agy_clean_user_text(const char *raw) {
    if (!raw || raw[0] == '\0') {
        return agy_strdup("");
    }
    size_t slen = strlen(raw);
    StrBuf user_reqs;
    StrBuf plain;
    strbuf_init(&user_reqs);
    strbuf_init(&plain);

    bool saw_envelope = false;
    bool saw_user_req = false;
    char fence = '\0';
    size_t pos = 0u;

    while (pos < slen) {
        const char *nl = (const char *)memchr(raw + pos, '\n', slen - pos);
        size_t line_end = nl ? (size_t)(nl - raw) : slen;
        size_t next_line = nl ? line_end + 1u : slen;
        size_t trim_end = line_end;
        if (trim_end > pos && raw[trim_end - 1u] == '\r') {
            trim_end--;
        }

        size_t ls = pos;
        while (ls < trim_end && ls < pos + 3u && raw[ls] == ' ') ls++;
        if (ls + 3u <= trim_end && (raw[ls] == '`' || raw[ls] == '~') &&
            raw[ls + 1u] == raw[ls] && raw[ls + 2u] == raw[ls]) {
            if (fence == '\0') {
                fence = raw[ls];
            } else if (fence == raw[ls]) {
                fence = '\0';
            }
            (void)strbuf_append(&plain, raw + pos, trim_end - pos);
            if (nl) (void)strbuf_append(&plain, "\n", 1u);
            pos = next_line;
            continue;
        }
        if (fence != '\0') {
            (void)strbuf_append(&plain, raw + pos, trim_end - pos);
            if (nl) (void)strbuf_append(&plain, "\n", 1u);
            pos = next_line;
            continue;
        }

        size_t scan = pos;
        while (scan < trim_end && (raw[scan] == ' ' || raw[scan] == '\t')) scan++;

        /* Drop system preamble line right before <SYSTEM_MESSAGE> */
        if (trim_end > scan &&
            (strncasecmp(raw + scan, "The following is a <SYSTEM_MESSAGE>", 35u) == 0 ||
             strncasecmp(raw + scan, "The following system message was injected", 41u) == 0)) {
            saw_envelope = true;
            pos = next_line;
            continue;
        }

        if (scan < trim_end && raw[scan] == '<') {
            char tag_u[64];
            bool closing = false;
            size_t tag_end = 0u;
            if (agy_parse_xml_tag_at(raw, slen, scan, tag_u, sizeof(tag_u), &closing, &tag_end)) {
                if (strcmp(tag_u, "USER_REQUEST") == 0 && !closing) {
                    saw_envelope = true;
                    saw_user_req = true;
                    size_t cs = 0u, ce = 0u;
                    if (agy_find_closing_xml_tag(raw, slen, tag_end, "USER_REQUEST", &cs, &ce)) {
                        size_t inner_s = tag_end;
                        size_t inner_e = cs;
                        while (inner_s < inner_e && (raw[inner_s] == '\r' || raw[inner_s] == '\n' || raw[inner_s] == ' ' || raw[inner_s] == '\t')) inner_s++;
                        while (inner_e > inner_s && (raw[inner_e - 1u] == '\r' || raw[inner_e - 1u] == '\n' || raw[inner_e - 1u] == ' ' || raw[inner_e - 1u] == '\t')) inner_e--;
                        if (inner_e > inner_s) {
                            if (user_reqs.len > 0u) (void)strbuf_append(&user_reqs, "\n\n", 2u);
                            (void)strbuf_append(&user_reqs, raw + inner_s, inner_e - inner_s);
                        }
                        pos = ce;
                        while (pos < slen && (raw[pos] == ' ' || raw[pos] == '\t' || raw[pos] == '\r')) pos++;
                        if (pos < slen && raw[pos] == '\n') pos++;
                        continue;
                    }
                    /* Unclosed truncated <USER_REQUEST>: keep up to EOF or next metadata tag */
                    size_t inner_s = tag_end;
                    while (inner_s < slen && (raw[inner_s] == '\r' || raw[inner_s] == '\n' || raw[inner_s] == ' ')) inner_s++;
                    if (inner_s < slen) {
                        if (user_reqs.len > 0u) (void)strbuf_append(&user_reqs, "\n\n", 2u);
                        (void)strbuf_append(&user_reqs, raw + inner_s, slen - inner_s);
                    }
                    pos = slen;
                    continue;
                }
                if (strcmp(tag_u, "USER_REQUEST") == 0 && closing) {
                    saw_envelope = true;
                    pos = next_line;
                    continue;
                }
                if (agy_is_boundary_tag(tag_u)) {
                    saw_envelope = true;
                    pos = next_line;
                    continue;
                }
                if (agy_is_drop_block_tag(tag_u)) {
                    if (!closing) {
                        size_t cs = 0u, ce = 0u;
                        saw_envelope = true;
                        if (agy_find_closing_xml_tag(raw, slen, tag_end, tag_u, &cs, &ce)) {
                            pos = ce;
                            while (pos < slen && (raw[pos] == ' ' || raw[pos] == '\t' || raw[pos] == '\r')) pos++;
                            if (pos < slen && raw[pos] == '\n') pos++;
                            continue;
                        }
                        pos = slen;
                        continue;
                    }
                    if (saw_envelope) {
                        pos = next_line;
                        continue;
                    }
                }
            }
        }

        (void)strbuf_append(&plain, raw + pos, trim_end - pos);
        if (nl) (void)strbuf_append(&plain, "\n", 1u);
        pos = next_line;
    }

    const char *src = NULL;
    size_t src_len = 0u;
    if (!saw_envelope) {
        src = raw;
        src_len = slen;
    } else if (saw_user_req) {
        src = user_reqs.data ? user_reqs.data : "";
        src_len = user_reqs.len;
    } else {
        src = plain.data ? plain.data : "";
        src_len = plain.len;
    }
    while (src_len > 0u && isspace((unsigned char)src[0])) {
        src++;
        src_len--;
    }
    while (src_len > 0u && isspace((unsigned char)src[src_len - 1u])) {
        src_len--;
    }
    char *res = agy_strdup_n(src, src_len);
    strbuf_free(&user_reqs);
    strbuf_free(&plain);
    return res ? res : agy_strdup("");
}

/* --- Slash commands / workflows / skills discovery for meta.commands --- */

static void agy_cmd_list_add(
    AgyCommand **arr,
    size_t *count,
    size_t *cap,
    const char *raw_name,
    const char *desc,
    const char *hint
) {
    if (!arr || !count || !cap || !raw_name || *count >= AGY_MAX_COMMANDS) {
        return;
    }
    while (*raw_name == '/' || *raw_name == ' ' || *raw_name == '\t') {
        raw_name++;
    }
    if (raw_name[0] == '\0' || raw_name[0] == '.') {
        return;
    }
    for (size_t i = 0u; i < *count; i++) {
        if ((*arr)[i].name && strcmp((*arr)[i].name, raw_name) == 0) {
            if (((*arr)[i].description == NULL || (*arr)[i].description[0] == '\0') && desc && desc[0] != '\0') {
                free((*arr)[i].description);
                (*arr)[i].description = agy_clip_plain(desc, 140u);
            }
            if (((*arr)[i].input_hint == NULL || (*arr)[i].input_hint[0] == '\0') && hint && hint[0] != '\0') {
                free((*arr)[i].input_hint);
                (*arr)[i].input_hint = agy_clip_plain(hint, 64u);
            }
            return;
        }
    }
    if (*count == *cap) {
        size_t ncap = *cap > 0u ? *cap * 2u : 32u;
        AgyCommand *grown = (AgyCommand *)realloc(*arr, ncap * sizeof(AgyCommand));
        if (!grown) {
            return;
        }
        *arr = grown;
        *cap = ncap;
    }
    AgyCommand *c = &(*arr)[(*count)++];
    memset(c, 0, sizeof(*c));
    c->name = agy_strdup(raw_name);
    if (desc && desc[0] != '\0') {
        c->description = agy_clip_plain(desc, 140u);
    }
    if (hint && hint[0] != '\0') {
        c->input_hint = agy_clip_plain(hint, 64u);
    }
}

static void agy_parse_frontmatter_cmd(
    const char *file_path,
    const char *default_name,
    AgyCommand **arr,
    size_t *count,
    size_t *cap
) {
    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    if (!read_file_bounded(file_path, 16384u, &raw, &raw_len) || !raw || raw_len == 0u) {
        free(raw);
        if (default_name && default_name[0] != '\0') {
            agy_cmd_list_add(arr, count, cap, default_name, "", "");
        }
        return;
    }
    char name_buf[128] = "";
    char desc_buf[256] = "";
    const char *s = (const char *)raw;
    if (raw_len >= 4u && strncmp(s, "---", 3u) == 0 && (s[3] == '\n' || s[3] == '\r')) {
        const char *p = strchr(s, '\n');
        bool in_desc_block = false;
        StrBuf db;
        strbuf_init(&db);
        while (p && (size_t)(p - s) < raw_len) {
            p++;
            const char *eol = (const char *)memchr(p, '\n', raw_len - (size_t)(p - s));
            size_t llen = eol ? (size_t)(eol - p) : (raw_len - (size_t)(p - s));
            if (llen > 0u && p[llen - 1u] == '\r') llen--;
            if (llen >= 3u && strncmp(p, "---", 3u) == 0 && (llen == 3u || p[3] == ' ' || p[3] == '\t')) {
                break;
            }
            if (in_desc_block) {
                if (llen > 0u && (p[0] == ' ' || p[0] == '\t')) {
                    size_t st = 0u;
                    while (st < llen && (p[st] == ' ' || p[st] == '\t')) st++;
                    if (st < llen && db.len < 240u) {
                        if (db.len > 0u) (void)strbuf_append(&db, " ", 1u);
                        (void)strbuf_append(&db, p + st, llen - st);
                    }
                    p = eol;
                    continue;
                }
                in_desc_block = false;
            }
            if (llen > 5u && strncasecmp(p, "name:", 5u) == 0) {
                size_t st = 5u;
                while (st < llen && (p[st] == ' ' || p[st] == '\t' || p[st] == '"' || p[st] == '\'')) st++;
                size_t en = llen;
                while (en > st && (p[en - 1u] == ' ' || p[en - 1u] == '\t' || p[en - 1u] == '"' || p[en - 1u] == '\'')) en--;
                if (en > st && en - st < sizeof(name_buf)) {
                    memcpy(name_buf, p + st, en - st);
                    name_buf[en - st] = '\0';
                }
            } else if (llen > 12u && strncasecmp(p, "description:", 12u) == 0) {
                size_t st = 12u;
                while (st < llen && (p[st] == ' ' || p[st] == '\t')) st++;
                size_t en = llen;
                while (en > st && (p[en - 1u] == ' ' || p[en - 1u] == '\t')) en--;
                if (en > st && (p[st] == '>' || p[st] == '|')) {
                    in_desc_block = true;
                } else {
                    if (en > st && (p[st] == '"' || p[st] == '\'')) st++;
                    if (en > st && (p[en - 1u] == '"' || p[en - 1u] == '\'')) en--;
                    if (en > st) {
                        (void)strbuf_append(&db, p + st, en - st);
                    }
                }
            }
            p = eol;
        }
        if (db.data && db.len > 0u) {
            (void)snprintf(desc_buf, sizeof(desc_buf), "%s", db.data);
        }
        strbuf_free(&db);
    }
    free(raw);
    const char *final_name = name_buf[0] != '\0' ? name_buf : (default_name ? default_name : "");
    if (final_name[0] != '\0') {
        agy_cmd_list_add(arr, count, cap, final_name, desc_buf, "");
    }
}

static void agy_scan_workflows_dir(const char *dir_path, AgyCommand **arr, size_t *count, size_t *cap) {
    if (!dir_path || dir_path[0] == '\0' || *count >= AGY_MAX_COMMANDS) {
        return;
    }
    DIR *d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent *ent = NULL;
    while ((ent = readdir(d)) != NULL && *count < AGY_MAX_COMMANDS) {
        const char *name = ent->d_name;
        size_t nlen = strlen(name);
        if (name[0] == '.' || nlen <= 3u || strcasecmp(name + nlen - 3u, ".md") != 0) {
            continue;
        }
        char full[PATH_MAX];
        int pn = snprintf(full, sizeof(full), "%s/%s", dir_path, name);
        if (pn < 0 || (size_t)pn >= sizeof(full)) {
            continue;
        }
        char stem[128];
        size_t slen = nlen - 3u;
        if (slen >= sizeof(stem)) slen = sizeof(stem) - 1u;
        memcpy(stem, name, slen);
        stem[slen] = '\0';
        agy_parse_frontmatter_cmd(full, stem, arr, count, cap);
    }
    closedir(d);
}

static void agy_scan_skills_dir(const char *dir_path, AgyCommand **arr, size_t *count, size_t *cap) {
    if (!dir_path || dir_path[0] == '\0' || *count >= AGY_MAX_COMMANDS) {
        return;
    }
    DIR *d = opendir(dir_path);
    if (!d) {
        return;
    }
    struct dirent *ent = NULL;
    while ((ent = readdir(d)) != NULL && *count < AGY_MAX_COMMANDS) {
        const char *name = ent->d_name;
        if (name[0] == '.') {
            continue;
        }
        char skill_md[PATH_MAX];
        int pn = snprintf(skill_md, sizeof(skill_md), "%s/%s/SKILL.md", dir_path, name);
        if (pn < 0 || (size_t)pn >= sizeof(skill_md)) {
            continue;
        }
        struct stat st;
        if (stat(skill_md, &st) == 0 && S_ISREG(st.st_mode)) {
            agy_parse_frontmatter_cmd(skill_md, name, arr, count, cap);
        }
    }
    closedir(d);
}

static int agy_command_cmp(const void *a, const void *b) {
    const AgyCommand *ca = (const AgyCommand *)a;
    const AgyCommand *cb = (const AgyCommand *)b;
    return strcmp(ca->name ? ca->name : "", cb->name ? cb->name : "");
}

static void agy_collect_commands(
    AntigravityManager *ag,
    const char *cwd,
    const AgyCommand *override_cmds,
    size_t override_count,
    AgyCommand **out_cmds,
    size_t *out_count
) {
    *out_cmds = NULL;
    *out_count = 0u;
    if (!ag) {
        return;
    }

    AgyCommand *res = NULL;
    size_t rcount = 0u;
    size_t rcap = 0u;

    if (override_cmds && override_count > 0u) {
        for (size_t i = 0u; i < override_count; i++) {
            agy_cmd_list_add(&res, &rcount, &rcap,
                             override_cmds[i].name,
                             override_cmds[i].description,
                             override_cmds[i].input_hint);
        }
        *out_cmds = res;
        *out_count = rcount;
        return;
    }

    uint64_t now_ms = monotonic_ms();
    char home_copy[PATH_MAX];
    bool need_refresh = false;

    pthread_mutex_lock(&ag->mu);
    (void)snprintf(home_copy, sizeof(home_copy), "%s", ag->home_dir);
    if (ag->cached_command_count == 0u || (now_ms - ag->cached_commands_ms) >= AGY_COMMANDS_TTL_MS) {
        need_refresh = true;
    } else {
        for (size_t i = 0u; i < ag->cached_command_count; i++) {
            agy_cmd_list_add(&res, &rcount, &rcap,
                             ag->cached_commands[i].name,
                             ag->cached_commands[i].description,
                             ag->cached_commands[i].input_hint);
        }
    }
    pthread_mutex_unlock(&ag->mu);

    if (need_refresh) {
        AgyCommand *gcmds = NULL;
        size_t gcount = 0u;
        size_t gcap = 0u;
        agy_cmd_list_add(&gcmds, &gcount, &gcap, "compact", "Summarize conversation context", "");
        agy_cmd_list_add(&gcmds, &gcount, &gcap, "swarm", "Coordinate parallel worker agents on a shared board", "");
        if (home_copy[0] != '\0') {
            char dir_buf[PATH_MAX];
            if (snprintf(dir_buf, sizeof(dir_buf), "%s/.gemini/antigravity/global_workflows", home_copy) > 0) {
                agy_scan_workflows_dir(dir_buf, &gcmds, &gcount, &gcap);
            }
            if (snprintf(dir_buf, sizeof(dir_buf), "%s/.gemini/antigravity/workflows", home_copy) > 0) {
                agy_scan_workflows_dir(dir_buf, &gcmds, &gcount, &gcap);
            }
            if (snprintf(dir_buf, sizeof(dir_buf), "%s/.agents/workflows", home_copy) > 0) {
                agy_scan_workflows_dir(dir_buf, &gcmds, &gcount, &gcap);
            }
            if (snprintf(dir_buf, sizeof(dir_buf), "%s/.gemini/config/skills", home_copy) > 0) {
                agy_scan_skills_dir(dir_buf, &gcmds, &gcount, &gcap);
            }
            if (snprintf(dir_buf, sizeof(dir_buf), "%s/.agents/skills", home_copy) > 0) {
                agy_scan_skills_dir(dir_buf, &gcmds, &gcount, &gcap);
            }
            if (snprintf(dir_buf, sizeof(dir_buf), "%s/.gemini/antigravity/skills", home_copy) > 0) {
                agy_scan_skills_dir(dir_buf, &gcmds, &gcount, &gcap);
            }
        }
        if (gcount > 1u) {
            qsort(gcmds, gcount, sizeof(AgyCommand), agy_command_cmp);
        }
        for (size_t i = 0u; i < gcount; i++) {
            agy_cmd_list_add(&res, &rcount, &rcap, gcmds[i].name, gcmds[i].description, gcmds[i].input_hint);
        }
        pthread_mutex_lock(&ag->mu);
        agy_commands_free(ag->cached_commands, ag->cached_command_count);
        ag->cached_commands = gcmds;
        ag->cached_command_count = gcount;
        ag->cached_commands_ms = now_ms;
        pthread_mutex_unlock(&ag->mu);
    }

    if (cwd && cwd[0] == '/') {
        char wdir[PATH_MAX];
        if (snprintf(wdir, sizeof(wdir), "%s/.agent/workflows", cwd) > 0) {
            agy_scan_workflows_dir(wdir, &res, &rcount, &rcap);
        }
        if (snprintf(wdir, sizeof(wdir), "%s/.agents/workflows", cwd) > 0) {
            agy_scan_workflows_dir(wdir, &res, &rcount, &rcap);
        }
    }

    *out_cmds = res;
    *out_count = rcount;
}

/* --- Offline transcript.jsonl reader (used when Desktop Hub LS is closed) --- */

static void agy_read_pbtxt_title(const char *path, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) {
        return;
    }
    out[0] = '\0';
    if (!path || path[0] == '\0') {
        return;
    }
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 65536) {
        return;
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    if (!read_file_bounded(path, 65536u, &raw, &raw_len) || !raw) {
        free(raw);
        return;
    }
    const char *s = (const char *)raw;
    int depth = 0;
    size_t i = 0u;
    while (i < raw_len) {
        if (s[i] == '{' || s[i] == '<') {
            depth++;
            i++;
            continue;
        }
        if (s[i] == '}' || s[i] == '>') {
            if (depth > 0) depth--;
            i++;
            continue;
        }
        if (s[i] == '#') {
            while (i < raw_len && s[i] != '\n') i++;
            continue;
        }
        if (depth == 0 && raw_len - i >= 6u && strncmp(s + i, "title", 5u) == 0 &&
            (s[i + 5u] == ':' || s[i + 5u] == ' ' || s[i + 5u] == '\t')) {
            size_t j = i + 5u;
            while (j < raw_len && (s[j] == ' ' || s[j] == '\t')) j++;
            if (j < raw_len && s[j] == ':') {
                j++;
                while (j < raw_len && (s[j] == ' ' || s[j] == '\t')) j++;
                if (j < raw_len && s[j] == '"') {
                    j++;
                    StrBuf tb;
                    strbuf_init(&tb);
                    while (j < raw_len && s[j] != '"' && s[j] != '\n') {
                        if (s[j] == '\\' && j + 1u < raw_len) {
                            j++;
                            char c = s[j];
                            if (c == 'n') (void)strbuf_append(&tb, " ", 1u);
                            else if (c == 't') (void)strbuf_append(&tb, " ", 1u);
                            else if (c == 'r') { /* skip */ }
                            else (void)strbuf_append(&tb, &c, 1u);
                            j++;
                            continue;
                        }
                        (void)strbuf_append(&tb, &s[j], 1u);
                        j++;
                    }
                    if (tb.data && tb.len > 0u) {
                        char *cl = agy_clip_plain(tb.data, out_cap - 1u);
                        if (cl) {
                            (void)snprintf(out, out_cap, "%s", cl);
                            free(cl);
                        }
                    }
                    strbuf_free(&tb);
                    break;
                }
            }
        }
        i++;
    }
    free(raw);
}

static bool agy_resolve_transcript_path(
    const char *home_dir,
    const char *id,
    const char *app_dir_hint,
    char *out_path,
    size_t out_cap,
    char *out_app_dir,
    size_t app_dir_cap
) {
    if (out_path && out_cap > 0u) out_path[0] = '\0';
    if (!home_dir || home_dir[0] == '\0' || !agy_valid_conv_id(id)) {
        return false;
    }
    const char *cands[3];
    size_t ncand = 0u;
    if (app_dir_hint && agy_valid_app_dir(app_dir_hint)) {
        cands[ncand++] = app_dir_hint;
    }
    cands[ncand++] = "antigravity";
    cands[ncand++] = "antigravity-cli";

    for (size_t i = 0u; i < ncand; i++) {
        char p[PATH_MAX];
        int pn = snprintf(p, sizeof(p), "%s/.gemini/%s/brain/%s/.system_generated/logs/transcript.jsonl",
                          home_dir, cands[i], id);
        if (pn < 0 || (size_t)pn >= sizeof(p)) {
            continue;
        }
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
            if (out_path && out_cap > 0u) {
                (void)snprintf(out_path, out_cap, "%s", p);
            }
            if (out_app_dir && app_dir_cap > 0u) {
                (void)snprintf(out_app_dir, app_dir_cap, "%s", cands[i]);
            }
            return true;
        }
    }
    return false;
}

typedef struct AgyRawLogEntry {
    int step_index;
    bool has_step_index;
    int line_index;
    bool has_truncated;
    char *raw_json;
    size_t raw_len;
} AgyRawLogEntry;

static const char *agy_map_jsonl_status(const char *s) {
    if (!s || s[0] == '\0') {
        return "completed";
    }
    if (strcasecmp(s, "RUNNING") == 0 || strcasecmp(s, "IN_PROGRESS") == 0 ||
        strcasecmp(s, "PENDING") == 0 || strcasecmp(s, "CASCADE_RUN_STATUS_RUNNING") == 0) {
        return "inProgress";
    }
    if (strcasecmp(s, "ERROR") == 0 || strcasecmp(s, "FAILED") == 0) {
        return "failed";
    }
    if (strcasecmp(s, "CANCELED") == 0 || strcasecmp(s, "CANCELLED") == 0 || strcasecmp(s, "ABORTED") == 0) {
        return "interrupted";
    }
    return "completed";
}

static void agy_append_prefixed_lines(StrBuf *out, const char *text, char prefix) {
    if (!out || !text || text[0] == '\0') {
        return;
    }
    const char *p = text;
    while (*p != '\0' && out->len < AGY_MAX_DIFF_BYTES + 256u) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0u && p[len - 1u] == '\r') len--;
        (void)strbuf_append(out, &prefix, 1u);
        if (len > 0u) (void)strbuf_append(out, p, len);
        (void)strbuf_append(out, "\n", 1u);
        if (!nl) break;
        p = nl + 1;
    }
}

static void agy_build_jsonl_tool_item(
    yyjson_val *tc,
    const char *item_id,
    const char *status,
    AgyItem *out_it,
    bool *out_has_diff
) {
    memset(out_it, 0, sizeof(*out_it));
    *out_has_diff = false;
    const char *name = agy_jstr(tc, "name");
    yyjson_val *args = yyjson_obj_get(tc, "args");
    out_it->id = agy_strdup(item_id);
    out_it->status = agy_strdup((status && status[0]) ? status : "completed");

    if (strcmp(name, "run_command") == 0 || strcmp(name, "Bash") == 0 ||
        strcmp(name, "bash") == 0 || strcmp(name, "execute_command") == 0) {
        out_it->k = agy_strdup("cmd");
        const char *cmd = agy_jstr(args, "CommandLine");
        if (cmd[0] == '\0') cmd = agy_jstr(args, "command");
        if (cmd[0] == '\0') cmd = agy_jstr(args, "cmd");
        if (cmd[0] == '\0') cmd = agy_jstr(args, "toolSummary");
        out_it->title = agy_clip_head(cmd[0] ? cmd : name, AGY_MAX_CMD_TITLE);
        return;
    }

    if (strcmp(name, "edit_file") == 0 || strcmp(name, "write_file") == 0 ||
        strcmp(name, "replace_file_content") == 0 || strcmp(name, "multi_replace_file_content") == 0 ||
        strcmp(name, "write_to_file") == 0 || strcmp(name, "Edit") == 0 || strcmp(name, "Write") == 0) {
        out_it->k = agy_strdup("file");
        const char *fpath = agy_jstr(args, "Path");
        if (fpath[0] == '\0') fpath = agy_jstr(args, "TargetFile");
        if (fpath[0] == '\0') fpath = agy_jstr(args, "file_path");
        if (fpath[0] == '\0') fpath = agy_jstr(args, "path");
        const char *prefix = "M";
        if ((strcmp(name, "write_file") == 0 || strcmp(name, "write_to_file") == 0 || strcmp(name, "Write") == 0) &&
            !agy_jbool(args, "Overwrite", false) && !agy_jbool(args, "Append", false)) {
            prefix = "A";
        }
        char tbuf[PATH_MAX + 8];
        if (fpath[0] != '\0') {
            (void)snprintf(tbuf, sizeof(tbuf), "%s %s", prefix, fpath);
            out_it->title = agy_strdup(tbuf);
        } else {
            out_it->title = agy_strdup(name);
        }
        StrBuf db;
        strbuf_init(&db);
        if (fpath[0] != '\0') {
            (void)strbuf_append_str(&db, "--- ");
            (void)strbuf_append_str(&db, fpath);
            (void)strbuf_append_str(&db, "\n+++ ");
            (void)strbuf_append_str(&db, fpath);
            (void)strbuf_append(&db, "\n", 1u);
        }
        if (strcmp(name, "edit_file") == 0 || strcmp(name, "Edit") == 0) {
            const char *ot = agy_jstr(args, "Target");
            if (ot[0] == '\0') ot = agy_jstr(args, "old_string");
            const char *nt = agy_jstr(args, "Replacement");
            if (nt[0] == '\0') nt = agy_jstr(args, "new_string");
            agy_append_prefixed_lines(&db, ot, '-');
            agy_append_prefixed_lines(&db, nt, '+');
        } else if (strcmp(name, "write_file") == 0 || strcmp(name, "write_to_file") == 0 || strcmp(name, "Write") == 0) {
            const char *ct = agy_jstr(args, "Content");
            if (ct[0] == '\0') ct = agy_jstr(args, "CodeContent");
            if (ct[0] == '\0') ct = agy_jstr(args, "content");
            agy_append_prefixed_lines(&db, ct, '+');
        } else if (strcmp(name, "replace_file_content") == 0) {
            agy_append_prefixed_lines(&db, agy_jstr(args, "TargetContent"), '-');
            agy_append_prefixed_lines(&db, agy_jstr(args, "ReplacementContent"), '+');
        } else if (strcmp(name, "multi_replace_file_content") == 0) {
            yyjson_val *chunks = yyjson_obj_get(args, "ReplacementChunks");
            if (yyjson_is_arr(chunks)) {
                size_t ci = 0u, cmax = 0u;
                yyjson_val *cv = NULL;
                yyjson_arr_foreach(chunks, ci, cmax, cv) {
                    agy_append_prefixed_lines(&db, agy_jstr(cv, "TargetContent"), '-');
                    agy_append_prefixed_lines(&db, agy_jstr(cv, "ReplacementContent"), '+');
                }
            }
        }
        if (db.len > 0u) {
            out_it->body = agy_clip_head(db.data, AGY_MAX_DIFF_BYTES);
            *out_has_diff = true;
        }
        strbuf_free(&db);
        return;
    }

    if (strcmp(name, "search_web") == 0 || strcmp(name, "grep_search") == 0 ||
        strcmp(name, "find_by_name") == 0 || strcmp(name, "WebSearch") == 0) {
        out_it->k = agy_strdup("search");
        const char *q = agy_jstr(args, "query");
        if (q[0] == '\0') q = agy_jstr(args, "Query");
        if (q[0] == '\0') q = agy_jstr(args, "Pattern");
        out_it->title = agy_clip_plain(q[0] ? q : name, 240u);
        return;
    }

    out_it->k = agy_strdup("tool");
    const char *tpath = agy_jstr(args, "Path");
    if (tpath[0] == '\0') tpath = agy_jstr(args, "AbsolutePath");
    if (tpath[0] != '\0') {
        const char *base = strrchr(tpath, '/');
        base = base ? base + 1 : tpath;
        char tbuf[256];
        (void)snprintf(tbuf, sizeof(tbuf), "%s %s", name[0] ? name : "Tool", base[0] ? base : tpath);
        out_it->title = agy_clip_plain(tbuf, 180u);
        out_it->body = agy_clip_head(tpath, AGY_MAX_TOOL_BODY);
    } else {
        const char *role = agy_jstr(args, "Role");
        const char *desc = agy_jstr(args, "Description");
        if (role[0] != '\0') {
            char tbuf[256];
            (void)snprintf(tbuf, sizeof(tbuf), "Subagent %s", role);
            out_it->title = agy_clip_plain(tbuf, 180u);
        } else if (desc[0] != '\0') {
            out_it->title = agy_clip_plain(desc, 180u);
        } else {
            out_it->title = agy_strdup(name[0] ? name : "Tool");
        }
    }
}

/* Selectively expand truncated entries in [win_start..entry_count) from sibling transcript_full.jsonl */
static void agy_expand_truncated_jsonl(
    const char *full_path,
    AgyRawLogEntry *entries,
    size_t win_start,
    size_t entry_count
) {
    size_t needed = 0u;
    for (size_t i = win_start; i < entry_count; i++) {
        if (entries[i].has_truncated && entries[i].has_step_index) {
            needed++;
        }
    }
    if (needed == 0u || !full_path || full_path[0] == '\0') {
        return;
    }
    struct stat st;
    if (lstat(full_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return;
    }
    FILE *fp = fopen(full_path, "rb");
    if (!fp) {
        return;
    }
    char *lbuf = NULL;
    size_t lcap = 0u;
    size_t scanned = 0u;
    ssize_t rn = 0;
    while (needed > 0u && scanned < AGY_FULL_TRANSCRIPT_MAX_SCAN &&
           (rn = getline(&lbuf, &lcap, fp)) > 0) {
        scanned += (size_t)rn;
        if ((size_t)rn > AGY_OFFLINE_MAX_LINE_BYTES) {
            continue;
        }
        yyjson_doc *doc = yyjson_read(lbuf, (size_t)rn, 0);
        if (!doc) {
            continue;
        }
        yyjson_val *root = yyjson_doc_get_root(doc);
        yyjson_val *si_v = yyjson_obj_get(root, "step_index");
        if (yyjson_is_int(si_v)) {
            int sidx = (int)yyjson_get_sint(si_v);
            for (size_t i = win_start; i < entry_count; i++) {
                if (entries[i].has_truncated && entries[i].has_step_index &&
                    entries[i].step_index == sidx) {
                    char *dup = agy_strdup_n(lbuf, (size_t)rn);
                    if (dup) {
                        free(entries[i].raw_json);
                        entries[i].raw_json = dup;
                        entries[i].raw_len = (size_t)rn;
                        entries[i].has_truncated = false;
                        needed--;
                    }
                    break;
                }
            }
        }
        yyjson_doc_free(doc);
    }
    free(lbuf);
    fclose(fp);
}

static bool agy_lookup_transcript_model(
    const char *home_dir,
    const char *id,
    const char *app_dir_hint,
    int target_step,
    char *out_model,
    size_t out_cap
) {
    if (out_model && out_cap > 0u) out_model[0] = '\0';
    if (!home_dir || home_dir[0] == '\0' || !agy_valid_conv_id(id) || !out_model || out_cap == 0u) {
        return false;
    }
    char tpath[PATH_MAX] = "";
    char resolved_app[64] = "";
    if (!agy_resolve_transcript_path(home_dir, id, app_dir_hint, tpath, sizeof(tpath),
                                     resolved_app, sizeof(resolved_app))) {
        return false;
    }
    struct stat st;
    if (stat(tpath, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return false;
    }
    FILE *fp = fopen(tpath, "rb");
    if (!fp) {
        return false;
    }
    int64_t start_off = (int64_t)st.st_size - (int64_t)AGY_TX_MODEL_TAIL_BYTES;
    if (start_off < 0) start_off = 0;
    if (start_off > 0) {
#ifdef _WIN32
        if (_fseeki64(fp, start_off, SEEK_SET) != 0) {
#else
        if (fseeko(fp, (off_t)start_off, SEEK_SET) != 0) {
#endif
            fclose(fp);
            return false;
        }
    }

    char *lbuf = NULL;
    size_t lcap = 0u;
    if (start_off > 0 && getline(&lbuf, &lcap, fp) <= 0) {
        free(lbuf);
        fclose(fp);
        return false;
    }

    char exact_model[128] = "";
    char last_model[128] = "";
    ssize_t rn = 0;
    while ((rn = getline(&lbuf, &lcap, fp)) > 0) {
        if ((size_t)rn > AGY_OFFLINE_MAX_LINE_BYTES) {
            continue;
        }
        if (strstr(lbuf, "\"PLANNER_RESPONSE\"") == NULL || strstr(lbuf, "\"model\"") == NULL) {
            continue;
        }
        const char *p = lbuf;
        size_t len = (size_t)rn;
        while (len > 0u && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) { p++; len--; }
        while (len > 0u && (p[len - 1u] == ' ' || p[len - 1u] == '\t' || p[len - 1u] == '\r' || p[len - 1u] == '\n')) len--;
        if (len < 2u || p[0] != '{') {
            continue;
        }
        yyjson_doc *doc = yyjson_read(p, len, 0);
        if (!doc) {
            continue;
        }
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (strcmp(agy_jstr(root, "type"), "PLANNER_RESPONSE") == 0) {
            const char *m = agy_jstr(root, "model");
            if (m[0] != '\0') {
                if (!agy_is_placeholder_model(m) || last_model[0] == '\0') {
                    (void)snprintf(last_model, sizeof(last_model), "%s", m);
                }
                yyjson_val *siv = yyjson_obj_get(root, "step_index");
                if (target_step >= 0 && yyjson_is_int(siv) && (int)yyjson_get_sint(siv) == target_step) {
                    if (!agy_is_placeholder_model(m) || exact_model[0] == '\0') {
                        (void)snprintf(exact_model, sizeof(exact_model), "%s", m);
                    }
                }
            }
        }
        yyjson_doc_free(doc);
    }
    free(lbuf);
    fclose(fp);

    const char *pick = exact_model[0] != '\0' ? exact_model : last_model;
    if (pick[0] != '\0') {
        (void)snprintf(out_model, out_cap, "%s", pick);
        return true;
    }
    return false;
}

static bool agy_normalize_model_for_publish(
    AntigravityManager *ag,
    const char *raw_model,
    const char *raw_effort,
    bool allow_hub_refresh,
    char *out_model,
    size_t model_cap,
    char *out_effort,
    size_t effort_cap
) {
    if (out_model && model_cap > 0u) out_model[0] = '\0';
    if (out_effort && effort_cap > 0u) {
        (void)snprintf(out_effort, effort_cap, "%s", raw_effort ? raw_effort : "");
    }
    if (!ag || !raw_model || raw_model[0] == '\0') {
        return false;
    }
    agy_maybe_refresh_catalog_for_unknown(ag, raw_model, NULL, allow_hub_refresh);

    char slug[128] = "";
    char eff[32] = "";
    if (raw_effort && raw_effort[0] != '\0') {
        (void)snprintf(eff, sizeof(eff), "%s", raw_effort);
    }
    pthread_mutex_lock(&ag->mu);
    bool ok = agy_resolve_raw_to_canonical_locked(
        ag, raw_model, slug, sizeof(slug), eff, sizeof(eff)
    );
    pthread_mutex_unlock(&ag->mu);
    if (!ok || agy_is_placeholder_model(slug)) {
        if (out_model && model_cap > 0u) out_model[0] = '\0';
        return false;
    }
    if (out_model && model_cap > 0u) {
        (void)snprintf(out_model, model_cap, "%s", slug);
    }
    if (out_effort && effort_cap > 0u && eff[0] != '\0') {
        (void)snprintf(out_effort, effort_cap, "%s", eff);
    }
    return true;
}

static void agy_resolve_watch_model(
    AntigravityManager *ag,
    const char *home_dir,
    const char *app_dir_hint,
    const char *conv_id,
    const char *pref_model,
    const char *pref_effort,
    bool pref_has_effort,
    const char *prev_stream_model,
    const char *prev_stream_effort,
    const AgyModelHint *hint,
    bool allow_hub_refresh,
    AgyTxModelCache *tx_cache,
    char *out_model,
    size_t model_cap,
    char *out_effort,
    size_t effort_cap
) {
    if (out_model && model_cap > 0u) out_model[0] = '\0';
    if (out_effort && effort_cap > 0u) out_effort[0] = '\0';
    if (!ag || !out_model || model_cap == 0u) {
        return;
    }

    /* 1. Explicit user preference override (normalized; skip if stale unmapped placeholder) */
    if (pref_model && pref_model[0] != '\0') {
        char pm_slug[128] = "";
        char pm_eff[32] = "";
        if (agy_normalize_model_for_publish(
                ag, pref_model, "", allow_hub_refresh,
                pm_slug, sizeof(pm_slug), pm_eff, sizeof(pm_eff))) {
            (void)snprintf(out_model, model_cap, "%s", pm_slug);
            if (out_effort && effort_cap > 0u) {
                (void)snprintf(out_effort, effort_cap, "%s",
                               pref_has_effort ? (pref_effort ? pref_effort : "") : pm_eff);
            }
            return;
        }
    }

    const char *exec_raw = (hint && hint->exec_model[0] != '\0') ? hint->exec_model : "";
    const char *plan_raw = (hint && hint->plan_model[0] != '\0') ? hint->plan_model : "";
    int exec_step = hint ? hint->exec_step : -1;
    int plan_step = hint ? hint->plan_step : -1;
    bool plan_is_explicit = hint ? hint->plan_is_explicit : false;

    agy_maybe_refresh_catalog_for_unknown(ag, exec_raw, plan_raw, allow_hub_refresh);

    char exec_slug[128] = "";
    char exec_eff[32] = "";
    char plan_slug[128] = "";
    char plan_eff[32] = "";
    bool exec_ok = false;
    bool plan_ok = false;

    pthread_mutex_lock(&ag->mu);
    if (exec_raw[0] != '\0') {
        exec_ok = agy_resolve_raw_to_canonical_locked(
            ag, exec_raw, exec_slug, sizeof(exec_slug), exec_eff, sizeof(exec_eff)
        );
    }
    if (plan_raw[0] != '\0') {
        plan_ok = agy_resolve_raw_to_canonical_locked(
            ag, plan_raw, plan_slug, sizeof(plan_slug), plan_eff, sizeof(plan_eff)
        );
    }
    pthread_mutex_unlock(&ag->mu);

    char picked_slug[128] = "";
    char picked_eff[32] = "";

    if (plan_ok && plan_is_explicit && plan_step > exec_step) {
        (void)snprintf(picked_slug, sizeof(picked_slug), "%s", plan_slug);
        (void)snprintf(picked_eff, sizeof(picked_eff), "%s", plan_eff);
    } else if (exec_ok) {
        (void)snprintf(picked_slug, sizeof(picked_slug), "%s", exec_slug);
        (void)snprintf(picked_eff, sizeof(picked_eff), "%s", exec_eff);
    } else if (plan_ok) {
        /* Unlisted internal execution enum (e.g. builtinAgent fallback M562): honor user's planModel */
        (void)snprintf(picked_slug, sizeof(picked_slug), "%s", plan_slug);
        (void)snprintf(picked_eff, sizeof(picked_eff), "%s", plan_eff);
    } else if (exec_raw[0] != '\0') {
        /* Unlisted enum with no planModel in step window: resolve via conversation transcript.jsonl */
        uint64_t now_tx = monotonic_ms();
        bool cache_same = (tx_cache != NULL &&
                           tx_cache->attempted &&
                           tx_cache->step_index == exec_step &&
                           strcmp(tx_cache->raw_model, exec_raw) == 0);
        bool cache_hit = cache_same &&
                         (tx_cache->slug[0] != '\0' ||
                          (now_tx >= tx_cache->attempted_ms &&
                           now_tx - tx_cache->attempted_ms < AGY_TX_MODEL_NEG_TTL_MS));
        if (cache_hit) {
            (void)snprintf(picked_slug, sizeof(picked_slug), "%s", tx_cache->slug);
            (void)snprintf(picked_eff, sizeof(picked_eff), "%s", tx_cache->effort);
        } else {
            char tx_raw[128] = "";
            if (agy_lookup_transcript_model(home_dir, conv_id, app_dir_hint, exec_step,
                                            tx_raw, sizeof(tx_raw))) {
                (void)agy_normalize_model_for_publish(
                    ag, tx_raw, "", false,
                    picked_slug, sizeof(picked_slug), picked_eff, sizeof(picked_eff)
                );
            }
            if (tx_cache != NULL) {
                memset(tx_cache, 0, sizeof(*tx_cache));
                (void)snprintf(tx_cache->raw_model, sizeof(tx_cache->raw_model), "%s", exec_raw);
                tx_cache->step_index = exec_step;
                (void)snprintf(tx_cache->slug, sizeof(tx_cache->slug), "%s", picked_slug);
                (void)snprintf(tx_cache->effort, sizeof(tx_cache->effort), "%s", picked_eff);
                tx_cache->attempted_ms = monotonic_ms();
                tx_cache->attempted = true;
            }
        }
    }

    if (picked_slug[0] == '\0' && prev_stream_model && prev_stream_model[0] != '\0' &&
        !agy_is_placeholder_model(prev_stream_model)) {
        (void)agy_normalize_model_for_publish(
            ag, prev_stream_model, prev_stream_effort ? prev_stream_effort : "", false,
            picked_slug, sizeof(picked_slug), picked_eff, sizeof(picked_eff)
        );
    }

    if (!agy_is_placeholder_model(picked_slug)) {
        (void)snprintf(out_model, model_cap, "%s", picked_slug);
    }
    if (out_effort && effort_cap > 0u) {
        if (pref_has_effort) {
            (void)snprintf(out_effort, effort_cap, "%s", pref_effort ? pref_effort : "");
        } else {
            (void)snprintf(out_effort, effort_cap, "%s", picked_eff);
        }
    }
}

static bool agy_read_offline_transcript(
    AntigravityManager *ag,
    const char *id,
    const char *app_dir_hint,
    const char *title_hint,
    const char *cwd_hint,
    bool running_hint,
    bool read_only,
    int window_turns,
    AgyMeta *out_meta,
    AgyTurn **out_turns,
    size_t *out_turn_count,
    bool *out_has_older
) {
    memset(out_meta, 0, sizeof(*out_meta));
    *out_turns = NULL;
    *out_turn_count = 0u;
    if (out_has_older) *out_has_older = false;

    if (!ag || !agy_valid_conv_id(id)) {
        return false;
    }
    if (window_turns <= 0) {
        window_turns = AGY_OFFLINE_DEFAULT_WINDOW;
    }

    char home_copy[PATH_MAX];
    pthread_mutex_lock(&ag->mu);
    (void)snprintf(home_copy, sizeof(home_copy), "%s", ag->home_dir);
    pthread_mutex_unlock(&ag->mu);

    (void)snprintf(out_meta->mode, sizeof(out_meta->mode), "tail");
    out_meta->read_only = read_only;
    out_meta->running = running_hint;
    if (title_hint && title_hint[0] != '\0') {
        char *cl = agy_clean_user_text(title_hint);
        char *pl = agy_clip_plain(cl && cl[0] ? cl : title_hint, 200u);
        (void)snprintf(out_meta->title, sizeof(out_meta->title), "%s", pl ? pl : title_hint);
        free(pl);
        free(cl);
    }
    if (cwd_hint && cwd_hint[0] != '\0') {
        (void)snprintf(out_meta->cwd, sizeof(out_meta->cwd), "%s", cwd_hint);
    }

    char pref_model[128], pref_effort[32], pref_perm[32];
    bool pref_has_effort = false;
    agy_pref_get(ag, id, pref_model, sizeof(pref_model), pref_effort, sizeof(pref_effort),
                 &pref_has_effort, pref_perm, sizeof(pref_perm));
    (void)snprintf(out_meta->permission_mode, sizeof(out_meta->permission_mode), "%s",
                   pref_perm[0] ? pref_perm : "default");

    char tpath[PATH_MAX] = "";
    char resolved_app[64] = "";
    bool has_file = agy_resolve_transcript_path(
        home_copy, id, app_dir_hint, tpath, sizeof(tpath), resolved_app, sizeof(resolved_app)
    );
    if (resolved_app[0] == '\0') {
        (void)snprintf(resolved_app, sizeof(resolved_app), "%s",
                       (app_dir_hint && agy_valid_app_dir(app_dir_hint)) ? app_dir_hint : "antigravity");
    }

    bool has_older = false;
    AgyTurn *turns = NULL;
    size_t turn_count = 0u;
    size_t turn_cap = 0u;
    char first_user_title[180] = "";

    if (has_file) {
        struct stat st;
        if (stat(tpath, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            int pages = (window_turns + AGY_OFFLINE_DEFAULT_WINDOW - 1) / AGY_OFFLINE_DEFAULT_WINDOW;
            if (pages < 1) pages = 1;
            int64_t tail_bytes = (int64_t)pages * (int64_t)AGY_OFFLINE_TAIL_STEP_BYTES;
            if (tail_bytes > (int64_t)AGY_OFFLINE_MAX_TAIL_BYTES) {
                tail_bytes = (int64_t)AGY_OFFLINE_MAX_TAIL_BYTES;
            }
            int64_t start_off = (int64_t)st.st_size - tail_bytes;
            if (start_off < 0) start_off = 0;
            if (start_off > 0) has_older = true;

            FILE *fp = fopen(tpath, "rb");
            if (fp) {
                bool stream_ok = true;
                /* If seeking into the tail, skim first 32 KiB for head title / model metadata */
                if (start_off > 0) {
                    char head_buf[32768];
                    size_t hn = fread(head_buf, 1u, sizeof(head_buf) - 1u, fp);
                    head_buf[hn] = '\0';
                    char *hp = head_buf;
                    while (hp && *hp != '\0') {
                        char *hnl = strchr(hp, '\n');
                        size_t hlen = hnl ? (size_t)(hnl - hp) : strlen(hp);
                        if (hlen > 2u && hp[0] == '{') {
                            yyjson_doc *hdoc = yyjson_read(hp, hlen, 0);
                            if (hdoc) {
                                yyjson_val *hr = yyjson_doc_get_root(hdoc);
                                const char *ht = agy_jstr(hr, "type");
                                if (first_user_title[0] == '\0' && strcmp(ht, "USER_INPUT") == 0) {
                                    char *cl = agy_clean_user_text(agy_jstr(hr, "content"));
                                    if (cl && cl[0] != '\0') {
                                        char *pl = agy_clip_plain(cl, sizeof(first_user_title) - 1u);
                                        if (pl) {
                                            (void)snprintf(first_user_title, sizeof(first_user_title), "%s", pl);
                                            free(pl);
                                        }
                                    }
                                    free(cl);
                                } else if (strcmp(ht, "PLANNER_RESPONSE") == 0) {
                                    const char *hm = agy_jstr(hr, "model");
                                    if (hm[0] != '\0') {
                                        agy_split_model_effort_slug(hm, out_meta->model, sizeof(out_meta->model),
                                                                    out_meta->effort, sizeof(out_meta->effort));
                                    }
                                }
                                yyjson_doc_free(hdoc);
                            }
                        }
                        hp = hnl ? hnl + 1 : NULL;
                    }
                    clearerr(fp);
#ifdef _WIN32
                    if (_fseeki64(fp, (int64_t)start_off, SEEK_SET) != 0) {
#else
                    if (fseeko(fp, (off_t)start_off, SEEK_SET) != 0) {
#endif
                        stream_ok = false;
                    }
                }

                char *lbuf = NULL;
                size_t lcap = 0u;
                if (stream_ok && start_off > 0) {
                    if (getline(&lbuf, &lcap, fp) <= 0) {
                        stream_ok = false; /* discard partial first line */
                    }
                }

                AgyRawLogEntry *entries = NULL;
                size_t entry_count = 0u;
                size_t entry_cap = 0u;
                int line_no = 0;
                ssize_t rn = 0;

                while (stream_ok && (rn = getline(&lbuf, &lcap, fp)) > 0) {
                    if ((size_t)rn <= AGY_OFFLINE_MAX_LINE_BYTES) {
                        const char *p = lbuf;
                        size_t len = (size_t)rn;
                        while (len > 0u && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) { p++; len--; }
                        while (len > 0u && (p[len - 1u] == ' ' || p[len - 1u] == '\t' || p[len - 1u] == '\r' || p[len - 1u] == '\n')) len--;
                        if (len >= 2u && p[0] == '{') {
                            yyjson_doc *ldoc = yyjson_read(p, len, 0);
                            if (ldoc) {
                                yyjson_val *lr = yyjson_doc_get_root(ldoc);
                                if (yyjson_is_obj(lr)) {
                                    if (entry_count == entry_cap) {
                                        size_t ncap = entry_cap > 0u ? entry_cap * 2u : 64u;
                                        AgyRawLogEntry *ge = (AgyRawLogEntry *)realloc(entries, ncap * sizeof(*ge));
                                        if (ge) {
                                            entries = ge;
                                            entry_cap = ncap;
                                        }
                                    }
                                    if (entry_count < entry_cap) {
                                        AgyRawLogEntry *e = &entries[entry_count++];
                                        memset(e, 0, sizeof(*e));
                                        e->line_index = line_no;
                                        yyjson_val *siv = yyjson_obj_get(lr, "step_index");
                                        if (yyjson_is_int(siv)) {
                                            e->has_step_index = true;
                                            e->step_index = (int)yyjson_get_sint(siv);
                                        }
                                        yyjson_val *tfv = yyjson_obj_get(lr, "truncated_fields");
                                        e->has_truncated = yyjson_is_arr(tfv) && yyjson_arr_size(tfv) > 0u;
                                        e->raw_json = agy_strdup_n(p, len);
                                        e->raw_len = e->raw_json ? len : 0u;
                                    }
                                }
                                yyjson_doc_free(ldoc);
                            }
                        }
                    }
                    line_no++;
                }
                free(lbuf);
                fclose(fp);

                /* Find start index for the last window_turns USER_INPUT turns */
                size_t *turn_starts = NULL;
                size_t ts_count = 0u, ts_cap = 0u;
                bool has_leading = false;
                for (size_t i = 0u; i < entry_count; i++) {
                    if (!entries[i].raw_json) continue;
                    yyjson_doc *edoc = yyjson_read(entries[i].raw_json, entries[i].raw_len, 0);
                    if (!edoc) continue;
                    yyjson_val *er = yyjson_doc_get_root(edoc);
                    const char *et = agy_jstr(er, "type");
                    if (strcmp(et, "USER_INPUT") == 0) {
                        bool keep = entries[i].has_truncated;
                        if (!keep) {
                            char *cl = agy_clean_user_text(agy_jstr(er, "content"));
                            keep = (cl && cl[0] != '\0');
                            free(cl);
                        }
                        if (keep) {
                            if (ts_count == ts_cap) {
                                size_t ncap = ts_cap > 0u ? ts_cap * 2u : 32u;
                                size_t *gt = (size_t *)realloc(turn_starts, ncap * sizeof(size_t));
                                if (gt) { turn_starts = gt; ts_cap = ncap; }
                            }
                            if (ts_count < ts_cap) {
                                turn_starts[ts_count++] = i;
                            }
                        }
                    } else if (ts_count == 0u && et[0] != '\0') {
                        has_leading = true;
                    }
                    yyjson_doc_free(edoc);
                }

                size_t win_start = 0u;
                size_t total_turns = ts_count + (has_leading ? 1u : 0u);
                if (total_turns > (size_t)window_turns && ts_count >= (size_t)window_turns) {
                    win_start = turn_starts[ts_count - (size_t)window_turns];
                    has_older = true;
                }
                free(turn_starts);

                /* Expand truncated entries inside the kept window from transcript_full.jsonl */
                char full_path[PATH_MAX];
                int fpn = snprintf(full_path, sizeof(full_path),
                                   "%s/.gemini/%s/brain/%s/.system_generated/logs/transcript_full.jsonl",
                                   home_copy, resolved_app, id);
                if (fpn > 0 && (size_t)fpn < sizeof(full_path)) {
                    agy_expand_truncated_jsonl(full_path, entries, win_start, entry_count);
                }

                /* Convert kept entries into AgyTurn[] */
                typedef struct AgyPendPos { size_t ti; size_t ii; } AgyPendPos;
                AgyPendPos *pend = NULL;
                size_t pend_count = 0u, pend_cap = 0u, pend_head = 0u;
                AgyTurn *cur = NULL;
                int64_t cur_last_ts = 0;

                for (size_t i = win_start; i < entry_count; i++) {
                    if (!entries[i].raw_json) continue;
                    yyjson_doc *edoc = yyjson_read(entries[i].raw_json, entries[i].raw_len, 0);
                    if (!edoc) continue;
                    yyjson_val *er = yyjson_doc_get_root(edoc);
                    const char *et = agy_jstr(er, "type");
                    const char *es = agy_jstr(er, "status");
                    const char *esrc = agy_jstr(er, "source");
                    const char *mapped_st = agy_map_jsonl_status(es);
                    int64_t ts_ms = agy_parse_rfc3339_ms(agy_jstr(er, "created_at"));

                    char step_key[48];
                    if (entries[i].has_step_index) {
                        (void)snprintf(step_key, sizeof(step_key), "step-%d", entries[i].step_index);
                    } else {
                        (void)snprintf(step_key, sizeof(step_key), "line-%d", entries[i].line_index);
                    }

                    if (strcmp(et, "USER_INPUT") == 0) {
                        char *cl = agy_clean_user_text(agy_jstr(er, "content"));
                        if (cl && cl[0] != '\0') {
                            if (cur && cur->started_at > 0 && cur_last_ts >= cur->started_at) {
                                cur->duration_ms = cur_last_ts - cur->started_at;
                            }
                            cur = agy_turns_push(&turns, &turn_count, &turn_cap, step_key, ts_ms);
                            cur_last_ts = ts_ms;
                            pend_head = pend_count;
                            if (cur) {
                                if (ts_ms > 0) out_meta->turn_at = ts_ms;
                                AgyItem it;
                                memset(&it, 0, sizeof(it));
                                char iid[64];
                                (void)snprintf(iid, sizeof(iid), "%s:user", step_key);
                                it.id = agy_strdup(iid);
                                it.k = agy_strdup("user");
                                size_t sl = 0u;
                                it.text = utf8_sanitize(cl, strlen(cl), &sl);
                                it.status = agy_strdup(mapped_st);
                                (void)agy_turn_add_item(cur, &it);
                                if (first_user_title[0] == '\0') {
                                    char *pl = agy_clip_plain(cl, sizeof(first_user_title) - 1u);
                                    if (pl) {
                                        (void)snprintf(first_user_title, sizeof(first_user_title), "%s", pl);
                                        free(pl);
                                    }
                                }
                            }
                        }
                        free(cl);
                    } else if (strcmp(et, "PLANNER_RESPONSE") == 0) {
                        const char *m_str = agy_jstr(er, "model");
                        if (m_str[0] != '\0') {
                            agy_split_model_effort_slug(m_str, out_meta->model, sizeof(out_meta->model),
                                                        out_meta->effort, sizeof(out_meta->effort));
                        }
                        int64_t in_tok = agy_jint(er, "input_tokens", 0);
                        int64_t cr_tok = agy_jint(er, "cache_read_tokens", 0);
                        if (in_tok + cr_tok > 0) {
                            out_meta->ctx_used = in_tok + cr_tok;
                        }
                        if (!cur) {
                            cur = agy_turns_push(&turns, &turn_count, &turn_cap, step_key, ts_ms);
                            cur_last_ts = ts_ms;
                        } else if (ts_ms > cur_last_ts) {
                            cur_last_ts = ts_ms;
                        }
                        if (cur) {
                            const char *think = agy_jstr(er, "thinking");
                            if (think[0] != '\0') {
                                AgyItem it;
                                memset(&it, 0, sizeof(it));
                                char iid[64];
                                (void)snprintf(iid, sizeof(iid), "%s:thinking", step_key);
                                it.id = agy_strdup(iid);
                                it.k = agy_strdup("reasoning");
                                it.text = agy_clip_head(think, 4000u);
                                (void)agy_turn_add_item(cur, &it);
                            }
                            yyjson_val *tcs = yyjson_obj_get(er, "tool_calls");
                            if (yyjson_is_arr(tcs)) {
                                size_t tci = 0u, tcmax = 0u;
                                yyjson_val *tcv = NULL;
                                yyjson_arr_foreach(tcs, tci, tcmax, tcv) {
                                    if (!yyjson_is_obj(tcv)) continue;
                                    char iid[64];
                                    (void)snprintf(iid, sizeof(iid), "%s:tool:%zu", step_key, tci);
                                    AgyItem it;
                                    bool hd = false;
                                    agy_build_jsonl_tool_item(tcv, iid, mapped_st, &it, &hd);
                                    if (hd) cur->has_diff = true;
                                    size_t item_idx = cur->item_count;
                                    if (agy_turn_add_item(cur, &it)) {
                                        if (pend_count == pend_cap) {
                                            size_t ncap = pend_cap > 0u ? pend_cap * 2u : 16u;
                                            AgyPendPos *gp = (AgyPendPos *)realloc(pend, ncap * sizeof(*gp));
                                            if (gp) { pend = gp; pend_cap = ncap; }
                                        }
                                        if (pend_count < pend_cap) {
                                            pend[pend_count].ti = turn_count - 1u;
                                            pend[pend_count].ii = item_idx;
                                            pend_count++;
                                        }
                                    }
                                }
                            }
                            const char *reply = agy_jstr(er, "content");
                            if (reply[0] == '\0') reply = agy_jstr(er, "response");
                            if (reply[0] != '\0') {
                                AgyItem it;
                                memset(&it, 0, sizeof(it));
                                char iid[64];
                                (void)snprintf(iid, sizeof(iid), "%s:assistant", step_key);
                                it.id = agy_strdup(iid);
                                it.k = agy_strdup("assistant");
                                size_t sl = 0u;
                                it.text = utf8_sanitize(reply, strlen(reply), &sl);
                                it.status = agy_strdup(mapped_st);
                                (void)agy_turn_add_item(cur, &it);
                            }
                            const char *err_s = agy_jstr(er, "error");
                            if (err_s[0] != '\0') {
                                AgyItem it;
                                memset(&it, 0, sizeof(it));
                                char iid[64];
                                (void)snprintf(iid, sizeof(iid), "%s:error", step_key);
                                it.id = agy_strdup(iid);
                                it.k = agy_strdup("error");
                                it.text = agy_clip_head(err_s, 800u);
                                it.status = agy_strdup("failed");
                                if (!cur->error) cur->error = agy_clip_plain(err_s, 240u);
                                (void)agy_turn_add_item(cur, &it);
                            }
                        }
                    } else if (strcmp(et, "GENERIC") == 0) {
                        const char *err_s = agy_jstr(er, "error");
                        const char *cont_s = agy_jstr(er, "content");
                        if (pend_head < pend_count &&
                            (esrc[0] == '\0' || strcmp(esrc, "MODEL") == 0 || strcmp(esrc, "TOOL") == 0)) {
                            AgyPendPos pp = pend[pend_head++];
                            if (pp.ti < turn_count && pp.ii < turns[pp.ti].item_count) {
                                AgyItem *it = &turns[pp.ti].items[pp.ii];
                                bool failed = (err_s[0] != '\0' || strcmp(mapped_st, "failed") == 0);
                                free(it->status);
                                it->status = agy_strdup(failed ? "failed" : mapped_st);
                                if (failed) {
                                    it->has_exit = true;
                                    it->exit_code = 1;
                                    const char *em = err_s[0] != '\0' ? err_s : cont_s;
                                    if (em[0] != '\0' && (!it->k || strcmp(it->k, "file") != 0)) {
                                        free(it->body);
                                        it->body = agy_clip_tail(em, AGY_MAX_CMD_OUTPUT);
                                    }
                                } else if (it->k && strcmp(it->k, "cmd") == 0) {
                                    if (cont_s[0] != '\0') {
                                        free(it->body);
                                        it->body = agy_clip_tail(cont_s, AGY_MAX_CMD_OUTPUT);
                                    }
                                    if (!it->has_exit && strcmp(mapped_st, "completed") == 0) {
                                        it->has_exit = true;
                                        it->exit_code = 0;
                                    }
                                } else if (it->k && strcmp(it->k, "file") != 0 && cont_s[0] != '\0') {
                                    free(it->body);
                                    it->body = agy_clip_tail(cont_s, AGY_MAX_CMD_OUTPUT);
                                }
                            }
                        } else if (err_s[0] != '\0') {
                            if (!cur) cur = agy_turns_push(&turns, &turn_count, &turn_cap, step_key, ts_ms);
                            if (cur) {
                                if (!cur->error) cur->error = agy_clip_plain(err_s, 240u);
                                AgyItem it;
                                memset(&it, 0, sizeof(it));
                                char iid[64];
                                (void)snprintf(iid, sizeof(iid), "%s:error", step_key);
                                it.id = agy_strdup(iid);
                                it.k = agy_strdup("error");
                                it.text = agy_clip_head(err_s, 800u);
                                it.status = agy_strdup("failed");
                                (void)agy_turn_add_item(cur, &it);
                            }
                        }
                    } else if (strcmp(et, "ERROR_MESSAGE") == 0) {
                        const char *err_s = agy_jstr(er, "error");
                        if (err_s[0] == '\0') err_s = agy_jstr(er, "content");
                        if (err_s[0] == '\0') err_s = "Error";
                        if (!cur) cur = agy_turns_push(&turns, &turn_count, &turn_cap, step_key, ts_ms);
                        if (cur) {
                            if (!cur->error) cur->error = agy_clip_plain(err_s, 240u);
                            AgyItem it;
                            memset(&it, 0, sizeof(it));
                            char iid[64];
                            (void)snprintf(iid, sizeof(iid), "%s:error", step_key);
                            it.id = agy_strdup(iid);
                            it.k = agy_strdup("error");
                            it.text = agy_clip_head(err_s, 800u);
                            it.status = agy_strdup("failed");
                            (void)agy_turn_add_item(cur, &it);
                        }
                    } else if (strcmp(et, "SYSTEM_MESSAGE") == 0) {
                        const char *err_s = agy_jstr(er, "error");
                        const char *cont_s = agy_jstr(er, "content");
                        if (err_s[0] != '\0') {
                            if (!cur) cur = agy_turns_push(&turns, &turn_count, &turn_cap, step_key, ts_ms);
                            if (cur) {
                                AgyItem it;
                                memset(&it, 0, sizeof(it));
                                char iid[64];
                                (void)snprintf(iid, sizeof(iid), "%s:error", step_key);
                                it.id = agy_strdup(iid);
                                it.k = agy_strdup("error");
                                it.text = agy_clip_head(err_s, 800u);
                                it.status = agy_strdup("failed");
                                (void)agy_turn_add_item(cur, &it);
                            }
                        } else if (cont_s[0] != '\0' && !agy_is_internal_agent_wakeup_msg(cont_s)) {
                            char *cl = agy_clean_user_text(cont_s);
                            if (cl && cl[0] != '\0' && !agy_is_internal_agent_wakeup_msg(cl)) {
                                if (!cur) cur = agy_turns_push(&turns, &turn_count, &turn_cap, step_key, ts_ms);
                                if (cur) {
                                    AgyItem it;
                                    memset(&it, 0, sizeof(it));
                                    char iid[64];
                                    (void)snprintf(iid, sizeof(iid), "%s:sys", step_key);
                                    it.id = agy_strdup(iid);
                                    it.k = agy_strdup("info");
                                    it.title = agy_strdup("System");
                                    it.text = agy_clip_head(cl, AGY_MAX_TOOL_BODY);
                                    it.status = agy_strdup(mapped_st);
                                    (void)agy_turn_add_item(cur, &it);
                                }
                            }
                            free(cl);
                        }
                    }

                    yyjson_doc_free(edoc);
                }
                if (cur && cur->started_at > 0 && cur_last_ts >= cur->started_at) {
                    cur->duration_ms = cur_last_ts - cur->started_at;
                }
                free(pend);
                for (size_t i = 0u; i < entry_count; i++) {
                    free(entries[i].raw_json);
                }
                free(entries);
            }
        }
    }

    for (size_t i = 0u; i < turn_count; i++) {
        bool is_last = (i + 1u == turn_count);
        if (is_last && out_meta->running) {
            turns[i].status = agy_strdup("inProgress");
        } else if (turns[i].error && turns[i].error[0] != '\0') {
            turns[i].status = agy_strdup("failed");
        } else {
            turns[i].status = agy_strdup("completed");
        }
    }

    if (out_meta->title[0] == '\0') {
        char ann_path[PATH_MAX];
        if (snprintf(ann_path, sizeof(ann_path), "%s/.gemini/%s/annotations/%s.pbtxt",
                     home_copy, resolved_app, id) > 0) {
            agy_read_pbtxt_title(ann_path, out_meta->title, sizeof(out_meta->title));
        }
    }
    if (out_meta->title[0] == '\0' && first_user_title[0] != '\0') {
        (void)snprintf(out_meta->title, sizeof(out_meta->title), "%s", first_user_title);
    }
    if (out_meta->title[0] == '\0') {
        (void)snprintf(out_meta->title, sizeof(out_meta->title), "Antigravity Conversation");
    }

    bool hub_live_model = agy_hub_is_live(ag, false);
    char tx_model[128];
    char tx_effort[32];
    (void)snprintf(tx_model, sizeof(tx_model), "%s", out_meta->model);
    (void)snprintf(tx_effort, sizeof(tx_effort), "%s", out_meta->effort);

    bool model_resolved = false;
    if (pref_model[0] != '\0') {
        model_resolved = agy_normalize_model_for_publish(
            ag, pref_model, pref_has_effort ? pref_effort : "", hub_live_model,
            out_meta->model, sizeof(out_meta->model),
            out_meta->effort, sizeof(out_meta->effort)
        );
    }
    if (!model_resolved) {
        (void)agy_normalize_model_for_publish(
            ag, tx_model, tx_effort, hub_live_model,
            out_meta->model, sizeof(out_meta->model),
            out_meta->effort, sizeof(out_meta->effort)
        );
    }
    if (pref_has_effort) {
        (void)snprintf(out_meta->effort, sizeof(out_meta->effort), "%s", pref_effort);
    }
    out_meta->has_older = has_older;
    out_meta->has_swarm = agy_resolve_swarm_coord(ag, home_copy, id, true, NULL, 0u);
    agy_collect_commands(ag, out_meta->cwd, NULL, 0u, &out_meta->commands, &out_meta->command_count);

    *out_turns = turns;
    *out_turn_count = turn_count;
    if (out_has_older) *out_has_older = has_older;
    return true;
}

/* --- Step upsert inside AgyWatch (caller holds w->mu) --- */

static void agy_watch_upsert_step_locked(AgyWatch *w, int idx, yyjson_val *step_val) {
    if (idx < 0 || !yyjson_is_obj(step_val)) {
        return;
    }
    size_t jlen = 0u;
    char *jstr = yyjson_val_write(step_val, 0, &jlen);
    if (!jstr) {
        return;
    }

    /* Binary search for idx */
    size_t lo = 0u;
    size_t hi = w->step_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (w->steps[mid].index < idx) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }

    if (lo < w->step_count && w->steps[lo].index == idx) {
        free(w->steps[lo].raw_json);
        w->steps[lo].raw_json = jstr;
        w->steps[lo].raw_len = jlen;
        return;
    }

    if (w->step_count == w->step_cap) {
        size_t ncap = w->step_cap > 0u ? w->step_cap * 2u : 64u;
        AgyStoredStep *grown = (AgyStoredStep *)realloc(w->steps, ncap * sizeof(AgyStoredStep));
        if (!grown) {
            free(jstr);
            return;
        }
        w->steps = grown;
        w->step_cap = ncap;
    }
    if (lo < w->step_count) {
        memmove(&w->steps[lo + 1u], &w->steps[lo], (w->step_count - lo) * sizeof(AgyStoredStep));
    }
    w->steps[lo].index = idx;
    w->steps[lo].raw_json = jstr;
    w->steps[lo].raw_len = jlen;
    w->step_count++;
}

/* --- Recompute view and broadcast open / turn / head / item / meta / event --- */

static void agy_watch_publish(AgyWatch *w, bool force_open, bool is_more) {
    AntigravityManager *ag = w->ag;
    char home_copy[PATH_MAX] = "";
    char title_hint[256] = "";
    char cwd_hint[PATH_MAX] = "";
    char pref_model[128] = "";
    char pref_effort[32] = "";
    bool pref_has_effort = false;
    char pref_perm[32] = "";
    bool need_catalog = false;

    /* Snapshot thread metadata outside w->mu to obey strict lock order ag->mu -> w->mu */
    pthread_mutex_lock(&ag->mu);
    (void)snprintf(home_copy, sizeof(home_copy), "%s", ag->home_dir);
    need_catalog = agy_claim_catalog_refresh_locked(ag, true);
    for (size_t i = 0u; i < ag->thread_count; i++) {
        if (strcmp(ag->threads[i].id, w->id) == 0) {
            (void)snprintf(title_hint, sizeof(title_hint), "%s", ag->threads[i].title);
            (void)snprintf(cwd_hint, sizeof(cwd_hint), "%s", ag->threads[i].cwd);
            break;
        }
    }
    if (title_hint[0] == '\0' || cwd_hint[0] == '\0') {
        for (size_t i = 0u; i < ag->live_subagent_count; i++) {
            if (strcmp(ag->live_subagents[i].id, w->id) == 0) {
                if (title_hint[0] == '\0' && ag->live_subagents[i].title[0] != '\0') {
                    (void)snprintf(title_hint, sizeof(title_hint), "%s", ag->live_subagents[i].title);
                }
                if (cwd_hint[0] == '\0' && ag->live_subagents[i].cwd[0] != '\0') {
                    (void)snprintf(cwd_hint, sizeof(cwd_hint), "%s", ag->live_subagents[i].cwd);
                }
                break;
            }
        }
    }
    for (size_t i = 0u; i < ag->pref_count; i++) {
        if (strcmp(ag->prefs[i].id, w->id) == 0) {
            (void)snprintf(pref_model, sizeof(pref_model), "%s", ag->prefs[i].model);
            (void)snprintf(pref_effort, sizeof(pref_effort), "%s", ag->prefs[i].effort);
            pref_has_effort = ag->prefs[i].has_effort;
            (void)snprintf(pref_perm, sizeof(pref_perm), "%s", ag->prefs[i].permission_mode);
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);

    if (need_catalog) {
        (void)agy_refresh_model_catalog_sync(ag, NULL, NULL);
    }

    /* Collect slash commands outside w->mu to obey strict lock order ag->mu -> w->mu */
    AgyCommand *pub_cmds = NULL;
    size_t pub_cmd_count = 0u;
    agy_collect_commands(ag, cwd_hint, NULL, 0u, &pub_cmds, &pub_cmd_count);

    /* Fast stat-only swarm discovery outside locks (caches parent coord for subagents) */
    char cached_swarm_parent[128] = "";
    bool need_db_swarm = false;
    pthread_mutex_lock(&w->mu);
    (void)snprintf(cached_swarm_parent, sizeof(cached_swarm_parent), "%s", w->swarm_parent_id);
    need_db_swarm = (w->is_subagent && !w->swarm_db_checked);
    pthread_mutex_unlock(&w->mu);

    char resolved_swarm_coord[128] = "";
    bool watch_has_swarm = agy_conv_has_swarm(home_copy, w->id);
    if (!watch_has_swarm && cached_swarm_parent[0] != '\0') {
        watch_has_swarm = agy_conv_has_swarm(home_copy, cached_swarm_parent);
    }
    if (!watch_has_swarm) {
        watch_has_swarm = agy_resolve_swarm_coord(
            ag, home_copy, w->id, need_db_swarm,
            resolved_swarm_coord, sizeof(resolved_swarm_coord)
        );
    }

    char **out_msgs = NULL;
    size_t *out_lens = NULL;
    size_t out_count = 0u;
    size_t out_cap = 0u;

    bool emit_completed = false;
    bool emit_failed = false;
    bool emit_attention = false;
    char ev_title[256] = "";
    char ev_text[320] = "";
    char ev_cwd[PATH_MAX] = "";

    pthread_mutex_lock(&w->mu);
    if (title_hint[0] == '\0' && w->title_hint[0] != '\0') {
        (void)snprintf(title_hint, sizeof(title_hint), "%s", w->title_hint);
    }
    if (cwd_hint[0] == '\0' && w->cwd_hint[0] != '\0') {
        (void)snprintf(cwd_hint, sizeof(cwd_hint), "%s", w->cwd_hint);
    }

    bool prev_running = w->pub_running;
    bool prev_attention = w->attention;
    bool had_snapshot = w->have_snapshot;
    w->dirty_pending = false;

    AgyMeta meta;
    AgyTurn *turns = NULL;
    size_t turn_count = 0u;
    char last_msg[320];
    char last_err[320];
    int req_step = -1;
    char req_method[64];
    char req_cmd[512];

    AgyModelHint model_hint;
    agy_convert_steps_to_view(
        w, title_hint, cwd_hint, pref_model,
        &meta, &turns, &turn_count,
        last_msg, sizeof(last_msg),
        last_err, sizeof(last_err),
        &req_step, req_method, sizeof(req_method),
        req_cmd, sizeof(req_cmd),
        &model_hint
    );

    /* Normalize raw Hub LS model enum (e.g. MODEL_PLACEHOLDER_M535 / unlisted M562) -> canonical slug + effort */
    char prev_stream_model[128];
    char prev_stream_effort[32];
    char app_dir_copy[64];
    AgyTxModelCache tx_cache = w->tx_model_cache;
    (void)snprintf(prev_stream_model, sizeof(prev_stream_model), "%s", w->stream_model);
    (void)snprintf(prev_stream_effort, sizeof(prev_stream_effort), "%s", w->stream_effort);
    (void)snprintf(app_dir_copy, sizeof(app_dir_copy), "%s", w->app_data_dir);
    pthread_mutex_unlock(&w->mu);

    agy_resolve_watch_model(
        ag, home_copy, app_dir_copy, w->id,
        pref_model, pref_effort, pref_has_effort,
        prev_stream_model, prev_stream_effort,
        &model_hint, true, &tx_cache,
        meta.model, sizeof(meta.model),
        meta.effort, sizeof(meta.effort)
    );

    pthread_mutex_lock(&w->mu);
    w->tx_model_cache = tx_cache;
    if (meta.model[0] != '\0') {
        (void)snprintf(w->stream_model, sizeof(w->stream_model), "%s", meta.model);
        (void)snprintf(w->stream_effort, sizeof(w->stream_effort), "%s", meta.effort);
    }
    (void)snprintf(meta.permission_mode, sizeof(meta.permission_mode), "%s",
                   pref_perm[0] ? pref_perm : "default");
    (void)snprintf(meta.mode, sizeof(meta.mode), "live");
    meta.has_swarm = watch_has_swarm;
    if (need_db_swarm) {
        w->swarm_db_checked = true;
    }
    if (resolved_swarm_coord[0] != '\0' && strcmp(resolved_swarm_coord, w->id) != 0) {
        (void)snprintf(w->swarm_parent_id, sizeof(w->swarm_parent_id), "%s", resolved_swarm_coord);
    }
    meta.commands = pub_cmds;
    meta.command_count = pub_cmd_count;
    pub_cmds = NULL;
    pub_cmd_count = 0u;

    w->pending_req_step = req_step;
    (void)snprintf(w->pending_req_method, sizeof(w->pending_req_method), "%s", req_method);
    (void)snprintf(w->pending_req_cmd, sizeof(w->pending_req_cmd), "%s", req_cmd);
    if (last_msg[0] != '\0') {
        (void)snprintf(w->last_assistant_msg, sizeof(w->last_assistant_msg), "%s", last_msg);
    }
    if (last_err[0] != '\0') {
        (void)snprintf(w->last_err_msg, sizeof(w->last_err_msg), "%s", last_err);
    }

    bool now_attention = (meta.request_count > 0u && meta.requests != NULL);
    w->attention = now_attention;
    if (now_attention) {
        (void)snprintf(w->attn_msg, sizeof(w->attn_msg), "%s",
                       meta.requests[0].title ? meta.requests[0].title : "Waiting for input");
    } else {
        w->attn_msg[0] = '\0';
    }
    if (w->is_subagent) {
        const char *as = "idle";
        if (w->running) {
            as = "running";
        } else if (now_attention) {
            as = "waiting";
        } else if (last_err[0] != '\0') {
            as = "error";
        }
        (void)snprintf(meta.agent_state, sizeof(meta.agent_state), "%s", as);
    }

    /* Check event transitions on settled updates.
     * Normal running->idle completions are deferred to agy_refresh_list_sync so
     * effective_running (not_fully_idle, swarm_active, running children) and the
     * continuous-idle settle window always gate "completed" events uniformly. */
    bool watch_became_idle = false;
    if (had_snapshot) {
        if (prev_running && !w->running && !now_attention) {
            if (last_err[0] != '\0') {
                emit_failed = true;
                (void)snprintf(ev_text, sizeof(ev_text), "%s", last_err);
                (void)snprintf(ev_title, sizeof(ev_title), "%s", meta.title);
                (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", meta.cwd);
            } else {
                watch_became_idle = true;
            }
        }
        if (!prev_attention && now_attention) {
            emit_attention = true;
            (void)snprintf(ev_title, sizeof(ev_title), "%s", meta.title);
            (void)snprintf(ev_text, sizeof(ev_text), "%s", w->attn_msg);
            (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", meta.cwd);
        }
    }

    /* Build full open snapshot and cache for new subscribers */
    yyjson_mut_doc *odoc = yyjson_mut_doc_new(NULL);
    char *open_json = NULL;
    size_t open_len = 0u;
    if (odoc) {
        yyjson_mut_val *oroot = yyjson_mut_obj(odoc);
        yyjson_mut_doc_set_root(odoc, oroot);
        yyjson_mut_obj_add_str(odoc, oroot, "t", "open");
        yyjson_mut_obj_add_str(odoc, oroot, "provider", "antigravity");
        yyjson_mut_obj_add_strcpy(odoc, oroot, "id", w->id);
        yyjson_mut_obj_add_val(odoc, oroot, "meta", agy_meta_to_json(odoc, &meta));
        yyjson_mut_val *tarr = yyjson_mut_arr(odoc);
        for (size_t i = 0u; i < turn_count; i++) {
            yyjson_mut_arr_add_val(tarr, agy_turn_to_json(odoc, &turns[i]));
        }
        yyjson_mut_obj_add_val(odoc, oroot, "turns", tarr);
        yyjson_mut_obj_add_bool(odoc, oroot, "hasMore", meta.has_older);
        if (is_more) {
            yyjson_mut_obj_add_bool(odoc, oroot, "more", true);
        }
        open_json = yyjson_mut_to_str(odoc, &open_len);
        yyjson_mut_doc_free(odoc);
    }

    /* Serialize meta for change detection */
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    char *meta_only = NULL;
    if (mdoc) {
        yyjson_mut_doc_set_root(mdoc, agy_meta_to_json(mdoc, &meta));
        meta_only = yyjson_mut_to_str(mdoc, NULL);
        yyjson_mut_doc_free(mdoc);
    }

    /* Determine whether we can emit fine-grained turn/head/item/meta deltas */
    bool prefix_ok = (!force_open && !is_more && had_snapshot && w->pub_turn_count <= turn_count);
    if (prefix_ok) {
        for (size_t i = 0u; i < w->pub_turn_count; i++) {
            if (!w->pub_turns[i].key || !turns[i].key ||
                strcmp(w->pub_turns[i].key, turns[i].key) != 0) {
                prefix_ok = false;
                break;
            }
        }
    }

    /* Prepare next pub_turns table */
    AgyPubTurn *next_pub = NULL;
    if (turn_count > 0u) {
        next_pub = (AgyPubTurn *)calloc(turn_count, sizeof(AgyPubTurn));
        if (next_pub) {
            for (size_t i = 0u; i < turn_count; i++) {
                next_pub[i].key = agy_strdup(turns[i].key);
                next_pub[i].head_json = agy_serialize_head_sig(&turns[i]);
                next_pub[i].item_count = turns[i].item_count;
                if (turns[i].item_count > 0u) {
                    next_pub[i].item_jsons = (char **)calloc(turns[i].item_count, sizeof(char *));
                    if (next_pub[i].item_jsons) {
                        for (size_t j = 0u; j < turns[i].item_count; j++) {
                            next_pub[i].item_jsons[j] = agy_serialize_item(&turns[i].items[j]);
                        }
                    }
                }
            }
        }
    }

    /* Helper macro to queue outbound broadcast string */
    #define AGY_QUEUE_MSG(STR, LEN) \
        do { \
            if ((STR) && (LEN) > 0u) { \
                if (out_count == out_cap) { \
                    size_t ncap_ = out_cap > 0u ? out_cap * 2u : 8u; \
                    char **gm_ = (char **)realloc(out_msgs, ncap_ * sizeof(char *)); \
                    size_t *gl_ = (size_t *)realloc(out_lens, ncap_ * sizeof(size_t)); \
                    if (gm_ && gl_) { \
                        out_msgs = gm_; \
                        out_lens = gl_; \
                        out_cap = ncap_; \
                    } else { \
                        if (gm_) out_msgs = gm_; \
                        if (gl_) out_lens = gl_; \
                        free((STR)); \
                        break; \
                    } \
                } \
                out_msgs[out_count] = (STR); \
                out_lens[out_count] = (LEN); \
                out_count++; \
            } else { \
                free((STR)); \
            } \
        } while (0)

    if (!prefix_ok || !next_pub) {
        bool open_changed = (open_json != NULL) &&
            (force_open || is_more || !w->last_open_json ||
             w->last_open_len != open_len || memcmp(w->last_open_json, open_json, open_len) != 0);
        if (open_changed && open_json) {
            char *dup = agy_strdup_n(open_json, open_len);
            AGY_QUEUE_MSG(dup, open_len);
        }
    } else {
        for (size_t i = 0u; i < turn_count; i++) {
            bool is_new_turn = (i >= w->pub_turn_count);
            bool items_shrunk = (!is_new_turn && turns[i].item_count < w->pub_turns[i].item_count);
            if (is_new_turn || items_shrunk) {
                yyjson_mut_doc *tdoc = yyjson_mut_doc_new(NULL);
                if (tdoc) {
                    yyjson_mut_val *tr = yyjson_mut_obj(tdoc);
                    yyjson_mut_doc_set_root(tdoc, tr);
                    yyjson_mut_obj_add_str(tdoc, tr, "t", "turn");
                    yyjson_mut_obj_add_str(tdoc, tr, "provider", "antigravity");
                    yyjson_mut_obj_add_strcpy(tdoc, tr, "id", w->id);
                    yyjson_mut_obj_add_val(tdoc, tr, "turn", agy_turn_to_json(tdoc, &turns[i]));
                    size_t tlen = 0u;
                    char *ts = yyjson_mut_to_str(tdoc, &tlen);
                    yyjson_mut_doc_free(tdoc);
                    AGY_QUEUE_MSG(ts, tlen);
                }
            } else {
                const char *old_h = w->pub_turns[i].head_json ? w->pub_turns[i].head_json : "";
                const char *new_h = next_pub[i].head_json ? next_pub[i].head_json : "";
                if (strcmp(old_h, new_h) != 0) {
                    yyjson_mut_doc *hdoc = yyjson_mut_doc_new(NULL);
                    if (hdoc) {
                        yyjson_mut_val *hr = yyjson_mut_obj(hdoc);
                        yyjson_mut_doc_set_root(hdoc, hr);
                        yyjson_mut_obj_add_str(hdoc, hr, "t", "head");
                        yyjson_mut_obj_add_str(hdoc, hr, "provider", "antigravity");
                        yyjson_mut_obj_add_strcpy(hdoc, hr, "id", w->id);
                        yyjson_mut_obj_add_strcpy(hdoc, hr, "key", turns[i].key ? turns[i].key : "");
                        yyjson_mut_obj_add_strcpy(hdoc, hr, "status", turns[i].status ? turns[i].status : "");
                        yyjson_mut_obj_add_sint(hdoc, hr, "durationMs", turns[i].duration_ms);
                        if (turns[i].error && turns[i].error[0] != '\0') {
                            yyjson_mut_obj_add_strcpy(hdoc, hr, "error", turns[i].error);
                        }
                        size_t hlen = 0u;
                        char *hs = yyjson_mut_to_str(hdoc, &hlen);
                        yyjson_mut_doc_free(hdoc);
                        AGY_QUEUE_MSG(hs, hlen);
                    }
                }
                for (size_t j = 0u; j < turns[i].item_count; j++) {
                    const char *old_ij = (j < w->pub_turns[i].item_count && w->pub_turns[i].item_jsons)
                        ? w->pub_turns[i].item_jsons[j] : NULL;
                    const char *new_ij = next_pub[i].item_jsons ? next_pub[i].item_jsons[j] : NULL;
                    if (!old_ij || !new_ij || strcmp(old_ij, new_ij) != 0) {
                        yyjson_mut_doc *idoc = yyjson_mut_doc_new(NULL);
                        if (idoc) {
                            yyjson_mut_val *ir = yyjson_mut_obj(idoc);
                            yyjson_mut_doc_set_root(idoc, ir);
                            yyjson_mut_obj_add_str(idoc, ir, "t", "item");
                            yyjson_mut_obj_add_str(idoc, ir, "provider", "antigravity");
                            yyjson_mut_obj_add_strcpy(idoc, ir, "id", w->id);
                            yyjson_mut_obj_add_strcpy(idoc, ir, "key", turns[i].key ? turns[i].key : "");
                            yyjson_mut_obj_add_uint(idoc, ir, "idx", (uint64_t)j);
                            yyjson_mut_obj_add_val(idoc, ir, "item", agy_item_to_json(idoc, &turns[i].items[j]));
                            size_t ilen = 0u;
                            char *is = yyjson_mut_to_str(idoc, &ilen);
                            yyjson_mut_doc_free(idoc);
                            AGY_QUEUE_MSG(is, ilen);
                        }
                    }
                }
            }
        }
        if (meta_only && (!w->last_meta_json || strcmp(w->last_meta_json, meta_only) != 0)) {
            yyjson_mut_doc *wdoc = yyjson_mut_doc_new(NULL);
            if (wdoc) {
                yyjson_mut_val *wr = yyjson_mut_obj(wdoc);
                yyjson_mut_doc_set_root(wdoc, wr);
                yyjson_mut_obj_add_str(wdoc, wr, "t", "meta");
                yyjson_mut_obj_add_str(wdoc, wr, "provider", "antigravity");
                yyjson_mut_obj_add_strcpy(wdoc, wr, "id", w->id);
                yyjson_mut_obj_add_val(wdoc, wr, "meta", agy_meta_to_json(wdoc, &meta));
                size_t mlen = 0u;
                char *ms = yyjson_mut_to_str(wdoc, &mlen);
                yyjson_mut_doc_free(wdoc);
                AGY_QUEUE_MSG(ms, mlen);
            }
        }
    }

    #undef AGY_QUEUE_MSG

    /* Update cached watch snapshots */
    agy_pub_turns_free(w->pub_turns, w->pub_turn_count);
    w->pub_turns = next_pub;
    w->pub_turn_count = next_pub ? turn_count : 0u;
    if (open_json) {
        free(w->last_open_json);
        w->last_open_json = open_json;
        w->last_open_len = open_len;
    }
    if (meta_only) {
        free(w->last_meta_json);
        w->last_meta_json = meta_only;
    }
    w->last_flush_ms = monotonic_ms();
    w->pub_running = w->running;
    w->have_snapshot = true;
    bool now_running = w->running;
    bool is_sub = w->is_subagent;
    char watch_id[128];
    (void)snprintf(watch_id, sizeof(watch_id), "%s", w->id);

    pthread_mutex_unlock(&w->mu);

    agy_meta_free(&meta);
    for (size_t i = 0u; i < turn_count; i++) {
        agy_turn_free(&turns[i]);
    }
    free(turns);

    /* Sync prev_states and running_count under ag->mu so poller never duplicates/conflicts events */
    bool run_count_changed = false;
    pthread_mutex_lock(&ag->mu);
    if (!is_sub && agy_is_subagent_id_locked(ag, watch_id)) {
        is_sub = true;
    }
    for (size_t i = 0u; i < ag->thread_count; i++) {
        if (strcmp(ag->threads[i].id, watch_id) == 0) {
            bool keep_eff_running = now_running || ag->threads[i].swarm_active || ag->threads[i].not_fully_idle;
            ag->threads[i].running = keep_eff_running && !now_attention;
            ag->threads[i].attention = now_attention;
            if (watch_has_swarm) {
                ag->threads[i].has_swarm = true;
            }
            break;
        }
    }
    if (!is_sub) {
        if (emit_failed) {
            agy_prev_state_sync_locked(ag, watch_id, true, false, false, false);
        }
        if (emit_attention) {
            bool prev_was_attn = false;
            for (size_t pi = 0u; pi < ag->prev_count; pi++) {
                if (strcmp(ag->prev_states[pi].id, watch_id) == 0) {
                    prev_was_attn = ag->prev_states[pi].attention;
                    break;
                }
            }
            if (prev_was_attn) {
                emit_attention = false;
            }
            agy_prev_state_sync_locked(ag, watch_id, true, false, true, true);
        } else if (had_snapshot && prev_attention && !now_attention) {
            agy_prev_state_sync_locked(ag, watch_id, false, false, true, false);
        }
    } else {
        emit_completed = false;
        emit_failed = false;
        emit_attention = false;
        watch_became_idle = false;
    }
    run_count_changed = agy_update_running_count_locked(ag);
    pthread_mutex_unlock(&ag->mu);

    if (run_count_changed && ag->hub) {
        hub_notify_activity(ag->hub);
    }

    for (size_t i = 0u; i < out_count; i++) {
        if (ag->hub) {
            hub_broadcast_thread(ag->hub, "antigravity", watch_id, out_msgs[i], out_lens[i]);
        }
        free(out_msgs[i]);
    }
    free(out_msgs);
    free(out_lens);

    if (watch_became_idle) {
        agy_wake_signal(ag->wake_pipe[1]);
    }
    if (emit_completed) {
        agy_broadcast_event(ag, watch_id, "completed", ev_title, ev_text, ev_cwd);
    } else if (emit_failed) {
        agy_broadcast_event(ag, watch_id, "failed", ev_title, ev_text, ev_cwd);
    }
    if (emit_attention) {
        agy_broadcast_event(ag, watch_id, "attention", ev_title, ev_text, ev_cwd);
    }
}

/* --- StreamAgentStateUpdates frame handler & worker thread --- */

static bool agy_on_stream_frame(void *ctx, uint8_t flags, const char *json_payload, size_t json_len) {
    AgyWatch *w = (AgyWatch *)ctx;
    if (!w || atomic_load_explicit(&w->stop, memory_order_acquire) ||
        atomic_load_explicit(&w->ag->stopping, memory_order_acquire)) {
        return false;
    }
    if (flags == AGY_FRAME_IDLE_TICK) {
        bool flush_now = false;
        pthread_mutex_lock(&w->mu);
        if (w->dirty_pending && monotonic_ms() - w->last_flush_ms >= AGY_FLUSH_THROTTLE_MS) {
            flush_now = true;
        }
        pthread_mutex_unlock(&w->mu);
        if (flush_now) {
            agy_watch_publish(w, false, false);
        }
        return true;
    }
    if (flags == 2u) {
        /* End-of-stream trailer frame; flush any pending trailing update first */
        bool flush_now = false;
        pthread_mutex_lock(&w->mu);
        flush_now = w->dirty_pending;
        pthread_mutex_unlock(&w->mu);
        if (flush_now) {
            agy_watch_publish(w, false, false);
        }
        return false;
    }
    if (flags != 0u || !json_payload || json_len == 0u) {
        return true;
    }

    yyjson_doc *doc = yyjson_read(json_payload, json_len, 0);
    if (!doc) {
        return true;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *upd = yyjson_obj_get(root, "update");
    if (!yyjson_is_obj(upd)) {
        yyjson_doc_free(doc);
        return true;
    }

    bool status_changed = false;
    bool first_frame = false;
    bool throttle_ok = false;

    pthread_mutex_lock(&w->mu);
    first_frame = !w->have_snapshot;

    const char *traj_id = agy_jstr(upd, "trajectoryId");
    if (traj_id[0] != '\0') {
        (void)snprintf(w->trajectory_id, sizeof(w->trajectory_id), "%s", traj_id);
    }

    const char *st_str = agy_jstr(upd, "status");
    const char *ex_str = agy_jstr(upd, "executableStatus");
    bool run_changed = false;
    w->running = agy_stream_update_running_state(w->running, st_str, ex_str, &run_changed);
    if (run_changed) {
        status_changed = true;
    }

    yyjson_val *cwu = yyjson_obj_get(upd, "contextWindowUsage");
    if (yyjson_is_obj(cwu)) {
        int64_t used = agy_jint(cwu, "estimatedTokensUsed", -1);
        int64_t maxt = agy_jint(cwu, "maxContextTokens", -1);
        if (used >= 0) {
            w->ctx_used = used;
        }
        if (maxt > 0) {
            w->ctx_max = maxt;
        }
    }

    yyjson_val *mtu = yyjson_obj_get(upd, "mainTrajectoryUpdate");
    yyjson_val *su = yyjson_obj_get(mtu, "stepsUpdate");
    if (yyjson_is_obj(su)) {
        int64_t total_len = agy_jint(su, "totalLength", -1);
        if (total_len >= 0 && total_len <= INT_MAX) {
            w->total_steps = (int)total_len;
        }
        yyjson_val *pb = yyjson_obj_get(su, "pageBounds");
        int base_idx = (int)agy_jint(pb, "startIndex", (int64_t)w->window_start);
        if (first_frame && base_idx >= 0 && base_idx < w->window_start) {
            w->window_start = base_idx;
        }

        yyjson_val *indices = yyjson_obj_get(su, "indices");
        yyjson_val *steps = yyjson_obj_get(su, "steps");
        if (yyjson_is_arr(steps)) {
            size_t sn = yyjson_arr_size(steps);
            bool has_indices = yyjson_is_arr(indices) && yyjson_arr_size(indices) == sn;
            for (size_t i = 0u; i < sn; i++) {
                yyjson_val *sv = yyjson_arr_get(steps, i);
                int sidx = base_idx + (int)i;
                if (has_indices) {
                    yyjson_val *iv = yyjson_arr_get(indices, i);
                    if (yyjson_is_int(iv)) {
                        sidx = (int)yyjson_get_sint(iv);
                    }
                }
                if (sidx >= w->window_start) {
                    agy_watch_upsert_step_locked(w, sidx, sv);
                    if (strcmp(agy_jstr(sv, "type"), "CORTEX_STEP_TYPE_USER_INPUT") == 0) {
                        status_changed = true;
                        /* Prune any optimistic pending send once the real USER_INPUT step commits */
                        if (w->pending_send_count > 0u) {
                            StrBuf chk;
                            strbuf_init(&chk);
                            agy_extract_user_input_text(yyjson_obj_get(sv, "userInput"), &chk);
                            for (size_t pi = 0u; pi < w->pending_send_count; pi++) {
                                if (sidx >= w->pending_sends[pi].min_step_index &&
                                    agy_text_matches_pending(chk.data ? chk.data : "", &w->pending_sends[pi])) {
                                    agy_pending_send_free(&w->pending_sends[pi]);
                                    if (pi + 1u < w->pending_send_count) {
                                        memmove(&w->pending_sends[pi], &w->pending_sends[pi + 1u],
                                                (w->pending_send_count - pi - 1u) * sizeof(AgyPendingSend));
                                    }
                                    w->pending_send_count--;
                                    break;
                                }
                            }
                            strbuf_free(&chk);
                        }
                    }
                }
            }
        }
    }

    yyjson_val *qsu = yyjson_obj_get(mtu, "queuedStepsUpdate");
    if (yyjson_is_obj(qsu)) {
        int64_t qlen = agy_jint(qsu, "totalLength", -1);
        yyjson_val *qsteps = yyjson_obj_get(qsu, "steps");
        yyjson_val *qindices = yyjson_obj_get(qsu, "indices");
        if (qlen == 0) {
            if (w->queued_step_count > 0u) {
                agy_watch_free_queued_steps(w);
                status_changed = true;
            }
        } else if (yyjson_is_arr(qsteps)) {
            if (qlen >= 0 && (size_t)qlen < w->queued_step_count) {
                for (size_t qi = (size_t)qlen; qi < w->queued_step_count; qi++) {
                    free(w->queued_steps[qi].raw_json);
                }
                w->queued_step_count = (size_t)qlen;
            }
            size_t qn = yyjson_arr_size(qsteps);
            bool has_qi = yyjson_is_arr(qindices) && yyjson_arr_size(qindices) == qn;
            for (size_t qi = 0u; qi < qn; qi++) {
                yyjson_val *qsv = yyjson_arr_get(qsteps, qi);
                int qidx = (int)qi;
                if (has_qi) {
                    yyjson_val *qiv = yyjson_arr_get(qindices, qi);
                    if (yyjson_is_int(qiv)) {
                        qidx = (int)yyjson_get_sint(qiv);
                    }
                }
                if (qidx < 0 || !yyjson_is_obj(qsv)) continue;
                size_t qjlen = 0u;
                char *qjstr = yyjson_val_write(qsv, 0, &qjlen);
                if (!qjstr) continue;
                bool updated_q = false;
                for (size_t ej = 0u; ej < w->queued_step_count; ej++) {
                    if (w->queued_steps[ej].index == qidx) {
                        free(w->queued_steps[ej].raw_json);
                        w->queued_steps[ej].raw_json = qjstr;
                        w->queued_steps[ej].raw_len = qjlen;
                        updated_q = true;
                        break;
                    }
                }
                if (!updated_q) {
                    if (w->queued_step_count == w->queued_step_cap) {
                        size_t ncap = w->queued_step_cap > 0u ? w->queued_step_cap * 2u : 4u;
                        AgyStoredStep *g = (AgyStoredStep *)realloc(w->queued_steps, ncap * sizeof(*w->queued_steps));
                        if (!g) { free(qjstr); continue; }
                        w->queued_steps = g;
                        w->queued_step_cap = ncap;
                    }
                    w->queued_steps[w->queued_step_count].index = qidx;
                    w->queued_steps[w->queued_step_count].raw_json = qjstr;
                    w->queued_steps[w->queued_step_count].raw_len = qjlen;
                    w->queued_step_count++;
                }
            }
            status_changed = true;
        }
    }

    uint64_t now_ms = monotonic_ms();
    throttle_ok = (now_ms - w->last_flush_ms >= AGY_FLUSH_THROTTLE_MS) || !w->running;
    if (!first_frame && !status_changed && !throttle_ok) {
        w->dirty_pending = true;
    }
    pthread_mutex_unlock(&w->mu);

    yyjson_doc_free(doc);

    if (first_frame || status_changed || throttle_ok) {
        agy_watch_publish(w, first_frame, false);
    }
    if (status_changed) {
        agy_wake_signal(w->ag->wake_pipe[1]);
    }
    return true;
}

static bool agy_sleep_interruptible(int wake_fd, const atomic_bool *stop1, const atomic_bool *stop2, int ms) {
    uint64_t deadline = monotonic_ms() + (uint64_t)ms;
    for (;;) {
        if ((stop1 && atomic_load_explicit(stop1, memory_order_acquire)) ||
            (stop2 && atomic_load_explicit(stop2, memory_order_acquire))) {
            return false;
        }
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            return false;
        }
        uint64_t rem = deadline - now;
        int wait_ms = rem > 1000u ? 1000 : (int)rem;
        struct pollfd pfd;
        pfd.fd = wake_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (wake_fd >= 0) {
            int prc = poll(&pfd, 1, wait_ms);
            if (prc > 0 && (pfd.revents & POLLIN) != 0) {
                agy_wake_drain(wake_fd);
                return true;
            }
        } else {
            struct timespec ts;
            ts.tv_sec = wait_ms / 1000;
            ts.tv_nsec = (long)(wait_ms % 1000) * 1000000L;
            (void)nanosleep(&ts, NULL);
        }
    }
}

static void agy_watch_prefetch_steps_fast(AgyWatch *w, const AgyDaemonInfo *snap) {
    if (!w || !snap) {
        return;
    }
    char conv_id[128];
    int start_idx = 0;
    int win_sz = AGY_DEFAULT_STEP_WINDOW;
    pthread_mutex_lock(&w->mu);
    if (w->have_snapshot) {
        pthread_mutex_unlock(&w->mu);
        return;
    }
    (void)snprintf(conv_id, sizeof(conv_id), "%s", w->id);
    win_sz = w->window_size > 0 ? w->window_size : AGY_DEFAULT_STEP_WINDOW;
    if (w->total_steps > 0) {
        start_idx = w->window_start > 0 ? w->window_start : 0;
    }
    pthread_mutex_unlock(&w->mu);

    yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
    if (!rdoc) {
        return;
    }
    yyjson_mut_val *rroot = yyjson_mut_obj(rdoc);
    yyjson_mut_doc_set_root(rdoc, rroot);
    yyjson_mut_obj_add_strcpy(rdoc, rroot, "cascadeId", conv_id);
    yyjson_mut_obj_add_int(rdoc, rroot, "stepOffset", start_idx);
    yyjson_mut_obj_add_str(rdoc, rroot, "verbosity", "CLIENT_TRAJECTORY_VERBOSITY_PROD_UI");
    size_t req_len = 0u;
    char *req_json = yyjson_mut_to_str(rdoc, &req_len);
    yyjson_mut_doc_free(rdoc);
    if (!req_json) {
        return;
    }

    AgyRpcResponse resp;
    memset(&resp, 0, sizeof(resp));
    RelayStatus st = agy_rpc_unary(
        snap, AGY_SVC_LS, "GetCascadeTrajectorySteps", AGY_HDR_LS_CSRF,
        req_json, req_len, 2500, w->wake_pipe[0], &w->stop, &resp
    );
    free(req_json);

    if (st == STATUS_OK && resp.body && resp.body_len > 0u) {
        yyjson_doc *doc = yyjson_read(resp.body, resp.body_len, 0);
        if (doc) {
            yyjson_val *steps = yyjson_obj_get(yyjson_doc_get_root(doc), "steps");
            if (yyjson_is_arr(steps)) {
                size_t sn = yyjson_arr_size(steps);
                if (sn > 0u) {
                    pthread_mutex_lock(&w->mu);
                    if (!w->have_snapshot) {
                        int end_seen = start_idx + (int)sn;
                        if (end_seen > w->total_steps) {
                            w->total_steps = end_seen;
                        }
                        size_t slice_from = 0u;
                        if (sn > (size_t)win_sz) {
                            slice_from = sn - (size_t)win_sz;
                            w->window_start = start_idx + (int)slice_from;
                        }
                        bool saw_running = false;
                        for (size_t i = slice_from; i < sn; i++) {
                            yyjson_val *sv = yyjson_arr_get(steps, i);
                            const char *sstat = agy_jstr(sv, "status");
                            if (strcmp(sstat, "CORTEX_STEP_STATUS_RUNNING") == 0) {
                                saw_running = true;
                            }
                            agy_watch_upsert_step_locked(w, start_idx + (int)i, sv);
                        }
                        if (saw_running) {
                            w->running = true;
                        }
                    }
                    pthread_mutex_unlock(&w->mu);
                    agy_watch_publish(w, true, false);
                }
            }
            yyjson_doc_free(doc);
        }
    }
    agy_rpc_response_free(&resp);
}

static void *agy_watch_thread_main(void *arg) {
    AgyWatch *w = (AgyWatch *)arg;
    AntigravityManager *ag = w->ag;
    int backoff_ms = 300;

    while (!atomic_load_explicit(&w->stop, memory_order_acquire) &&
           !atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        AgyDaemonInfo snap;
        memset(&snap, 0, sizeof(snap));
        if (!agy_snapshot_daemon(ag, &snap)) {
            if (!agy_rediscover_daemon(ag, 400) || !agy_snapshot_daemon(ag, &snap)) {
                agy_sleep_interruptible(w->wake_pipe[0], &w->stop, &ag->stopping, backoff_ms);
                if (backoff_ms < 5000) {
                    backoff_ms = backoff_ms * 2;
                    if (backoff_ms > 5000) {
                        backoff_ms = 5000;
                    }
                }
                continue;
            }
        }

        /* Fast ~25 ms initial snapshot via GetCascadeTrajectorySteps before opening multi-MB live stream */
        agy_watch_prefetch_steps_fast(w, &snap);

        /* Build StreamAgentStateUpdates request with unbounded forward endIndexExclusive so new messages stream immediately */
        int start_idx = 0;
        pthread_mutex_lock(&w->mu);
        if (w->total_steps > 0) {
            start_idx = w->window_start;
            if (start_idx < 0) {
                start_idx = 0;
            }
        }
        char conv_id[128];
        (void)snprintf(conv_id, sizeof(conv_id), "%s", w->id);
        pthread_mutex_unlock(&w->mu);

        char uuid_buf[37];
        random_uuid(uuid_buf);
        char sub_id[64];
        (void)snprintf(sub_id, sizeof(sub_id), "fastcontrol-%s", uuid_buf);

        yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
        char *req_json = NULL;
        size_t req_len = 0u;
        if (rdoc) {
            yyjson_mut_val *rroot = yyjson_mut_obj(rdoc);
            yyjson_mut_doc_set_root(rdoc, rroot);
            yyjson_mut_obj_add_strcpy(rdoc, rroot, "conversationId", conv_id);
            yyjson_mut_obj_add_strcpy(rdoc, rroot, "subscriberId", sub_id);
            yyjson_mut_val *bounds = yyjson_mut_obj(rdoc);
            yyjson_mut_obj_add_int(rdoc, bounds, "startIndex", start_idx);
            yyjson_mut_obj_add_int(rdoc, bounds, "endIndexExclusive", 2147483647);
            yyjson_mut_obj_add_val(rdoc, rroot, "initialStepsPageBounds", bounds);
            req_json = yyjson_mut_to_str(rdoc, &req_len);
            yyjson_mut_doc_free(rdoc);
        }

        if (!req_json) {
            agy_daemon_info_clear(&snap);
            agy_sleep_interruptible(w->wake_pipe[0], &w->stop, &ag->stopping, 500);
            continue;
        }

        int http_status = 0;
        char err_buf[256];
        uint64_t started_ms = monotonic_ms();
        RelayStatus st = agy_rpc_stream(
            &snap, AGY_SVC_LS, "StreamAgentStateUpdates", AGY_HDR_LS_CSRF,
            req_json, req_len, 5000, w->wake_pipe[0], &w->stop,
            agy_on_stream_frame, w, &http_status, err_buf, sizeof(err_buf)
        );
        free(req_json);

        pid_t used_pid = snap.pid;
        uint16_t used_port = snap.http_port;
        agy_daemon_info_clear(&snap);

        if (atomic_load_explicit(&w->stop, memory_order_acquire) ||
            atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
            break;
        }

        /* Reset backoff if stream stayed healthy for >= 5s */
        if (monotonic_ms() - started_ms >= 5000u) {
            backoff_ms = 300;
        }

        /* Re-discover daemon on transport error, EOF, or 401/403 */
        if (st == STATUS_ERR_IO || st == STATUS_ERR_AUTH || http_status == 401 || http_status == 403) {
            agy_invalidate_daemon_if_match(ag, used_pid, used_port);
            (void)agy_rediscover_daemon(ag, 400);
        }

        agy_sleep_interruptible(w->wake_pipe[0], &w->stop, &ag->stopping, backoff_ms);
        if (backoff_ms < 5000) {
            backoff_ms *= 2;
            if (backoff_ms > 5000) {
                backoff_ms = 5000;
            }
        }
    }
    return NULL;
}

/* --- Background list poller (GetAllCascadeTrajectories + ListConversations) --- */

static int agy_thread_cmp(const void *a, const void *b) {
    const AgyThread *ta = (const AgyThread *)a;
    const AgyThread *tb = (const AgyThread *)b;
    if (ta->pinned != tb->pinned) {
        return ta->pinned ? -1 : 1;
    }
    if (ta->recency_ms != tb->recency_ms) {
        return ta->recency_ms > tb->recency_ms ? -1 : 1;
    }
    return strcmp(ta->id, tb->id);
}

static AgyThread *agy_find_or_add_thread(AgyThread **arr, size_t *count, size_t *cap, const char *id) {
    for (size_t i = 0u; i < *count; i++) {
        if (strcmp((*arr)[i].id, id) == 0) {
            return &(*arr)[i];
        }
    }
    if (*count >= AGY_MAX_THREADS) {
        return NULL;
    }
    if (*count == *cap) {
        size_t ncap = *cap > 0u ? *cap * 2u : 64u;
        AgyThread *grown = (AgyThread *)realloc(*arr, ncap * sizeof(AgyThread));
        if (!grown) {
            return NULL;
        }
        *arr = grown;
        *cap = ncap;
    }
    AgyThread *t = &(*arr)[(*count)++];
    memset(t, 0, sizeof(*t));
    (void)snprintf(t->id, sizeof(t->id), "%s", id);
    return t;
}

static uint64_t agy_fnv64(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    if (!s) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static void agy_make_group_id(const char *cwd, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) return;
    if (!cwd || cwd[0] == '\0') {
        out[0] = '\0';
        return;
    }
    (void)snprintf(out, out_cap, "antigravity:%016llx:project",
                   (unsigned long long)agy_fnv64(cwd));
}

static const char *agy_path_basename(const char *cwd) {
    if (!cwd || cwd[0] == '\0') return "Workspace";
    size_t len = strlen(cwd);
    while (len > 1u && cwd[len - 1u] == '/') len--;
    const char *slash = NULL;
    for (size_t i = 0u; i < len; i++) {
        if (cwd[i] == '/') slash = cwd + i;
    }
    if (slash && slash[1] != '\0') return slash + 1;
    return cwd;
}

static void agy_append_thread_json(yyjson_mut_doc *doc, yyjson_mut_val *arr, const AgyThread *t) {
    yyjson_mut_val *to = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, to, "provider", "antigravity");
    yyjson_mut_obj_add_strcpy(doc, to, "id", t->id);
    yyjson_mut_obj_add_strcpy(doc, to, "title", t->title);
    yyjson_mut_obj_add_strcpy(doc, to, "preview", t->preview);
    yyjson_mut_obj_add_strcpy(doc, to, "cwd", t->cwd);
    yyjson_mut_obj_add_str(doc, to, "source", "antigravity-hub");
    yyjson_mut_obj_add_str(doc, to, "origin", t->is_cli ? "cli" : "app");
    yyjson_mut_obj_add_sint(doc, to, "recency", t->recency_ms);
    yyjson_mut_obj_add_bool(doc, to, "active", t->active);
    yyjson_mut_obj_add_bool(doc, to, "live", true);
    yyjson_mut_obj_add_bool(doc, to, "running", t->running);
    yyjson_mut_obj_add_int(doc, to, "subagentCount", t->subagent_count);
    if (t->model[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, to, "model", t->model);
    }
    if (t->cwd[0] != '\0') {
        char gid[80];
        agy_make_group_id(t->cwd, gid, sizeof(gid));
        yyjson_mut_val *gids = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_strcpy(doc, gids, gid);
        yyjson_mut_obj_add_val(doc, to, "groupIds", gids);
    }
    if (t->attention) {
        yyjson_mut_obj_add_bool(doc, to, "attention", true);
    }
    if (t->pinned) {
        yyjson_mut_obj_add_bool(doc, to, "pinned", true);
    }
    if (t->has_swarm) {
        yyjson_mut_obj_add_bool(doc, to, "hasSwarm", true);
        yyjson_mut_obj_add_bool(doc, to, "swarmActive", t->swarm_active);
        yyjson_mut_obj_add_int(doc, to, "swarmWorking", t->swarm_working);
        yyjson_mut_obj_add_int(doc, to, "swarmTotal", t->swarm_total);
    }
    if (t->subagent) {
        yyjson_mut_obj_add_bool(doc, to, "subagent", true);
        yyjson_mut_obj_add_strcpy(doc, to, "parentId", t->parent_id);
    }
    if (t->project_id[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, to, "projectId", t->project_id);
    }
    yyjson_mut_arr_add_val(arr, to);
}

static bool agy_str_set_add(char ***arr, size_t *count, size_t *cap, const char *s) {
    if (!arr || !count || !cap || !s || s[0] == '\0') {
        return false;
    }
    if (*arr) {
        for (size_t i = 0u; i < *count; i++) {
            if ((*arr)[i] && strcmp((*arr)[i], s) == 0) {
                return false;
            }
        }
    }
    if (!*arr || *count >= *cap) {
        size_t ncap = *cap > 0u ? *cap * 2u : 64u;
        if (ncap <= *count) {
            ncap = *count + 64u;
        }
        char **grown = (char **)realloc(*arr, ncap * sizeof(char *));
        if (!grown) {
            return false;
        }
        *arr = grown;
        *cap = ncap;
    }
    char *copy = agy_strdup(s);
    if (!copy) {
        return false;
    }
    (*arr)[(*count)++] = copy;
    return true;
}

static void agy_str_set_free(char **arr, size_t count) {
    for (size_t i = 0u; i < count; i++) {
        free(arr[i]);
    }
    free(arr);
}

static bool agy_str_set_has(char *const *arr, size_t count, const char *s) {
    if (!arr || !s || s[0] == '\0') {
        return false;
    }
    for (size_t i = 0u; i < count; i++) {
        if (arr[i] && strcmp(arr[i], s) == 0) {
            return true;
        }
    }
    return false;
}

static uint64_t agy_fnv1a64(const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0u; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void agy_stat_summaries_db_dir(
    const char *home_dir,
    const char *app_dir,
    bool *out_exists,
    int64_t *db_sec,
    int64_t *db_nsec,
    int64_t *db_sz,
    int64_t *wal_sec,
    int64_t *wal_nsec,
    int64_t *wal_sz
) {
    char db_path[PATH_MAX];
    char wal_path[PATH_MAX];
    (void)snprintf(db_path, sizeof(db_path), "%s/.gemini/%s/conversation_summaries.db", home_dir, app_dir);
    (void)snprintf(wal_path, sizeof(wal_path), "%s/.gemini/%s/conversation_summaries.db-wal", home_dir, app_dir);
    struct stat st;
    if (stat(db_path, &st) == 0 && S_ISREG(st.st_mode)) {
        *out_exists = true;
        *db_sec = STAT_MTIME_SEC(st);
        *db_nsec = STAT_MTIME_NSEC(st);
        *db_sz = (int64_t)st.st_size;
    } else {
        *out_exists = false;
        *db_sec = 0;
        *db_nsec = 0;
        *db_sz = 0;
    }
    if (stat(wal_path, &st) == 0 && S_ISREG(st.st_mode)) {
        *wal_sec = STAT_MTIME_SEC(st);
        *wal_nsec = STAT_MTIME_NSEC(st);
        *wal_sz = (int64_t)st.st_size;
    } else {
        *wal_sec = 0;
        *wal_nsec = 0;
        *wal_sz = 0;
    }
}

static bool agy_db_stamp_changed(const AntigravityManager *ag) {
    bool dex = false, cex = false;
    int64_t ds = 0, dn = 0, dz = 0, ws = 0, wn = 0, wz = 0;
    int64_t cds = 0, cdn = 0, cdz = 0, cws = 0, cwn = 0, cwz = 0;
    agy_stat_summaries_db_dir(ag->home_dir, "antigravity", &dex, &ds, &dn, &dz, &ws, &wn, &wz);
    agy_stat_summaries_db_dir(ag->home_dir, "antigravity-cli", &cex, &cds, &cdn, &cdz, &cws, &cwn, &cwz);
    bool any_exists = dex || cex;
    if (!ag->db_cache_valid) {
        return any_exists;
    }
    if (!any_exists) {
        return true;
    }
    if (ds != ag->db_mtime_sec || dn != ag->db_mtime_nsec || dz != ag->db_size ||
        ws != ag->wal_mtime_sec || wn != ag->wal_mtime_nsec || wz != ag->wal_size) {
        return true;
    }
    if (cex != ag->cli_db_exists ||
        cds != ag->cli_db_mtime_sec || cdn != ag->cli_db_mtime_nsec || cdz != ag->cli_db_size ||
        cws != ag->cli_wal_mtime_sec || cwn != ag->cli_wal_mtime_nsec || cwz != ag->cli_wal_size) {
        return true;
    }
    return false;
}

static void agy_load_one_summaries_db(
    const char *db_path,
    const char *source_dir,
    AgyDbChild **children,
    size_t *child_cnt,
    size_t *child_cap,
    AgyThread **tops,
    size_t *top_cnt,
    size_t *top_cap,
    AgyDbSubCount **scounts,
    size_t *scount_n,
    size_t *scount_cap
) {
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK || !db) {
        if (db) sqlite3_close(db);
        return;
    }
    sqlite3_busy_timeout(db, 150);

    bool has_non_top = false, has_spawner = false, has_pinned = false, has_app_dir = false;
    bool has_parent = false, has_nesting = false, has_status = false, has_not_fully_idle = false;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA table_info('conversation_summaries')", -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *cname = (const char *)sqlite3_column_text(stmt, 1);
            if (!cname) continue;
            if (strcasecmp(cname, "non_top_level") == 0) has_non_top = true;
            else if (strcasecmp(cname, "spawner_conversation_id") == 0) has_spawner = true;
            else if (strcasecmp(cname, "pinned") == 0) has_pinned = true;
            else if (strcasecmp(cname, "app_data_dir") == 0) has_app_dir = true;
            else if (strcasecmp(cname, "parent_conversation_id") == 0) has_parent = true;
            else if (strcasecmp(cname, "nesting_depth") == 0) has_nesting = true;
            else if (strcasecmp(cname, "status") == 0) has_status = true;
            else if (strcasecmp(cname, "not_fully_idle") == 0) has_not_fully_idle = true;
        }
        sqlite3_finalize(stmt);
    }

    /* 1. Cross-check all child/subagent/swarm rows */
    char child_sql[512];
    (void)snprintf(
        child_sql, sizeof(child_sql),
        "SELECT conversation_id, %s, %s FROM conversation_summaries WHERE %s OR %s OR %s OR %s",
        has_parent ? "parent_conversation_id" : "''",
        has_spawner ? "spawner_conversation_id" : "''",
        has_non_top ? "non_top_level <> 0" : "0",
        has_parent ? "parent_conversation_id <> ''" : "0",
        has_spawner ? "spawner_conversation_id <> ''" : "0",
        has_nesting ? "nesting_depth > 0" : "0"
    );
    if (sqlite3_prepare_v2(db, child_sql, -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *cid = (const char *)sqlite3_column_text(stmt, 0);
            const char *pcid = (const char *)sqlite3_column_text(stmt, 1);
            const char *scid = (const char *)sqlite3_column_text(stmt, 2);
            if (!cid || cid[0] == '\0') continue;
            const char *owner = (pcid && pcid[0] != '\0') ? pcid : ((scid && scid[0] != '\0') ? scid : "");
            if (*child_cnt >= *child_cap) {
                size_t ncap = *child_cap ? (*child_cap) * 2u : 128u;
                AgyDbChild *nc = (AgyDbChild *)realloc(*children, ncap * sizeof(AgyDbChild));
                if (!nc) break;
                *children = nc;
                *child_cap = ncap;
            }
            memset(&(*children)[*child_cnt], 0, sizeof(AgyDbChild));
            (void)snprintf((*children)[*child_cnt].id, sizeof((*children)[*child_cnt].id), "%s", cid);
            if (owner[0] != '\0') {
                (void)snprintf((*children)[*child_cnt].parent_id, sizeof((*children)[*child_cnt].parent_id), "%s", owner);
            }
            (*child_cnt)++;
        }
        sqlite3_finalize(stmt);
    }

    const char *parents_sql = "SELECT conversation_id, parent_id FROM conversation_parents";
    if (sqlite3_prepare_v2(db, parents_sql, -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *cid = (const char *)sqlite3_column_text(stmt, 0);
            const char *pcid = (const char *)sqlite3_column_text(stmt, 1);
            if (!cid || cid[0] == '\0') continue;
            if (*child_cnt >= *child_cap) {
                size_t ncap = *child_cap ? (*child_cap) * 2u : 128u;
                AgyDbChild *nc = (AgyDbChild *)realloc(*children, ncap * sizeof(AgyDbChild));
                if (!nc) break;
                *children = nc;
                *child_cap = ncap;
            }
            memset(&(*children)[*child_cnt], 0, sizeof(AgyDbChild));
            (void)snprintf((*children)[*child_cnt].id, sizeof((*children)[*child_cnt].id), "%s", cid);
            if (pcid && pcid[0] != '\0') {
                (void)snprintf((*children)[*child_cnt].parent_id, sizeof((*children)[*child_cnt].parent_id), "%s", pcid);
            }
            (*child_cnt)++;
        }
        sqlite3_finalize(stmt);
    }

    /* 2. Top-level conversations */
    char top_sql[896];
    (void)snprintf(
        top_sql, sizeof(top_sql),
        "SELECT conversation_id, title, preview, step_count, last_modified_time, "
        "workspace_uris, project_id, %s, source, %s, %s, %s "
        "FROM conversation_summaries "
        "WHERE %s AND %s AND %s AND %s "
        "AND (title <> '' OR preview <> '') "
        "ORDER BY last_modified_time DESC LIMIT 300",
        has_pinned ? "pinned" : "0",
        has_app_dir ? "app_data_dir" : "''",
        has_status ? "status" : "''",
        has_not_fully_idle ? "not_fully_idle" : "0",
        has_non_top ? "non_top_level = 0" : "1",
        has_parent ? "parent_conversation_id = ''" : "1",
        has_spawner ? "spawner_conversation_id = ''" : "1",
        has_nesting ? "nesting_depth = 0" : "1"
    );
    if (sqlite3_prepare_v2(db, top_sql, -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *cid = (const char *)sqlite3_column_text(stmt, 0);
            if (!cid || cid[0] == '\0') continue;

            const char *title = (const char *)sqlite3_column_text(stmt, 1);
            const char *prev = (const char *)sqlite3_column_text(stmt, 2);
            int sc = sqlite3_column_int(stmt, 3);
            const char *lmt_s = (const char *)sqlite3_column_text(stmt, 4);
            const char *wuris = (const char *)sqlite3_column_text(stmt, 5);
            const char *pid = (const char *)sqlite3_column_text(stmt, 6);
            int pinned = sqlite3_column_int(stmt, 7);
            const char *src_s = (const char *)sqlite3_column_text(stmt, 8);
            const char *adir_s = (const char *)sqlite3_column_text(stmt, 9);
            const char *db_st = (const char *)sqlite3_column_text(stmt, 10);
            int nfi = sqlite3_column_int(stmt, 11);
            int64_t rec_ms = (lmt_s && lmt_s[0] != '\0') ? agy_parse_rfc3339_ms(lmt_s) : 0;

            /* Deduplicate across desktop and CLI DBs, keeping newer or desktop row */
            AgyThread *t = NULL;
            for (size_t ei = 0u; ei < *top_cnt; ei++) {
                if (strcmp((*tops)[ei].id, cid) == 0) {
                    t = &(*tops)[ei];
                    break;
                }
            }
            bool is_new = (t == NULL);
            if (is_new) {
                if (*top_cnt >= *top_cap) {
                    size_t ncap = *top_cap ? (*top_cap) * 2u : 128u;
                    AgyThread *nt = (AgyThread *)realloc(*tops, ncap * sizeof(AgyThread));
                    if (!nt) break;
                    *tops = nt;
                    *top_cap = ncap;
                }
                t = &(*tops)[(*top_cnt)++];
                memset(t, 0, sizeof(*t));
                (void)snprintf(t->id, sizeof(t->id), "%s", cid);
            }

            bool take_fields = is_new || (rec_ms > t->recency_ms);
            if (strcmp(source_dir, "antigravity-cli") == 0 || (src_s && strstr(src_s, "CLI") != NULL)) {
                if (is_new) t->is_cli = true;
            }
            if (t->app_data_dir[0] == '\0' || take_fields) {
                const char *ad = (adir_s && agy_valid_app_dir(adir_s)) ? adir_s : source_dir;
                (void)snprintf(t->app_data_dir, sizeof(t->app_data_dir), "%s", ad);
            }
            if (title && title[0] != '\0' && (t->title[0] == '\0' || take_fields)) {
                char *clean_t = agy_clean_user_text(title);
                char *cl = agy_clip_plain(clean_t && clean_t[0] ? clean_t : title, 160u);
                if (cl) {
                    (void)snprintf(t->title, sizeof(t->title), "%s", cl);
                    free(cl);
                }
                free(clean_t);
            }
            if (prev && prev[0] != '\0' && (t->preview[0] == '\0' || take_fields)) {
                char *clean_p = agy_clean_user_text(prev);
                char *cl = agy_clip_plain(clean_p && clean_p[0] ? clean_p : prev, 160u);
                if (cl) {
                    (void)snprintf(t->preview, sizeof(t->preview), "%s", cl);
                    if (t->title[0] == '\0') {
                        (void)snprintf(t->title, sizeof(t->title), "%s", cl);
                    }
                    free(cl);
                }
                free(clean_p);
            }
            if (sc > t->step_count) t->step_count = sc;
            if (rec_ms > t->recency_ms) t->recency_ms = rec_ms;
            if (t->cwd[0] == '\0' && wuris && wuris[0] == '[') {
                yyjson_doc *wdoc = yyjson_read(wuris, strlen(wuris), 0);
                if (wdoc) {
                    yyjson_val *wr = yyjson_doc_get_root(wdoc);
                    if (yyjson_is_arr(wr) && yyjson_arr_size(wr) > 0u) {
                        const char *u0 = yyjson_get_str(yyjson_arr_get(wr, 0u));
                        if (u0 && u0[0] != '\0') {
                            agy_uri_to_path(u0, t->cwd, sizeof(t->cwd));
                        }
                    }
                    yyjson_doc_free(wdoc);
                }
            }
            if (pid && pid[0] != '\0' && t->project_id[0] == '\0') {
                (void)snprintf(t->project_id, sizeof(t->project_id), "%s", pid);
            }
            if (pinned != 0) t->pinned = true;
            if (nfi != 0) t->not_fully_idle = true;
            if (db_st && strcmp(db_st, "CASCADE_RUN_STATUS_RUNNING") == 0) {
                t->running = true;
            }
        }
        sqlite3_finalize(stmt);
    }

    /* 3. Subagent counts per parent */
    if (has_parent || has_spawner) {
        char sub_sql[512];
        if (has_parent && has_spawner) {
            (void)snprintf(sub_sql, sizeof(sub_sql),
                "SELECT parent_id, COUNT(DISTINCT conversation_id) FROM ("
                "  SELECT parent_conversation_id AS parent_id, conversation_id "
                "  FROM conversation_summaries WHERE parent_conversation_id <> '' "
                "  UNION "
                "  SELECT spawner_conversation_id AS parent_id, conversation_id "
                "  FROM conversation_summaries WHERE spawner_conversation_id <> ''"
                ") GROUP BY parent_id");
        } else if (has_parent) {
            (void)snprintf(sub_sql, sizeof(sub_sql),
                "SELECT parent_conversation_id, COUNT(DISTINCT conversation_id) "
                "FROM conversation_summaries WHERE parent_conversation_id <> '' "
                "GROUP BY parent_conversation_id");
        } else {
            (void)snprintf(sub_sql, sizeof(sub_sql),
                "SELECT spawner_conversation_id, COUNT(DISTINCT conversation_id) "
                "FROM conversation_summaries WHERE spawner_conversation_id <> '' "
                "GROUP BY spawner_conversation_id");
        }
        if (sqlite3_prepare_v2(db, sub_sql, -1, &stmt, NULL) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char *parent = (const char *)sqlite3_column_text(stmt, 0);
                int cnt = sqlite3_column_int(stmt, 1);
                if (!parent || parent[0] == '\0' || cnt <= 0) continue;
                bool merged = false;
                for (size_t si = 0u; si < *scount_n; si++) {
                    if (strcmp((*scounts)[si].parent_id, parent) == 0) {
                        if (cnt > (*scounts)[si].count) (*scounts)[si].count = cnt;
                        merged = true;
                        break;
                    }
                }
                if (!merged) {
                    if (*scount_n >= *scount_cap) {
                        size_t ncap = *scount_cap ? (*scount_cap) * 2u : 64u;
                        AgyDbSubCount *ns = (AgyDbSubCount *)realloc(*scounts, ncap * sizeof(AgyDbSubCount));
                        if (!ns) break;
                        *scounts = ns;
                        *scount_cap = ncap;
                    }
                    memset(&(*scounts)[*scount_n], 0, sizeof(AgyDbSubCount));
                    (void)snprintf((*scounts)[*scount_n].parent_id, sizeof((*scounts)[*scount_n].parent_id), "%s", parent);
                    (*scounts)[*scount_n].count = cnt;
                    (*scount_n)++;
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    sqlite3_close(db);
}

static void agy_refresh_db_cache(AntigravityManager *ag) {
    bool dex = false, cex = false;
    int64_t ds = 0, dn = 0, dz = 0, ws = 0, wn = 0, wz = 0;
    int64_t cds = 0, cdn = 0, cdz = 0, cws = 0, cwn = 0, cwz = 0;
    agy_stat_summaries_db_dir(ag->home_dir, "antigravity", &dex, &ds, &dn, &dz, &ws, &wn, &wz);
    agy_stat_summaries_db_dir(ag->home_dir, "antigravity-cli", &cex, &cds, &cdn, &cdz, &cws, &cwn, &cwz);
    if (!dex && !cex) {
        free(ag->db_children);
        ag->db_children = NULL;
        ag->db_child_count = 0u;
        free(ag->db_top_threads);
        ag->db_top_threads = NULL;
        ag->db_top_count = 0u;
        free(ag->db_sub_counts);
        ag->db_sub_counts = NULL;
        ag->db_sub_count_n = 0u;
        ag->db_cache_valid = false;
        ag->cli_db_exists = false;
        return;
    }
    if (ag->db_cache_valid &&
        ds == ag->db_mtime_sec && dn == ag->db_mtime_nsec && dz == ag->db_size &&
        ws == ag->wal_mtime_sec && wn == ag->wal_mtime_nsec && wz == ag->wal_size &&
        cex == ag->cli_db_exists &&
        cds == ag->cli_db_mtime_sec && cdn == ag->cli_db_mtime_nsec && cdz == ag->cli_db_size &&
        cws == ag->cli_wal_mtime_sec && cwn == ag->cli_wal_mtime_nsec && cwz == ag->cli_wal_size) {
        return;
    }

    AgyDbChild *children = NULL;
    size_t child_cnt = 0u, child_cap = 0u;
    AgyThread *tops = NULL;
    size_t top_cnt = 0u, top_cap = 0u;
    AgyDbSubCount *scounts = NULL;
    size_t scount_n = 0u, scount_cap = 0u;

    if (dex) {
        char db_path[PATH_MAX];
        if (snprintf(db_path, sizeof(db_path), "%s/.gemini/antigravity/conversation_summaries.db", ag->home_dir) > 0) {
            agy_load_one_summaries_db(db_path, "antigravity",
                                      &children, &child_cnt, &child_cap,
                                      &tops, &top_cnt, &top_cap,
                                      &scounts, &scount_n, &scount_cap);
        }
    }
    if (cex) {
        char cli_path[PATH_MAX];
        if (snprintf(cli_path, sizeof(cli_path), "%s/.gemini/antigravity-cli/conversation_summaries.db", ag->home_dir) > 0) {
            agy_load_one_summaries_db(cli_path, "antigravity-cli",
                                      &children, &child_cnt, &child_cap,
                                      &tops, &top_cnt, &top_cap,
                                      &scounts, &scount_n, &scount_cap);
        }
    }

    free(ag->db_children);
    ag->db_children = children;
    ag->db_child_count = child_cnt;
    free(ag->db_top_threads);
    ag->db_top_threads = tops;
    ag->db_top_count = top_cnt;
    free(ag->db_sub_counts);
    ag->db_sub_counts = scounts;
    ag->db_sub_count_n = scount_n;
    ag->db_mtime_sec = ds;
    ag->db_mtime_nsec = dn;
    ag->db_size = dz;
    ag->wal_mtime_sec = ws;
    ag->wal_mtime_nsec = wn;
    ag->wal_size = wz;
    ag->cli_db_exists = cex;
    ag->cli_db_mtime_sec = cds;
    ag->cli_db_mtime_nsec = cdn;
    ag->cli_db_size = cdz;
    ag->cli_wal_mtime_sec = cws;
    ag->cli_wal_mtime_nsec = cwn;
    ag->cli_wal_size = cwz;
    ag->db_cache_valid = true;
}

static void agy_merge_summaries_db(
    AntigravityManager *ag,
    bool live_status_allowed,
    AgyThread **list,
    size_t *count,
    size_t *cap,
    char ***out_sub_ids,
    size_t *out_sub_count,
    size_t *out_sub_cap,
    bool *got_any
) {
    agy_refresh_db_cache(ag);
    if (!ag->db_cache_valid) {
        return;
    }

    /* 1. Apply cached child/subagent rows */
    for (size_t ci = 0u; ci < ag->db_child_count; ci++) {
        const AgyDbChild *ch = &ag->db_children[ci];
        (void)agy_str_set_add(out_sub_ids, out_sub_count, out_sub_cap, ch->id);
        for (size_t i = 0u; i < *count; i++) {
            if (strcmp((*list)[i].id, ch->id) == 0) {
                (*list)[i].subagent = true;
                if ((*list)[i].parent_id[0] == '\0' && ch->parent_id[0] != '\0') {
                    (void)snprintf((*list)[i].parent_id, sizeof((*list)[i].parent_id), "%s", ch->parent_id);
                }
                break;
            }
        }
    }

    /* 2. Merge cached top-level conversations */
    for (size_t ti = 0u; ti < ag->db_top_count; ti++) {
        const AgyThread *src = &ag->db_top_threads[ti];
        AgyThread *t = agy_find_or_add_thread(list, count, cap, src->id);
        if (!t) continue;
        *got_any = true;
        if (src->is_cli) t->is_cli = true;
        if (t->app_data_dir[0] == '\0' && src->app_data_dir[0] != '\0') {
            (void)snprintf(t->app_data_dir, sizeof(t->app_data_dir), "%s", src->app_data_dir);
        }
        if (src->title[0] != '\0' && t->title[0] == '\0') {
            (void)snprintf(t->title, sizeof(t->title), "%s", src->title);
        }
        if (src->preview[0] != '\0' && t->preview[0] == '\0') {
            (void)snprintf(t->preview, sizeof(t->preview), "%s", src->preview);
            if (t->title[0] == '\0') {
                (void)snprintf(t->title, sizeof(t->title), "%s", src->preview);
            }
        }
        if (src->step_count > t->step_count) t->step_count = src->step_count;
        if (src->recency_ms > t->recency_ms) t->recency_ms = src->recency_ms;
        if (t->cwd[0] == '\0' && src->cwd[0] != '\0') {
            (void)snprintf(t->cwd, sizeof(t->cwd), "%s", src->cwd);
        }
        if (src->project_id[0] != '\0' && t->project_id[0] == '\0') {
            (void)snprintf(t->project_id, sizeof(t->project_id), "%s", src->project_id);
        }
        if (src->pinned) t->pinned = true;
        if (live_status_allowed) {
            if (src->not_fully_idle) t->not_fully_idle = true;
            if (src->running) t->running = true;
        }
    }

    /* 3. Apply cached subagent counts */
    for (size_t si = 0u; si < ag->db_sub_count_n; si++) {
        const AgyDbSubCount *sc = &ag->db_sub_counts[si];
        for (size_t i = 0u; i < *count; i++) {
            if (strcmp((*list)[i].id, sc->parent_id) == 0) {
                (*list)[i].subagent_count = sc->count;
                break;
            }
        }
    }
}

static void agy_refresh_list_sync(AntigravityManager *ag, bool force_full) {
    if (!ag || atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        return;
    }
    pthread_mutex_lock(&ag->refresh_mu);

    AgyThread *list = NULL;
    size_t count = 0u;
    size_t cap = 0u;
    char **sub_ids = NULL;
    size_t sub_count = 0u;
    size_t sub_cap = 0u;
    bool got_any = false;

    /* 1. GetAllCascadeTrajectories on LanguageServerService */
    AgyRpcResponse traj_resp;
    RelayStatus tst = agy_rpc_unary_retry(
        ag, AGY_SVC_LS, "GetAllCascadeTrajectories", AGY_HDR_LS_CSRF,
        "{}", 2u, 6000, &traj_resp
    );
    uint64_t now_ms = monotonic_ms();
    bool hub_online = (tst == STATUS_OK);
    if (hub_online && traj_resp.body && traj_resp.body_len > 0u) {
        uint64_t traj_hash = agy_fnv1a64(traj_resp.body, traj_resp.body_len);
        pthread_mutex_lock(&ag->mu);
        bool has_cached_list = (ag->last_list_json != NULL);
        bool has_pending_complete = false;
        for (size_t pi = 0u; pi < ag->prev_count; pi++) {
            if (ag->prev_states[pi].pending_complete) {
                has_pending_complete = true;
                break;
            }
        }
        pthread_mutex_unlock(&ag->mu);
        if (!force_full && has_cached_list && !has_pending_complete &&
            traj_hash == ag->last_traj_hash &&
            traj_resp.body_len == ag->last_traj_len &&
            (now_ms - ag->last_conv_rpc_ms) < 20000u &&
            !agy_db_stamp_changed(ag)) {
            agy_rpc_response_free(&traj_resp);
            pthread_mutex_unlock(&ag->refresh_mu);
            return;
        }
        ag->last_traj_hash = traj_hash;
        ag->last_traj_len = traj_resp.body_len;
        ag->last_conv_rpc_ms = now_ms;
    } else if (!hub_online) {
        /* Desktop Hub LS is closed: expire stale offline pending_complete so dormancy always re-engages */
        pthread_mutex_lock(&ag->mu);
        agy_expire_offline_pending_locked(ag, now_ms);
        bool has_cached_list = (ag->last_list_json != NULL);
        bool has_acp_watches = false;
        for (size_t wi = 0u; wi < ag->watch_count; wi++) {
            if (ag->watches[wi]->watch_mode == AGY_WATCH_ACP) {
                has_acp_watches = true;
                break;
            }
        }
        pthread_mutex_unlock(&ag->mu);
        if (!force_full && has_cached_list && !has_acp_watches && !agy_db_stamp_changed(ag)) {
            agy_rpc_response_free(&traj_resp);
            pthread_mutex_unlock(&ag->refresh_mu);
            return;
        }
        ag->last_traj_hash = 0u;
        ag->last_traj_len = 0u;
    }
    if (tst == STATUS_OK && traj_resp.body && traj_resp.body_len > 0u) {
        yyjson_doc *doc = yyjson_read(traj_resp.body, traj_resp.body_len, 0);
        if (doc) {
            got_any = true;
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *summaries = yyjson_obj_get(root, "trajectorySummaries");
            if (yyjson_is_obj(summaries)) {
                size_t oi = 0u;
                size_t omax = 0u;
                yyjson_val *k = NULL;
                yyjson_val *v = NULL;
                yyjson_obj_foreach(summaries, oi, omax, k, v) {
                    const char *cid = yyjson_get_str(k);
                    if (!cid || cid[0] == '\0' || !yyjson_is_obj(v)) {
                        continue;
                    }
                    AgyThread *t = agy_find_or_add_thread(&list, &count, &cap, cid);
                    if (!t) {
                        continue;
                    }
                    const char *tid = agy_jstr(v, "trajectoryId");
                    if (tid[0] != '\0') {
                        (void)snprintf(t->trajectory_id, sizeof(t->trajectory_id), "%s", tid);
                    }
                    const char *sum = agy_jstr(v, "summary");
                    if (sum[0] != '\0') {
                        char *cl = agy_clip_plain(sum, 160u);
                        if (cl) {
                            (void)snprintf(t->preview, sizeof(t->preview), "%s", cl);
                            if (t->title[0] == '\0') {
                                (void)snprintf(t->title, sizeof(t->title), "%s", cl);
                            }
                            free(cl);
                        }
                    }
                    int64_t sc = agy_jint(v, "stepCount", 0);
                    if (sc > 0 && sc <= INT_MAX) {
                        t->step_count = (int)sc;
                    }
                    const char *st_str = agy_jstr(v, "status");
                    if (strcmp(st_str, "CASCADE_RUN_STATUS_RUNNING") == 0) {
                        t->running = true;
                    } else if (strcmp(st_str, "CASCADE_RUN_STATUS_WAITING_FOR_USER") == 0) {
                        t->attention = true;
                    }
                    if (agy_jbool(v, "notFullyIdle", false) ||
                        agy_jbool(v, "not_fully_idle", false)) {
                        t->not_fully_idle = true;
                    }
                    int64_t lmt = agy_parse_rfc3339_ms(agy_jstr(v, "lastModifiedTime"));
                    if (lmt == 0) {
                        lmt = agy_parse_rfc3339_ms(agy_jstr(v, "createdTime"));
                    }
                    if (lmt > t->recency_ms) {
                        t->recency_ms = lmt;
                    }
                    yyjson_val *ws_arr = yyjson_obj_get(v, "workspaces");
                    if (yyjson_is_arr(ws_arr) && yyjson_arr_size(ws_arr) > 0u) {
                        yyjson_val *w0 = yyjson_arr_get(ws_arr, 0u);
                        const char *uri = agy_jstr(w0, "workspaceFolderAbsoluteUri");
                        if (uri[0] != '\0') {
                            agy_uri_to_path(uri, t->cwd, sizeof(t->cwd));
                        }
                    }
                    /* Detect child/subagent trajectories directly from JSON fields if present */
                    yyjson_val *tm = yyjson_obj_get(v, "trajectoryMetadata");
                    const char *p_id = agy_jstr(tm, "parentConversationId");
                    if (p_id[0] == '\0') p_id = agy_jstr(v, "parentCascadeId");
                    if (p_id[0] == '\0') p_id = agy_jstr(v, "parentConversationId");
                    if (p_id[0] == '\0') p_id = agy_jstr(v, "spawnerCascadeId");
                    if (p_id[0] == '\0') p_id = agy_jstr(v, "spawnerConversationId");
                    bool non_top = agy_jbool(v, "nonTopLevel", false) ||
                                   (agy_jint(tm, "nestingDepth", 0) > 0) ||
                                   (agy_jint(v, "nestingDepth", 0) > 0) ||
                                   (p_id[0] != '\0');
                    if (non_top) {
                        t->subagent = true;
                        if (p_id[0] != '\0') {
                            (void)snprintf(t->parent_id, sizeof(t->parent_id), "%s", p_id);
                        }
                    }
                }
            }
            yyjson_doc_free(doc);
        }
    }
    agy_rpc_response_free(&traj_resp);

    /* 2. ListConversations on product.v1.ConversationService (paginated; skip when Desktop is quit) */
    bool conv_rpc_ok = false;
    char page_token[256] = "";
    for (int page = 0; page < 4 && (hub_online || agy_hub_is_live(ag, false)); page++) {
        if (atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
            break;
        }
        yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
        if (!rdoc) {
            break;
        }
        yyjson_mut_val *rroot = yyjson_mut_obj(rdoc);
        yyjson_mut_doc_set_root(rdoc, rroot);
        yyjson_mut_obj_add_int(rdoc, rroot, "pageSize", 100);
        yyjson_mut_obj_add_bool(rdoc, rroot, "includeArchived", false);
        if (page_token[0] != '\0') {
            yyjson_mut_obj_add_strcpy(rdoc, rroot, "pageToken", page_token);
        }
        size_t rlen = 0u;
        char *rjson = yyjson_mut_to_str(rdoc, &rlen);
        yyjson_mut_doc_free(rdoc);
        if (!rjson) {
            break;
        }

        AgyRpcResponse cresp;
        RelayStatus cst = agy_rpc_unary_retry(
            ag, AGY_SVC_CONV, "ListConversations", AGY_HDR_CONV_CSRF,
            rjson, rlen, 6000, &cresp
        );
        free(rjson);

        bool has_next = false;
        if (cst == STATUS_OK && cresp.body && cresp.body_len > 0u) {
            yyjson_doc *doc = yyjson_read(cresp.body, cresp.body_len, 0);
            if (doc) {
                got_any = true;
                conv_rpc_ok = true;
                yyjson_val *root = yyjson_doc_get_root(doc);
                yyjson_val *convs = yyjson_obj_get(root, "conversations");
                if (yyjson_is_arr(convs)) {
                    size_t ci = 0u;
                    size_t cmax = 0u;
                    yyjson_val *cv = NULL;
                    yyjson_arr_foreach(convs, ci, cmax, cv) {
                        const char *cid = agy_jstr(cv, "id");
                        if (cid[0] == '\0') {
                            continue;
                        }
                        yyjson_val *ann = yyjson_obj_get(cv, "annotations");
                        yyjson_val *meta = yyjson_obj_get(cv, "metadata");
                        yyjson_val *st = yyjson_obj_get(cv, "state");

                        bool archived = agy_jbool(ann, "archived", false);
                        AgyThread *t = agy_find_or_add_thread(&list, &count, &cap, cid);
                        if (!t) {
                            continue;
                        }
                        if (archived) {
                            t->archived = true;
                        }
                        const char *ann_title = agy_jstr(ann, "title");
                        if (ann_title[0] != '\0') {
                            char *cl = agy_clip_plain(ann_title, 160u);
                            if (cl) {
                                (void)snprintf(t->title, sizeof(t->title), "%s", cl);
                                free(cl);
                            }
                        }
                        const char *sum = agy_jstr(st, "summary");
                        if (sum[0] != '\0') {
                            char *cl = agy_clip_plain(sum, 160u);
                            if (cl) {
                                (void)snprintf(t->preview, sizeof(t->preview), "%s", cl);
                                if (t->title[0] == '\0') {
                                    (void)snprintf(t->title, sizeof(t->title), "%s", cl);
                                }
                                free(cl);
                            }
                        }
                        t->pinned = agy_jbool(ann, "pinned", false);
                        const char *pid = agy_jstr(meta, "projectId");
                        if (pid[0] != '\0') {
                            (void)snprintf(t->project_id, sizeof(t->project_id), "%s", pid);
                        }
                        const char *parent = agy_jstr(meta, "parentConversationId");
                        if (parent[0] == '\0') {
                            parent = agy_jstr(meta, "spawnerConversationId");
                        }
                        if (parent[0] != '\0' || agy_jint(meta, "nestingDepth", 0) > 0 ||
                            agy_jbool(meta, "nonTopLevel", false)) {
                            if (parent[0] != '\0') {
                                (void)snprintf(t->parent_id, sizeof(t->parent_id), "%s", parent);
                            }
                            t->subagent = true;
                        }
                        const char *rs = agy_jstr(st, "runState");
                        if (strcmp(rs, "RUN_STATE_RUNNING") == 0) {
                            t->running = true;
                        }
                        if (agy_jbool(st, "notFullyIdle", false) ||
                            agy_jbool(st, "not_fully_idle", false) ||
                            agy_jbool(cv, "notFullyIdle", false)) {
                            t->not_fully_idle = true;
                        }
                        int64_t ut = agy_parse_rfc3339_ms(agy_jstr(st, "updateTime"));
                        if (ut == 0) {
                            ut = agy_parse_rfc3339_ms(agy_jstr(meta, "createTime"));
                        }
                        if (ut > t->recency_ms) {
                            t->recency_ms = ut;
                        }
                    }
                }
                const char *nxt = agy_jstr(root, "nextPageToken");
                if (nxt[0] != '\0' && strcmp(nxt, page_token) != 0) {
                    (void)snprintf(page_token, sizeof(page_token), "%s", nxt);
                    has_next = true;
                }
                yyjson_doc_free(doc);
            }
        }
        agy_rpc_response_free(&cresp);
        if (!has_next) {
            break;
        }
    }

    /* 3. Merge conversation_summaries.db for full workspace coverage + child set + subagent counts */
    bool authoritative_rpc = hub_online || conv_rpc_ok;
    agy_merge_summaries_db(ag, authoritative_rpc, &list, &count, &cap, &sub_ids, &sub_count, &sub_cap, &got_any);

    /* 3b. Ensure any active ACP fallback sessions appear immediately even before SQLite flushes */
    pthread_mutex_lock(&ag->mu);
    for (size_t wi = 0u; wi < ag->watch_count; wi++) {
        AgyWatch *w = ag->watches[wi];
        if (w->watch_mode != AGY_WATCH_ACP || w->is_subagent) {
            continue;
        }
        AgyThread *t = agy_find_or_add_thread(&list, &count, &cap, w->id);
        if (!t) {
            continue;
        }
        got_any = true;
        pthread_mutex_lock(&w->mu);
        if (t->title[0] == '\0' && w->title_hint[0] != '\0') {
            (void)snprintf(t->title, sizeof(t->title), "%s", w->title_hint);
        }
        if (t->cwd[0] == '\0' && w->cwd_hint[0] != '\0') {
            (void)snprintf(t->cwd, sizeof(t->cwd), "%s", w->cwd_hint);
        }
        if (t->app_data_dir[0] == '\0' && w->app_data_dir[0] != '\0') {
            (void)snprintf(t->app_data_dir, sizeof(t->app_data_dir), "%s", w->app_data_dir);
        }
        if (w->acp_recency_ms > t->recency_ms) {
            t->recency_ms = w->acp_recency_ms;
        }
        if (w->running) {
            t->running = true;
        }
        if (w->attention) {
            t->attention = true;
        }
        if (w->stream_model[0] != '\0' && !agy_is_placeholder_model(w->stream_model) && t->model[0] == '\0') {
            (void)snprintf(t->model, sizeof(t->model), "%s", w->stream_model);
        }
        pthread_mutex_unlock(&w->mu);
    }
    pthread_mutex_unlock(&ag->mu);

    if (!got_any) {
        agy_str_set_free(sub_ids, sub_count);
        free(list);
        (void)agy_recompute_available(ag);
        pthread_mutex_unlock(&ag->refresh_mu);
        return;
    }

    /* Capture live subagents before filtering them out of top-level threads */
    AgyLiveSubagent *live_subs = NULL;
    size_t live_sub_count = 0u;
    size_t live_sub_cap = 0u;
    for (size_t i = 0u; i < count; i++) {
        if (!list[i].subagent) {
            continue;
        }
        bool was_in_db = agy_str_set_has(sub_ids, sub_count, list[i].id);
        (void)agy_str_set_add(&sub_ids, &sub_count, &sub_cap, list[i].id);
        if (!was_in_db && list[i].parent_id[0] != '\0') {
            for (size_t pi = 0u; pi < count; pi++) {
                if (!list[pi].subagent && strcmp(list[pi].id, list[i].parent_id) == 0) {
                    list[pi].subagent_count++;
                    break;
                }
            }
        }
        if (live_sub_count == live_sub_cap) {
            size_t ncap = live_sub_cap > 0u ? live_sub_cap * 2u : 16u;
            AgyLiveSubagent *grown = (AgyLiveSubagent *)realloc(live_subs, ncap * sizeof(*live_subs));
            if (grown) {
                live_subs = grown;
                live_sub_cap = ncap;
            }
        }
        if (live_sub_count < live_sub_cap) {
            AgyLiveSubagent *ls = &live_subs[live_sub_count++];
            memset(ls, 0, sizeof(*ls));
            (void)snprintf(ls->id, sizeof(ls->id), "%s", list[i].id);
            (void)snprintf(ls->parent_id, sizeof(ls->parent_id), "%s", list[i].parent_id);
            (void)snprintf(ls->title, sizeof(ls->title), "%s", list[i].title);
            (void)snprintf(ls->preview, sizeof(ls->preview), "%s", list[i].preview);
            (void)snprintf(ls->cwd, sizeof(ls->cwd), "%s", list[i].cwd);
            ls->recency_ms = list[i].recency_ms;
            ls->running = list[i].running;
            ls->attention = list[i].attention;
        }
    }

    /* Filter out archived and subagent/swarm conversations so zero worker leaks appear */
    int64_t now_unix = unix_time_ms();
    size_t write_i = 0u;
    for (size_t i = 0u; i < count; i++) {
        if (list[i].archived || list[i].subagent) {
            continue;
        }
        if (list[i].title[0] == '\0' && list[i].preview[0] == '\0' &&
            list[i].step_count <= 0 && !list[i].running && !list[i].attention) {
            continue;
        }
        if (list[i].title[0] == '\0') {
            (void)snprintf(list[i].title, sizeof(list[i].title), "New Conversation");
        }
        list[i].active = list[i].running || (now_unix - list[i].recency_ms < 15LL * 60LL * 1000LL);
        if (write_i != i) {
            list[write_i] = list[i];
        }
        write_i++;
    }
    count = write_i;

    /* Fast stat-only hasSwarm discovery (zero file reads) */
    for (size_t i = 0u; i < count; i++) {
        list[i].has_swarm = agy_conv_has_swarm(ag->home_dir, list[i].id);
    }

    /* Overlay live state from active watched streams under ag->mu -> w->mu */
    typedef struct PendingEvent {
        char id[128];
        char kind[24];
        char title[256];
        char text[320];
        char cwd[PATH_MAX];
    } PendingEvent;
    PendingEvent *events = NULL;
    size_t event_count = 0u;
    size_t event_cap = 0u;

    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < count; i++) {
        for (size_t wi = 0u; wi < ag->watch_count; wi++) {
            AgyWatch *w = ag->watches[wi];
            if (strcmp(w->id, list[i].id) == 0) {
                pthread_mutex_lock(&w->mu);
                if (w->have_snapshot) {
                    /* Defer running->idle transition to agy_watch_publish so it can classify failed vs completed */
                    list[i].running = (w->running != w->pub_running) ? w->pub_running : w->running;
                    list[i].attention = w->attention;
                    if (w->total_steps > list[i].step_count) {
                        list[i].step_count = w->total_steps;
                    }
                }
                pthread_mutex_unlock(&w->mu);
                break;
            }
        }
    }

    /* Populate swarmWorking / swarmTotal / swarmActive for threads that have a swarm */
    for (size_t i = 0u; i < count; i++) {
        if (!list[i].has_swarm) {
            continue;
        }
        char mpath[PATH_MAX];
        if (snprintf(mpath, sizeof(mpath),
                     "%s/.gemini/antigravity/brain/%s/.system_generated/swarm/members.json",
                     ag->home_dir, list[i].id) <= 0) {
            continue;
        }
        uint8_t *mraw = NULL;
        size_t mlen = 0u;
        if (!read_file_bounded(mpath, AGY_SWARM_MEMBERS_MAX_BYTES, &mraw, &mlen) || !mraw || mlen == 0u) {
            free(mraw);
            continue;
        }
        yyjson_doc *mdoc = yyjson_read((const char *)mraw, mlen, 0);
        free(mraw);
        if (!mdoc) {
            continue;
        }
        yyjson_val *mmap = yyjson_obj_get(yyjson_doc_get_root(mdoc), "members");
        int s_total = 0;
        int s_working = 0;
        if (yyjson_is_obj(mmap)) {
            size_t mi = 0u, mmax = 0u;
            yyjson_val *mk = NULL, *mv = NULL;
            yyjson_obj_foreach(mmap, mi, mmax, mk, mv) {
                if (!yyjson_is_obj(mv) || agy_jbool(mv, "killed", false)) {
                    continue;
                }
                s_total++;
                const char *mname = yyjson_get_str(mk);
                const char *mcid = agy_jstr(mv, "conversation_id");
                bool m_run = false;
                if (mname && strcmp(mname, "coordinator") == 0 && list[i].running) {
                    m_run = true;
                }
                if (!m_run && mcid[0] != '\0') {
                    for (size_t ti = 0u; ti < count; ti++) {
                        if (strcmp(list[ti].id, mcid) == 0 && list[ti].running) {
                            m_run = true;
                            break;
                        }
                    }
                }
                if (!m_run && mcid[0] != '\0') {
                    for (size_t wi = 0u; wi < ag->watch_count; wi++) {
                        AgyWatch *w = ag->watches[wi];
                        if (strcmp(w->id, mcid) == 0) {
                            pthread_mutex_lock(&w->mu);
                            if (w->have_snapshot && w->running) m_run = true;
                            pthread_mutex_unlock(&w->mu);
                            break;
                        }
                    }
                }
                if (!m_run && mcid[0] != '\0') {
                    for (size_t li = 0u; li < live_sub_count; li++) {
                        if (strcmp(live_subs[li].id, mcid) == 0 &&
                            live_subs[li].running) {
                            m_run = true;
                            break;
                        }
                    }
                }
                if (m_run) {
                    s_working++;
                }
            }
        }
        yyjson_doc_free(mdoc);
        list[i].swarm_total = s_total;
        list[i].swarm_working = s_working;
        list[i].swarm_active = (s_working > 0);
    }

    /* Fold effective running state: own running OR not_fully_idle OR swarm_active OR running child.
     * Keep attention-paused sessions (WAITING_FOR_USER) out of running so they surface as Needs You. */
    for (size_t i = 0u; i < count; i++) {
        bool has_running_child = false;
        for (size_t li = 0u; li < live_sub_count; li++) {
            if (live_subs[li].running &&
                live_subs[li].parent_id[0] != '\0' &&
                strcmp(live_subs[li].parent_id, list[i].id) == 0) {
                has_running_child = true;
                break;
            }
        }
        bool eff_running = (list[i].running ||
                            (authoritative_rpc && list[i].not_fully_idle) ||
                            list[i].swarm_active ||
                            has_running_child) && !list[i].attention;
        list[i].running = eff_running;
        if (eff_running) {
            list[i].active = true;
        }
    }

    if (count > 1u) {
        qsort(list, count, sizeof(AgyThread), agy_thread_cmp);
    }

    /* Build serialized threads + workspace project groups wire message */
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    char *list_json = NULL;
    size_t list_len = 0u;
    if (doc) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "t", "threads");
        yyjson_mut_obj_add_str(doc, root, "provider", "antigravity");
        yyjson_mut_val *arr = yyjson_mut_arr(doc);

        typedef struct AgyGrp {
            char cwd[PATH_MAX];
            char gid[80];
            int64_t recency;
        } AgyGrp;
        AgyGrp *grps = NULL;
        size_t gcount = 0u;
        size_t gcap = 0u;

        for (size_t i = 0u; i < count; i++) {
            const AgyThread *t = &list[i];
            agy_append_thread_json(doc, arr, t);
            if (t->cwd[0] != '\0' && !t->subagent) {
                bool found = false;
                for (size_t gi = 0u; gi < gcount; gi++) {
                    if (strcmp(grps[gi].cwd, t->cwd) == 0) {
                        if (t->recency_ms > grps[gi].recency) grps[gi].recency = t->recency_ms;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    if (gcount == gcap) {
                        size_t ncap = gcap > 0u ? gcap * 2u : 16u;
                        AgyGrp *ng = (AgyGrp *)realloc(grps, ncap * sizeof(*grps));
                        if (ng) {
                            grps = ng;
                            gcap = ncap;
                        }
                    }
                    if (gcount < gcap) {
                        AgyGrp *g = &grps[gcount++];
                        (void)snprintf(g->cwd, sizeof(g->cwd), "%s", t->cwd);
                        agy_make_group_id(t->cwd, g->gid, sizeof(g->gid));
                        g->recency = t->recency_ms;
                    }
                }
            }
        }
        yyjson_mut_obj_add_val(doc, root, "threads", arr);

        yyjson_mut_val *garr = yyjson_mut_arr(doc);
        for (size_t gi = 0u; gi < gcount; gi++) {
            yyjson_mut_val *go = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, go, "id", grps[gi].gid);
            yyjson_mut_obj_add_strcpy(doc, go, "name", agy_path_basename(grps[gi].cwd));
            yyjson_mut_obj_add_str(doc, go, "kind", "project");
            yyjson_mut_obj_add_int(doc, go, "order", (int)gi);
            yyjson_mut_val *rarr = yyjson_mut_arr(doc);
            yyjson_mut_arr_add_strcpy(doc, rarr, grps[gi].cwd);
            yyjson_mut_obj_add_val(doc, go, "roots", rarr);
            yyjson_mut_obj_add_str(doc, go, "origin", "app");
            yyjson_mut_arr_add_val(garr, go);
        }
        free(grps);
        yyjson_mut_obj_add_val(doc, root, "groups", garr);
        list_json = yyjson_mut_to_str(doc, &list_len);
        yyjson_mut_doc_free(doc);
    }

    /* Diff running/attention state for {t: "event"} notifications ONLY on authoritative RPC polls.
     * When !authoritative_rpc (transient LS failure/timeout -> SQLite fallback), preserve prev_states
     * so we never blast false "completed" events across all active sessions. */
    if (authoritative_rpc) {
        uint64_t diff_now_ms = monotonic_ms();
        AgyPrevState *next_prev = count > 0u ? (AgyPrevState *)calloc(count, sizeof(AgyPrevState)) : NULL;
        for (size_t i = 0u; i < count; i++) {
            const AgyThread *t = &list[i];
            if (t->subagent) {
                continue;
            }
            bool seen = false;
            bool old_run = false;
            bool old_attn = false;
            bool old_pending = false;
            uint64_t old_idle_since = 0u;
            uint32_t old_idle_polls = 0u;
            for (size_t pi = 0u; pi < ag->prev_count; pi++) {
                if (strcmp(ag->prev_states[pi].id, t->id) == 0) {
                    seen = true;
                    old_run = ag->prev_states[pi].running;
                    old_attn = ag->prev_states[pi].attention;
                    old_pending = ag->prev_states[pi].pending_complete;
                    old_idle_since = ag->prev_states[pi].idle_since_ms;
                    old_idle_polls = ag->prev_states[pi].idle_polls;
                    break;
                }
            }
            bool next_run = t->running;
            bool next_attn = t->attention;
            bool next_pending = false;
            uint64_t next_idle_since = 0u;
            uint32_t next_idle_polls = 0u;
            bool ev_started = false;
            bool ev_completed = false;
            bool ev_failed = false;
            bool ev_attention = false;
            if (ag->has_prev_snapshot) {
                (void)agy_eval_completion_transition(
                    seen, old_run, old_attn, old_pending, old_idle_since, old_idle_polls,
                    t->running, t->attention, false, diff_now_ms,
                    &next_run, &next_attn, &next_pending, &next_idle_since, &next_idle_polls,
                    &ev_started, &ev_completed, &ev_failed, &ev_attention
                );
            }
            if (next_prev) {
                (void)snprintf(next_prev[i].id, sizeof(next_prev[i].id), "%s", t->id);
                next_prev[i].running = next_run;
                next_prev[i].attention = next_attn;
                next_prev[i].pending_complete = next_pending;
                next_prev[i].idle_since_ms = next_idle_since;
                next_prev[i].idle_polls = next_idle_polls;
            }
            const char *ev_kind = ev_started ? "started" : (ev_failed ? "failed" : (ev_completed ? "completed" : NULL));
            if (ev_kind) {
                if (event_count == event_cap) {
                    size_t ncap = event_cap > 0u ? event_cap * 2u : 8u;
                    PendingEvent *g = (PendingEvent *)realloc(events, ncap * sizeof(PendingEvent));
                    if (g) {
                        events = g;
                        event_cap = ncap;
                    }
                }
                if (event_count < event_cap) {
                    PendingEvent *pe = &events[event_count++];
                    memset(pe, 0, sizeof(*pe));
                    (void)snprintf(pe->id, sizeof(pe->id), "%s", t->id);
                    (void)snprintf(pe->kind, sizeof(pe->kind), "%s", ev_kind);
                    (void)snprintf(pe->title, sizeof(pe->title), "%s", t->title);
                    (void)snprintf(pe->text, sizeof(pe->text), "%s", t->preview);
                    (void)snprintf(pe->cwd, sizeof(pe->cwd), "%s", t->cwd);
                }
            }
            if (ev_attention) {
                if (event_count == event_cap) {
                    size_t ncap = event_cap > 0u ? event_cap * 2u : 8u;
                    PendingEvent *g = (PendingEvent *)realloc(events, ncap * sizeof(PendingEvent));
                    if (g) {
                        events = g;
                        event_cap = ncap;
                    }
                }
                if (event_count < event_cap) {
                    PendingEvent *pe = &events[event_count++];
                    memset(pe, 0, sizeof(*pe));
                    (void)snprintf(pe->id, sizeof(pe->id), "%s", t->id);
                    (void)snprintf(pe->kind, sizeof(pe->kind), "attention");
                    (void)snprintf(pe->title, sizeof(pe->title), "%s", t->title);
                    (void)snprintf(pe->cwd, sizeof(pe->cwd), "%s", t->cwd);
                }
            }
        }
        if (next_prev || count == 0u) {
            free(ag->prev_states);
            ag->prev_states = next_prev;
            ag->prev_count = count;
            ag->has_prev_snapshot = true;
        }
    } else {
        /* Preserve prev_states across transient RPC hiccups, but expire stale pending_complete
         * once LS stays unreachable >= 30 s so hub dormancy can never wedge permanently. */
        agy_expire_offline_pending_locked(ag, monotonic_ms());
    }

    free(ag->threads);
    ag->threads = list;
    ag->thread_count = count;

    agy_str_set_free(ag->subagent_ids, ag->subagent_id_count);
    ag->subagent_ids = sub_ids;
    ag->subagent_id_count = sub_count;

    free(ag->live_subagents);
    ag->live_subagents = live_subs;
    ag->live_subagent_count = live_sub_count;

    bool run_count_changed = agy_update_running_count_locked(ag);

    bool changed = false;
    char *bcast_copy = NULL;
    size_t bcast_len = 0u;
    if (list_json) {
        changed = (!ag->last_list_json || ag->last_list_len != list_len ||
                   memcmp(ag->last_list_json, list_json, list_len) != 0);
        if (changed) {
            free(ag->last_list_json);
            ag->last_list_json = list_json;
            ag->last_list_len = list_len;
            bcast_copy = agy_strdup_n(list_json, list_len);
            bcast_len = list_len;
        } else {
            free(list_json);
        }
    }
    pthread_mutex_unlock(&ag->mu);

    if (run_count_changed && ag->hub) {
        hub_notify_activity(ag->hub);
    }
    (void)agy_recompute_available(ag);
    if (changed && bcast_copy && ag->hub) {
        hub_broadcast_all(ag->hub, bcast_copy, bcast_len);
    }
    free(bcast_copy);

    for (size_t i = 0u; i < event_count; i++) {
        agy_broadcast_event(ag, events[i].id, events[i].kind, events[i].title, events[i].text, events[i].cwd);
    }
    free(events);
    pthread_mutex_unlock(&ag->refresh_mu);
}

static void agy_sweep_idle_watches(AntigravityManager *ag, bool force_all);
static bool agy_acp_has_active_work_locked(const AntigravityManager *ag);
static void agy_acp_reap_idle_daemon(AntigravityManager *ag, bool force_dormant);
static void agy_acp_stop_all(AntigravityManager *ag);

static void *agy_poller_thread_main(void *arg) {
    AntigravityManager *ag = (AntigravityManager *)arg;
    bool force_full = true;
    while (!atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        if (ag->hub && !hub_is_active(ag->hub)) {
            agy_sweep_idle_watches(ag, true);
            agy_acp_reap_idle_daemon(ag, true);
            pthread_mutex_lock(&ag->mu);
            agy_expire_offline_pending_locked(ag, monotonic_ms());
            bool has_watches = (ag->watch_count > 0u);
            bool has_acp_work = agy_acp_has_active_work_locked(ag);
            bool has_pending_complete = false;
            for (size_t pi = 0u; pi < ag->prev_count; pi++) {
                if (ag->prev_states[pi].pending_complete) {
                    has_pending_complete = true;
                    break;
                }
            }
            pthread_mutex_unlock(&ag->mu);
            if (!has_watches && !has_acp_work && !has_pending_complete &&
                atomic_load_explicit(&ag->running_count, memory_order_acquire) == 0u) {
                if (!hub_wait_active(ag->hub, -1)) {
                    break;
                }
                if (atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
                    break;
                }
                /* Reset baseline on wake from hub dormancy so dormant gaps never burst stale toasts */
                pthread_mutex_lock(&ag->mu);
                free(ag->prev_states);
                ag->prev_states = NULL;
                ag->prev_count = 0u;
                ag->has_prev_snapshot = false;
                pthread_mutex_unlock(&ag->mu);
                force_full = true;
                continue;
            }
        }
        agy_refresh_list_sync(ag, force_full);
        agy_sweep_idle_watches(ag, false);
        agy_acp_reap_idle_daemon(ag, false);
        force_full = agy_sleep_interruptible(ag->wake_pipe[0], &ag->stopping, NULL, AGY_POLL_INTERVAL_MS);
    }
    return NULL;
}

/* --- Watch management (open / close / client_closed) --- */

static void agy_acp_close_session_best_effort(
    AntigravityManager *ag,
    const char *session_id,
    const char *app_data_dir,
    bool skip_permissions
);

static AgyWatch *agy_watch_get_or_create_mode(
    AntigravityManager *ag,
    Client *client,
    const char *id,
    AgyWatchMode desired_mode,
    bool is_subagent,
    const char *title_hint,
    const char *cwd_hint,
    const char *app_data_dir_hint
) {
    pthread_mutex_lock(&ag->mu);
    if (atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        pthread_mutex_unlock(&ag->mu);
        return NULL;
    }
    AgyWatch *found = NULL;
    for (size_t i = 0u; i < ag->watch_count; i++) {
        if (strcmp(ag->watches[i]->id, id) == 0) {
            found = ag->watches[i];
            break;
        }
    }
    int known_steps = 0;
    char known_app_dir[64] = "";
    char known_title[256] = "";
    char known_cwd[PATH_MAX] = "";
    for (size_t i = 0u; i < ag->thread_count; i++) {
        if (strcmp(ag->threads[i].id, id) == 0) {
            known_steps = ag->threads[i].step_count;
            if (ag->threads[i].app_data_dir[0] != '\0') {
                (void)snprintf(known_app_dir, sizeof(known_app_dir), "%s", ag->threads[i].app_data_dir);
            }
            if (ag->threads[i].title[0] != '\0') {
                (void)snprintf(known_title, sizeof(known_title), "%s", ag->threads[i].title);
            }
            if (ag->threads[i].cwd[0] != '\0') {
                (void)snprintf(known_cwd, sizeof(known_cwd), "%s", ag->threads[i].cwd);
            }
            break;
        }
    }
    if (!is_subagent && agy_is_subagent_id_locked(ag, id)) {
        is_subagent = true;
    }

    if (!found) {
        AgyWatch *w = (AgyWatch *)calloc(1u, sizeof(AgyWatch));
        if (!w) {
            pthread_mutex_unlock(&ag->mu);
            return NULL;
        }
        w->ag = ag;
        (void)snprintf(w->id, sizeof(w->id), "%s", id);
        w->is_subagent = is_subagent;
        w->watch_mode = desired_mode;
        w->offline_window = AGY_OFFLINE_DEFAULT_WINDOW;
        w->acp_stream_msg_idx = -1;
        w->acp_stream_thought_idx = -1;
        if (title_hint && title_hint[0] != '\0') {
            (void)snprintf(w->title_hint, sizeof(w->title_hint), "%s", title_hint);
        } else if (known_title[0] != '\0') {
            (void)snprintf(w->title_hint, sizeof(w->title_hint), "%s", known_title);
        }
        if (cwd_hint && cwd_hint[0] != '\0') {
            (void)snprintf(w->cwd_hint, sizeof(w->cwd_hint), "%s", cwd_hint);
        } else if (known_cwd[0] != '\0') {
            (void)snprintf(w->cwd_hint, sizeof(w->cwd_hint), "%s", known_cwd);
        }
        if (app_data_dir_hint && agy_valid_app_dir(app_data_dir_hint)) {
            (void)snprintf(w->app_data_dir, sizeof(w->app_data_dir), "%s", app_data_dir_hint);
        } else if (known_app_dir[0] != '\0') {
            (void)snprintf(w->app_data_dir, sizeof(w->app_data_dir), "%s", known_app_dir);
        } else {
            (void)snprintf(w->app_data_dir, sizeof(w->app_data_dir), "antigravity");
        }
        pthread_mutex_init(&w->mu, NULL);
        atomic_init(&w->stop, false);
        w->pending_req_step = -1;
        w->refcount = 1;
        w->total_steps = known_steps;
        w->window_size = AGY_DEFAULT_STEP_WINDOW;
        w->window_start = known_steps > AGY_DEFAULT_STEP_WINDOW
            ? known_steps - AGY_DEFAULT_STEP_WINDOW : 0;

        if (!agy_create_wake_pipe(w->wake_pipe)) {
            pthread_mutex_destroy(&w->mu);
            free(w);
            pthread_mutex_unlock(&ag->mu);
            return NULL;
        }

        if (ag->watch_count == ag->watch_cap) {
            size_t ncap = ag->watch_cap > 0u ? ag->watch_cap * 2u : 8u;
            AgyWatch **grown = (AgyWatch **)realloc(ag->watches, ncap * sizeof(AgyWatch *));
            if (!grown) {
                agy_close_wake_pipe(w->wake_pipe);
                pthread_mutex_destroy(&w->mu);
                free(w);
                pthread_mutex_unlock(&ag->mu);
                return NULL;
            }
            ag->watches = grown;
            ag->watch_cap = ncap;
        }
        ag->watches[ag->watch_count++] = w;
        found = w;
    }

    char *cached_open = NULL;
    size_t cached_open_len = 0u;
    bool need_start = false;

    pthread_mutex_lock(&found->mu);
    if (is_subagent) {
        found->is_subagent = true;
    }
    if (title_hint && title_hint[0] != '\0' && found->title_hint[0] == '\0') {
        (void)snprintf(found->title_hint, sizeof(found->title_hint), "%s", title_hint);
    }
    if (cwd_hint && cwd_hint[0] != '\0' && found->cwd_hint[0] == '\0') {
        (void)snprintf(found->cwd_hint, sizeof(found->cwd_hint), "%s", cwd_hint);
    }
    if (app_data_dir_hint && agy_valid_app_dir(app_data_dir_hint) && found->app_data_dir[0] == '\0') {
        (void)snprintf(found->app_data_dir, sizeof(found->app_data_dir), "%s", app_data_dir_hint);
    }
    if (found->watch_mode == AGY_WATCH_OFFLINE && desired_mode != AGY_WATCH_OFFLINE) {
        found->watch_mode = desired_mode;
        if (desired_mode == AGY_WATCH_HUB) {
            found->have_snapshot = false;
            free(found->last_open_json);
            found->last_open_json = NULL;
            found->last_open_len = 0u;
        }
    }
    found->idle_since_ms = 0u;
    if (client) {
        bool already_sub = false;
        for (size_t i = 0u; i < found->client_count; i++) {
            if (found->clients[i] == client) {
                already_sub = true;
                break;
            }
        }
        if (!already_sub) {
            if (found->client_count == found->client_cap) {
                size_t ncap = found->client_cap > 0u ? found->client_cap * 2u : 4u;
                Client **grown = (Client **)realloc(found->clients, ncap * sizeof(Client *));
                if (grown) {
                    found->clients = grown;
                    found->client_cap = ncap;
                }
            }
            if (found->client_count < found->client_cap) {
                found->clients[found->client_count++] = client;
            }
        }
        if (found->have_snapshot && found->last_open_json && found->last_open_len > 0u) {
            cached_open = agy_strdup_n(found->last_open_json, found->last_open_len);
            cached_open_len = found->last_open_len;
        }
    }
    if (found->watch_mode == AGY_WATCH_HUB && !found->thread_started) {
        if (pthread_create(&found->thread, NULL, agy_watch_thread_main, found) == 0) {
            found->thread_started = true;
            need_start = true;
        }
    }
    pthread_mutex_unlock(&found->mu);
    /* Caller always receives a retained reference (must pair with agy_watch_unref). */
    found->refcount++;
    pthread_mutex_unlock(&ag->mu);

    (void)need_start;
    if (cached_open && client) {
        (void)agy_push_safe(ag, client, cached_open, cached_open_len);
        free(cached_open);
    }
    return found;
}

static AgyWatch *agy_watch_get_or_create_ex(
    AntigravityManager *ag,
    Client *client,
    const char *id,
    bool is_subagent,
    const char *title_hint,
    const char *cwd_hint
) {
    return agy_watch_get_or_create_mode(
        ag, client, id, AGY_WATCH_HUB, is_subagent, title_hint, cwd_hint, NULL
    );
}

static AgyWatch *agy_watch_get_or_create(AntigravityManager *ag, Client *client, const char *id) {
    return agy_watch_get_or_create_ex(ag, client, id, false, NULL, NULL);
}

static void agy_destroy_watch_list(AntigravityManager *ag, AgyWatch **to_destroy, size_t td_count) {
    if (!to_destroy || td_count == 0u) {
        free(to_destroy);
        return;
    }
    for (size_t i = 0u; i < td_count; i++) {
        atomic_store_explicit(&to_destroy[i]->stop, true, memory_order_release);
        agy_wake_signal(to_destroy[i]->wake_pipe[1]);
    }
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < td_count; i++) {
        to_destroy[i]->refcount--;
        while (to_destroy[i]->refcount > 0) {
            pthread_cond_wait(&ag->watch_ref_cv, &ag->mu);
        }
    }
    pthread_mutex_unlock(&ag->mu);
    for (size_t i = 0u; i < td_count; i++) {
        agy_watch_destroy(to_destroy[i]);
    }
    free(to_destroy);
}

static void agy_sweep_idle_watches(AntigravityManager *ag, bool force_all) {
    if (!ag) {
        return;
    }
    const uint64_t grace_ms = 90000u;
    const size_t max_warm_idle = 6u;
    uint64_t now_ms = monotonic_ms();

    AgyWatch **to_destroy = NULL;
    size_t td_count = 0u;
    size_t td_cap = 0u;

    typedef struct AgyCloseSess {
        char id[128];
        char app_dir[64];
        bool skip_perm;
    } AgyCloseSess;
    AgyCloseSess *close_sess = NULL;
    size_t cs_count = 0u;
    size_t cs_cap = 0u;

    pthread_mutex_lock(&ag->mu);
    size_t warm_idle_seen = 0u;
    size_t wi = 0u;
    for (size_t i = 0u; i < ag->watch_count; i++) {
        AgyWatch *w = ag->watches[i];
        bool evict = false;
        bool need_acp_close = false;
        char cs_app[64] = "";
        bool cs_skip = false;
        pthread_mutex_lock(&w->mu);
        bool acp_busy = (w->watch_mode == AGY_WATCH_ACP) &&
            (w->running || w->acp_active_prompts > 0 || w->acp_request_count > 0u || w->acp_loading);
        if (w->client_count == 0u && !acp_busy) {
            if (force_all || w->idle_since_ms == 0u || (now_ms - w->idle_since_ms) >= grace_ms ||
                warm_idle_seen >= max_warm_idle) {
                evict = true;
                if (w->watch_mode == AGY_WATCH_ACP && w->acp_session_loaded) {
                    need_acp_close = true;
                    (void)snprintf(cs_app, sizeof(cs_app), "%s", w->app_data_dir);
                    cs_skip = w->acp_skip_permissions;
                }
            } else {
                warm_idle_seen++;
            }
        }
        pthread_mutex_unlock(&w->mu);

        if (evict) {
            if (td_count == td_cap) {
                size_t ncap = td_cap > 0u ? td_cap * 2u : 4u;
                AgyWatch **g = (AgyWatch **)realloc(to_destroy, ncap * sizeof(AgyWatch *));
                if (g) {
                    to_destroy = g;
                    td_cap = ncap;
                }
            }
            if (td_count < td_cap) {
                to_destroy[td_count++] = w;
                if (need_acp_close) {
                    if (cs_count == cs_cap) {
                        size_t ncap = cs_cap > 0u ? cs_cap * 2u : 4u;
                        AgyCloseSess *gc = (AgyCloseSess *)realloc(close_sess, ncap * sizeof(*gc));
                        if (gc) {
                            close_sess = gc;
                            cs_cap = ncap;
                        }
                    }
                    if (cs_count < cs_cap) {
                        (void)snprintf(close_sess[cs_count].id, sizeof(close_sess[cs_count].id), "%s", w->id);
                        (void)snprintf(close_sess[cs_count].app_dir, sizeof(close_sess[cs_count].app_dir), "%s", cs_app);
                        close_sess[cs_count].skip_perm = cs_skip;
                        cs_count++;
                    }
                }
            } else {
                ag->watches[wi++] = w;
            }
        } else {
            ag->watches[wi++] = w;
        }
    }
    ag->watch_count = wi;
    pthread_mutex_unlock(&ag->mu);

    for (size_t i = 0u; i < cs_count; i++) {
        agy_acp_close_session_best_effort(ag, close_sess[i].id, close_sess[i].app_dir, close_sess[i].skip_perm);
    }
    free(close_sess);
    agy_destroy_watch_list(ag, to_destroy, td_count);
}

static void agy_watch_detach_client(AntigravityManager *ag, Client *client, const char *only_id) {
    bool stopping = atomic_load_explicit(&ag->stopping, memory_order_acquire);
    uint64_t now_ms = monotonic_ms();
    AgyWatch **to_destroy = NULL;
    size_t td_count = 0u;
    size_t td_cap = 0u;

    pthread_mutex_lock(&ag->mu);
    size_t wi = 0u;
    for (size_t i = 0u; i < ag->watch_count; i++) {
        AgyWatch *w = ag->watches[i];
        bool match_id = (!only_id || only_id[0] == '\0' || strcmp(w->id, only_id) == 0);
        bool evict_now = false;
        if (match_id) {
            pthread_mutex_lock(&w->mu);
            for (size_t ci = 0u; ci < w->client_count; ci++) {
                if (w->clients[ci] == client) {
                    w->clients[ci] = w->clients[--w->client_count];
                    break;
                }
            }
            if (w->client_count == 0u) {
                if (stopping) {
                    evict_now = true;
                } else {
                    /* Keep watch warm for 90s so Back -> Reopen serves cached live state in <1 ms */
                    w->idle_since_ms = now_ms > 0u ? now_ms : 1u;
                }
            }
            pthread_mutex_unlock(&w->mu);
        }
        if (evict_now) {
            if (td_count == td_cap) {
                size_t ncap = td_cap > 0u ? td_cap * 2u : 4u;
                AgyWatch **g = (AgyWatch **)realloc(to_destroy, ncap * sizeof(AgyWatch *));
                if (g) {
                    to_destroy = g;
                    td_cap = ncap;
                }
            }
            if (td_count < td_cap) {
                to_destroy[td_count++] = w;
            } else {
                ag->watches[wi++] = w;
            }
        } else {
            ag->watches[wi++] = w;
        }
    }
    ag->watch_count = wi;
    pthread_mutex_unlock(&ag->mu);

    agy_destroy_watch_list(ag, to_destroy, td_count);
}

static void agy_watch_unref(AntigravityManager *ag, AgyWatch *w) {
    if (!ag || !w) {
        return;
    }
    pthread_mutex_lock(&ag->mu);
    w->refcount--;
    if (w->refcount == 0) {
        pthread_cond_broadcast(&ag->watch_ref_cv);
    }
    pthread_mutex_unlock(&ag->mu);
}

/* --- Detached async WS operation framework --- */

static void agy_job_enter(AntigravityManager *ag) {
    pthread_mutex_lock(&ag->jobs_mu);
    ag->active_jobs++;
    pthread_mutex_unlock(&ag->jobs_mu);
}

static void agy_job_leave(AntigravityManager *ag) {
    pthread_mutex_lock(&ag->jobs_mu);
    ag->active_jobs--;
    if (ag->active_jobs == 0) {
        pthread_cond_broadcast(&ag->jobs_cv);
    }
    pthread_mutex_unlock(&ag->jobs_mu);
}

static size_t agy_extract_str_arr12(yyjson_val *arr_val, const char *out_ptrs[12]);
static void agy_extract_first_workspace_uri(const char *wuris, char *out_cwd, size_t cwd_cap);

/* --- Lazy agy ACP fallback engine (ONLY when Antigravity Desktop Hub LS is closed) --- */

static bool agy_acp_has_active_work_locked(const AntigravityManager *ag) {
    if (!ag) {
        return false;
    }
    for (size_t i = 0u; i < 2u; i++) {
        if (ag->acp_slots[i].in_use > 0) {
            return true;
        }
    }
    for (size_t i = 0u; i < ag->watch_count; i++) {
        AgyWatch *w = ag->watches[i];
        if (w->watch_mode != AGY_WATCH_ACP) {
            continue;
        }
        pthread_mutex_lock(&w->mu);
        bool busy = w->running || w->acp_active_prompts > 0 ||
                    w->acp_request_count > 0u || w->acp_loading;
        pthread_mutex_unlock(&w->mu);
        if (busy) {
            return true;
        }
    }
    return false;
}

static void agy_acp_queue_dead_locked(AntigravityManager *ag, AgyAcpClient *client) {
    if (!ag || !client) {
        return;
    }
    for (size_t i = 0u; i < ag->acp_dead_count; i++) {
        if (ag->acp_dead_clients[i] == client) {
            return;
        }
    }
    if (ag->acp_dead_count == ag->acp_dead_cap) {
        size_t ncap = ag->acp_dead_cap > 0u ? ag->acp_dead_cap * 2u : 4u;
        AgyAcpClient **grown = (AgyAcpClient **)realloc(
            ag->acp_dead_clients, ncap * sizeof(*grown)
        );
        if (!grown) {
            return;
        }
        ag->acp_dead_clients = grown;
        ag->acp_dead_cap = ncap;
    }
    ag->acp_dead_clients[ag->acp_dead_count++] = client;
}

static void agy_acp_reap_dead_clients(AntigravityManager *ag) {
    if (!ag) {
        return;
    }
    AgyAcpClient **dead = NULL;
    size_t dead_n = 0u;

    pthread_mutex_lock(&ag->mu);
    if (ag->acp_dead_in_use == 0 && ag->acp_dead_count > 0u) {
        dead = ag->acp_dead_clients;
        dead_n = ag->acp_dead_count;
        ag->acp_dead_clients = NULL;
        ag->acp_dead_count = 0u;
        ag->acp_dead_cap = 0u;
    }
    pthread_mutex_unlock(&ag->mu);

    for (size_t i = 0u; i < dead_n; i++) {
        agy_acp_close(dead[i]);
    }
    free(dead);
}

static void agy_acp_reap_idle_daemon(AntigravityManager *ag, bool force_dormant) {
    if (!ag) {
        return;
    }
    agy_acp_reap_dead_clients(ag);

    AgyAcpClient *to_close[2] = { NULL, NULL };
    size_t close_n = 0u;
    uint64_t now_ms = monotonic_ms();

    pthread_mutex_lock(&ag->mu);
    for (size_t si = 0u; si < 2u; si++) {
        AgyAcpDaemonSlot *slot = &ag->acp_slots[si];
        if (!slot->client || slot->in_use > 0) {
            continue;
        }
        if (agy_acp_is_closed(slot->client)) {
            to_close[close_n++] = slot->client;
            slot->client = NULL;
            slot->idle_since_ms = 0u;
            continue;
        }

        bool busy = false;
        for (size_t wi = 0u; wi < ag->watch_count; wi++) {
            AgyWatch *w = ag->watches[wi];
            if (w->watch_mode != AGY_WATCH_ACP) {
                continue;
            }
            pthread_mutex_lock(&w->mu);
            bool matches_slot = (w->acp_skip_permissions == slot->skip_permissions);
            if (matches_slot &&
                (w->client_count > 0u || w->running || w->acp_active_prompts > 0 ||
                 w->acp_request_count > 0u || w->acp_loading)) {
                busy = true;
            }
            pthread_mutex_unlock(&w->mu);
            if (busy) {
                break;
            }
        }

        if (busy) {
            slot->idle_since_ms = 0u;
            continue;
        }
        if (slot->idle_since_ms == 0u) {
            slot->idle_since_ms = now_ms > 0u ? now_ms : 1u;
        }
        uint64_t last_rpc = agy_acp_last_rpc_ms(slot->client);
        bool rpc_idle = (last_rpc == 0u || now_ms <= last_rpc || (now_ms - last_rpc) >= AGY_ACP_IDLE_TIMEOUT_MS);
        bool slot_idle = (now_ms >= slot->idle_since_ms && (now_ms - slot->idle_since_ms) >= AGY_ACP_IDLE_TIMEOUT_MS);
        if (force_dormant || (slot_idle && rpc_idle)) {
            to_close[close_n++] = slot->client;
            slot->client = NULL;
            slot->idle_since_ms = 0u;
            /* Mark any remaining idle ACP watches on this slot as unloaded */
            for (size_t wi = 0u; wi < ag->watch_count; wi++) {
                AgyWatch *w = ag->watches[wi];
                if (w->watch_mode != AGY_WATCH_ACP) {
                    continue;
                }
                pthread_mutex_lock(&w->mu);
                if (w->acp_skip_permissions == slot->skip_permissions) {
                    w->acp_session_loaded = false;
                }
                pthread_mutex_unlock(&w->mu);
            }
        }
    }
    pthread_mutex_unlock(&ag->mu);

    for (size_t i = 0u; i < close_n; i++) {
        agy_acp_close(to_close[i]);
    }
}

static void agy_acp_stop_all(AntigravityManager *ag) {
    if (!ag) {
        return;
    }
    AgyAcpClient *slots_close[2] = { NULL, NULL };
    size_t sc_n = 0u;
    AgyAcpClient **dead = NULL;
    size_t dead_n = 0u;

    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < 2u; i++) {
        if (ag->acp_slots[i].client) {
            slots_close[sc_n++] = ag->acp_slots[i].client;
            ag->acp_slots[i].client = NULL;
            ag->acp_slots[i].idle_since_ms = 0u;
            ag->acp_slots[i].in_use = 0;
        }
    }
    dead = ag->acp_dead_clients;
    dead_n = ag->acp_dead_count;
    ag->acp_dead_clients = NULL;
    ag->acp_dead_count = 0u;
    ag->acp_dead_cap = 0u;
    ag->acp_dead_in_use = 0;
    pthread_mutex_unlock(&ag->mu);

    for (size_t i = 0u; i < sc_n; i++) {
        agy_acp_close(slots_close[i]);
    }
    for (size_t i = 0u; i < dead_n; i++) {
        agy_acp_close(dead[i]);
    }
    free(dead);
}

static AgyAcpClient *agy_acp_slot_borrow_existing(AntigravityManager *ag, bool skip_permissions) {
    if (!ag) {
        return NULL;
    }
    size_t idx = skip_permissions ? 1u : 0u;
    AgyAcpClient *c = NULL;
    pthread_mutex_lock(&ag->mu);
    AgyAcpDaemonSlot *slot = &ag->acp_slots[idx];
    if (slot->client && !agy_acp_is_closed(slot->client)) {
        slot->in_use++;
        slot->idle_since_ms = 0u;
        c = slot->client;
    }
    pthread_mutex_unlock(&ag->mu);
    return c;
}

static void agy_acp_slot_release(AntigravityManager *ag, bool skip_permissions, AgyAcpClient *c) {
    if (!ag || !c) {
        return;
    }
    size_t idx = skip_permissions ? 1u : 0u;
    bool need_reap = false;
    pthread_mutex_lock(&ag->mu);
    AgyAcpDaemonSlot *slot = &ag->acp_slots[idx];
    if (slot->client == c) {
        if (slot->in_use > 0) {
            slot->in_use--;
        }
    } else {
        if (ag->acp_dead_in_use > 0) {
            ag->acp_dead_in_use--;
        }
    }
    if (ag->acp_dead_in_use == 0 && ag->acp_dead_count > 0u) {
        need_reap = true;
    }
    pthread_mutex_unlock(&ag->mu);
    if (need_reap) {
        agy_acp_reap_dead_clients(ag);
    }
}

static void agy_acp_close_session_best_effort(
    AntigravityManager *ag,
    const char *session_id,
    const char *app_data_dir,
    bool skip_permissions
) {
    (void)app_data_dir;
    if (!ag || !session_id || session_id[0] == '\0') {
        return;
    }
    AgyAcpClient *client = agy_acp_slot_borrow_existing(ag, skip_permissions);
    if (!client) {
        return;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc) {
        yyjson_mut_val *r = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, r);
        yyjson_mut_obj_add_strcpy(doc, r, "sessionId", session_id);
        size_t len = 0u;
        char *jstr = yyjson_mut_to_str(doc, &len);
        yyjson_mut_doc_free(doc);
        if (jstr) {
            (void)agy_acp_call(client, "session/close", jstr, len, 2000, NULL, NULL, NULL, NULL, 0u);
            free(jstr);
        }
    }
    agy_acp_slot_release(ag, skip_permissions, client);
}

static bool agy_acp_item_clone(AgyItem *dst, const AgyItem *src) {
    memset(dst, 0, sizeof(*dst));
    if (!src) {
        return true;
    }
    dst->id = agy_strdup(src->id);
    dst->k = agy_strdup(src->k);
    dst->text = agy_strdup(src->text);
    dst->title = agy_strdup(src->title);
    dst->body = agy_strdup(src->body);
    dst->status = agy_strdup(src->status);
    dst->has_exit = src->has_exit;
    dst->exit_code = src->exit_code;
    if (src->image_count > 0u && src->images) {
        dst->images = (char **)calloc(src->image_count, sizeof(char *));
        if (dst->images) {
            for (size_t i = 0u; i < src->image_count; i++) {
                dst->images[dst->image_count++] = agy_strdup(src->images[i]);
            }
        }
    }
    if (src->audio_count > 0u && src->audio) {
        dst->audio = (char **)calloc(src->audio_count, sizeof(char *));
        if (dst->audio) {
            for (size_t i = 0u; i < src->audio_count; i++) {
                dst->audio[dst->audio_count++] = agy_strdup(src->audio[i]);
            }
        }
    }
    return true;
}

static bool agy_acp_turn_clone(AgyTurn *dst, const AgyTurn *src) {
    memset(dst, 0, sizeof(*dst));
    if (!src) {
        return true;
    }
    dst->key = agy_strdup(src->key);
    dst->turn_id = agy_strdup(src->turn_id);
    dst->status = agy_strdup(src->status);
    dst->started_at = src->started_at;
    dst->duration_ms = src->duration_ms;
    dst->error = agy_strdup(src->error);
    dst->has_diff = src->has_diff;
    if (src->item_count > 0u && src->items) {
        dst->items = (AgyItem *)calloc(src->item_count, sizeof(AgyItem));
        if (dst->items) {
            dst->item_cap = src->item_count;
            for (size_t i = 0u; i < src->item_count; i++) {
                (void)agy_acp_item_clone(&dst->items[dst->item_count++], &src->items[i]);
            }
        }
    }
    return true;
}

static bool agy_acp_request_clone(AgyRequest *dst, const AgyRequest *src) {
    memset(dst, 0, sizeof(*dst));
    if (!src) {
        return true;
    }
    dst->id = agy_strdup(src->id);
    dst->method = agy_strdup(src->method);
    dst->kind = agy_strdup(src->kind);
    dst->title = agy_strdup(src->title);
    dst->body = agy_strdup(src->body);
    dst->step_index = src->step_index;
    if (src->option_count > 0u && src->options) {
        dst->options = (AgyRequestOption *)calloc(src->option_count, sizeof(AgyRequestOption));
        if (dst->options) {
            for (size_t i = 0u; i < src->option_count; i++) {
                dst->options[dst->option_count].id = agy_strdup(src->options[i].id);
                dst->options[dst->option_count].name = agy_strdup(src->options[i].name);
                dst->options[dst->option_count].kind = agy_strdup(src->options[i].kind);
                dst->option_count++;
            }
        }
    }
    if (src->question_count > 0u && src->questions) {
        dst->questions = (AgyQuestion *)calloc(src->question_count, sizeof(AgyQuestion));
        if (dst->questions) {
            for (size_t i = 0u; i < src->question_count; i++) {
                const AgyQuestion *sq = &src->questions[i];
                AgyQuestion *dq = &dst->questions[dst->question_count++];
                dq->id = agy_strdup(sq->id);
                dq->header = agy_strdup(sq->header);
                dq->question = agy_strdup(sq->question);
                dq->field_type = agy_strdup(sq->field_type);
                dq->other = sq->other;
                dq->secret = sq->secret;
                dq->multi_select = sq->multi_select;
                dq->free_text = sq->free_text;
                dq->required = sq->required;
                if (sq->option_count > 0u && sq->options) {
                    dq->options = (char **)calloc(sq->option_count, sizeof(char *));
                    if (dq->options) {
                        for (size_t oi = 0u; oi < sq->option_count; oi++) {
                            dq->options[dq->option_count++] = agy_strdup(sq->options[oi]);
                        }
                    }
                }
                if (sq->option_value_count > 0u && sq->option_values) {
                    dq->option_values = (char **)calloc(sq->option_value_count, sizeof(char *));
                    if (dq->option_values) {
                        for (size_t oi = 0u; oi < sq->option_value_count; oi++) {
                            dq->option_values[dq->option_value_count++] = agy_strdup(sq->option_values[oi]);
                        }
                    }
                }
                if (sq->desc_count > 0u && sq->descriptions) {
                    dq->descriptions = (char **)calloc(sq->desc_count, sizeof(char *));
                    if (dq->descriptions) {
                        for (size_t oi = 0u; oi < sq->desc_count; oi++) {
                            dq->descriptions[dq->desc_count++] = agy_strdup(sq->descriptions[oi]);
                        }
                    }
                }
            }
        }
    }
    return true;
}

static bool agy_acp_resolve_permission_option(
    const AgyRequestOption *options,
    size_t option_count,
    const char *option_id,
    const char *decision,
    char *out_option_id,
    size_t out_cap,
    bool *out_cancelled,
    char *err_buf,
    size_t err_cap
) {
    if (out_option_id && out_cap > 0u) out_option_id[0] = '\0';
    if (out_cancelled) *out_cancelled = false;
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';

    const char *oid = option_id ? option_id : "";
    const char *dec = decision ? decision : "";
    while (*oid == ' ' || *oid == '\t') oid++;
    while (*dec == ' ' || *dec == '\t') dec++;

    if (oid[0] != '\0') {
        if (option_count > 0u && options) {
            for (size_t i = 0u; i < option_count; i++) {
                if (options[i].id && strcmp(options[i].id, oid) == 0) {
                    (void)snprintf(out_option_id, out_cap, "%s", oid);
                    return true;
                }
            }
            if (err_buf && err_cap > 0u) {
                (void)snprintf(err_buf, err_cap, "Unknown Approval Option");
            }
            return false;
        }
        (void)snprintf(out_option_id, out_cap, "%s", oid);
        return true;
    }

    if (strcmp(dec, "cancel") == 0) {
        if (out_cancelled) *out_cancelled = true;
        return true;
    }

    if (strcmp(dec, "accept") == 0 || strcmp(dec, "acceptForSession") == 0) {
        const char *k1 = (strcmp(dec, "acceptForSession") == 0) ? "allow_always" : "allow_once";
        const char *k2 = (strcmp(dec, "acceptForSession") == 0) ? "allow_once" : "allow_always";
        for (size_t i = 0u; i < option_count; i++) {
            if (options[i].kind && strcasecmp(options[i].kind, k1) == 0 && options[i].id) {
                (void)snprintf(out_option_id, out_cap, "%s", options[i].id);
                return true;
            }
        }
        for (size_t i = 0u; i < option_count; i++) {
            if (options[i].kind && strcasecmp(options[i].kind, k2) == 0 && options[i].id) {
                (void)snprintf(out_option_id, out_cap, "%s", options[i].id);
                return true;
            }
        }
        for (size_t i = 0u; i < option_count; i++) {
            if (options[i].kind && strcasestr(options[i].kind, "allow") != NULL && options[i].id) {
                (void)snprintf(out_option_id, out_cap, "%s", options[i].id);
                return true;
            }
        }
        if (option_count > 0u && options && options[0].id) {
            (void)snprintf(out_option_id, out_cap, "%s", options[0].id);
            return true;
        }
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "No Approval Option Available");
        }
        return false;
    }

    if (strcmp(dec, "decline") == 0) {
        static const char *const kRejects[] = { "reject_once", "reject_always" };
        for (size_t ki = 0u; ki < 2u; ki++) {
            for (size_t i = 0u; i < option_count; i++) {
                if (options[i].kind && strcasecmp(options[i].kind, kRejects[ki]) == 0 && options[i].id) {
                    (void)snprintf(out_option_id, out_cap, "%s", options[i].id);
                    return true;
                }
            }
        }
        for (size_t i = 0u; i < option_count; i++) {
            if (options[i].kind && strcasestr(options[i].kind, "reject") != NULL && options[i].id) {
                (void)snprintf(out_option_id, out_cap, "%s", options[i].id);
                return true;
            }
        }
        if (out_cancelled) *out_cancelled = true;
        return true;
    }

    if (err_buf && err_cap > 0u) {
        (void)snprintf(err_buf, err_cap, "Unknown Approval Decision");
    }
    return false;
}

static char *agy_acp_format_simple_diff(const char *path, const char *old_text, bool has_old, const char *new_text) {
    const char *p = (path && path[0] != '\0') ? path : "file";
    const char *ot = (has_old && old_text) ? old_text : "";
    const char *nt = new_text ? new_text : "";
    if (strcmp(ot, nt) == 0) {
        return NULL;
    }
    StrBuf b;
    strbuf_init(&b);
    (void)strbuf_append_str(&b, "--- ");
    (void)strbuf_append_str(&b, (has_old && ot[0] != '\0') ? p : "/dev/null");
    (void)strbuf_append_str(&b, "\n+++ ");
    (void)strbuf_append_str(&b, nt[0] != '\0' ? p : "/dev/null");
    (void)strbuf_append_str(&b, "\n@@ -1 +1 @@\n");

    const char *s = ot;
    while (*s && b.len < AGY_MAX_DIFF_BYTES) {
        const char *nl = strchr(s, '\n');
        size_t len = nl ? (size_t)(nl - s) : strlen(s);
        if (len > 0u && s[len - 1u] == '\r') len--;
        (void)strbuf_append(&b, "-", 1u);
        (void)strbuf_append(&b, s, len);
        (void)strbuf_append(&b, "\n", 1u);
        s = nl ? nl + 1 : s + strlen(s);
    }
    s = nt;
    while (*s && b.len < AGY_MAX_DIFF_BYTES) {
        const char *nl = strchr(s, '\n');
        size_t len = nl ? (size_t)(nl - s) : strlen(s);
        if (len > 0u && s[len - 1u] == '\r') len--;
        (void)strbuf_append(&b, "+", 1u);
        (void)strbuf_append(&b, s, len);
        (void)strbuf_append(&b, "\n", 1u);
        s = nl ? nl + 1 : s + strlen(s);
    }
    char *clipped = agy_clip_head(b.data ? b.data : "", AGY_MAX_DIFF_BYTES);
    strbuf_free(&b);
    return clipped;
}

static AgyTurn *agy_acp_ensure_active_turn_locked(AgyWatch *w) {
    if (w->acp_active_turn_key[0] != '\0') {
        for (size_t i = w->acp_live_turn_count; i-- > 0u; ) {
            if (w->acp_live_turns[i].key && strcmp(w->acp_live_turns[i].key, w->acp_active_turn_key) == 0) {
                return &w->acp_live_turns[i];
            }
        }
    }
    w->acp_turn_seq++;
    char key[48];
    (void)snprintf(key, sizeof(key), "acp-%lld", (long long)w->acp_turn_seq);
    (void)snprintf(w->acp_active_turn_key, sizeof(w->acp_active_turn_key), "%s", key);
    w->acp_stream_msg_idx = -1;
    w->acp_stream_thought_idx = -1;
    AgyTurn *t = agy_turns_push(&w->acp_live_turns, &w->acp_live_turn_count, &w->acp_live_turn_cap, key, unix_time_ms());
    if (t) {
        free(t->status);
        t->status = agy_strdup("inProgress");
    }
    return t;
}

static void agy_out_msgs_push(
    char ***msgs,
    size_t **lens,
    size_t *count,
    size_t *cap,
    char *mstr,
    size_t mlen
) {
    if (!mstr) {
        return;
    }
    if (*count == *cap) {
        size_t ncap = *cap > 0u ? (*cap) * 2u : 8u;
        char **gm = (char **)realloc(*msgs, ncap * sizeof(char *));
        if (gm) {
            *msgs = gm;
        }
        size_t *gl = (size_t *)realloc(*lens, ncap * sizeof(size_t));
        if (gl) {
            *lens = gl;
        }
        if (!gm || !gl) {
            free(mstr);
            return;
        }
        *cap = ncap;
    }
    (*msgs)[*count] = mstr;
    (*lens)[*count] = mlen;
    (*count)++;
}

static void agy_acp_publish_watch(AgyWatch *w, bool force_open, bool is_more) {
    if (!w || !w->ag) {
        return;
    }
    AntigravityManager *ag = w->ag;
    char home_copy[PATH_MAX] = "";
    char title_hint[256] = "";
    char cwd_hint[PATH_MAX] = "";
    char pref_model[128] = "";
    char pref_effort[32] = "";
    bool pref_has_effort = false;
    char pref_perm[32] = "";

    pthread_mutex_lock(&ag->mu);
    (void)snprintf(home_copy, sizeof(home_copy), "%s", ag->home_dir);
    for (size_t i = 0u; i < ag->thread_count; i++) {
        if (strcmp(ag->threads[i].id, w->id) == 0) {
            (void)snprintf(title_hint, sizeof(title_hint), "%s", ag->threads[i].title);
            (void)snprintf(cwd_hint, sizeof(cwd_hint), "%s", ag->threads[i].cwd);
            break;
        }
    }
    for (size_t i = 0u; i < ag->pref_count; i++) {
        if (strcmp(ag->prefs[i].id, w->id) == 0) {
            (void)snprintf(pref_model, sizeof(pref_model), "%s", ag->prefs[i].model);
            (void)snprintf(pref_effort, sizeof(pref_effort), "%s", ag->prefs[i].effort);
            pref_has_effort = ag->prefs[i].has_effort;
            (void)snprintf(pref_perm, sizeof(pref_perm), "%s", ag->prefs[i].permission_mode);
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);

    char effective_cwd[PATH_MAX] = "";
    char cached_swarm_parent[128] = "";
    char acp_stream_model[128] = "";
    char acp_stream_effort[32] = "";
    bool need_db_swarm = false;
    AgyCommand *acp_cmds_copy = NULL;
    size_t acp_cmds_n = 0u;

    pthread_mutex_lock(&w->mu);
    (void)snprintf(effective_cwd, sizeof(effective_cwd), "%s",
                   w->cwd_hint[0] ? w->cwd_hint : cwd_hint);
    (void)snprintf(cached_swarm_parent, sizeof(cached_swarm_parent), "%s", w->swarm_parent_id);
    (void)snprintf(acp_stream_model, sizeof(acp_stream_model), "%s", w->stream_model);
    (void)snprintf(acp_stream_effort, sizeof(acp_stream_effort), "%s", w->stream_effort);
    need_db_swarm = (w->is_subagent && !w->swarm_db_checked);
    if (w->acp_command_count > 0u && w->acp_commands) {
        acp_cmds_copy = (AgyCommand *)calloc(w->acp_command_count, sizeof(AgyCommand));
        if (acp_cmds_copy) {
            for (size_t i = 0u; i < w->acp_command_count; i++) {
                acp_cmds_copy[acp_cmds_n].name = agy_strdup(w->acp_commands[i].name);
                acp_cmds_copy[acp_cmds_n].description = agy_strdup(w->acp_commands[i].description);
                acp_cmds_copy[acp_cmds_n].input_hint = agy_strdup(w->acp_commands[i].input_hint);
                acp_cmds_n++;
            }
        }
    }
    pthread_mutex_unlock(&w->mu);

    AgyCommand *merged_cmds = NULL;
    size_t merged_cmd_count = 0u;
    agy_collect_commands(ag, effective_cwd, acp_cmds_copy, acp_cmds_n, &merged_cmds, &merged_cmd_count);
    agy_commands_free(acp_cmds_copy, acp_cmds_n);

    char resolved_swarm_coord[128] = "";
    bool acp_has_swarm = agy_conv_has_swarm(home_copy, w->id);
    if (!acp_has_swarm && cached_swarm_parent[0] != '\0') {
        acp_has_swarm = agy_conv_has_swarm(home_copy, cached_swarm_parent);
    }
    if (!acp_has_swarm) {
        acp_has_swarm = agy_resolve_swarm_coord(
            ag, home_copy, w->id, need_db_swarm,
            resolved_swarm_coord, sizeof(resolved_swarm_coord)
        );
    }

    char **out_msgs = NULL;
    size_t *out_lens = NULL;
    size_t out_count = 0u;
    size_t out_cap = 0u;

    bool emit_completed = false;
    bool emit_failed = false;
    bool emit_attention = false;
    char ev_title[256] = "";
    char ev_text[320] = "";
    char ev_cwd[PATH_MAX] = "";

    char resolved_acp_model[128] = "";
    char resolved_acp_effort[32] = "";
    {
        bool hub_live_acp = agy_hub_is_live(ag, false);
        const char *cand_m = acp_stream_model[0] ? acp_stream_model : pref_model;
        const char *cand_e = acp_stream_effort[0] ? acp_stream_effort : pref_effort;
        bool ok_m = agy_normalize_model_for_publish(
            ag, cand_m, cand_e, hub_live_acp,
            resolved_acp_model, sizeof(resolved_acp_model),
            resolved_acp_effort, sizeof(resolved_acp_effort)
        );
        if (!ok_m && acp_stream_model[0] != '\0' && pref_model[0] != '\0') {
            (void)agy_normalize_model_for_publish(
                ag, pref_model, pref_has_effort ? pref_effort : cand_e, hub_live_acp,
                resolved_acp_model, sizeof(resolved_acp_model),
                resolved_acp_effort, sizeof(resolved_acp_effort)
            );
        }
        if (pref_has_effort && acp_stream_effort[0] == '\0') {
            (void)snprintf(resolved_acp_effort, sizeof(resolved_acp_effort), "%s", pref_effort);
        }
    }

    pthread_mutex_lock(&w->mu);
    bool prev_running = w->pub_running;
    bool prev_attention = w->attention;
    bool had_snapshot = w->have_snapshot;
    w->dirty_pending = false;

    AgyMeta meta;
    memset(&meta, 0, sizeof(meta));
    (void)snprintf(meta.title, sizeof(meta.title), "%s",
                   w->title_hint[0] ? w->title_hint : (title_hint[0] ? title_hint : "Antigravity Conversation"));
    (void)snprintf(meta.cwd, sizeof(meta.cwd), "%s", effective_cwd);
    (void)snprintf(meta.model, sizeof(meta.model), "%s", resolved_acp_model);
    (void)snprintf(meta.effort, sizeof(meta.effort), "%s", resolved_acp_effort);
    if (resolved_acp_model[0] != '\0') {
        (void)snprintf(w->stream_model, sizeof(w->stream_model), "%s", resolved_acp_model);
        (void)snprintf(w->stream_effort, sizeof(w->stream_effort), "%s", resolved_acp_effort);
    }
    (void)snprintf(meta.permission_mode, sizeof(meta.permission_mode), "%s",
                   w->acp_permission_mode[0] ? w->acp_permission_mode : (pref_perm[0] ? pref_perm : "default"));
    (void)snprintf(meta.mode, sizeof(meta.mode), "%s",
                   (w->acp_session_loaded || w->running) ? "live" : "tail");
    meta.ctx_used = w->ctx_used;
    meta.ctx_max = w->ctx_max;
    meta.turn_at = w->acp_recency_ms;
    meta.has_older = w->acp_has_older;
    meta.running = w->running || (w->acp_active_prompts > 0);
    meta.read_only = w->is_subagent;
    meta.has_swarm = acp_has_swarm;
    if (need_db_swarm) {
        w->swarm_db_checked = true;
    }
    if (resolved_swarm_coord[0] != '\0' && strcmp(resolved_swarm_coord, w->id) != 0) {
        (void)snprintf(w->swarm_parent_id, sizeof(w->swarm_parent_id), "%s", resolved_swarm_coord);
    }
    meta.commands = merged_cmds;
    meta.command_count = merged_cmd_count;
    merged_cmds = NULL;
    merged_cmd_count = 0u;

    if (w->acp_request_count > 0u && w->acp_requests) {
        meta.requests = (AgyRequest *)calloc(w->acp_request_count, sizeof(AgyRequest));
        if (meta.requests) {
            for (size_t i = 0u; i < w->acp_request_count; i++) {
                (void)agy_acp_request_clone(&meta.requests[meta.request_count++], &w->acp_requests[i]);
            }
        }
    }

    size_t total_turns = w->acp_disk_turn_count + w->acp_live_turn_count;
    AgyTurn *turns = total_turns > 0u ? (AgyTurn *)calloc(total_turns, sizeof(AgyTurn)) : NULL;
    size_t turn_count = 0u;
    if (turns) {
        for (size_t i = 0u; i < w->acp_disk_turn_count; i++) {
            (void)agy_acp_turn_clone(&turns[turn_count++], &w->acp_disk_turns[i]);
        }
        for (size_t i = 0u; i < w->acp_live_turn_count; i++) {
            (void)agy_acp_turn_clone(&turns[turn_count++], &w->acp_live_turns[i]);
        }
    }

    bool now_attention = (meta.request_count > 0u && meta.requests != NULL);
    w->attention = now_attention;
    if (now_attention) {
        (void)snprintf(w->attn_msg, sizeof(w->attn_msg), "%s",
                       meta.requests[0].title ? meta.requests[0].title : "Waiting for input");
    } else {
        w->attn_msg[0] = '\0';
    }

    if (had_snapshot && !w->is_subagent) {
        if (prev_running && !meta.running && !now_attention) {
            if (w->last_err_msg[0] != '\0') {
                emit_failed = true;
                (void)snprintf(ev_text, sizeof(ev_text), "%s", w->last_err_msg);
            } else if (!w->acp_cancelled) {
                emit_completed = true;
                (void)snprintf(ev_text, sizeof(ev_text), "%s", w->last_assistant_msg);
            }
            if (emit_completed || emit_failed) {
                (void)snprintf(ev_title, sizeof(ev_title), "%s", meta.title);
                (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", meta.cwd);
            }
        }
        if (!prev_attention && now_attention) {
            emit_attention = true;
            (void)snprintf(ev_title, sizeof(ev_title), "%s", meta.title);
            (void)snprintf(ev_text, sizeof(ev_text), "%s", w->attn_msg);
            (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", meta.cwd);
        }
    }

    yyjson_mut_doc *odoc = yyjson_mut_doc_new(NULL);
    char *open_json = NULL;
    size_t open_len = 0u;
    if (odoc) {
        yyjson_mut_val *oroot = yyjson_mut_obj(odoc);
        yyjson_mut_doc_set_root(odoc, oroot);
        yyjson_mut_obj_add_str(odoc, oroot, "t", "open");
        yyjson_mut_obj_add_str(odoc, oroot, "provider", "antigravity");
        yyjson_mut_obj_add_strcpy(odoc, oroot, "id", w->id);
        yyjson_mut_obj_add_val(odoc, oroot, "meta", agy_meta_to_json(odoc, &meta));
        yyjson_mut_val *tarr = yyjson_mut_arr(odoc);
        for (size_t i = 0u; i < turn_count; i++) {
            yyjson_mut_arr_add_val(tarr, agy_turn_to_json(odoc, &turns[i]));
        }
        yyjson_mut_obj_add_val(odoc, oroot, "turns", tarr);
        yyjson_mut_obj_add_bool(odoc, oroot, "more", is_more);
        yyjson_mut_obj_add_bool(odoc, oroot, "hasMore", meta.has_older);
        open_json = yyjson_mut_to_str(odoc, &open_len);
        yyjson_mut_doc_free(odoc);
    }

    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    char *meta_json = NULL;
    if (mdoc) {
        yyjson_mut_doc_set_root(mdoc, agy_meta_to_json(mdoc, &meta));
        meta_json = yyjson_mut_to_str(mdoc, NULL);
        yyjson_mut_doc_free(mdoc);
    }

    bool structural_shrink = (turn_count < w->pub_turn_count);
    bool key_shift = false;
    if (!structural_shrink) {
        for (size_t i = 0u; i < w->pub_turn_count; i++) {
            if (!turns[i].key || !w->pub_turns[i].key ||
                strcmp(turns[i].key, w->pub_turns[i].key) != 0) {
                key_shift = true;
                break;
            }
        }
    }

    if (force_open || !had_snapshot || structural_shrink || key_shift) {
        if (open_json) {
            agy_out_msgs_push(&out_msgs, &out_lens, &out_count, &out_cap,
                              agy_strdup_n(open_json, open_len), open_len);
        }
    } else {
        for (size_t i = 0u; i < turn_count; i++) {
            const AgyTurn *t = &turns[i];
            if (i >= w->pub_turn_count) {
                yyjson_mut_doc *tdoc = yyjson_mut_doc_new(NULL);
                if (tdoc) {
                    yyjson_mut_val *tr = yyjson_mut_obj(tdoc);
                    yyjson_mut_doc_set_root(tdoc, tr);
                    yyjson_mut_obj_add_str(tdoc, tr, "t", "turn");
                    yyjson_mut_obj_add_str(tdoc, tr, "provider", "antigravity");
                    yyjson_mut_obj_add_strcpy(tdoc, tr, "id", w->id);
                    yyjson_mut_obj_add_val(tdoc, tr, "turn", agy_turn_to_json(tdoc, t));
                    size_t mlen = 0u;
                    char *mstr = yyjson_mut_to_str(tdoc, &mlen);
                    yyjson_mut_doc_free(tdoc);
                    agy_out_msgs_push(&out_msgs, &out_lens, &out_count, &out_cap, mstr, mlen);
                }
                continue;
            }
            const AgyPubTurn *prev = &w->pub_turns[i];
            char *head_sig = agy_serialize_head_sig(t);
            if (head_sig && (!prev->head_json || strcmp(head_sig, prev->head_json) != 0)) {
                yyjson_mut_doc *hdoc = yyjson_mut_doc_new(NULL);
                if (hdoc) {
                    yyjson_mut_val *hr = yyjson_mut_obj(hdoc);
                    yyjson_mut_doc_set_root(hdoc, hr);
                    yyjson_mut_obj_add_str(hdoc, hr, "t", "head");
                    yyjson_mut_obj_add_str(hdoc, hr, "provider", "antigravity");
                    yyjson_mut_obj_add_strcpy(hdoc, hr, "id", w->id);
                    yyjson_mut_obj_add_strcpy(hdoc, hr, "key", t->key ? t->key : "");
                    yyjson_mut_obj_add_strcpy(hdoc, hr, "status", t->status ? t->status : "");
                    if (t->duration_ms > 0) yyjson_mut_obj_add_sint(hdoc, hr, "durationMs", t->duration_ms);
                    if (t->error && t->error[0] != '\0') yyjson_mut_obj_add_strcpy(hdoc, hr, "error", t->error);
                    if (t->has_diff) yyjson_mut_obj_add_bool(hdoc, hr, "hasDiff", true);
                    size_t mlen = 0u;
                    char *mstr = yyjson_mut_to_str(hdoc, &mlen);
                    yyjson_mut_doc_free(hdoc);
                    agy_out_msgs_push(&out_msgs, &out_lens, &out_count, &out_cap, mstr, mlen);
                }
            }
            free(head_sig);

            for (size_t j = 0u; j < t->item_count; j++) {
                char *isig = agy_serialize_item(&t->items[j]);
                bool changed = (j >= prev->item_count) ||
                               !prev->item_jsons[j] ||
                               !isig ||
                               strcmp(isig, prev->item_jsons[j]) != 0;
                free(isig);
                if (changed) {
                    yyjson_mut_doc *idoc = yyjson_mut_doc_new(NULL);
                    if (idoc) {
                        yyjson_mut_val *ir = yyjson_mut_obj(idoc);
                        yyjson_mut_doc_set_root(idoc, ir);
                        yyjson_mut_obj_add_str(idoc, ir, "t", "item");
                        yyjson_mut_obj_add_str(idoc, ir, "provider", "antigravity");
                        yyjson_mut_obj_add_strcpy(idoc, ir, "id", w->id);
                        yyjson_mut_obj_add_strcpy(idoc, ir, "key", t->key ? t->key : "");
                        yyjson_mut_obj_add_int(idoc, ir, "i", (int)j);
                        yyjson_mut_obj_add_val(idoc, ir, "item", agy_item_to_json(idoc, &t->items[j]));
                        size_t mlen = 0u;
                        char *mstr = yyjson_mut_to_str(idoc, &mlen);
                        yyjson_mut_doc_free(idoc);
                        agy_out_msgs_push(&out_msgs, &out_lens, &out_count, &out_cap, mstr, mlen);
                    }
                }
            }
        }

        if (meta_json && (!w->last_meta_json || strcmp(meta_json, w->last_meta_json) != 0)) {
            yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
            if (md) {
                yyjson_mut_val *mr = yyjson_mut_obj(md);
                yyjson_mut_doc_set_root(md, mr);
                yyjson_mut_obj_add_str(md, mr, "t", "meta");
                yyjson_mut_obj_add_str(md, mr, "provider", "antigravity");
                yyjson_mut_obj_add_strcpy(md, mr, "id", w->id);
                yyjson_mut_obj_add_val(md, mr, "meta", agy_meta_to_json(md, &meta));
                size_t mlen = 0u;
                char *mstr = yyjson_mut_to_str(md, &mlen);
                yyjson_mut_doc_free(md);
                agy_out_msgs_push(&out_msgs, &out_lens, &out_count, &out_cap, mstr, mlen);
            }
        }
    }

    AgyPubTurn *new_pub = turn_count > 0u ? (AgyPubTurn *)calloc(turn_count, sizeof(AgyPubTurn)) : NULL;
    if (new_pub) {
        for (size_t i = 0u; i < turn_count; i++) {
            new_pub[i].key = agy_strdup(turns[i].key);
            new_pub[i].head_json = agy_serialize_head_sig(&turns[i]);
            new_pub[i].item_count = turns[i].item_count;
            if (turns[i].item_count > 0u) {
                new_pub[i].item_jsons = (char **)calloc(turns[i].item_count, sizeof(char *));
                if (new_pub[i].item_jsons) {
                    for (size_t j = 0u; j < turns[i].item_count; j++) {
                        new_pub[i].item_jsons[j] = agy_serialize_item(&turns[i].items[j]);
                    }
                }
            }
        }
    }
    agy_pub_turns_free(w->pub_turns, w->pub_turn_count);
    w->pub_turns = new_pub;
    w->pub_turn_count = new_pub ? turn_count : 0u;
    free(w->last_open_json);
    w->last_open_json = open_json;
    w->last_open_len = open_json ? open_len : 0u;
    free(w->last_meta_json);
    w->last_meta_json = meta_json;
    w->have_snapshot = true;
    w->pub_running = meta.running;
    w->running = meta.running;
    w->last_flush_ms = monotonic_ms();

    char watch_id[128];
    (void)snprintf(watch_id, sizeof(watch_id), "%s", w->id);
    bool now_running = meta.running;
    pthread_mutex_unlock(&w->mu);

    agy_meta_free(&meta);
    for (size_t i = 0u; i < turn_count; i++) {
        agy_turn_free(&turns[i]);
    }
    free(turns);

    bool run_count_changed = false;
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->thread_count; i++) {
        if (strcmp(ag->threads[i].id, watch_id) == 0) {
            ag->threads[i].running = now_running;
            ag->threads[i].attention = now_attention;
            if (acp_has_swarm) {
                ag->threads[i].has_swarm = true;
            }
            break;
        }
    }
    if (emit_completed || emit_failed) {
        agy_prev_state_sync_locked(ag, watch_id, true, false, false, false);
    }
    if (emit_attention) {
        agy_prev_state_sync_locked(ag, watch_id, false, false, true, true);
    } else if (had_snapshot && prev_attention && !now_attention) {
        agy_prev_state_sync_locked(ag, watch_id, false, false, true, false);
    }
    run_count_changed = agy_update_running_count_locked(ag);
    pthread_mutex_unlock(&ag->mu);

    if (run_count_changed && ag->hub) {
        hub_notify_activity(ag->hub);
    }
    for (size_t i = 0u; i < out_count; i++) {
        if (ag->hub) {
            hub_broadcast_thread(ag->hub, "antigravity", watch_id, out_msgs[i], out_lens[i]);
        }
        free(out_msgs[i]);
    }
    free(out_msgs);
    free(out_lens);

    if (emit_completed) {
        agy_broadcast_event(ag, watch_id, "completed", ev_title, ev_text, ev_cwd);
    } else if (emit_failed) {
        agy_broadcast_event(ag, watch_id, "failed", ev_title, ev_text, ev_cwd);
    }
    if (emit_attention) {
        agy_broadcast_event(ag, watch_id, "attention", ev_title, ev_text, ev_cwd);
    }
}

static void agy_acp_parse_schema_options(yyjson_val *prop, AgyQuestion *q) {
    yyjson_val *enum_arr = yyjson_obj_get(prop, "enum");
    yyjson_val *enum_names = yyjson_obj_get(prop, "enumNames");
    if (yyjson_is_arr(enum_arr) && yyjson_arr_size(enum_arr) > 0u) {
        size_t n = yyjson_arr_size(enum_arr);
        q->options = (char **)calloc(n, sizeof(char *));
        q->option_values = (char **)calloc(n, sizeof(char *));
        q->descriptions = (char **)calloc(n, sizeof(char *));
        if (q->options && q->option_values && q->descriptions) {
            for (size_t i = 0u; i < n; i++) {
                yyjson_val *ev = yyjson_arr_get(enum_arr, i);
                char val_buf[128] = "";
                if (yyjson_is_str(ev)) {
                    (void)snprintf(val_buf, sizeof(val_buf), "%s", yyjson_get_str(ev));
                } else if (yyjson_is_int(ev)) {
                    (void)snprintf(val_buf, sizeof(val_buf), "%lld", (long long)yyjson_get_sint(ev));
                } else if (yyjson_is_real(ev)) {
                    (void)snprintf(val_buf, sizeof(val_buf), "%g", yyjson_get_real(ev));
                } else if (yyjson_is_bool(ev)) {
                    (void)snprintf(val_buf, sizeof(val_buf), "%s", yyjson_get_bool(ev) ? "true" : "false");
                }
                const char *lbl = val_buf;
                if (yyjson_is_arr(enum_names) && i < yyjson_arr_size(enum_names)) {
                    yyjson_val *nv = yyjson_arr_get(enum_names, i);
                    if (yyjson_is_str(nv) && yyjson_get_str(nv)[0] != '\0') {
                        lbl = yyjson_get_str(nv);
                    }
                }
                q->options[q->option_count++] = agy_strdup(lbl);
                q->option_values[q->option_value_count++] = agy_strdup(val_buf);
                q->descriptions[q->desc_count++] = agy_strdup("");
            }
        }
        return;
    }

    yyjson_val *variants = yyjson_obj_get(prop, "oneOf");
    if (!yyjson_is_arr(variants)) {
        variants = yyjson_obj_get(prop, "anyOf");
    }
    if (yyjson_is_arr(variants) && yyjson_arr_size(variants) > 0u) {
        size_t n = yyjson_arr_size(variants);
        q->options = (char **)calloc(n, sizeof(char *));
        q->option_values = (char **)calloc(n, sizeof(char *));
        q->descriptions = (char **)calloc(n, sizeof(char *));
        if (q->options && q->option_values && q->descriptions) {
            for (size_t i = 0u; i < n; i++) {
                yyjson_val *vv = yyjson_arr_get(variants, i);
                if (!yyjson_is_obj(vv)) continue;
                yyjson_val *cv = yyjson_obj_get(vv, "const");
                if (!cv) {
                    yyjson_val *ev = yyjson_obj_get(vv, "enum");
                    if (yyjson_is_arr(ev) && yyjson_arr_size(ev) == 1u) {
                        cv = yyjson_arr_get(ev, 0u);
                    }
                }
                if (!cv) continue;
                char val_buf[128] = "";
                if (yyjson_is_str(cv)) {
                    (void)snprintf(val_buf, sizeof(val_buf), "%s", yyjson_get_str(cv));
                } else if (yyjson_is_int(cv)) {
                    (void)snprintf(val_buf, sizeof(val_buf), "%lld", (long long)yyjson_get_sint(cv));
                } else if (yyjson_is_bool(cv)) {
                    (void)snprintf(val_buf, sizeof(val_buf), "%s", yyjson_get_bool(cv) ? "true" : "false");
                }
                const char *title = agy_jstr(vv, "title");
                const char *desc = agy_jstr(vv, "description");
                q->options[q->option_count++] = agy_strdup(title[0] ? title : val_buf);
                q->option_values[q->option_value_count++] = agy_strdup(val_buf);
                q->descriptions[q->desc_count++] = agy_strdup(desc);
            }
        }
    }
}

static AgyWatch *agy_acp_find_watch_ref(AntigravityManager *ag, const char *session_id) {
    if (!ag || !session_id || session_id[0] == '\0') {
        return NULL;
    }
    AgyWatch *found = NULL;
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->watch_count; i++) {
        if (ag->watches[i]->watch_mode == AGY_WATCH_ACP &&
            strcmp(ag->watches[i]->id, session_id) == 0) {
            found = ag->watches[i];
            found->refcount++;
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);
    return found;
}

static void agy_acp_on_event(
    void *ctx,
    AgyAcpEventKind kind,
    const char *req_id,
    const char *params_json,
    size_t params_len,
    const char *err_msg
) {
    AntigravityManager *ag = (AntigravityManager *)ctx;
    if (!ag || atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        return;
    }

    if (kind == AGY_ACP_EV_CLOSE) {
        /* Detach closed ACP clients and queue for reaping outside dispatch thread */
        AgyWatch **affected = NULL;
        size_t aff_n = 0u;
        pthread_mutex_lock(&ag->mu);
        for (size_t si = 0u; si < 2u; si++) {
            AgyAcpClient *c = ag->acp_slots[si].client;
            if (c && agy_acp_is_closed(c)) {
                ag->acp_slots[si].client = NULL;
                ag->acp_slots[si].idle_since_ms = 0u;
                ag->acp_dead_in_use += ag->acp_slots[si].in_use;
                ag->acp_slots[si].in_use = 0;
                agy_acp_queue_dead_locked(ag, c);
                for (size_t wi = 0u; wi < ag->watch_count; wi++) {
                    AgyWatch *w = ag->watches[wi];
                    if (w->watch_mode != AGY_WATCH_ACP) continue;
                    pthread_mutex_lock(&w->mu);
                    if (w->acp_skip_permissions == ag->acp_slots[si].skip_permissions) {
                        w->acp_session_loaded = false;
                        w->running = false;
                        w->acp_active_prompts = 0;
                        for (size_t ri = 0u; ri < w->acp_request_count; ri++) {
                            agy_request_free(&w->acp_requests[ri]);
                        }
                        free(w->acp_requests);
                        w->acp_requests = NULL;
                        w->acp_request_count = 0u;
                        if (err_msg && err_msg[0] != '\0') {
                            (void)snprintf(w->last_err_msg, sizeof(w->last_err_msg), "%s", err_msg);
                        }
                        AgyWatch **g = (AgyWatch **)realloc(affected, (aff_n + 1u) * sizeof(*g));
                        if (g) {
                            affected = g;
                            w->refcount++;
                            affected[aff_n++] = w;
                        }
                    }
                    pthread_mutex_unlock(&w->mu);
                }
            }
        }
        pthread_mutex_unlock(&ag->mu);
        for (size_t i = 0u; i < aff_n; i++) {
            agy_acp_publish_watch(affected[i], false, false);
            agy_watch_unref(ag, affected[i]);
        }
        free(affected);
        agy_wake_signal(ag->wake_pipe[1]);
        return;
    }

    if (!params_json || params_len == 0u) {
        return;
    }
    yyjson_doc *doc = yyjson_read(params_json, params_len, 0);
    if (!doc) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *sid = agy_jstr(root, "sessionId");
    if (sid[0] == '\0') {
        yyjson_val *meta_v = yyjson_obj_get(root, "_meta");
        sid = agy_jstr(meta_v, "sessionId");
        if (sid[0] == '\0') {
            sid = agy_jstr(yyjson_obj_get(meta_v, "antigravity"), "sessionId");
        }
    }
    if (sid[0] == '\0') {
        yyjson_doc_free(doc);
        return;
    }

    AgyWatch *w = agy_acp_find_watch_ref(ag, sid);
    if (!w) {
        yyjson_doc_free(doc);
        return;
    }

    if (kind == AGY_ACP_EV_UPDATE) {
        yyjson_val *upd = yyjson_obj_get(root, "update");
        const char *u_kind = agy_jstr(upd, "sessionUpdate");
        bool publish_now = false;
        bool structural = false;

        pthread_mutex_lock(&w->mu);
        w->acp_recency_ms = unix_time_ms();

        if (strcmp(u_kind, "agent_message_chunk") == 0 ||
            strcmp(u_kind, "agent_thought_chunk") == 0) {
            yyjson_val *cv = yyjson_obj_get(upd, "content");
            const char *chunk = yyjson_is_str(cv) ? yyjson_get_str(cv) : agy_jstr(cv, "text");
            if (chunk[0] == '\0') chunk = agy_jstr(upd, "text");
            if (chunk[0] != '\0' && !(w->acp_loading && w->acp_disk_turn_count > 0u)) {
                AgyTurn *t = agy_acp_ensure_active_turn_locked(w);
                if (t) {
                    bool is_thought = (strcmp(u_kind, "agent_thought_chunk") == 0);
                    int *idx_ptr = is_thought ? &w->acp_stream_thought_idx : &w->acp_stream_msg_idx;
                    if (*idx_ptr >= 0 && (size_t)(*idx_ptr) < t->item_count) {
                        AgyItem *it = &t->items[*idx_ptr];
                        size_t old_len = it->text ? strlen(it->text) : 0u;
                        size_t add_len = strlen(chunk);
                        char *grown = (char *)realloc(it->text, old_len + add_len + 1u);
                        if (grown) {
                            memcpy(grown + old_len, chunk, add_len + 1u);
                            it->text = grown;
                        }
                    } else {
                        AgyItem it;
                        memset(&it, 0, sizeof(it));
                        char iid[64];
                        (void)snprintf(iid, sizeof(iid), "%s:%s:%zu",
                                       t->key ? t->key : "acp",
                                       is_thought ? "thought" : "msg",
                                       t->item_count);
                        it.id = agy_strdup(iid);
                        it.k = agy_strdup(is_thought ? "reasoning" : "assistant");
                        it.text = agy_strdup(chunk);
                        if (agy_turn_add_item(t, &it)) {
                            *idx_ptr = (int)(t->item_count - 1u);
                        }
                        if (!is_thought) {
                            w->acp_stream_thought_idx = -1;
                        }
                    }
                    if (!is_thought && *idx_ptr >= 0 && (size_t)(*idx_ptr) < t->item_count &&
                        t->items[*idx_ptr].text) {
                        char *cl = agy_clip_plain(t->items[*idx_ptr].text, sizeof(w->last_assistant_msg) - 1u);
                        if (cl) {
                            (void)snprintf(w->last_assistant_msg, sizeof(w->last_assistant_msg), "%s", cl);
                            free(cl);
                        }
                    }
                }
            }
        } else if (strcmp(u_kind, "user_message_chunk") == 0) {
            if (!(w->acp_loading && w->acp_disk_turn_count > 0u)) {
                yyjson_val *cv = yyjson_obj_get(upd, "content");
                const char *chunk = yyjson_is_str(cv) ? yyjson_get_str(cv) : agy_jstr(cv, "text");
                if (chunk[0] == '\0') chunk = agy_jstr(upd, "text");
                if (chunk[0] != '\0') {
                    size_t cur_len = strlen(w->acp_stream_user_raw);
                    size_t add_len = strlen(chunk);
                    if (cur_len + add_len + 1u < sizeof(w->acp_stream_user_raw)) {
                        memcpy(w->acp_stream_user_raw + cur_len, chunk, add_len + 1u);
                    }
                }
            }
        } else if (strcmp(u_kind, "tool_call") == 0 || strcmp(u_kind, "tool_call_update") == 0) {
            if (!(w->acp_loading && w->acp_disk_turn_count > 0u)) {
                AgyTurn *t = agy_acp_ensure_active_turn_locked(w);
                if (t) {
                    const char *tcid = agy_jstr(upd, "toolCallId");
                    const char *tname = agy_jstr(upd, "name");
                    const char *tkind = agy_jstr(upd, "kind");
                    const char *ttitle = agy_jstr(upd, "title");
                    const char *tstatus = agy_jstr(upd, "status");

                    char item_id[96];
                    if (tcid[0] != '\0') {
                        (void)snprintf(item_id, sizeof(item_id), "acp-tool:%s", tcid);
                    } else {
                        (void)snprintf(item_id, sizeof(item_id), "acp-tool:%zu", t->item_count);
                    }

                    AgyItem *existing = NULL;
                    for (size_t i = 0u; i < t->item_count; i++) {
                        if (t->items[i].id && strcmp(t->items[i].id, item_id) == 0) {
                            existing = &t->items[i];
                            break;
                        }
                    }

                    const char *k_str = "tool";
                    if (strcasecmp(tkind, "execute") == 0 || strcasecmp(tname, "run_command") == 0) {
                        k_str = "cmd";
                    } else if (strcasecmp(tkind, "edit") == 0 || strcasecmp(tkind, "delete") == 0) {
                        k_str = "file";
                    } else if (strcasecmp(tkind, "read") == 0 || strcasecmp(tkind, "search") == 0) {
                        k_str = "search";
                    } else if (strcasecmp(tkind, "fetch") == 0) {
                        k_str = "web";
                    }

                    const char *mapped_st = "inProgress";
                    if (strcasecmp(tstatus, "completed") == 0 || strcasecmp(tstatus, "done") == 0) {
                        mapped_st = "completed";
                    } else if (strcasecmp(tstatus, "failed") == 0 || strcasecmp(tstatus, "error") == 0) {
                        mapped_st = "failed";
                    }

                    StrBuf body_buf;
                    strbuf_init(&body_buf);
                    bool saw_diff = false;
                    yyjson_val *carr = yyjson_obj_get(upd, "content");
                    if (yyjson_is_arr(carr)) {
                        size_t ci = 0u, cmax = 0u;
                        yyjson_val *cv = NULL;
                        yyjson_arr_foreach(carr, ci, cmax, cv) {
                            const char *ctype = agy_jstr(cv, "type");
                            if (strcmp(ctype, "diff") == 0) {
                                const char *dpath = agy_jstr(cv, "path");
                                yyjson_val *ov = yyjson_obj_get(cv, "oldText");
                                bool has_old = yyjson_is_str(ov);
                                const char *old_s = has_old ? yyjson_get_str(ov) : "";
                                const char *new_s = agy_jstr(cv, "newText");
                                char *ud = agy_acp_format_simple_diff(dpath, old_s, has_old, new_s);
                                if (ud && ud[0] != '\0') {
                                    if (body_buf.len > 0u) (void)strbuf_append(&body_buf, "\n", 1u);
                                    (void)strbuf_append_str(&body_buf, ud);
                                    saw_diff = true;
                                }
                                free(ud);
                            } else {
                                const char *txt = agy_jstr(cv, "text");
                                if (txt[0] == '\0') txt = agy_jstr(yyjson_obj_get(cv, "content"), "text");
                                if (txt[0] != '\0') {
                                    if (body_buf.len > 0u) (void)strbuf_append(&body_buf, "\n", 1u);
                                    (void)strbuf_append_str(&body_buf, txt);
                                }
                            }
                        }
                    }
                    if (saw_diff) {
                        k_str = "file";
                        t->has_diff = true;
                    }
                    if (body_buf.len == 0u) {
                        yyjson_val *ro = yyjson_obj_get(upd, "rawOutput");
                        if (yyjson_is_str(ro) && yyjson_get_str(ro)[0] != '\0') {
                            (void)strbuf_append_str(&body_buf, yyjson_get_str(ro));
                        } else if (ro && !yyjson_is_null(ro)) {
                            size_t rlen = 0u;
                            char *rs = yyjson_val_write(ro, 0, &rlen);
                            if (rs) {
                                (void)strbuf_append(&body_buf, rs, rlen);
                                free(rs);
                            }
                        }
                    }

                    const char *disp_title = ttitle[0] ? ttitle : (tname[0] ? tname : (tkind[0] ? tkind : "Tool"));
                    if (existing) {
                        if (saw_diff) {
                            free(existing->k);
                            existing->k = agy_strdup("file");
                        }
                        if (ttitle[0] != '\0') {
                            free(existing->title);
                            existing->title = agy_clip_plain(ttitle, AGY_MAX_CMD_TITLE);
                        }
                        if (tstatus[0] != '\0') {
                            free(existing->status);
                            existing->status = agy_strdup(mapped_st);
                        }
                        if (body_buf.len > 0u) {
                            free(existing->body);
                            existing->body = saw_diff
                                ? agy_clip_head(body_buf.data, AGY_MAX_DIFF_BYTES)
                                : agy_clip_tail(body_buf.data, AGY_MAX_CMD_OUTPUT);
                        }
                    } else {
                        AgyItem it;
                        memset(&it, 0, sizeof(it));
                        it.id = agy_strdup(item_id);
                        it.k = agy_strdup(k_str);
                        it.title = agy_clip_plain(disp_title, AGY_MAX_CMD_TITLE);
                        it.status = agy_strdup(mapped_st);
                        if (body_buf.len > 0u) {
                            it.body = saw_diff
                                ? agy_clip_head(body_buf.data, AGY_MAX_DIFF_BYTES)
                                : agy_clip_tail(body_buf.data, AGY_MAX_CMD_OUTPUT);
                        }
                        (void)agy_turn_add_item(t, &it);
                        w->acp_stream_msg_idx = -1;
                        w->acp_stream_thought_idx = -1;
                    }
                    strbuf_free(&body_buf);
                    structural = true;
                }
            }
        } else if (strcmp(u_kind, "usage_update") == 0) {
            int64_t used = agy_jint(upd, "used", -1);
            int64_t size = agy_jint(upd, "size", -1);
            if (used >= 0) w->ctx_used = used;
            if (size > 0) w->ctx_max = size;
            structural = true;
        } else if (strcmp(u_kind, "available_commands_update") == 0) {
            yyjson_val *carr = yyjson_obj_get(upd, "availableCommands");
            if (yyjson_is_arr(carr)) {
                size_t n = yyjson_arr_size(carr);
                if (n > AGY_MAX_COMMANDS) n = AGY_MAX_COMMANDS;
                AgyCommand *nc = n > 0u ? (AgyCommand *)calloc(n, sizeof(AgyCommand)) : NULL;
                size_t nc_cnt = 0u;
                if (nc) {
                    for (size_t i = 0u; i < n; i++) {
                        yyjson_val *cv = yyjson_arr_get(carr, i);
                        const char *cname = agy_jstr(cv, "name");
                        if (cname[0] == '/') cname++;
                        if (cname[0] == '\0') continue;
                        const char *cdesc = agy_jstr(cv, "description");
                        const char *chint = "";
                        yyjson_val *inv = yyjson_obj_get(cv, "input");
                        if (yyjson_is_str(inv)) chint = yyjson_get_str(inv);
                        else if (yyjson_is_obj(inv)) chint = agy_jstr(inv, "hint");
                        nc[nc_cnt].name = agy_strdup(cname);
                        nc[nc_cnt].description = agy_strdup(cdesc);
                        nc[nc_cnt].input_hint = agy_strdup(chint);
                        nc_cnt++;
                    }
                }
                agy_commands_free(w->acp_commands, w->acp_command_count);
                w->acp_commands = nc;
                w->acp_command_count = nc_cnt;
                structural = true;
            }
        } else if (strcmp(u_kind, "session_info_update") == 0) {
            const char *nt = agy_jstr(upd, "title");
            if (nt[0] != '\0') {
                char *cl = agy_clip_plain(nt, sizeof(w->title_hint) - 1u);
                if (cl) {
                    (void)snprintf(w->title_hint, sizeof(w->title_hint), "%s", cl);
                    free(cl);
                }
            }
            const char *ua = agy_jstr(upd, "updatedAt");
            int64_t ms = agy_parse_rfc3339_ms(ua);
            if (ms > w->acp_recency_ms) w->acp_recency_ms = ms;
            structural = true;
        } else if (strcmp(u_kind, "current_mode_update") == 0) {
            const char *mid = agy_jstr(upd, "currentModeId");
            if (mid[0] == '\0') mid = agy_jstr(upd, "modeId");
            if (mid[0] != '\0' && strcmp(w->acp_permission_mode, "full-access") != 0) {
                (void)snprintf(w->acp_permission_mode, sizeof(w->acp_permission_mode), "%s", mid);
                structural = true;
            }
        } else if (strcmp(u_kind, "config_option_update") == 0 ||
                   strcmp(u_kind, "config_options_update") == 0) {
            yyjson_val *opts = yyjson_obj_get(upd, "configOptions");
            if (yyjson_is_arr(opts)) {
                size_t oi = 0u, omax = 0u;
                yyjson_val *ov = NULL;
                yyjson_arr_foreach(opts, oi, omax, ov) {
                    const char *cid = agy_jstr(ov, "id");
                    const char *cval = agy_jstr(ov, "currentValue");
                    if (strcmp(cid, "model") == 0 && cval[0] != '\0') {
                        (void)snprintf(w->stream_model, sizeof(w->stream_model), "%s", cval);
                        structural = true;
                    } else if (strcmp(cid, "thought_level") == 0) {
                        (void)snprintf(w->stream_effort, sizeof(w->stream_effort), "%s", cval);
                        structural = true;
                    }
                }
            } else {
                const char *cid = agy_jstr(upd, "configId");
                const char *cval = agy_jstr(upd, "value");
                if (strcmp(cid, "model") == 0 && cval[0] != '\0') {
                    (void)snprintf(w->stream_model, sizeof(w->stream_model), "%s", cval);
                    structural = true;
                } else if (strcmp(cid, "thought_level") == 0) {
                    (void)snprintf(w->stream_effort, sizeof(w->stream_effort), "%s", cval);
                    structural = true;
                }
            }
        }

        uint64_t now_ms = monotonic_ms();
        publish_now = !w->acp_loading &&
                      (structural || (now_ms - w->last_flush_ms >= AGY_FLUSH_THROTTLE_MS));
        if (!publish_now) {
            w->dirty_pending = true;
        }
        pthread_mutex_unlock(&w->mu);

        if (publish_now) {
            agy_acp_publish_watch(w, false, false);
        }
    } else if (kind == AGY_ACP_EV_PERMISSION) {
        yyjson_val *tc = yyjson_obj_get(root, "toolCall");
        yyjson_val *opts_v = yyjson_obj_get(root, "options");
        const char *tc_title = agy_jstr(tc, "title");
        const char *tc_name = agy_jstr(tc, "name");
        const char *tc_kind = agy_jstr(tc, "kind");

        AgyRequest req;
        memset(&req, 0, sizeof(req));
        req.id = agy_strdup(req_id ? req_id : "");
        req.method = agy_strdup("session/request_permission");
        req.kind = agy_strdup("permission");
        req.title = agy_clip_plain(
            tc_title[0] ? tc_title : (tc_name[0] ? tc_name : (tc_kind[0] ? tc_kind : "Approve Tool Action")),
            160u
        );
        req.step_index = -1;

        yyjson_val *ri = yyjson_obj_get(tc, "rawInput");
        if (ri && !yyjson_is_null(ri)) {
            size_t rlen = 0u;
            char *rstr = yyjson_val_write(ri, 0, &rlen);
            if (rstr) {
                req.body = agy_clip_head(rstr, AGY_MAX_TOOL_BODY);
                free(rstr);
            }
        }
        if (yyjson_is_arr(opts_v)) {
            size_t oi = 0u, omax = 0u;
            yyjson_val *ov = NULL;
            yyjson_arr_foreach(opts_v, oi, omax, ov) {
                const char *oid = agy_jstr(ov, "optionId");
                if (oid[0] == '\0') oid = agy_jstr(ov, "id");
                const char *oname = agy_jstr(ov, "name");
                if (oname[0] == '\0') oname = agy_jstr(ov, "label");
                const char *okind = agy_jstr(ov, "kind");
                if (oid[0] != '\0') {
                    agy_request_add_option(&req, oid, oname[0] ? oname : oid, okind);
                }
            }
        }
        if (req.option_count == 0u) {
            agy_request_add_default_options(&req, "permission");
        }

        bool auto_approve = false;
        bool skip_slot = false;
        pthread_mutex_lock(&w->mu);
        skip_slot = w->acp_skip_permissions;
        auto_approve = (strcmp(w->acp_permission_mode, "full-access") == 0);
        if (!auto_approve) {
            AgyRequest *grown = (AgyRequest *)realloc(
                w->acp_requests, (w->acp_request_count + 1u) * sizeof(AgyRequest)
            );
            if (grown) {
                w->acp_requests = grown;
                w->acp_requests[w->acp_request_count++] = req;
                memset(&req, 0, sizeof(req));
            }
        }
        pthread_mutex_unlock(&w->mu);

        if (auto_approve) {
            char chosen[128] = "";
            bool cancelled = false;
            if (agy_acp_resolve_permission_option(
                    req.options, req.option_count, "", "acceptForSession",
                    chosen, sizeof(chosen), &cancelled, NULL, 0u)) {
                AgyAcpClient *c = agy_acp_slot_borrow_existing(ag, skip_slot);
                if (c) {
                    (void)agy_acp_respond_permission(c, req_id, chosen, cancelled);
                    agy_acp_slot_release(ag, skip_slot, c);
                }
            }
            agy_request_free(&req);
        } else {
            agy_request_free(&req);
            agy_acp_publish_watch(w, false, false);
        }
    } else if (kind == AGY_ACP_EV_ELICITATION) {
        const char *msg = agy_jstr(root, "message");
        const char *url = agy_jstr(root, "url");
        yyjson_val *schema = yyjson_obj_get(root, "requestedSchema");
        yyjson_val *props = yyjson_obj_get(schema, "properties");
        yyjson_val *req_arr = yyjson_obj_get(schema, "required");

        AgyRequest req;
        memset(&req, 0, sizeof(req));
        req.id = agy_strdup(req_id ? req_id : "");
        req.method = agy_strdup("elicitation/create");
        req.kind = agy_strdup("question");
        req.title = agy_clip_plain(msg[0] ? msg : "Question", 160u);
        if (url[0] != '\0') {
            req.body = agy_strdup(url);
        }
        req.step_index = -1;

        if (yyjson_is_obj(props)) {
            size_t pcnt = yyjson_obj_size(props);
            if (pcnt > 0u) {
                req.questions = (AgyQuestion *)calloc(pcnt, sizeof(AgyQuestion));
                if (req.questions) {
                    size_t pi = 0u, pmax = 0u;
                    yyjson_val *pk = NULL, *pv = NULL;
                    yyjson_obj_foreach(props, pi, pmax, pk, pv) {
                        const char *pname = yyjson_get_str(pk);
                        if (!pname || !yyjson_is_obj(pv)) continue;
                        AgyQuestion *q = &req.questions[req.question_count++];
                        q->id = agy_strdup(pname);
                        const char *ptype = agy_jstr(pv, "type");
                        const char *ptitle = agy_jstr(pv, "title");
                        const char *pdesc = agy_jstr(pv, "description");
                        const char *pfmt = agy_jstr(pv, "format");
                        q->field_type = agy_strdup(ptype[0] ? ptype : "string");
                        q->header = agy_strdup(ptitle[0] ? ptitle : pname);
                        q->question = agy_strdup(pdesc[0] ? pdesc : (ptitle[0] ? ptitle : pname));
                        q->multi_select = (strcmp(ptype, "array") == 0);
                        if (yyjson_is_arr(req_arr)) {
                            size_t ri = 0u, rmax = 0u;
                            yyjson_val *rv = NULL;
                            yyjson_arr_foreach(req_arr, ri, rmax, rv) {
                                if (yyjson_is_str(rv) && strcmp(yyjson_get_str(rv), pname) == 0) {
                                    q->required = true;
                                    break;
                                }
                            }
                        }
                        if (agy_jbool(pv, "writeOnly", false) || agy_jbool(pv, "secret", false) ||
                            agy_jbool(pv, "x-secret", false) || agy_jbool(pv, "sensitive", false) ||
                            strcasecmp(pfmt, "password") == 0 || strcasecmp(pfmt, "secret") == 0 ||
                            strcasestr(pname, "password") != NULL || strcasestr(pname, "passphrase") != NULL) {
                            q->secret = true;
                        }
                        agy_acp_parse_schema_options(pv, q);
                        if (q->multi_select && q->option_count == 0u) {
                            yyjson_val *items = yyjson_obj_get(pv, "items");
                            if (yyjson_is_obj(items)) {
                                agy_acp_parse_schema_options(items, q);
                            }
                        }
                        if (strcmp(ptype, "boolean") == 0 && q->option_count == 0u) {
                            q->options = (char **)calloc(2u, sizeof(char *));
                            q->option_values = (char **)calloc(2u, sizeof(char *));
                            q->descriptions = (char **)calloc(2u, sizeof(char *));
                            if (q->options && q->option_values && q->descriptions) {
                                q->options[0] = agy_strdup("Yes");
                                q->options[1] = agy_strdup("No");
                                q->option_values[0] = agy_strdup("true");
                                q->option_values[1] = agy_strdup("false");
                                q->descriptions[0] = agy_strdup("");
                                q->descriptions[1] = agy_strdup("");
                                q->option_count = 2u;
                                q->option_value_count = 2u;
                                q->desc_count = 2u;
                            }
                        }
                        if (q->option_count == 0u) {
                            q->free_text = true;
                        }
                    }
                }
            }
        }

        pthread_mutex_lock(&w->mu);
        AgyRequest *grown = (AgyRequest *)realloc(
            w->acp_requests, (w->acp_request_count + 1u) * sizeof(AgyRequest)
        );
        if (grown) {
            w->acp_requests = grown;
            w->acp_requests[w->acp_request_count++] = req;
            memset(&req, 0, sizeof(req));
        }
        pthread_mutex_unlock(&w->mu);
        agy_request_free(&req);
        agy_acp_publish_watch(w, false, false);
    }

    agy_watch_unref(ag, w);
    yyjson_doc_free(doc);
}

static AgyAcpClient *agy_acp_ensure_daemon(
    AntigravityManager *ag,
    const char *app_data_dir,
    bool skip_permissions,
    const char *cwd,
    char *err_buf,
    size_t err_cap
) {
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';
    if (!ag || atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        if (err_buf && err_cap > 0u) (void)snprintf(err_buf, err_cap, "Antigravity manager is stopping");
        return NULL;
    }

    const char *ad = (app_data_dir && agy_valid_app_dir(app_data_dir)) ? app_data_dir : "antigravity";
    size_t idx = skip_permissions ? 1u : 0u;

    /* Fast path: reuse healthy daemon in matching slot */
    pthread_mutex_lock(&ag->mu);
    AgyAcpDaemonSlot *slot = &ag->acp_slots[idx];
    if (slot->client && !agy_acp_is_closed(slot->client) &&
        strcmp(slot->app_data_dir, ad) == 0) {
        slot->in_use++;
        slot->idle_since_ms = 0u;
        AgyAcpClient *existing = slot->client;
        pthread_mutex_unlock(&ag->mu);
        return existing;
    }
    pthread_mutex_unlock(&ag->mu);

    char agy_bin[PATH_MAX];
    if (!agy_find_cli_cached(ag, agy_bin, sizeof(agy_bin))) {
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap,
                           "Antigravity Desktop is closed and the agy CLI is not installed");
        }
        return NULL;
    }

    pthread_mutex_lock(&ag->acp_dial_mu);
    if (atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        pthread_mutex_unlock(&ag->acp_dial_mu);
        if (err_buf && err_cap > 0u) (void)snprintf(err_buf, err_cap, "Antigravity manager is stopping");
        return NULL;
    }

    /* Double-check under acp_dial_mu */
    AgyAcpClient *old_to_close = NULL;
    pthread_mutex_lock(&ag->mu);
    slot = &ag->acp_slots[idx];
    if (slot->client && !agy_acp_is_closed(slot->client) &&
        strcmp(slot->app_data_dir, ad) == 0) {
        slot->in_use++;
        slot->idle_since_ms = 0u;
        AgyAcpClient *existing = slot->client;
        pthread_mutex_unlock(&ag->mu);
        pthread_mutex_unlock(&ag->acp_dial_mu);
        return existing;
    }
    if (slot->client && slot->in_use == 0) {
        old_to_close = slot->client;
        slot->client = NULL;
        slot->idle_since_ms = 0u;
    } else if (slot->client && slot->in_use > 0) {
        /* Slot currently in use with another app_data_dir: reuse active client safely */
        slot->in_use++;
        slot->idle_since_ms = 0u;
        AgyAcpClient *existing = slot->client;
        pthread_mutex_unlock(&ag->mu);
        pthread_mutex_unlock(&ag->acp_dial_mu);
        return existing;
    }
    pthread_mutex_unlock(&ag->mu);

    if (old_to_close) {
        agy_acp_close(old_to_close);
    }

    AgyAcpConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bin_path = agy_bin;
    cfg.app_data_dir = ad;
    cfg.cwd = (cwd && cwd[0] != '\0') ? cwd : ag->home_dir;
    cfg.skip_permissions = skip_permissions;
    cfg.on_event = agy_acp_on_event;
    cfg.event_ctx = ag;

    AgyAcpClient *nc = agy_acp_start(&cfg, err_buf, err_cap);
    if (!nc) {
        pthread_mutex_unlock(&ag->acp_dial_mu);
        return NULL;
    }

    bool abort_new = false;
    pthread_mutex_lock(&ag->mu);
    if (atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        abort_new = true;
    } else {
        slot = &ag->acp_slots[idx];
        slot->client = nc;
        (void)snprintf(slot->app_data_dir, sizeof(slot->app_data_dir), "%s", ad);
        slot->skip_permissions = skip_permissions;
        slot->idle_since_ms = 0u;
        slot->in_use = 1;
    }
    pthread_mutex_unlock(&ag->mu);
    pthread_mutex_unlock(&ag->acp_dial_mu);

    if (abort_new) {
        agy_acp_close(nc);
        if (err_buf && err_cap > 0u) (void)snprintf(err_buf, err_cap, "Antigravity manager is stopping");
        return NULL;
    }
    return nc;
}

static void agy_acp_apply_state_to_watch(AgyWatch *w, const char *state_json, size_t state_len) {
    if (!w || !state_json || state_len == 0u) {
        return;
    }
    yyjson_doc *doc = yyjson_read(state_json, state_len, 0);
    if (!doc) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    pthread_mutex_lock(&w->mu);
    yyjson_val *modes = yyjson_obj_get(root, "modes");
    const char *cur_mode = agy_jstr(modes, "currentModeId");
    if (cur_mode[0] != '\0' && strcmp(w->acp_permission_mode, "full-access") != 0) {
        (void)snprintf(w->acp_permission_mode, sizeof(w->acp_permission_mode), "%s", cur_mode);
    }
    yyjson_val *models = yyjson_obj_get(root, "models");
    const char *cur_model = agy_jstr(models, "currentModelId");
    if (cur_model[0] != '\0' && w->stream_model[0] == '\0') {
        (void)snprintf(w->stream_model, sizeof(w->stream_model), "%s", cur_model);
    }
    yyjson_val *copts = yyjson_obj_get(root, "configOptions");
    if (yyjson_is_arr(copts)) {
        size_t i = 0u, max = 0u;
        yyjson_val *cv = NULL;
        yyjson_arr_foreach(copts, i, max, cv) {
            const char *cid = agy_jstr(cv, "id");
            const char *cval = agy_jstr(cv, "currentValue");
            if (strcmp(cid, "model") == 0 && cval[0] != '\0') {
                (void)snprintf(w->stream_model, sizeof(w->stream_model), "%s", cval);
            } else if (strcmp(cid, "thought_level") == 0 && cval[0] != '\0') {
                (void)snprintf(w->stream_effort, sizeof(w->stream_effort), "%s", cval);
            }
        }
    }
    pthread_mutex_unlock(&w->mu);
    yyjson_doc_free(doc);
}

static bool agy_acp_apply_prefs_rpc(
    AgyAcpClient *client,
    AgyWatch *w,
    const char *sid,
    const char *model,
    const char *effort,
    const char *perm_mode,
    bool strict,
    char *err_buf,
    size_t err_cap
) {
    if (!client || !sid || sid[0] == '\0') {
        return !strict;
    }
    if (model && model[0] != '\0') {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_strcpy(doc, r, "sessionId", sid);
            yyjson_mut_obj_add_str(doc, r, "configId", "model");
            yyjson_mut_obj_add_strcpy(doc, r, "value", model);
            size_t len = 0u;
            char *jstr = yyjson_mut_to_str(doc, &len);
            yyjson_mut_doc_free(doc);
            if (jstr) {
                RelayStatus st = agy_acp_call(
                    client, "session/set_config_option", jstr, len, 10000,
                    NULL, NULL, NULL, err_buf, err_cap
                );
                free(jstr);
                if (st == STATUS_OK && w) {
                    pthread_mutex_lock(&w->mu);
                    (void)snprintf(w->stream_model, sizeof(w->stream_model), "%s", model);
                    pthread_mutex_unlock(&w->mu);
                } else if (st != STATUS_OK && strict) {
                    return false;
                }
            }
        }
    }
    if (effort && effort[0] != '\0') {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_strcpy(doc, r, "sessionId", sid);
            yyjson_mut_obj_add_str(doc, r, "configId", "thought_level");
            yyjson_mut_obj_add_strcpy(doc, r, "value", effort);
            size_t len = 0u;
            char *jstr = yyjson_mut_to_str(doc, &len);
            yyjson_mut_doc_free(doc);
            if (jstr) {
                RelayStatus st = agy_acp_call(
                    client, "session/set_config_option", jstr, len, 10000,
                    NULL, NULL, NULL, err_buf, err_cap
                );
                free(jstr);
                if (st == STATUS_OK && w) {
                    pthread_mutex_lock(&w->mu);
                    (void)snprintf(w->stream_effort, sizeof(w->stream_effort), "%s", effort);
                    pthread_mutex_unlock(&w->mu);
                } else if (st != STATUS_OK && strict) {
                    return false;
                }
            }
        }
    }
    if (perm_mode && perm_mode[0] != '\0') {
        const char *wire_mode = (strcmp(perm_mode, "full-access") == 0) ? "auto" : perm_mode;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_strcpy(doc, r, "sessionId", sid);
            yyjson_mut_obj_add_strcpy(doc, r, "modeId", wire_mode);
            size_t len = 0u;
            char *jstr = yyjson_mut_to_str(doc, &len);
            yyjson_mut_doc_free(doc);
            if (jstr) {
                RelayStatus st = agy_acp_call(
                    client, "session/set_mode", jstr, len, 10000,
                    NULL, NULL, NULL, err_buf, err_cap
                );
                free(jstr);
                if (w && (st == STATUS_OK || strcmp(perm_mode, "full-access") == 0)) {
                    pthread_mutex_lock(&w->mu);
                    (void)snprintf(w->acp_permission_mode, sizeof(w->acp_permission_mode), "%s", perm_mode);
                    pthread_mutex_unlock(&w->mu);
                } else if (st != STATUS_OK && strict) {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool agy_acp_ensure_session(
    AntigravityManager *ag,
    Client *client_opt,
    const char *id,
    AgyWatch **out_watch_ref,
    AgyAcpClient **out_acp_client,
    bool *out_skip_slot,
    char *err_buf,
    size_t err_cap
) {
    *out_watch_ref = NULL;
    *out_acp_client = NULL;
    if (out_skip_slot) *out_skip_slot = false;
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';

    if (!ag || !agy_valid_conv_id(id)) {
        if (err_buf && err_cap > 0u) (void)snprintf(err_buf, err_cap, "Invalid conversation id");
        return false;
    }

    char app_dir[64] = "antigravity";
    char cwd[PATH_MAX] = "";
    char title_hint[256] = "";
    bool running_hint = false;

    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->thread_count; i++) {
        if (strcmp(ag->threads[i].id, id) == 0) {
            if (ag->threads[i].app_data_dir[0] != '\0') {
                (void)snprintf(app_dir, sizeof(app_dir), "%s", ag->threads[i].app_data_dir);
            }
            (void)snprintf(cwd, sizeof(cwd), "%s", ag->threads[i].cwd);
            (void)snprintf(title_hint, sizeof(title_hint), "%s", ag->threads[i].title);
            running_hint = ag->threads[i].running;
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);

    struct stat dst;
    if (cwd[0] == '\0' || stat(cwd, &dst) != 0 || !S_ISDIR(dst.st_mode)) {
        (void)snprintf(cwd, sizeof(cwd), "%s", ag->home_dir);
    }

    char pref_model[128], pref_effort[32], pref_perm[32];
    agy_pref_get(ag, id, pref_model, sizeof(pref_model), pref_effort, sizeof(pref_effort),
                 NULL, pref_perm, sizeof(pref_perm));
    bool skip_perm = (strcmp(pref_perm, "full-access") == 0);

    AgyWatch *w = agy_watch_get_or_create_mode(
        ag, client_opt, id, AGY_WATCH_ACP, false, title_hint, cwd, app_dir
    );
    if (!w) {
        if (err_buf && err_cap > 0u) (void)snprintf(err_buf, err_cap, "Out of memory");
        return false;
    }

    pthread_mutex_lock(&w->mu);
    bool already_loaded = w->acp_session_loaded;
    bool cur_skip = w->acp_skip_permissions;
    if (!already_loaded) {
        w->acp_skip_permissions = skip_perm;
        cur_skip = skip_perm;
        if (pref_perm[0] != '\0') {
            (void)snprintf(w->acp_permission_mode, sizeof(w->acp_permission_mode), "%s", pref_perm);
        }
    }
    pthread_mutex_unlock(&w->mu);

    AgyAcpClient *acp = agy_acp_ensure_daemon(ag, app_dir, cur_skip, cwd, err_buf, err_cap);
    if (!acp) {
        agy_watch_unref(ag, w);
        return false;
    }

    if (already_loaded) {
        *out_watch_ref = w;
        *out_acp_client = acp;
        if (out_skip_slot) *out_skip_slot = cur_skip;
        return true;
    }

    /* Seed disk turns from offline transcript before session/resume or session/load */
    AgyMeta seed_meta;
    AgyTurn *seed_turns = NULL;
    size_t seed_count = 0u;
    bool seed_older = false;
    int win = AGY_OFFLINE_DEFAULT_WINDOW;
    pthread_mutex_lock(&w->mu);
    if (w->offline_window > 0) win = w->offline_window;
    pthread_mutex_unlock(&w->mu);

    if (agy_read_offline_transcript(ag, id, app_dir, title_hint, cwd, running_hint, false,
                                    win, &seed_meta, &seed_turns, &seed_count, &seed_older)) {
        pthread_mutex_lock(&w->mu);
        if (w->acp_disk_turn_count == 0u && seed_count > 0u) {
            w->acp_disk_turns = seed_turns;
            w->acp_disk_turn_count = seed_count;
            seed_turns = NULL;
            seed_count = 0u;
            w->acp_has_older = seed_older;
        }
        if (w->title_hint[0] == '\0' && seed_meta.title[0] != '\0') {
            (void)snprintf(w->title_hint, sizeof(w->title_hint), "%s", seed_meta.title);
        }
        if (w->stream_model[0] == '\0' && seed_meta.model[0] != '\0') {
            (void)snprintf(w->stream_model, sizeof(w->stream_model), "%s", seed_meta.model);
        }
        if (w->stream_effort[0] == '\0' && seed_meta.effort[0] != '\0') {
            (void)snprintf(w->stream_effort, sizeof(w->stream_effort), "%s", seed_meta.effort);
        }
        if (seed_meta.ctx_used > 0) w->ctx_used = seed_meta.ctx_used;
        w->acp_loading = true;
        pthread_mutex_unlock(&w->mu);
        agy_meta_free(&seed_meta);
        for (size_t i = 0u; i < seed_count; i++) agy_turn_free(&seed_turns[i]);
        free(seed_turns);
    } else {
        pthread_mutex_lock(&w->mu);
        w->acp_loading = true;
        pthread_mutex_unlock(&w->mu);
    }

    yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
    char *pjson = NULL;
    size_t plen = 0u;
    if (pdoc) {
        yyjson_mut_val *pr = yyjson_mut_obj(pdoc);
        yyjson_mut_doc_set_root(pdoc, pr);
        yyjson_mut_obj_add_strcpy(pdoc, pr, "sessionId", id);
        yyjson_mut_obj_add_strcpy(pdoc, pr, "cwd", cwd);
        yyjson_mut_obj_add_val(pdoc, pr, "mcpServers", yyjson_mut_arr(pdoc));
        pjson = yyjson_mut_to_str(pdoc, &plen);
        yyjson_mut_doc_free(pdoc);
    }
    if (!pjson) {
        pthread_mutex_lock(&w->mu);
        w->acp_loading = false;
        pthread_mutex_unlock(&w->mu);
        agy_acp_slot_release(ag, cur_skip, acp);
        agy_watch_unref(ag, w);
        if (err_buf && err_cap > 0u) (void)snprintf(err_buf, err_cap, "Out of memory");
        return false;
    }

    char *res_json = NULL;
    size_t res_len = 0u;
    int rpc_code = 0;
    const char *first_method = agy_acp_supports_resume(acp) ? "session/resume" : "session/load";
    const char *second_method = agy_acp_supports_resume(acp) ? "session/load" : "session/resume";
    RelayStatus st = agy_acp_call(
        acp, first_method, pjson, plen, 20000, &res_json, &res_len, &rpc_code, err_buf, err_cap
    );
    if (st != STATUS_OK && (rpc_code == -32601 || strcasestr(err_buf ? err_buf : "", "not found") != NULL)) {
        free(res_json);
        res_json = NULL;
        res_len = 0u;
        st = agy_acp_call(
            acp, second_method, pjson, plen, 20000, &res_json, &res_len, &rpc_code, err_buf, err_cap
        );
    }
    free(pjson);

    agy_acp_drain_dispatch(acp);

    pthread_mutex_lock(&w->mu);
    w->acp_loading = false;
    if (st == STATUS_OK) {
        w->acp_session_loaded = true;
    }
    pthread_mutex_unlock(&w->mu);

    if (st != STATUS_OK) {
        free(res_json);
        agy_acp_slot_release(ag, cur_skip, acp);
        agy_watch_unref(ag, w);
        return false;
    }

    agy_acp_apply_state_to_watch(w, res_json, res_len);
    free(res_json);

    (void)agy_acp_apply_prefs_rpc(acp, w, id, pref_model, pref_effort, pref_perm, false, NULL, 0u);
    agy_acp_publish_watch(w, true, false);

    *out_watch_ref = w;
    *out_acp_client = acp;
    if (out_skip_slot) *out_skip_slot = cur_skip;
    return true;
}

typedef struct AgyAcpPromptJob {
    AntigravityManager *ag;
    AgyWatch *watch;
    AgyAcpClient *client;
    bool skip_slot;
    char session_id[128];
    char turn_key[48];
    char *params_json;
    size_t params_len;
} AgyAcpPromptJob;

static void *agy_acp_prompt_thread_main(void *arg) {
    AgyAcpPromptJob *job = (AgyAcpPromptJob *)arg;
    AntigravityManager *ag = job->ag;
    AgyWatch *w = job->watch;

    char *res_json = NULL;
    size_t res_len = 0u;
    int rpc_code = 0;
    char err_buf[256] = "";
    RelayStatus st = agy_acp_call(
        job->client, "session/prompt", job->params_json, job->params_len, 300000,
        &res_json, &res_len, &rpc_code, err_buf, sizeof(err_buf)
    );
    agy_acp_drain_dispatch(job->client);

    char stop_reason[64] = "";
    if (st == STATUS_OK && res_json && res_len > 0u) {
        yyjson_doc *rdoc = yyjson_read(res_json, res_len, 0);
        if (rdoc) {
            const char *sr = agy_jstr(yyjson_doc_get_root(rdoc), "stopReason");
            if (sr[0] != '\0') (void)snprintf(stop_reason, sizeof(stop_reason), "%s", sr);
            yyjson_doc_free(rdoc);
        }
    }
    free(res_json);

    pthread_mutex_lock(&w->mu);
    if (w->acp_active_prompts > 0) {
        w->acp_active_prompts--;
    }
    bool done_all = (w->acp_active_prompts == 0);
    bool cancelled = w->acp_cancelled || (strcasecmp(stop_reason, "cancelled") == 0);
    AgyTurn *t = NULL;
    for (size_t i = w->acp_live_turn_count; i-- > 0u; ) {
        if (w->acp_live_turns[i].key && strcmp(w->acp_live_turns[i].key, job->turn_key) == 0) {
            t = &w->acp_live_turns[i];
            break;
        }
    }
    if (t) {
        int64_t now_u = unix_time_ms();
        if (t->started_at > 0 && now_u >= t->started_at) {
            t->duration_ms = now_u - t->started_at;
        }
        free(t->status);
        if (cancelled) {
            t->status = agy_strdup("cancelled");
        } else if (st != STATUS_OK) {
            t->status = agy_strdup("failed");
            free(t->error);
            t->error = agy_strdup(err_buf[0] ? err_buf : "Antigravity prompt failed");
            (void)snprintf(w->last_err_msg, sizeof(w->last_err_msg), "%s", t->error);
        } else {
            t->status = agy_strdup("completed");
            w->last_err_msg[0] = '\0';
        }
    }
    if (done_all) {
        w->running = false;
        w->acp_cancelled = false;
        w->acp_active_turn_key[0] = '\0';
        w->acp_stream_msg_idx = -1;
        w->acp_stream_thought_idx = -1;
        w->acp_stream_user_raw[0] = '\0';
    }
    w->acp_recency_ms = unix_time_ms();
    pthread_mutex_unlock(&w->mu);

    agy_acp_publish_watch(w, false, false);
    agy_acp_slot_release(ag, job->skip_slot, job->client);
    agy_watch_unref(ag, w);
    agy_wake_signal(ag->wake_pipe[1]);

    free(job->params_json);
    free(job);
    agy_job_leave(ag);
    return NULL;
}

static bool agy_acp_start_prompt(
    AntigravityManager *ag,
    AgyWatch *w,
    AgyAcpClient *acp,
    bool skip_slot,
    const char *text,
    const char *const *img_ptrs,
    size_t img_count,
    bool *out_queued,
    char *err_buf,
    size_t err_cap
) {
    if (out_queued) *out_queued = false;
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';

    size_t blen = 0u;
    char *blocks_json = agy_acp_build_prompt_blocks(text, img_ptrs, img_count, ag->home_dir, &blen);
    if (!blocks_json) {
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "%s",
                           img_count > 0u ? "Attached image is missing or unreadable" : "Empty message");
        }
        return false;
    }

    yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
    char *pjson = NULL;
    size_t plen = 0u;
    if (pdoc) {
        yyjson_mut_val *pr = yyjson_mut_obj(pdoc);
        yyjson_mut_doc_set_root(pdoc, pr);
        yyjson_mut_obj_add_strcpy(pdoc, pr, "sessionId", w->id);
        yyjson_mut_obj_add_val(pdoc, pr, "prompt", yyjson_mut_rawncpy(pdoc, blocks_json, blen));
        pjson = yyjson_mut_to_str(pdoc, &plen);
        yyjson_mut_doc_free(pdoc);
    }
    free(blocks_json);
    if (!pjson) {
        if (err_buf && err_cap > 0u) (void)snprintf(err_buf, err_cap, "Out of memory");
        return false;
    }

    /* Retain watch & slot for the background prompt thread */
    pthread_mutex_lock(&ag->mu);
    w->refcount++;
    ag->acp_slots[skip_slot ? 1u : 0u].in_use++;
    pthread_mutex_unlock(&ag->mu);

    char turn_key[48] = "";
    bool was_running = false;
    pthread_mutex_lock(&w->mu);
    was_running = w->running || (w->acp_active_prompts > 0);
    w->acp_active_prompts++;
    w->running = true;
    w->acp_cancelled = false;
    w->last_err_msg[0] = '\0';
    w->acp_recency_ms = unix_time_ms();

    /* Start a fresh live turn containing the user's message */
    w->acp_active_turn_key[0] = '\0';
    AgyTurn *t = agy_acp_ensure_active_turn_locked(w);
    if (t) {
        (void)snprintf(turn_key, sizeof(turn_key), "%s", t->key ? t->key : "");
        AgyItem uit;
        memset(&uit, 0, sizeof(uit));
        char iid[64];
        (void)snprintf(iid, sizeof(iid), "%s:user", turn_key);
        uit.id = agy_strdup(iid);
        uit.k = agy_strdup("user");
        uit.text = agy_strdup(text ? text : "");
        uit.status = agy_strdup("completed");
        if (img_count > 0u && img_ptrs) {
            uit.images = (char **)calloc(img_count, sizeof(char *));
            if (uit.images) {
                for (size_t ii = 0u; ii < img_count; ii++) {
                    uit.images[uit.image_count++] = agy_strdup(img_ptrs[ii]);
                }
            }
        }
        (void)agy_turn_add_item(t, &uit);
        if (w->title_hint[0] == '\0' && text && text[0] != '\0') {
            char *cl = agy_clip_plain(text, sizeof(w->title_hint) - 1u);
            if (cl) {
                (void)snprintf(w->title_hint, sizeof(w->title_hint), "%s", cl);
                free(cl);
            }
        }
    }
    pthread_mutex_unlock(&w->mu);

    if (out_queued) *out_queued = was_running;
    agy_acp_publish_watch(w, false, false);

    AgyAcpPromptJob *job = (AgyAcpPromptJob *)calloc(1u, sizeof(AgyAcpPromptJob));
    if (!job) {
        free(pjson);
        pthread_mutex_lock(&w->mu);
        if (w->acp_active_prompts > 0) w->acp_active_prompts--;
        if (w->acp_active_prompts == 0) w->running = false;
        pthread_mutex_unlock(&w->mu);
        agy_acp_slot_release(ag, skip_slot, acp);
        agy_watch_unref(ag, w);
        if (err_buf && err_cap > 0u) (void)snprintf(err_buf, err_cap, "Out of memory");
        return false;
    }
    job->ag = ag;
    job->watch = w;
    job->client = acp;
    job->skip_slot = skip_slot;
    (void)snprintf(job->session_id, sizeof(job->session_id), "%s", w->id);
    (void)snprintf(job->turn_key, sizeof(job->turn_key), "%s", turn_key);
    job->params_json = pjson;
    job->params_len = plen;

    agy_job_enter(ag);
    pthread_t tid;
    if (pthread_create(&tid, NULL, agy_acp_prompt_thread_main, job) != 0) {
        agy_job_leave(ag);
        free(job->params_json);
        free(job);
        pthread_mutex_lock(&w->mu);
        if (w->acp_active_prompts > 0) w->acp_active_prompts--;
        if (w->acp_active_prompts == 0) w->running = false;
        pthread_mutex_unlock(&w->mu);
        agy_acp_slot_release(ag, skip_slot, acp);
        agy_watch_unref(ag, w);
        if (err_buf && err_cap > 0u) (void)snprintf(err_buf, err_cap, "Could not spawn ACP prompt thread");
        return false;
    }
    (void)pthread_detach(tid);
    agy_wake_signal(ag->wake_pipe[1]);
    return true;
}

static void agy_acp_handle_new(AntigravityManager *ag, Client *client, yyjson_val *root, const char *nonce) {
    const char *cwd_in = agy_jstr(root, "cwd");
    const char *text = agy_jstr(root, "text");
    const char *model = agy_jstr(root, "model");
    const char *effort = agy_jstr(root, "effort");
    const char *perm_mode = agy_jstr(root, "permissionMode");
    const char *img_ptrs[12];
    size_t img_count = agy_extract_str_arr12(yyjson_obj_get(root, "images"), img_ptrs);

    char cwd[PATH_MAX];
    (void)snprintf(cwd, sizeof(cwd), "%s", (cwd_in && cwd_in[0] != '\0') ? cwd_in : ag->home_dir);
    struct stat dst;
    if (stat(cwd, &dst) != 0 || !S_ISDIR(dst.st_mode)) {
        agy_send_ack(ag, client, "new", NULL, nonce, false, "Project folder is unavailable", NULL, NULL);
        return;
    }
    bool skip_perm = (strcmp(perm_mode, "full-access") == 0);
    char err_buf[256] = "";
    AgyAcpClient *acp = agy_acp_ensure_daemon(ag, "antigravity", skip_perm, cwd, err_buf, sizeof(err_buf));
    if (!acp) {
        agy_send_ack(ag, client, "new", NULL, nonce, false,
                     err_buf[0] ? err_buf : "Could not start agy acp", NULL, NULL);
        return;
    }

    yyjson_mut_doc *ndoc = yyjson_mut_doc_new(NULL);
    char *njson = NULL;
    size_t nlen = 0u;
    if (ndoc) {
        yyjson_mut_val *nr = yyjson_mut_obj(ndoc);
        yyjson_mut_doc_set_root(ndoc, nr);
        yyjson_mut_obj_add_strcpy(ndoc, nr, "cwd", cwd);
        yyjson_mut_obj_add_val(ndoc, nr, "mcpServers", yyjson_mut_arr(ndoc));
        njson = yyjson_mut_to_str(ndoc, &nlen);
        yyjson_mut_doc_free(ndoc);
    }
    if (!njson) {
        agy_acp_slot_release(ag, skip_perm, acp);
        agy_send_ack(ag, client, "new", NULL, nonce, false, "Out of memory", NULL, NULL);
        return;
    }

    char *res_json = NULL;
    size_t res_len = 0u;
    RelayStatus st = agy_acp_call(
        acp, "session/new", njson, nlen, 25000, &res_json, &res_len, NULL, err_buf, sizeof(err_buf)
    );
    free(njson);

    char new_id[128] = "";
    if (st == STATUS_OK && res_json && res_len > 0u) {
        yyjson_doc *rdoc = yyjson_read(res_json, res_len, 0);
        if (rdoc) {
            const char *sid = agy_jstr(yyjson_doc_get_root(rdoc), "sessionId");
            if (sid[0] != '\0') (void)snprintf(new_id, sizeof(new_id), "%s", sid);
            yyjson_doc_free(rdoc);
        }
    }
    if (st != STATUS_OK || new_id[0] == '\0') {
        free(res_json);
        agy_acp_slot_release(ag, skip_perm, acp);
        agy_send_ack(ag, client, "new", NULL, nonce, false,
                     err_buf[0] ? err_buf : "Antigravity did not return a session id", NULL, NULL);
        return;
    }

    AgyWatch *w = agy_watch_get_or_create_mode(
        ag, client, new_id, AGY_WATCH_ACP, false, NULL, cwd, "antigravity"
    );
    if (!w) {
        free(res_json);
        agy_acp_slot_release(ag, skip_perm, acp);
        agy_send_ack(ag, client, "new", new_id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }

    pthread_mutex_lock(&w->mu);
    w->acp_session_loaded = true;
    w->acp_skip_permissions = skip_perm;
    w->acp_recency_ms = unix_time_ms();
    if (perm_mode[0] != '\0') {
        (void)snprintf(w->acp_permission_mode, sizeof(w->acp_permission_mode), "%s", perm_mode);
    }
    pthread_mutex_unlock(&w->mu);

    agy_acp_drain_dispatch(acp);
    agy_acp_apply_state_to_watch(w, res_json, res_len);
    free(res_json);

    if (model[0] != '\0' || effort[0] != '\0' || perm_mode[0] != '\0') {
        agy_pref_update(ag, new_id, model, effort, effort[0] != '\0', perm_mode);
        (void)agy_acp_apply_prefs_rpc(acp, w, new_id, model, effort, perm_mode, false, NULL, 0u);
    }

    bool ok = true;
    if (text[0] != '\0' || img_count > 0u) {
        ok = agy_acp_start_prompt(ag, w, acp, skip_perm, text,
                                  img_count > 0u ? img_ptrs : NULL, img_count,
                                  NULL, err_buf, sizeof(err_buf));
    } else {
        agy_acp_publish_watch(w, true, false);
    }

    agy_acp_slot_release(ag, skip_perm, acp);
    agy_watch_unref(ag, w);
    agy_send_ack(ag, client, "new", new_id, nonce, ok,
                 ok ? NULL : (err_buf[0] ? err_buf : "Failed starting prompt"),
                 "thread", new_id);
    agy_wake_signal(ag->wake_pipe[1]);
}

static void agy_acp_handle_send(AntigravityManager *ag, Client *client, const char *op_name,
                                const char *id, const char *nonce, const char *text,
                                const char *const *img_ptrs, size_t img_count) {
    AgyWatch *w = NULL;
    AgyAcpClient *acp = NULL;
    bool skip_slot = false;
    char err_buf[256] = "";
    if (!agy_acp_ensure_session(ag, client, id, &w, &acp, &skip_slot, err_buf, sizeof(err_buf))) {
        agy_send_ack(ag, client, op_name, id, nonce, false,
                     err_buf[0] ? err_buf : "Could not attach Antigravity ACP session", NULL, NULL);
        return;
    }

    bool queued = false;
    bool ok = agy_acp_start_prompt(ag, w, acp, skip_slot, text, img_ptrs, img_count,
                                   &queued, err_buf, sizeof(err_buf));
    agy_acp_slot_release(ag, skip_slot, acp);
    agy_watch_unref(ag, w);

    if (ok && queued && strcmp(op_name, "send") == 0) {
        yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
        if (adoc) {
            yyjson_mut_val *ar = yyjson_mut_obj(adoc);
            yyjson_mut_doc_set_root(adoc, ar);
            yyjson_mut_obj_add_str(adoc, ar, "t", "ack");
            yyjson_mut_obj_add_str(adoc, ar, "provider", "antigravity");
            yyjson_mut_obj_add_str(adoc, ar, "op", "send");
            yyjson_mut_obj_add_strcpy(adoc, ar, "id", id);
            yyjson_mut_obj_add_strcpy(adoc, ar, "nonce", nonce ? nonce : "");
            yyjson_mut_obj_add_bool(adoc, ar, "ok", true);
            yyjson_mut_obj_add_bool(adoc, ar, "queued", true);
            agy_emit_doc(ag, client, adoc);
            yyjson_mut_doc_free(adoc);
        }
    } else {
        agy_send_ack(ag, client, op_name, id, nonce, ok,
                     ok ? NULL : (err_buf[0] ? err_buf : "Send failed"), NULL, NULL);
    }
}

static void agy_acp_handle_stop(AntigravityManager *ag, Client *client, const char *id, const char *nonce) {
    AgyWatch *w = agy_acp_find_watch_ref(ag, id);
    if (!w) {
        agy_send_ack(ag, client, "stop", id, nonce, false, "Antigravity is not running", NULL, NULL);
        return;
    }
    bool skip_slot = false;
    pthread_mutex_lock(&w->mu);
    skip_slot = w->acp_skip_permissions;
    w->acp_cancelled = true;
    for (size_t i = 0u; i < w->acp_request_count; i++) {
        agy_request_free(&w->acp_requests[i]);
    }
    free(w->acp_requests);
    w->acp_requests = NULL;
    w->acp_request_count = 0u;
    pthread_mutex_unlock(&w->mu);

    AgyAcpClient *acp = agy_acp_slot_borrow_existing(ag, skip_slot);
    bool ok = false;
    if (acp) {
        agy_acp_cancel_pending(acp, id);
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_strcpy(doc, r, "sessionId", id);
            size_t len = 0u;
            char *jstr = yyjson_mut_to_str(doc, &len);
            yyjson_mut_doc_free(doc);
            if (jstr) {
                ok = (agy_acp_notify(acp, "session/cancel", jstr, len) == STATUS_OK);
                free(jstr);
            }
        }
        agy_acp_slot_release(ag, skip_slot, acp);
    }

    agy_acp_publish_watch(w, false, false);
    agy_watch_unref(ag, w);
    agy_send_ack(ag, client, "stop", id, nonce, ok,
                 ok ? NULL : "Antigravity is not running", NULL, NULL);
    if (ok) {
        agy_wake_signal(ag->wake_pipe[1]);
    }
}

static void agy_acp_handle_approve(
    AntigravityManager *ag,
    Client *client,
    const char *id,
    const char *nonce,
    const char *req_id,
    const char *option_id,
    const char *decision
) {
    AgyWatch *w = agy_acp_find_watch_ref(ag, id);
    if (!w) {
        agy_send_ack(ag, client, "approve", id, nonce, false, "Antigravity session is not active", NULL, NULL);
        return;
    }

    char resolved_req_id[128] = "";
    char chosen_opt[128] = "";
    bool cancelled = false;
    bool skip_slot = false;
    bool found = false;
    bool resolved_ok = false;
    char err_buf[256] = "";

    pthread_mutex_lock(&w->mu);
    skip_slot = w->acp_skip_permissions;
    for (size_t i = 0u; i < w->acp_request_count; i++) {
        AgyRequest *r = &w->acp_requests[i];
        bool match = (req_id && req_id[0] != '\0')
            ? (r->id && strcmp(r->id, req_id) == 0)
            : (r->kind && strcmp(r->kind, "permission") == 0);
        if (match) {
            found = true;
            (void)snprintf(resolved_req_id, sizeof(resolved_req_id), "%s", r->id ? r->id : "");
            resolved_ok = agy_acp_resolve_permission_option(
                r->options, r->option_count, option_id, decision,
                chosen_opt, sizeof(chosen_opt), &cancelled, err_buf, sizeof(err_buf)
            );
            break;
        }
    }
    pthread_mutex_unlock(&w->mu);

    if (!found) {
        agy_watch_unref(ag, w);
        agy_send_ack(ag, client, "approve", id, nonce, false, "Request is no longer pending", NULL, NULL);
        return;
    }
    if (!resolved_ok) {
        agy_watch_unref(ag, w);
        agy_send_ack(ag, client, "approve", id, nonce, false,
                     err_buf[0] ? err_buf : "Invalid approval option", NULL, NULL);
        return;
    }

    AgyAcpClient *acp = agy_acp_slot_borrow_existing(ag, skip_slot);
    if (!acp) {
        agy_watch_unref(ag, w);
        agy_send_ack(ag, client, "approve", id, nonce, false, "Antigravity ACP daemon is not active", NULL, NULL);
        return;
    }
    RelayStatus st = agy_acp_respond_permission(acp, resolved_req_id, chosen_opt, cancelled);
    agy_acp_slot_release(ag, skip_slot, acp);

    if (st == STATUS_OK) {
        pthread_mutex_lock(&w->mu);
        for (size_t i = 0u; i < w->acp_request_count; i++) {
            if (w->acp_requests[i].id && strcmp(w->acp_requests[i].id, resolved_req_id) == 0) {
                agy_request_free(&w->acp_requests[i]);
                if (i + 1u < w->acp_request_count) {
                    memmove(&w->acp_requests[i], &w->acp_requests[i + 1u],
                            (w->acp_request_count - i - 1u) * sizeof(AgyRequest));
                }
                w->acp_request_count--;
                break;
            }
        }
        pthread_mutex_unlock(&w->mu);
        agy_acp_publish_watch(w, false, false);
        agy_wake_signal(ag->wake_pipe[1]);
    }
    agy_watch_unref(ag, w);
    agy_send_ack(ag, client, "approve", id, nonce, st == STATUS_OK,
                 st == STATUS_OK ? NULL : "Failed sending approval response", NULL, NULL);
}

static const char *agy_acp_resolve_elicit_opt(const AgyQuestion *q, const char *input) {
    if (!q || !input) return input ? input : "";
    for (size_t i = 0u; i < q->option_value_count; i++) {
        if (q->option_values[i] && strcmp(q->option_values[i], input) == 0) {
            return q->option_values[i];
        }
    }
    for (size_t i = 0u; i < q->option_count && i < q->option_value_count; i++) {
        if (q->options[i] && strcmp(q->options[i], input) == 0 && q->option_values[i]) {
            return q->option_values[i];
        }
    }
    return input;
}

static void agy_acp_add_coerced_scalar(yyjson_mut_doc *doc, yyjson_mut_val *obj,
                                       const char *key, const char *field_type, const char *raw) {
    const char *ft = field_type ? field_type : "string";
    if (strcasecmp(ft, "boolean") == 0) {
        if (strcasecmp(raw, "true") == 0 || strcmp(raw, "1") == 0 || strcasecmp(raw, "yes") == 0) {
            yyjson_mut_obj_add_bool(doc, obj, key, true);
            return;
        }
        if (strcasecmp(raw, "false") == 0 || strcmp(raw, "0") == 0 || strcasecmp(raw, "no") == 0) {
            yyjson_mut_obj_add_bool(doc, obj, key, false);
            return;
        }
    } else if (strcasecmp(ft, "integer") == 0) {
        char *endp = NULL;
        long long n = strtoll(raw, &endp, 10);
        if (endp && endp != raw && *endp == '\0') {
            yyjson_mut_obj_add_sint(doc, obj, key, (int64_t)n);
            return;
        }
    } else if (strcasecmp(ft, "number") == 0) {
        char *endp = NULL;
        double d = strtod(raw, &endp);
        if (endp && endp != raw && *endp == '\0') {
            yyjson_mut_obj_add_real(doc, obj, key, d);
            return;
        }
    }
    yyjson_mut_obj_add_strcpy(doc, obj, key, raw ? raw : "");
}

static void agy_acp_handle_answer(
    AntigravityManager *ag,
    Client *client,
    yyjson_val *root,
    const char *id,
    const char *nonce
) {
    const char *req_id = agy_jstr(root, "reqId");
    const char *action = agy_jstr(root, "action");
    if (action[0] == '\0') action = agy_jstr(root, "decision");
    yyjson_val *answers = yyjson_obj_get(root, "answers");

    AgyWatch *w = agy_acp_find_watch_ref(ag, id);
    if (!w) {
        agy_send_ack(ag, client, "answer", id, nonce, false, "Antigravity session is not active", NULL, NULL);
        return;
    }

    AgyRequest req_copy;
    memset(&req_copy, 0, sizeof(req_copy));
    bool found = false;
    bool skip_slot = false;

    pthread_mutex_lock(&w->mu);
    skip_slot = w->acp_skip_permissions;
    for (size_t i = 0u; i < w->acp_request_count; i++) {
        AgyRequest *r = &w->acp_requests[i];
        bool match = (req_id[0] != '\0')
            ? (r->id && strcmp(r->id, req_id) == 0)
            : (r->kind && strcmp(r->kind, "question") == 0);
        if (match) {
            (void)agy_acp_request_clone(&req_copy, r);
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&w->mu);

    if (!found) {
        agy_watch_unref(ag, w);
        agy_send_ack(ag, client, "answer", id, nonce, false, "Request is no longer pending", NULL, NULL);
        return;
    }

    char *content_json = NULL;
    size_t content_len = 0u;
    const char *wire_action = "accept";
    if (strcasecmp(action, "cancel") == 0) {
        wire_action = "cancel";
    } else if (strcasecmp(action, "decline") == 0) {
        wire_action = "decline";
    } else {
        yyjson_mut_doc *cdoc = yyjson_mut_doc_new(NULL);
        if (cdoc) {
            yyjson_mut_val *cobj = yyjson_mut_obj(cdoc);
            yyjson_mut_doc_set_root(cdoc, cobj);
            if (req_copy.question_count > 0u) {
                for (size_t qi = 0u; qi < req_copy.question_count; qi++) {
                    const AgyQuestion *q = &req_copy.questions[qi];
                    const char *qid = q->id ? q->id : "";
                    yyjson_val *av = yyjson_is_obj(answers) ? yyjson_obj_get(answers, qid) : NULL;
                    if (q->multi_select || (q->field_type && strcasecmp(q->field_type, "array") == 0)) {
                        yyjson_mut_val *arr = yyjson_mut_arr(cdoc);
                        if (yyjson_is_arr(av)) {
                            size_t vi = 0u, vmax = 0u;
                            yyjson_val *vv = NULL;
                            yyjson_arr_foreach(av, vi, vmax, vv) {
                                if (yyjson_is_str(vv) && yyjson_get_str(vv)[0] != '\0') {
                                    yyjson_mut_arr_add_strcpy(cdoc, arr, agy_acp_resolve_elicit_opt(q, yyjson_get_str(vv)));
                                }
                            }
                        } else if (yyjson_is_str(av) && yyjson_get_str(av)[0] != '\0') {
                            yyjson_mut_arr_add_strcpy(cdoc, arr, agy_acp_resolve_elicit_opt(q, yyjson_get_str(av)));
                        }
                        if (q->required && yyjson_mut_arr_size(arr) == 0u) {
                            yyjson_mut_doc_free(cdoc);
                            agy_request_free(&req_copy);
                            agy_watch_unref(ag, w);
                            agy_send_ack(ag, client, "answer", id, nonce, false,
                                         "Answer every required question", NULL, NULL);
                            return;
                        }
                        if (yyjson_mut_arr_size(arr) > 0u) {
                            yyjson_mut_val *k = yyjson_mut_strcpy(cdoc, qid);
                            if (k) (void)yyjson_mut_obj_add(cobj, k, arr);
                        }
                    } else {
                        const char *raw_v = "";
                        if (yyjson_is_str(av)) {
                            raw_v = yyjson_get_str(av);
                        } else if (yyjson_is_arr(av) && yyjson_arr_size(av) > 0u) {
                            yyjson_val *v0 = yyjson_arr_get(av, 0u);
                            if (yyjson_is_str(v0)) raw_v = yyjson_get_str(v0);
                        }
                        if (q->required && raw_v[0] == '\0') {
                            yyjson_mut_doc_free(cdoc);
                            agy_request_free(&req_copy);
                            agy_watch_unref(ag, w);
                            agy_send_ack(ag, client, "answer", id, nonce, false,
                                         "Answer every required question", NULL, NULL);
                            return;
                        }
                        if (raw_v[0] != '\0') {
                            const char *mapped = agy_acp_resolve_elicit_opt(q, raw_v);
                            agy_acp_add_coerced_scalar(cdoc, cobj, qid, q->field_type, mapped);
                        }
                    }
                }
            } else if (yyjson_is_obj(answers)) {
                size_t oi = 0u, omax = 0u;
                yyjson_val *ok = NULL, *ov = NULL;
                yyjson_obj_foreach(answers, oi, omax, ok, ov) {
                    const char *ks = yyjson_get_str(ok);
                    if (!ks) continue;
                    if (yyjson_is_str(ov)) {
                        yyjson_mut_obj_add_strcpy(cdoc, cobj, ks, yyjson_get_str(ov));
                    } else if (yyjson_is_arr(ov)) {
                        yyjson_mut_val *copied = yyjson_val_mut_copy(cdoc, ov);
                        yyjson_mut_val *mk = yyjson_mut_strcpy(cdoc, ks);
                        if (mk && copied) (void)yyjson_mut_obj_add(cobj, mk, copied);
                    }
                }
            }
            content_json = yyjson_mut_to_str(cdoc, &content_len);
            yyjson_mut_doc_free(cdoc);
        }
    }

    AgyAcpClient *acp = agy_acp_slot_borrow_existing(ag, skip_slot);
    RelayStatus st = STATUS_ERR_IO;
    if (acp) {
        st = agy_acp_respond_elicitation(acp, req_copy.id, wire_action, content_json, content_len);
        agy_acp_slot_release(ag, skip_slot, acp);
    }
    free(content_json);

    if (st == STATUS_OK) {
        pthread_mutex_lock(&w->mu);
        for (size_t i = 0u; i < w->acp_request_count; i++) {
            if (w->acp_requests[i].id && req_copy.id &&
                strcmp(w->acp_requests[i].id, req_copy.id) == 0) {
                agy_request_free(&w->acp_requests[i]);
                if (i + 1u < w->acp_request_count) {
                    memmove(&w->acp_requests[i], &w->acp_requests[i + 1u],
                            (w->acp_request_count - i - 1u) * sizeof(AgyRequest));
                }
                w->acp_request_count--;
                break;
            }
        }
        pthread_mutex_unlock(&w->mu);
        agy_acp_publish_watch(w, false, false);
        agy_wake_signal(ag->wake_pipe[1]);
    }
    agy_request_free(&req_copy);
    agy_watch_unref(ag, w);
    agy_send_ack(ag, client, "answer", id, nonce, st == STATUS_OK,
                 st == STATUS_OK ? NULL : "Failed sending elicitation response", NULL, NULL);
}

static void agy_acp_handle_wake(AntigravityManager *ag, Client *client, const char *id, const char *nonce) {
    AgyWatch *w = NULL;
    AgyAcpClient *acp = NULL;
    bool skip_slot = false;
    char err_buf[256] = "";
    if (!agy_acp_ensure_session(ag, client, id, &w, &acp, &skip_slot, err_buf, sizeof(err_buf))) {
        agy_send_ack(ag, client, "wake", id, nonce, false,
                     err_buf[0] ? err_buf : "Could not attach Antigravity ACP session", NULL, NULL);
        return;
    }
    agy_acp_slot_release(ag, skip_slot, acp);
    agy_acp_publish_watch(w, true, false);
    agy_watch_unref(ag, w);
    agy_send_ack(ag, client, "wake", id, nonce, true, NULL, NULL, NULL);
}

static void agy_acp_apply_settings(
    AntigravityManager *ag,
    Client *client,
    const char *id,
    const char *nonce,
    const char *model,
    const char *effort,
    const char *perm_mode
) {
    AgyWatch *w = agy_acp_find_watch_ref(ag, id);
    if (!w) {
        agy_send_ack(ag, client, "settings", id, nonce, true, NULL, NULL, NULL);
        return;
    }
    bool skip_slot = false;
    pthread_mutex_lock(&w->mu);
    skip_slot = w->acp_skip_permissions;
    pthread_mutex_unlock(&w->mu);

    AgyAcpClient *acp = agy_acp_slot_borrow_existing(ag, skip_slot);
    char err_buf[256] = "";
    bool ok = true;
    if (acp) {
        ok = agy_acp_apply_prefs_rpc(acp, w, id, model, effort, perm_mode, false, err_buf, sizeof(err_buf));
        agy_acp_slot_release(ag, skip_slot, acp);
    }
    agy_acp_publish_watch(w, false, false);
    agy_watch_unref(ag, w);
    agy_send_ack(ag, client, "settings", id, nonce, ok,
                 ok ? NULL : (err_buf[0] ? err_buf : "Failed updating settings"), NULL, NULL);
}

typedef struct AgyAsyncOp {
    AntigravityManager *ag;
    Client *client;
    char op[32];
    char *raw_json;
    size_t raw_len;
} AgyAsyncOp;

static bool agy_refresh_model_catalog_sync(AntigravityManager *ag, char **out_json_copy, size_t *out_len_copy) {
    if (out_json_copy) *out_json_copy = NULL;
    if (out_len_copy) *out_len_copy = 0u;

    AgyRpcResponse resp;
    RelayStatus st = agy_rpc_unary_retry(
        ag, AGY_SVC_LS, "GetCascadeModelConfigData", AGY_HDR_LS_CSRF,
        "{}", 2u, 6000, &resp
    );

    yyjson_mut_doc *out_doc = yyjson_mut_doc_new(NULL);
    if (!out_doc) {
        agy_rpc_response_free(&resp);
        return false;
    }
    yyjson_mut_val *oroot = yyjson_mut_obj(out_doc);
    yyjson_mut_doc_set_root(out_doc, oroot);
    yyjson_mut_obj_add_str(out_doc, oroot, "t", "models");
    yyjson_mut_obj_add_str(out_doc, oroot, "provider", "antigravity");
    yyjson_mut_obj_add_bool(out_doc, oroot, "allowFullAccess", true);

    AgyModelVariant *variants = NULL;
    size_t vcount = 0u;

    AgyGroupedModel *groups = NULL;
    size_t gcount = 0u;

    char def_slug[128] = "";
    char def_effort[24] = "";

    if (st == STATUS_OK && resp.body && resp.body_len > 0u) {
        yyjson_doc *doc = yyjson_read(resp.body, resp.body_len, 0);
        if (doc) {
            agy_parse_model_catalog_doc(
                yyjson_doc_get_root(doc),
                &variants, &vcount,
                &groups, &gcount,
                def_slug, sizeof(def_slug),
                def_effort, sizeof(def_effort)
            );
            yyjson_doc_free(doc);
        }
    } else if (resp.err_msg[0] != '\0') {
        yyjson_mut_obj_add_strcpy(out_doc, oroot, "error", resp.err_msg);
    }
    agy_rpc_response_free(&resp);

    yyjson_mut_val *marr = yyjson_mut_arr(out_doc);
    for (size_t gi = 0u; gi < gcount; gi++) {
        AgyGroupedModel *gm = &groups[gi];
        /* Sort efforts ascending: minimal < low < medium < high < xhigh < max */
        for (size_t a = 0u; a < gm->effort_count; a++) {
            for (size_t b = a + 1u; b < gm->effort_count; b++) {
                if (agy_effort_rank(gm->efforts[b]) < agy_effort_rank(gm->efforts[a])) {
                    char tmp[24];
                    memcpy(tmp, gm->efforts[a], sizeof(tmp));
                    memcpy(gm->efforts[a], gm->efforts[b], sizeof(tmp));
                    memcpy(gm->efforts[b], tmp, sizeof(tmp));
                }
            }
        }
        const char *m_def_eff = "";
        for (size_t ei = 0u; ei < gm->effort_count; ei++) {
            if (strcmp(gm->efforts[ei], "high") == 0) {
                m_def_eff = "high";
                break;
            }
        }
        if (m_def_eff[0] == '\0' && gm->effort_count > 0u) {
            m_def_eff = gm->efforts[0];
        }

        yyjson_mut_val *mo = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_strcpy(out_doc, mo, "slug", gm->slug);
        yyjson_mut_obj_add_strcpy(out_doc, mo, "name", gm->name);
        if (gm->desc[0] != '\0') {
            yyjson_mut_obj_add_strcpy(out_doc, mo, "description", gm->desc);
        }
        yyjson_mut_obj_add_strcpy(out_doc, mo, "defaultEffort", m_def_eff);
        yyjson_mut_val *earr = yyjson_mut_arr(out_doc);
        for (size_t ei = 0u; ei < gm->effort_count; ei++) {
            yyjson_mut_arr_add_strcpy(out_doc, earr, gm->efforts[ei]);
        }
        yyjson_mut_obj_add_val(out_doc, mo, "efforts", earr);
        yyjson_mut_arr_add_val(marr, mo);
    }

    if (def_slug[0] == '\0' && gcount > 0u) {
        (void)snprintf(def_slug, sizeof(def_slug), "%s", groups[0].slug);
        (void)snprintf(def_effort, sizeof(def_effort), "%s",
                       groups[0].effort_count > 0u ? "high" : "");
    }
    free(groups);

    yyjson_mut_obj_add_val(out_doc, oroot, "models", marr);

    static const struct {
        const char *id;
        const char *name;
        const char *desc;
    } kModes[] = {
        {"default", "Default", "Ask before edits and commands, per your permission settings."},
        {"accept-edits", "Accept edits", "Approve file edits in the workspace without asking."},
        {"auto", "Auto", "Approve edits and safe commands; ask before irreversible actions."},
        {"plan", "Plan", "Plan carefully before executing a task."},
        {"full-access", "Turbo", "Auto-Approves All Edits And Commands"},
    };
    yyjson_mut_val *modes_arr = yyjson_mut_arr(out_doc);
    for (size_t mi = 0u; mi < sizeof(kModes) / sizeof(kModes[0]); mi++) {
        yyjson_mut_val *mobj = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_str(out_doc, mobj, "id", kModes[mi].id);
        yyjson_mut_obj_add_str(out_doc, mobj, "name", kModes[mi].name);
        yyjson_mut_obj_add_str(out_doc, mobj, "description", kModes[mi].desc);
        yyjson_mut_arr_add_val(modes_arr, mobj);
    }
    yyjson_mut_obj_add_val(out_doc, oroot, "modes", modes_arr);

    yyjson_mut_val *def_obj = yyjson_mut_obj(out_doc);
    yyjson_mut_obj_add_strcpy(out_doc, def_obj, "model", def_slug);
    yyjson_mut_obj_add_strcpy(out_doc, def_obj, "effort", def_effort);
    yyjson_mut_obj_add_str(out_doc, def_obj, "mode", "default");
    yyjson_mut_obj_add_val(out_doc, oroot, "default", def_obj);

    size_t out_len = 0u;
    char *out_json = yyjson_mut_to_str(out_doc, &out_len);
    yyjson_mut_doc_free(out_doc);

    if (st == STATUS_OK && out_json) {
        pthread_mutex_lock(&ag->mu);
        free(ag->models_json);
        ag->models_json = agy_strdup_n(out_json, out_len);
        ag->models_len = ag->models_json ? out_len : 0u;
        ag->models_fetched_ms = monotonic_ms();
        free(ag->model_variants);
        ag->model_variants = variants;
        ag->model_variant_count = vcount;
        pthread_mutex_unlock(&ag->mu);
        variants = NULL;
    }
    free(variants);

    if (out_json) {
        if (out_json_copy) {
            *out_json_copy = out_json;
            if (out_len_copy) *out_len_copy = out_len;
        } else {
            free(out_json);
        }
        return st == STATUS_OK;
    }
    return false;
}

static void agy_handle_models_op(AntigravityManager *ag, Client *client) {
    uint64_t now = monotonic_ms();
    char *cached = NULL;
    size_t cached_len = 0u;
    bool hub_live = agy_hub_is_live(ag, false);

    pthread_mutex_lock(&ag->mu);
    if (ag->models_json && ag->models_len > 0u &&
        (!hub_live || now - ag->models_fetched_ms < AGY_MODELS_TTL_MS)) {
        cached = agy_strdup_n(ag->models_json, ag->models_len);
        cached_len = ag->models_len;
    }
    pthread_mutex_unlock(&ag->mu);

    if (cached) {
        (void)agy_push_safe(ag, client, cached, cached_len);
        free(cached);
        return;
    }

    if (!hub_live && !agy_hub_is_live(ag, true)) {
        /* Desktop Hub is closed: return default modes without prewarming agy acp */
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "models");
            yyjson_mut_obj_add_str(doc, r, "provider", "antigravity");
            yyjson_mut_obj_add_bool(doc, r, "allowFullAccess", true);
            yyjson_mut_obj_add_val(doc, r, "models", yyjson_mut_arr(doc));
            static const struct {
                const char *id;
                const char *name;
                const char *desc;
            } kOffModes[] = {
                {"default", "Default", "Ask before edits and commands, per your permission settings."},
                {"accept-edits", "Accept edits", "Approve file edits in the workspace without asking."},
                {"auto", "Auto", "Approve edits and safe commands; ask before irreversible actions."},
                {"plan", "Plan", "Plan carefully before executing a task."},
                {"full-access", "Turbo", "Auto-Approves All Edits And Commands"},
            };
            yyjson_mut_val *marr = yyjson_mut_arr(doc);
            for (size_t i = 0u; i < sizeof(kOffModes) / sizeof(kOffModes[0]); i++) {
                yyjson_mut_val *mo = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_str(doc, mo, "id", kOffModes[i].id);
                yyjson_mut_obj_add_str(doc, mo, "name", kOffModes[i].name);
                yyjson_mut_obj_add_str(doc, mo, "description", kOffModes[i].desc);
                yyjson_mut_arr_add_val(marr, mo);
            }
            yyjson_mut_obj_add_val(doc, r, "modes", marr);
            yyjson_mut_val *def = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, def, "model", "");
            yyjson_mut_obj_add_str(doc, def, "effort", "");
            yyjson_mut_obj_add_str(doc, def, "mode", "default");
            yyjson_mut_obj_add_val(doc, r, "default", def);
            agy_emit_doc(ag, client, doc);
            yyjson_mut_doc_free(doc);
        }
        return;
    }

    char *out_json = NULL;
    size_t out_len = 0u;
    (void)agy_refresh_model_catalog_sync(ag, &out_json, &out_len);
    if (out_json) {
        (void)agy_push_safe(ag, client, out_json, out_len);
        free(out_json);
    }
}

static void agy_handle_open_offline_op(
    AntigravityManager *ag,
    Client *client,
    const char *id,
    const char *nonce,
    bool is_more,
    bool is_subagent,
    const char *title_override,
    const char *cwd_override,
    bool emit_ack
) {
    if (!agy_valid_conv_id(id)) {
        if (emit_ack) {
            agy_send_ack(ag, client, is_more ? "more" : "open", id, nonce, false,
                         "Invalid conversation id", NULL, NULL);
        }
        return;
    }

    char title_hint[256] = "";
    char cwd_hint[PATH_MAX] = "";
    char app_dir[64] = "";
    bool running_hint = false;

    pthread_mutex_lock(&ag->mu);
    bool empty_threads = (ag->thread_count == 0u);
    pthread_mutex_unlock(&ag->mu);
    if (empty_threads) {
        agy_refresh_list_sync(ag, false);
    }

    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->thread_count; i++) {
        if (strcmp(ag->threads[i].id, id) == 0) {
            (void)snprintf(title_hint, sizeof(title_hint), "%s", ag->threads[i].title);
            (void)snprintf(cwd_hint, sizeof(cwd_hint), "%s", ag->threads[i].cwd);
            (void)snprintf(app_dir, sizeof(app_dir), "%s", ag->threads[i].app_data_dir);
            running_hint = ag->threads[i].running;
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);

    if (title_override && title_override[0] != '\0') {
        (void)snprintf(title_hint, sizeof(title_hint), "%s", title_override);
    }
    if (cwd_override && cwd_override[0] != '\0') {
        (void)snprintf(cwd_hint, sizeof(cwd_hint), "%s", cwd_override);
    }

    AgyWatch *w = agy_watch_get_or_create_mode(
        ag, client, id, AGY_WATCH_OFFLINE, is_subagent, title_hint, cwd_hint, app_dir
    );
    if (!w) {
        if (emit_ack) {
            agy_send_ack(ag, client, is_more ? "more" : "open", id, nonce, false,
                         "Could not open offline conversation", NULL, NULL);
        }
        return;
    }

    int window = AGY_OFFLINE_DEFAULT_WINDOW;
    pthread_mutex_lock(&w->mu);
    if (w->offline_window <= 0) {
        w->offline_window = AGY_OFFLINE_DEFAULT_WINDOW;
    }
    if (is_more) {
        w->offline_window += AGY_OFFLINE_DEFAULT_WINDOW;
    }
    window = w->offline_window;
    if (app_dir[0] == '\0' && w->app_data_dir[0] != '\0') {
        (void)snprintf(app_dir, sizeof(app_dir), "%s", w->app_data_dir);
    }
    pthread_mutex_unlock(&w->mu);

    AgyMeta meta;
    AgyTurn *turns = NULL;
    size_t turn_count = 0u;
    bool has_older = false;
    (void)agy_read_offline_transcript(
        ag, id, app_dir, title_hint, cwd_hint, running_hint, is_subagent,
        window, &meta, &turns, &turn_count, &has_older
    );

    yyjson_mut_doc *odoc = yyjson_mut_doc_new(NULL);
    char *open_json = NULL;
    size_t open_len = 0u;
    if (odoc) {
        yyjson_mut_val *oroot = yyjson_mut_obj(odoc);
        yyjson_mut_doc_set_root(odoc, oroot);
        yyjson_mut_obj_add_str(odoc, oroot, "t", "open");
        yyjson_mut_obj_add_str(odoc, oroot, "provider", "antigravity");
        yyjson_mut_obj_add_strcpy(odoc, oroot, "id", id);
        yyjson_mut_obj_add_val(odoc, oroot, "meta", agy_meta_to_json(odoc, &meta));
        yyjson_mut_val *tarr = yyjson_mut_arr(odoc);
        for (size_t i = 0u; i < turn_count; i++) {
            yyjson_mut_arr_add_val(tarr, agy_turn_to_json(odoc, &turns[i]));
        }
        yyjson_mut_obj_add_val(odoc, oroot, "turns", tarr);
        yyjson_mut_obj_add_bool(odoc, oroot, "more", is_more);
        yyjson_mut_obj_add_bool(odoc, oroot, "hasMore", has_older);
        open_json = yyjson_mut_to_str(odoc, &open_len);
        yyjson_mut_doc_free(odoc);
    }

    agy_meta_free(&meta);
    for (size_t i = 0u; i < turn_count; i++) {
        agy_turn_free(&turns[i]);
    }
    free(turns);

    if (open_json) {
        pthread_mutex_lock(&w->mu);
        free(w->last_open_json);
        w->last_open_json = agy_strdup_n(open_json, open_len);
        w->last_open_len = w->last_open_json ? open_len : 0u;
        w->have_snapshot = true;
        pthread_mutex_unlock(&w->mu);

        (void)agy_push_safe(ag, client, open_json, open_len);
        free(open_json);
    }
    agy_watch_unref(ag, w);

    if (emit_ack) {
        agy_send_ack(ag, client, is_more ? "more" : "open", id, nonce, true, NULL, NULL, NULL);
    }
}

/* --- Deep on-demand streaming search (metadata + SQLite LIKE/FTS5 + bounded transcript scan) --- */

static const char *agy_memcasestr(const char *hay, size_t hay_len, const char *needle_lower, size_t needle_len) {
    if (!hay || !needle_lower || needle_len == 0u || hay_len < needle_len) {
        return NULL;
    }
    unsigned char first = (unsigned char)needle_lower[0];
    size_t lim = hay_len - needle_len;
    for (size_t i = 0u; i <= lim; i++) {
        if ((unsigned char)tolower((unsigned char)hay[i]) == first) {
            size_t j = 1u;
            for (; j < needle_len; j++) {
                if ((unsigned char)tolower((unsigned char)hay[i + j]) != (unsigned char)needle_lower[j]) {
                    break;
                }
            }
            if (j == needle_len) {
                return hay + i;
            }
        }
    }
    return NULL;
}

static void agy_format_search_snippet(
    const char *buf,
    size_t buf_len,
    size_t match_off,
    size_t match_len,
    char *out,
    size_t out_cap
) {
    if (!out || out_cap == 0u) return;
    out[0] = '\0';
    if (!buf || buf_len == 0u) return;

    size_t start = match_off > 60u ? match_off - 60u : 0u;
    size_t end = match_off + match_len + 90u;
    if (end > buf_len) end = buf_len;
    while (start < match_off && agy_is_utf8_cont((unsigned char)buf[start])) start++;
    while (end > match_off + match_len && end < buf_len && agy_is_utf8_cont((unsigned char)buf[end])) end--;

    StrBuf raw;
    strbuf_init(&raw);
    for (size_t i = start; i < end; i++) {
        char c = buf[i];
        if (c == '\\' && i + 1u < end) {
            char nxt = buf[i + 1u];
            if (nxt == 'n' || nxt == 'r' || nxt == 't') {
                (void)strbuf_append(&raw, " ", 1u);
                i++;
                continue;
            }
            if (nxt == '"' || nxt == '\\') {
                (void)strbuf_append(&raw, &nxt, 1u);
                i++;
                continue;
            }
        }
        if (c == '"' || c == '{' || c == '}' || c == '\r' || c == '\n' || c == '\t') {
            (void)strbuf_append(&raw, " ", 1u);
        } else {
            (void)strbuf_append(&raw, &c, 1u);
        }
    }
    char *cl = agy_clip_plain(raw.data ? raw.data : "", out_cap - 1u);
    strbuf_free(&raw);
    if (cl) {
        (void)snprintf(out, out_cap, "%s", cl);
        free(cl);
    }
}

static bool agy_stream_scan_transcript(
    const char *path,
    const char *needle_lower,
    size_t needle_len,
    char *out_snippet,
    size_t snippet_cap
) {
    if (!path || !needle_lower || needle_len == 0u) {
        return false;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return false;
    }
    enum { CHUNK_SZ = 65536 };
    size_t overlap = needle_len > 1u ? needle_len - 1u : 0u;
    if (overlap > 256u) overlap = 256u;
    char *buf = (char *)malloc(CHUNK_SZ + overlap + 1u);
    if (!buf) {
        fclose(fp);
        return false;
    }

    size_t carry = 0u;
    size_t total_read = 0u;
    bool matched = false;
    while (total_read < AGY_SEARCH_MAX_FILE_BYTES) {
        size_t to_read = CHUNK_SZ;
        if (total_read + to_read > AGY_SEARCH_MAX_FILE_BYTES) {
            to_read = AGY_SEARCH_MAX_FILE_BYTES - total_read;
        }
        size_t n = fread(buf + carry, 1u, to_read, fp);
        if (n == 0u) {
            break;
        }
        total_read += n;
        size_t avail = carry + n;
        buf[avail] = '\0';

        const char *hit = agy_memcasestr(buf, avail, needle_lower, needle_len);
        if (hit) {
            if (out_snippet && snippet_cap > 0u) {
                agy_format_search_snippet(buf, avail, (size_t)(hit - buf), needle_len,
                                          out_snippet, snippet_cap);
            }
            matched = true;
            break;
        }
        if (n < to_read || feof(fp) || ferror(fp)) {
            break;
        }
        if (overlap > 0u && avail > overlap) {
            memmove(buf, buf + avail - overlap, overlap);
            carry = overlap;
        } else {
            carry = avail < overlap ? avail : overlap;
        }
    }

    free(buf);
    fclose(fp);
    return matched;
}

static void agy_search_sqlite_db(
    const char *db_path,
    const char *source_dir,
    const char *q,
    AgyThread **hits,
    size_t *hit_count,
    size_t *hit_cap,
    char **seen_ids,
    size_t *seen_count,
    size_t seen_cap,
    char ***fts_ids,
    size_t *fts_count,
    size_t *fts_cap
) {
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK || !db) {
        if (db) sqlite3_close(db);
        return;
    }
    sqlite3_busy_timeout(db, 150);

    bool has_non_top = false, has_spawner = false, has_parent = false, has_nesting = false;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA table_info('conversation_summaries')", -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *cname = (const char *)sqlite3_column_text(stmt, 1);
            if (!cname) continue;
            if (strcasecmp(cname, "non_top_level") == 0) has_non_top = true;
            else if (strcasecmp(cname, "spawner_conversation_id") == 0) has_spawner = true;
            else if (strcasecmp(cname, "parent_conversation_id") == 0) has_parent = true;
            else if (strcasecmp(cname, "nesting_depth") == 0) has_nesting = true;
        }
        sqlite3_finalize(stmt);
    }

    /* 1. Metadata LIKE match */
    if (*hit_count < AGY_SEARCH_MAX_RESULTS) {
        char sql[640];
        (void)snprintf(
            sql, sizeof(sql),
            "SELECT conversation_id, title, preview, last_modified_time, workspace_uris "
            "FROM conversation_summaries "
            "WHERE %s AND %s AND %s AND %s "
            "AND (title LIKE ?1 OR preview LIKE ?1 OR workspace_uris LIKE ?1) "
            "ORDER BY last_modified_time DESC LIMIT 50",
            has_non_top ? "non_top_level = 0" : "1",
            has_parent ? "parent_conversation_id = ''" : "1",
            has_spawner ? "spawner_conversation_id = ''" : "1",
            has_nesting ? "nesting_depth = 0" : "1"
        );
        char like_pat[300];
        (void)snprintf(like_pat, sizeof(like_pat), "%%%s%%", q);
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, like_pat, -1, SQLITE_TRANSIENT);
            while (sqlite3_step(stmt) == SQLITE_ROW && *hit_count < AGY_SEARCH_MAX_RESULTS) {
                const char *cid = (const char *)sqlite3_column_text(stmt, 0);
                if (!cid || cid[0] == '\0') continue;
                bool dup = false;
                for (size_t si = 0u; si < *seen_count; si++) {
                    if (seen_ids[si] && strcmp(seen_ids[si], cid) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (dup) continue;
                if (*hit_count == *hit_cap) {
                    size_t ncap = *hit_cap > 0u ? (*hit_cap) * 2u : 32u;
                    AgyThread *g = (AgyThread *)realloc(*hits, ncap * sizeof(AgyThread));
                    if (!g) break;
                    *hits = g;
                    *hit_cap = ncap;
                }
                AgyThread *t = &(*hits)[(*hit_count)++];
                memset(t, 0, sizeof(*t));
                (void)snprintf(t->id, sizeof(t->id), "%s", cid);
                (void)snprintf(t->app_data_dir, sizeof(t->app_data_dir), "%s", source_dir);
                t->is_cli = (strcmp(source_dir, "antigravity-cli") == 0);
                const char *tt = (const char *)sqlite3_column_text(stmt, 1);
                const char *pp = (const char *)sqlite3_column_text(stmt, 2);
                const char *lmt = (const char *)sqlite3_column_text(stmt, 3);
                const char *wu = (const char *)sqlite3_column_text(stmt, 4);
                (void)snprintf(t->title, sizeof(t->title), "%s",
                               (tt && tt[0]) ? tt : ((pp && pp[0]) ? pp : "Conversation"));
                (void)snprintf(t->preview, sizeof(t->preview), "%s", pp ? pp : "");
                t->recency_ms = lmt ? agy_parse_rfc3339_ms(lmt) : 0;
                agy_extract_first_workspace_uri(wu, t->cwd, sizeof(t->cwd));
                if (*seen_count < seen_cap) {
                    seen_ids[(*seen_count)++] = agy_strdup(cid);
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    /* 2. Read-only FTS5 conversations_fts lookup (if present) */
    StrBuf fts_q;
    strbuf_init(&fts_q);
    (void)strbuf_append(&fts_q, "\"", 1u);
    for (const char *p = q; *p; p++) {
        if (*p == '"') {
            (void)strbuf_append(&fts_q, "\"\"", 2u);
        } else {
            (void)strbuf_append(&fts_q, p, 1u);
        }
    }
    (void)strbuf_append(&fts_q, "\"", 1u);

    const char *fts_sql =
        "SELECT conversation_id FROM conversations_fts "
        "WHERE conversations_fts MATCH ?1 "
        "ORDER BY last_modified_time DESC LIMIT 80";
    if (fts_q.data && sqlite3_prepare_v2(db, fts_sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, fts_q.data, -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *cid = (const char *)sqlite3_column_text(stmt, 0);
            if (cid && cid[0] != '\0') {
                (void)agy_str_set_add(fts_ids, fts_count, fts_cap, cid);
            }
        }
        sqlite3_finalize(stmt);
    }
    strbuf_free(&fts_q);
    sqlite3_close(db);
}

static void agy_handle_search_op(AntigravityManager *ag, Client *client, yyjson_val *root,
                                 const char *id, const char *nonce) {
    const char *raw_q = agy_jstr(root, "query");
    if (raw_q[0] == '\0') raw_q = agy_jstr(root, "q");
    while (*raw_q == ' ' || *raw_q == '\t' || *raw_q == '\r' || *raw_q == '\n') raw_q++;

    char q[256];
    (void)snprintf(q, sizeof(q), "%s", raw_q);
    size_t qlen = strlen(q);
    while (qlen > 0u && (q[qlen - 1u] == ' ' || q[qlen - 1u] == '\t' ||
                         q[qlen - 1u] == '\r' || q[qlen - 1u] == '\n')) {
        q[--qlen] = '\0';
    }

    yyjson_mut_doc *sdoc = yyjson_mut_doc_new(NULL);
    if (!sdoc) {
        agy_send_ack(ag, client, "search", id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *sr = yyjson_mut_obj(sdoc);
    yyjson_mut_doc_set_root(sdoc, sr);
    yyjson_mut_obj_add_str(sdoc, sr, "t", "ack");
    yyjson_mut_obj_add_str(sdoc, sr, "op", "search");
    yyjson_mut_obj_add_str(sdoc, sr, "provider", "antigravity");
    yyjson_mut_obj_add_strcpy(sdoc, sr, "id", id);
    if (nonce[0] != '\0') yyjson_mut_obj_add_strcpy(sdoc, sr, "nonce", nonce);
    yyjson_mut_obj_add_bool(sdoc, sr, "ok", true);
    yyjson_mut_val *tarr = yyjson_mut_arr(sdoc);

    if (qlen > 0u) {
        uint64_t deadline_ms = monotonic_ms() + AGY_SEARCH_BUDGET_MS;

        pthread_mutex_lock(&ag->mu);
        bool empty_threads = (ag->thread_count == 0u);
        pthread_mutex_unlock(&ag->mu);
        if (empty_threads) {
            agy_refresh_list_sync(ag, false);
        }

        char home_copy[PATH_MAX];
        AgyThread *snap = NULL;
        size_t snap_n = 0u;
        pthread_mutex_lock(&ag->mu);
        (void)snprintf(home_copy, sizeof(home_copy), "%s", ag->home_dir);
        if (ag->thread_count > 0u && ag->threads) {
            snap = (AgyThread *)malloc(ag->thread_count * sizeof(AgyThread));
            if (snap) {
                memcpy(snap, ag->threads, ag->thread_count * sizeof(AgyThread));
                snap_n = ag->thread_count;
            }
        }
        pthread_mutex_unlock(&ag->mu);

        AgyThread *hits = NULL;
        size_t hit_count = 0u;
        size_t hit_cap = 0u;
        char *seen_ids[64];
        memset(seen_ids, 0, sizeof(seen_ids));
        size_t seen_count = 0u;

        /* Phase 1: in-memory metadata match (title, preview, cwd, id) */
        for (size_t i = 0u; i < snap_n && hit_count < AGY_SEARCH_MAX_RESULTS; i++) {
            const AgyThread *t = &snap[i];
            if (t->subagent || t->archived) continue;
            if (strcasestr(t->title, q) || strcasestr(t->preview, q) ||
                strcasestr(t->cwd, q) || strcasestr(t->id, q)) {
                if (hit_count == hit_cap) {
                    size_t ncap = hit_cap > 0u ? hit_cap * 2u : 32u;
                    AgyThread *g = (AgyThread *)realloc(hits, ncap * sizeof(AgyThread));
                    if (!g) break;
                    hits = g;
                    hit_cap = ncap;
                }
                hits[hit_count++] = *t;
                if (seen_count < 64u) seen_ids[seen_count++] = agy_strdup(t->id);
            }
        }

        /* Phase 2: read-only SQLite LIKE + FTS5 across desktop and CLI summary DBs */
        char **fts_ids = NULL;
        size_t fts_count = 0u, fts_cap = 0u;
        static const char *const kDbDirs[2] = { "antigravity", "antigravity-cli" };
        for (size_t di = 0u; di < 2u; di++) {
            char db_path[PATH_MAX];
            if (snprintf(db_path, sizeof(db_path), "%s/.gemini/%s/conversation_summaries.db",
                         home_copy, kDbDirs[di]) > 0) {
                agy_search_sqlite_db(
                    db_path, kDbDirs[di], q,
                    &hits, &hit_count, &hit_cap,
                    seen_ids, &seen_count, 64u,
                    &fts_ids, &fts_count, &fts_cap
                );
            }
        }

        /* Add any FTS5 body matches from top-level threads */
        for (size_t i = 0u; i < snap_n && hit_count < AGY_SEARCH_MAX_RESULTS; i++) {
            const AgyThread *t = &snap[i];
            if (t->subagent || t->archived) continue;
            if (!agy_str_set_has(fts_ids, fts_count, t->id)) continue;
            bool dup = false;
            for (size_t si = 0u; si < seen_count; si++) {
                if (seen_ids[si] && strcmp(seen_ids[si], t->id) == 0) { dup = true; break; }
            }
            if (dup) continue;
            if (hit_count == hit_cap) {
                size_t ncap = hit_cap > 0u ? hit_cap * 2u : 32u;
                AgyThread *g = (AgyThread *)realloc(hits, ncap * sizeof(AgyThread));
                if (!g) break;
                hits = g;
                hit_cap = ncap;
            }
            hits[hit_count++] = *t;
            if (seen_count < 64u) seen_ids[seen_count++] = agy_strdup(t->id);
        }
        agy_str_set_free(fts_ids, fts_count);

        /* Phase 3: bounded on-demand streaming body scan of transcript.jsonl (up to 200 files, 2 MiB/file) */
        char q_lower[256];
        for (size_t i = 0u; i < qlen && i + 1u < sizeof(q_lower); i++) {
            q_lower[i] = (char)tolower((unsigned char)q[i]);
        }
        q_lower[qlen < sizeof(q_lower) ? qlen : sizeof(q_lower) - 1u] = '\0';

        size_t scanned = 0u;
        for (size_t i = 0u; i < snap_n && hit_count < AGY_SEARCH_MAX_RESULTS &&
                            scanned < AGY_SEARCH_MAX_SCAN_FILES; i++) {
            if (monotonic_ms() >= deadline_ms ||
                atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
                break;
            }
            const AgyThread *t = &snap[i];
            if (t->subagent || t->archived) continue;
            bool dup = false;
            for (size_t si = 0u; si < seen_count; si++) {
                if (seen_ids[si] && strcmp(seen_ids[si], t->id) == 0) { dup = true; break; }
            }
            if (dup) continue;

            char tpath[PATH_MAX] = "";
            char r_app[64] = "";
            if (!agy_resolve_transcript_path(home_copy, t->id, t->app_data_dir,
                                             tpath, sizeof(tpath), r_app, sizeof(r_app))) {
                continue;
            }
            scanned++;
            char snippet[180] = "";
            if (agy_stream_scan_transcript(tpath, q_lower, strlen(q_lower), snippet, sizeof(snippet))) {
                if (hit_count == hit_cap) {
                    size_t ncap = hit_cap > 0u ? hit_cap * 2u : 32u;
                    AgyThread *g = (AgyThread *)realloc(hits, ncap * sizeof(AgyThread));
                    if (!g) break;
                    hits = g;
                    hit_cap = ncap;
                }
                AgyThread matched_t = *t;
                if (snippet[0] != '\0') {
                    (void)snprintf(matched_t.preview, sizeof(matched_t.preview), "%s", snippet);
                }
                hits[hit_count++] = matched_t;
                if (seen_count < 64u) seen_ids[seen_count++] = agy_strdup(t->id);
            }
        }

        for (size_t i = 0u; i < hit_count; i++) {
            if (!hits[i].has_swarm) {
                hits[i].has_swarm = agy_conv_has_swarm(home_copy, hits[i].id);
            }
            agy_append_thread_json(sdoc, tarr, &hits[i]);
        }
        for (size_t i = 0u; i < seen_count; i++) {
            free(seen_ids[i]);
        }
        free(hits);
        free(snap);
    }

    yyjson_mut_obj_add_val(sdoc, sr, "threads", tarr);
    agy_emit_doc(ag, client, sdoc);
    yyjson_mut_doc_free(sdoc);
}

/* --- On-demand Swarm state, roster, plan, and paginated message board (op: "swarm") --- */

static bool agy_read_file_tail_bounded(
    const char *path,
    size_t max_bytes,
    char **out_buf,
    size_t *out_len,
    bool *out_truncated
) {
    *out_buf = NULL;
    *out_len = 0u;
    if (out_truncated) *out_truncated = false;
    if (!path || path[0] == '\0' || max_bytes == 0u) {
        return false;
    }
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        return false;
    }
    uint64_t fsize = (uint64_t)st.st_size;
    off_t offset = 0;
    size_t to_read = (size_t)fsize;
    bool truncated = false;
    if (fsize > (uint64_t)max_bytes) {
        offset = (off_t)(fsize - (uint64_t)max_bytes);
        to_read = max_bytes;
        truncated = true;
    }
    char *buf = (char *)malloc(to_read + 1u);
    if (!buf) {
        close(fd);
        return false;
    }
    size_t got = 0u;
    while (got < to_read) {
        ssize_t rn = pread(fd, buf + got, to_read - got, offset + (off_t)got);
        if (rn < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return false;
        }
        if (rn == 0) {
            break;
        }
        got += (size_t)rn;
    }
    close(fd);
    buf[got] = '\0';
    *out_buf = buf;
    *out_len = got;
    if (out_truncated) *out_truncated = truncated;
    return true;
}

static void agy_swarm_unquote_arg(const char *raw, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) {
        return;
    }
    out[0] = '\0';
    if (!raw || raw[0] == '\0') {
        return;
    }
    while (*raw == ' ' || *raw == '\t' || *raw == '\r' || *raw == '\n') {
        raw++;
    }
    size_t len = strlen(raw);
    while (len > 0u && (raw[len - 1u] == ' ' || raw[len - 1u] == '\t' ||
                        raw[len - 1u] == '\r' || raw[len - 1u] == '\n')) {
        len--;
    }
    if (len == 0u) {
        return;
    }
    if (len >= 2u && raw[0] == '"' && raw[len - 1u] == '"') {
        yyjson_doc *qdoc = yyjson_read(raw, len, 0);
        if (qdoc) {
            yyjson_val *qr = yyjson_doc_get_root(qdoc);
            if (yyjson_is_str(qr)) {
                (void)snprintf(out, out_cap, "%s", yyjson_get_str(qr));
                yyjson_doc_free(qdoc);
                return;
            }
            yyjson_doc_free(qdoc);
        }
        raw++;
        len -= 2u;
    }
    size_t copy_n = (len < out_cap - 1u) ? len : (out_cap - 1u);
    memcpy(out, raw, copy_n);
    out[copy_n] = '\0';
}

static bool agy_swarm_describe_tool_call(yyjson_val *tc, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) {
        return false;
    }
    out[0] = '\0';
    if (!yyjson_is_obj(tc)) {
        return false;
    }
    const char *name = agy_jstr(tc, "name");
    if (name[0] == '\0') {
        return false;
    }
    if (strcmp(name, "swarm_wait") == 0) {
        (void)snprintf(out, out_cap, "Waiting for posts");
        return true;
    }
    if (strcmp(name, "read_board") == 0) {
        (void)snprintf(out, out_cap, "Reading the board");
        return true;
    }
    if (strcmp(name, "post_message") == 0) {
        (void)snprintf(out, out_cap, "Posting to the board");
        return true;
    }

    yyjson_val *args = yyjson_obj_get(tc, "args");
    if (yyjson_is_obj(args)) {
        char val[256];
        agy_swarm_unquote_arg(agy_jstr(args, "toolSummary"), val, sizeof(val));
        if (val[0] == '\0') {
            agy_swarm_unquote_arg(agy_jstr(args, "toolAction"), val, sizeof(val));
        }
        if (val[0] != '\0') {
            (void)snprintf(out, out_cap, "%s", val);
            return true;
        }
        const char *verb = NULL;
        if (strcmp(name, "read_file") == 0) verb = "Read";
        else if (strcmp(name, "write_file") == 0) verb = "Write";
        else if (strcmp(name, "edit_file") == 0) verb = "Edit";
        if (verb) {
            agy_swarm_unquote_arg(agy_jstr(args, "Path"), val, sizeof(val));
            if (val[0] == '\0') agy_swarm_unquote_arg(agy_jstr(args, "AbsolutePath"), val, sizeof(val));
            if (val[0] == '\0') agy_swarm_unquote_arg(agy_jstr(args, "TargetFile"), val, sizeof(val));
            if (val[0] != '\0') {
                (void)snprintf(out, out_cap, "%s %s", verb, agy_path_basename(val));
                return true;
            }
        }
        if (strcmp(name, "run_command") == 0) {
            agy_swarm_unquote_arg(agy_jstr(args, "CommandLine"), val, sizeof(val));
            if (val[0] != '\0') {
                (void)snprintf(out, out_cap, "Run %s", val);
                return true;
            }
        }
        if (strcmp(name, "code_search") == 0 || strcmp(name, "search_web") == 0 ||
            strcmp(name, "grep_search") == 0) {
            agy_swarm_unquote_arg(agy_jstr(args, "Query"), val, sizeof(val));
            if (val[0] == '\0') agy_swarm_unquote_arg(agy_jstr(args, "query"), val, sizeof(val));
            if (val[0] != '\0') {
                (void)snprintf(out, out_cap, "Search %s", val);
                return true;
            }
        }
        if (strcmp(name, "swarm") == 0) {
            char act[64];
            char tgt[64];
            agy_swarm_unquote_arg(agy_jstr(args, "action"), act, sizeof(act));
            agy_swarm_unquote_arg(agy_jstr(args, "name"), tgt, sizeof(tgt));
            if (act[0] != '\0') {
                if (tgt[0] != '\0') {
                    (void)snprintf(out, out_cap, "swarm %s %s", act, tgt);
                } else {
                    (void)snprintf(out, out_cap, "swarm %s", act);
                }
                return true;
            }
        }
        if (strcmp(name, "invoke_subagent") == 0) {
            agy_swarm_unquote_arg(agy_jstr(args, "Role"), val, sizeof(val));
            if (val[0] != '\0') {
                (void)snprintf(out, out_cap, "Subagent %s", val);
                return true;
            }
        }
        if (strcmp(name, "manage_task") == 0) {
            agy_swarm_unquote_arg(agy_jstr(args, "Action"), val, sizeof(val));
            if (val[0] != '\0') {
                (void)snprintf(out, out_cap, "Task %s", val);
                return true;
            }
        }
    }

    (void)snprintf(out, out_cap, "%s", name);
    return true;
}

static bool agy_swarm_extract_thinking_heading(const char *thinking, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) {
        return false;
    }
    out[0] = '\0';
    if (!thinking || thinking[0] == '\0') {
        return false;
    }
    char last_heading[128] = "";
    char first_line[128] = "";
    const char *p = thinking;
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        const char *ls = p;
        while (llen > 0u && (*ls == ' ' || *ls == '\t' || *ls == '\r')) {
            ls++;
            llen--;
        }
        while (llen > 0u && (ls[llen - 1u] == ' ' || ls[llen - 1u] == '\t' || ls[llen - 1u] == '\r')) {
            llen--;
        }
        if (llen >= 7u && ls[0] == '*' && ls[1] == '*' &&
            ls[llen - 2u] == '*' && ls[llen - 1u] == '*') {
            const char *inner = ls + 2;
            size_t ilen = llen - 4u;
            if (ilen >= 3u && ilen <= 96u && memchr(inner, '*', ilen) == NULL) {
                size_t cn = (ilen < sizeof(last_heading) - 1u) ? ilen : (sizeof(last_heading) - 1u);
                memcpy(last_heading, inner, cn);
                last_heading[cn] = '\0';
            }
        } else if (first_line[0] == '\0' && llen > 0u) {
            size_t cn = (llen < sizeof(first_line) - 1u) ? llen : (sizeof(first_line) - 1u);
            memcpy(first_line, ls, cn);
            first_line[cn] = '\0';
        }
        p = nl ? (nl + 1) : (p + strlen(p));
    }
    const char *chosen = last_heading[0] != '\0' ? last_heading : first_line;
    if (chosen[0] == '\0') {
        return false;
    }
    (void)snprintf(out, out_cap, "%s", chosen);
    return true;
}

static bool agy_swarm_is_ui_only_system_step(yyjson_val *step) {
    if (!yyjson_is_obj(step)) {
        return false;
    }
    if (strcmp(agy_jstr(step, "type"), "SYSTEM_MESSAGE") != 0 ||
        strcmp(agy_jstr(step, "source"), "SYSTEM_SDK") != 0 ||
        strcmp(agy_jstr(step, "status"), "DONE") != 0) {
        return false;
    }
    if (agy_jstr(step, "error")[0] != '\0' || agy_jstr(step, "content")[0] != '\0') {
        return false;
    }
    yyjson_val *media = yyjson_obj_get(step, "media");
    if (yyjson_is_arr(media) && yyjson_arr_size(media) > 0u) {
        return false;
    }
    return true;
}

static void agy_swarm_inspect_transcript_tail(
    const char *home_dir,
    const char *conv_id,
    char *out_state,
    size_t state_cap,
    char *out_cur_activity,
    size_t cur_act_cap,
    char *out_fb_activity,
    size_t fb_act_cap,
    char *out_err_msg,
    size_t err_cap
) {
    if (out_state && state_cap > 0u) (void)snprintf(out_state, state_cap, "waiting");
    if (out_cur_activity && cur_act_cap > 0u) out_cur_activity[0] = '\0';
    if (out_fb_activity && fb_act_cap > 0u) out_fb_activity[0] = '\0';
    if (out_err_msg && err_cap > 0u) out_err_msg[0] = '\0';

    if (!home_dir || home_dir[0] == '\0' || !agy_valid_conv_id(conv_id)) {
        return;
    }
    char tpath[PATH_MAX];
    int pn = snprintf(tpath, sizeof(tpath),
                      "%s/.gemini/antigravity/brain/%s/.system_generated/logs/transcript.jsonl",
                      home_dir, conv_id);
    if (pn <= 0 || (size_t)pn >= sizeof(tpath)) {
        return;
    }

    char *tail_buf = NULL;
    size_t tail_len = 0u;
    bool truncated = false;
    if (!agy_read_file_tail_bounded(tpath, AGY_SWARM_TRANSCRIPT_TAIL,
                                    &tail_buf, &tail_len, &truncated) ||
        !tail_buf || tail_len == 0u) {
        free(tail_buf);
        return;
    }

    const char *p = tail_buf;
    const char *end = tail_buf + tail_len;
    if (truncated) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        if (!nl) {
            free(tail_buf);
            return;
        }
        p = nl + 1;
    }

    yyjson_doc **docs = NULL;
    size_t doc_count = 0u;
    size_t doc_cap = 0u;

    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        const char *ls = p;
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        p = nl ? (nl + 1) : end;

        while (llen > 0u && (*ls == ' ' || *ls == '\t' || *ls == '\r' || *ls == '\n')) {
            ls++;
            llen--;
        }
        while (llen > 0u && (ls[llen - 1u] == ' ' || ls[llen - 1u] == '\t' ||
                             ls[llen - 1u] == '\r' || ls[llen - 1u] == '\n')) {
            llen--;
        }
        if (llen < 2u || ls[0] != '{') {
            continue;
        }
        yyjson_doc *ldoc = yyjson_read(ls, llen, 0);
        if (!ldoc) {
            continue;
        }
        yyjson_val *lr = yyjson_doc_get_root(ldoc);
        if (!yyjson_is_obj(lr) || agy_swarm_is_ui_only_system_step(lr)) {
            yyjson_doc_free(ldoc);
            continue;
        }
        if (doc_count == doc_cap) {
            size_t ncap = doc_cap > 0u ? (doc_cap * 2u) : 32u;
            yyjson_doc **grown = (yyjson_doc **)realloc(docs, ncap * sizeof(yyjson_doc *));
            if (!grown) {
                yyjson_doc_free(ldoc);
                break;
            }
            docs = grown;
            doc_cap = ncap;
        }
        docs[doc_count++] = ldoc;
    }

    if (doc_count > 0u) {
        yyjson_val *last = yyjson_doc_get_root(docs[doc_count - 1u]);
        const char *last_type = agy_jstr(last, "type");
        const char *last_status = agy_jstr(last, "status");
        const char *last_err = agy_jstr(last, "error");
        bool last_is_error = (strcmp(last_type, "ERROR_MESSAGE") == 0 ||
                              strcmp(last_status, "ERROR") == 0 ||
                              strcmp(last_status, "FAILED") == 0);

        if (last_is_error && out_err_msg && err_cap > 0u) {
            const char *emsg = last_err[0] != '\0' ? last_err : agy_jstr(last, "content");
            if (emsg[0] != '\0') {
                (void)snprintf(out_err_msg, err_cap, "%s", emsg);
            }
        }

        /* Determine turn end and pending tool calls following swarm_board rules */
        size_t gen_start = doc_count;
        while (gen_start > 0u) {
            yyjson_val *sv = yyjson_doc_get_root(docs[gen_start - 1u]);
            if (strcmp(agy_jstr(sv, "type"), "GENERIC") != 0) {
                break;
            }
            gen_start--;
        }
        size_t gen_count = doc_count - gen_start;
        bool turn_ended = false;
        bool pending_non_wait = false;

        if (gen_start > 0u) {
            yyjson_val *prev = yyjson_doc_get_root(docs[gen_start - 1u]);
            if (strcmp(agy_jstr(prev, "type"), "PLANNER_RESPONSE") == 0) {
                yyjson_val *calls = yyjson_obj_get(prev, "tool_calls");
                size_t call_count = yyjson_is_arr(calls) ? yyjson_arr_size(calls) : 0u;
                if (call_count == 0u) {
                    const char *pst = agy_jstr(prev, "status");
                    if (gen_count == 0u && strcmp(pst, "RUNNING") != 0 && strcmp(pst, "PENDING") != 0) {
                        turn_ended = true;
                    }
                } else {
                    int wait_idx = -1;
                    size_t ci = 0u, cmax = 0u;
                    yyjson_val *cv = NULL;
                    yyjson_arr_foreach(calls, ci, cmax, cv) {
                        if (strcmp(agy_jstr(cv, "name"), "swarm_wait") == 0) {
                            wait_idx = (int)ci;
                            break;
                        }
                    }
                    if (wait_idx >= 0) {
                        if (gen_count >= call_count && (size_t)wait_idx < gen_count) {
                            yyjson_val *wres = yyjson_doc_get_root(docs[gen_start + (size_t)wait_idx]);
                            if (strcmp(agy_jstr(wres, "status"), "DONE") == 0) {
                                turn_ended = true;
                            }
                        } else if (gen_count < call_count) {
                            pending_non_wait = true;
                        }
                    } else {
                        pending_non_wait = true;
                    }
                }
            }
        }

        const char *inferred = "waiting";
        if (last_is_error) {
            inferred = "error";
        } else if (turn_ended) {
            inferred = "waiting";
        } else if (strcmp(last_status, "RUNNING") == 0 ||
                   strcmp(last_status, "PENDING") == 0 ||
                   pending_non_wait) {
            inferred = "working";
        }
        if (out_state && state_cap > 0u) {
            (void)snprintf(out_state, state_cap, "%s", inferred);
        }

        /* Walk backward for current-turn activity and idle fallback activity */
        bool crossed_turn = false;
        for (size_t idx = doc_count; idx > 0u; idx--) {
            yyjson_val *sv = yyjson_doc_get_root(docs[idx - 1u]);
            const char *stype = agy_jstr(sv, "type");
            if (strcmp(stype, "USER_INPUT") == 0) {
                crossed_turn = true;
                continue;
            }
            if (strcmp(stype, "PLANNER_RESPONSE") != 0) {
                continue;
            }

            bool step_has_wait = false;
            char step_tool[192] = "";
            yyjson_val *calls = yyjson_obj_get(sv, "tool_calls");
            if (yyjson_is_arr(calls)) {
                size_t ci = 0u, cmax = 0u;
                yyjson_val *cv = NULL;
                yyjson_arr_foreach(calls, ci, cmax, cv) {
                    const char *cname = agy_jstr(cv, "name");
                    if (strcmp(cname, "swarm_wait") == 0) {
                        step_has_wait = true;
                        continue;
                    }
                    char desc[192];
                    if (agy_swarm_describe_tool_call(cv, desc, sizeof(desc)) && desc[0] != '\0') {
                        (void)snprintf(step_tool, sizeof(step_tool), "%s", desc);
                    }
                }
            }

            char step_think[192] = "";
            if (step_tool[0] == '\0') {
                (void)agy_swarm_extract_thinking_heading(agy_jstr(sv, "thinking"),
                                                         step_think, sizeof(step_think));
            }
            const char *best_label = step_tool[0] != '\0' ? step_tool : step_think;

            if (!crossed_turn && !step_has_wait && out_cur_activity && out_cur_activity[0] == '\0' &&
                best_label[0] != '\0') {
                (void)snprintf(out_cur_activity, cur_act_cap, "%s", best_label);
            }
            if (out_fb_activity && out_fb_activity[0] == '\0') {
                if (best_label[0] != '\0') {
                    (void)snprintf(out_fb_activity, fb_act_cap, "%s", best_label);
                } else {
                    const char *reply = agy_jstr(sv, "content");
                    if (reply[0] != '\0') {
                        (void)snprintf(out_fb_activity, fb_act_cap, "%s", reply);
                    }
                }
            }

            if (step_has_wait) {
                crossed_turn = true;
            }
            if ((!out_cur_activity || out_cur_activity[0] != '\0' || crossed_turn) &&
                (!out_fb_activity || out_fb_activity[0] != '\0')) {
                break;
            }
        }
    }

    for (size_t di = 0u; di < doc_count; di++) {
        yyjson_doc_free(docs[di]);
    }
    free(docs);
    free(tail_buf);
}

static bool agy_swarm_is_role_worker(const char *name, const char *role) {
    if ((role && strcmp(role, "coordinator") == 0) ||
        (name && strcmp(name, "coordinator") == 0)) {
        return false;
    }
    if (role && role[0] != '\0' && strcmp(role, "worker") != 0) {
        return true;
    }
    if (name) {
        if (strncmp(name, "monitor", 7u) == 0 &&
            (name[7] == '\0' || (name[7] == '-' && isdigit((unsigned char)name[8])))) {
            return true;
        }
        if (strncmp(name, "narrator", 8u) == 0 &&
            (name[8] == '\0' || (name[8] == '-' && isdigit((unsigned char)name[9])))) {
            return true;
        }
    }
    return false;
}

typedef struct AgySwarmMember {
    char name[64];
    char conversation_id[128];
    char role[32];
    char model[128];
    char state[24];
    char activity[128];
    char workspace_mode[32];
    char wake_mode[32];
    int64_t wait_since;
    int64_t last_read_seq;
    int64_t unread;
    bool killed;
    bool is_role_worker;
} AgySwarmMember;

static int agy_swarm_member_tier(const AgySwarmMember *m) {
    if (strcmp(m->role, "coordinator") == 0 || strcmp(m->name, "coordinator") == 0) {
        return 0;
    }
    if (m->killed || strcmp(m->state, "killed") == 0) {
        return 5;
    }
    if (m->is_role_worker) {
        return 4;
    }
    if (strcmp(m->state, "working") == 0 || strcmp(m->state, "needs_input") == 0) {
        return 1;
    }
    if (strcmp(m->state, "error") == 0) {
        return 2;
    }
    return 3;
}

static int agy_swarm_member_cmp(const void *pa, const void *pb) {
    const AgySwarmMember *a = (const AgySwarmMember *)pa;
    const AgySwarmMember *b = (const AgySwarmMember *)pb;
    int ta = agy_swarm_member_tier(a);
    int tb = agy_swarm_member_tier(b);
    if (ta != tb) {
        return (ta < tb) ? -1 : 1;
    }
    int ci = strcasecmp(a->name, b->name);
    if (ci != 0) {
        return ci;
    }
    return strcmp(a->name, b->name);
}

typedef struct AgySwarmBoardLine {
    int64_t seq;
    size_t offset;
    size_t len;
    size_t order;
} AgySwarmBoardLine;

static int agy_swarm_board_line_cmp(const void *pa, const void *pb) {
    const AgySwarmBoardLine *a = (const AgySwarmBoardLine *)pa;
    const AgySwarmBoardLine *b = (const AgySwarmBoardLine *)pb;
    if (a->seq != b->seq) {
        return (a->seq < b->seq) ? -1 : 1;
    }
    if (a->order != b->order) {
        return (a->order < b->order) ? -1 : 1;
    }
    return 0;
}

static void agy_swarm_extract_mentions(
    const char *text,
    const AgySwarmMember *members,
    size_t member_count,
    yyjson_mut_doc *doc,
    yyjson_mut_val *out_arr
) {
    if (!text || text[0] == '\0' || !doc || !out_arr) {
        return;
    }
    char seen[32][64];
    size_t seen_n = 0u;
    size_t tlen = strlen(text);

    for (size_t i = 0u; i < tlen; i++) {
        if (text[i] != '@') {
            continue;
        }
        if (i > 0u) {
            unsigned char prev = (unsigned char)text[i - 1u];
            if (isalnum(prev) || prev == '_' || prev == '-' || prev == '.' || prev == '@') {
                continue;
            }
        }
        if (i + 1u >= tlen) {
            break;
        }
        unsigned char c0 = (unsigned char)text[i + 1u];
        if (!isalnum(c0)) {
            continue;
        }
        size_t j = i + 1u;
        while (j < tlen) {
            unsigned char cj = (unsigned char)text[j];
            if (isalnum(cj) || cj == '_' || cj == '-') {
                j++;
            } else {
                break;
            }
        }
        size_t mlen = j - (i + 1u);
        if (mlen == 0u || mlen >= 64u) {
            i = j - 1u;
            continue;
        }
        char tok[64];
        for (size_t k = 0u; k < mlen; k++) {
            tok[k] = (char)tolower((unsigned char)text[i + 1u + k]);
        }
        tok[mlen] = '\0';

        /* Skip npm-style package scopes (e.g. @scope/pkg) unless token is @all or a roster member */
        if (j < tlen && text[j] == '/') {
            bool known = (strcmp(tok, "all") == 0);
            for (size_t mi = 0u; !known && mi < member_count; mi++) {
                if (strcasecmp(members[mi].name, tok) == 0) {
                    known = true;
                }
            }
            if (!known) {
                i = j - 1u;
                continue;
            }
        }

        bool dup = false;
        for (size_t si = 0u; si < seen_n; si++) {
            if (strcmp(seen[si], tok) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup && seen_n < 32u) {
            (void)snprintf(seen[seen_n++], 64u, "%s", tok);
            yyjson_mut_arr_add_strcpy(doc, out_arr, tok);
        }
        i = j - 1u;
    }
}

static void agy_swarm_extract_screenshots(
    const char *text,
    const char *brain_root_real,
    size_t brain_root_len,
    yyjson_mut_doc *doc,
    yyjson_mut_val *out_arr
) {
    if (!text || text[0] == '\0' || !brain_root_real || brain_root_len == 0u || !doc || !out_arr) {
        return;
    }
    char *seen[24];
    memset(seen, 0, sizeof(seen));
    size_t seen_n = 0u;

    const char *p = text;
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        const char *ls = p;
        p = nl ? (nl + 1) : (p + llen);

        while (llen > 0u && (*ls == ' ' || *ls == '\t' || *ls == '\r')) {
            ls++;
            llen--;
        }
        if (llen >= 2u && (ls[0] == '-' || ls[0] == '*' || ls[0] == '>') &&
            (ls[1] == ' ' || ls[1] == '\t')) {
            ls += 2;
            llen -= 2u;
            while (llen > 0u && (*ls == ' ' || *ls == '\t')) {
                ls++;
                llen--;
            }
        }
        if (llen < 11u || strncasecmp(ls, "Screenshot:", 11u) != 0) {
            continue;
        }
        ls += 11;
        llen -= 11u;
        while (llen > 0u && (*ls == ' ' || *ls == '\t')) {
            ls++;
            llen--;
        }
        while (llen > 0u && (ls[llen - 1u] == ' ' || ls[llen - 1u] == '\t' || ls[llen - 1u] == '\r')) {
            llen--;
        }
        if (llen == 0u) {
            continue;
        }

        const char *pipe_ch = (const char *)memchr(ls, '|', llen);
        const char *path_ptr = ls;
        size_t path_len = pipe_ch ? (size_t)(pipe_ch - ls) : llen;
        while (path_len > 0u && (path_ptr[path_len - 1u] == ' ' || path_ptr[path_len - 1u] == '\t')) {
            path_len--;
        }
        if (path_len >= 2u && path_ptr[0] == '`' && path_ptr[path_len - 1u] == '`') {
            path_ptr++;
            path_len -= 2u;
        }
        if (path_len == 0u || path_len >= PATH_MAX || path_ptr[0] != '/') {
            continue;
        }

        char raw_path[PATH_MAX];
        memcpy(raw_path, path_ptr, path_len);
        raw_path[path_len] = '\0';

        char resolved[PATH_MAX];
        if (!realpath(raw_path, resolved)) {
            continue;
        }
        if (strncmp(resolved, brain_root_real, brain_root_len) != 0 ||
            resolved[brain_root_len] != '/') {
            continue;
        }
        struct stat st;
        if (stat(resolved, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
            continue;
        }

        bool dup = false;
        for (size_t si = 0u; si < seen_n; si++) {
            if (seen[si] && strcmp(seen[si], resolved) == 0) {
                dup = true;
                break;
            }
        }
        if (dup || seen_n >= 24u) {
            continue;
        }
        char *seen_copy = agy_strdup(resolved);
        if (!seen_copy) {
            continue;
        }
        seen[seen_n++] = seen_copy;

        char cap_raw[512] = "";
        if (pipe_ch) {
            const char *cs = pipe_ch + 1;
            size_t clen = (size_t)((ls + llen) - cs);
            while (clen > 0u && (*cs == ' ' || *cs == '\t')) {
                cs++;
                clen--;
            }
            while (clen > 0u && (cs[clen - 1u] == ' ' || cs[clen - 1u] == '\t' || cs[clen - 1u] == '\r')) {
                clen--;
            }
            if (clen >= sizeof(cap_raw)) {
                clen = sizeof(cap_raw) - 1u;
            }
            if (clen > 0u) {
                memcpy(cap_raw, cs, clen);
                cap_raw[clen] = '\0';
            }
        }
        char *clean_cap = agy_clip_plain(cap_raw, 200u);
        yyjson_mut_val *so = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, so, "path", resolved);
        yyjson_mut_obj_add_strcpy(doc, so, "caption", clean_cap ? clean_cap : "");
        yyjson_mut_arr_add_val(out_arr, so);
        free(clean_cap);
    }

    for (size_t si = 0u; si < seen_n; si++) {
        free(seen[si]);
    }
}

static void agy_handle_swarm_op(
    AntigravityManager *ag,
    Client *client,
    yyjson_val *root,
    const char *id,
    const char *nonce
) {
    int64_t limit_val = agy_jint(root, "limit", AGY_SWARM_DEFAULT_LIMIT);
    if (limit_val < 1) limit_val = 1;
    if (limit_val > AGY_SWARM_MAX_LIMIT) limit_val = AGY_SWARM_MAX_LIMIT;
    size_t limit = (size_t)limit_val;

    int64_t before_seq = agy_jint(root, "beforeSeq", 0);
    if (before_seq < 0) before_seq = 0;

    char home_copy[PATH_MAX] = "";
    bool empty_threads = false;
    pthread_mutex_lock(&ag->mu);
    (void)snprintf(home_copy, sizeof(home_copy), "%s", ag->home_dir);
    empty_threads = (ag->thread_count == 0u);
    pthread_mutex_unlock(&ag->mu);

    if (empty_threads) {
        agy_refresh_list_sync(ag, false);
    }

    char coord_id[128] = "";
    bool has_swarm = agy_resolve_swarm_coord(ag, home_copy, id, true, coord_id, sizeof(coord_id));
    if (!has_swarm || coord_id[0] == '\0') {
        yyjson_mut_doc *ndoc = yyjson_mut_doc_new(NULL);
        if (ndoc) {
            yyjson_mut_val *nr = yyjson_mut_obj(ndoc);
            yyjson_mut_doc_set_root(ndoc, nr);
            yyjson_mut_obj_add_str(ndoc, nr, "t", "ack");
            yyjson_mut_obj_add_str(ndoc, nr, "op", "swarm");
            yyjson_mut_obj_add_str(ndoc, nr, "provider", "antigravity");
            yyjson_mut_obj_add_strcpy(ndoc, nr, "id", id ? id : "");
            yyjson_mut_obj_add_strcpy(ndoc, nr, "nonce", nonce ? nonce : "");
            yyjson_mut_obj_add_bool(ndoc, nr, "ok", true);
            yyjson_mut_obj_add_bool(ndoc, nr, "hasSwarm", false);
            agy_emit_doc(ag, client, ndoc);
            yyjson_mut_doc_free(ndoc);
        }
        return;
    }

    char swarm_dir[PATH_MAX];
    int sdn = snprintf(swarm_dir, sizeof(swarm_dir),
                       "%s/.gemini/antigravity/brain/%s/.system_generated/swarm",
                       home_copy, coord_id);
    if (sdn <= 0 || (size_t)sdn >= sizeof(swarm_dir)) {
        agy_send_ack(ag, client, "swarm", id, nonce, false, "Swarm path too long", NULL, NULL);
        return;
    }

    /* 1. Read swarm.json (4 KiB cap) */
    char swarm_id[128];
    (void)snprintf(swarm_id, sizeof(swarm_id), "%s", coord_id);
    char created_at[64] = "";
    char path_buf[PATH_MAX];
    uint8_t *meta_raw = NULL;
    size_t meta_len = 0u;
    if (snprintf(path_buf, sizeof(path_buf), "%s/swarm.json", swarm_dir) > 0 &&
        read_file_bounded(path_buf, AGY_SWARM_META_MAX_BYTES, &meta_raw, &meta_len) &&
        meta_raw && meta_len > 0u) {
        yyjson_doc *mdoc = yyjson_read((const char *)meta_raw, meta_len, 0);
        if (mdoc) {
            yyjson_val *mr = yyjson_doc_get_root(mdoc);
            const char *sid = agy_jstr(mr, "swarm_id");
            if (sid[0] != '\0') {
                (void)snprintf(swarm_id, sizeof(swarm_id), "%s", sid);
            }
            const char *cat = agy_jstr(mr, "created_at");
            if (cat[0] != '\0') {
                (void)snprintf(created_at, sizeof(created_at), "%s", cat);
            }
            yyjson_doc_free(mdoc);
        }
    }
    free(meta_raw);

    /* 2. Read plan.json (256 KiB cap, optional) */
    uint8_t *plan_raw = NULL;
    size_t plan_len = 0u;
    yyjson_doc *plan_doc = NULL;
    yyjson_val *plan_root = NULL;
    if (snprintf(path_buf, sizeof(path_buf), "%s/plan.json", swarm_dir) > 0 &&
        read_file_bounded(path_buf, AGY_SWARM_PLAN_MAX_BYTES, &plan_raw, &plan_len) &&
        plan_raw && plan_len > 0u) {
        plan_doc = yyjson_read((const char *)plan_raw, plan_len, 0);
        if (plan_doc) {
            yyjson_val *pr = yyjson_doc_get_root(plan_doc);
            if (yyjson_is_obj(pr)) {
                plan_root = pr;
            } else {
                yyjson_doc_free(plan_doc);
                plan_doc = NULL;
            }
        }
    }
    free(plan_raw);
    yyjson_val *plan_tasks = plan_root ? yyjson_obj_get(plan_root, "tasks") : NULL;
    if (!yyjson_is_obj(plan_tasks)) {
        plan_tasks = NULL;
    }
    yyjson_val *plan_goal = plan_root ? yyjson_obj_get(plan_root, "goal") : NULL;
    const char *plan_goal_title = yyjson_is_obj(plan_goal) ? agy_jstr(plan_goal, "title") : "";

    /* 3. Read board.jsonl (up to 8 MiB tail read) and index lines + headSeq */
    char *board_buf = NULL;
    size_t board_len = 0u;
    bool board_trunc = false;
    AgySwarmBoardLine *board_lines = NULL;
    size_t board_line_count = 0u;
    size_t board_line_cap = 0u;
    int64_t head_seq = 0;

    if (snprintf(path_buf, sizeof(path_buf), "%s/board.jsonl", swarm_dir) > 0 &&
        agy_read_file_tail_bounded(path_buf, AGY_SWARM_BOARD_MAX_BYTES,
                                   &board_buf, &board_len, &board_trunc) &&
        board_buf && board_len > 0u) {
        const char *bp = board_buf;
        const char *bend = board_buf + board_len;
        if (board_trunc) {
            const char *nl = (const char *)memchr(bp, '\n', (size_t)(bend - bp));
            bp = nl ? (nl + 1) : bend;
        }
        while (bp < bend) {
            const char *nl = (const char *)memchr(bp, '\n', (size_t)(bend - bp));
            const char *ls = bp;
            size_t llen = nl ? (size_t)(nl - bp) : (size_t)(bend - bp);
            bp = nl ? (nl + 1) : bend;

            while (llen > 0u && (*ls == ' ' || *ls == '\t' || *ls == '\r' || *ls == '\n')) {
                ls++;
                llen--;
            }
            while (llen > 0u && (ls[llen - 1u] == ' ' || ls[llen - 1u] == '\t' ||
                                 ls[llen - 1u] == '\r' || ls[llen - 1u] == '\n')) {
                llen--;
            }
            if (llen < 2u || ls[0] != '{') {
                continue;
            }
            yyjson_doc *bdoc = yyjson_read(ls, llen, 0);
            if (!bdoc) {
                continue;
            }
            yyjson_val *br = yyjson_doc_get_root(bdoc);
            int64_t seq = yyjson_is_obj(br) ? agy_jint(br, "seq", 0) : 0;
            yyjson_doc_free(bdoc);
            if (seq <= 0) {
                continue;
            }
            if (seq > head_seq) {
                head_seq = seq;
            }
            if (board_line_count == board_line_cap) {
                size_t ncap = board_line_cap > 0u ? (board_line_cap * 2u) : 64u;
                AgySwarmBoardLine *grown = (AgySwarmBoardLine *)realloc(
                    board_lines, ncap * sizeof(AgySwarmBoardLine)
                );
                if (!grown) {
                    break;
                }
                board_lines = grown;
                board_line_cap = ncap;
            }
            board_lines[board_line_count].seq = seq;
            board_lines[board_line_count].offset = (size_t)(ls - board_buf);
            board_lines[board_line_count].len = llen;
            board_lines[board_line_count].order = board_line_count;
            board_line_count++;
        }
        if (board_line_count > 1u) {
            qsort(board_lines, board_line_count, sizeof(AgySwarmBoardLine), agy_swarm_board_line_cmp);
        }
    }

    size_t page_end = board_line_count;
    if (before_seq > 0) {
        page_end = 0u;
        while (page_end < board_line_count && board_lines[page_end].seq < before_seq) {
            page_end++;
        }
    }
    size_t page_start = (page_end > limit) ? (page_end - limit) : 0u;
    bool has_earlier = (page_start > 0u);

    /* 4. Read members.json (512 KiB cap) */
    char swarm_title[256] = "";
    AgySwarmMember *members = NULL;
    size_t member_count = 0u;
    size_t member_cap = 0u;

    uint8_t *members_raw = NULL;
    size_t members_len = 0u;
    if (snprintf(path_buf, sizeof(path_buf), "%s/members.json", swarm_dir) > 0 &&
        read_file_bounded(path_buf, AGY_SWARM_MEMBERS_MAX_BYTES, &members_raw, &members_len) &&
        members_raw && members_len > 0u) {
        yyjson_doc *rdoc = yyjson_read((const char *)members_raw, members_len, 0);
        if (rdoc) {
            yyjson_val *rr = yyjson_doc_get_root(rdoc);
            const char *rt = agy_jstr(rr, "title");
            if (rt[0] != '\0') {
                char *cl = agy_clip_plain(rt, sizeof(swarm_title) - 4u);
                if (cl) {
                    (void)snprintf(swarm_title, sizeof(swarm_title), "%s", cl);
                    free(cl);
                }
            }
            yyjson_val *mmap = yyjson_obj_get(rr, "members");
            if (yyjson_is_obj(mmap)) {
                size_t mi = 0u, mmax = 0u;
                yyjson_val *mk = NULL, *mv = NULL;
                yyjson_obj_foreach(mmap, mi, mmax, mk, mv) {
                    const char *mname = yyjson_get_str(mk);
                    if (!mname || mname[0] == '\0' || !yyjson_is_obj(mv)) {
                        continue;
                    }
                    if (member_count == member_cap) {
                        size_t ncap = member_cap > 0u ? (member_cap * 2u) : 16u;
                        AgySwarmMember *grown = (AgySwarmMember *)realloc(
                            members, ncap * sizeof(AgySwarmMember)
                        );
                        if (!grown) {
                            break;
                        }
                        members = grown;
                        member_cap = ncap;
                    }
                    AgySwarmMember *m = &members[member_count++];
                    memset(m, 0, sizeof(*m));
                    (void)snprintf(m->name, sizeof(m->name), "%s", mname);
                    (void)snprintf(m->conversation_id, sizeof(m->conversation_id), "%s",
                                   agy_jstr(mv, "conversation_id"));
                    const char *mrole = agy_jstr(mv, "role");
                    if (mrole[0] == '\0') {
                        mrole = (strcmp(mname, "coordinator") == 0) ? "coordinator" : "worker";
                    }
                    (void)snprintf(m->role, sizeof(m->role), "%s", mrole);
                    const char *mmodel = agy_jstr(mv, "applied_model");
                    if (mmodel[0] == '\0') mmodel = agy_jstr(mv, "model");
                    if (mmodel[0] == '\0') mmodel = agy_jstr(mv, "desired_model");
                    (void)snprintf(m->model, sizeof(m->model), "%s", mmodel);
                    (void)snprintf(m->workspace_mode, sizeof(m->workspace_mode), "%s",
                                   agy_jstr(mv, "workspace_mode"));
                    (void)snprintf(m->wake_mode, sizeof(m->wake_mode), "%s",
                                   agy_jstr(mv, "wake_mode"));
                    m->wait_since = agy_jint(mv, "wait_since", 0);
                    m->last_read_seq = agy_jint(mv, "last_read_seq", 0);
                    if (m->last_read_seq < 0) m->last_read_seq = 0;
                    m->unread = (head_seq > m->last_read_seq) ? (head_seq - m->last_read_seq) : 0;
                    m->killed = agy_jbool(mv, "killed", false);
                    m->is_role_worker = agy_swarm_is_role_worker(m->name, m->role);
                }
            }
            yyjson_doc_free(rdoc);
        }
    }
    free(members_raw);

    if (swarm_title[0] == '\0' && plan_goal_title[0] != '\0') {
        char *cl = agy_clip_plain(plan_goal_title, sizeof(swarm_title) - 4u);
        if (cl) {
            (void)snprintf(swarm_title, sizeof(swarm_title), "%s", cl);
            free(cl);
        }
    }

    /* 5. Resolve live Hub status (watches / live_subagents / threads) + 16 KiB transcript tail */
    for (size_t i = 0u; i < member_count; i++) {
        AgySwarmMember *m = &members[i];
        bool live_running = false;
        bool live_waiting = false;
        bool live_error = false;
        char live_attn[256] = "";
        char live_err[256] = "";
        char live_prev[256] = "";

        if (m->conversation_id[0] != '\0') {
            pthread_mutex_lock(&ag->mu);
            for (size_t wi = 0u; wi < ag->watch_count; wi++) {
                AgyWatch *w = ag->watches[wi];
                if (strcmp(w->id, m->conversation_id) == 0) {
                    pthread_mutex_lock(&w->mu);
                    if (w->have_snapshot) {
                        if (w->running) live_running = true;
                        if (w->attention) live_waiting = true;
                        if (w->attn_msg[0] != '\0') {
                            (void)snprintf(live_attn, sizeof(live_attn), "%s", w->attn_msg);
                        }
                        if (w->last_err_msg[0] != '\0') {
                            live_error = true;
                            (void)snprintf(live_err, sizeof(live_err), "%s", w->last_err_msg);
                        }
                        if (w->last_assistant_msg[0] != '\0') {
                            (void)snprintf(live_prev, sizeof(live_prev), "%s", w->last_assistant_msg);
                        }
                    }
                    pthread_mutex_unlock(&w->mu);
                    break;
                }
            }
            for (size_t li = 0u; li < ag->live_subagent_count; li++) {
                const AgyLiveSubagent *ls = &ag->live_subagents[li];
                if (strcmp(ls->id, m->conversation_id) == 0) {
                    if (ls->running) live_running = true;
                    if (ls->attention) live_waiting = true;
                    if (ls->has_error) live_error = true;
                    if (live_prev[0] == '\0' && ls->preview[0] != '\0') {
                        (void)snprintf(live_prev, sizeof(live_prev), "%s", ls->preview);
                    }
                    break;
                }
            }
            for (size_t ti = 0u; ti < ag->thread_count; ti++) {
                const AgyThread *t = &ag->threads[ti];
                if (strcmp(t->id, m->conversation_id) == 0) {
                    if (t->running) live_running = true;
                    if (t->attention) live_waiting = true;
                    if (live_prev[0] == '\0' && t->preview[0] != '\0') {
                        (void)snprintf(live_prev, sizeof(live_prev), "%s", t->preview);
                    }
                    if (swarm_title[0] == '\0' && strcmp(t->id, coord_id) == 0 && t->title[0] != '\0') {
                        (void)snprintf(swarm_title, sizeof(swarm_title), "%s", t->title);
                    }
                    break;
                }
            }
            pthread_mutex_unlock(&ag->mu);
        }

        char tr_state[24] = "waiting";
        char tr_cur_act[192] = "";
        char tr_fb_act[192] = "";
        char tr_err[256] = "";
        if (!m->killed && m->conversation_id[0] != '\0') {
            agy_swarm_inspect_transcript_tail(
                home_copy, m->conversation_id,
                tr_state, sizeof(tr_state),
                tr_cur_act, sizeof(tr_cur_act),
                tr_fb_act, sizeof(tr_fb_act),
                tr_err, sizeof(tr_err)
            );
        }

        if (m->killed) {
            (void)snprintf(m->state, sizeof(m->state), "killed");
        } else if (live_running) {
            (void)snprintf(m->state, sizeof(m->state), "working");
        } else if (live_waiting) {
            (void)snprintf(m->state, sizeof(m->state), "needs_input");
        } else if (strcmp(tr_state, "working") == 0 || strcmp(tr_state, "error") == 0) {
            (void)snprintf(m->state, sizeof(m->state), "%s", tr_state);
        } else if (live_error) {
            (void)snprintf(m->state, sizeof(m->state), "error");
        } else {
            (void)snprintf(m->state, sizeof(m->state), "waiting");
        }

        const char *plan_task = plan_tasks ? agy_jstr(plan_tasks, m->name) : "";
        const char *raw_act = "";
        if (strcmp(m->state, "killed") == 0) {
            raw_act = plan_task;
        } else if (strcmp(m->state, "needs_input") == 0) {
            raw_act = live_attn[0] != '\0' ? live_attn : "Waiting for input";
        } else if (strcmp(m->state, "error") == 0) {
            raw_act = tr_err[0] != '\0' ? tr_err : (live_err[0] != '\0' ? live_err : "Step failed");
        } else if (strcmp(m->state, "working") == 0) {
            if (tr_cur_act[0] != '\0') raw_act = tr_cur_act;
            else if (plan_task[0] != '\0') raw_act = plan_task;
            else if (live_prev[0] != '\0') raw_act = live_prev;
            else raw_act = tr_fb_act;
        } else {
            if (plan_task[0] != '\0') raw_act = plan_task;
            else if (strcmp(m->role, "coordinator") == 0 && plan_goal_title[0] != '\0') {
                raw_act = plan_goal_title;
            }
            else if (tr_fb_act[0] != '\0') raw_act = tr_fb_act;
            else if (live_prev[0] != '\0') raw_act = live_prev;
        }
        if (raw_act[0] != '\0') {
            char *clean_act = agy_clip_plain(raw_act, 117u);
            if (clean_act) {
                (void)snprintf(m->activity, sizeof(m->activity), "%s", clean_act);
                free(clean_act);
            }
        }
    }

    if (member_count > 1u) {
        qsort(members, member_count, sizeof(AgySwarmMember), agy_swarm_member_cmp);
    }

    /* Resolve canonical brain root once for strict Screenshot path containment */
    char brain_root_raw[PATH_MAX];
    char brain_root_real[PATH_MAX] = "";
    size_t brain_root_len = 0u;
    if (snprintf(brain_root_raw, sizeof(brain_root_raw), "%s/.gemini/antigravity/brain", home_copy) > 0 &&
        realpath(brain_root_raw, brain_root_real) != NULL) {
        brain_root_len = strlen(brain_root_real);
        while (brain_root_len > 1u && brain_root_real[brain_root_len - 1u] == '/') {
            brain_root_real[--brain_root_len] = '\0';
        }
    }

    /* 6. Build JSON response */
    yyjson_mut_doc *sdoc = yyjson_mut_doc_new(NULL);
    if (sdoc) {
        yyjson_mut_val *sr = yyjson_mut_obj(sdoc);
        yyjson_mut_doc_set_root(sdoc, sr);
        yyjson_mut_obj_add_str(sdoc, sr, "t", "ack");
        yyjson_mut_obj_add_str(sdoc, sr, "op", "swarm");
        yyjson_mut_obj_add_str(sdoc, sr, "provider", "antigravity");
        yyjson_mut_obj_add_strcpy(sdoc, sr, "id", id ? id : "");
        yyjson_mut_obj_add_strcpy(sdoc, sr, "nonce", nonce ? nonce : "");
        yyjson_mut_obj_add_bool(sdoc, sr, "ok", true);
        yyjson_mut_obj_add_bool(sdoc, sr, "hasSwarm", true);
        yyjson_mut_obj_add_strcpy(sdoc, sr, "swarmId", swarm_id);
        yyjson_mut_obj_add_strcpy(sdoc, sr, "title", swarm_title);
        yyjson_mut_obj_add_strcpy(sdoc, sr, "createdAt", created_at);
        yyjson_mut_obj_add_sint(sdoc, sr, "headSeq", head_seq);
        yyjson_mut_obj_add_bool(sdoc, sr, "hasEarlier", has_earlier);

        if (plan_root) {
            yyjson_mut_val *po = yyjson_mut_obj(sdoc);
            if (yyjson_is_obj(plan_goal)) {
                yyjson_mut_val *go = yyjson_mut_obj(sdoc);
                const char *gt = agy_jstr(plan_goal, "title");
                const char *gl = agy_jstr(plan_goal, "line");
                size_t tl = 0u, ll = 0u;
                char *gts = utf8_sanitize(gt, strlen(gt), &tl);
                char *gls = utf8_sanitize(gl, strlen(gl), &ll);
                yyjson_mut_obj_add_strcpy(sdoc, go, "title", gts ? gts : "");
                yyjson_mut_obj_add_strcpy(sdoc, go, "line", gls ? gls : "");
                free(gts);
                free(gls);
                yyjson_mut_obj_add_val(sdoc, po, "goal", go);
            }
            if (plan_tasks) {
                yyjson_mut_val *to = yyjson_mut_obj(sdoc);
                size_t ti = 0u, tmax = 0u;
                yyjson_val *tk = NULL, *tv = NULL;
                yyjson_obj_foreach(plan_tasks, ti, tmax, tk, tv) {
                    const char *kstr = yyjson_get_str(tk);
                    if (!kstr || kstr[0] == '\0' || !yyjson_is_str(tv)) {
                        continue;
                    }
                    const char *vstr = yyjson_get_str(tv);
                    size_t vl = 0u;
                    char *vs = utf8_sanitize(vstr, strlen(vstr), &vl);
                    yyjson_mut_val *mk = yyjson_mut_strcpy(sdoc, kstr);
                    yyjson_mut_val *mv = yyjson_mut_strcpy(sdoc, vs ? vs : "");
                    free(vs);
                    if (mk && mv) {
                        (void)yyjson_mut_obj_add(to, mk, mv);
                    }
                }
                yyjson_mut_obj_add_val(sdoc, po, "tasks", to);
            }
            yyjson_val *plan_threads = yyjson_obj_get(plan_root, "threads");
            if (yyjson_is_arr(plan_threads)) {
                yyjson_mut_val *th_arr = yyjson_mut_arr(sdoc);
                size_t ti = 0u, tmax = 0u;
                yyjson_val *tv = NULL;
                yyjson_arr_foreach(plan_threads, ti, tmax, tv) {
                    if (!yyjson_is_obj(tv)) {
                        continue;
                    }
                    yyjson_mut_val *tho = yyjson_mut_obj(sdoc);
                    const char *th_id = agy_jstr(tv, "id");
                    const char *th_title = agy_jstr(tv, "title");
                    const char *th_goal = agy_jstr(tv, "goal");
                    size_t s1 = 0u, s2 = 0u;
                    char *ts = utf8_sanitize(th_title, strlen(th_title), &s1);
                    char *gs = utf8_sanitize(th_goal, strlen(th_goal), &s2);
                    yyjson_mut_obj_add_strcpy(sdoc, tho, "id", th_id);
                    yyjson_mut_obj_add_strcpy(sdoc, tho, "title", ts ? ts : "");
                    yyjson_mut_obj_add_strcpy(sdoc, tho, "goal", gs ? gs : "");
                    free(ts);
                    free(gs);
                    yyjson_mut_val *tlist = yyjson_mut_arr(sdoc);
                    yyjson_val *tt = yyjson_obj_get(tv, "tasks");
                    if (yyjson_is_arr(tt)) {
                        size_t ki = 0u, kmax = 0u;
                        yyjson_val *kv = NULL;
                        yyjson_arr_foreach(tt, ki, kmax, kv) {
                            if (yyjson_is_str(kv)) {
                                yyjson_mut_arr_add_strcpy(sdoc, tlist, yyjson_get_str(kv));
                            }
                        }
                    }
                    yyjson_mut_obj_add_val(sdoc, tho, "tasks", tlist);
                    yyjson_mut_arr_add_val(th_arr, tho);
                }
                yyjson_mut_obj_add_val(sdoc, po, "threads", th_arr);
            }
            yyjson_mut_obj_add_val(sdoc, sr, "plan", po);
        }

        yyjson_mut_val *marr = yyjson_mut_arr(sdoc);
        for (size_t i = 0u; i < member_count; i++) {
            const AgySwarmMember *m = &members[i];
            yyjson_mut_val *mo = yyjson_mut_obj(sdoc);
            yyjson_mut_obj_add_strcpy(sdoc, mo, "name", m->name);
            yyjson_mut_obj_add_strcpy(sdoc, mo, "conversationId", m->conversation_id);
            yyjson_mut_obj_add_strcpy(sdoc, mo, "role", m->role);
            yyjson_mut_obj_add_strcpy(sdoc, mo, "model", m->model);
            yyjson_mut_obj_add_strcpy(sdoc, mo, "state", m->state);
            yyjson_mut_obj_add_strcpy(sdoc, mo, "activity", m->activity);
            yyjson_mut_obj_add_strcpy(sdoc, mo, "workspaceMode", m->workspace_mode);
            yyjson_mut_obj_add_strcpy(sdoc, mo, "wakeMode", m->wake_mode);
            yyjson_mut_obj_add_sint(sdoc, mo, "unread", m->unread);
            yyjson_mut_obj_add_sint(sdoc, mo, "lastReadSeq", m->last_read_seq);
            yyjson_mut_obj_add_bool(sdoc, mo, "killed", m->killed);
            yyjson_mut_arr_add_val(marr, mo);
        }
        yyjson_mut_obj_add_val(sdoc, sr, "members", marr);

        yyjson_mut_val *barr = yyjson_mut_arr(sdoc);
        for (size_t bi = page_start; bi < page_end; bi++) {
            const char *line = board_buf + board_lines[bi].offset;
            size_t llen = board_lines[bi].len;
            yyjson_doc *bdoc = yyjson_read(line, llen, 0);
            if (!bdoc) {
                continue;
            }
            yyjson_val *br = yyjson_doc_get_root(bdoc);
            if (yyjson_is_obj(br)) {
                const char *agent = agy_jstr(br, "agent");
                const char *raw_text = agy_jstr(br, "text");
                const char *btime = agy_jstr(br, "time");
                const char *bkind = agy_jstr(br, "kind");
                size_t clean_len = 0u;
                char *clean_text = utf8_sanitize(raw_text, strlen(raw_text), &clean_len);
                const char *tstr = clean_text ? clean_text : "";

                yyjson_mut_val *bo = yyjson_mut_obj(sdoc);
                yyjson_mut_obj_add_sint(sdoc, bo, "seq", board_lines[bi].seq);
                yyjson_mut_obj_add_strcpy(sdoc, bo, "agent", agent);
                yyjson_mut_obj_add_strcpy(sdoc, bo, "text", tstr);
                yyjson_mut_obj_add_strcpy(sdoc, bo, "time", btime);
                yyjson_mut_obj_add_strcpy(sdoc, bo, "kind", bkind);

                yyjson_mut_val *mentions_arr = yyjson_mut_arr(sdoc);
                agy_swarm_extract_mentions(tstr, members, member_count, sdoc, mentions_arr);
                yyjson_mut_obj_add_val(sdoc, bo, "mentions", mentions_arr);

                yyjson_mut_val *shots_arr = yyjson_mut_arr(sdoc);
                agy_swarm_extract_screenshots(tstr, brain_root_real, brain_root_len, sdoc, shots_arr);
                yyjson_mut_obj_add_val(sdoc, bo, "screenshots", shots_arr);

                yyjson_mut_arr_add_val(barr, bo);
                free(clean_text);
            }
            yyjson_doc_free(bdoc);
        }
        yyjson_mut_obj_add_val(sdoc, sr, "board", barr);

        agy_emit_doc(ag, client, sdoc);
        yyjson_mut_doc_free(sdoc);
    } else {
        agy_send_ack(ag, client, "swarm", id, nonce, false, "Out of memory", NULL, NULL);
    }

    free(members);
    free(board_lines);
    free(board_buf);
    yyjson_doc_free(plan_doc);
}

static void agy_handle_more_op(AntigravityManager *ag, Client *client, const char *id, const char *nonce) {
    int new_start = 0;
    int old_start = 0;
    bool found = false;
    AgyWatchMode wmode = AGY_WATCH_HUB;
    bool is_sub = false;
    AgyWatch *acp_w = NULL;

    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->watch_count; i++) {
        if (strcmp(ag->watches[i]->id, id) == 0) {
            AgyWatch *w = ag->watches[i];
            pthread_mutex_lock(&w->mu);
            wmode = w->watch_mode;
            is_sub = w->is_subagent;
            old_start = w->window_start;
            new_start = old_start > AGY_DEFAULT_STEP_WINDOW
                ? old_start - AGY_DEFAULT_STEP_WINDOW : 0;
            found = true;
            pthread_mutex_unlock(&w->mu);
            if (wmode == AGY_WATCH_ACP) {
                w->refcount++;
                acp_w = w;
            }
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);

    if (!found) {
        if (!agy_hub_is_live(ag, false)) {
            agy_handle_open_offline_op(ag, client, id, nonce, true, false, NULL, NULL, true);
            return;
        }
        agy_send_ack(ag, client, "more", id, nonce, false, "Conversation is not open", NULL, NULL);
        return;
    }
    if (wmode == AGY_WATCH_OFFLINE) {
        agy_handle_open_offline_op(ag, client, id, nonce, true, is_sub, NULL, NULL, true);
        return;
    }
    if (wmode == AGY_WATCH_ACP && acp_w) {
        int next_win = AGY_OFFLINE_DEFAULT_WINDOW * 2;
        char app_dir[64] = "";
        char title_hint[256] = "";
        char cwd_hint[PATH_MAX] = "";
        pthread_mutex_lock(&acp_w->mu);
        if (acp_w->offline_window <= 0) acp_w->offline_window = AGY_OFFLINE_DEFAULT_WINDOW;
        acp_w->offline_window += AGY_OFFLINE_DEFAULT_WINDOW;
        next_win = acp_w->offline_window;
        (void)snprintf(app_dir, sizeof(app_dir), "%s", acp_w->app_data_dir);
        (void)snprintf(title_hint, sizeof(title_hint), "%s", acp_w->title_hint);
        (void)snprintf(cwd_hint, sizeof(cwd_hint), "%s", acp_w->cwd_hint);
        pthread_mutex_unlock(&acp_w->mu);

        AgyMeta dmeta;
        AgyTurn *dturns = NULL;
        size_t dcount = 0u;
        bool dolder = false;
        if (agy_read_offline_transcript(ag, id, app_dir, title_hint, cwd_hint, false, false,
                                        next_win, &dmeta, &dturns, &dcount, &dolder)) {
            pthread_mutex_lock(&acp_w->mu);
            for (size_t i = 0u; i < acp_w->acp_disk_turn_count; i++) {
                agy_turn_free(&acp_w->acp_disk_turns[i]);
            }
            free(acp_w->acp_disk_turns);
            acp_w->acp_disk_turns = dturns;
            acp_w->acp_disk_turn_count = dcount;
            acp_w->acp_has_older = dolder;
            pthread_mutex_unlock(&acp_w->mu);
            agy_meta_free(&dmeta);
        }
        agy_acp_publish_watch(acp_w, true, true);
        agy_watch_unref(ag, acp_w);
        agy_send_ack(ag, client, "more", id, nonce, true, NULL, NULL, NULL);
        return;
    }
    if (old_start == 0) {
        agy_send_ack(ag, client, "more", id, nonce, true, NULL, NULL, NULL);
        return;
    }

    yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
    if (!rdoc) {
        agy_send_ack(ag, client, "more", id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *rroot = yyjson_mut_obj(rdoc);
    yyjson_mut_doc_set_root(rdoc, rroot);
    yyjson_mut_obj_add_strcpy(rdoc, rroot, "cascadeId", id);
    yyjson_mut_obj_add_int(rdoc, rroot, "stepOffset", new_start);
    yyjson_mut_obj_add_str(rdoc, rroot, "verbosity", "CLIENT_TRAJECTORY_VERBOSITY_PROD_UI");
    size_t rlen = 0u;
    char *rjson = yyjson_mut_to_str(rdoc, &rlen);
    yyjson_mut_doc_free(rdoc);
    if (!rjson) {
        agy_send_ack(ag, client, "more", id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }

    AgyRpcResponse resp;
    RelayStatus st = agy_rpc_unary_retry(
        ag, AGY_SVC_LS, "GetCascadeTrajectorySteps", AGY_HDR_LS_CSRF,
        rjson, rlen, 10000, &resp
    );
    free(rjson);

    if (st != STATUS_OK || !resp.body) {
        agy_send_ack(ag, client, "more", id, nonce, false,
                     resp.err_msg[0] ? resp.err_msg : "Failed loading earlier steps", NULL, NULL);
        agy_rpc_response_free(&resp);
        return;
    }

    yyjson_doc *doc = yyjson_read(resp.body, resp.body_len, 0);
    agy_rpc_response_free(&resp);
    if (!doc) {
        agy_send_ack(ag, client, "more", id, nonce, false, "Invalid steps response", NULL, NULL);
        return;
    }

    yyjson_val *steps = yyjson_obj_get(yyjson_doc_get_root(doc), "steps");
    AgyWatch *target_w = NULL;

    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->watch_count; i++) {
        if (strcmp(ag->watches[i]->id, id) == 0) {
            AgyWatch *w = ag->watches[i];
            pthread_mutex_lock(&w->mu);
            if (yyjson_is_arr(steps)) {
                size_t si = 0u;
                size_t smax = 0u;
                yyjson_val *sv = NULL;
                yyjson_arr_foreach(steps, si, smax, sv) {
                    int sidx = new_start + (int)si;
                    if (sidx < old_start) {
                        agy_watch_upsert_step_locked(w, sidx, sv);
                    }
                }
            }
            if (new_start < w->window_start) {
                w->window_start = new_start;
            }
            pthread_mutex_unlock(&w->mu);
            w->refcount++;
            target_w = w;
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);
    yyjson_doc_free(doc);

    if (target_w) {
        agy_watch_publish(target_w, true, true);
        agy_watch_unref(ag, target_w);
    }
    agy_send_ack(ag, client, "more", id, nonce, true, NULL, NULL, NULL);
}

static size_t agy_extract_str_arr12(yyjson_val *arr_val, const char *out_ptrs[12]) {
    size_t count = 0u;
    if (!yyjson_is_arr(arr_val)) {
        return 0u;
    }
    size_t i = 0u;
    size_t max = 0u;
    yyjson_val *v = NULL;
    yyjson_arr_foreach(arr_val, i, max, v) {
        if (count < 12u && yyjson_is_str(v)) {
            const char *s = yyjson_get_str(v);
            if (s && s[0] != '\0') {
                out_ptrs[count++] = s;
            }
        }
    }
    return count;
}

static void agy_handle_send_op(AntigravityManager *ag, Client *client, yyjson_val *root,
                               const char *id, const char *nonce) {
    const char *text = agy_jstr(root, "text");
    const char *img_ptrs[12];
    const char *file_ptrs[12];
    size_t img_count = agy_extract_str_arr12(yyjson_obj_get(root, "images"), img_ptrs);
    size_t file_count = agy_extract_str_arr12(yyjson_obj_get(root, "files"), file_ptrs);

    if (text[0] == '\0' && img_count == 0u && file_count == 0u) {
        agy_send_ack(ag, client, "send", id, nonce, false, "Empty message", NULL, NULL);
        return;
    }

    /* Route to lazy agy ACP fallback ONLY if Desktop Hub LS is closed (or session is already ACP) */
    bool is_acp_watch = false;
    char watch_model[128] = "";
    char watch_effort[32] = "";
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->watch_count; i++) {
        if (strcmp(ag->watches[i]->id, id) == 0) {
            AgyWatch *ww = ag->watches[i];
            pthread_mutex_lock(&ww->mu);
            is_acp_watch = (ww->watch_mode == AGY_WATCH_ACP);
            (void)snprintf(watch_model, sizeof(watch_model), "%s", ww->stream_model);
            (void)snprintf(watch_effort, sizeof(watch_effort), "%s", ww->stream_effort);
            pthread_mutex_unlock(&ww->mu);
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);
    if (is_acp_watch || !agy_hub_is_live(ag, true)) {
        agy_acp_handle_send(ag, client, "send", id, nonce, text,
                            img_count > 0u ? img_ptrs : NULL, img_count);
        return;
    }

    char model[128];
    char effort[32];
    bool pref_has_effort = false;
    char perm_mode[32];
    agy_pref_get(ag, id, model, sizeof(model), effort, sizeof(effort),
                 &pref_has_effort, perm_mode, sizeof(perm_mode));
    char raw_model[128] = "";
    (void)agy_resolve_outbound_model(
        ag, model, effort, pref_has_effort,
        watch_model, watch_effort,
        raw_model, sizeof(raw_model)
    );

    size_t plen = 0u;
    char *payload = agy_build_send_payload(
        id, text,
        img_count > 0u ? img_ptrs : NULL, img_count,
        file_count > 0u ? file_ptrs : NULL, file_count,
        ag->home_dir,
        raw_model[0] ? raw_model : NULL,
        perm_mode[0] ? perm_mode : NULL,
        &plen
    );
    if (!payload) {
        agy_send_ack(ag, client, "send", id, nonce, false,
                     img_count > 0u ? "Attached image is missing or unreadable" : "Failed encoding message",
                     NULL, NULL);
        return;
    }

    AgyRpcResponse resp;
    RelayStatus st = agy_rpc_unary_retry(
        ag, AGY_SVC_LS, "SendUserCascadeMessage", AGY_HDR_LS_CSRF,
        payload, plen, 30000, &resp
    );
    free(payload);

    bool was_running = false;
    AgyWatch *target_w = NULL;
    if (st == STATUS_OK) {
        pthread_mutex_lock(&ag->mu);
        for (size_t i = 0u; i < ag->watch_count; i++) {
            if (strcmp(ag->watches[i]->id, id) == 0) {
                target_w = ag->watches[i];
                target_w->refcount++;
                break;
            }
        }
        pthread_mutex_unlock(&ag->mu);

        if (target_w) {
            pthread_mutex_lock(&target_w->mu);
            was_running = target_w->running;
            int min_idx = target_w->total_steps;
            if (target_w->step_count > 0u) {
                int next_i = target_w->steps[target_w->step_count - 1u].index + 1;
                if (next_i > min_idx) {
                    min_idx = next_i;
                }
            }
            if (target_w->pending_send_count >= 16u) {
                agy_pending_send_free(&target_w->pending_sends[0]);
                memmove(&target_w->pending_sends[0], &target_w->pending_sends[1],
                        (target_w->pending_send_count - 1u) * sizeof(AgyPendingSend));
                target_w->pending_send_count--;
            }
            if (target_w->pending_send_count == target_w->pending_send_cap) {
                size_t ncap = target_w->pending_send_cap > 0u ? target_w->pending_send_cap * 2u : 4u;
                AgyPendingSend *g = (AgyPendingSend *)realloc(target_w->pending_sends, ncap * sizeof(*g));
                if (g) {
                    target_w->pending_sends = g;
                    target_w->pending_send_cap = ncap;
                }
            }
            if (target_w->pending_send_count < target_w->pending_send_cap) {
                AgyPendingSend *ps = &target_w->pending_sends[target_w->pending_send_count++];
                memset(ps, 0, sizeof(*ps));
                ps->text = agy_strdup(text);
                ps->sent_at_ms = unix_time_ms();
                ps->min_step_index = min_idx;
                if (img_count > 0u) {
                    ps->images = (char **)calloc(img_count, sizeof(char *));
                    if (ps->images) {
                        for (size_t ii = 0u; ii < img_count; ii++) {
                            ps->images[ps->image_count++] = agy_strdup(img_ptrs[ii]);
                        }
                    }
                }
            }
            pthread_mutex_unlock(&target_w->mu);
            agy_watch_publish(target_w, false, false);
            agy_watch_unref(ag, target_w);
        }
    }

    if (st == STATUS_OK && was_running) {
        yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
        if (adoc) {
            yyjson_mut_val *ar = yyjson_mut_obj(adoc);
            yyjson_mut_doc_set_root(adoc, ar);
            yyjson_mut_obj_add_str(adoc, ar, "t", "ack");
            yyjson_mut_obj_add_str(adoc, ar, "provider", "antigravity");
            yyjson_mut_obj_add_str(adoc, ar, "op", "send");
            if (id && id[0] != '\0') {
                yyjson_mut_obj_add_strcpy(adoc, ar, "id", id);
            }
            yyjson_mut_obj_add_strcpy(adoc, ar, "nonce", nonce ? nonce : "");
            yyjson_mut_obj_add_bool(adoc, ar, "ok", true);
            yyjson_mut_obj_add_bool(adoc, ar, "queued", true);
            agy_emit_doc(ag, client, adoc);
            yyjson_mut_doc_free(adoc);
        }
    } else {
        agy_send_ack(ag, client, "send", id, nonce, st == STATUS_OK,
                     st == STATUS_OK ? NULL : (resp.err_msg[0] ? resp.err_msg : "Send failed"),
                     NULL, NULL);
    }
    agy_rpc_response_free(&resp);
    if (st == STATUS_OK) {
        agy_wake_signal(ag->wake_pipe[1]);
    }
}

static void agy_handle_new_op(AntigravityManager *ag, Client *client, yyjson_val *root, const char *nonce) {
    if (!agy_hub_is_live(ag, true)) {
        agy_acp_handle_new(ag, client, root, nonce);
        return;
    }
    const char *cwd = agy_jstr(root, "cwd");
    const char *text = agy_jstr(root, "text");
    const char *model = agy_jstr(root, "model");
    const char *effort = agy_jstr(root, "effort");
    const char *perm_mode = agy_jstr(root, "permissionMode");
    const char *title = agy_jstr(root, "title");
    char raw_model[128] = "";
    if (model[0] != '\0' &&
        !agy_resolve_canonical_to_raw(ag, model, effort, raw_model, sizeof(raw_model))) {
        raw_model[0] = '\0';
    }
    const char *img_ptrs[12];
    const char *file_ptrs[12];
    size_t img_count = agy_extract_str_arr12(yyjson_obj_get(root, "images"), img_ptrs);
    size_t file_count = agy_extract_str_arr12(yyjson_obj_get(root, "files"), file_ptrs);

    char new_id[128] = "";
    char err_msg[256] = "";
    bool created_with_prompt = false;

    /* Prefer StartCascade when a workspace cwd is supplied so Desktop binds the exact folder */
    if (cwd[0] != '\0') {
        yyjson_mut_doc *sdoc = yyjson_mut_doc_new(NULL);
        if (sdoc) {
            yyjson_mut_val *sroot = yyjson_mut_obj(sdoc);
            yyjson_mut_doc_set_root(sdoc, sroot);
            char uri[PATH_MAX + 16];
            (void)snprintf(uri, sizeof(uri), "file://%s", cwd);
            yyjson_mut_val *warr = yyjson_mut_arr(sdoc);
            yyjson_mut_arr_add_strcpy(sdoc, warr, uri);
            yyjson_mut_obj_add_val(sdoc, sroot, "workspaceUris", warr);
            if (raw_model[0] != '\0') {
                yyjson_mut_val *rm = yyjson_mut_obj(sdoc);
                yyjson_mut_obj_add_strcpy(sdoc, rm, "model", raw_model);
                yyjson_mut_obj_add_val(sdoc, sroot, "requestedModel", rm);
            }
            size_t slen = 0u;
            char *sjson = yyjson_mut_to_str(sdoc, &slen);
            yyjson_mut_doc_free(sdoc);
            if (sjson) {
                AgyRpcResponse sresp;
                RelayStatus sst = agy_rpc_unary_retry(
                    ag, AGY_SVC_LS, "StartCascade", AGY_HDR_LS_CSRF,
                    sjson, slen, 15000, &sresp
                );
                free(sjson);
                if (sst == STATUS_OK && sresp.body) {
                    yyjson_doc *pdoc = yyjson_read(sresp.body, sresp.body_len, 0);
                    if (pdoc) {
                        const char *cid = agy_jstr(yyjson_doc_get_root(pdoc), "cascadeId");
                        if (cid[0] != '\0') {
                            (void)snprintf(new_id, sizeof(new_id), "%s", cid);
                        }
                        yyjson_doc_free(pdoc);
                    }
                } else if (sresp.err_msg[0] != '\0') {
                    (void)snprintf(err_msg, sizeof(err_msg), "%s", sresp.err_msg);
                }
                agy_rpc_response_free(&sresp);
            }
        }
    }

    /* Fallback or default path: product.v1.ConversationService/CreateConversation */
    if (new_id[0] == '\0') {
        yyjson_mut_doc *cdoc = yyjson_mut_doc_new(NULL);
        if (cdoc) {
            yyjson_mut_val *croot = yyjson_mut_obj(cdoc);
            yyjson_mut_doc_set_root(cdoc, croot);
            if (title[0] != '\0') {
                yyjson_mut_obj_add_strcpy(cdoc, croot, "title", title);
            }
            if (raw_model[0] != '\0') {
                yyjson_mut_obj_add_strcpy(cdoc, croot, "model", raw_model);
            }
            bool custom_perm = (perm_mode[0] != '\0' && strcmp(perm_mode, "default") != 0);
            if (text[0] != '\0' && img_count == 0u && file_count == 0u && !custom_perm) {
                yyjson_mut_val *parr = yyjson_mut_arr(cdoc);
                yyjson_mut_val *pi = yyjson_mut_obj(cdoc);
                yyjson_mut_obj_add_strcpy(cdoc, pi, "text", text);
                yyjson_mut_arr_add_val(parr, pi);
                yyjson_mut_obj_add_val(cdoc, croot, "prompt", parr);
                created_with_prompt = true;
            }
            size_t clen = 0u;
            char *cjson = yyjson_mut_to_str(cdoc, &clen);
            yyjson_mut_doc_free(cdoc);
            if (cjson) {
                AgyRpcResponse cresp;
                RelayStatus cst = agy_rpc_unary_retry(
                    ag, AGY_SVC_CONV, "CreateConversation", AGY_HDR_CONV_CSRF,
                    cjson, clen, 15000, &cresp
                );
                free(cjson);
                if (cst == STATUS_OK && cresp.body) {
                    yyjson_doc *pdoc = yyjson_read(cresp.body, cresp.body_len, 0);
                    if (pdoc) {
                        yyjson_val *proot = yyjson_doc_get_root(pdoc);
                        yyjson_val *conv = yyjson_obj_get(proot, "conversation");
                        const char *cid = yyjson_is_obj(conv) ? agy_jstr(conv, "id") : agy_jstr(proot, "id");
                        if (cid[0] != '\0') {
                            (void)snprintf(new_id, sizeof(new_id), "%s", cid);
                        }
                        yyjson_doc_free(pdoc);
                    }
                } else if (cresp.err_msg[0] != '\0') {
                    (void)snprintf(err_msg, sizeof(err_msg), "%s", cresp.err_msg);
                }
                agy_rpc_response_free(&cresp);
            }
        }
    }

    if (new_id[0] == '\0') {
        agy_send_ack(ag, client, "new", NULL, nonce, false,
                     err_msg[0] ? err_msg : "Could not create Antigravity conversation", NULL, NULL);
        return;
    }

    if (model[0] != '\0' || effort[0] != '\0' || perm_mode[0] != '\0') {
        agy_pref_update(ag, new_id, model, effort, effort[0] != '\0', perm_mode);
    }

    bool send_ok = true;
    if (!created_with_prompt && (text[0] != '\0' || img_count > 0u || file_count > 0u)) {
        size_t plen = 0u;
        char *payload = agy_build_send_payload(
            new_id, text,
            img_count > 0u ? img_ptrs : NULL, img_count,
            file_count > 0u ? file_ptrs : NULL, file_count,
            ag->home_dir,
            raw_model[0] ? raw_model : NULL,
            perm_mode[0] ? perm_mode : NULL,
            &plen
        );
        if (payload) {
            AgyRpcResponse sresp;
            RelayStatus sst = agy_rpc_unary_retry(
                ag, AGY_SVC_LS, "SendUserCascadeMessage", AGY_HDR_LS_CSRF,
                payload, plen, 30000, &sresp
            );
            free(payload);
            if (sst != STATUS_OK) {
                send_ok = false;
                (void)snprintf(err_msg, sizeof(err_msg), "%s",
                               sresp.err_msg[0] ? sresp.err_msg : "Failed sending initial message");
            }
            agy_rpc_response_free(&sresp);
        } else {
            send_ok = false;
            (void)snprintf(err_msg, sizeof(err_msg), "%s",
                           img_count > 0u ? "Attached image is missing or unreadable"
                                          : "Failed encoding initial message");
        }
    }

    agy_send_ack(ag, client, "new", new_id, nonce, send_ok,
                 send_ok ? NULL : err_msg, "thread", new_id);
    agy_wake_signal(ag->wake_pipe[1]);
}

static void agy_handle_stop_op(AntigravityManager *ag, Client *client, const char *id, const char *nonce) {
    bool is_acp_watch = false;
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->watch_count; i++) {
        if (strcmp(ag->watches[i]->id, id) == 0 && ag->watches[i]->watch_mode == AGY_WATCH_ACP) {
            is_acp_watch = true;
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);
    if (is_acp_watch || !agy_hub_is_live(ag, true)) {
        agy_acp_handle_stop(ag, client, id, nonce);
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        agy_send_ack(ag, client, "stop", id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strcpy(doc, root, "cascadeId", id);
    yyjson_mut_obj_add_bool(doc, root, "killBackgroundTasks", false);
    yyjson_mut_obj_add_bool(doc, root, "notifyParent", false);
    size_t rlen = 0u;
    char *rjson = yyjson_mut_to_str(doc, &rlen);
    yyjson_mut_doc_free(doc);
    if (!rjson) {
        agy_send_ack(ag, client, "stop", id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }

    AgyRpcResponse resp;
    RelayStatus st = agy_rpc_unary_retry(
        ag, AGY_SVC_LS, "CancelCascadeInvocation", AGY_HDR_LS_CSRF,
        rjson, rlen, 10000, &resp
    );
    free(rjson);

    agy_send_ack(ag, client, "stop", id, nonce, st == STATUS_OK,
                 st == STATUS_OK ? NULL : (resp.err_msg[0] ? resp.err_msg : "Cancel failed"),
                 NULL, NULL);
    agy_rpc_response_free(&resp);
    if (st == STATUS_OK) {
        agy_wake_signal(ag->wake_pipe[1]);
    }
}

static void agy_handle_interaction_op(
    AntigravityManager *ag,
    Client *client,
    const char *op,
    yyjson_val *root,
    const char *id,
    const char *nonce
) {
    const char *req_id_str = agy_jstr(root, "reqId");
    const char *method_in = agy_jstr(root, "method");
    const char *option_id = agy_jstr(root, "optionId");
    const char *decision = agy_jstr(root, "decision");

    bool is_acp_watch = false;
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->watch_count; i++) {
        if (strcmp(ag->watches[i]->id, id) == 0 && ag->watches[i]->watch_mode == AGY_WATCH_ACP) {
            is_acp_watch = true;
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);
    if (is_acp_watch || !agy_hub_is_live(ag, true)) {
        if (strcmp(op, "answer") == 0) {
            agy_acp_handle_answer(ag, client, root, id, nonce);
        } else {
            agy_acp_handle_approve(ag, client, id, nonce, req_id_str, option_id, decision);
        }
        return;
    }

    char traj_id[128] = "";
    char method[64] = "";
    char proposed_cmd[512] = "";
    int step_idx = -1;

    if (req_id_str[0] != '\0') {
        char *endp = NULL;
        long parsed = strtol(req_id_str, &endp, 10);
        if (endp && *endp == '\0' && parsed >= 0 && parsed <= INT_MAX) {
            step_idx = (int)parsed;
        }
    }

    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->thread_count; i++) {
        if (strcmp(ag->threads[i].id, id) == 0 && ag->threads[i].trajectory_id[0] != '\0') {
            (void)snprintf(traj_id, sizeof(traj_id), "%s", ag->threads[i].trajectory_id);
            break;
        }
    }
    for (size_t i = 0u; i < ag->watch_count; i++) {
        if (strcmp(ag->watches[i]->id, id) == 0) {
            AgyWatch *w = ag->watches[i];
            pthread_mutex_lock(&w->mu);
            if (w->trajectory_id[0] != '\0') {
                (void)snprintf(traj_id, sizeof(traj_id), "%s", w->trajectory_id);
            }
            if (step_idx < 0 && w->pending_req_step >= 0) {
                step_idx = w->pending_req_step;
            }
            if (w->pending_req_method[0] != '\0') {
                (void)snprintf(method, sizeof(method), "%s", w->pending_req_method);
            }
            if (w->pending_req_cmd[0] != '\0') {
                (void)snprintf(proposed_cmd, sizeof(proposed_cmd), "%s", w->pending_req_cmd);
            }
            pthread_mutex_unlock(&w->mu);
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);

    if (method_in[0] != '\0') {
        (void)snprintf(method, sizeof(method), "%s", method_in);
    }
    if (step_idx < 0) {
        agy_send_ack(ag, client, op, id, nonce, false, "No pending interaction step", NULL, NULL);
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        agy_send_ack(ag, client, op, id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *rroot = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, rroot);
    yyjson_mut_obj_add_strcpy(doc, rroot, "cascadeId", id);

    yyjson_mut_val *inter = yyjson_mut_obj(doc);
    if (traj_id[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, inter, "trajectoryId", traj_id);
    }
    yyjson_mut_obj_add_int(doc, inter, "stepIndex", step_idx);

    if (strcmp(op, "answer") == 0) {
        yyjson_val *answers = yyjson_obj_get(root, "answers");
        if (strcmp(method, "elicitation") == 0) {
            yyjson_mut_val *el = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, el, "action", "accept");
            if (yyjson_is_obj(answers)) {
                size_t alen = 0u;
                char *astr = yyjson_val_write(answers, 0, &alen);
                if (astr) {
                    yyjson_mut_obj_add_strncpy(doc, el, "contentJson", astr, alen);
                    free(astr);
                }
            }
            yyjson_mut_obj_add_val(doc, inter, "elicitation", el);
        } else {
            yyjson_mut_val *aq = yyjson_mut_obj(doc);
            yyjson_mut_val *rarr = yyjson_mut_arr(doc);
            if (yyjson_is_obj(answers)) {
                size_t oi = 0u;
                size_t omax = 0u;
                yyjson_val *k = NULL;
                yyjson_val *v = NULL;
                yyjson_obj_foreach(answers, oi, omax, k, v) {
                    yyjson_mut_val *resp_obj = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, resp_obj, "questionId", yyjson_get_str(k));
                    StrBuf joined;
                    strbuf_init(&joined);
                    if (yyjson_is_arr(v)) {
                        size_t vi = 0u;
                        size_t vmax = 0u;
                        yyjson_val *vv = NULL;
                        yyjson_arr_foreach(v, vi, vmax, vv) {
                            if (yyjson_is_str(vv)) {
                                if (joined.len > 0u) {
                                    (void)strbuf_append(&joined, ", ", 2u);
                                }
                                (void)strbuf_append_str(&joined, yyjson_get_str(vv));
                            }
                        }
                    } else if (yyjson_is_str(v)) {
                        (void)strbuf_append_str(&joined, yyjson_get_str(v));
                    }
                    yyjson_mut_obj_add_strcpy(doc, resp_obj, "writeInResponse",
                                              joined.data ? joined.data : "");
                    strbuf_free(&joined);
                    yyjson_mut_arr_add_val(rarr, resp_obj);
                }
            }
            yyjson_mut_obj_add_val(doc, aq, "responses", rarr);
            yyjson_mut_obj_add_val(doc, inter, "askQuestion", aq);
        }
    } else {
        bool allow = false;
        if (option_id[0] != '\0') {
            allow = (strcasecmp(option_id, "allow_once") == 0 ||
                     strcasecmp(option_id, "allow_always") == 0 ||
                     strcasecmp(option_id, "accept") == 0 ||
                     strcasecmp(option_id, "acceptForSession") == 0 ||
                     strncasecmp(option_id, "allow", 5u) == 0);
        } else {
            allow = (strcmp(decision, "accept") == 0 || strcmp(decision, "acceptForSession") == 0);
        }
        if (strcmp(method, "runCommand") == 0) {
            yyjson_mut_val *rc = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_bool(doc, rc, "confirm", allow);
            if (proposed_cmd[0] != '\0') {
                yyjson_mut_obj_add_strcpy(doc, rc, "proposedCommandLine", proposed_cmd);
                yyjson_mut_obj_add_strcpy(doc, rc, "submittedCommandLine", proposed_cmd);
            }
            yyjson_mut_obj_add_val(doc, inter, "runCommand", rc);
        } else {
            yyjson_mut_val *pm = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_bool(doc, pm, "allow", allow);
            yyjson_mut_obj_add_val(doc, inter, "permission", pm);
        }
    }

    yyjson_mut_obj_add_val(doc, rroot, "interaction", inter);
    size_t rlen = 0u;
    char *rjson = yyjson_mut_to_str(doc, &rlen);
    yyjson_mut_doc_free(doc);
    if (!rjson) {
        agy_send_ack(ag, client, op, id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }

    AgyRpcResponse resp;
    RelayStatus st = agy_rpc_unary_retry(
        ag, AGY_SVC_LS, "HandleCascadeUserInteraction", AGY_HDR_LS_CSRF,
        rjson, rlen, 15000, &resp
    );
    free(rjson);

    agy_send_ack(ag, client, op, id, nonce, st == STATUS_OK,
                 st == STATUS_OK ? NULL : (resp.err_msg[0] ? resp.err_msg : "Interaction failed"),
                 NULL, NULL);
    agy_rpc_response_free(&resp);
    if (st == STATUS_OK) {
        agy_wake_signal(ag->wake_pipe[1]);
    }
}

static void agy_handle_update_conv_op(
    AntigravityManager *ag,
    Client *client,
    const char *op,
    const char *id,
    const char *nonce,
    const char *new_title,
    bool set_archive,
    bool archived_val
) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        agy_send_ack(ag, client, op, id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *rroot = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, rroot);
    yyjson_mut_obj_add_strcpy(doc, rroot, "conversationId", id);
    yyjson_mut_val *ann = yyjson_mut_obj(doc);
    if (new_title) {
        yyjson_mut_obj_add_strcpy(doc, ann, "title", new_title);
    }
    if (set_archive) {
        yyjson_mut_obj_add_bool(doc, ann, "archived", archived_val);
    }
    yyjson_mut_obj_add_val(doc, rroot, "annotations", ann);
    size_t rlen = 0u;
    char *rjson = yyjson_mut_to_str(doc, &rlen);
    yyjson_mut_doc_free(doc);
    if (!rjson) {
        agy_send_ack(ag, client, op, id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }

    AgyRpcResponse resp;
    RelayStatus st = agy_rpc_unary_retry(
        ag, AGY_SVC_CONV, "UpdateConversation", AGY_HDR_CONV_CSRF,
        rjson, rlen, 10000, &resp
    );
    free(rjson);

    agy_send_ack(ag, client, op, id, nonce, st == STATUS_OK,
                 st == STATUS_OK ? NULL : (resp.err_msg[0] ? resp.err_msg : "Update failed"),
                 new_title ? "title" : NULL, new_title);
    agy_rpc_response_free(&resp);
    if (st == STATUS_OK) {
        agy_wake_signal(ag->wake_pipe[1]);
    }
}

static void agy_handle_fork_op(AntigravityManager *ag, Client *client, const char *id, const char *nonce) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        agy_send_ack(ag, client, "fork", id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *rroot = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, rroot);
    yyjson_mut_obj_add_strcpy(doc, rroot, "sourceConversationId", id);
    size_t rlen = 0u;
    char *rjson = yyjson_mut_to_str(doc, &rlen);
    yyjson_mut_doc_free(doc);
    if (!rjson) {
        agy_send_ack(ag, client, "fork", id, nonce, false, "Out of memory", NULL, NULL);
        return;
    }

    AgyRpcResponse resp;
    RelayStatus st = agy_rpc_unary_retry(
        ag, AGY_SVC_LS, "ForkConversation", AGY_HDR_LS_CSRF,
        rjson, rlen, 15000, &resp
    );
    free(rjson);

    char child_id[128] = "";
    if (st == STATUS_OK && resp.body) {
        yyjson_doc *pdoc = yyjson_read(resp.body, resp.body_len, 0);
        if (pdoc) {
            const char *cid = agy_jstr(yyjson_doc_get_root(pdoc), "newConversationId");
            if (cid[0] != '\0') {
                (void)snprintf(child_id, sizeof(child_id), "%s", cid);
            }
            yyjson_doc_free(pdoc);
        }
    }

    bool ok = (st == STATUS_OK && child_id[0] != '\0');
    agy_send_ack(ag, client, "fork", id, nonce, ok,
                 ok ? NULL : (resp.err_msg[0] ? resp.err_msg : "Fork failed"),
                 ok ? "thread" : NULL, ok ? child_id : NULL);
    agy_rpc_response_free(&resp);
    if (ok) {
        agy_wake_signal(ag->wake_pipe[1]);
    }
}

static void agy_handle_compact_op(AntigravityManager *ag, Client *client, const char *id, const char *nonce) {
    if (!id || id[0] == '\0') {
        agy_send_ack(ag, client, "compact", id, nonce, false, "Missing conversation id", NULL, NULL);
        return;
    }
    bool is_acp_watch = false;
    char watch_model[128] = "";
    char watch_effort[32] = "";
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->watch_count; i++) {
        if (strcmp(ag->watches[i]->id, id) == 0) {
            AgyWatch *ww = ag->watches[i];
            pthread_mutex_lock(&ww->mu);
            is_acp_watch = (ww->watch_mode == AGY_WATCH_ACP);
            (void)snprintf(watch_model, sizeof(watch_model), "%s", ww->stream_model);
            (void)snprintf(watch_effort, sizeof(watch_effort), "%s", ww->stream_effort);
            pthread_mutex_unlock(&ww->mu);
            break;
        }
    }
    pthread_mutex_unlock(&ag->mu);
    if (is_acp_watch || !agy_hub_is_live(ag, true)) {
        agy_acp_handle_send(ag, client, "compact", id, nonce, "/compact", NULL, 0u);
        return;
    }
    char model[128];
    char effort[32];
    bool pref_has_effort = false;
    char perm_mode[32];
    agy_pref_get(ag, id, model, sizeof(model), effort, sizeof(effort),
                 &pref_has_effort, perm_mode, sizeof(perm_mode));
    char raw_model[128] = "";
    (void)agy_resolve_outbound_model(
        ag, model, effort, pref_has_effort,
        watch_model, watch_effort,
        raw_model, sizeof(raw_model)
    );

    size_t plen = 0u;
    char *payload = agy_build_send_payload(
        id, "/compact", NULL, 0u, NULL, 0u, ag->home_dir,
        raw_model[0] ? raw_model : NULL,
        perm_mode[0] ? perm_mode : NULL,
        &plen
    );
    if (!payload) {
        agy_send_ack(ag, client, "compact", id, nonce, false, "Failed encoding compact request", NULL, NULL);
        return;
    }

    AgyRpcResponse resp;
    RelayStatus st = agy_rpc_unary_retry(
        ag, AGY_SVC_LS, "SendUserCascadeMessage", AGY_HDR_LS_CSRF,
        payload, plen, 30000, &resp
    );
    free(payload);

    agy_send_ack(ag, client, "compact", id, nonce, st == STATUS_OK,
                 st == STATUS_OK ? NULL : (resp.err_msg[0] ? resp.err_msg : "Compact failed"),
                 NULL, NULL);
    agy_rpc_response_free(&resp);
    if (st == STATUS_OK) {
        agy_wake_signal(ag->wake_pipe[1]);
    }
}

static void agy_append_turn_diff_items(const AgyTurn *turn, StrBuf *out) {
    if (!turn || !out) {
        return;
    }
    for (size_t ii = 0u; ii < turn->item_count; ii++) {
        const AgyItem *it = &turn->items[ii];
        if (!it->k || strcmp(it->k, "file") != 0 || !it->body || it->body[0] == '\0') {
            continue;
        }
        if (out->len > 0u) {
            (void)strbuf_append(out, "\n", 1u);
        }
        bool has_hdr = (strncmp(it->body, "--- ", 4u) == 0 || strncmp(it->body, "diff --git ", 11u) == 0);
        if (!has_hdr && it->title && strncmp(it->title, "M ", 2u) == 0 && it->title[2] != '\0') {
            (void)strbuf_append_str(out, "--- a/");
            (void)strbuf_append_str(out, it->title + 2);
            (void)strbuf_append_str(out, "\n+++ b/");
            (void)strbuf_append_str(out, it->title + 2);
            (void)strbuf_append(out, "\n", 1u);
        }
        (void)strbuf_append_str(out, it->body);
    }
}

static void agy_extract_turns_diff(const AgyTurn *turns, size_t tcount, const char *key, StrBuf *out) {
    if (!turns || tcount == 0u || !out) {
        return;
    }
    if (key && key[0] != '\0') {
        for (size_t ti = 0u; ti < tcount; ti++) {
            if (turns[ti].key && strcmp(turns[ti].key, key) == 0) {
                agy_append_turn_diff_items(&turns[ti], out);
                break;
            }
        }
        return;
    }
    /* key == "": return the latest turn that contains file diffs (never concatenate all turns) */
    for (size_t ti = tcount; ti-- > 0u; ) {
        size_t before = out->len;
        agy_append_turn_diff_items(&turns[ti], out);
        if (out->len > before) {
            break;
        }
    }
}

static void agy_emit_diff_reply(AntigravityManager *ag, Client *client,
                                const char *id, const char *key, const char *diff_text) {
    yyjson_mut_doc *ddoc = yyjson_mut_doc_new(NULL);
    if (!ddoc) {
        return;
    }
    yyjson_mut_val *dr = yyjson_mut_obj(ddoc);
    yyjson_mut_doc_set_root(ddoc, dr);
    yyjson_mut_obj_add_str(ddoc, dr, "t", "diff");
    yyjson_mut_obj_add_str(ddoc, dr, "provider", "antigravity");
    yyjson_mut_obj_add_strcpy(ddoc, dr, "id", id ? id : "");
    yyjson_mut_obj_add_strcpy(ddoc, dr, "key", key ? key : "");
    yyjson_mut_obj_add_strcpy(ddoc, dr, "diff", diff_text ? diff_text : "");
    yyjson_mut_obj_add_strcpy(ddoc, dr, "text", diff_text ? diff_text : "");
    agy_emit_doc(ag, client, ddoc);
    yyjson_mut_doc_free(ddoc);
}

static void agy_handle_diff_unwatched_op(AntigravityManager *ag, Client *client,
                                         const char *id, const char *key) {
    StrBuf diff_all;
    strbuf_init(&diff_all);

    if (id && id[0] != '\0' && agy_hub_is_live(ag, false)) {
        int step_offset = 0;
        if (key && strncmp(key, "step-", 5u) == 0) {
            char *endp = NULL;
            long parsed = strtol(key + 5, &endp, 10);
            if (endp && *endp == '\0' && parsed >= 0 && parsed <= INT_MAX) {
                step_offset = (int)parsed;
            }
        } else {
            int known_steps = 0;
            pthread_mutex_lock(&ag->mu);
            for (size_t i = 0u; i < ag->thread_count; i++) {
                if (strcmp(ag->threads[i].id, id) == 0) {
                    known_steps = ag->threads[i].step_count;
                    break;
                }
            }
            pthread_mutex_unlock(&ag->mu);
            if (known_steps > 100) {
                step_offset = known_steps - 100;
            }
        }

        yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
        char *rjson = NULL;
        size_t rlen = 0u;
        if (rdoc) {
            yyjson_mut_val *rroot = yyjson_mut_obj(rdoc);
            yyjson_mut_doc_set_root(rdoc, rroot);
            yyjson_mut_obj_add_strcpy(rdoc, rroot, "cascadeId", id);
            yyjson_mut_obj_add_int(rdoc, rroot, "stepOffset", step_offset);
            yyjson_mut_obj_add_str(rdoc, rroot, "verbosity", "CLIENT_TRAJECTORY_VERBOSITY_PROD_UI");
            rjson = yyjson_mut_to_str(rdoc, &rlen);
            yyjson_mut_doc_free(rdoc);
        }

        if (rjson) {
            AgyRpcResponse resp;
            RelayStatus st = agy_rpc_unary_retry(
                ag, AGY_SVC_LS, "GetCascadeTrajectorySteps", AGY_HDR_LS_CSRF,
                rjson, rlen, 10000, &resp
            );
            free(rjson);

            if (st == STATUS_OK && resp.body && resp.body_len > 0u) {
                yyjson_doc *doc = yyjson_read(resp.body, resp.body_len, 0);
                if (doc) {
                    yyjson_val *steps = yyjson_obj_get(yyjson_doc_get_root(doc), "steps");
                    if (yyjson_is_arr(steps)) {
                        AgyWatch tmp_w;
                        memset(&tmp_w, 0, sizeof(tmp_w));
                        tmp_w.ag = ag;
                        (void)snprintf(tmp_w.id, sizeof(tmp_w.id), "%s", id);
                        size_t si = 0u;
                        size_t smax = 0u;
                        yyjson_val *sv = NULL;
                        yyjson_arr_foreach(steps, si, smax, sv) {
                            agy_watch_upsert_step_locked(&tmp_w, step_offset + (int)si, sv);
                        }
                        AgyMeta meta;
                        AgyTurn *turns = NULL;
                        size_t tcount = 0u;
                        agy_convert_steps_to_view(&tmp_w, NULL, NULL, NULL, &meta, &turns, &tcount,
                                                  NULL, 0u, NULL, 0u, NULL, NULL, 0u, NULL, 0u, NULL);
                        agy_extract_turns_diff(turns, tcount, key, &diff_all);
                        agy_meta_free(&meta);
                        for (size_t ti = 0u; ti < tcount; ti++) {
                            agy_turn_free(&turns[ti]);
                        }
                        free(turns);
                        agy_watch_free_steps(&tmp_w);
                    }
                    yyjson_doc_free(doc);
                }
            }
            agy_rpc_response_free(&resp);
        }
    }

    if (diff_all.len == 0u && id && agy_valid_conv_id(id)) {
        AgyMeta ometa;
        AgyTurn *oturns = NULL;
        size_t ocount = 0u;
        if (agy_read_offline_transcript(ag, id, NULL, NULL, NULL, false, false,
                                        100, &ometa, &oturns, &ocount, NULL)) {
            agy_extract_turns_diff(oturns, ocount, key, &diff_all);
            agy_meta_free(&ometa);
            for (size_t ti = 0u; ti < ocount; ti++) {
                agy_turn_free(&oturns[ti]);
            }
            free(oturns);
        }
    }

    agy_emit_diff_reply(ag, client, id, key, diff_all.data ? diff_all.data : "");
    strbuf_free(&diff_all);
}

static void *agy_async_op_main(void *arg) {
    AgyAsyncOp *task = (AgyAsyncOp *)arg;
    AntigravityManager *ag = task->ag;
    Client *client = task->client;

    yyjson_doc *doc = task->raw_json ? yyjson_read(task->raw_json, task->raw_len, 0) : NULL;
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    const char *id = agy_jstr(root, "id");
    const char *nonce = agy_jstr(root, "nonce");

    if (strcmp(task->op, "models") == 0) {
        agy_handle_models_op(ag, client);
    } else if (strcmp(task->op, "open_offline") == 0) {
        bool is_sub = agy_jbool(root, "_isSubagent", false);
        bool emit_ack = agy_jbool(root, "_emitAck", true);
        agy_handle_open_offline_op(ag, client, id, nonce, false, is_sub,
                                   agy_jstr(root, "_title"), agy_jstr(root, "_cwd"), emit_ack);
    } else if (strcmp(task->op, "search") == 0) {
        agy_handle_search_op(ag, client, root, id, nonce);
    } else if (strcmp(task->op, "swarm") == 0) {
        agy_handle_swarm_op(ag, client, root, id, nonce);
    } else if (strcmp(task->op, "wake") == 0) {
        agy_acp_handle_wake(ag, client, id, nonce);
    } else if (strcmp(task->op, "settings_acp") == 0) {
        agy_acp_apply_settings(ag, client, id, nonce,
                               agy_jstr(root, "model"), agy_jstr(root, "effort"),
                               agy_jstr(root, "permissionMode"));
    } else if (strcmp(task->op, "more") == 0) {
        agy_handle_more_op(ag, client, id, nonce);
    } else if (strcmp(task->op, "send") == 0) {
        agy_handle_send_op(ag, client, root, id, nonce);
    } else if (strcmp(task->op, "new") == 0) {
        agy_handle_new_op(ag, client, root, nonce);
    } else if (strcmp(task->op, "stop") == 0) {
        agy_handle_stop_op(ag, client, id, nonce);
    } else if (strcmp(task->op, "approve") == 0 || strcmp(task->op, "answer") == 0) {
        agy_handle_interaction_op(ag, client, task->op, root, id, nonce);
    } else if (strcmp(task->op, "rename") == 0) {
        agy_handle_update_conv_op(ag, client, "rename", id, nonce, agy_jstr(root, "text"), false, false);
    } else if (strcmp(task->op, "archive") == 0) {
        agy_handle_update_conv_op(ag, client, "archive", id, nonce, NULL, true, true);
    } else if (strcmp(task->op, "unarchive") == 0) {
        agy_handle_update_conv_op(ag, client, "unarchive", id, nonce, NULL, true, false);
    } else if (strcmp(task->op, "fork") == 0) {
        agy_handle_fork_op(ag, client, id, nonce);
    } else if (strcmp(task->op, "compact") == 0) {
        agy_handle_compact_op(ag, client, id, nonce);
    } else if (strcmp(task->op, "diff") == 0) {
        agy_handle_diff_unwatched_op(ag, client, id, agy_jstr(root, "key"));
    }

    yyjson_doc_free(doc);
    free(task->raw_json);
    free(task);
    agy_job_leave(ag);
    return NULL;
}

static bool agy_spawn_async_op(AntigravityManager *ag, Client *client, const char *op, yyjson_val *root) {
    if (!ag || atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        return false;
    }
    AgyAsyncOp *task = (AgyAsyncOp *)calloc(1u, sizeof(AgyAsyncOp));
    if (!task) {
        return false;
    }
    task->ag = ag;
    task->client = client;
    (void)snprintf(task->op, sizeof(task->op), "%s", op);
    if (root) {
        task->raw_json = yyjson_val_write(root, 0, &task->raw_len);
    }
    agy_job_enter(ag);
    pthread_t tid;
    if (pthread_create(&tid, NULL, agy_async_op_main, task) == 0) {
        (void)pthread_detach(tid);
        return true;
    }
    agy_job_leave(ag);
    free(task->raw_json);
    free(task);
    return false;
}

/* --- Projects aggregation (matching projects / project WS ops) --- */

static void agy_send_projects_for(AntigravityManager *ag, Client *client, const char *filter_cwd) {
    if (!ag || !client) {
        return;
    }
    agy_register_client(ag, client);

    pthread_mutex_lock(&ag->mu);
    if (filter_cwd && filter_cwd[0] != '\0') {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "t", "project");
            yyjson_mut_obj_add_str(doc, root, "provider", "antigravity");
            yyjson_mut_obj_add_strcpy(doc, root, "cwd", filter_cwd);
            yyjson_mut_val *arr = yyjson_mut_arr(doc);
            for (size_t i = 0u; i < ag->thread_count; i++) {
                const AgyThread *t = &ag->threads[i];
                if (strcmp(t->cwd, filter_cwd) != 0) {
                    continue;
                }
                yyjson_mut_val *to = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_str(doc, to, "provider", "antigravity");
                yyjson_mut_obj_add_strcpy(doc, to, "id", t->id);
                yyjson_mut_obj_add_strcpy(doc, to, "title", t->title);
                yyjson_mut_obj_add_strcpy(doc, to, "preview", t->preview);
                yyjson_mut_obj_add_strcpy(doc, to, "cwd", t->cwd);
                yyjson_mut_obj_add_sint(doc, to, "recency", t->recency_ms);
                yyjson_mut_obj_add_bool(doc, to, "active", t->active);
                yyjson_mut_obj_add_bool(doc, to, "live", true);
                yyjson_mut_obj_add_bool(doc, to, "running", t->running);
                if (t->has_swarm) {
                    yyjson_mut_obj_add_bool(doc, to, "hasSwarm", true);
                }
                yyjson_mut_arr_add_val(arr, to);
            }
            yyjson_mut_obj_add_val(doc, root, "threads", arr);
            size_t len = 0u;
            char *s = yyjson_mut_to_str(doc, &len);
            yyjson_mut_doc_free(doc);
            pthread_mutex_unlock(&ag->mu);
            if (s) {
                (void)agy_push_safe(ag, client, s, len);
                free(s);
            }
            return;
        }
        pthread_mutex_unlock(&ag->mu);
        return;
    }

    typedef struct AgyProj {
        char cwd[PATH_MAX];
        int threads;
        int64_t recency;
    } AgyProj;

    AgyProj *projs = NULL;
    size_t pcount = 0u;
    size_t pcap = 0u;
    for (size_t i = 0u; i < ag->thread_count; i++) {
        const AgyThread *t = &ag->threads[i];
        if (t->cwd[0] == '\0' || t->subagent) {
            continue;
        }
        AgyProj *found = NULL;
        for (size_t j = 0u; j < pcount; j++) {
            if (strcmp(projs[j].cwd, t->cwd) == 0) {
                found = &projs[j];
                break;
            }
        }
        if (!found) {
            if (pcount == pcap) {
                size_t ncap = pcap > 0u ? pcap * 2u : 16u;
                AgyProj *g = (AgyProj *)realloc(projs, ncap * sizeof(AgyProj));
                if (!g) {
                    break;
                }
                projs = g;
                pcap = ncap;
            }
            found = &projs[pcount++];
            memset(found, 0, sizeof(*found));
            (void)snprintf(found->cwd, sizeof(found->cwd), "%s", t->cwd);
        }
        found->threads++;
        if (t->recency_ms > found->recency) {
            found->recency = t->recency_ms;
        }
    }
    char home_copy[PATH_MAX];
    (void)snprintf(home_copy, sizeof(home_copy), "%s", ag->home_dir);
    pthread_mutex_unlock(&ag->mu);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "t", "projects");
        yyjson_mut_obj_add_str(doc, root, "provider", "antigravity");
        yyjson_mut_obj_add_strcpy(doc, root, "home", home_copy);
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        for (size_t i = 0u; i < pcount; i++) {
            yyjson_mut_val *po = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, po, "cwd", projs[i].cwd);
            yyjson_mut_obj_add_int(doc, po, "threads", projs[i].threads);
            yyjson_mut_obj_add_sint(doc, po, "recency", projs[i].recency);
            yyjson_mut_obj_add_str(doc, po, "origin", "app");
            yyjson_mut_arr_add_val(arr, po);
        }
        yyjson_mut_obj_add_val(doc, root, "projects", arr);
        size_t len = 0u;
        char *s = yyjson_mut_to_str(doc, &len);
        yyjson_mut_doc_free(doc);
        if (s) {
            (void)agy_push_safe(ag, client, s, len);
            free(s);
        }
    }
    free(projs);
}

/* --- Public lifecycle and WebSocket API (include/types.h) --- */

AntigravityManager *antigravity_create(Hub *hub, const char *home_dir) {
    AntigravityManager *ag = (AntigravityManager *)calloc(1u, sizeof(AntigravityManager));
    if (!ag) {
        return NULL;
    }
    ag->hub = hub;
    if (home_dir && home_dir[0] != '\0') {
        (void)snprintf(ag->home_dir, sizeof(ag->home_dir), "%s", home_dir);
    } else {
        const char *env_home = NULL;
#ifdef _WIN32
        env_home = getenv("USERPROFILE");
#endif
        if (!env_home || env_home[0] == '\0') {
            env_home = getenv("HOME");
        }
        (void)snprintf(ag->home_dir, sizeof(ag->home_dir), "%s", env_home ? env_home : "");
    }
    (void)snprintf(ag->daemon_dir, sizeof(ag->daemon_dir), "%s/.gemini/antigravity/daemon", ag->home_dir);

    pthread_mutex_init(&ag->mu, NULL);
    pthread_mutex_init(&ag->refresh_mu, NULL);
    pthread_mutex_init(&ag->acp_dial_mu, NULL);
    pthread_cond_init(&ag->watch_ref_cv, NULL);
    pthread_mutex_init(&ag->client_mu, NULL);
    pthread_mutex_init(&ag->jobs_mu, NULL);
    pthread_cond_init(&ag->jobs_cv, NULL);
    atomic_init(&ag->stopping, false);
    atomic_init(&ag->available, false);
    atomic_init(&ag->running_count, 0u);

    if (!agy_create_wake_pipe(ag->wake_pipe)) {
        pthread_cond_destroy(&ag->jobs_cv);
        pthread_mutex_destroy(&ag->jobs_mu);
        pthread_mutex_destroy(&ag->client_mu);
        pthread_cond_destroy(&ag->watch_ref_cv);
        pthread_mutex_destroy(&ag->acp_dial_mu);
        pthread_mutex_destroy(&ag->refresh_mu);
        pthread_mutex_destroy(&ag->mu);
        free(ag);
        return NULL;
    }

    /* Restore persisted per-conversation preferences (~/.fastcontrol/antigravity-state.json) */
    agy_state_load(ag);

    /* Fast initial liveness probe + offline DB/CLI availability check (never spawns agy acp) */
    (void)agy_rediscover_daemon(ag, 250);
    return ag;
}

void antigravity_set_daemon_dir(AntigravityManager *ag, const char *daemon_dir) {
    if (!ag || !daemon_dir) {
        return;
    }
    pthread_mutex_lock(&ag->mu);
    (void)snprintf(ag->daemon_dir, sizeof(ag->daemon_dir), "%s", daemon_dir);
    agy_daemon_info_clear(&ag->daemon);
    ag->daemon_valid = false;
    pthread_mutex_unlock(&ag->mu);
    (void)agy_rediscover_daemon(ag, 250);
}

void antigravity_start(AntigravityManager *ag) {
    if (!ag) {
        return;
    }
    pthread_mutex_lock(&ag->mu);
    if (ag->poller_started || atomic_load_explicit(&ag->stopping, memory_order_acquire)) {
        pthread_mutex_unlock(&ag->mu);
        return;
    }
    if (pthread_create(&ag->poller_thread, NULL, agy_poller_thread_main, ag) == 0) {
        ag->poller_started = true;
    }
    pthread_mutex_unlock(&ag->mu);
}

void antigravity_stop(AntigravityManager *ag) {
    if (!ag) {
        return;
    }
    atomic_store_explicit(&ag->stopping, true, memory_order_release);
    atomic_store_explicit(&ag->running_count, 0u, memory_order_release);
    if (ag->hub) {
        hub_wake_waiters(ag->hub);
    }
    agy_wake_signal(ag->wake_pipe[1]);

    pthread_t poller;
    bool join_poller = false;
    AgyWatch **watches_snap = NULL;
    size_t watch_count = 0u;
    AgyAcpClient *abort_clients[2] = { NULL, NULL };

    pthread_mutex_lock(&ag->mu);
    if (ag->poller_started) {
        poller = ag->poller_thread;
        ag->poller_started = false;
        join_poller = true;
    }
    watches_snap = ag->watches;
    watch_count = ag->watch_count;
    ag->watches = NULL;
    ag->watch_count = 0u;
    ag->watch_cap = 0u;
    for (size_t i = 0u; i < 2u; i++) {
        if (ag->acp_slots[i].client) {
            ag->acp_slots[i].in_use++;
            abort_clients[i] = ag->acp_slots[i].client;
        }
    }
    pthread_mutex_unlock(&ag->mu);

    /* Abort in-flight ACP calls while holding slot->in_use so poller cannot UAF them */
    for (size_t i = 0u; i < 2u; i++) {
        if (abort_clients[i]) {
            agy_acp_abort(abort_clients[i]);
            agy_acp_slot_release(ag, i == 1u, abort_clients[i]);
        }
    }

    for (size_t i = 0u; i < watch_count; i++) {
        atomic_store_explicit(&watches_snap[i]->stop, true, memory_order_release);
        agy_wake_signal(watches_snap[i]->wake_pipe[1]);
    }
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < watch_count; i++) {
        watches_snap[i]->refcount--;
        while (watches_snap[i]->refcount > 0) {
            pthread_cond_wait(&ag->watch_ref_cv, &ag->mu);
        }
    }
    pthread_mutex_unlock(&ag->mu);
    for (size_t i = 0u; i < watch_count; i++) {
        agy_watch_destroy(watches_snap[i]);
    }
    free(watches_snap);

    if (join_poller) {
        (void)pthread_join(poller, NULL);
    }

    pthread_mutex_lock(&ag->jobs_mu);
    while (ag->active_jobs > 0) {
        pthread_cond_wait(&ag->jobs_cv, &ag->jobs_mu);
    }
    pthread_mutex_unlock(&ag->jobs_mu);

    agy_acp_stop_all(ag);
}

void antigravity_destroy(AntigravityManager *ag) {
    if (!ag) {
        return;
    }
    antigravity_stop(ag);

    pthread_mutex_lock(&ag->mu);
    agy_daemon_info_clear(&ag->daemon);
    ag->daemon_valid = false;
    free(ag->threads);
    ag->threads = NULL;
    ag->thread_count = 0u;
    agy_str_set_free(ag->subagent_ids, ag->subagent_id_count);
    ag->subagent_ids = NULL;
    ag->subagent_id_count = 0u;
    free(ag->live_subagents);
    ag->live_subagents = NULL;
    ag->live_subagent_count = 0u;
    free(ag->last_list_json);
    ag->last_list_json = NULL;
    ag->last_list_len = 0u;
    free(ag->prev_states);
    ag->prev_states = NULL;
    ag->prev_count = 0u;
    free(ag->models_json);
    ag->models_json = NULL;
    free(ag->model_variants);
    ag->model_variants = NULL;
    ag->model_variant_count = 0u;
    ag->models_len = 0u;
    free(ag->prefs);
    ag->prefs = NULL;
    ag->pref_count = 0u;
    ag->pref_cap = 0u;
    free(ag->last_state_json);
    ag->last_state_json = NULL;
    ag->last_state_len = 0u;
    agy_commands_free(ag->cached_commands, ag->cached_command_count);
    ag->cached_commands = NULL;
    ag->cached_command_count = 0u;
    free(ag->acp_dead_clients);
    ag->acp_dead_clients = NULL;
    ag->acp_dead_count = 0u;
    ag->acp_dead_cap = 0u;
    free(ag->db_children);
    ag->db_children = NULL;
    ag->db_child_count = 0u;
    free(ag->db_top_threads);
    ag->db_top_threads = NULL;
    ag->db_top_count = 0u;
    free(ag->db_sub_counts);
    ag->db_sub_counts = NULL;
    ag->db_sub_count_n = 0u;
    pthread_mutex_unlock(&ag->mu);

    pthread_mutex_lock(&ag->client_mu);
    free(ag->clients);
    ag->clients = NULL;
    ag->client_count = 0u;
    ag->client_cap = 0u;
    pthread_mutex_unlock(&ag->client_mu);

    agy_close_wake_pipe(ag->wake_pipe);
    pthread_cond_destroy(&ag->jobs_cv);
    pthread_mutex_destroy(&ag->jobs_mu);
    pthread_mutex_destroy(&ag->client_mu);
    pthread_cond_destroy(&ag->watch_ref_cv);
    pthread_mutex_destroy(&ag->acp_dial_mu);
    pthread_mutex_destroy(&ag->refresh_mu);
    pthread_mutex_destroy(&ag->mu);
    free(ag);
}

bool antigravity_available(AntigravityManager *ag) {
    if (!ag) {
        return false;
    }
    if (atomic_load_explicit(&ag->available, memory_order_acquire)) {
        return true;
    }
    return agy_recompute_available(ag);
}

size_t antigravity_running_count(const AntigravityManager *ag) {
    if (!ag) {
        return 0u;
    }
    return atomic_load_explicit(&ag->running_count, memory_order_acquire);
}

void antigravity_append_active_sessions(AntigravityManager *ag, yyjson_mut_doc *doc, yyjson_mut_val *arr) {
    if (!ag || !doc || !arr) {
        return;
    }
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->thread_count; i++) {
        const AgyThread *t = &ag->threads[i];
        if (t->subagent) continue;
        if (t->running || t->attention || (t->has_swarm && t->swarm_working > 0)) {
            yyjson_mut_val *o = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, o, "provider", "antigravity");
            yyjson_mut_obj_add_strcpy(doc, o, "id", t->id);
            yyjson_mut_obj_add_strcpy(doc, o, "title", t->title[0] ? t->title : "Antigravity");
            yyjson_mut_obj_add_bool(doc, o, "running", t->running);
            yyjson_mut_obj_add_bool(doc, o, "needsYou", t->attention);
            yyjson_mut_obj_add_bool(doc, o, "hasSwarm", t->has_swarm);
            yyjson_mut_obj_add_bool(doc, o, "swarmActive", t->swarm_active);
            yyjson_mut_obj_add_int(doc, o, "swarmWorking", t->swarm_working);
            yyjson_mut_obj_add_int(doc, o, "swarmTotal", t->swarm_total);
            yyjson_mut_obj_add_sint(doc, o, "updatedAt", t->recency_ms);
            yyjson_mut_arr_add_val(arr, o);
        }
    }
    pthread_mutex_unlock(&ag->mu);
}

void antigravity_send_threads(AntigravityManager *ag, Client *client) {
    if (!ag || !client) {
        return;
    }
    agy_register_client(ag, client);

    pthread_mutex_lock(&ag->mu);
    char *copy = ag->last_list_json ? agy_strdup_n(ag->last_list_json, ag->last_list_len) : NULL;
    size_t len = copy ? ag->last_list_len : 0u;
    pthread_mutex_unlock(&ag->mu);

    if (!copy) {
        agy_refresh_list_sync(ag, true);
        pthread_mutex_lock(&ag->mu);
        copy = ag->last_list_json ? agy_strdup_n(ag->last_list_json, ag->last_list_len) : NULL;
        len = copy ? ag->last_list_len : 0u;
        pthread_mutex_unlock(&ag->mu);
    } else {
        agy_wake_signal(ag->wake_pipe[1]);
    }

    if (copy) {
        (void)agy_push_safe(ag, client, copy, len);
        free(copy);
    } else {
        /* Push empty threads frame cleanly if daemon is currently offline */
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "t", "threads");
            yyjson_mut_obj_add_str(doc, root, "provider", "antigravity");
            yyjson_mut_obj_add_val(doc, root, "threads", yyjson_mut_arr(doc));
            yyjson_mut_obj_add_val(doc, root, "groups", yyjson_mut_arr(doc));
            agy_emit_doc(ag, client, doc);
            yyjson_mut_doc_free(doc);
        }
    }
}

void antigravity_send_models(AntigravityManager *ag, Client *client) {
    if (!ag || !client) {
        return;
    }
    agy_register_client(ag, client);
    (void)agy_spawn_async_op(ag, client, "models", NULL);
}

void antigravity_send_projects(AntigravityManager *ag, Client *client) {
    if (!ag || !client) {
        return;
    }
    agy_send_projects_for(ag, client, "");
}

void antigravity_client_closed(AntigravityManager *ag, Client *client) {
    if (!ag || !client) {
        return;
    }
    pthread_mutex_lock(&ag->client_mu);
    for (size_t i = 0u; i < ag->client_count; i++) {
        if (ag->clients[i] == client) {
            ag->clients[i] = ag->clients[--ag->client_count];
            break;
        }
    }
    pthread_mutex_unlock(&ag->client_mu);

    agy_watch_detach_client(ag, client, NULL);
}

typedef struct AgySubagentRow {
    char id[128];
    char parent_id[128];
    char title[256];
    char preview[256];
    char cwd[PATH_MAX];
    char agent_name[128];
    char agent_state[24];
    char activity[256];
    int64_t recency_ms;
    bool active;
    bool running;
} AgySubagentRow;

static void agy_finalize_subagent_row(
    AgySubagentRow *row,
    const char *raw_title,
    const char *raw_preview,
    const char *raw_agent_name,
    const char *fallback_cwd,
    const char *status_str,
    bool has_waiting,
    bool live_running,
    bool live_waiting,
    bool live_error,
    int64_t now_unix_ms
) {
    char clean_title[256] = "";
    char clean_prev[256] = "";
    char clean_name[128] = "";

    if (raw_title && raw_title[0] != '\0') {
        char *cl = agy_clip_plain(raw_title, 160u);
        if (cl) {
            if (strcasecmp(cl, "New Conversation") != 0) {
                (void)snprintf(clean_title, sizeof(clean_title), "%s", cl);
            }
            free(cl);
        }
    }
    if (raw_preview && raw_preview[0] != '\0') {
        char *cl = agy_clip_plain(raw_preview, 160u);
        if (cl) {
            (void)snprintf(clean_prev, sizeof(clean_prev), "%s", cl);
            free(cl);
        }
    }
    if (raw_agent_name && raw_agent_name[0] != '\0') {
        char *cl = agy_clip_plain(raw_agent_name, 100u);
        if (cl) {
            (void)snprintf(clean_name, sizeof(clean_name), "%s", cl);
            free(cl);
        }
    }

    (void)snprintf(row->agent_name, sizeof(row->agent_name), "%s", clean_name);
    (void)snprintf(row->preview, sizeof(row->preview), "%s", clean_prev);

    if (clean_title[0] != '\0') {
        (void)snprintf(row->title, sizeof(row->title), "%s", clean_title);
    } else if (clean_name[0] != '\0') {
        (void)snprintf(row->title, sizeof(row->title), "%s", clean_name);
    } else if (clean_prev[0] != '\0') {
        (void)snprintf(row->title, sizeof(row->title), "%s", clean_prev);
    } else {
        (void)snprintf(row->title, sizeof(row->title), "Subagent");
    }

    if (row->cwd[0] == '\0' && fallback_cwd && fallback_cwd[0] != '\0') {
        (void)snprintf(row->cwd, sizeof(row->cwd), "%s", fallback_cwd);
    }

    bool db_running = status_str &&
        (strstr(status_str, "RUNNING") != NULL || strstr(status_str, "BUSY") != NULL);
    bool db_waiting = has_waiting || (status_str && strstr(status_str, "WAITING") != NULL);
    bool db_error = status_str &&
        (strstr(status_str, "ERROR") != NULL || strstr(status_str, "FAILED") != NULL);

    row->running = live_running || db_running;
    bool is_waiting = live_waiting || db_waiting;
    bool is_error = live_error || db_error;
    row->active = row->running || (row->recency_ms > 0 && (now_unix_ms - row->recency_ms < 15LL * 60LL * 1000LL));

    if (row->running) {
        (void)snprintf(row->agent_state, sizeof(row->agent_state), "running");
    } else if (is_waiting) {
        (void)snprintf(row->agent_state, sizeof(row->agent_state), "waiting");
    } else if (is_error) {
        (void)snprintf(row->agent_state, sizeof(row->agent_state), "error");
    } else {
        (void)snprintf(row->agent_state, sizeof(row->agent_state), "idle");
    }

    if (row->running) {
        (void)snprintf(row->activity, sizeof(row->activity), "%s",
                       row->preview[0] ? row->preview : "Working");
    } else if (is_waiting) {
        (void)snprintf(row->activity, sizeof(row->activity), "Waiting for input");
    } else {
        (void)snprintf(row->activity, sizeof(row->activity), "%s", row->preview);
    }
}

static yyjson_mut_val *agy_subagent_row_to_json(yyjson_mut_doc *doc, const AgySubagentRow *row) {
    yyjson_mut_val *ao = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, ao, "provider", "antigravity");
    yyjson_mut_obj_add_strcpy(doc, ao, "id", row->id);
    yyjson_mut_obj_add_strcpy(doc, ao, "title", row->title);
    yyjson_mut_obj_add_strcpy(doc, ao, "preview", row->preview);
    yyjson_mut_obj_add_strcpy(doc, ao, "cwd", row->cwd);
    yyjson_mut_obj_add_str(doc, ao, "source", "antigravity");
    yyjson_mut_obj_add_str(doc, ao, "kind", "agent");
    yyjson_mut_obj_add_sint(doc, ao, "recency", row->recency_ms);
    yyjson_mut_obj_add_bool(doc, ao, "active", row->active);
    yyjson_mut_obj_add_bool(doc, ao, "live", true);
    yyjson_mut_obj_add_bool(doc, ao, "running", row->running);
    yyjson_mut_obj_add_bool(doc, ao, "subagent", true);
    yyjson_mut_obj_add_strcpy(doc, ao, "parentId", row->parent_id);
    yyjson_mut_obj_add_strcpy(doc, ao, "agentName", row->agent_name);
    yyjson_mut_obj_add_strcpy(doc, ao, "agentId", row->id);
    yyjson_mut_obj_add_strcpy(doc, ao, "agentState", row->agent_state);
    yyjson_mut_obj_add_strcpy(doc, ao, "activity", row->activity);
    return ao;
}

static void agy_extract_first_workspace_uri(const char *wuris, char *out_cwd, size_t cwd_cap) {
    if (!wuris || wuris[0] != '[' || !out_cwd || cwd_cap == 0u) {
        return;
    }
    yyjson_doc *wdoc = yyjson_read(wuris, strlen(wuris), 0);
    if (!wdoc) {
        return;
    }
    yyjson_val *wr = yyjson_doc_get_root(wdoc);
    if (yyjson_is_arr(wr) && yyjson_arr_size(wr) > 0u) {
        const char *u0 = yyjson_get_str(yyjson_arr_get(wr, 0u));
        if (u0 && u0[0] != '\0') {
            agy_uri_to_path(u0, out_cwd, cwd_cap);
        }
    }
    yyjson_doc_free(wdoc);
}

static void agy_overlay_live_subagent_state(
    AntigravityManager *ag,
    const char *cid,
    char *title_buf,
    size_t title_cap,
    char *prev_buf,
    size_t prev_cap,
    char *cwd_buf,
    size_t cwd_cap,
    int64_t *recency_ms,
    bool *live_running,
    bool *live_waiting,
    bool *live_error
) {
    pthread_mutex_lock(&ag->mu);
    for (size_t i = 0u; i < ag->live_subagent_count; i++) {
        const AgyLiveSubagent *ls = &ag->live_subagents[i];
        if (strcmp(ls->id, cid) != 0) {
            continue;
        }
        if (title_buf && title_buf[0] == '\0' && ls->title[0] != '\0') {
            (void)snprintf(title_buf, title_cap, "%s", ls->title);
        }
        if (prev_buf && prev_buf[0] == '\0' && ls->preview[0] != '\0') {
            (void)snprintf(prev_buf, prev_cap, "%s", ls->preview);
        }
        if (cwd_buf && cwd_buf[0] == '\0' && ls->cwd[0] != '\0') {
            (void)snprintf(cwd_buf, cwd_cap, "%s", ls->cwd);
        }
        if (recency_ms && ls->recency_ms > *recency_ms) {
            *recency_ms = ls->recency_ms;
        }
        if (live_running && ls->running) *live_running = true;
        if (live_waiting && ls->attention) *live_waiting = true;
        if (live_error && ls->has_error) *live_error = true;
        break;
    }
    for (size_t wi = 0u; wi < ag->watch_count; wi++) {
        AgyWatch *w = ag->watches[wi];
        if (strcmp(w->id, cid) != 0) {
            continue;
        }
        pthread_mutex_lock(&w->mu);
        if (w->have_snapshot) {
            if (live_running) *live_running = w->running;
            if (live_waiting) *live_waiting = w->attention;
            if (live_error && w->last_err_msg[0] != '\0') *live_error = true;
            if (prev_buf && prev_buf[0] == '\0' && w->last_assistant_msg[0] != '\0') {
                (void)snprintf(prev_buf, prev_cap, "%s", w->last_assistant_msg);
            }
        }
        pthread_mutex_unlock(&w->mu);
        break;
    }
    pthread_mutex_unlock(&ag->mu);
}

static bool agy_op_is_mutating_control(const char *op) {
    return strcmp(op, "send") == 0 ||
           strcmp(op, "stop") == 0 ||
           strcmp(op, "approve") == 0 ||
           strcmp(op, "answer") == 0 ||
           strcmp(op, "settings") == 0 ||
           strcmp(op, "archive") == 0 ||
           strcmp(op, "unarchive") == 0 ||
           strcmp(op, "rename") == 0 ||
           strcmp(op, "fork") == 0 ||
           strcmp(op, "compact") == 0 ||
           strcmp(op, "wake") == 0;
}

bool antigravity_handle_ws(AntigravityManager *ag, Client *client, const char *op, yyjson_val *root) {
    if (!ag || !client || !op) {
        return false;
    }
    agy_register_client(ag, client);

    const char *id = agy_jstr(root, "id");
    const char *nonce = agy_jstr(root, "nonce");

    /* Subagent control guard: reject mutating/control ops on known subagent IDs */
    if (id[0] != '\0' && agy_op_is_mutating_control(op) && agy_is_subagent_id(ag, id)) {
        agy_send_ack(ag, client, op, id, nonce, false,
                     "Subagent chats are read only. Use the parent chat to direct the agent",
                     NULL, NULL);
        return true;
    }

    if (strcmp(op, "threads") == 0) {
        antigravity_send_threads(ag, client);
        return true;
    }
    if (strcmp(op, "models") == 0) {
        antigravity_send_models(ag, client);
        return true;
    }
    if (strcmp(op, "projects") == 0) {
        agy_send_projects_for(ag, client, "");
        return true;
    }
    if (strcmp(op, "project") == 0) {
        agy_send_projects_for(ag, client, agy_jstr(root, "cwd"));
        return true;
    }
    if (strcmp(op, "group") == 0) {
        yyjson_mut_doc *gdoc = yyjson_mut_doc_new(NULL);
        if (gdoc) {
            yyjson_mut_val *gr = yyjson_mut_obj(gdoc);
            yyjson_mut_doc_set_root(gdoc, gr);
            yyjson_mut_obj_add_str(gdoc, gr, "t", "ack");
            yyjson_mut_obj_add_str(gdoc, gr, "op", "group");
            yyjson_mut_obj_add_str(gdoc, gr, "provider", "antigravity");
            yyjson_mut_obj_add_strcpy(gdoc, gr, "id", id);
            if (nonce[0] != '\0') yyjson_mut_obj_add_strcpy(gdoc, gr, "nonce", nonce);
            yyjson_mut_obj_add_bool(gdoc, gr, "ok", true);
            yyjson_mut_val *tarr = yyjson_mut_arr(gdoc);
            pthread_mutex_lock(&ag->mu);
            for (size_t i = 0u; i < ag->thread_count; i++) {
                char gid[80];
                agy_make_group_id(ag->threads[i].cwd, gid, sizeof(gid));
                if (gid[0] != '\0' && strcmp(gid, id) == 0) {
                    agy_append_thread_json(gdoc, tarr, &ag->threads[i]);
                }
            }
            pthread_mutex_unlock(&ag->mu);
            yyjson_mut_obj_add_val(gdoc, gr, "threads", tarr);
            agy_emit_doc(ag, client, gdoc);
            yyjson_mut_doc_free(gdoc);
        }
        return true;
    }
    if (strcmp(op, "search") == 0) {
        if (!agy_spawn_async_op(ag, client, "search", root)) {
            agy_send_ack(ag, client, "search", id, nonce, false, "Antigravity manager is stopping", NULL, NULL);
        }
        return true;
    }
    if (strcmp(op, "swarm") == 0) {
        if (!agy_spawn_async_op(ag, client, "swarm", root)) {
            agy_send_ack(ag, client, "swarm", id, nonce, false, "Antigravity manager is stopping", NULL, NULL);
        }
        return true;
    }
    if (strcmp(op, "wake") == 0) {
        if (id[0] == '\0') {
            agy_send_ack(ag, client, "wake", id, nonce, false, "Missing conversation id", NULL, NULL);
            return true;
        }
        if (agy_hub_is_live(ag, false)) {
            AgyWatch *w = agy_watch_get_or_create(ag, client, id);
            if (w) {
                agy_wake_signal(w->wake_pipe[1]);
                agy_watch_unref(ag, w);
            }
            agy_send_ack(ag, client, "wake", id, nonce, w != NULL,
                         w ? NULL : "Could not reconnect conversation", NULL, NULL);
        } else {
            if (!agy_spawn_async_op(ag, client, "wake", root)) {
                agy_send_ack(ag, client, "wake", id, nonce, false, "Antigravity manager is stopping", NULL, NULL);
            }
        }
        return true;
    }
    if (strcmp(op, "agents") == 0) {
        yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
        if (adoc) {
            yyjson_mut_val *ar = yyjson_mut_obj(adoc);
            yyjson_mut_doc_set_root(adoc, ar);
            yyjson_mut_obj_add_str(adoc, ar, "t", "ack");
            yyjson_mut_obj_add_str(adoc, ar, "op", "agents");
            yyjson_mut_obj_add_str(adoc, ar, "provider", "antigravity");
            yyjson_mut_obj_add_strcpy(adoc, ar, "id", id);
            if (nonce[0] != '\0') yyjson_mut_obj_add_strcpy(adoc, ar, "nonce", nonce);
            yyjson_mut_obj_add_bool(adoc, ar, "ok", true);
            yyjson_mut_val *aarr = yyjson_mut_arr(adoc);
            if (id[0] != '\0') {
                char parent_cwd[PATH_MAX] = "";
                char db_path[PATH_MAX];
                pthread_mutex_lock(&ag->mu);
                for (size_t i = 0u; i < ag->thread_count; i++) {
                    if (strcmp(ag->threads[i].id, id) == 0) {
                        (void)snprintf(parent_cwd, sizeof(parent_cwd), "%s", ag->threads[i].cwd);
                        break;
                    }
                }
                (void)snprintf(db_path, sizeof(db_path),
                               "%s/.gemini/antigravity/conversation_summaries.db", ag->home_dir);
                pthread_mutex_unlock(&ag->mu);

                char seen_cids[64][128];
                size_t seen_cnt = 0u;
                int64_t now_unix = unix_time_ms();

                sqlite3 *db = NULL;
                if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) == SQLITE_OK && db) {
                    sqlite3_busy_timeout(db, 150);
                    const char *sql =
                        "SELECT conversation_id, title, preview, agent_name, last_modified_time, "
                        "status, workspace_uris, has_waiting_steps "
                        "FROM conversation_summaries "
                        "WHERE parent_conversation_id = ?1 OR spawner_conversation_id = ?1 "
                        "ORDER BY last_modified_time DESC LIMIT 64";
                    sqlite3_stmt *stmt = NULL;
                    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
                        sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
                        while (sqlite3_step(stmt) == SQLITE_ROW && seen_cnt < 64u) {
                            const char *cid = (const char *)sqlite3_column_text(stmt, 0);
                            const char *tt = (const char *)sqlite3_column_text(stmt, 1);
                            const char *pp = (const char *)sqlite3_column_text(stmt, 2);
                            const char *an = (const char *)sqlite3_column_text(stmt, 3);
                            const char *lmt = (const char *)sqlite3_column_text(stmt, 4);
                            const char *st = (const char *)sqlite3_column_text(stmt, 5);
                            const char *wu = (const char *)sqlite3_column_text(stmt, 6);
                            int waiting_col = sqlite3_column_int(stmt, 7);
                            if (!cid || cid[0] == '\0') continue;

                            AgySubagentRow row;
                            memset(&row, 0, sizeof(row));
                            (void)snprintf(row.id, sizeof(row.id), "%s", cid);
                            (void)snprintf(row.parent_id, sizeof(row.parent_id), "%s", id);
                            row.recency_ms = lmt ? agy_parse_rfc3339_ms(lmt) : 0;
                            agy_extract_first_workspace_uri(wu, row.cwd, sizeof(row.cwd));

                            char t_ov[256] = "";
                            char p_ov[256] = "";
                            if (tt && tt[0] != '\0') (void)snprintf(t_ov, sizeof(t_ov), "%s", tt);
                            if (pp && pp[0] != '\0') (void)snprintf(p_ov, sizeof(p_ov), "%s", pp);
                            bool live_run = false;
                            bool live_wait = false;
                            bool live_err = false;
                            agy_overlay_live_subagent_state(
                                ag, cid, t_ov, sizeof(t_ov), p_ov, sizeof(p_ov),
                                row.cwd, sizeof(row.cwd), &row.recency_ms,
                                &live_run, &live_wait, &live_err
                            );
                            agy_finalize_subagent_row(
                                &row, t_ov, p_ov, an, parent_cwd, st,
                                waiting_col != 0, live_run, live_wait, live_err, now_unix
                            );
                            yyjson_mut_arr_add_val(aarr, agy_subagent_row_to_json(adoc, &row));
                            (void)snprintf(seen_cids[seen_cnt++], 128u, "%s", cid);
                        }
                        sqlite3_finalize(stmt);
                    }
                }
                if (db) {
                    sqlite3_close(db);
                }

                /* Include any live subagents for this parent not yet flushed to SQLite */
                AgyLiveSubagent live_extras[64];
                size_t extra_cnt = 0u;
                pthread_mutex_lock(&ag->mu);
                for (size_t i = 0u; i < ag->live_subagent_count && extra_cnt < 64u; i++) {
                    const AgyLiveSubagent *ls = &ag->live_subagents[i];
                    if (strcmp(ls->parent_id, id) != 0) {
                        continue;
                    }
                    bool already = false;
                    for (size_t si = 0u; si < seen_cnt; si++) {
                        if (strcmp(seen_cids[si], ls->id) == 0) {
                            already = true;
                            break;
                        }
                    }
                    if (!already) {
                        live_extras[extra_cnt++] = *ls;
                    }
                }
                pthread_mutex_unlock(&ag->mu);

                for (size_t i = 0u; i < extra_cnt && seen_cnt < 64u; i++) {
                    const AgyLiveSubagent *ls = &live_extras[i];
                    AgySubagentRow row;
                    memset(&row, 0, sizeof(row));
                    (void)snprintf(row.id, sizeof(row.id), "%s", ls->id);
                    (void)snprintf(row.parent_id, sizeof(row.parent_id), "%s", id);
                    (void)snprintf(row.cwd, sizeof(row.cwd), "%s", ls->cwd);
                    row.recency_ms = ls->recency_ms;
                    agy_finalize_subagent_row(
                        &row, ls->title, ls->preview, "", parent_cwd, "",
                        false, ls->running, ls->attention, ls->has_error, now_unix
                    );
                    yyjson_mut_arr_add_val(aarr, agy_subagent_row_to_json(adoc, &row));
                    seen_cnt++;
                }
            }
            yyjson_mut_obj_add_val(adoc, ar, "agents", aarr);
            agy_emit_doc(ag, client, adoc);
            yyjson_mut_doc_free(adoc);
        }
        return true;
    }
    if (strcmp(op, "agentOpen") == 0) {
        if (id[0] == '\0') {
            agy_send_ack(ag, client, "agentOpen", id, nonce, false, "Missing subagent id", NULL, NULL);
            return true;
        }
        const char *parent = agy_jstr(root, "parent");
        char parent_cwd[PATH_MAX] = "";
        char db_path[PATH_MAX];
        pthread_mutex_lock(&ag->mu);
        if (parent[0] != '\0') {
            for (size_t i = 0u; i < ag->thread_count; i++) {
                if (strcmp(ag->threads[i].id, parent) == 0) {
                    (void)snprintf(parent_cwd, sizeof(parent_cwd), "%s", ag->threads[i].cwd);
                    break;
                }
            }
        }
        (void)snprintf(db_path, sizeof(db_path),
                       "%s/.gemini/antigravity/conversation_summaries.db", ag->home_dir);
        pthread_mutex_unlock(&ag->mu);

        AgySubagentRow row;
        memset(&row, 0, sizeof(row));
        (void)snprintf(row.id, sizeof(row.id), "%s", id);
        (void)snprintf(row.parent_id, sizeof(row.parent_id), "%s", parent);

        char t_ov[256] = "";
        char p_ov[256] = "";
        char an_ov[128] = "";
        char st_ov[64] = "";
        bool waiting_col = false;
        bool parent_mismatch = false;

        sqlite3 *db = NULL;
        if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) == SQLITE_OK && db) {
            sqlite3_busy_timeout(db, 150);
            const char *sql =
                "SELECT title, preview, agent_name, last_modified_time, status, "
                "workspace_uris, parent_conversation_id, spawner_conversation_id, has_waiting_steps "
                "FROM conversation_summaries WHERE conversation_id = ?1 LIMIT 1";
            sqlite3_stmt *stmt = NULL;
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
                if (sqlite3_step(stmt) == SQLITE_ROW) {
                    const char *tt = (const char *)sqlite3_column_text(stmt, 0);
                    const char *pp = (const char *)sqlite3_column_text(stmt, 1);
                    const char *an = (const char *)sqlite3_column_text(stmt, 2);
                    const char *lmt = (const char *)sqlite3_column_text(stmt, 3);
                    const char *st = (const char *)sqlite3_column_text(stmt, 4);
                    const char *wu = (const char *)sqlite3_column_text(stmt, 5);
                    const char *pcid = (const char *)sqlite3_column_text(stmt, 6);
                    const char *scid = (const char *)sqlite3_column_text(stmt, 7);
                    waiting_col = (sqlite3_column_int(stmt, 8) != 0);

                    if (parent[0] != '\0') {
                        bool has_owner = (pcid && pcid[0] != '\0') || (scid && scid[0] != '\0');
                        bool match_owner = (pcid && strcmp(pcid, parent) == 0) ||
                                           (scid && strcmp(scid, parent) == 0);
                        if (has_owner && !match_owner) {
                            parent_mismatch = true;
                        }
                    } else if (pcid && pcid[0] != '\0') {
                        (void)snprintf(row.parent_id, sizeof(row.parent_id), "%s", pcid);
                    } else if (scid && scid[0] != '\0') {
                        (void)snprintf(row.parent_id, sizeof(row.parent_id), "%s", scid);
                    }
                    if (tt && tt[0] != '\0') (void)snprintf(t_ov, sizeof(t_ov), "%s", tt);
                    if (pp && pp[0] != '\0') (void)snprintf(p_ov, sizeof(p_ov), "%s", pp);
                    if (an && an[0] != '\0') (void)snprintf(an_ov, sizeof(an_ov), "%s", an);
                    if (st && st[0] != '\0') (void)snprintf(st_ov, sizeof(st_ov), "%s", st);
                    row.recency_ms = lmt ? agy_parse_rfc3339_ms(lmt) : 0;
                    agy_extract_first_workspace_uri(wu, row.cwd, sizeof(row.cwd));
                }
                sqlite3_finalize(stmt);
            }
        }
        if (db) {
            sqlite3_close(db);
        }

        if (parent_mismatch) {
            agy_send_ack(ag, client, "agentOpen", id, nonce, false,
                         "Subagent does not belong to this conversation", NULL, NULL);
            return true;
        }

        bool live_run = false;
        bool live_wait = false;
        bool live_err = false;
        agy_overlay_live_subagent_state(
            ag, id, t_ov, sizeof(t_ov), p_ov, sizeof(p_ov),
            row.cwd, sizeof(row.cwd), &row.recency_ms,
            &live_run, &live_wait, &live_err
        );
        agy_finalize_subagent_row(
            &row, t_ov, p_ov, an_ov, parent_cwd, st_ov,
            waiting_col, live_run, live_wait, live_err, unix_time_ms()
        );

        bool hub_live = agy_hub_is_live(ag, false);
        if (hub_live) {
            AgyWatch *w = agy_watch_get_or_create_ex(ag, client, id, true, row.title, row.cwd);
            if (!w) {
                agy_send_ack(ag, client, "agentOpen", id, nonce, false,
                             "Could not open subagent stream", NULL, NULL);
                return true;
            }
            agy_watch_unref(ag, w);
        } else {
            yyjson_mut_doc *odoc = yyjson_mut_doc_new(NULL);
            if (odoc) {
                yyjson_mut_val *oroot = yyjson_mut_obj(odoc);
                yyjson_mut_doc_set_root(odoc, oroot);
                yyjson_mut_obj_add_strcpy(odoc, oroot, "id", id);
                yyjson_mut_obj_add_strcpy(odoc, oroot, "nonce", nonce);
                yyjson_mut_obj_add_bool(odoc, oroot, "_isSubagent", true);
                yyjson_mut_obj_add_bool(odoc, oroot, "_emitAck", false);
                yyjson_mut_obj_add_strcpy(odoc, oroot, "_title", row.title);
                yyjson_mut_obj_add_strcpy(odoc, oroot, "_cwd", row.cwd);
                size_t olen = 0u;
                char *ojson = yyjson_mut_to_str(odoc, &olen);
                yyjson_mut_doc_free(odoc);
                if (ojson) {
                    yyjson_doc *pdoc = yyjson_read(ojson, olen, 0);
                    free(ojson);
                    if (pdoc) {
                        (void)agy_spawn_async_op(ag, client, "open_offline", yyjson_doc_get_root(pdoc));
                        yyjson_doc_free(pdoc);
                    }
                }
            }
        }

        yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
        if (adoc) {
            yyjson_mut_val *ar = yyjson_mut_obj(adoc);
            yyjson_mut_doc_set_root(adoc, ar);
            yyjson_mut_obj_add_str(adoc, ar, "t", "ack");
            yyjson_mut_obj_add_str(adoc, ar, "op", "agentOpen");
            yyjson_mut_obj_add_str(adoc, ar, "provider", "antigravity");
            yyjson_mut_obj_add_strcpy(adoc, ar, "id", id);
            yyjson_mut_obj_add_strcpy(adoc, ar, "nonce", nonce);
            yyjson_mut_obj_add_bool(adoc, ar, "ok", true);
            yyjson_mut_obj_add_val(adoc, ar, "agent", agy_subagent_row_to_json(adoc, &row));
            agy_emit_doc(ag, client, adoc);
            yyjson_mut_doc_free(adoc);
        }
        return true;
    }
    if (strcmp(op, "open") == 0) {
        if (id[0] == '\0') {
            agy_send_ack(ag, client, "open", id, nonce, false, "Missing conversation id", NULL, NULL);
            return true;
        }
        if (agy_hub_is_live(ag, false)) {
            AgyWatch *w = agy_watch_get_or_create(ag, client, id);
            bool ok_w = (w != NULL);
            if (w) agy_watch_unref(ag, w);
            agy_send_ack(ag, client, "open", id, nonce, ok_w,
                         ok_w ? NULL : "Could not open conversation stream", NULL, NULL);
            return true;
        }
        /* Desktop Hub LS is closed: attach to existing live ACP watch if any, else offline read-only transcript */
        bool has_acp_watch = false;
        pthread_mutex_lock(&ag->mu);
        for (size_t i = 0u; i < ag->watch_count; i++) {
            if (strcmp(ag->watches[i]->id, id) == 0 && ag->watches[i]->watch_mode == AGY_WATCH_ACP) {
                has_acp_watch = true;
                break;
            }
        }
        pthread_mutex_unlock(&ag->mu);
        if (has_acp_watch) {
            AgyWatch *w = agy_watch_get_or_create_mode(ag, client, id, AGY_WATCH_ACP, false, NULL, NULL, NULL);
            bool ok_w = (w != NULL);
            if (w) agy_watch_unref(ag, w);
            agy_send_ack(ag, client, "open", id, nonce, ok_w,
                         ok_w ? NULL : "Could not open conversation", NULL, NULL);
            return true;
        }
        if (!agy_spawn_async_op(ag, client, "open_offline", root)) {
            agy_send_ack(ag, client, "open", id, nonce, false, "Antigravity manager is stopping", NULL, NULL);
        }
        return true;
    }
    if (strcmp(op, "close") == 0) {
        if (id[0] != '\0') {
            agy_watch_detach_client(ag, client, id);
        }
        return true;
    }
    if (strcmp(op, "settings") == 0) {
        const char *model = agy_jstr(root, "model");
        yyjson_val *eff_v = yyjson_obj_get(root, "effort");
        bool has_effort = (eff_v != NULL && yyjson_is_str(eff_v));
        const char *effort = has_effort ? yyjson_get_str(eff_v) : "";
        const char *perm_mode = agy_jstr(root, "permissionMode");
        if (id[0] != '\0' && (model[0] != '\0' || has_effort || perm_mode[0] != '\0')) {
            AgyWatch *target = NULL;
            char inherited_model[128] = "";
            AgyWatchMode tmode = AGY_WATCH_HUB;
            pthread_mutex_lock(&ag->mu);
            for (size_t i = 0u; i < ag->watch_count; i++) {
                if (strcmp(ag->watches[i]->id, id) == 0) {
                    target = ag->watches[i];
                    target->refcount++;
                    break;
                }
            }
            pthread_mutex_unlock(&ag->mu);
            if (target) {
                pthread_mutex_lock(&target->mu);
                tmode = target->watch_mode;
                if (model[0] == '\0' && has_effort && !agy_is_placeholder_model(target->stream_model)) {
                    (void)snprintf(inherited_model, sizeof(inherited_model), "%s", target->stream_model);
                }
                pthread_mutex_unlock(&target->mu);
            }
            agy_pref_update(ag, id, model[0] ? model : inherited_model, effort, has_effort, perm_mode);
            if (target) {
                if (tmode == AGY_WATCH_HUB) {
                    agy_watch_publish(target, false, false);
                    agy_watch_unref(ag, target);
                } else if (tmode == AGY_WATCH_ACP) {
                    agy_watch_unref(ag, target);
                    if (!agy_spawn_async_op(ag, client, "settings_acp", root)) {
                        agy_send_ack(ag, client, "settings", id, nonce, false,
                                     "Antigravity manager is stopping", NULL, NULL);
                    }
                    return true;
                } else {
                    agy_watch_unref(ag, target);
                }
            }
        }
        agy_send_ack(ag, client, "settings", id, nonce, true, NULL, NULL, NULL);
        return true;
    }
    if (strcmp(op, "diff") == 0) {
        const char *key = agy_jstr(root, "key");
        AgyWatch *target = NULL;
        pthread_mutex_lock(&ag->mu);
        for (size_t i = 0u; i < ag->watch_count; i++) {
            if (strcmp(ag->watches[i]->id, id) == 0) {
                target = ag->watches[i];
                target->refcount++;
                break;
            }
        }
        pthread_mutex_unlock(&ag->mu);
        if (target) {
            AgyWatchMode tmode = AGY_WATCH_HUB;
            StrBuf diff_all;
            strbuf_init(&diff_all);
            pthread_mutex_lock(&target->mu);
            tmode = target->watch_mode;
            if (tmode == AGY_WATCH_HUB) {
                AgyMeta meta;
                AgyTurn *turns = NULL;
                size_t tcount = 0u;
                agy_convert_steps_to_view(target, NULL, NULL, NULL, &meta, &turns, &tcount,
                                          NULL, 0u, NULL, 0u, NULL, NULL, 0u, NULL, 0u, NULL);
                pthread_mutex_unlock(&target->mu);
                agy_extract_turns_diff(turns, tcount, key, &diff_all);
                agy_meta_free(&meta);
                for (size_t ti = 0u; ti < tcount; ti++) {
                    agy_turn_free(&turns[ti]);
                }
                free(turns);
            } else if (tmode == AGY_WATCH_ACP) {
                agy_extract_turns_diff(target->acp_live_turns, target->acp_live_turn_count, key, &diff_all);
                if (diff_all.len == 0u) {
                    agy_extract_turns_diff(target->acp_disk_turns, target->acp_disk_turn_count, key, &diff_all);
                }
                pthread_mutex_unlock(&target->mu);
            } else {
                pthread_mutex_unlock(&target->mu);
            }
            agy_watch_unref(ag, target);
            if (tmode != AGY_WATCH_OFFLINE || diff_all.len > 0u) {
                agy_emit_diff_reply(ag, client, id, key, diff_all.data ? diff_all.data : "");
                strbuf_free(&diff_all);
                return true;
            }
            strbuf_free(&diff_all);
        }
        /* Thread is not watched (or offline watch): fetch diff asynchronously */
        if (!agy_spawn_async_op(ag, client, "diff", root)) {
            agy_emit_diff_reply(ag, client, id, key, "");
        }
        return true;
    }
    if (strcmp(op, "more") == 0 || strcmp(op, "send") == 0 || strcmp(op, "new") == 0 ||
        strcmp(op, "stop") == 0 || strcmp(op, "approve") == 0 || strcmp(op, "answer") == 0 ||
        strcmp(op, "rename") == 0 || strcmp(op, "archive") == 0 || strcmp(op, "unarchive") == 0 ||
        strcmp(op, "fork") == 0 || strcmp(op, "compact") == 0) {
        if (!agy_spawn_async_op(ag, client, op, root)) {
            agy_send_ack(ag, client, op, id, nonce, false, "Antigravity manager is stopping", NULL, NULL);
        }
        return true;
    }

    return false;
}

/* --- Test hooks (unit tests only; no network calls) --- */

void agy_test_split_model_effort_slug(
    const char *slug,
    char *out_base,
    size_t base_cap,
    char *out_effort,
    size_t effort_cap
);
void agy_test_parse_model_label(
    const char *label,
    const char *raw_model,
    char *out_base_name,
    size_t name_cap,
    char *out_base_slug,
    size_t slug_cap,
    char *out_effort,
    size_t effort_cap
);
bool agy_test_resolve_catalog_and_steps(
    const char *catalog_json,
    const char *const *step_jsons,
    const int *step_indices,
    size_t step_count,
    const char *home_dir,
    const char *conv_id,
    const char *pref_model,
    const char *pref_effort,
    bool pref_has_effort,
    char *out_model,
    size_t model_cap,
    char *out_effort,
    size_t effort_cap,
    char *out_send_raw,
    size_t send_raw_cap
);

void agy_test_split_model_effort_slug(
    const char *slug,
    char *out_base,
    size_t base_cap,
    char *out_effort,
    size_t effort_cap
) {
    agy_split_model_effort_slug(slug, out_base, base_cap, out_effort, effort_cap);
}

void agy_test_parse_model_label(
    const char *label,
    const char *raw_model,
    char *out_base_name,
    size_t name_cap,
    char *out_base_slug,
    size_t slug_cap,
    char *out_effort,
    size_t effort_cap
) {
    agy_parse_model_label(
        label, raw_model,
        out_base_name, name_cap,
        out_base_slug, slug_cap,
        out_effort, effort_cap
    );
}

bool agy_test_resolve_catalog_and_steps(
    const char *catalog_json,
    const char *const *step_jsons,
    const int *step_indices,
    size_t step_count,
    const char *home_dir,
    const char *conv_id,
    const char *pref_model,
    const char *pref_effort,
    bool pref_has_effort,
    char *out_model,
    size_t model_cap,
    char *out_effort,
    size_t effort_cap,
    char *out_send_raw,
    size_t send_raw_cap
) {
    if (out_model && model_cap > 0u) out_model[0] = '\0';
    if (out_effort && effort_cap > 0u) out_effort[0] = '\0';
    if (out_send_raw && send_raw_cap > 0u) out_send_raw[0] = '\0';

    AntigravityManager *ag = (AntigravityManager *)calloc(1u, sizeof(*ag));
    if (!ag) {
        return false;
    }
    pthread_mutex_init(&ag->mu, NULL);
    if (home_dir) {
        (void)snprintf(ag->home_dir, sizeof(ag->home_dir), "%s", home_dir);
    }

    if (catalog_json && catalog_json[0] != '\0') {
        yyjson_doc *cdoc = yyjson_read(catalog_json, strlen(catalog_json), 0);
        if (cdoc) {
            agy_parse_model_catalog_doc(
                yyjson_doc_get_root(cdoc),
                &ag->model_variants, &ag->model_variant_count,
                NULL, NULL,
                NULL, 0u,
                NULL, 0u
            );
            yyjson_doc_free(cdoc);
        }
    }

    AgyWatch tmp_w;
    memset(&tmp_w, 0, sizeof(tmp_w));
    tmp_w.ag = ag;
    if (conv_id) {
        (void)snprintf(tmp_w.id, sizeof(tmp_w.id), "%s", conv_id);
    }
    for (size_t i = 0u; i < step_count; i++) {
        if (!step_jsons || !step_jsons[i]) {
            continue;
        }
        yyjson_doc *sdoc = yyjson_read(step_jsons[i], strlen(step_jsons[i]), 0);
        if (sdoc) {
            int idx = step_indices ? step_indices[i] : (int)i;
            agy_watch_upsert_step_locked(&tmp_w, idx, yyjson_doc_get_root(sdoc));
            yyjson_doc_free(sdoc);
        }
    }

    AgyMeta meta;
    AgyTurn *turns = NULL;
    size_t tcount = 0u;
    AgyModelHint hint;
    agy_convert_steps_to_view(
        &tmp_w, NULL, NULL, pref_model,
        &meta, &turns, &tcount,
        NULL, 0u, NULL, 0u,
        NULL, NULL, 0u, NULL, 0u,
        &hint
    );

    AgyTxModelCache tx_cache;
    memset(&tx_cache, 0, sizeof(tx_cache));
    agy_resolve_watch_model(
        ag, home_dir ? home_dir : "", "antigravity", conv_id ? conv_id : "",
        pref_model ? pref_model : "", pref_effort ? pref_effort : "", pref_has_effort,
        "", "", &hint, false, &tx_cache,
        meta.model, sizeof(meta.model),
        meta.effort, sizeof(meta.effort)
    );

    if (out_model && model_cap > 0u) {
        (void)snprintf(out_model, model_cap, "%s", meta.model);
    }
    if (out_effort && effort_cap > 0u) {
        (void)snprintf(out_effort, effort_cap, "%s", meta.effort);
    }
    bool send_matched = false;
    if (out_send_raw && send_raw_cap > 0u) {
        send_matched = agy_resolve_outbound_model(
            ag,
            pref_model ? pref_model : "",
            pref_effort ? pref_effort : "",
            pref_has_effort,
            meta.model,
            meta.effort,
            out_send_raw,
            send_raw_cap
        );
    }

    agy_meta_free(&meta);
    for (size_t i = 0u; i < tcount; i++) {
        agy_turn_free(&turns[i]);
    }
    free(turns);
    agy_watch_free_steps(&tmp_w);
    free(ag->model_variants);
    pthread_mutex_destroy(&ag->mu);
    free(ag);
    return send_matched;
}

bool agy_test_resolve_outbound(
    const char *catalog_json,
    const char *pref_model,
    const char *pref_effort,
    bool pref_has_effort,
    const char *watch_model,
    const char *watch_effort,
    char *out_raw,
    size_t out_cap
);

bool agy_test_resolve_outbound(
    const char *catalog_json,
    const char *pref_model,
    const char *pref_effort,
    bool pref_has_effort,
    const char *watch_model,
    const char *watch_effort,
    char *out_raw,
    size_t out_cap
) {
    if (out_raw && out_cap > 0u) out_raw[0] = '\0';
    AntigravityManager *ag = (AntigravityManager *)calloc(1u, sizeof(*ag));
    if (!ag) {
        return false;
    }
    pthread_mutex_init(&ag->mu, NULL);
    if (catalog_json && catalog_json[0] != '\0') {
        yyjson_doc *cdoc = yyjson_read(catalog_json, strlen(catalog_json), 0);
        if (cdoc) {
            agy_parse_model_catalog_doc(
                yyjson_doc_get_root(cdoc),
                &ag->model_variants, &ag->model_variant_count,
                NULL, NULL, NULL, 0u, NULL, 0u
            );
            yyjson_doc_free(cdoc);
        }
    }
    bool ok = agy_resolve_outbound_model(
        ag, pref_model, pref_effort, pref_has_effort,
        watch_model, watch_effort, out_raw, out_cap
    );
    free(ag->model_variants);
    pthread_mutex_destroy(&ag->mu);
    free(ag);
    return ok;
}

bool agy_test_tx_neg_cache_retry(
    const char *catalog_json,
    const char *home_dir,
    const char *conv_id,
    int step_idx,
    const char *exec_raw,
    bool expired_neg,
    char *out_model,
    size_t model_cap,
    char *out_effort,
    size_t effort_cap
);

bool agy_test_tx_neg_cache_retry(
    const char *catalog_json,
    const char *home_dir,
    const char *conv_id,
    int step_idx,
    const char *exec_raw,
    bool expired_neg,
    char *out_model,
    size_t model_cap,
    char *out_effort,
    size_t effort_cap
) {
    if (out_model && model_cap > 0u) out_model[0] = '\0';
    if (out_effort && effort_cap > 0u) out_effort[0] = '\0';
    AntigravityManager *ag = (AntigravityManager *)calloc(1u, sizeof(*ag));
    if (!ag) {
        return false;
    }
    pthread_mutex_init(&ag->mu, NULL);
    if (catalog_json && catalog_json[0] != '\0') {
        yyjson_doc *cdoc = yyjson_read(catalog_json, strlen(catalog_json), 0);
        if (cdoc) {
            agy_parse_model_catalog_doc(
                yyjson_doc_get_root(cdoc),
                &ag->model_variants, &ag->model_variant_count,
                NULL, NULL, NULL, 0u, NULL, 0u
            );
            yyjson_doc_free(cdoc);
        }
    }
    AgyModelHint hint;
    memset(&hint, 0, sizeof(hint));
    (void)snprintf(hint.exec_model, sizeof(hint.exec_model), "%s", exec_raw ? exec_raw : "");
    hint.exec_step = step_idx;
    hint.plan_step = -1;

    AgyTxModelCache cache;
    memset(&cache, 0, sizeof(cache));
    (void)snprintf(cache.raw_model, sizeof(cache.raw_model), "%s", exec_raw ? exec_raw : "");
    cache.step_index = step_idx;
    cache.attempted = true;
    uint64_t now = monotonic_ms();
    cache.attempted_ms = expired_neg ? (now > AGY_TX_MODEL_NEG_TTL_MS ? now - AGY_TX_MODEL_NEG_TTL_MS - 1u : 0u) : now;

    agy_resolve_watch_model(
        ag, home_dir ? home_dir : "", "antigravity", conv_id ? conv_id : "",
        "", "", false, "", "", &hint, false, &cache,
        out_model, model_cap, out_effort, effort_cap
    );
    bool resolved = (out_model && out_model[0] != '\0');
    free(ag->model_variants);
    pthread_mutex_destroy(&ag->mu);
    free(ag);
    return resolved;
}
