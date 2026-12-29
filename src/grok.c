/*
 * fastcontrol: Bare-Metal C17 Grok ACP Interactive & Local Session Provider
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 *
 * Reads ~/.grok/sessions directly (summary.json, updates.jsonl, session_search.sqlite),
 * manages lazy persistent Grok ACP JSON-RPC 2.0 daemons (`grok agent --no-leader stdio`)
 * behind a strict credential guard, and never spawns `grok` when signed out.
 */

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

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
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
#include <sys/types.h>
#include <time.h>
#ifndef _WIN32
#include <dirent.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#define GR_MAX_MEDIA 12u
#define GR_OPEN_WINDOW_TURNS 40u
#define GR_MAX_TEXT_BYTES 65536u
#define GR_MAX_BODY_BYTES 16384u
#define GR_MAX_OPEN_DIFF_BODY 32768u
#define GR_MAX_DIFF_BYTES (256u * 1024u)
#define GR_MAX_IMAGE_BYTES (25u * 1024u * 1024u)
#define GR_MAX_AUDIO_BYTES (128u * 1024u * 1024u)
#define GR_MAX_ACP_LINE_BYTES (4u * 1024u * 1024u)
#define GR_STDERR_CAP 16384u

#define GR_POLL_INTERVAL_MS 3000u
#define GR_IDLE_SESSION_TIMEOUT_MS (12u * 60u * 1000u)
#define GR_DAEMON_IDLE_TIMEOUT_MS (3u * 60u * 1000u)
#define GR_MODELS_CACHE_TTL_MS (5u * 60u * 1000u)
#define GR_CALL_TIMEOUT_MS 30000u
#define GR_FLUSH_INTERVAL_MS 60u

#define GR_ERR_SIGN_IN "Sign In To Grok CLI On This Computer First"

/* --- Forward declarations --- */

typedef struct GrokAcpDaemon GrokAcpDaemon;
typedef struct GrokRun GrokRun;

/* --- Data structures --- */

typedef struct GrokThread {
    char id[128];
    char title[256];
    char preview[256];
    char cwd[PATH_MAX];
    char session_dir[PATH_MAX];
    char model[128];
    char effort[32];
    char branch[128];
    char origin[16];
    int64_t recency_ms;
    int64_t created_ms;
    bool active;
    bool external;
} GrokThread;

typedef struct GrokPref {
    char id[128];
    char model[128];
    char effort[32];
    bool has_effort;
    char permission_mode[32];
    char display_title[256];
    bool archived;
    bool pinned;
} GrokPref;

typedef struct GrokModelInfo {
    char slug[128];
    char name[128];
    char description[512];
    char default_effort[32];
    char efforts[12][32];
    size_t effort_count;
    int64_t ctx_window;
} GrokModelInfo;

typedef struct GrokModelCatalog {
    GrokModelInfo *models;
    size_t count;
    char default_model[128];
    char default_effort[32];
    char default_mode[32];
    bool live_loaded;
    uint64_t updated_ms;
} GrokModelCatalog;

typedef struct GrokWatch {
    Client *client;
    char id[128];
    size_t window;
} GrokWatch;

typedef struct GrokMediaList {
    char *items[GR_MAX_MEDIA];
    size_t count;
} GrokMediaList;

typedef struct GrokItem {
    char id[128];
    char tool_call_id[128];
    char k[24];
    char status[24];
    char *title;
    char *text;
    char *body;
    char *agent_id;
    char *agent_path;
    bool has_exit;
    int exit_code;
    GrokMediaList images;
    GrokMediaList audio;
} GrokItem;

typedef struct GrokTurn {
    char key[32];
    int64_t started_at;
    int64_t duration_ms;
    char status[24];
    char *error;
    bool has_diff;
    GrokItem *items;
    size_t item_count;
    size_t item_cap;
} GrokTurn;

typedef struct GrokParsedSession {
    GrokTurn *turns;
    size_t turn_count;
    size_t turn_cap;
    int64_t last_turn_ms;
} GrokParsedSession;

typedef struct GrokAccum {
    char kind[24];
    StrBuf text;
    GrokMediaList images;
    GrokMediaList audio;
} GrokAccum;

typedef struct GrokPermOpt {
    char id[128];
    char name[256];
    char kind[64];
} GrokPermOpt;

typedef struct GrokQuestionItem {
    char id[128];
    char header[128];
    char *question;
    char **options;
    char **descs;
    char **previews;
    char **opt_ids;
    size_t opt_count;
    bool multi_select;
    bool other;
    bool free_text;
    bool secret;
    bool required;
    char field_type[32];
} GrokQuestionItem;

typedef struct GrokPendingReq {
    char id[128];
    char method[64];
    char kind[24];
    char *title;
    char *body;
    GrokPermOpt *options;
    size_t option_count;
    GrokQuestionItem *questions;
    size_t question_count;
} GrokPendingReq;

typedef struct GrokSlashCmd {
    char name[128];
    char description[512];
    char input_hint[256];
} GrokSlashCmd;

typedef struct GrokDiffEntry {
    char key[128];
    char *diff;
} GrokDiffEntry;

typedef struct GrokAcpPending {
    int64_t id;
    bool done;
    bool transport_err;
    yyjson_doc *resp_doc;
    char err_msg[512];
    struct GrokAcpPending *next;
} GrokAcpPending;

typedef struct GrokAcpServerReq {
    char req_id[128];
    char raw_id_json[128];
    char session_id[128];
    char method[64];
    struct GrokAcpServerReq *next;
} GrokAcpServerReq;

struct GrokAcpDaemon {
    GrokManager *gr;
    bool always_approve;
    pid_t pid;
    int stdin_fd;
    int stdout_fd;
    int stderr_fd;

    pthread_mutex_t write_mu;
    bool stdin_closed;

    pthread_mutex_t mu;
    pthread_cond_t rpc_cv;
    pthread_cond_t exit_cv;
    int refcount;
    int64_t next_id;
    GrokAcpPending *pending_head;
    GrokAcpServerReq *server_reqs;
    bool closing;
    bool closed;
    bool reaping_child;
    bool reader_exited;
    bool supports_resume;
    bool has_auth_cap;
    bool grok_shell;
    char default_auth_method[64];
    char stderr_buf[GR_STDERR_CAP];
    size_t stderr_len;
    uint64_t last_rpc_ms;
    uint64_t idle_since_ms;
    int pending_new;
    size_t attached_runs;
};

struct GrokRun {
    GrokManager *gr;
    GrokAcpDaemon *daemon;
    char id[128];
    char cwd[PATH_MAX];

    pthread_mutex_t mu;
    int refcount;
    bool alive;
    bool running;
    bool cancelled;
    bool loading;
    bool dirty_publish;
    int active_prompts;
    uint64_t last_activity_ms;
    uint64_t unwatched_since_ms;
    uint64_t last_flush_ms;
    int64_t recency_ms;
    int64_t turn_started_ms;
    int live_turn_seq;
    int item_seq;
    char active_turn_key[32];
    char title[256];
    char branch[128];
    char model[128];
    char effort[32];
    char permission_mode[32];
    int64_t ctx_used;
    int64_t ctx_max;
    char last_msg[300];
    char last_err[300];

    GrokParsedSession session;
    char stream_kind[24];
    ssize_t stream_item_idx;

    char **opt_users;
    size_t opt_user_count;
    int opt_images;

    GrokSlashCmd *commands;
    size_t command_count;

    GrokPendingReq *requests;
    size_t request_count;

    GrokDiffEntry *diffs;
    size_t diff_count;
};

struct GrokManager {
    Hub *hub;
    char home_dir[PATH_MAX];
    char grok_home[PATH_MAX];
    bool allow_full_access;

    /* Lock hierarchy: client_mu -> mu -> daemon->mu -> run->mu -> daemon->write_mu */
    pthread_mutex_t client_mu;
    Client **clients;
    size_t client_count;
    size_t client_cap;

    pthread_mutex_t mu;
    pthread_cond_t stop_cv;
    bool stopping;
    bool started;
    pthread_t monitor_tid;
    int active_workers;

    GrokThread *threads;
    size_t thread_count;
    uint64_t last_scan_ms;

    GrokPref *prefs;
    size_t pref_count;
    size_t pref_cap;
    uint64_t last_state_hash;
    size_t last_state_len;
    bool has_last_state_sig;

    GrokWatch *watches;
    size_t watch_count;
    size_t watch_cap;

    GrokAcpDaemon *daemons[2]; /* 0 = default, 1 = always_approve */
    bool daemon_dialing[2];

    GrokRun **runs;
    size_t run_count;
    size_t run_cap;

    GrokModelCatalog catalog;
    pthread_mutex_t models_mu;

    atomic_size_t active_runs;
};

/* --- Small helpers --- */

static char *gr_strdup(const char *s) {
    if (!s) s = "";
    size_t n = strlen(s);
    char *out = (char *)malloc(n + 1u);
    if (!out) return NULL;
    memcpy(out, s, n + 1u);
    return out;
}

static char *gr_clip_utf8(const char *s, size_t max_bytes) {
    if (!s) return gr_strdup("");
    size_t len = strlen(s);
    if (len <= max_bytes) {
        size_t slen = 0u;
        char *san = utf8_sanitize(s, len, &slen);
        return san ? san : gr_strdup("");
    }
    size_t cut = max_bytes;
    while (cut > 0u && (((unsigned char)s[cut]) & 0xC0u) == 0x80u) {
        cut--;
    }
    size_t slen = 0u;
    char *san = utf8_sanitize(s, cut, &slen);
    return san ? san : gr_strdup("");
}

static void gr_set_str(char **slot, const char *val) {
    if (!slot) return;
    free(*slot);
    *slot = val ? gr_strdup(val) : NULL;
}

static void gr_set_clipped(char **slot, const char *val, size_t max_bytes) {
    if (!slot) return;
    free(*slot);
    *slot = val ? gr_clip_utf8(val, max_bytes) : NULL;
}

static bool gr_str_has_non_ws(const char *s) {
    if (!s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (!isspace(*p)) return true;
    }
    return false;
}

static void gr_trim_copy(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src && isspace((unsigned char)*src)) src++;
    size_t len = strlen(src);
    while (len > 0u && isspace((unsigned char)src[len - 1u])) len--;
    if (len >= cap) len = cap - 1u;
    if (len > 0u) memcpy(dst, src, len);
    dst[len] = '\0';
}

static void gr_lower_copy(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    gr_trim_copy(src, dst, cap);
    for (size_t i = 0u; dst[i] != '\0'; i++) {
        dst[i] = (char)tolower((unsigned char)dst[i]);
    }
}

static uint64_t gr_fnv64_bytes(const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0u; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t gr_fnv64(const char *s) {
    if (!s) return 14695981039346656037ULL;
    return gr_fnv64_bytes(s, strlen(s));
}

static void gr_make_group_id(const char *cwd, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) return;
    if (!cwd || cwd[0] == '\0') {
        out[0] = '\0';
        return;
    }
    (void)snprintf(out, out_cap, "grok:%016llx:project", (unsigned long long)gr_fnv64(cwd));
}

static const char *gr_path_basename(const char *cwd) {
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

static const char *gr_jstr(yyjson_val *obj, const char *key) {
    if (!obj || !yyjson_is_obj(obj) || !key) return "";
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_str(v)) return "";
    const char *s = yyjson_get_str(v);
    return s ? s : "";
}

static int64_t gr_jint(yyjson_val *obj, const char *key, int64_t def) {
    if (!obj || !yyjson_is_obj(obj) || !key) return def;
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v) return def;
    if (yyjson_is_sint(v)) return yyjson_get_sint(v);
    if (yyjson_is_uint(v)) return (int64_t)yyjson_get_uint(v);
    if (yyjson_is_real(v)) return (int64_t)yyjson_get_real(v);
    return def;
}

static bool gr_jbool(yyjson_val *obj, const char *key, bool def) {
    if (!obj || !yyjson_is_obj(obj) || !key) return def;
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_bool(v)) return def;
    return yyjson_get_bool(v);
}

static int64_t gr_parse_rfc3339_ms(const char *s) {
    if (!s || strlen(s) < 19u) return 0;
    struct tm t;
    memset(&t, 0, sizeof(t));
    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &hh, &mm, &ss) != 6) {
        return 0;
    }
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = hh;
    t.tm_min = mm;
    t.tm_sec = ss;
    time_t sec = timegm(&t);
    if (sec <= 0) return 0;
    int64_t ms = (int64_t)sec * 1000LL;
    const char *dot = strchr(s + 19, '.');
    if (dot) {
        int frac = 0;
        int mult = 100;
        for (const char *p = dot + 1; *p && isdigit((unsigned char)*p) && mult >= 1; p++) {
            frac += (*p - '0') * mult;
            mult /= 10;
        }
        ms += frac;
    }
    return ms;
}

static char *gr_read_file_bounded(const char *path, size_t max_bytes, size_t *out_len) {
    if (out_len) *out_len = 0u;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz <= 0 || (size_t)sz > max_bytes) {
        fclose(fp);
        return NULL;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t got = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    buf[got] = '\0';
    if (out_len) *out_len = got;
    return buf;
}

/* --- Strict client tracking (prevents use-after-free across async workers) --- */

static void gr_client_register(GrokManager *gr, Client *client) {
    if (!gr || !client) return;
    pthread_mutex_lock(&gr->client_mu);
    bool exists = false;
    for (size_t i = 0u; i < gr->client_count; i++) {
        if (gr->clients[i] == client) {
            exists = true;
            break;
        }
    }
    if (!exists) {
        if (gr->client_count == gr->client_cap) {
            size_t ncap = gr->client_cap > 0u ? gr->client_cap * 2u : 16u;
            Client **g = (Client **)realloc(gr->clients, ncap * sizeof(*g));
            if (g) {
                gr->clients = g;
                gr->client_cap = ncap;
            }
        }
        if (gr->client_count < gr->client_cap) {
            gr->clients[gr->client_count++] = client;
        }
    }
    pthread_mutex_unlock(&gr->client_mu);
}

static void gr_push_safe(GrokManager *gr, Client *client, const char *json, size_t len) {
    if (!gr || !client || !json || len == 0u) return;
    pthread_mutex_lock(&gr->client_mu);
    bool alive = false;
    for (size_t i = 0u; i < gr->client_count; i++) {
        if (gr->clients[i] == client) {
            alive = true;
            break;
        }
    }
    if (alive) {
        (void)client_push(client, json, len);
    }
    pthread_mutex_unlock(&gr->client_mu);
}

static void gr_emit_doc(GrokManager *gr, Client *client, yyjson_mut_doc *doc) {
    if (!gr || !client || !doc) return;
    size_t len = 0u;
    char *s = yyjson_mut_to_str(doc, &len);
    if (s) {
        gr_push_safe(gr, client, s, len);
        free(s);
    }
}

static void gr_send_ack_extra(
    GrokManager *gr,
    Client *client,
    const char *op,
    const char *id,
    const char *nonce,
    bool ok,
    const char *msg,
    const char *extra_key,
    const char *extra_str,
    bool has_queued,
    bool queued
) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *r = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, r);
    yyjson_mut_obj_add_str(doc, r, "t", "ack");
    yyjson_mut_obj_add_str(doc, r, "provider", "grok");
    yyjson_mut_obj_add_strcpy(doc, r, "op", op ? op : "");
    yyjson_mut_obj_add_strcpy(doc, r, "id", id ? id : "");
    if (nonce && nonce[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, r, "nonce", nonce);
    }
    yyjson_mut_obj_add_bool(doc, r, "ok", ok);
    if (msg && msg[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, r, "msg", msg);
    }
    if (extra_key && extra_key[0] != '\0' && extra_str) {
        yyjson_mut_obj_add_strcpy(doc, r, extra_key, extra_str);
    }
    if (has_queued) {
        yyjson_mut_obj_add_bool(doc, r, "queued", queued);
    }
    gr_emit_doc(gr, client, doc);
    yyjson_mut_doc_free(doc);
}

static void gr_send_ack(
    GrokManager *gr,
    Client *client,
    const char *op,
    const char *id,
    const char *nonce,
    bool ok,
    const char *msg
) {
    gr_send_ack_extra(gr, client, op, id, nonce, ok, msg, NULL, NULL, false, false);
}

static void gr_broadcast_event(
    GrokManager *gr,
    const char *id,
    const char *kind,
    const char *title,
    const char *text,
    const char *cwd
) {
    if (!gr || !gr->hub || !id || id[0] == '\0') return;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return;
    yyjson_mut_val *r = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, r);
    yyjson_mut_obj_add_str(doc, r, "t", "event");
    yyjson_mut_obj_add_str(doc, r, "provider", "grok");
    yyjson_mut_obj_add_strcpy(doc, r, "id", id);
    yyjson_mut_obj_add_strcpy(doc, r, "kind", kind ? kind : "");
    yyjson_mut_obj_add_strcpy(doc, r, "title", title ? title : "Grok");
    yyjson_mut_obj_add_strcpy(doc, r, "text", text ? text : "");
    if (cwd && cwd[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, r, "cwd", cwd);
    }
    size_t len = 0u;
    char *s = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (s) {
        hub_broadcast_events(gr->hub, s, len);
        free(s);
    }
}

/* --- Strict auth guard & binary discovery --- */

static bool gr_is_cred_key(const char *k) {
    if (!k || k[0] == '\0') return false;
    return strcasecmp(k, "token") == 0 ||
           strcasecmp(k, "access_token") == 0 ||
           strcasecmp(k, "accessToken") == 0 ||
           strcasecmp(k, "refresh_token") == 0 ||
           strcasecmp(k, "refreshToken") == 0 ||
           strcasecmp(k, "auth_token") == 0 ||
           strcasecmp(k, "authToken") == 0 ||
           strcasecmp(k, "api_key") == 0 ||
           strcasecmp(k, "apiKey") == 0 ||
           strcasecmp(k, "xai_api_key") == 0 ||
           strcasecmp(k, "session_token") == 0 ||
           strcasecmp(k, "sessionToken") == 0 ||
           strcasecmp(k, "cookie") == 0 ||
           strcasecmp(k, "cookies") == 0 ||
           strcasecmp(k, "secret") == 0 ||
           strcasecmp(k, "key") == 0;
}

static bool gr_json_has_nonempty_cred(yyjson_val *val, bool in_cred_key, int depth) {
    if (!val || depth > 6) return false;
    if (yyjson_is_str(val)) {
        return in_cred_key && gr_str_has_non_ws(yyjson_get_str(val));
    }
    if (yyjson_is_obj(val)) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *k = NULL, *v = NULL;
        yyjson_obj_foreach(val, idx, max_i, k, v) {
            const char *ks = yyjson_is_str(k) ? yyjson_get_str(k) : NULL;
            bool match = in_cred_key || gr_is_cred_key(ks);
            if (gr_json_has_nonempty_cred(v, match, depth + 1)) return true;
        }
        return false;
    }
    if (yyjson_is_arr(val)) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *el = NULL;
        yyjson_arr_foreach(val, idx, max_i, el) {
            if (gr_json_has_nonempty_cred(el, in_cred_key, depth + 1)) return true;
        }
        return false;
    }
    return false;
}

/*
 * Unified hard auth guard shared by grok.c and usage.c: returns true ONLY when
 * non-empty GROK_API_KEY / XAI_API_KEY is set OR <grok_home>/auth.json is a valid
 * non-empty JSON object containing a non-whitespace value under a recognized
 * credential key. Rejects {}, metadata-only objects (e.g. {"version":"1","token":null}),
 * whitespace, null, and empty token fields so `grok` is NEVER spawned while signed out.
 */
bool grok_auth_configured(const char *grok_home) {
    if (gr_str_has_non_ws(getenv("GROK_API_KEY")) || gr_str_has_non_ws(getenv("XAI_API_KEY"))) {
        return true;
    }
    if (!grok_home || grok_home[0] == '\0') return false;
    char auth_path[PATH_MAX];
    int pn = snprintf(auth_path, sizeof(auth_path), "%s/auth.json", grok_home);
    if (pn <= 0 || (size_t)pn >= sizeof(auth_path)) return false;

    struct stat st;
    if (stat(auth_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return false;
    }
    size_t len = 0u;
    char *raw = gr_read_file_bounded(auth_path, 1024u * 1024u, &len);
    if (!raw || len == 0u) {
        free(raw);
        return false;
    }
    yyjson_doc *doc = yyjson_read(raw, len, 0);
    free(raw);
    if (!doc) return false;
    yyjson_val *r = yyjson_doc_get_root(doc);
    bool ok = (r && yyjson_is_obj(r) && yyjson_obj_size(r) > 0u &&
               gr_json_has_nonempty_cred(r, false, 0));
    yyjson_doc_free(doc);
    return ok;
}

static bool grok_has_auth(const GrokManager *gr) {
    return grok_auth_configured(gr ? gr->grok_home : NULL);
}

static bool gr_is_regular_exec(const char *path) {
    if (!path || path[0] == '\0') return false;
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

static bool gr_find_in_path(const char *name, char *out, size_t cap) {
    if (!name || name[0] == '\0' || !out || cap == 0u) return false;
    const char *path_env = getenv("PATH");
    if (!path_env || path_env[0] == '\0') return false;
    const char *p = path_env;
#ifdef _WIN32
    static const char *const kExts[] = {"", ".exe", ".cmd", ".bat"};
    while (*p != '\0') {
        const char *sep = strchr(p, ';');
        size_t dlen = sep ? (size_t)(sep - p) : strlen(p);
        while (dlen > 0u && (p[dlen - 1u] == '\\' || p[dlen - 1u] == '/')) dlen--;
        if (dlen > 0u && dlen + strlen(name) + 8u < cap) {
            for (size_t ei = 0u; ei < sizeof(kExts) / sizeof(kExts[0]); ei++) {
                char cand[PATH_MAX];
                int n = snprintf(cand, sizeof(cand), "%.*s\\%s%s", (int)dlen, p, name, kExts[ei]);
                if (n > 0 && (size_t)n < sizeof(cand) && gr_is_regular_exec(cand)) {
                    (void)snprintf(out, cap, "%s", cand);
                    return true;
                }
            }
        }
        if (!sep) break;
        p = sep + 1;
    }
#else
    while (*p != '\0') {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen > 0u && dlen + strlen(name) + 2u < cap) {
            char cand[PATH_MAX];
            int n = snprintf(cand, sizeof(cand), "%.*s/%s", (int)dlen, p, name);
            if (n > 0 && (size_t)n < sizeof(cand) && gr_is_regular_exec(cand)) {
                (void)snprintf(out, cap, "%s", cand);
                return true;
            }
        }
        if (!colon) break;
        p = colon + 1;
    }
#endif
    return false;
}

static bool gr_find_binary(const GrokManager *gr, char *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = '\0';

    const char *env_bin = getenv("GROK_BIN");
    if (gr_str_has_non_ws(env_bin)) {
        if (strchr(env_bin, '/') != NULL
#ifdef _WIN32
            || strchr(env_bin, '\\') != NULL
#endif
        ) {
            if (gr_is_regular_exec(env_bin)) {
                (void)snprintf(out, cap, "%s", env_bin);
                return true;
            }
        } else if (gr_find_in_path(env_bin, out, cap)) {
            return true;
        }
    }
    if (gr_find_in_path("grok", out, cap)) return true;
    if (gr && gr->home_dir[0] != '\0') {
#ifdef _WIN32
        (void)snprintf(out, cap, "%s\\.local\\bin\\grok.exe", gr->home_dir);
        if (gr_is_regular_exec(out)) return true;
        (void)snprintf(out, cap, "%s\\.grok\\bin\\grok.exe", gr->home_dir);
        if (gr_is_regular_exec(out)) return true;
#else
        (void)snprintf(out, cap, "%s/.local/bin/grok", gr->home_dir);
        if (gr_is_regular_exec(out)) return true;
        (void)snprintf(out, cap, "%s/.grok/bin/grok", gr->home_dir);
        if (gr_is_regular_exec(out)) return true;
#endif
    }
    if (gr && gr->grok_home[0] != '\0') {
        (void)snprintf(out, cap, "%s/bin/grok", gr->grok_home);
        if (gr_is_regular_exec(out)) return true;
    }
    static const char *const kPaths[] = {
        "/opt/homebrew/bin/grok",
        "/usr/local/bin/grok",
        "/usr/bin/grok",
    };
    for (size_t i = 0u; i < sizeof(kPaths) / sizeof(kPaths[0]); i++) {
        if (gr_is_regular_exec(kPaths[i])) {
            (void)snprintf(out, cap, "%s", kPaths[i]);
            return true;
        }
    }
    out[0] = '\0';
    return false;
}

/* --- Permission modes & effort helpers --- */

static const char *gr_normalize_permission_mode(const char *raw) {
    if (!raw) return "";
    char low[64];
    gr_lower_copy(raw, low, sizeof(low));
    if (low[0] == '\0') return "";
    if (strcmp(low, "default") == 0 || strcmp(low, "ask") == 0) return "default";
    if (strcmp(low, "acceptedits") == 0 || strcmp(low, "accept-edits") == 0 ||
        strcmp(low, "accept_edits") == 0) {
        return "acceptEdits";
    }
    if (strcmp(low, "auto") == 0 || strcmp(low, "auto-review") == 0 ||
        strcmp(low, "auto_review") == 0) {
        return "auto";
    }
    if (strcmp(low, "plan") == 0) return "plan";
    if (strcmp(low, "bypasspermissions") == 0 || strcmp(low, "bypass-permissions") == 0 ||
        strcmp(low, "bypass_permissions") == 0 || strcmp(low, "full-access") == 0 ||
        strcmp(low, "full_access") == 0 || strcmp(low, "always-approve") == 0 ||
        strcmp(low, "always_approve") == 0 || strcmp(low, "yolo") == 0) {
        return "bypassPermissions";
    }
    return "";
}

static bool gr_valid_permission_mode(const GrokManager *gr, const char *mode) {
    if (!mode || mode[0] == '\0') return false;
    if (strcmp(mode, "default") == 0 || strcmp(mode, "acceptEdits") == 0 ||
        strcmp(mode, "auto") == 0 || strcmp(mode, "plan") == 0) {
        return true;
    }
    if (strcmp(mode, "bypassPermissions") == 0) {
        return gr ? gr->allow_full_access : true;
    }
    return false;
}

static int gr_effort_rank(const char *effort) {
    if (!effort) return 100;
    if (strcasecmp(effort, "minimal") == 0) return 0;
    if (strcasecmp(effort, "low") == 0) return 1;
    if (strcasecmp(effort, "medium") == 0) return 2;
    if (strcasecmp(effort, "high") == 0) return 3;
    if (strcasecmp(effort, "xhigh") == 0) return 4;
    if (strcasecmp(effort, "max") == 0) return 5;
    if (strcasecmp(effort, "ultra") == 0) return 6;
    if (strcasecmp(effort, "persistent") == 0) return 7;
    return 100;
}

static void gr_sort_efforts(char efforts[][32], size_t count) {
    for (size_t i = 1u; i < count; i++) {
        char key[32];
        memcpy(key, efforts[i], sizeof(key));
        int kr = gr_effort_rank(key);
        size_t j = i;
        while (j > 0u && gr_effort_rank(efforts[j - 1u]) > kr) {
            memcpy(efforts[j], efforts[j - 1u], sizeof(key));
            j--;
        }
        memcpy(efforts[j], key, sizeof(key));
    }
}

static bool gr_valid_effort(GrokManager *gr, const char *raw) {
    char low[32];
    gr_lower_copy(raw, low, sizeof(low));
    if (low[0] == '\0') return false;
    if (gr_effort_rank(low) < 100) return true;
    if (!gr) return false;
    bool ok = false;
    pthread_mutex_lock(&gr->mu);
    for (size_t i = 0u; i < gr->catalog.count && !ok; i++) {
        for (size_t j = 0u; j < gr->catalog.models[i].effort_count; j++) {
            if (strcasecmp(gr->catalog.models[i].efforts[j], low) == 0) {
                ok = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&gr->mu);
    return ok;
}

static void gr_add_modes_array(yyjson_mut_doc *doc, yyjson_mut_val *obj, bool allow_full) {
    static const char *const kModes[] = {
        "default", "acceptEdits", "auto", "plan", "bypassPermissions"
    };
    size_t n = allow_full ? 5u : 4u;
    yyjson_mut_val *marr = yyjson_mut_arr(doc);
    for (size_t i = 0u; i < n; i++) {
        yyjson_mut_arr_add_str(doc, marr, kModes[i]);
    }
    yyjson_mut_obj_add_val(doc, obj, "modes", marr);
}

/* --- Persisted state (~/.fastcontrol/grok-state.json) --- */

static GrokPref *gr_find_pref_locked(GrokManager *gr, const char *id) {
    if (!gr || !id || id[0] == '\0') return NULL;
    for (size_t i = 0u; i < gr->pref_count; i++) {
        if (strcmp(gr->prefs[i].id, id) == 0) {
            return &gr->prefs[i];
        }
    }
    return NULL;
}

static GrokPref *gr_upsert_pref_locked(GrokManager *gr, const char *id) {
    if (!gr || !id || id[0] == '\0') return NULL;
    GrokPref *p = gr_find_pref_locked(gr, id);
    if (p) return p;
    if (gr->pref_count == gr->pref_cap) {
        size_t ncap = gr->pref_cap > 0u ? gr->pref_cap * 2u : 16u;
        GrokPref *g = (GrokPref *)realloc(gr->prefs, ncap * sizeof(*gr->prefs));
        if (!g) return NULL;
        gr->prefs = g;
        gr->pref_cap = ncap;
    }
    p = &gr->prefs[gr->pref_count++];
    memset(p, 0, sizeof(*p));
    (void)snprintf(p->id, sizeof(p->id), "%s", id);
    return p;
}

static void gr_state_path(const GrokManager *gr, char *out, size_t out_cap) {
    (void)snprintf(out, out_cap, "%s/.fastcontrol/grok-state.json", gr->home_dir);
}

static void gr_state_load_locked(GrokManager *gr) {
    if (!gr || gr->home_dir[0] == '\0') return;
    char path[PATH_MAX];
    gr_state_path(gr, path, sizeof(path));
    size_t len = 0u;
    char *raw = gr_read_file_bounded(path, 2u * 1024u * 1024u, &len);
    if (!raw) return;
    yyjson_doc *doc = yyjson_read(raw, len, 0);
    free(raw);
    if (!doc) return;

    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *prefs_obj = yyjson_is_obj(root) ? yyjson_obj_get(root, "prefs") : NULL;
    if (prefs_obj && yyjson_is_obj(prefs_obj)) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *k = NULL, *v = NULL;
        yyjson_obj_foreach(prefs_obj, idx, max_i, k, v) {
            if (!yyjson_is_str(k) || !yyjson_is_obj(v)) continue;
            const char *sid = yyjson_get_str(k);
            if (!sid || sid[0] == '\0') continue;
            GrokPref *p = gr_upsert_pref_locked(gr, sid);
            if (!p) break;
            const char *m = gr_jstr(v, "model");
            if (m[0] != '\0') (void)snprintf(p->model, sizeof(p->model), "%s", m);
            if (yyjson_obj_get(v, "effort") != NULL) {
                p->has_effort = true;
                (void)snprintf(p->effort, sizeof(p->effort), "%s", gr_jstr(v, "effort"));
            }
            const char *pm = gr_normalize_permission_mode(gr_jstr(v, "permissionMode"));
            if (pm[0] != '\0') (void)snprintf(p->permission_mode, sizeof(p->permission_mode), "%s", pm);
            const char *dt = gr_jstr(v, "displayTitle");
            if (dt[0] != '\0') (void)snprintf(p->display_title, sizeof(p->display_title), "%s", dt);
            p->archived = gr_jbool(v, "archived", false);
            p->pinned = gr_jbool(v, "pinned", false);
        }
    }
    yyjson_doc_free(doc);
}

static bool gr_state_save_locked(GrokManager *gr) {
    if (!gr || gr->home_dir[0] == '\0') return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *prefs_obj = yyjson_mut_obj(doc);

    for (size_t i = 0u; i < gr->pref_count; i++) {
        const GrokPref *p = &gr->prefs[i];
        if (p->id[0] == '\0') continue;
        bool has_any = (p->model[0] != '\0' || p->has_effort || p->permission_mode[0] != '\0' ||
                        p->display_title[0] != '\0' || p->archived || p->pinned);
        if (!has_any) continue;

        yyjson_mut_val *entry = yyjson_mut_obj(doc);
        if (p->model[0] != '\0') yyjson_mut_obj_add_strcpy(doc, entry, "model", p->model);
        if (p->has_effort) yyjson_mut_obj_add_strcpy(doc, entry, "effort", p->effort);
        if (p->permission_mode[0] != '\0') {
            yyjson_mut_obj_add_strcpy(doc, entry, "permissionMode", p->permission_mode);
        }
        if (p->display_title[0] != '\0') {
            yyjson_mut_obj_add_strcpy(doc, entry, "displayTitle", p->display_title);
        }
        if (p->archived) yyjson_mut_obj_add_bool(doc, entry, "archived", true);
        if (p->pinned) yyjson_mut_obj_add_bool(doc, entry, "pinned", true);
        yyjson_mut_val *key_val = yyjson_mut_strcpy(doc, p->id);
        if (key_val) {
            (void)yyjson_mut_obj_add(prefs_obj, key_val, entry);
        }
    }
    yyjson_mut_obj_add_val(doc, root, "prefs", prefs_obj);

    size_t jlen = 0u;
    char *json = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (!json) return false;

    uint64_t h = gr_fnv64_bytes(json, jlen);
    if (gr->has_last_state_sig && gr->last_state_hash == h && gr->last_state_len == jlen) {
        free(json);
        return true;
    }

    char dir[PATH_MAX];
    (void)snprintf(dir, sizeof(dir), "%s/.fastcontrol", gr->home_dir);
    (void)mkdir(dir, 0700);
    char path[PATH_MAX];
    gr_state_path(gr, path, sizeof(path));
    bool ok = write_file_atomic(path, json, jlen, 0600u);
    free(json);
    if (ok) {
        gr->last_state_hash = h;
        gr->last_state_len = jlen;
        gr->has_last_state_sig = true;
    }
    return ok;
}

/* --- Media extraction, validation, base64, and SSD-hygienic caching --- */

static int gr_hex_val(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

static bool gr_percent_decode(const char *src, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0u) return false;
    size_t out_i = 0u;
    for (size_t i = 0u; src[i] != '\0'; i++) {
        unsigned char b = (unsigned char)src[i];
        if (b == '%') {
            if (src[i + 1u] == '\0' || src[i + 2u] == '\0') {
                dst[0] = '\0';
                return false;
            }
            int hi = gr_hex_val(src[i + 1u]);
            int lo = gr_hex_val(src[i + 2u]);
            if (hi < 0 || lo < 0) {
                dst[0] = '\0';
                return false;
            }
            b = (unsigned char)((hi << 4) | lo);
            if (b == 0u) {
                dst[0] = '\0';
                return false;
            }
            i += 2u;
        }
        if (out_i + 1u >= dst_cap) {
            dst[0] = '\0';
            return false;
        }
        dst[out_i++] = (char)b;
    }
    dst[out_i] = '\0';
    return true;
}

static const char *gr_image_mime_from_magic(const uint8_t *b, size_t n) {
    if (!b || n < 3u) return "";
    if (n >= 8u && b[0] == 0x89u && b[1] == 0x50u && b[2] == 0x4Eu && b[3] == 0x47u &&
        b[4] == 0x0Du && b[5] == 0x0Au && b[6] == 0x1Au && b[7] == 0x0Au) {
        return "image/png";
    }
    if (b[0] == 0xFFu && b[1] == 0xD8u && b[2] == 0xFFu) {
        return "image/jpeg";
    }
    if (n >= 6u && (memcmp(b, "GIF87a", 6u) == 0 || memcmp(b, "GIF89a", 6u) == 0)) {
        return "image/gif";
    }
    if (n >= 12u && memcmp(b, "RIFF", 4u) == 0 && memcmp(b + 8, "WEBP", 4u) == 0) {
        return "image/webp";
    }
    return "";
}

static bool gr_is_valid_image_magic(const uint8_t *b, size_t n) {
    return gr_image_mime_from_magic(b, n)[0] != '\0';
}

static bool gr_is_valid_audio_magic(const uint8_t *b, size_t n) {
    if (!b || n < 4u) return false;
    if (n >= 12u && memcmp(b, "RIFF", 4u) == 0 && memcmp(b + 8, "WAVE", 4u) == 0) return true;
    if (n >= 12u && memcmp(b, "FORM", 4u) == 0 && memcmp(b + 8, "AIFF", 4u) == 0) return true;
    if (memcmp(b, "fLaC", 4u) == 0) return true;
    if (n >= 12u && memcmp(b + 4, "ftyp", 4u) == 0) return true;
    if (memcmp(b, "OggS", 4u) == 0) {
        size_t scan = n < 512u ? n : 512u;
        if (memmem(b, scan, "OpusHead", 8u) != NULL ||
            memmem(b, scan, "\x01vorbis", 7u) != NULL) {
            return true;
        }
    }
    if (memcmp(b, "ID3", 3u) == 0) return true;
    if (b[0] == 0xFFu) {
        if ((b[1] & 0xF6u) == 0xF0u) return true;
        if ((b[1] & 0xE0u) == 0xE0u && (b[1] & 0x06u) != 0u &&
            (b[2] & 0xF0u) != 0xF0u && (b[2] & 0xF0u) != 0u &&
            (b[2] & 0x0Cu) != 0x0Cu) {
            return true;
        }
    }
    return false;
}

static int gr_b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 26);
    if (c >= '0' && c <= '9') return (int)(c - '0' + 52);
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static uint8_t *gr_base64_decode(const char *src, size_t len, size_t max_bytes, size_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!src || len == 0u || len > (max_bytes / 3u + 4u) * 4u + 1024u) return NULL;
    size_t est = (len / 4u) * 3u + 4u;
    if (est > max_bytes + 4u) est = max_bytes + 4u;
    uint8_t *out = (uint8_t *)malloc(est);
    if (!out) return NULL;
    uint32_t accum = 0u;
    int bits = 0;
    size_t pos = 0u;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        if (c == '=') break;
        int v = gr_b64_val(c);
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
            out[pos++] = (uint8_t)((accum >> bits) & 0xFFu);
        }
    }
    if (out_len) *out_len = pos;
    return out;
}

static char *gr_base64_encode(const uint8_t *src, size_t len) {
    static const char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out_len = ((len + 2u) / 3u) * 4u;
    char *out = (char *)malloc(out_len + 1u);
    if (!out) return NULL;
    size_t j = 0u;
    for (size_t i = 0u; i < len; i += 3u) {
        uint32_t v = ((uint32_t)src[i]) << 16;
        if (i + 1u < len) v |= ((uint32_t)src[i + 1u]) << 8;
        if (i + 2u < len) v |= (uint32_t)src[i + 2u];
        out[j++] = kB64[(v >> 18) & 0x3Fu];
        out[j++] = kB64[(v >> 12) & 0x3Fu];
        out[j++] = (i + 1u < len) ? kB64[(v >> 6) & 0x3Fu] : '=';
        out[j++] = (i + 2u < len) ? kB64[v & 0x3Fu] : '=';
    }
    out[j] = '\0';
    return out;
}

static char *gr_cache_media_data(const char *data, const char *home_dir, bool is_audio) {
    if (!data || data[0] == '\0' || !home_dir || home_dir[0] == '\0') return NULL;
    size_t max_bytes = is_audio ? GR_MAX_AUDIO_BYTES : GR_MAX_IMAGE_BYTES;
    const char *b64 = data;
    if (strncmp(b64, "data:", 5u) == 0) {
        const char *comma = strchr(b64, ',');
        if (!comma) return NULL;
        const char *want_pre = is_audio ? "data:audio/" : "data:image/";
        size_t wlen = strlen(want_pre);
        if ((size_t)(comma - b64) < wlen + 7u ||
            strncmp(b64, want_pre, wlen) != 0 ||
            memcmp(comma - 7, ";base64", 7u) != 0) {
            return NULL;
        }
        b64 = comma + 1;
    }

    size_t dec_len = 0u;
    uint8_t *raw = gr_base64_decode(b64, strlen(b64), max_bytes, &dec_len);
    if (!raw || dec_len == 0u) {
        free(raw);
        return NULL;
    }
    bool valid = is_audio ? gr_is_valid_audio_magic(raw, dec_len)
                          : gr_is_valid_image_magic(raw, dec_len);
    if (!valid) {
        free(raw);
        return NULL;
    }

    unsigned char digest[32];
    unsigned int dlen = 0u;
    if (EVP_Digest(raw, dec_len, digest, &dlen, EVP_sha256(), NULL) != 1 || dlen != 32u) {
        free(raw);
        return NULL;
    }
    static const char kHex[] = "0123456789abcdef";
    char hex_s[65];
    for (int i = 0; i < 32; i++) {
        hex_s[i * 2] = kHex[(digest[i] >> 4) & 0x0Fu];
        hex_s[i * 2 + 1] = kHex[digest[i] & 0x0Fu];
    }
    hex_s[64] = '\0';

    char path[PATH_MAX];
    int pn = snprintf(path, sizeof(path), "%s/.fastcontrol/%s/%s",
                      home_dir, is_audio ? "audio" : "images", hex_s);
    if (pn <= 0 || (size_t)pn >= sizeof(path)) {
        free(raw);
        return NULL;
    }

    /* SSD hygiene: ALWAYS stat first and skip rewriting existing non-empty cache file. */
    struct stat st;
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        free(raw);
        return gr_strdup(path);
    }

    char dir_root[PATH_MAX];
    (void)snprintf(dir_root, sizeof(dir_root), "%s/.fastcontrol", home_dir);
    (void)mkdir(dir_root, 0700);
    char dir_sub[PATH_MAX];
    (void)snprintf(dir_sub, sizeof(dir_sub), "%s/.fastcontrol/%s",
                   home_dir, is_audio ? "audio" : "images");
    (void)mkdir(dir_sub, 0700);

    bool ok = write_file_atomic(path, raw, dec_len, 0600u);
    free(raw);
    return ok ? gr_strdup(path) : NULL;
}

static char *gr_resolve_media_content(const char *home_dir, yyjson_val *content_obj, bool is_audio) {
    if (!content_obj || !yyjson_is_obj(content_obj)) return NULL;
    const char *uri = gr_jstr(content_obj, "uri");
    if (uri[0] != '\0') {
        if (strncmp(uri, "http://", 7u) == 0 || strncmp(uri, "https://", 8u) == 0) {
            return gr_strdup(uri);
        }
        if (strncmp(uri, "file://", 7u) == 0) {
            const char *p = uri + 7;
            if (strncmp(p, "localhost/", 10u) == 0) p += 9;
            if (p[0] == '/') {
                struct stat st;
                if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) return gr_strdup(p);
                char decoded[PATH_MAX];
                if (gr_percent_decode(p, decoded, sizeof(decoded)) && decoded[0] == '/') {
                    if (stat(decoded, &st) == 0 && S_ISREG(st.st_mode)) return gr_strdup(decoded);
                }
            }
        } else if (uri[0] == '/') {
            struct stat st;
            if (stat(uri, &st) == 0 && S_ISREG(st.st_mode)) return gr_strdup(uri);
        }
    }
    const char *data = gr_jstr(content_obj, "data");
    if (data[0] != '\0') {
        return gr_cache_media_data(data, home_dir, is_audio);
    }
    return NULL;
}

static void gr_medialist_free(GrokMediaList *ml) {
    if (!ml) return;
    for (size_t i = 0u; i < ml->count; i++) {
        free(ml->items[i]);
        ml->items[i] = NULL;
    }
    ml->count = 0u;
}

static void gr_medialist_add_take(GrokMediaList *ml, char *path) {
    if (!ml || !path || path[0] == '\0') {
        free(path);
        return;
    }
    if (ml->count >= GR_MAX_MEDIA) {
        free(path);
        return;
    }
    for (size_t i = 0u; i < ml->count; i++) {
        if (strcmp(ml->items[i], path) == 0) {
            free(path);
            return;
        }
    }
    ml->items[ml->count++] = path;
}

static void gr_medialist_move(GrokMediaList *dst, GrokMediaList *src) {
    if (!dst || !src) return;
    for (size_t i = 0u; i < src->count; i++) {
        gr_medialist_add_take(dst, src->items[i]);
        src->items[i] = NULL;
    }
    src->count = 0u;
}

/* --- Parsed session & item helpers --- */

static void gr_item_free(GrokItem *it) {
    if (!it) return;
    free(it->title);
    free(it->text);
    free(it->body);
    free(it->agent_id);
    free(it->agent_path);
    gr_medialist_free(&it->images);
    gr_medialist_free(&it->audio);
    memset(it, 0, sizeof(*it));
}

static void gr_parsed_free(GrokParsedSession *ps) {
    if (!ps) return;
    for (size_t ti = 0u; ti < ps->turn_count; ti++) {
        GrokTurn *t = &ps->turns[ti];
        for (size_t ii = 0u; ii < t->item_count; ii++) {
            gr_item_free(&t->items[ii]);
        }
        free(t->items);
        free(t->error);
    }
    free(ps->turns);
    memset(ps, 0, sizeof(*ps));
}

static GrokTurn *gr_parsed_new_turn(GrokParsedSession *ps, int *turn_idx, int *item_idx, int64_t ts_ms) {
    if (ps->turn_count == ps->turn_cap) {
        size_t ncap = ps->turn_cap > 0u ? ps->turn_cap * 2u : 16u;
        GrokTurn *nt = (GrokTurn *)realloc(ps->turns, ncap * sizeof(*nt));
        if (!nt) return NULL;
        ps->turns = nt;
        ps->turn_cap = ncap;
    }
    (*turn_idx)++;
    *item_idx = 0;
    if (ts_ms > 0) ps->last_turn_ms = ts_ms;
    GrokTurn *t = &ps->turns[ps->turn_count++];
    memset(t, 0, sizeof(*t));
    (void)snprintf(t->key, sizeof(t->key), "turn-%d", *turn_idx);
    t->started_at = ps->last_turn_ms;
    (void)snprintf(t->status, sizeof(t->status), "completed");
    return t;
}

static GrokItem *gr_turn_add_item(GrokTurn *t) {
    if (!t) return NULL;
    if (t->item_count == t->item_cap) {
        size_t ncap = t->item_cap > 0u ? t->item_cap * 2u : 8u;
        GrokItem *ni = (GrokItem *)realloc(t->items, ncap * sizeof(*ni));
        if (!ni) return NULL;
        t->items = ni;
        t->item_cap = ncap;
    }
    GrokItem *it = &t->items[t->item_count++];
    memset(it, 0, sizeof(*it));
    return it;
}

static GrokItem *gr_turn_find_tool(GrokTurn *t, const char *tool_call_id) {
    if (!t || !tool_call_id || tool_call_id[0] == '\0') return NULL;
    for (size_t i = t->item_count; i > 0u; i--) {
        GrokItem *it = &t->items[i - 1u];
        if (it->tool_call_id[0] != '\0' && strcmp(it->tool_call_id, tool_call_id) == 0) {
            return it;
        }
    }
    return NULL;
}

static bool gr_accum_has_content(const GrokAccum *acc) {
    return acc->kind[0] != '\0' &&
           (acc->text.len > 0u || acc->images.count > 0u || acc->audio.count > 0u);
}

static void gr_accum_reset(GrokAccum *acc) {
    acc->kind[0] = '\0';
    acc->text.len = 0u;
    if (acc->text.data) acc->text.data[0] = '\0';
    gr_medialist_free(&acc->images);
    gr_medialist_free(&acc->audio);
}

static void gr_flush_accum(GrokTurn *cur_turn, GrokAccum *acc, int turn_idx, int *item_idx) {
    if (!cur_turn || !gr_accum_has_content(acc)) {
        gr_accum_reset(acc);
        return;
    }
    GrokItem *it = gr_turn_add_item(cur_turn);
    if (it) {
        (void)snprintf(it->id, sizeof(it->id), "turn-%d:%s:%d", turn_idx, acc->kind, (*item_idx)++);
        (void)snprintf(it->k, sizeof(it->k), "%s", acc->kind);
        it->text = gr_strdup(acc->text.data ? acc->text.data : "");
        gr_medialist_move(&it->images, &acc->images);
        gr_medialist_move(&it->audio, &acc->audio);
    }
    gr_accum_reset(acc);
}

static void gr_append_prefixed_lines(StrBuf *out, const char *text, char prefix, size_t max_bytes) {
    if (!out || !text || text[0] == '\0' || out->len >= max_bytes) return;
    const char *p = text;
    while (*p != '\0' && out->len < max_bytes) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
        if (out->len + 1u >= max_bytes) break;
        (void)strbuf_append(out, &prefix, 1u);
        size_t take = line_len;
        if (out->len + take + 1u > max_bytes) {
            take = max_bytes > out->len + 1u ? (max_bytes - out->len - 1u) : 0u;
            while (take > 0u && (((unsigned char)p[take]) & 0xC0u) == 0x80u) {
                take--;
            }
        }
        if (take > 0u) (void)strbuf_append(out, p, take);
        (void)strbuf_append(out, "\n", 1u);
        if (!nl) break;
        p = nl + 1;
    }
}

static void gr_append_unified_diff(
    StrBuf *out,
    const char *path,
    const char *old_text,
    const char *new_text,
    size_t max_bytes
) {
    if (!out || out->len >= max_bytes) return;
    const char *display_path = (path && path[0] != '\0') ? path : "file";
    if (out->len > 0u && out->data[out->len - 1u] != '\n') {
        (void)strbuf_append(out, "\n", 1u);
    }
    (void)strbuf_append_str(out, "--- ");
    (void)strbuf_append_str(out, display_path);
    (void)strbuf_append_str(out, "\n+++ ");
    (void)strbuf_append_str(out, display_path);
    (void)strbuf_append_str(out, "\n");
    gr_append_prefixed_lines(out, old_text, '-', max_bytes);
    gr_append_prefixed_lines(out, new_text, '+', max_bytes);
}

static void gr_append_byte_arr_or_str(yyjson_val *val, StrBuf *out, size_t max_bytes) {
    if (!val || !out || out->len >= max_bytes) return;
    if (yyjson_is_str(val)) {
        const char *s = yyjson_get_str(val);
        size_t slen = yyjson_get_len(val);
        if (!s || slen == 0u) return;
        size_t rem = max_bytes - out->len;
        if (slen > rem) {
            slen = rem;
            while (slen > 0u && (((unsigned char)s[slen]) & 0xC0u) == 0x80u) slen--;
        }
        if (slen > 0u) (void)strbuf_append(out, s, slen);
        return;
    }
    if (yyjson_is_arr(val)) {
        size_t count = yyjson_arr_size(val);
        size_t rem = max_bytes - out->len;
        size_t take = count < rem ? count : rem;
        if (take == 0u) return;
        char *tmp = (char *)malloc(take + 1u);
        if (!tmp) return;
        size_t pos = 0u;
        size_t idx = 0u, max_i = 0u;
        yyjson_val *el = NULL;
        yyjson_arr_foreach(val, idx, max_i, el) {
            if (pos >= take) break;
            if (!yyjson_is_int(el)) continue;
            int64_t bv = yyjson_is_sint(el) ? yyjson_get_sint(el) : (int64_t)yyjson_get_uint(el);
            if (bv >= 0 && bv <= 255) tmp[pos++] = (char)(uint8_t)bv;
        }
        tmp[pos] = '\0';
        size_t san_len = 0u;
        char *san = utf8_sanitize(tmp, pos, &san_len);
        free(tmp);
        if (san) {
            if (san_len > rem) san_len = rem;
            if (san_len > 0u) (void)strbuf_append(out, san, san_len);
            free(san);
        }
    }
}

static void gr_extract_raw_output_text(yyjson_val *raw_output, StrBuf *out, size_t max_bytes) {
    if (!raw_output || !out || out->len >= max_bytes) return;
    if (yyjson_is_str(raw_output) || yyjson_is_arr(raw_output)) {
        gr_append_byte_arr_or_str(raw_output, out, max_bytes);
        return;
    }
    if (!yyjson_is_obj(raw_output)) return;

    static const char *const kPreferred[] = {
        "output_for_prompt", "summary", "error", "message", "stderr", "stdout", "output"
    };
    for (size_t i = 0u; i < sizeof(kPreferred) / sizeof(kPreferred[0]); i++) {
        yyjson_val *v = yyjson_obj_get(raw_output, kPreferred[i]);
        if (!v) continue;
        size_t before = out->len;
        gr_append_byte_arr_or_str(v, out, max_bytes);
        if (out->len > before) return;
    }

    size_t idx = 0u, max_i = 0u;
    yyjson_val *k = NULL, *v = NULL;
    yyjson_obj_foreach(raw_output, idx, max_i, k, v) {
        if (!yyjson_is_str(k) || !yyjson_is_str(v)) continue;
        const char *ks = yyjson_get_str(k);
        if (!ks) continue;
        if (strcmp(ks, "type") == 0 || strcmp(ks, "command") == 0 ||
            strcmp(ks, "current_dir") == 0 || strcmp(ks, "description") == 0 ||
            strcmp(ks, "output_file") == 0 || strcmp(ks, "retrieval_hint") == 0 ||
            strcmp(ks, "task_id") == 0 || strcmp(ks, "task_type") == 0 ||
            strcmp(ks, "status") == 0) {
            continue;
        }
        size_t before = out->len;
        gr_append_byte_arr_or_str(v, out, max_bytes);
        if (out->len > before) return;
    }
}

static const char *gr_tool_kind_from_upd(yyjson_val *upd) {
    const char *kind = gr_jstr(upd, "kind");
    if (kind[0] != '\0') return kind;
    yyjson_val *meta = yyjson_obj_get(upd, "_meta");
    yyjson_val *xtool = yyjson_is_obj(meta) ? yyjson_obj_get(meta, "x.ai/tool") : NULL;
    if (yyjson_is_obj(xtool)) return gr_jstr(xtool, "kind");
    return "";
}

static const char *gr_tool_name_from_upd(yyjson_val *upd) {
    const char *nm = gr_jstr(upd, "name");
    if (nm[0] != '\0') return nm;
    yyjson_val *meta = yyjson_obj_get(upd, "_meta");
    yyjson_val *xtool = yyjson_is_obj(meta) ? yyjson_obj_get(meta, "x.ai/tool") : NULL;
    if (xtool && yyjson_is_str(xtool)) return yyjson_get_str(xtool);
    if (xtool && yyjson_is_obj(xtool)) {
        nm = gr_jstr(xtool, "name");
        if (nm[0] == '\0') nm = gr_jstr(xtool, "toolName");
        return nm;
    }
    return "";
}

static const char *gr_map_acp_tool_status(const char *st) {
    if (!st || st[0] == '\0') return "";
    if (strcasecmp(st, "completed") == 0 || strcasecmp(st, "complete") == 0 ||
        strcasecmp(st, "done") == 0 || strcasecmp(st, "success") == 0) {
        return "completed";
    }
    if (strcasecmp(st, "failed") == 0 || strcasecmp(st, "error") == 0 ||
        strcasecmp(st, "cancelled") == 0 || strcasecmp(st, "canceled") == 0) {
        return "failed";
    }
    if (strcasecmp(st, "in_progress") == 0 || strcasecmp(st, "inprogress") == 0 ||
        strcasecmp(st, "pending") == 0 || strcasecmp(st, "running") == 0) {
        return "inProgress";
    }
    return "";
}

static void gr_collect_chunk_block(
    yyjson_val *block,
    const char *home_dir,
    bool collect_media,
    StrBuf *text_out,
    GrokMediaList *imgs_out,
    GrokMediaList *auds_out
) {
    if (!block || !yyjson_is_obj(block)) return;
    const char *ctype = gr_jstr(block, "type");
    if (strcmp(ctype, "image") == 0 || strcmp(ctype, "input_image") == 0 ||
        strcmp(ctype, "local_image") == 0) {
        if (collect_media) {
            char *p = gr_resolve_media_content(home_dir, block, false);
            gr_medialist_add_take(imgs_out, p);
        }
        return;
    }
    if (strcmp(ctype, "audio") == 0) {
        if (collect_media) {
            char *p = gr_resolve_media_content(home_dir, block, true);
            gr_medialist_add_take(auds_out, p);
        }
        return;
    }
    const char *txt = gr_jstr(block, "text");
    if (txt[0] != '\0' && text_out->len < GR_MAX_TEXT_BYTES) {
        size_t slen = strlen(txt);
        size_t rem = GR_MAX_TEXT_BYTES - text_out->len;
        if (slen > rem) {
            slen = rem;
            while (slen > 0u && (((unsigned char)txt[slen]) & 0xC0u) == 0x80u) slen--;
        }
        if (slen > 0u) (void)strbuf_append(text_out, txt, slen);
    }
}

/* Shared tool_call / tool_call_update applicator for both disk and live ACP updates. */
static void gr_apply_tool_obj(
    GrokTurn *cur_turn,
    yyjson_val *upd,
    const char *home_dir,
    bool collect_media,
    const char *turn_key,
    int *item_idx,
    bool default_in_progress,
    StrBuf *out_diff_text,
    char out_tcid[128]
) {
    if (out_tcid) out_tcid[0] = '\0';
    if (!cur_turn || !upd || !yyjson_is_obj(upd)) return;

    const char *su = gr_jstr(upd, "sessionUpdate");
    const char *tcid = gr_jstr(upd, "toolCallId");
    const char *tkind = gr_tool_kind_from_upd(upd);
    const char *tname_meta = gr_tool_name_from_upd(upd);
    const char *tname = gr_jstr(upd, "title");
    if (tname[0] == '\0') tname = tname_meta;
    const char *tstatus = gr_jstr(upd, "status");
    yyjson_val *raw_in = yyjson_obj_get(upd, "rawInput");
    yyjson_val *raw_out = yyjson_obj_get(upd, "rawOutput");
    yyjson_val *content = yyjson_obj_get(upd, "content");

    if (out_tcid && tcid[0] != '\0') {
        (void)snprintf(out_tcid, 128u, "%s", tcid);
    }

    GrokItem *it = gr_turn_find_tool(cur_turn, tcid);
    if (!it) {
        it = gr_turn_add_item(cur_turn);
        if (!it) return;
        if (tcid[0] != '\0') {
            (void)snprintf(it->id, sizeof(it->id), "%s", tcid);
            (void)snprintf(it->tool_call_id, sizeof(it->tool_call_id), "%s", tcid);
        } else {
            (void)snprintf(it->id, sizeof(it->id), "%s:tool:%d", turn_key, (*item_idx)++);
        }
        (void)snprintf(it->k, sizeof(it->k), "tool");
        (void)snprintf(it->status, sizeof(it->status), "%s",
                       default_in_progress ? "inProgress" : "completed");
    }

    bool has_diff_block = false;
    StrBuf content_text;
    StrBuf diff_buf;
    StrBuf diff_paths;
    strbuf_init(&content_text);
    strbuf_init(&diff_buf);
    strbuf_init(&diff_paths);

    if (yyjson_is_arr(content)) {
        size_t ci = 0u, cmax = 0u;
        yyjson_val *cel = NULL;
        yyjson_arr_foreach(content, ci, cmax, cel) {
            if (!yyjson_is_obj(cel)) continue;
            const char *cet = gr_jstr(cel, "type");
            if (strcmp(cet, "diff") == 0) {
                has_diff_block = true;
                const char *dpath = gr_jstr(cel, "path");
                const char *old_txt = gr_jstr(cel, "oldText");
                const char *new_txt = gr_jstr(cel, "newText");
                gr_append_unified_diff(&diff_buf, dpath, old_txt, new_txt, GR_MAX_DIFF_BYTES);
                if (dpath[0] != '\0') {
                    if (diff_paths.len > 0u) (void)strbuf_append(&diff_paths, "\n", 1u);
                    (void)strbuf_append_str(&diff_paths, old_txt[0] == '\0' ? "A " : "M ");
                    (void)strbuf_append_str(&diff_paths, dpath);
                }
            } else if (strcmp(cet, "image") == 0) {
                if (collect_media) {
                    gr_medialist_add_take(&it->images, gr_resolve_media_content(home_dir, cel, false));
                }
            } else if (strcmp(cet, "audio") == 0) {
                if (collect_media) {
                    gr_medialist_add_take(&it->audio, gr_resolve_media_content(home_dir, cel, true));
                }
            } else if (strcmp(cet, "content") == 0) {
                yyjson_val *inner = yyjson_obj_get(cel, "content");
                if (yyjson_is_obj(inner)) {
                    const char *ict = gr_jstr(inner, "type");
                    if (strcmp(ict, "image") == 0) {
                        if (collect_media) {
                            gr_medialist_add_take(&it->images,
                                                  gr_resolve_media_content(home_dir, inner, false));
                        }
                    } else if (strcmp(ict, "audio") == 0) {
                        if (collect_media) {
                            gr_medialist_add_take(&it->audio,
                                                  gr_resolve_media_content(home_dir, inner, true));
                        }
                    } else {
                        const char *txt = gr_jstr(inner, "text");
                        if (txt[0] != '\0' && content_text.len < GR_MAX_BODY_BYTES) {
                            if (content_text.len > 0u) (void)strbuf_append(&content_text, "\n", 1u);
                            size_t rem = GR_MAX_BODY_BYTES - content_text.len;
                            size_t slen = strlen(txt);
                            if (slen > rem) {
                                slen = rem;
                                while (slen > 0u && (((unsigned char)txt[slen]) & 0xC0u) == 0x80u) slen--;
                            }
                            if (slen > 0u) (void)strbuf_append(&content_text, txt, slen);
                        }
                    }
                }
            } else if (strcmp(cet, "text") == 0) {
                const char *txt = gr_jstr(cel, "text");
                if (txt[0] != '\0' && content_text.len < GR_MAX_BODY_BYTES) {
                    if (content_text.len > 0u) (void)strbuf_append(&content_text, "\n", 1u);
                    size_t rem = GR_MAX_BODY_BYTES - content_text.len;
                    size_t slen = strlen(txt);
                    if (slen > rem) {
                        slen = rem;
                        while (slen > 0u && (((unsigned char)txt[slen]) & 0xC0u) == 0x80u) slen--;
                    }
                    if (slen > 0u) (void)strbuf_append(&content_text, txt, slen);
                }
            }
        }
    }

    const char *cmd_in = gr_jstr(raw_in, "command");
    if (cmd_in[0] == '\0') cmd_in = gr_jstr(raw_in, "CommandLine");
    if (cmd_in[0] == '\0') cmd_in = gr_jstr(raw_in, "cmd");

    bool is_agent = (strcasecmp(tname_meta, "spawn_subagent") == 0 ||
                     strcasecmp(tname_meta, "agent") == 0 ||
                     strcasecmp(tname_meta, "invoke_subagent") == 0);
    if (is_agent) {
        (void)snprintf(it->k, sizeof(it->k), "agent");
        const char *desc = gr_jstr(raw_in, "description");
        gr_set_clipped(&it->title, desc[0] ? desc : (tname[0] ? tname : "Subagent"), 240u);
        const char *aid = gr_jstr(raw_out, "child_session_id");
        if (aid[0] == '\0') aid = gr_jstr(raw_out, "childSessionId");
        if (aid[0] == '\0') aid = gr_jstr(raw_out, "subagent_id");
        if (aid[0] == '\0') aid = gr_jstr(raw_out, "subagentId");
        if (aid[0] != '\0') gr_set_str(&it->agent_id, aid);
        const char *stype = gr_jstr(raw_in, "subagent_type");
        if (stype[0] != '\0') gr_set_str(&it->agent_path, stype);
        if (content_text.len > 0u) {
            gr_set_clipped(&it->body, content_text.data, GR_MAX_BODY_BYTES);
        } else if (raw_out) {
            StrBuf ro_buf;
            strbuf_init(&ro_buf);
            gr_extract_raw_output_text(raw_out, &ro_buf, GR_MAX_BODY_BYTES);
            if (ro_buf.len > 0u) gr_set_str(&it->body, ro_buf.data);
            strbuf_free(&ro_buf);
        }
    } else if (has_diff_block || strcmp(tkind, "edit") == 0 || strcmp(tkind, "write") == 0 ||
               strcmp(tkind, "delete") == 0 || strcmp(it->k, "file") == 0) {
        (void)snprintf(it->k, sizeof(it->k), "file");
        cur_turn->has_diff = true;
        if (diff_paths.len > 0u) {
            gr_set_clipped(&it->title, diff_paths.data, 2048u);
        } else if (!it->title || it->title[0] == '\0') {
            const char *fpath = gr_jstr(raw_in, "target_file");
            if (fpath[0] == '\0') fpath = gr_jstr(raw_in, "file_path");
            if (fpath[0] == '\0') fpath = gr_jstr(raw_in, "path");
            gr_set_clipped(&it->title, fpath[0] ? fpath : (tname[0] ? tname : "Edit"), 1024u);
        }
        if (diff_buf.len > 0u) {
            gr_set_str(&it->body, diff_buf.data);
            if (out_diff_text) {
                (void)strbuf_append(out_diff_text, diff_buf.data, diff_buf.len);
            }
        }
    } else if (strcmp(tkind, "execute") == 0 || strcmp(tkind, "command") == 0 ||
               strcmp(tkind, "shell") == 0 || cmd_in[0] != '\0' || strcmp(it->k, "cmd") == 0) {
        (void)snprintf(it->k, sizeof(it->k), "cmd");
        const char *cmd = cmd_in[0] ? cmd_in : gr_jstr(raw_out, "command");
        if (cmd[0] != '\0') {
            gr_set_clipped(&it->title, cmd, 1024u);
        } else if (tname[0] != '\0' && (!it->title || it->title[0] == '\0' ||
                   strcmp(it->title, "run_terminal_command") == 0)) {
            gr_set_clipped(&it->title, tname, 1024u);
        }
        if (yyjson_is_obj(raw_out)) {
            yyjson_val *ec = yyjson_obj_get(raw_out, "exit_code");
            if (!ec) ec = yyjson_obj_get(raw_out, "exitCode");
            if (ec && yyjson_is_int(ec)) {
                it->has_exit = true;
                it->exit_code = (int)yyjson_get_sint(ec);
            }
        }
        if (content_text.len > 0u) {
            gr_set_clipped(&it->body, content_text.data, GR_MAX_BODY_BYTES);
        } else if (raw_out) {
            StrBuf ro_buf;
            strbuf_init(&ro_buf);
            gr_extract_raw_output_text(raw_out, &ro_buf, GR_MAX_BODY_BYTES);
            if (ro_buf.len > 0u) gr_set_str(&it->body, ro_buf.data);
            strbuf_free(&ro_buf);
        }
    } else if (strcmp(tkind, "search") == 0 || strcmp(it->k, "search") == 0) {
        (void)snprintf(it->k, sizeof(it->k), "search");
        const char *pat = gr_jstr(raw_in, "pattern");
        if (pat[0] == '\0') pat = gr_jstr(raw_in, "query");
        if (tname[0] != '\0') {
            gr_set_clipped(&it->title, tname, 1024u);
        } else if (pat[0] != '\0') {
            gr_set_clipped(&it->title, pat, 1024u);
        }
        if (content_text.len > 0u) {
            gr_set_clipped(&it->body, content_text.data, GR_MAX_BODY_BYTES);
        }
    } else {
        if (tname[0] != '\0') {
            gr_set_clipped(&it->title, tname, 1024u);
        } else if (!it->title || it->title[0] == '\0') {
            gr_set_clipped(&it->title, tkind[0] ? tkind : "Tool", 1024u);
        }
        if (content_text.len > 0u) {
            gr_set_clipped(&it->body, content_text.data, GR_MAX_BODY_BYTES);
        } else if (raw_out) {
            StrBuf ro_buf;
            strbuf_init(&ro_buf);
            gr_extract_raw_output_text(raw_out, &ro_buf, GR_MAX_BODY_BYTES);
            if (ro_buf.len > 0u) gr_set_str(&it->body, ro_buf.data);
            strbuf_free(&ro_buf);
        }
    }

    const char *mapped = gr_map_acp_tool_status(tstatus);
    if (mapped[0] != '\0') {
        (void)snprintf(it->status, sizeof(it->status), "%s", mapped);
    } else if (strcmp(su, "tool_call") == 0 && default_in_progress) {
        (void)snprintf(it->status, sizeof(it->status), "inProgress");
    }

    strbuf_free(&content_text);
    strbuf_free(&diff_buf);
    strbuf_free(&diff_paths);
}

static void gr_parse_session_updates(
    const char *session_dir,
    const char *home_dir,
    int64_t default_ms,
    bool collect_media,
    GrokParsedSession *out
) {
    memset(out, 0, sizeof(*out));
    out->last_turn_ms = default_ms;
    if (!session_dir || session_dir[0] == '\0') return;

    char upd_path[PATH_MAX];
    int upn = snprintf(upd_path, sizeof(upd_path), "%s/updates.jsonl", session_dir);
    if (upn <= 0 || (size_t)upn >= sizeof(upd_path)) return;

    FILE *fp = fopen(upd_path, "rb");
    if (!fp) return;

    int turn_idx = 0;
    int item_idx = 0;
    GrokTurn *cur_turn = NULL;

    GrokAccum acc;
    memset(&acc, 0, sizeof(acc));
    strbuf_init(&acc.text);

    char *line = NULL;
    size_t lcap = 0u;
    ssize_t nread;
    while ((nread = getline(&line, &lcap, fp)) > 0) {
        if (nread < 10) continue;
        yyjson_doc *ld = yyjson_read(line, (size_t)nread, 0);
        if (!ld) continue;
        yyjson_val *lr = yyjson_doc_get_root(ld);
        int64_t ts_ms = gr_jint(lr, "timestamp_us", 0) / 1000LL;
        if (ts_ms == 0) ts_ms = gr_jint(lr, "timestamp", 0) * 1000LL;
        yyjson_val *params = yyjson_obj_get(lr, "params");
        yyjson_val *upd = yyjson_obj_get(params, "update");
        const char *su = gr_jstr(upd, "sessionUpdate");

        const char *chunk_kind = NULL;
        if (strcmp(su, "user_message_chunk") == 0) {
            chunk_kind = "user";
        } else if (strcmp(su, "agent_thought_chunk") == 0) {
            chunk_kind = "reasoning";
        } else if (strcmp(su, "agent_message_chunk") == 0) {
            chunk_kind = "assistant";
        }

        if (chunk_kind) {
            yyjson_val *cval = yyjson_obj_get(upd, "content");
            StrBuf chunk_text;
            strbuf_init(&chunk_text);
            GrokMediaList chunk_imgs;
            GrokMediaList chunk_auds;
            memset(&chunk_imgs, 0, sizeof(chunk_imgs));
            memset(&chunk_auds, 0, sizeof(chunk_auds));

            if (yyjson_is_obj(cval)) {
                gr_collect_chunk_block(cval, home_dir, collect_media, &chunk_text, &chunk_imgs, &chunk_auds);
            } else if (yyjson_is_arr(cval)) {
                size_t ci = 0u, cmax = 0u;
                yyjson_val *cel = NULL;
                yyjson_arr_foreach(cval, ci, cmax, cel) {
                    gr_collect_chunk_block(cel, home_dir, collect_media, &chunk_text, &chunk_imgs, &chunk_auds);
                }
            }

            bool has_chunk = (chunk_text.len > 0u || chunk_imgs.count > 0u || chunk_auds.count > 0u);
            if (has_chunk) {
                if (strcmp(chunk_kind, "user") == 0 && strcmp(acc.kind, "user") != 0) {
                    gr_flush_accum(cur_turn, &acc, turn_idx, &item_idx);
                    cur_turn = gr_parsed_new_turn(out, &turn_idx, &item_idx, ts_ms);
                } else if (acc.kind[0] != '\0' && strcmp(acc.kind, chunk_kind) != 0) {
                    gr_flush_accum(cur_turn, &acc, turn_idx, &item_idx);
                }
                if (!cur_turn) {
                    cur_turn = gr_parsed_new_turn(out, &turn_idx, &item_idx, ts_ms);
                }
                (void)snprintf(acc.kind, sizeof(acc.kind), "%s", chunk_kind);
                if (chunk_text.len > 0u && acc.text.len < GR_MAX_TEXT_BYTES) {
                    size_t take = chunk_text.len;
                    size_t rem = GR_MAX_TEXT_BYTES - acc.text.len;
                    if (take > rem) {
                        take = rem;
                        while (take > 0u && (((unsigned char)chunk_text.data[take]) & 0xC0u) == 0x80u) {
                            take--;
                        }
                    }
                    if (take > 0u) (void)strbuf_append(&acc.text, chunk_text.data, take);
                }
                gr_medialist_move(&acc.images, &chunk_imgs);
                gr_medialist_move(&acc.audio, &chunk_auds);
            }
            strbuf_free(&chunk_text);
            gr_medialist_free(&chunk_imgs);
            gr_medialist_free(&chunk_auds);
        } else if (strcmp(su, "tool_call") == 0 || strcmp(su, "tool_call_update") == 0) {
            gr_flush_accum(cur_turn, &acc, turn_idx, &item_idx);
            if (!cur_turn) {
                cur_turn = gr_parsed_new_turn(out, &turn_idx, &item_idx, ts_ms);
            }
            if (cur_turn) {
                gr_apply_tool_obj(cur_turn, upd, home_dir, collect_media,
                                  cur_turn->key, &item_idx, false, NULL, NULL);
            }
        }
        yyjson_doc_free(ld);
    }
    free(line);
    fclose(fp);

    gr_flush_accum(cur_turn, &acc, turn_idx, &item_idx);
    strbuf_free(&acc.text);
    gr_medialist_free(&acc.images);
    gr_medialist_free(&acc.audio);
}

/* --- Active external TUI session detection & takeover --- */

static bool gr_pid_alive(pid_t pid) {
    if (pid <= 0) return false;
    return kill(pid, 0) == 0 || errno == EPERM;
}

static bool gr_find_external_holder(const GrokManager *gr, const char *session_id, pid_t *out_pid) {
    if (out_pid) *out_pid = 0;
    if (!gr || !session_id || session_id[0] == '\0' || gr->grok_home[0] == '\0') return false;

    char path[PATH_MAX];
    int pn = snprintf(path, sizeof(path), "%s/active_sessions.json", gr->grok_home);
    if (pn <= 0 || (size_t)pn >= sizeof(path)) return false;

    size_t len = 0u;
    char *raw = gr_read_file_bounded(path, 262144u, &len);
    if (!raw) return false;
    yyjson_doc *doc = yyjson_read(raw, len, 0);
    free(raw);
    if (!doc) return false;

    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *rows = yyjson_is_arr(root) ? root
                     : (yyjson_is_obj(root) ? yyjson_obj_get(root, "sessions") : NULL);
    bool found = false;
    pid_t found_pid = 0;
    if (rows && yyjson_is_arr(rows)) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *row = NULL;
        yyjson_arr_foreach(rows, idx, max_i, row) {
            if (!yyjson_is_obj(row)) continue;
            const char *sid = gr_jstr(row, "session_id");
            if (sid[0] == '\0') sid = gr_jstr(row, "sessionId");
            if (strcmp(sid, session_id) != 0) continue;
            pid_t pid = (pid_t)gr_jint(row, "pid", 0);
            if (pid > 0 && pid != getpid() && gr_pid_alive(pid)) {
                found = true;
                found_pid = pid;
            }
        }
    }
    yyjson_doc_free(doc);
    if (found && out_pid) *out_pid = found_pid;
    return found;
}

static bool gr_release_external(GrokManager *gr, const char *session_id,
                                char *err_buf, size_t err_cap) {
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';
    pid_t pid = 0;
    if (!gr_find_external_holder(gr, session_id, &pid)) {
        return true;
    }
    if (pid <= 0 || pid == getpid()) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Could Not Close The Terminal Session");
        return false;
    }
    if (kill(pid, SIGTERM) != 0 && errno != ESRCH) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Could Not Close The Terminal Session");
        return false;
    }
    uint64_t deadline = monotonic_ms() + 5000u;
    for (;;) {
        if (!gr_find_external_holder(gr, session_id, NULL)) {
            return true;
        }
        pthread_mutex_lock(&gr->mu);
        bool stopping = gr->stopping;
        pthread_mutex_unlock(&gr->mu);
        if (stopping) {
            if (err_buf) (void)snprintf(err_buf, err_cap, "Relay Is Shutting Down");
            return false;
        }
        if (monotonic_ms() >= deadline) {
            if (err_buf) {
                (void)snprintf(err_buf, err_cap, "The Terminal Session Is Still Closing. Try Again");
            }
            return false;
        }
        struct timespec ts = {0, 50L * 1000L * 1000L};
        nanosleep(&ts, NULL);
    }
}

/* --- Models cache (~/.grok/models_cache.json & config.toml) --- */

static void gr_catalog_free(GrokModelCatalog *cat) {
    if (!cat) return;
    free(cat->models);
    memset(cat, 0, sizeof(*cat));
}

static void gr_model_add_effort(GrokModelInfo *m, const char *raw) {
    char low[32];
    gr_lower_copy(raw, low, sizeof(low));
    if (low[0] == '\0' || m->effort_count >= 12u) return;
    for (size_t i = 0u; i < m->effort_count; i++) {
        if (strcmp(m->efforts[i], low) == 0) return;
    }
    (void)snprintf(m->efforts[m->effort_count++], sizeof(m->efforts[0]), "%s", low);
}

static void gr_parse_config_toml(const char *grok_home, char def_model[128],
                                 char def_effort[32], char def_mode[32]) {
    def_model[0] = '\0';
    def_effort[0] = '\0';
    def_mode[0] = '\0';
    if (!grok_home || grok_home[0] == '\0') return;
    char path[PATH_MAX];
    int pn = snprintf(path, sizeof(path), "%s/config.toml", grok_home);
    if (pn <= 0 || (size_t)pn >= sizeof(path)) return;
    size_t len = 0u;
    char *raw = gr_read_file_bounded(path, 262144u, &len);
    if (!raw) return;

    char section[64] = {0};
    char fallback_mode[32] = {0};
    char *saveptr = NULL;
    for (char *line = strtok_r(raw, "\n", &saveptr); line != NULL; line = strtok_r(NULL, "\n", &saveptr)) {
        /* Strip # comments outside quotes */
        bool in_dq = false, in_sq = false, esc = false;
        for (char *p = line; *p != '\0'; p++) {
            if (esc) { esc = false; continue; }
            if (in_dq) {
                if (*p == '\\') esc = true;
                else if (*p == '"') in_dq = false;
            } else if (in_sq) {
                if (*p == '\'') in_sq = false;
            } else {
                if (*p == '"') in_dq = true;
                else if (*p == '\'') in_sq = true;
                else if (*p == '#') { *p = '\0'; break; }
            }
        }
        char trimmed[512];
        gr_trim_copy(line, trimmed, sizeof(trimmed));
        size_t tlen = strlen(trimmed);
        if (tlen == 0u) continue;
        if (trimmed[0] == '[' && trimmed[tlen - 1u] == ']') {
            size_t start = (tlen >= 4u && trimmed[1] == '[' && trimmed[tlen - 2u] == ']') ? 2u : 1u;
            size_t end = tlen - start;
            if (end > start) {
                trimmed[end] = '\0';
                gr_trim_copy(trimmed + start, section, sizeof(section));
            }
            continue;
        }
        char *eq = strchr(trimmed, '=');
        if (!eq || eq == trimmed) continue;
        *eq = '\0';
        char key[128], val[256];
        gr_trim_copy(trimmed, key, sizeof(key));
        gr_trim_copy(eq + 1, val, sizeof(val));
        size_t vlen = strlen(val);
        if (vlen >= 2u && ((val[0] == '"' && val[vlen - 1u] == '"') ||
                           (val[0] == '\'' && val[vlen - 1u] == '\''))) {
            val[vlen - 1u] = '\0';
            memmove(val, val + 1, vlen - 1u);
        }
        char full_key[200];
        if (section[0] != '\0') {
            (void)snprintf(full_key, sizeof(full_key), "%s.%s", section, key);
        } else {
            (void)snprintf(full_key, sizeof(full_key), "%s", key);
        }
        if (strcmp(full_key, "models.default") == 0) {
            (void)snprintf(def_model, 128u, "%s", val);
        } else if (strcmp(full_key, "models.default_reasoning_effort") == 0) {
            gr_lower_copy(val, def_effort, 32u);
        } else if (strcmp(full_key, "ui.permission_mode") == 0) {
            const char *nm = gr_normalize_permission_mode(val);
            if (nm[0] != '\0') (void)snprintf(def_mode, 32u, "%s", nm);
        } else if (strcmp(full_key, "ui.approval_mode") == 0) {
            const char *nm = gr_normalize_permission_mode(val);
            if (nm[0] != '\0') (void)snprintf(fallback_mode, sizeof(fallback_mode), "%s", nm);
        }
    }
    if (def_mode[0] == '\0' && fallback_mode[0] != '\0') {
        (void)snprintf(def_mode, 32u, "%s", fallback_mode);
    }
    free(raw);
}

static bool gr_parse_one_model_val(yyjson_val *item, const char *map_key, GrokModelInfo *out) {
    memset(out, 0, sizeof(*out));
    if (!item || !yyjson_is_obj(item)) return false;
    if (gr_jbool(item, "disabled", false) || gr_jbool(item, "hidden", false)) return false;

    yyjson_val *m = yyjson_obj_get(item, "info");
    if (m && yyjson_is_obj(m)) {
        if (gr_jbool(m, "disabled", false) || gr_jbool(m, "hidden", false)) return false;
    } else {
        m = item;
    }

    const char *slug = gr_jstr(m, "modelId");
    if (slug[0] == '\0') slug = gr_jstr(m, "id");
    if (slug[0] == '\0') slug = gr_jstr(m, "model_id");
    if (slug[0] == '\0') slug = gr_jstr(m, "slug");
    if (slug[0] == '\0') slug = gr_jstr(m, "model");
    if (slug[0] == '\0' && map_key) slug = map_key;
    gr_trim_copy(slug, out->slug, sizeof(out->slug));
    if (out->slug[0] == '\0') return false;

    const char *name = gr_jstr(m, "displayName");
    if (name[0] == '\0') name = gr_jstr(m, "display_name");
    if (name[0] == '\0') name = gr_jstr(m, "name");
    gr_trim_copy(name[0] ? name : out->slug, out->name, sizeof(out->name));
    gr_trim_copy(gr_jstr(m, "description"), out->description, sizeof(out->description));

    yyjson_val *meta = yyjson_obj_get(m, "_meta");
    static const char *const kEffortKeys[] = {
        "reasoningEfforts", "supported_reasoning_efforts", "supportedReasoningEfforts",
        "supported_reasoning_levels", "reasoning_efforts", "efforts"
    };
    yyjson_val *earr = NULL;
    for (size_t k = 0u; k < sizeof(kEffortKeys) / sizeof(kEffortKeys[0]) && !earr; k++) {
        yyjson_val *cand = yyjson_obj_get(m, kEffortKeys[k]);
        if (cand && yyjson_is_arr(cand) && yyjson_arr_size(cand) > 0u) earr = cand;
    }
    if (!earr && meta && yyjson_is_obj(meta)) {
        for (size_t k = 0u; k < sizeof(kEffortKeys) / sizeof(kEffortKeys[0]) && !earr; k++) {
            yyjson_val *cand = yyjson_obj_get(meta, kEffortKeys[k]);
            if (cand && yyjson_is_arr(cand) && yyjson_arr_size(cand) > 0u) earr = cand;
        }
    }

    char flagged_def[32] = {0};
    if (earr) {
        size_t ei = 0u, emax = 0u;
        yyjson_val *el = NULL;
        yyjson_arr_foreach(earr, ei, emax, el) {
            if (yyjson_is_str(el)) {
                gr_model_add_effort(out, yyjson_get_str(el));
            } else if (yyjson_is_obj(el)) {
                const char *ev = gr_jstr(el, "value");
                if (ev[0] == '\0') ev = gr_jstr(el, "effort");
                if (ev[0] == '\0') ev = gr_jstr(el, "id");
                if (ev[0] == '\0') ev = gr_jstr(el, "name");
                gr_model_add_effort(out, ev);
                if (gr_jbool(el, "default", false) && ev[0] != '\0' && flagged_def[0] == '\0') {
                    gr_lower_copy(ev, flagged_def, sizeof(flagged_def));
                }
            }
        }
    }
    if (out->effort_count == 0u &&
        (gr_jbool(m, "supportsReasoningEffort", false) ||
         (meta && gr_jbool(meta, "supportsReasoningEffort", false)))) {
        static const char *const kStd[] = {"minimal", "low", "medium", "high", "xhigh"};
        for (size_t i = 0u; i < 5u; i++) gr_model_add_effort(out, kStd[i]);
    }
    gr_sort_efforts(out->efforts, out->effort_count);

    const char *def_e = gr_jstr(m, "defaultReasoningEffort");
    if (def_e[0] == '\0') def_e = gr_jstr(m, "default_reasoning_effort");
    if (def_e[0] == '\0') def_e = gr_jstr(m, "defaultEffort");
    if (def_e[0] == '\0') def_e = gr_jstr(m, "reasoningEffort");
    if (def_e[0] == '\0') def_e = gr_jstr(m, "reasoning_effort");
    if (def_e[0] == '\0' && meta) def_e = gr_jstr(meta, "reasoningEffort");
    if (def_e[0] == '\0') def_e = flagged_def;
    gr_lower_copy(def_e, out->default_effort, sizeof(out->default_effort));
    if (out->default_effort[0] == '\0' && out->effort_count > 0u) {
        for (size_t i = 0u; i < out->effort_count; i++) {
            if (strcmp(out->efforts[i], "high") == 0) {
                (void)snprintf(out->default_effort, sizeof(out->default_effort), "high");
                break;
            }
        }
        if (out->default_effort[0] == '\0') {
            (void)snprintf(out->default_effort, sizeof(out->default_effort), "%s", out->efforts[0]);
        }
    }

    int64_t cw = gr_jint(m, "totalContextTokens", 0);
    if (cw == 0) cw = gr_jint(m, "contextWindow", 0);
    if (cw == 0) cw = gr_jint(m, "context_window", 0);
    if (cw == 0 && meta) cw = gr_jint(meta, "totalContextTokens", 0);
    out->ctx_window = cw;
    return true;
}

static void gr_catalog_append_from_container(GrokModelCatalog *cat, yyjson_val *container) {
    if (!cat || !container) return;
    if (yyjson_is_arr(container)) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *el = NULL;
        yyjson_arr_foreach(container, idx, max_i, el) {
            GrokModelInfo info;
            if (!gr_parse_one_model_val(el, NULL, &info)) continue;
            bool dup = false;
            for (size_t j = 0u; j < cat->count; j++) {
                if (strcmp(cat->models[j].slug, info.slug) == 0) { dup = true; break; }
            }
            if (dup) continue;
            GrokModelInfo *g = (GrokModelInfo *)realloc(cat->models, (cat->count + 1u) * sizeof(*g));
            if (!g) break;
            cat->models = g;
            cat->models[cat->count++] = info;
        }
    } else if (yyjson_is_obj(container)) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *k = NULL, *v = NULL;
        yyjson_obj_foreach(container, idx, max_i, k, v) {
            const char *ks = yyjson_is_str(k) ? yyjson_get_str(k) : NULL;
            GrokModelInfo info;
            if (!gr_parse_one_model_val(v, ks, &info)) continue;
            bool dup = false;
            for (size_t j = 0u; j < cat->count; j++) {
                if (strcmp(cat->models[j].slug, info.slug) == 0) { dup = true; break; }
            }
            if (dup) continue;
            GrokModelInfo *g = (GrokModelInfo *)realloc(cat->models, (cat->count + 1u) * sizeof(*g));
            if (!g) break;
            cat->models = g;
            cat->models[cat->count++] = info;
        }
    }
}

static void gr_read_models_cache(const GrokManager *gr, GrokModelCatalog *out) {
    memset(out, 0, sizeof(*out));
    if (!gr || gr->grok_home[0] == '\0') return;
    gr_parse_config_toml(gr->grok_home, out->default_model, out->default_effort, out->default_mode);
    if (out->default_mode[0] == '\0') (void)snprintf(out->default_mode, sizeof(out->default_mode), "default");

    char path[PATH_MAX];
    int pn = snprintf(path, sizeof(path), "%s/models_cache.json", gr->grok_home);
    if (pn <= 0 || (size_t)pn >= sizeof(path)) return;
    size_t len = 0u;
    char *raw = gr_read_file_bounded(path, 2u * 1024u * 1024u, &len);
    if (!raw) return;
    yyjson_doc *doc = yyjson_read(raw, len, 0);
    free(raw);
    if (!doc) return;

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_arr(root)) {
        gr_catalog_append_from_container(out, root);
    } else if (yyjson_is_obj(root)) {
        yyjson_val *c = yyjson_obj_get(root, "models");
        if (!c) c = yyjson_obj_get(root, "availableModels");
        if (!c) c = yyjson_obj_get(root, "data");
        if (c) gr_catalog_append_from_container(out, c);
    }
    yyjson_doc_free(doc);
    if (out->default_model[0] == '\0' && out->count > 0u) {
        (void)snprintf(out->default_model, sizeof(out->default_model), "%s", out->models[0].slug);
    }
    if (out->default_effort[0] == '\0' && out->count > 0u) {
        for (size_t i = 0u; i < out->count; i++) {
            if (strcmp(out->models[i].slug, out->default_model) == 0 &&
                out->models[i].default_effort[0] != '\0') {
                (void)snprintf(out->default_effort, sizeof(out->default_effort), "%s",
                               out->models[i].default_effort);
                break;
            }
        }
        if (out->default_effort[0] == '\0' && out->models[0].default_effort[0] != '\0') {
            (void)snprintf(out->default_effort, sizeof(out->default_effort), "%s",
                           out->models[0].default_effort);
        }
    }
}

static void gr_catalog_merge_into(GrokModelCatalog *dst, const GrokModelCatalog *src, bool mark_live) {
    if (!dst || !src) return;
    if (src->count > 0u) {
        GrokModelInfo *merged = (GrokModelInfo *)calloc(src->count, sizeof(*merged));
        if (merged) {
            for (size_t i = 0u; i < src->count; i++) {
                merged[i] = src->models[i];
                for (size_t j = 0u; j < dst->count; j++) {
                    if (strcmp(dst->models[j].slug, merged[i].slug) != 0) continue;
                    if (merged[i].description[0] == '\0' && dst->models[j].description[0] != '\0') {
                        (void)snprintf(merged[i].description, sizeof(merged[i].description), "%s",
                                       dst->models[j].description);
                    }
                    if (merged[i].effort_count == 0u && dst->models[j].effort_count > 0u) {
                        merged[i].effort_count = dst->models[j].effort_count;
                        memcpy(merged[i].efforts, dst->models[j].efforts, sizeof(merged[i].efforts));
                    }
                    if (merged[i].default_effort[0] == '\0' && dst->models[j].default_effort[0] != '\0') {
                        (void)snprintf(merged[i].default_effort, sizeof(merged[i].default_effort), "%s",
                                       dst->models[j].default_effort);
                    }
                    break;
                }
            }
            free(dst->models);
            dst->models = merged;
            dst->count = src->count;
            if (mark_live) {
                dst->live_loaded = true;
                dst->updated_ms = monotonic_ms();
            }
        }
    }
    if (src->default_model[0] != '\0') {
        (void)snprintf(dst->default_model, sizeof(dst->default_model), "%s", src->default_model);
    }
    if (src->default_effort[0] != '\0') {
        (void)snprintf(dst->default_effort, sizeof(dst->default_effort), "%s", src->default_effort);
    }
    if (src->default_mode[0] != '\0') {
        (void)snprintf(dst->default_mode, sizeof(dst->default_mode), "%s", src->default_mode);
    } else if (dst->default_mode[0] == '\0') {
        (void)snprintf(dst->default_mode, sizeof(dst->default_mode), "default");
    }
}

static void gr_update_catalog_from_models_val(GrokManager *gr, yyjson_val *ms_val) {
    if (!gr || !ms_val || !yyjson_is_obj(ms_val)) return;
    yyjson_val *inner = yyjson_obj_get(ms_val, "result");
    if (inner && yyjson_is_obj(inner)) ms_val = inner;

    GrokModelCatalog parsed;
    memset(&parsed, 0, sizeof(parsed));
    const char *cur_m = gr_jstr(ms_val, "currentModelId");
    if (cur_m[0] != '\0') (void)snprintf(parsed.default_model, sizeof(parsed.default_model), "%s", cur_m);
    yyjson_val *avail = yyjson_obj_get(ms_val, "availableModels");
    if (!avail) avail = yyjson_obj_get(ms_val, "models");
    if (avail) gr_catalog_append_from_container(&parsed, avail);

    if (parsed.count > 0u || parsed.default_model[0] != '\0') {
        pthread_mutex_lock(&gr->mu);
        gr_catalog_merge_into(&gr->catalog, &parsed, parsed.count > 0u);
        pthread_mutex_unlock(&gr->mu);
    }
    gr_catalog_free(&parsed);
}

static void gr_emit_models_frame(GrokManager *gr, Client *client, const char *err_msg) {
    GrokModelCatalog disk_cat;
    gr_read_models_cache(gr, &disk_cat);

    GrokModelCatalog out_cat;
    memset(&out_cat, 0, sizeof(out_cat));
    pthread_mutex_lock(&gr->mu);
    if (gr->catalog.count > 0u) {
        gr_catalog_merge_into(&out_cat, &disk_cat, false);
        gr_catalog_merge_into(&out_cat, &gr->catalog, false);
    } else {
        gr_catalog_merge_into(&out_cat, &disk_cat, false);
    }
    bool allow_full = gr->allow_full_access;
    pthread_mutex_unlock(&gr->mu);
    gr_catalog_free(&disk_cat);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        gr_catalog_free(&out_cat);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "models");
    yyjson_mut_obj_add_str(doc, root, "provider", "grok");
    yyjson_mut_obj_add_bool(doc, root, "allowFullAccess", allow_full);
    gr_add_modes_array(doc, root, allow_full);

    yyjson_mut_val *marr = yyjson_mut_arr(doc);
    if (out_cat.count > 0u) {
        for (size_t i = 0u; i < out_cat.count; i++) {
            const GrokModelInfo *m = &out_cat.models[i];
            yyjson_mut_val *mo = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, mo, "slug", m->slug);
            yyjson_mut_obj_add_strcpy(doc, mo, "name", m->name[0] ? m->name : m->slug);
            if (m->description[0] != '\0') {
                yyjson_mut_obj_add_strcpy(doc, mo, "description", m->description);
            }
            if (m->default_effort[0] != '\0') {
                yyjson_mut_obj_add_strcpy(doc, mo, "defaultEffort", m->default_effort);
            }
            if (m->effort_count > 0u) {
                yyjson_mut_val *earr = yyjson_mut_arr(doc);
                for (size_t ei = 0u; ei < m->effort_count; ei++) {
                    yyjson_mut_arr_add_strcpy(doc, earr, m->efforts[ei]);
                }
                yyjson_mut_obj_add_val(doc, mo, "efforts", earr);
            }
            yyjson_mut_arr_add_val(marr, mo);
        }
    } else {
        static const struct { const char *slug; const char *name; } kFallback[] = {
            {"grok-4.7", "Grok 4.7"},
            {"grok-4.5", "Grok 4.5"},
            {"grok-4", "Grok 4"},
        };
        static const char *const kEffs[] = {"minimal", "low", "medium", "high", "xhigh"};
        for (size_t i = 0u; i < sizeof(kFallback) / sizeof(kFallback[0]); i++) {
            yyjson_mut_val *mo = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, mo, "slug", kFallback[i].slug);
            yyjson_mut_obj_add_str(doc, mo, "name", kFallback[i].name);
            yyjson_mut_obj_add_str(doc, mo, "defaultEffort", "high");
            yyjson_mut_val *earr = yyjson_mut_arr(doc);
            for (size_t ei = 0u; ei < 5u; ei++) yyjson_mut_arr_add_str(doc, earr, kEffs[ei]);
            yyjson_mut_obj_add_val(doc, mo, "efforts", earr);
            yyjson_mut_arr_add_val(marr, mo);
        }
    }
    yyjson_mut_obj_add_val(doc, root, "models", marr);

    const char *def_m = out_cat.default_model[0] ? out_cat.default_model : "grok-4.7";
    const char *def_e = out_cat.default_effort[0] ? out_cat.default_effort : "high";
    const char *def_pm = gr_valid_permission_mode(gr, out_cat.default_mode) ? out_cat.default_mode : "default";
    yyjson_mut_val *def = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, def, "model", def_m);
    yyjson_mut_obj_add_strcpy(doc, def, "effort", def_e);
    yyjson_mut_obj_add_strcpy(doc, def, "mode", def_pm);
    yyjson_mut_obj_add_val(doc, root, "default", def);

    if (err_msg && err_msg[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "error", err_msg);
    }
    gr_emit_doc(gr, client, doc);
    yyjson_mut_doc_free(doc);
    gr_catalog_free(&out_cat);
}

/* --- Pending request & Run lifecycle helpers --- */

static void gr_question_free(GrokQuestionItem *q) {
    if (!q) return;
    free(q->question);
    for (size_t i = 0u; i < q->opt_count; i++) {
        free(q->options ? q->options[i] : NULL);
        free(q->descs ? q->descs[i] : NULL);
        free(q->previews ? q->previews[i] : NULL);
        free(q->opt_ids ? q->opt_ids[i] : NULL);
    }
    free(q->options);
    free(q->descs);
    free(q->previews);
    free(q->opt_ids);
    memset(q, 0, sizeof(*q));
}

static void gr_pending_req_free(GrokPendingReq *req) {
    if (!req) return;
    free(req->title);
    free(req->body);
    free(req->options);
    for (size_t i = 0u; i < req->question_count; i++) {
        gr_question_free(&req->questions[i]);
    }
    free(req->questions);
    memset(req, 0, sizeof(*req));
}

static void gr_daemon_ref(GrokAcpDaemon *d) {
    if (!d) return;
    pthread_mutex_lock(&d->mu);
    d->refcount++;
    pthread_mutex_unlock(&d->mu);
}

static void gr_daemon_unref(GrokAcpDaemon *d) {
    if (!d) return;
    pthread_mutex_lock(&d->mu);
    d->refcount--;
    bool destroy = (d->refcount == 0);
    pthread_mutex_unlock(&d->mu);
    if (!destroy) return;

    GrokAcpPending *p = d->pending_head;
    while (p) {
        GrokAcpPending *next = p->next;
        if (p->resp_doc) yyjson_doc_free(p->resp_doc);
        free(p);
        p = next;
    }
    GrokAcpServerReq *sr = d->server_reqs;
    while (sr) {
        GrokAcpServerReq *next = sr->next;
        free(sr);
        sr = next;
    }
    pthread_cond_destroy(&d->exit_cv);
    pthread_cond_destroy(&d->rpc_cv);
    pthread_mutex_destroy(&d->mu);
    pthread_mutex_destroy(&d->write_mu);
    free(d);
}

static void gr_run_ref(GrokRun *run) {
    if (!run) return;
    pthread_mutex_lock(&run->mu);
    run->refcount++;
    pthread_mutex_unlock(&run->mu);
}

static void gr_run_unref(GrokRun *run) {
    if (!run) return;
    pthread_mutex_lock(&run->mu);
    run->refcount--;
    bool destroy = (run->refcount == 0);
    pthread_mutex_unlock(&run->mu);
    if (!destroy) return;

    if (run->daemon) gr_daemon_unref(run->daemon);
    gr_parsed_free(&run->session);
    for (size_t i = 0u; i < run->opt_user_count; i++) free(run->opt_users[i]);
    free(run->opt_users);
    free(run->commands);
    for (size_t i = 0u; i < run->request_count; i++) gr_pending_req_free(&run->requests[i]);
    free(run->requests);
    for (size_t i = 0u; i < run->diff_count; i++) free(run->diffs[i].diff);
    free(run->diffs);
    pthread_mutex_destroy(&run->mu);
    free(run);
}

static GrokRun *gr_find_run_ref(GrokManager *gr, const char *id) {
    if (!gr || !id || id[0] == '\0') return NULL;
    GrokRun *found = NULL;
    pthread_mutex_lock(&gr->mu);
    for (size_t i = 0u; i < gr->run_count; i++) {
        if (strcmp(gr->runs[i]->id, id) == 0) {
            found = gr->runs[i];
            gr_run_ref(found);
            break;
        }
    }
    pthread_mutex_unlock(&gr->mu);
    return found;
}

static void gr_run_set_diff_locked(GrokRun *run, const char *key, const char *diff_text) {
    if (!run || !key || key[0] == '\0' || !diff_text || diff_text[0] == '\0') return;
    for (size_t i = 0u; i < run->diff_count; i++) {
        if (strcmp(run->diffs[i].key, key) == 0) {
            gr_set_clipped(&run->diffs[i].diff, diff_text, GR_MAX_DIFF_BYTES);
            return;
        }
    }
    GrokDiffEntry *g = (GrokDiffEntry *)realloc(run->diffs, (run->diff_count + 1u) * sizeof(*g));
    if (!g) return;
    run->diffs = g;
    GrokDiffEntry *e = &run->diffs[run->diff_count++];
    memset(e, 0, sizeof(*e));
    (void)snprintf(e->key, sizeof(e->key), "%s", key);
    e->diff = gr_clip_utf8(diff_text, GR_MAX_DIFF_BYTES);
}

static void gr_run_append_turn_diff_locked(GrokRun *run, const char *turn_key, const char *diff_text) {
    if (!run || !turn_key || turn_key[0] == '\0' || !diff_text || diff_text[0] == '\0') return;
    for (size_t i = 0u; i < run->diff_count; i++) {
        if (strcmp(run->diffs[i].key, turn_key) == 0) {
            if (run->diffs[i].diff && strstr(run->diffs[i].diff, diff_text) != NULL) return;
            StrBuf b;
            strbuf_init(&b);
            if (run->diffs[i].diff) {
                (void)strbuf_append_str(&b, run->diffs[i].diff);
                if (b.len > 0u && b.data[b.len - 1u] != '\n') (void)strbuf_append(&b, "\n", 1u);
            }
            (void)strbuf_append_str(&b, diff_text);
            gr_set_clipped(&run->diffs[i].diff, b.data ? b.data : "", GR_MAX_DIFF_BYTES);
            strbuf_free(&b);
            return;
        }
    }
    gr_run_set_diff_locked(run, turn_key, diff_text);
}

static void gr_run_set_running_transition(GrokRun *run, bool now_running) {
    if (!run || !run->gr) return;
    GrokManager *gr = run->gr;
    if (now_running) {
        atomic_fetch_add_explicit(&gr->active_runs, 1u, memory_order_relaxed);
    } else {
        size_t prev = atomic_load_explicit(&gr->active_runs, memory_order_relaxed);
        while (prev > 0u && !atomic_compare_exchange_weak_explicit(
                &gr->active_runs, &prev, prev - 1u,
                memory_order_relaxed, memory_order_relaxed)) {
        }
    }
    if (gr->hub) {
        hub_notify_activity(gr->hub);
    }
}

/* --- Watch tracking --- */

static bool gr_has_watchers_locked(const GrokManager *gr, const char *id) {
    if (!gr) return false;
    for (size_t i = 0u; i < gr->watch_count; i++) {
        if (!id || id[0] == '\0' || strcmp(gr->watches[i].id, id) == 0) {
            return true;
        }
    }
    return false;
}

static void gr_watch_add(GrokManager *gr, Client *client, const char *id, bool is_more) {
    if (!gr || !client || !id || id[0] == '\0') return;
    pthread_mutex_lock(&gr->client_mu);
    bool client_ok = false;
    for (size_t i = 0u; i < gr->client_count; i++) {
        if (gr->clients[i] == client) { client_ok = true; break; }
    }
    if (!client_ok) {
        pthread_mutex_unlock(&gr->client_mu);
        return;
    }
    pthread_mutex_lock(&gr->mu);
    GrokWatch *found = NULL;
    for (size_t i = 0u; i < gr->watch_count; i++) {
        if (gr->watches[i].client == client && strcmp(gr->watches[i].id, id) == 0) {
            found = &gr->watches[i];
            break;
        }
    }
    if (found) {
        if (is_more) found->window += GR_OPEN_WINDOW_TURNS;
    } else {
        if (gr->watch_count == gr->watch_cap) {
            size_t ncap = gr->watch_cap > 0u ? gr->watch_cap * 2u : 16u;
            GrokWatch *g = (GrokWatch *)realloc(gr->watches, ncap * sizeof(*g));
            if (g) {
                gr->watches = g;
                gr->watch_cap = ncap;
            }
        }
        if (gr->watch_count < gr->watch_cap) {
            GrokWatch *w = &gr->watches[gr->watch_count++];
            w->client = client;
            (void)snprintf(w->id, sizeof(w->id), "%s", id);
            w->window = is_more ? (GR_OPEN_WINDOW_TURNS * 2u) : GR_OPEN_WINDOW_TURNS;
        }
    }
    for (size_t i = 0u; i < gr->run_count; i++) {
        if (strcmp(gr->runs[i]->id, id) == 0) {
            pthread_mutex_lock(&gr->runs[i]->mu);
            gr->runs[i]->unwatched_since_ms = 0u;
            pthread_mutex_unlock(&gr->runs[i]->mu);
            break;
        }
    }
    pthread_mutex_unlock(&gr->mu);
    pthread_mutex_unlock(&gr->client_mu);
}

static void gr_watch_remove(GrokManager *gr, Client *client, const char *id) {
    if (!gr || !client || !id || id[0] == '\0') return;
    uint64_t now_ms = monotonic_ms();
    pthread_mutex_lock(&gr->mu);
    size_t wi = 0u;
    for (size_t i = 0u; i < gr->watch_count; i++) {
        if (gr->watches[i].client == client && strcmp(gr->watches[i].id, id) == 0) {
            continue;
        }
        if (wi != i) gr->watches[wi] = gr->watches[i];
        wi++;
    }
    gr->watch_count = wi;
    if (!gr_has_watchers_locked(gr, id)) {
        for (size_t i = 0u; i < gr->run_count; i++) {
            if (strcmp(gr->runs[i]->id, id) == 0) {
                pthread_mutex_lock(&gr->runs[i]->mu);
                if (gr->runs[i]->unwatched_since_ms == 0u) {
                    gr->runs[i]->unwatched_since_ms = now_ms;
                }
                pthread_mutex_unlock(&gr->runs[i]->mu);
                break;
            }
        }
    }
    pthread_mutex_unlock(&gr->mu);
}

/* --- Wire JSON serialization for turns, items, and meta --- */

static yyjson_mut_val *gr_turn_to_json(yyjson_mut_doc *doc, const GrokTurn *turn) {
    yyjson_mut_val *to = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, to, "key", turn->key);
    yyjson_mut_obj_add_strcpy(doc, to, "turnId", turn->key);
    yyjson_mut_obj_add_strcpy(doc, to, "status", turn->status[0] ? turn->status : "completed");
    yyjson_mut_obj_add_sint(doc, to, "startedAt", turn->started_at);
    if (turn->duration_ms > 0) {
        yyjson_mut_obj_add_sint(doc, to, "durationMs", turn->duration_ms);
    }
    if (turn->error && turn->error[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, to, "error", turn->error);
    }
    if (turn->has_diff) {
        yyjson_mut_obj_add_bool(doc, to, "hasDiff", true);
    }

    yyjson_mut_val *iarr = yyjson_mut_arr(doc);
    for (size_t ii = 0u; ii < turn->item_count; ii++) {
        const GrokItem *it = &turn->items[ii];
        yyjson_mut_val *io = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, io, "id", it->id);
        yyjson_mut_obj_add_strcpy(doc, io, "k", it->k);
        if (it->title && it->title[0] != '\0') {
            yyjson_mut_obj_add_strcpy(doc, io, "title", it->title);
        }
        if (it->text) {
            yyjson_mut_obj_add_strcpy(doc, io, "text", it->text);
        }
        if (it->body && it->body[0] != '\0') {
            if (strcmp(it->k, "file") == 0 && strlen(it->body) > GR_MAX_OPEN_DIFF_BODY) {
                char *clipped = gr_clip_utf8(it->body, GR_MAX_OPEN_DIFF_BODY);
                if (clipped) {
                    yyjson_mut_obj_add_strcpy(doc, io, "body", clipped);
                    free(clipped);
                }
            } else {
                yyjson_mut_obj_add_strcpy(doc, io, "body", it->body);
            }
        }
        if (it->status[0] != '\0') {
            yyjson_mut_obj_add_strcpy(doc, io, "status", it->status);
        }
        if (it->has_exit) {
            yyjson_mut_obj_add_int(doc, io, "exit", it->exit_code);
        }
        if (it->agent_id && it->agent_id[0] != '\0') {
            yyjson_mut_obj_add_strcpy(doc, io, "agentId", it->agent_id);
        }
        if (it->agent_path && it->agent_path[0] != '\0') {
            yyjson_mut_obj_add_strcpy(doc, io, "agentPath", it->agent_path);
        }
        if (it->images.count > 0u) {
            yyjson_mut_val *imgs = yyjson_mut_arr(doc);
            for (size_t mi = 0u; mi < it->images.count; mi++) {
                yyjson_mut_arr_add_strcpy(doc, imgs, it->images.items[mi]);
            }
            yyjson_mut_obj_add_val(doc, io, "images", imgs);
        }
        if (it->audio.count > 0u) {
            yyjson_mut_val *auds = yyjson_mut_arr(doc);
            for (size_t mi = 0u; mi < it->audio.count; mi++) {
                yyjson_mut_arr_add_strcpy(doc, auds, it->audio.items[mi]);
            }
            yyjson_mut_obj_add_val(doc, io, "audio", auds);
        }
        yyjson_mut_arr_add_val(iarr, io);
    }
    yyjson_mut_obj_add_val(doc, to, "items", iarr);
    return to;
}

static yyjson_mut_val *gr_run_meta_to_json_locked(
    yyjson_mut_doc *doc,
    const GrokRun *run,
    const GrokPref *pref,
    bool allow_full,
    bool has_older
) {
    yyjson_mut_val *meta = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, meta, "provider", "grok");
    const char *pm = run->permission_mode[0] ? run->permission_mode
                   : ((pref && pref->permission_mode[0]) ? pref->permission_mode : "default");
    yyjson_mut_obj_add_strcpy(doc, meta, "permissionMode", pm);
    yyjson_mut_obj_add_bool(doc, meta, "allowFullAccess", allow_full);
    gr_add_modes_array(doc, meta, allow_full);

    const char *title_use = (pref && pref->display_title[0])
        ? pref->display_title
        : (run->title[0] ? run->title : "Grok Session");
    yyjson_mut_obj_add_strcpy(doc, meta, "title", title_use);
    if (run->cwd[0] != '\0') yyjson_mut_obj_add_strcpy(doc, meta, "cwd", run->cwd);
    if (run->branch[0] != '\0') yyjson_mut_obj_add_strcpy(doc, meta, "branch", run->branch);

    const char *m_use = run->model[0] ? run->model : (pref ? pref->model : "");
    if (m_use[0] != '\0') yyjson_mut_obj_add_strcpy(doc, meta, "model", m_use);
    const char *e_use = run->effort[0] ? run->effort : ((pref && pref->has_effort) ? pref->effort : "");
    if (e_use[0] != '\0') yyjson_mut_obj_add_strcpy(doc, meta, "effort", e_use);
    if (run->ctx_used > 0) yyjson_mut_obj_add_sint(doc, meta, "ctxUsed", run->ctx_used);
    if (run->ctx_max > 0) yyjson_mut_obj_add_sint(doc, meta, "ctxMax", run->ctx_max);
    if (run->turn_started_ms > 0) yyjson_mut_obj_add_sint(doc, meta, "turnAt", run->turn_started_ms);
    if (has_older) yyjson_mut_obj_add_bool(doc, meta, "hasOlder", true);
    yyjson_mut_obj_add_str(doc, meta, "mode", run->alive ? "live" : "tail");
    yyjson_mut_obj_add_bool(doc, meta, "running", run->running);

    if (run->command_count > 0u) {
        yyjson_mut_val *carr = yyjson_mut_arr(doc);
        for (size_t i = 0u; i < run->command_count; i++) {
            const GrokSlashCmd *c = &run->commands[i];
            yyjson_mut_val *co = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, co, "name", c->name);
            if (c->description[0] != '\0') {
                yyjson_mut_obj_add_strcpy(doc, co, "description", c->description);
            }
            if (c->input_hint[0] != '\0') {
                yyjson_mut_obj_add_strcpy(doc, co, "inputHint", c->input_hint);
            }
            yyjson_mut_arr_add_val(carr, co);
        }
        yyjson_mut_obj_add_val(doc, meta, "commands", carr);
    }

    if (run->request_count > 0u) {
        yyjson_mut_val *rarr = yyjson_mut_arr(doc);
        for (size_t i = 0u; i < run->request_count; i++) {
            const GrokPendingReq *req = &run->requests[i];
            yyjson_mut_val *ro = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, ro, "id", req->id);
            yyjson_mut_obj_add_strcpy(doc, ro, "method", req->method);
            yyjson_mut_obj_add_strcpy(doc, ro, "kind", req->kind[0] ? req->kind : "other");
            yyjson_mut_obj_add_strcpy(doc, ro, "title", req->title ? req->title : "");
            if (req->body && req->body[0] != '\0') {
                yyjson_mut_obj_add_strcpy(doc, ro, "body", req->body);
            }
            if (req->option_count > 0u) {
                yyjson_mut_val *oarr = yyjson_mut_arr(doc);
                for (size_t oi = 0u; oi < req->option_count; oi++) {
                    const GrokPermOpt *opt = &req->options[oi];
                    const char *lbl = opt->name[0] ? opt->name : opt->id;
                    yyjson_mut_val *oo = yyjson_mut_obj(doc);
                    /* Emit both web/convert.go fields (id, label, kind) and ACP fields (optionId, name, kind). */
                    yyjson_mut_obj_add_strcpy(doc, oo, "id", opt->id);
                    yyjson_mut_obj_add_strcpy(doc, oo, "optionId", opt->id);
                    yyjson_mut_obj_add_strcpy(doc, oo, "label", lbl);
                    yyjson_mut_obj_add_strcpy(doc, oo, "name", lbl);
                    if (opt->kind[0] != '\0') {
                        yyjson_mut_obj_add_strcpy(doc, oo, "kind", opt->kind);
                    }
                    yyjson_mut_arr_add_val(oarr, oo);
                }
                yyjson_mut_obj_add_val(doc, ro, "options", oarr);
            }
            if (req->question_count > 0u) {
                yyjson_mut_val *qarr = yyjson_mut_arr(doc);
                for (size_t qi = 0u; qi < req->question_count; qi++) {
                    const GrokQuestionItem *q = &req->questions[qi];
                    yyjson_mut_val *qo = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, qo, "id", q->id);
                    if (q->header[0] != '\0') yyjson_mut_obj_add_strcpy(doc, qo, "header", q->header);
                    yyjson_mut_obj_add_strcpy(doc, qo, "question", q->question ? q->question : "");
                    if (q->opt_count > 0u) {
                        yyjson_mut_val *opt_a = yyjson_mut_arr(doc);
                        yyjson_mut_val *desc_a = yyjson_mut_arr(doc);
                        for (size_t oi = 0u; oi < q->opt_count; oi++) {
                            yyjson_mut_arr_add_strcpy(doc, opt_a, q->options[oi] ? q->options[oi] : "");
                            yyjson_mut_arr_add_strcpy(doc, desc_a, q->descs[oi] ? q->descs[oi] : "");
                        }
                        yyjson_mut_obj_add_val(doc, qo, "options", opt_a);
                        yyjson_mut_obj_add_val(doc, qo, "descriptions", desc_a);
                    }
                    if (q->other) yyjson_mut_obj_add_bool(doc, qo, "other", true);
                    if (q->secret) yyjson_mut_obj_add_bool(doc, qo, "secret", true);
                    if (q->multi_select) yyjson_mut_obj_add_bool(doc, qo, "multiSelect", true);
                    if (q->free_text) yyjson_mut_obj_add_bool(doc, qo, "freeText", true);
                    yyjson_mut_arr_add_val(qarr, qo);
                }
                yyjson_mut_obj_add_val(doc, ro, "questions", qarr);
            }
            yyjson_mut_arr_add_val(rarr, ro);
        }
        yyjson_mut_obj_add_val(doc, meta, "requests", rarr);
    }
    return meta;
}

static void gr_run_publish(GrokRun *run, bool immediate) {
    if (!run || !run->gr || !run->gr->hub) return;
    GrokManager *gr = run->gr;

    uint64_t now_ms = monotonic_ms();
    char sid[128] = {0};
    char *turn_json = NULL;
    size_t turn_len = 0u;
    char *meta_json = NULL;
    size_t meta_len = 0u;

    GrokPref pref_copy;
    memset(&pref_copy, 0, sizeof(pref_copy));
    bool has_pref = false;
    bool allow_full = true;

    pthread_mutex_lock(&gr->mu);
    allow_full = gr->allow_full_access;
    const GrokPref *pp = gr_find_pref_locked(gr, run->id);
    if (pp) {
        pref_copy = *pp;
        has_pref = true;
    }
    pthread_mutex_unlock(&gr->mu);

    pthread_mutex_lock(&run->mu);
    if (!immediate && run->last_flush_ms > 0u &&
        (now_ms - run->last_flush_ms) < GR_FLUSH_INTERVAL_MS) {
        run->dirty_publish = true;
        pthread_mutex_unlock(&run->mu);
        return;
    }
    run->last_flush_ms = now_ms;
    run->dirty_publish = false;
    (void)snprintf(sid, sizeof(sid), "%s", run->id);

    if (run->session.turn_count > 0u) {
        const GrokTurn *last = &run->session.turns[run->session.turn_count - 1u];
        yyjson_mut_doc *tdoc = yyjson_mut_doc_new(NULL);
        if (tdoc) {
            yyjson_mut_val *tr = yyjson_mut_obj(tdoc);
            yyjson_mut_doc_set_root(tdoc, tr);
            yyjson_mut_obj_add_str(tdoc, tr, "t", "turn");
            yyjson_mut_obj_add_str(tdoc, tr, "provider", "grok");
            yyjson_mut_obj_add_strcpy(tdoc, tr, "id", sid);
            yyjson_mut_obj_add_val(tdoc, tr, "turn", gr_turn_to_json(tdoc, last));
            turn_json = yyjson_mut_to_str(tdoc, &turn_len);
            yyjson_mut_doc_free(tdoc);
        }
    }

    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (mdoc) {
        yyjson_mut_val *mr = yyjson_mut_obj(mdoc);
        yyjson_mut_doc_set_root(mdoc, mr);
        yyjson_mut_obj_add_str(mdoc, mr, "t", "meta");
        yyjson_mut_obj_add_str(mdoc, mr, "provider", "grok");
        yyjson_mut_obj_add_strcpy(mdoc, mr, "id", sid);
        yyjson_mut_obj_add_val(mdoc, mr, "meta",
                               gr_run_meta_to_json_locked(mdoc, run, has_pref ? &pref_copy : NULL,
                                                          allow_full, false));
        meta_json = yyjson_mut_to_str(mdoc, &meta_len);
        yyjson_mut_doc_free(mdoc);
    }
    pthread_mutex_unlock(&run->mu);

    if (turn_json && turn_len > 0u) {
        hub_broadcast_thread(gr->hub, "grok", sid, turn_json, turn_len);
    }
    if (meta_json && meta_len > 0u) {
        hub_broadcast_thread(gr->hub, "grok", sid, meta_json, meta_len);
    }
    free(turn_json);
    free(meta_json);
}

/* --- ACP JSON-RPC 2.0 transport over stdio (`grok agent --no-leader stdio`) --- */

static char **gr_clone_env_with_home(const char *grok_home) {
    size_t count = 0u;
    if (environ) {
        while (environ[count] != NULL) count++;
    }
    char **envp = (char **)calloc(count + 2u, sizeof(char *));
    if (!envp) return NULL;
    size_t out_i = 0u;
    bool replaced = false;
    bool has_home = (grok_home && grok_home[0] != '\0');

    for (size_t i = 0u; i < count; i++) {
        const char *entry = environ[i];
        const char *eq = strchr(entry, '=');
        if (has_home && eq && (size_t)(eq - entry) == 9u && strncasecmp(entry, "GROK_HOME", 9u) == 0) {
            if (!replaced) {
                size_t elen = 10u + strlen(grok_home) + 1u;
                char *kv = (char *)malloc(elen);
                if (!kv) goto fail;
                (void)snprintf(kv, elen, "GROK_HOME=%s", grok_home);
                envp[out_i++] = kv;
                replaced = true;
            }
            continue;
        }
        char *dup = gr_strdup(entry);
        if (!dup) goto fail;
        envp[out_i++] = dup;
    }
    if (has_home && !replaced) {
        size_t elen = 10u + strlen(grok_home) + 1u;
        char *kv = (char *)malloc(elen);
        if (!kv) goto fail;
        (void)snprintf(kv, elen, "GROK_HOME=%s", grok_home);
        envp[out_i++] = kv;
    }
    envp[out_i] = NULL;
    return envp;

fail:
    for (size_t j = 0u; j < out_i; j++) free(envp[j]);
    free(envp);
    return NULL;
}

static void gr_free_env(char **envp) {
    if (!envp) return;
    for (size_t i = 0u; envp[i] != NULL; i++) free(envp[i]);
    free(envp);
}

static bool gr_acp_write_line(GrokAcpDaemon *d, const char *json, size_t len) {
    if (!d || !json || len == 0u) return false;
    pthread_mutex_lock(&d->write_mu);
    if (d->stdin_closed || d->stdin_fd < 0) {
        pthread_mutex_unlock(&d->write_mu);
        return false;
    }
    bool ok = true;
    size_t written = 0u;
    while (written < len) {
        ssize_t w = write(d->stdin_fd, json + written, len - written);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (w == 0) { ok = false; break; }
        written += (size_t)w;
    }
    if (ok) {
        char nl = '\n';
        for (;;) {
            ssize_t w = write(d->stdin_fd, &nl, 1u);
            if (w == 1) break;
            if (w < 0 && errno == EINTR) continue;
            ok = false;
            break;
        }
    }
    pthread_mutex_unlock(&d->write_mu);
    return ok;
}

static bool gr_acp_write_doc(GrokAcpDaemon *d, yyjson_mut_doc *doc) {
    size_t len = 0u;
    char *s = yyjson_mut_to_str(doc, &len);
    if (!s) return false;
    bool ok = gr_acp_write_line(d, s, len);
    free(s);
    return ok;
}

static bool gr_acp_write_raw_response(GrokAcpDaemon *d, const char *raw_id_json,
                                      const char *result_json) {
    if (!d || !raw_id_json || raw_id_json[0] == '\0' || !result_json) return false;
    StrBuf line;
    strbuf_init(&line);
    bool ok = strbuf_append_str(&line, "{\"jsonrpc\":\"2.0\",\"id\":") &&
              strbuf_append_str(&line, raw_id_json) &&
              strbuf_append_str(&line, ",\"result\":") &&
              strbuf_append_str(&line, result_json) &&
              strbuf_append_str(&line, "}");
    if (ok) ok = gr_acp_write_line(d, line.data, line.len);
    strbuf_free(&line);
    return ok;
}

static void gr_acp_write_raw_error(GrokAcpDaemon *d, const char *raw_id_json,
                                   int code, const char *message) {
    if (!d || !raw_id_json || raw_id_json[0] == '\0') return;
    yyjson_mut_doc *edoc = yyjson_mut_doc_new(NULL);
    if (!edoc) return;
    yyjson_mut_val *eo = yyjson_mut_obj(edoc);
    yyjson_mut_doc_set_root(edoc, eo);
    yyjson_mut_obj_add_int(edoc, eo, "code", code);
    yyjson_mut_obj_add_strcpy(edoc, eo, "message", message ? message : "method not supported");
    size_t elen = 0u;
    char *es = yyjson_mut_to_str(edoc, &elen);
    yyjson_mut_doc_free(edoc);
    if (!es) return;

    StrBuf line;
    strbuf_init(&line);
    if (strbuf_append_str(&line, "{\"jsonrpc\":\"2.0\",\"id\":") &&
        strbuf_append_str(&line, raw_id_json) &&
        strbuf_append_str(&line, ",\"error\":") &&
        strbuf_append(&line, es, elen) &&
        strbuf_append_str(&line, "}")) {
        (void)gr_acp_write_line(d, line.data, line.len);
    }
    strbuf_free(&line);
    free(es);
}

static bool gr_acp_notify(GrokAcpDaemon *d, const char *method, yyjson_mut_doc *params_doc,
                          yyjson_mut_val *params_val) {
    if (!d || !method) return false;
    pthread_mutex_lock(&d->mu);
    bool closed = d->closed || d->closing;
    pthread_mutex_unlock(&d->mu);
    if (closed) return false;

    yyjson_mut_doc *doc = params_doc ? params_doc : yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *r = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, r);
    yyjson_mut_obj_add_str(doc, r, "jsonrpc", "2.0");
    yyjson_mut_obj_add_strcpy(doc, r, "method", method);
    if (params_val) {
        yyjson_mut_obj_add_val(doc, r, "params", params_val);
    } else {
        yyjson_mut_obj_add_val(doc, r, "params", yyjson_mut_obj(doc));
    }
    bool ok = gr_acp_write_doc(d, doc);
    if (!params_doc) yyjson_mut_doc_free(doc);
    return ok;
}

static bool gr_acp_call_doc(
    GrokAcpDaemon *d,
    const char *method,
    yyjson_mut_doc *params_doc,
    yyjson_mut_val *params_val,
    uint64_t timeout_ms, /* 0 = no timeout (wait until reply or daemon close) */
    yyjson_doc **out_resp,
    int *out_rpc_code,
    char *err_buf,
    size_t err_cap
) {
    if (out_resp) *out_resp = NULL;
    if (out_rpc_code) *out_rpc_code = 0;
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';
    if (!d || !method) return false;

    GrokAcpPending *node = (GrokAcpPending *)calloc(1u, sizeof(*node));
    if (!node) return false;

    pthread_mutex_lock(&d->mu);
    if (d->closed || d->closing) {
        if (err_buf) {
            (void)snprintf(err_buf, err_cap, "%s",
                           d->stderr_len > 0u ? d->stderr_buf : "Grok ACP Client Closed");
        }
        pthread_mutex_unlock(&d->mu);
        free(node);
        return false;
    }
    d->next_id++;
    int64_t req_id = d->next_id;
    node->id = req_id;
    node->next = d->pending_head;
    d->pending_head = node;
    pthread_mutex_unlock(&d->mu);

    yyjson_mut_doc *doc = params_doc ? params_doc : yyjson_mut_doc_new(NULL);
    if (!doc) {
        pthread_mutex_lock(&d->mu);
        GrokAcpPending **pp = &d->pending_head;
        while (*pp && *pp != node) pp = &(*pp)->next;
        if (*pp == node) *pp = node->next;
        pthread_mutex_unlock(&d->mu);
        free(node);
        return false;
    }
    yyjson_mut_val *r = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, r);
    yyjson_mut_obj_add_str(doc, r, "jsonrpc", "2.0");
    yyjson_mut_obj_add_sint(doc, r, "id", req_id);
    yyjson_mut_obj_add_strcpy(doc, r, "method", method);
    if (params_val) {
        yyjson_mut_obj_add_val(doc, r, "params", params_val);
    } else {
        yyjson_mut_obj_add_val(doc, r, "params", yyjson_mut_obj(doc));
    }
    bool wrote = gr_acp_write_doc(d, doc);
    if (!params_doc) yyjson_mut_doc_free(doc);

    if (!wrote) {
        pthread_mutex_lock(&d->mu);
        GrokAcpPending **pp = &d->pending_head;
        while (*pp && *pp != node) pp = &(*pp)->next;
        if (*pp == node) *pp = node->next;
        if (err_buf) (void)snprintf(err_buf, err_cap, "Grok ACP Transport Closed");
        pthread_mutex_unlock(&d->mu);
        free(node);
        return false;
    }

    struct timespec abs_ts;
    memset(&abs_ts, 0, sizeof(abs_ts));
    if (timeout_ms > 0u) {
        clock_gettime(CLOCK_REALTIME, &abs_ts);
        abs_ts.tv_sec += (time_t)(timeout_ms / 1000u);
        abs_ts.tv_nsec += (long)((timeout_ms % 1000u) * 1000000u);
        if (abs_ts.tv_nsec >= 1000000000L) {
            abs_ts.tv_sec += 1;
            abs_ts.tv_nsec -= 1000000000L;
        }
    }

    bool timed_out = false;
    pthread_mutex_lock(&d->mu);
    while (!node->done && !d->closed && !d->closing) {
        if (timeout_ms > 0u) {
            int wrc = pthread_cond_timedwait(&d->rpc_cv, &d->mu, &abs_ts);
            if (wrc == ETIMEDOUT) {
                timed_out = true;
                break;
            }
        } else {
            pthread_cond_wait(&d->rpc_cv, &d->mu);
        }
    }
    GrokAcpPending **pp = &d->pending_head;
    while (*pp && *pp != node) pp = &(*pp)->next;
    if (*pp == node) *pp = node->next;

    yyjson_doc *resp = node->resp_doc;
    node->resp_doc = NULL;
    bool got_done = node->done;
    bool trans_err = node->transport_err;
    char node_err[512];
    (void)snprintf(node_err, sizeof(node_err), "%s", node->err_msg);
    if (got_done && !trans_err) {
        d->last_rpc_ms = monotonic_ms();
        d->idle_since_ms = 0u;
    }
    pthread_mutex_unlock(&d->mu);
    free(node);

    if (timed_out) {
        if (resp) yyjson_doc_free(resp);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Grok Request Timed Out");
        return false;
    }
    if (!got_done || trans_err || !resp) {
        if (resp) yyjson_doc_free(resp);
        if (err_buf) {
            (void)snprintf(err_buf, err_cap, "%s",
                           node_err[0] ? node_err : "Grok ACP Client Closed");
        }
        return false;
    }

    yyjson_val *root = yyjson_doc_get_root(resp);
    yyjson_val *err_obj = yyjson_obj_get(root, "error");
    if (err_obj && yyjson_is_obj(err_obj)) {
        int code = (int)gr_jint(err_obj, "code", -32000);
        const char *msg = gr_jstr(err_obj, "message");
        if (out_rpc_code) *out_rpc_code = code;
        if (err_buf) {
            (void)snprintf(err_buf, err_cap, "%s", msg[0] ? msg : "Grok RPC Error");
        }
        yyjson_doc_free(resp);
        return false;
    }
    if (out_resp) {
        *out_resp = resp;
    } else {
        yyjson_doc_free(resp);
    }
    return true;
}

static bool gr_acp_pop_server_req(
    GrokAcpDaemon *d,
    const char *req_id,
    char out_raw_id[128],
    char out_method[64]
) {
    if (!d || !req_id || req_id[0] == '\0') return false;
    pthread_mutex_lock(&d->mu);
    GrokAcpServerReq **pp = &d->server_reqs;
    while (*pp) {
        if (strcmp((*pp)->req_id, req_id) == 0) {
            GrokAcpServerReq *hit = *pp;
            *pp = hit->next;
            if (out_raw_id) (void)snprintf(out_raw_id, 128u, "%s", hit->raw_id_json);
            if (out_method) (void)snprintf(out_method, 64u, "%s", hit->method);
            pthread_mutex_unlock(&d->mu);
            free(hit);
            return true;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&d->mu);
    return false;
}

static void gr_acp_cancel_all_pending(GrokAcpDaemon *d, const char *session_id) {
    if (!d) return;
    GrokAcpServerReq *to_cancel = NULL;
    pthread_mutex_lock(&d->mu);
    GrokAcpServerReq **pp = &d->server_reqs;
    while (*pp) {
        GrokAcpServerReq *cur = *pp;
        if (!session_id || session_id[0] == '\0' || strcmp(cur->session_id, session_id) == 0) {
            *pp = cur->next;
            cur->next = to_cancel;
            to_cancel = cur;
        } else {
            pp = &cur->next;
        }
    }
    pthread_mutex_unlock(&d->mu);

    while (to_cancel) {
        GrokAcpServerReq *cur = to_cancel;
        to_cancel = cur->next;
        if (strcmp(cur->method, "session/request_permission") == 0) {
            (void)gr_acp_write_raw_response(d, cur->raw_id_json,
                                            "{\"outcome\":{\"outcome\":\"cancelled\"}}");
        } else if (strcmp(cur->method, "_x.ai/ask_user_question") == 0 ||
                   strcmp(cur->method, "x.ai/ask_user_question") == 0) {
            (void)gr_acp_write_raw_response(d, cur->raw_id_json, "{\"outcome\":\"cancelled\"}");
        } else if (strcmp(cur->method, "_x.ai/exit_plan_mode") == 0 ||
                   strcmp(cur->method, "x.ai/exit_plan_mode") == 0) {
            (void)gr_acp_write_raw_response(d, cur->raw_id_json,
                                            "{\"outcome\":\"cancelled\",\"feedback\":null}");
        } else {
            (void)gr_acp_write_raw_response(d, cur->raw_id_json, "{\"action\":\"cancel\"}");
        }
        free(cur);
    }
}

/* --- Live update & interactive server request handling on GrokRun --- */

static GrokTurn *gr_run_ensure_live_turn_locked(GrokRun *run, int64_t now_ms) {
    if (run->session.turn_count > 0u && run->active_turn_key[0] != '\0') {
        GrokTurn *last = &run->session.turns[run->session.turn_count - 1u];
        if (strcmp(last->key, run->active_turn_key) == 0) {
            return last;
        }
    }
    if (run->session.turn_count == run->session.turn_cap) {
        size_t ncap = run->session.turn_cap > 0u ? run->session.turn_cap * 2u : 16u;
        GrokTurn *nt = (GrokTurn *)realloc(run->session.turns, ncap * sizeof(*nt));
        if (!nt) return NULL;
        run->session.turns = nt;
        run->session.turn_cap = ncap;
    }
    run->live_turn_seq++;
    run->item_seq = 0;
    if (now_ms <= 0) now_ms = unix_time_ms();
    run->turn_started_ms = now_ms;
    run->session.last_turn_ms = now_ms;

    GrokTurn *t = &run->session.turns[run->session.turn_count++];
    memset(t, 0, sizeof(*t));
    (void)snprintf(t->key, sizeof(t->key), "live-%d", run->live_turn_seq);
    (void)snprintf(run->active_turn_key, sizeof(run->active_turn_key), "%s", t->key);
    t->started_at = now_ms;
    (void)snprintf(t->status, sizeof(t->status), "inProgress");
    run->stream_kind[0] = '\0';
    run->stream_item_idx = -1;
    return t;
}

static bool gr_run_consume_optimistic_user_locked(GrokRun *run, const char *chunk) {
    if (!run || !chunk || chunk[0] == '\0' || run->opt_user_count == 0u) return false;
    char *want = run->opt_users[0];
    if (!want) return false;
    size_t clen = strlen(chunk);
    if (strcmp(want, chunk) == 0) {
        free(want);
        for (size_t i = 1u; i < run->opt_user_count; i++) {
            run->opt_users[i - 1u] = run->opt_users[i];
        }
        run->opt_user_count--;
        return true;
    }
    if (strncmp(want, chunk, clen) == 0) {
        memmove(want, want + clen, strlen(want + clen) + 1u);
        if (want[0] == '\0') {
            free(want);
            for (size_t i = 1u; i < run->opt_user_count; i++) {
                run->opt_users[i - 1u] = run->opt_users[i];
            }
            run->opt_user_count--;
        }
        return true;
    }
    return false;
}

static void gr_run_append_stream_text_locked(
    GrokRun *run,
    GrokTurn *turn,
    const char *kind,
    const char *text,
    GrokMediaList *imgs,
    GrokMediaList *auds
) {
    GrokItem *it = NULL;
    if (strcmp(run->stream_kind, kind) == 0 && run->stream_item_idx >= 0 &&
        (size_t)run->stream_item_idx < turn->item_count &&
        strcmp(turn->items[run->stream_item_idx].k, kind) == 0) {
        it = &turn->items[run->stream_item_idx];
    } else {
        it = gr_turn_add_item(turn);
        if (!it) return;
        (void)snprintf(it->id, sizeof(it->id), "%s:%s:%d", turn->key, kind, run->item_seq++);
        (void)snprintf(it->k, sizeof(it->k), "%s", kind);
        it->text = gr_strdup("");
        (void)snprintf(run->stream_kind, sizeof(run->stream_kind), "%s", kind);
        run->stream_item_idx = (ssize_t)(turn->item_count - 1u);
    }
    if (text && text[0] != '\0') {
        size_t cur_len = it->text ? strlen(it->text) : 0u;
        if (cur_len < GR_MAX_TEXT_BYTES) {
            size_t add_len = strlen(text);
            size_t rem = GR_MAX_TEXT_BYTES - cur_len;
            if (add_len > rem) {
                add_len = rem;
                while (add_len > 0u && (((unsigned char)text[add_len]) & 0xC0u) == 0x80u) add_len--;
            }
            char *nb = (char *)realloc(it->text, cur_len + add_len + 1u);
            if (nb) {
                memcpy(nb + cur_len, text, add_len);
                nb[cur_len + add_len] = '\0';
                it->text = nb;
            }
        }
        if (strcmp(kind, "assistant") == 0 && it->text) {
            gr_trim_copy(it->text, run->last_msg, sizeof(run->last_msg));
        }
    }
    if (imgs) gr_medialist_move(&it->images, imgs);
    if (auds) gr_medialist_move(&it->audio, auds);
}

static void gr_run_on_session_update(GrokRun *run, yyjson_val *params) {
    if (!run || !params || !yyjson_is_obj(params)) return;
    yyjson_val *upd = yyjson_obj_get(params, "update");
    if (!upd || !yyjson_is_obj(upd)) upd = params;
    const char *su = gr_jstr(upd, "sessionUpdate");
    if (su[0] == '\0') su = gr_jstr(upd, "type");
    if (su[0] == '\0') su = gr_jstr(upd, "kind");
    if (su[0] == '\0') return;

    int64_t now_unix = unix_time_ms();
    uint64_t now_mono = monotonic_ms();
    bool should_publish = false;
    bool publish_now = false;
    char home_copy[PATH_MAX];
    (void)snprintf(home_copy, sizeof(home_copy), "%s", run->gr ? run->gr->home_dir : "");

    pthread_mutex_lock(&run->mu);
    run->last_activity_ms = now_mono;
    if (run->loading &&
        (strcmp(su, "user_message_chunk") == 0 || strcmp(su, "agent_thought_chunk") == 0 ||
         strcmp(su, "agent_message_chunk") == 0 || strcmp(su, "tool_call") == 0 ||
         strcmp(su, "tool_call_update") == 0 || strcmp(su, "plan") == 0)) {
        /* Suppress replay noise while session/load or session/resume is still replaying history. */
        pthread_mutex_unlock(&run->mu);
        return;
    }

    if (strcmp(su, "usage_update") == 0) {
        int64_t used = gr_jint(upd, "used", 0);
        if (used == 0) used = gr_jint(upd, "contextTokensUsed", 0);
        if (used == 0) used = gr_jint(upd, "context_tokens_used", 0);
        int64_t size = gr_jint(upd, "size", 0);
        if (size == 0) size = gr_jint(upd, "contextWindowTokens", 0);
        if (size == 0) size = gr_jint(upd, "context_window_tokens", 0);
        yyjson_val *uobj = yyjson_obj_get(upd, "usage");
        if (uobj && yyjson_is_obj(uobj)) {
            if (used == 0) used = gr_jint(uobj, "used", 0);
            if (size == 0) size = gr_jint(uobj, "size", 0);
        }
        if (used > 0) { run->ctx_used = used; should_publish = true; }
        if (size > 0) { run->ctx_max = size; should_publish = true; }
    } else if (strcmp(su, "available_commands_update") == 0) {
        yyjson_val *carr = yyjson_obj_get(upd, "availableCommands");
        if (carr && yyjson_is_arr(carr)) {
            size_t cnt = yyjson_arr_size(carr);
            GrokSlashCmd *cmds = cnt > 0u ? (GrokSlashCmd *)calloc(cnt, sizeof(*cmds)) : NULL;
            size_t out_n = 0u;
            size_t ci = 0u, cmax = 0u;
            yyjson_val *el = NULL;
            yyjson_arr_foreach(carr, ci, cmax, el) {
                if (!cmds || !yyjson_is_obj(el)) continue;
                const char *nm = gr_jstr(el, "name");
                while (*nm == '/') nm++;
                char clean_nm[128];
                gr_trim_copy(nm, clean_nm, sizeof(clean_nm));
                if (clean_nm[0] == '\0') continue;
                (void)snprintf(cmds[out_n].name, sizeof(cmds[out_n].name), "%s", clean_nm);
                gr_trim_copy(gr_jstr(el, "description"), cmds[out_n].description,
                             sizeof(cmds[out_n].description));
                const char *hint = gr_jstr(el, "inputHint");
                if (hint[0] == '\0') {
                    yyjson_val *inp = yyjson_obj_get(el, "input");
                    if (inp && yyjson_is_obj(inp)) hint = gr_jstr(inp, "hint");
                    else if (inp && yyjson_is_str(inp)) hint = yyjson_get_str(inp);
                }
                gr_trim_copy(hint, cmds[out_n].input_hint, sizeof(cmds[out_n].input_hint));
                out_n++;
            }
            free(run->commands);
            run->commands = cmds;
            run->command_count = out_n;
            should_publish = true;
            publish_now = true;
        }
    } else if (strcmp(su, "session_info_update") == 0) {
        const char *title = gr_jstr(upd, "title");
        if (title[0] != '\0') {
            gr_trim_copy(title, run->title, sizeof(run->title));
            should_publish = true;
            publish_now = true;
        }
    } else if (strcmp(su, "current_mode_update") == 0) {
        const char *mid = gr_jstr(upd, "currentModeId");
        if (mid[0] == '\0') mid = gr_jstr(upd, "modeId");
        const char *nm = gr_normalize_permission_mode(mid);
        if (nm[0] != '\0') {
            (void)snprintf(run->permission_mode, sizeof(run->permission_mode), "%s", nm);
            should_publish = true;
            publish_now = true;
        }
    } else if (strcmp(su, "config_option_update") == 0 || strcmp(su, "config_options_update") == 0) {
        yyjson_val *opts = yyjson_obj_get(upd, "configOptions");
        if (opts && yyjson_is_arr(opts)) {
            size_t oi = 0u, omax = 0u;
            yyjson_val *el = NULL;
            yyjson_arr_foreach(opts, oi, omax, el) {
                if (!yyjson_is_obj(el)) continue;
                const char *oid = gr_jstr(el, "id");
                const char *val = gr_jstr(el, "currentValue");
                if (strcmp(oid, "model") == 0 && val[0] != '\0') {
                    (void)snprintf(run->model, sizeof(run->model), "%s", val);
                    should_publish = true;
                } else if (strcmp(oid, "reasoning_effort") == 0 || strcmp(oid, "thought_level") == 0) {
                    gr_lower_copy(val, run->effort, sizeof(run->effort));
                    should_publish = true;
                } else if (strcmp(oid, "mode") == 0 || strcmp(oid, "permission_mode") == 0) {
                    const char *nm = gr_normalize_permission_mode(val);
                    if (nm[0] != '\0') {
                        (void)snprintf(run->permission_mode, sizeof(run->permission_mode), "%s", nm);
                        should_publish = true;
                    }
                }
            }
        } else {
            const char *cid = gr_jstr(upd, "configId");
            const char *val = gr_jstr(upd, "value");
            if (strcmp(cid, "model") == 0 && val[0] != '\0') {
                (void)snprintf(run->model, sizeof(run->model), "%s", val);
                should_publish = true;
            } else if (strcmp(cid, "reasoning_effort") == 0 || strcmp(cid, "thought_level") == 0) {
                gr_lower_copy(val, run->effort, sizeof(run->effort));
                should_publish = true;
            }
        }
        publish_now = should_publish;
    } else if (strcmp(su, "model_changed") == 0) {
        const char *mid = gr_jstr(upd, "modelId");
        if (mid[0] == '\0') mid = gr_jstr(upd, "model_id");
        if (mid[0] == '\0') mid = gr_jstr(upd, "model");
        if (mid[0] != '\0') {
            (void)snprintf(run->model, sizeof(run->model), "%s", mid);
            should_publish = true;
            publish_now = true;
        }
    } else if (strcmp(su, "user_message_chunk") == 0 ||
               strcmp(su, "agent_thought_chunk") == 0 ||
               strcmp(su, "agent_message_chunk") == 0) {
        const char *kind = (strcmp(su, "user_message_chunk") == 0) ? "user"
                         : ((strcmp(su, "agent_thought_chunk") == 0) ? "reasoning" : "assistant");
        yyjson_val *cval = yyjson_obj_get(upd, "content");
        StrBuf ctext;
        strbuf_init(&ctext);
        GrokMediaList cimgs, cauds;
        memset(&cimgs, 0, sizeof(cimgs));
        memset(&cauds, 0, sizeof(cauds));
        if (yyjson_is_obj(cval)) {
            gr_collect_chunk_block(cval, home_copy, true, &ctext, &cimgs, &cauds);
        } else if (yyjson_is_arr(cval)) {
            size_t ci = 0u, cmax = 0u;
            yyjson_val *cel = NULL;
            yyjson_arr_foreach(cval, ci, cmax, cel) {
                gr_collect_chunk_block(cel, home_copy, true, &ctext, &cimgs, &cauds);
            }
        } else if (yyjson_is_str(cval)) {
            (void)strbuf_append_str(&ctext, yyjson_get_str(cval));
        }
        if (ctext.len == 0u) {
            const char *tfallback = gr_jstr(upd, "text");
            if (tfallback[0] != '\0') (void)strbuf_append_str(&ctext, tfallback);
        }
        bool has_any = (ctext.len > 0u || cimgs.count > 0u || cauds.count > 0u);
        if (has_any) {
            bool suppress = false;
            if (strcmp(kind, "user") == 0) {
                if (cimgs.count > 0u && run->opt_images > 0 &&
                    (ctext.len == 0u || gr_run_consume_optimistic_user_locked(run, ctext.data))) {
                    run->opt_images--;
                    suppress = true;
                } else if (cimgs.count == 0u && ctext.len > 0u &&
                           gr_run_consume_optimistic_user_locked(run, ctext.data)) {
                    suppress = true;
                }
            }
            if (!suppress) {
                run->recency_ms = now_unix;
                GrokTurn *turn = gr_run_ensure_live_turn_locked(run, now_unix);
                if (turn) {
                    gr_run_append_stream_text_locked(run, turn, kind, ctext.data, &cimgs, &cauds);
                    should_publish = true;
                }
            }
        }
        strbuf_free(&ctext);
        gr_medialist_free(&cimgs);
        gr_medialist_free(&cauds);
    } else if (strcmp(su, "tool_call") == 0 || strcmp(su, "tool_call_update") == 0) {
        run->recency_ms = now_unix;
        run->stream_kind[0] = '\0';
        run->stream_item_idx = -1;
        GrokTurn *turn = gr_run_ensure_live_turn_locked(run, now_unix);
        if (turn) {
            StrBuf diff_text;
            strbuf_init(&diff_text);
            char tcid[128];
            gr_apply_tool_obj(turn, upd, home_copy, true, turn->key, &run->item_seq,
                              true, &diff_text, tcid);
            if (diff_text.len > 0u) {
                if (tcid[0] != '\0') gr_run_set_diff_locked(run, tcid, diff_text.data);
                gr_run_append_turn_diff_locked(run, turn->key, diff_text.data);
            }
            strbuf_free(&diff_text);
            should_publish = true;
            publish_now = true;
        }
    } else if (strcmp(su, "plan") == 0) {
        run->stream_kind[0] = '\0';
        run->stream_item_idx = -1;
        yyjson_val *entries = yyjson_obj_get(upd, "entries");
        if (!entries) entries = yyjson_obj_get(upd, "steps");
        if (!entries) entries = yyjson_obj_get(upd, "items");
        StrBuf rendered;
        strbuf_init(&rendered);
        if (entries && yyjson_is_arr(entries) && yyjson_arr_size(entries) > 0u) {
            int done_n = 0, total_n = 0;
            StrBuf lines;
            strbuf_init(&lines);
            size_t pi = 0u, pmax = 0u;
            yyjson_val *pe = NULL;
            yyjson_arr_foreach(entries, pi, pmax, pe) {
                if (!yyjson_is_obj(pe)) continue;
                const char *ptxt = gr_jstr(pe, "content");
                if (ptxt[0] == '\0') ptxt = gr_jstr(pe, "text");
                if (ptxt[0] == '\0') ptxt = gr_jstr(pe, "title");
                if (ptxt[0] == '\0') continue;
                total_n++;
                const char *pst = gr_jstr(pe, "status");
                const char *mk = "[ ] ";
                if (strcasecmp(pst, "completed") == 0 || strcasecmp(pst, "done") == 0) {
                    mk = "[x] ";
                    done_n++;
                } else if (strcasecmp(pst, "in_progress") == 0 || strcasecmp(pst, "running") == 0) {
                    mk = "[~] ";
                } else if (strcasecmp(pst, "failed") == 0 || strcasecmp(pst, "cancelled") == 0) {
                    mk = "[-] ";
                }
                if (lines.len > 0u) (void)strbuf_append(&lines, "\n", 1u);
                (void)strbuf_append_str(&lines, mk);
                (void)strbuf_append_str(&lines, ptxt);
            }
            if (total_n > 0) {
                char hdr[64];
                (void)snprintf(hdr, sizeof(hdr), "Plan (%d/%d)\n", done_n, total_n);
                (void)strbuf_append_str(&rendered, hdr);
                (void)strbuf_append(&rendered, lines.data, lines.len);
            }
            strbuf_free(&lines);
        } else {
            const char *ptxt = gr_jstr(upd, "text");
            if (ptxt[0] != '\0') {
                (void)strbuf_append_str(&rendered, "Plan\n");
                (void)strbuf_append_str(&rendered, ptxt);
            }
        }
        if (rendered.len > 0u) {
            GrokTurn *turn = gr_run_ensure_live_turn_locked(run, now_unix);
            if (turn) {
                char plan_id[64];
                (void)snprintf(plan_id, sizeof(plan_id), "%s:plan", turn->key);
                GrokItem *pit = NULL;
                for (size_t i = 0u; i < turn->item_count; i++) {
                    if (strcmp(turn->items[i].id, plan_id) == 0) {
                        pit = &turn->items[i];
                        break;
                    }
                }
                if (!pit) {
                    pit = gr_turn_add_item(turn);
                    if (pit) {
                        (void)snprintf(pit->id, sizeof(pit->id), "%s", plan_id);
                        (void)snprintf(pit->k, sizeof(pit->k), "info");
                        gr_set_str(&pit->title, "Plan");
                    }
                }
                if (pit) {
                    gr_set_clipped(&pit->text, rendered.data, GR_MAX_BODY_BYTES);
                    should_publish = true;
                    publish_now = true;
                }
            }
        }
        strbuf_free(&rendered);
    } else if (strcmp(su, "turn_completed") == 0) {
        yyjson_val *uobj = yyjson_obj_get(upd, "usage");
        if (uobj && yyjson_is_obj(uobj)) {
            int64_t used = gr_jint(uobj, "used", 0);
            if (used == 0) used = gr_jint(uobj, "contextTokensUsed", 0);
            if (used == 0) used = gr_jint(uobj, "context_tokens_used", 0);
            if (used == 0) {
                int64_t inp = gr_jint(uobj, "inputTokens", 0);
                int64_t cr = gr_jint(uobj, "cachedReadTokens", 0);
                if (inp > 0 || cr > 0) used = inp + cr;
            }
            int64_t size = gr_jint(uobj, "size", 0);
            if (size == 0) size = gr_jint(uobj, "contextWindowTokens", 0);
            if (size == 0) size = gr_jint(uobj, "context_window_tokens", 0);
            if (used > 0) { run->ctx_used = used; should_publish = true; }
            if (size > 0) { run->ctx_max = size; should_publish = true; }
        }
        int64_t dur = gr_jint(upd, "elapsed_ms", 0);
        if (dur == 0) dur = gr_jint(upd, "elapsedMs", 0);
        if (dur == 0) dur = gr_jint(upd, "duration_ms", 0);
        if (dur == 0) dur = gr_jint(upd, "durationMs", 0);
        if (dur > 0 && run->session.turn_count > 0u) {
            run->session.turns[run->session.turn_count - 1u].duration_ms = dur;
            should_publish = true;
        }
    } else if (strcmp(su, "auto_compact") == 0 || strcmp(su, "context_compacted") == 0) {
        GrokTurn *turn = gr_run_ensure_live_turn_locked(run, now_unix);
        if (turn) {
            GrokItem *it = gr_turn_add_item(turn);
            if (it) {
                (void)snprintf(it->id, sizeof(it->id), "%s:compact:%d", turn->key, run->item_seq++);
                (void)snprintf(it->k, sizeof(it->k), "info");
                gr_set_str(&it->title, "Context Compacted");
                gr_set_str(&it->text, "Context Compacted");
                should_publish = true;
                publish_now = true;
            }
        }
    }
    pthread_mutex_unlock(&run->mu);

    if (should_publish) {
        gr_run_publish(run, publish_now);
    }
}

static void gr_run_add_pending_req_locked(GrokRun *run, GrokPendingReq *req) {
    for (size_t i = 0u; i < run->request_count; i++) {
        if (strcmp(run->requests[i].id, req->id) == 0) {
            gr_pending_req_free(&run->requests[i]);
            run->requests[i] = *req;
            return;
        }
    }
    GrokPendingReq *g = (GrokPendingReq *)realloc(run->requests, (run->request_count + 1u) * sizeof(*g));
    if (!g) {
        gr_pending_req_free(req);
        return;
    }
    run->requests = g;
    run->requests[run->request_count++] = *req;
}

static void gr_run_remove_req_locked(GrokRun *run, const char *req_id) {
    for (size_t i = 0u; i < run->request_count; i++) {
        if (strcmp(run->requests[i].id, req_id) == 0) {
            gr_pending_req_free(&run->requests[i]);
            for (size_t j = i + 1u; j < run->request_count; j++) {
                run->requests[j - 1u] = run->requests[j];
            }
            run->request_count--;
            return;
        }
    }
}

static void gr_run_on_permission(GrokRun *run, const char *req_id, yyjson_val *params) {
    if (!run || !req_id || !params || !yyjson_is_obj(params)) return;
    yyjson_val *tc = yyjson_obj_get(params, "toolCall");
    yyjson_val *raw_in = yyjson_is_obj(tc) ? yyjson_obj_get(tc, "rawInput") : NULL;
    yyjson_val *tc_content = yyjson_is_obj(tc) ? yyjson_obj_get(tc, "content") : NULL;
    const char *tc_id = gr_jstr(tc, "toolCallId");
    const char *tc_kind = gr_tool_kind_from_upd(tc);
    const char *tc_title = gr_jstr(tc, "title");
    const char *tc_name = gr_tool_name_from_upd(tc);

    StrBuf diff_buf;
    strbuf_init(&diff_buf);
    if (tc_content && yyjson_is_arr(tc_content)) {
        size_t ci = 0u, cmax = 0u;
        yyjson_val *cel = NULL;
        yyjson_arr_foreach(tc_content, ci, cmax, cel) {
            if (yyjson_is_obj(cel) && strcmp(gr_jstr(cel, "type"), "diff") == 0) {
                gr_append_unified_diff(&diff_buf, gr_jstr(cel, "path"),
                                       gr_jstr(cel, "oldText"), gr_jstr(cel, "newText"),
                                       GR_MAX_DIFF_BYTES);
            }
        }
    }

    const char *req_kind = "command";
    const char *def_title = "Run Command?";
    if (diff_buf.len > 0u || strcmp(tc_kind, "edit") == 0 || strcmp(tc_kind, "write") == 0 ||
        strcmp(tc_kind, "delete") == 0) {
        req_kind = "file";
        def_title = "Apply File Changes?";
    } else if (strcmp(tc_kind, "execute") != 0 && strcmp(tc_kind, "command") != 0 &&
               strcmp(tc_kind, "shell") != 0 && gr_jstr(raw_in, "command")[0] == '\0') {
        def_title = "Permission Required";
    }

    const char *title = tc_title[0] ? tc_title : (tc_name[0] ? tc_name : def_title);
    char *body = NULL;
    if (strcmp(req_kind, "file") == 0) {
        if (diff_buf.len > 0u) {
            body = gr_clip_utf8(diff_buf.data, GR_MAX_OPEN_DIFF_BODY);
        } else {
            const char *fp = gr_jstr(raw_in, "path");
            if (fp[0] == '\0') fp = gr_jstr(raw_in, "file_path");
            if (fp[0] == '\0') fp = gr_jstr(raw_in, "target_file");
            body = gr_strdup(fp);
        }
    } else {
        const char *cmd = gr_jstr(raw_in, "command");
        if (cmd[0] == '\0') cmd = gr_jstr(raw_in, "CommandLine");
        if (cmd[0] == '\0') cmd = gr_jstr(raw_in, "cmd");
        if (cmd[0] != '\0') {
            body = gr_clip_utf8(cmd, 4096u);
        } else if (raw_in && yyjson_is_obj(raw_in)) {
            char *j = yyjson_val_write(raw_in, 0, NULL);
            if (j) {
                body = gr_clip_utf8(j, 1200u);
                free(j);
            }
        } else {
            body = gr_strdup(tc_title);
        }
    }

    GrokPendingReq req;
    memset(&req, 0, sizeof(req));
    (void)snprintf(req.id, sizeof(req.id), "%s", req_id);
    (void)snprintf(req.method, sizeof(req.method), "session/request_permission");
    (void)snprintf(req.kind, sizeof(req.kind), "%s", req_kind);
    req.title = gr_strdup(title);
    req.body = body;

    yyjson_val *opts = yyjson_obj_get(params, "options");
    if (opts && yyjson_is_arr(opts)) {
        size_t oc = yyjson_arr_size(opts);
        if (oc > 0u) {
            req.options = (GrokPermOpt *)calloc(oc, sizeof(*req.options));
            if (req.options) {
                size_t oi = 0u, omax = 0u;
                yyjson_val *el = NULL;
                yyjson_arr_foreach(opts, oi, omax, el) {
                    if (!yyjson_is_obj(el)) continue;
                    const char *oid = gr_jstr(el, "optionId");
                    if (oid[0] == '\0') oid = gr_jstr(el, "id");
                    if (oid[0] == '\0') continue;
                    GrokPermOpt *po = &req.options[req.option_count++];
                    (void)snprintf(po->id, sizeof(po->id), "%s", oid);
                    const char *nm = gr_jstr(el, "name");
                    if (nm[0] == '\0') nm = gr_jstr(el, "label");
                    (void)snprintf(po->name, sizeof(po->name), "%s", nm[0] ? nm : oid);
                    (void)snprintf(po->kind, sizeof(po->kind), "%s", gr_jstr(el, "kind"));
                }
            }
        }
    }

    char ev_sid[128], ev_title[256], ev_text[256], ev_cwd[PATH_MAX];
    pthread_mutex_lock(&run->mu);
    run->last_activity_ms = monotonic_ms();
    gr_run_add_pending_req_locked(run, &req);
    if (diff_buf.len > 0u) {
        GrokTurn *turn = gr_run_ensure_live_turn_locked(run, unix_time_ms());
        if (turn) {
            turn->has_diff = true;
            if (tc_id[0] != '\0') gr_run_set_diff_locked(run, tc_id, diff_buf.data);
            gr_run_append_turn_diff_locked(run, turn->key, diff_buf.data);
        }
    }
    (void)snprintf(ev_sid, sizeof(ev_sid), "%s", run->id);
    (void)snprintf(ev_title, sizeof(ev_title), "%s", run->title[0] ? run->title : "Grok");
    (void)snprintf(ev_text, sizeof(ev_text), "%s",
                   (body && body[0]) ? body : (title[0] ? title : "Approval Required"));
    (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", run->cwd);
    pthread_mutex_unlock(&run->mu);
    strbuf_free(&diff_buf);

    gr_run_publish(run, true);
    gr_broadcast_event(run->gr, ev_sid, "attention", ev_title, ev_text, ev_cwd);
}

static void gr_run_on_exit_plan(GrokRun *run, const char *req_id, yyjson_val *params) {
    if (!run || !req_id || !params || !yyjson_is_obj(params)) return;
    const char *plan = gr_jstr(params, "planContent");

    GrokPendingReq req;
    memset(&req, 0, sizeof(req));
    (void)snprintf(req.id, sizeof(req.id), "%s", req_id);
    (void)snprintf(req.method, sizeof(req.method), "_x.ai/exit_plan_mode");
    (void)snprintf(req.kind, sizeof(req.kind), "plan");
    req.title = gr_strdup("Review Plan");
    req.body = gr_clip_utf8(plan, GR_MAX_TEXT_BYTES);
    req.options = (GrokPermOpt *)calloc(3u, sizeof(*req.options));
    if (req.options) {
        req.option_count = 3u;
        (void)snprintf(req.options[0].id, sizeof(req.options[0].id), "approved");
        (void)snprintf(req.options[0].name, sizeof(req.options[0].name), "Approve Plan");
        (void)snprintf(req.options[0].kind, sizeof(req.options[0].kind), "allow_once");
        (void)snprintf(req.options[1].id, sizeof(req.options[1].id), "revise");
        (void)snprintf(req.options[1].name, sizeof(req.options[1].name), "Revise");
        (void)snprintf(req.options[1].kind, sizeof(req.options[1].kind), "other");
        (void)snprintf(req.options[2].id, sizeof(req.options[2].id), "abandoned");
        (void)snprintf(req.options[2].name, sizeof(req.options[2].name), "Decline");
        (void)snprintf(req.options[2].kind, sizeof(req.options[2].kind), "reject_once");
    }

    char ev_sid[128], ev_title[256], ev_cwd[PATH_MAX];
    pthread_mutex_lock(&run->mu);
    run->last_activity_ms = monotonic_ms();
    gr_run_add_pending_req_locked(run, &req);
    (void)snprintf(ev_sid, sizeof(ev_sid), "%s", run->id);
    (void)snprintf(ev_title, sizeof(ev_title), "%s", run->title[0] ? run->title : "Grok");
    (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", run->cwd);
    pthread_mutex_unlock(&run->mu);

    gr_run_publish(run, true);
    gr_broadcast_event(run->gr, ev_sid, "attention", ev_title, "Review Plan", ev_cwd);
}

static void gr_run_on_ask_question(GrokRun *run, const char *req_id, yyjson_val *params) {
    if (!run || !req_id || !params || !yyjson_is_obj(params)) return;
    yyjson_val *qarr = yyjson_obj_get(params, "questions");

    GrokPendingReq req;
    memset(&req, 0, sizeof(req));
    (void)snprintf(req.id, sizeof(req.id), "%s", req_id);
    (void)snprintf(req.method, sizeof(req.method), "_x.ai/ask_user_question");
    (void)snprintf(req.kind, sizeof(req.kind), "question");
    req.title = gr_strdup("Grok Has A Question");

    size_t qn = (qarr && yyjson_is_arr(qarr)) ? yyjson_arr_size(qarr) : 0u;
    if (qn > 0u) {
        req.questions = (GrokQuestionItem *)calloc(qn, sizeof(*req.questions));
        if (req.questions) {
            size_t qi = 0u, qmax = 0u;
            yyjson_val *qval = NULL;
            yyjson_arr_foreach(qarr, qi, qmax, qval) {
                if (!yyjson_is_obj(qval)) continue;
                GrokQuestionItem *q = &req.questions[req.question_count++];
                const char *qid = gr_jstr(qval, "id");
                if (qid[0] != '\0') {
                    (void)snprintf(q->id, sizeof(q->id), "%s", qid);
                } else {
                    (void)snprintf(q->id, sizeof(q->id), "q%zu", qi + 1u);
                }
                if (qn > 1u) {
                    (void)snprintf(q->header, sizeof(q->header), "Question %zu", qi + 1u);
                }
                q->question = gr_strdup(gr_jstr(qval, "question"));
                q->multi_select = gr_jbool(qval, "multiSelect", false) ||
                                  gr_jbool(qval, "multi_select", false);
                yyjson_val *oarr = yyjson_obj_get(qval, "options");
                size_t oc = (oarr && yyjson_is_arr(oarr)) ? yyjson_arr_size(oarr) : 0u;
                if (oc > 0u) {
                    q->options = (char **)calloc(oc, sizeof(char *));
                    q->descs = (char **)calloc(oc, sizeof(char *));
                    q->previews = (char **)calloc(oc, sizeof(char *));
                    q->opt_ids = (char **)calloc(oc, sizeof(char *));
                    if (q->options && q->descs && q->previews && q->opt_ids) {
                        size_t oi = 0u, omax = 0u;
                        yyjson_val *ov = NULL;
                        yyjson_arr_foreach(oarr, oi, omax, ov) {
                            if (!yyjson_is_obj(ov)) continue;
                            const char *lbl = gr_jstr(ov, "label");
                            const char *oid = gr_jstr(ov, "id");
                            if (lbl[0] == '\0') lbl = oid;
                            if (lbl[0] == '\0') continue;
                            size_t k = q->opt_count++;
                            q->options[k] = gr_strdup(lbl);
                            q->descs[k] = gr_strdup(gr_jstr(ov, "description"));
                            q->previews[k] = gr_strdup(gr_jstr(ov, "preview"));
                            q->opt_ids[k] = gr_strdup(oid);
                        }
                    }
                }
                q->other = (q->opt_count > 0u);
                q->free_text = (q->opt_count == 0u);
            }
        }
    }
    if (req.question_count == 0u) {
        free(req.questions);
        req.questions = (GrokQuestionItem *)calloc(1u, sizeof(*req.questions));
        if (req.questions) {
            req.question_count = 1u;
            (void)snprintf(req.questions[0].id, sizeof(req.questions[0].id), "response");
            (void)snprintf(req.questions[0].header, sizeof(req.questions[0].header), "Response");
            req.questions[0].question = gr_strdup("Provide Your Answer");
            req.questions[0].free_text = true;
        }
    }

    char ev_sid[128], ev_title[256], ev_cwd[PATH_MAX];
    pthread_mutex_lock(&run->mu);
    run->last_activity_ms = monotonic_ms();
    gr_run_add_pending_req_locked(run, &req);
    (void)snprintf(ev_sid, sizeof(ev_sid), "%s", run->id);
    (void)snprintf(ev_title, sizeof(ev_title), "%s", run->title[0] ? run->title : "Grok");
    (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", run->cwd);
    pthread_mutex_unlock(&run->mu);

    gr_run_publish(run, true);
    gr_broadcast_event(run->gr, ev_sid, "attention", ev_title, "Input Required", ev_cwd);
}

static void gr_run_on_elicitation(GrokRun *run, const char *req_id, yyjson_val *params) {
    if (!run || !req_id || !params || !yyjson_is_obj(params)) return;
    const char *msg = gr_jstr(params, "message");
    const char *url = gr_jstr(params, "url");

    GrokPendingReq req;
    memset(&req, 0, sizeof(req));
    (void)snprintf(req.id, sizeof(req.id), "%s", req_id);
    (void)snprintf(req.method, sizeof(req.method), "_x.ai/mcp/elicit");
    (void)snprintf(req.kind, sizeof(req.kind), "question");
    req.title = gr_clip_utf8(msg[0] ? msg : "Grok Has A Question", 120u);
    req.body = gr_strdup(msg);

    yyjson_val *schema = yyjson_obj_get(params, "requestedSchema");
    yyjson_val *props = yyjson_is_obj(schema) ? yyjson_obj_get(schema, "properties") : NULL;
    yyjson_val *req_arr = yyjson_is_obj(schema) ? yyjson_obj_get(schema, "required") : NULL;
    if (props && yyjson_is_obj(props) && yyjson_obj_size(props) > 0u) {
        size_t pcnt = yyjson_obj_size(props);
        req.questions = (GrokQuestionItem *)calloc(pcnt, sizeof(*req.questions));
        if (req.questions) {
            size_t pi = 0u, pmax = 0u;
            yyjson_val *pk = NULL, *pv = NULL;
            yyjson_obj_foreach(props, pi, pmax, pk, pv) {
                if (!yyjson_is_str(pk) || !yyjson_is_obj(pv)) continue;
                const char *fname = yyjson_get_str(pk);
                GrokQuestionItem *q = &req.questions[req.question_count++];
                (void)snprintf(q->id, sizeof(q->id), "%s", fname);
                const char *ftitle = gr_jstr(pv, "title");
                const char *fdesc = gr_jstr(pv, "description");
                (void)snprintf(q->header, sizeof(q->header), "%s", ftitle[0] ? ftitle : fname);
                q->question = gr_strdup(fdesc[0] ? fdesc : (ftitle[0] ? ftitle : fname));
                (void)snprintf(q->field_type, sizeof(q->field_type), "%s", gr_jstr(pv, "type"));
                q->free_text = true;
                if (req_arr && yyjson_is_arr(req_arr)) {
                    size_t ri = 0u, rmax = 0u;
                    yyjson_val *rel = NULL;
                    yyjson_arr_foreach(req_arr, ri, rmax, rel) {
                        if (yyjson_is_str(rel) && strcmp(yyjson_get_str(rel), fname) == 0) {
                            q->required = true;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (req.question_count == 0u) {
        free(req.questions);
        req.questions = (GrokQuestionItem *)calloc(1u, sizeof(*req.questions));
        if (req.questions) {
            req.question_count = 1u;
            (void)snprintf(req.questions[0].id, sizeof(req.questions[0].id), "response");
            (void)snprintf(req.questions[0].header, sizeof(req.questions[0].header), "Response");
            req.questions[0].question = gr_strdup(msg[0] ? msg : (url[0] ? url : "Provide Your Answer"));
            req.questions[0].free_text = true;
        }
    }

    char ev_sid[128], ev_title[256], ev_cwd[PATH_MAX];
    pthread_mutex_lock(&run->mu);
    run->last_activity_ms = monotonic_ms();
    gr_run_add_pending_req_locked(run, &req);
    (void)snprintf(ev_sid, sizeof(ev_sid), "%s", run->id);
    (void)snprintf(ev_title, sizeof(ev_title), "%s", run->title[0] ? run->title : "Grok");
    (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", run->cwd);
    pthread_mutex_unlock(&run->mu);

    gr_run_publish(run, true);
    gr_broadcast_event(run->gr, ev_sid, "attention", ev_title, "Input Required", ev_cwd);
}

/* --- ACP reader thread & daemon teardown --- */

static void gr_acp_handle_line(GrokAcpDaemon *d, const char *line, size_t len) {
    while (len > 0u && isspace((unsigned char)line[0])) { line++; len--; }
    while (len > 0u && isspace((unsigned char)line[len - 1u])) { len--; }
    if (len == 0u || line[0] != '{') return;

    yyjson_doc *doc = yyjson_read(line, len, 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    yyjson_val *id_val = yyjson_obj_get(root, "id");
    bool has_id = (id_val != NULL && !yyjson_is_null(id_val));
    const char *method = gr_jstr(root, "method");

    /* Case 1: JSON-RPC response to client request. */
    if (has_id && method[0] == '\0') {
        int64_t id_num = -1;
        if (yyjson_is_sint(id_val)) id_num = yyjson_get_sint(id_val);
        else if (yyjson_is_uint(id_val)) id_num = (int64_t)yyjson_get_uint(id_val);
        else if (yyjson_is_str(id_val)) id_num = strtoll(yyjson_get_str(id_val), NULL, 10);

        bool delivered = false;
        pthread_mutex_lock(&d->mu);
        d->last_rpc_ms = monotonic_ms();
        for (GrokAcpPending *p = d->pending_head; p != NULL; p = p->next) {
            if (p->id == id_num && !p->done) {
                p->resp_doc = doc;
                p->done = true;
                delivered = true;
                pthread_cond_broadcast(&d->rpc_cv);
                break;
            }
        }
        pthread_mutex_unlock(&d->mu);
        if (!delivered) yyjson_doc_free(doc);
        return;
    }

    /* Case 2: JSON-RPC server notification. */
    if (!has_id && method[0] != '\0') {
        yyjson_val *params = yyjson_obj_get(root, "params");
        const char *sid = gr_jstr(params, "sessionId");
        if (sid[0] == '\0') sid = gr_jstr(params, "session_id");
        pthread_mutex_lock(&d->mu);
        d->last_rpc_ms = monotonic_ms();
        pthread_mutex_unlock(&d->mu);

        if (strcmp(method, "session/update") == 0 ||
            strcmp(method, "_x.ai/session/update") == 0 ||
            strcmp(method, "x.ai/session/update") == 0 ||
            strcmp(method, "_x.ai/session_notification") == 0 ||
            strcmp(method, "x.ai/session_notification") == 0) {
            GrokRun *run = gr_find_run_ref(d->gr, sid);
            if (run) {
                gr_run_on_session_update(run, params);
                gr_run_unref(run);
            }
        }
        yyjson_doc_free(doc);
        return;
    }

    /* Case 3: JSON-RPC server-initiated interactive request (must reply with same raw ID). */
    if (has_id && method[0] != '\0') {
        char req_key[128] = {0};
        char raw_id[128] = {0};
        if (yyjson_is_sint(id_val)) {
            int64_t v = yyjson_get_sint(id_val);
            (void)snprintf(req_key, sizeof(req_key), "%" PRId64, v);
            (void)snprintf(raw_id, sizeof(raw_id), "%" PRId64, v);
        } else if (yyjson_is_uint(id_val)) {
            uint64_t v = yyjson_get_uint(id_val);
            (void)snprintf(req_key, sizeof(req_key), "%" PRIu64, v);
            (void)snprintf(raw_id, sizeof(raw_id), "%" PRIu64, v);
        } else if (yyjson_is_str(id_val)) {
            const char *s = yyjson_get_str(id_val);
            (void)snprintf(req_key, sizeof(req_key), "%s", s ? s : "");
            char *enc = yyjson_val_write(id_val, 0, NULL);
            if (enc) {
                (void)snprintf(raw_id, sizeof(raw_id), "%s", enc);
                free(enc);
            }
        }

        yyjson_val *params = yyjson_obj_get(root, "params");
        const char *sid = gr_jstr(params, "sessionId");
        if (sid[0] == '\0') sid = gr_jstr(params, "session_id");

        bool known = (strcmp(method, "session/request_permission") == 0 ||
                      strcmp(method, "_x.ai/ask_user_question") == 0 ||
                      strcmp(method, "x.ai/ask_user_question") == 0 ||
                      strcmp(method, "_x.ai/exit_plan_mode") == 0 ||
                      strcmp(method, "x.ai/exit_plan_mode") == 0 ||
                      strcmp(method, "_x.ai/mcp/elicit") == 0 ||
                      strcmp(method, "x.ai/mcp/elicit") == 0 ||
                      strcmp(method, "elicitation/create") == 0);
        if (!known) {
            gr_acp_write_raw_error(d, raw_id, -32601, "method not supported");
            yyjson_doc_free(doc);
            return;
        }

        GrokRun *run = gr_find_run_ref(d->gr, sid);
        if (!run) {
            if (strcmp(method, "session/request_permission") == 0) {
                (void)gr_acp_write_raw_response(d, raw_id, "{\"outcome\":{\"outcome\":\"cancelled\"}}");
            } else if (strcmp(method, "_x.ai/ask_user_question") == 0 ||
                       strcmp(method, "x.ai/ask_user_question") == 0) {
                (void)gr_acp_write_raw_response(d, raw_id, "{\"outcome\":\"cancelled\"}");
            } else if (strcmp(method, "_x.ai/exit_plan_mode") == 0 ||
                       strcmp(method, "x.ai/exit_plan_mode") == 0) {
                (void)gr_acp_write_raw_response(d, raw_id, "{\"outcome\":\"cancelled\",\"feedback\":null}");
            } else {
                (void)gr_acp_write_raw_response(d, raw_id, "{\"action\":\"cancel\"}");
            }
            yyjson_doc_free(doc);
            return;
        }

        GrokAcpServerReq *sr = (GrokAcpServerReq *)calloc(1u, sizeof(*sr));
        if (sr) {
            (void)snprintf(sr->req_id, sizeof(sr->req_id), "%s", req_key);
            (void)snprintf(sr->raw_id_json, sizeof(sr->raw_id_json), "%s", raw_id);
            (void)snprintf(sr->session_id, sizeof(sr->session_id), "%s", sid);
            (void)snprintf(sr->method, sizeof(sr->method), "%s", method);
            pthread_mutex_lock(&d->mu);
            sr->next = d->server_reqs;
            d->server_reqs = sr;
            d->last_rpc_ms = monotonic_ms();
            pthread_mutex_unlock(&d->mu);
        }

        if (strcmp(method, "session/request_permission") == 0) {
            gr_run_on_permission(run, req_key, params);
        } else if (strcmp(method, "_x.ai/exit_plan_mode") == 0 ||
                   strcmp(method, "x.ai/exit_plan_mode") == 0) {
            gr_run_on_exit_plan(run, req_key, params);
        } else if (strcmp(method, "_x.ai/ask_user_question") == 0 ||
                   strcmp(method, "x.ai/ask_user_question") == 0) {
            gr_run_on_ask_question(run, req_key, params);
        } else {
            gr_run_on_elicitation(run, req_key, params);
        }
        gr_run_unref(run);
        yyjson_doc_free(doc);
        return;
    }

    yyjson_doc_free(doc);
}

static bool gr_daemon_on_closed_cleanup(GrokAcpDaemon *d) {
    GrokManager *gr = d->gr;
    if (!gr) return false;

    /* Detach daemon from manager slots and mark attached runs dead. */
    GrokRun **affected = NULL;
    size_t aff_n = 0u;
    int slot = d->always_approve ? 1 : 0;
    bool cleared_slot = false;

    pthread_mutex_lock(&gr->mu);
    if (gr->daemons[slot] == d) {
        gr->daemons[slot] = NULL;
        cleared_slot = true;
    }
    size_t keep = 0u;
    for (size_t i = 0u; i < gr->run_count; i++) {
        GrokRun *r = gr->runs[i];
        if (r->daemon == d) {
            GrokRun **g = (GrokRun **)realloc(affected, (aff_n + 1u) * sizeof(*g));
            if (g) {
                affected = g;
                affected[aff_n++] = r; /* transfers manager ref */
            } else {
                gr_run_unref(r);
            }
        } else {
            gr->runs[keep++] = r;
        }
    }
    gr->run_count = keep;
    bool shutting_down = gr->stopping;
    pthread_mutex_unlock(&gr->mu);

    for (size_t i = 0u; i < aff_n; i++) {
        GrokRun *r = affected[i];
        bool was_running = false;
        bool was_cancelled = false;
        char ev_sid[128], ev_title[256], ev_cwd[PATH_MAX];
        pthread_mutex_lock(&r->mu);
        was_running = r->running;
        was_cancelled = r->cancelled;
        r->alive = false;
        r->running = false;
        r->active_prompts = 0;
        for (size_t ri = 0u; ri < r->request_count; ri++) {
            gr_pending_req_free(&r->requests[ri]);
        }
        free(r->requests);
        r->requests = NULL;
        r->request_count = 0u;
        if (was_running && r->session.turn_count > 0u) {
            GrokTurn *last = &r->session.turns[r->session.turn_count - 1u];
            if (strcmp(last->status, "inProgress") == 0) {
                if (was_cancelled) {
                    (void)snprintf(last->status, sizeof(last->status), "interrupted");
                } else {
                    (void)snprintf(last->status, sizeof(last->status), "failed");
                    gr_set_str(&last->error, "Grok Session Stopped");
                }
            }
        }
        (void)snprintf(ev_sid, sizeof(ev_sid), "%s", r->id);
        (void)snprintf(ev_title, sizeof(ev_title), "%s", r->title[0] ? r->title : "Grok");
        (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", r->cwd);
        pthread_mutex_unlock(&r->mu);

        if (was_running) {
            gr_run_set_running_transition(r, false);
        }
        if (!shutting_down) {
            gr_run_publish(r, true);
            if (was_running && !was_cancelled) {
                gr_broadcast_event(gr, ev_sid, "failed", ev_title, "Grok Session Stopped", ev_cwd);
            }
        }
        gr_run_unref(r);
    }
    free(affected);
    return cleared_slot;
}

static void *gr_acp_reader_thread(void *arg) {
    GrokAcpDaemon *d = (GrokAcpDaemon *)arg;
    GrokManager *gr = d->gr;

    StrBuf line_buf;
    strbuf_init(&line_buf);
    bool drop_until_nl = false;
    bool stdout_eof = false;
    bool stderr_eof = (d->stderr_fd < 0);
    char tmp[8192];

    while (!stdout_eof) {
        struct pollfd pfds[2];
        nfds_t nfds = 0u;
        pfds[nfds].fd = d->stdout_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
        int err_idx = -1;
        if (!stderr_eof && d->stderr_fd >= 0) {
            err_idx = (int)nfds;
            pfds[nfds].fd = d->stderr_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(pfds, nfds, 250);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            pthread_mutex_lock(&d->mu);
            bool cl = d->closing;
            pthread_mutex_unlock(&d->mu);
            if (cl) break;
            continue;
        }

        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t en = read(d->stderr_fd, tmp, sizeof(tmp));
            if (en > 0) {
                pthread_mutex_lock(&d->mu);
                size_t take = (size_t)en;
                if (d->stderr_len + take >= GR_STDERR_CAP) {
                    take = GR_STDERR_CAP > d->stderr_len + 1u ? (GR_STDERR_CAP - d->stderr_len - 1u) : 0u;
                }
                if (take > 0u) {
                    memcpy(d->stderr_buf + d->stderr_len, tmp, take);
                    d->stderr_len += take;
                    d->stderr_buf[d->stderr_len] = '\0';
                }
                pthread_mutex_unlock(&d->mu);
            } else if (en == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                stderr_eof = true;
            }
        }

        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(d->stdout_fd, tmp, sizeof(tmp));
            if (n > 0) {
                if (line_buf.len + (size_t)n <= GR_MAX_ACP_LINE_BYTES + 65536u) {
                    (void)strbuf_append(&line_buf, tmp, (size_t)n);
                } else {
                    drop_until_nl = true;
                    line_buf.len = 0u;
                    if (line_buf.data) line_buf.data[0] = '\0';
                }
                while (line_buf.len > 0u) {
                    char *nl = (char *)memchr(line_buf.data, '\n', line_buf.len);
                    if (!nl) {
                        if (line_buf.len > GR_MAX_ACP_LINE_BYTES) {
                            drop_until_nl = true;
                            line_buf.len = 0u;
                            line_buf.data[0] = '\0';
                        }
                        break;
                    }
                    size_t llen = (size_t)(nl - line_buf.data);
                    size_t consume = llen + 1u;
                    if (drop_until_nl) {
                        drop_until_nl = false;
                    } else if (llen > 0u) {
                        gr_acp_handle_line(d, line_buf.data, llen);
                    }
                    size_t rem = line_buf.len - consume;
                    if (rem > 0u) memmove(line_buf.data, line_buf.data + consume, rem);
                    line_buf.len = rem;
                    line_buf.data[rem] = '\0';
                }
            } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                stdout_eof = true;
            }
        }
    }
    strbuf_free(&line_buf);

    /* Close pipes and reap child process group cleanly. */
    pthread_mutex_lock(&d->write_mu);
    if (!d->stdin_closed && d->stdin_fd >= 0) {
        d->stdin_closed = true;
        close(d->stdin_fd);
        d->stdin_fd = -1;
    }
    pthread_mutex_unlock(&d->write_mu);

    if (d->stdout_fd >= 0) { close(d->stdout_fd); d->stdout_fd = -1; }
    if (d->stderr_fd >= 0) { close(d->stderr_fd); d->stderr_fd = -1; }

    pthread_mutex_lock(&d->mu);
    d->reaping_child = true;
    pid_t child_pid = d->pid;
    pthread_mutex_unlock(&d->mu);

    if (child_pid > 0) {
        int status = 0;
        bool reaped = false;
        for (int i = 0; i < 12; i++) {
            pid_t w = waitpid(child_pid, &status, WNOHANG);
            if (w == child_pid || (w < 0 && errno == ECHILD)) { reaped = true; break; }
            struct timespec ts = {0, 25L * 1000L * 1000L};
            nanosleep(&ts, NULL);
        }
        if (!reaped) {
            (void)kill(-child_pid, SIGTERM);
            for (int i = 0; i < 15; i++) {
                pid_t w = waitpid(child_pid, &status, WNOHANG);
                if (w == child_pid || (w < 0 && errno == ECHILD)) { reaped = true; break; }
                struct timespec ts = {0, 50L * 1000L * 1000L};
                nanosleep(&ts, NULL);
            }
        }
        if (!reaped) {
            (void)kill(-child_pid, SIGKILL);
            while (waitpid(child_pid, &status, 0) < 0 && errno == EINTR) {
            }
        }
    }

    pthread_mutex_lock(&d->mu);
    d->pid = -1;
    d->closed = true;
    for (GrokAcpPending *p = d->pending_head; p != NULL; p = p->next) {
        if (!p->done) {
            p->transport_err = true;
            p->done = true;
            (void)snprintf(p->err_msg, sizeof(p->err_msg), "%s",
                           d->stderr_len > 0u ? d->stderr_buf : "Grok ACP Client Closed");
        }
    }
    d->reader_exited = true;
    pthread_cond_broadcast(&d->rpc_cv);
    pthread_cond_broadcast(&d->exit_cv);
    pthread_mutex_unlock(&d->mu);

    bool cleared_slot = gr_daemon_on_closed_cleanup(d);
    if (cleared_slot) {
        gr_daemon_unref(d); /* Release manager slot ref removed atomically in cleanup */
    }
    gr_daemon_unref(d); /* Release reader thread's ref */

    pthread_mutex_lock(&gr->mu);
    gr->active_workers--;
    pthread_cond_broadcast(&gr->stop_cv);
    pthread_mutex_unlock(&gr->mu);
    return NULL;
}

static void gr_daemon_close(GrokAcpDaemon *d) {
    if (!d) return;
    gr_acp_cancel_all_pending(d, NULL);

    pthread_mutex_lock(&d->mu);
    d->closing = true;
    pthread_cond_broadcast(&d->rpc_cv);
    pthread_mutex_unlock(&d->mu);

    pthread_mutex_lock(&d->write_mu);
    if (!d->stdin_closed && d->stdin_fd >= 0) {
        d->stdin_closed = true;
        close(d->stdin_fd);
        d->stdin_fd = -1;
    }
    pthread_mutex_unlock(&d->write_mu);

    /* Wait up to 300ms for graceful EOF exit, then SIGTERM -> 750ms -> SIGKILL process group. */
    struct timespec ts;
    pthread_mutex_lock(&d->mu);
    if (!d->reader_exited) {
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 300L * 1000L * 1000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
        while (!d->reader_exited) {
            if (pthread_cond_timedwait(&d->exit_cv, &d->mu, &ts) == ETIMEDOUT) break;
        }
    }
    bool need_sig = (!d->reader_exited && !d->reaping_child);
    pid_t pid = d->pid;
    pthread_mutex_unlock(&d->mu);

    if (need_sig && pid > 0) {
        (void)kill(-pid, SIGTERM);
        pthread_mutex_lock(&d->mu);
        if (!d->reader_exited) {
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 750L * 1000L * 1000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
            while (!d->reader_exited) {
                if (pthread_cond_timedwait(&d->exit_cv, &d->mu, &ts) == ETIMEDOUT) break;
            }
        }
        need_sig = (!d->reader_exited && !d->reaping_child);
        pid = d->pid;
        pthread_mutex_unlock(&d->mu);
    }

    if (need_sig && pid > 0) {
        (void)kill(-pid, SIGKILL);
    }

    pthread_mutex_lock(&d->mu);
    while (!d->reader_exited) {
        pthread_cond_wait(&d->exit_cv, &d->mu);
    }
    pthread_mutex_unlock(&d->mu);
}

static bool gr_looks_like_auth_err(const char *msg, int rpc_code) {
    if (!msg || msg[0] == '\0') return false;
    static const char *const kNeedles[] = {
        "unauthenticated", "not authenticated", "not signed in", "not logged in",
        "grok login", "cached_token", "cached token", "no auth", "missing token",
        "auth required", "authentication required", "login required", "unauthorized",
    };
    for (size_t i = 0u; i < sizeof(kNeedles) / sizeof(kNeedles[0]); i++) {
        if (strcasestr(msg, kNeedles[i]) != NULL) return true;
    }
    if (rpc_code == -32000 &&
        (strcasestr(msg, "auth") != NULL || strcasestr(msg, "token") != NULL ||
         strcasestr(msg, "login") != NULL)) {
        return true;
    }
    return false;
}

static GrokAcpDaemon *gr_daemon_spawn_and_init(
    GrokManager *gr,
    bool always_approve,
    char *err_buf,
    size_t err_cap
) {
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';

    /* Hard non-negotiable auth guard right before spawning `grok`. */
    if (!grok_has_auth(gr)) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "%s", GR_ERR_SIGN_IN);
        return NULL;
    }

    char bin[PATH_MAX];
    if (!gr_find_binary(gr, bin, sizeof(bin))) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Install Grok CLI (grok) On This Computer");
        return NULL;
    }

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(in_pipe) != 0) return NULL;
    if (pipe(out_pipe) != 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        return NULL;
    }
    if (pipe(err_pipe) != 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        return NULL;
    }
    (void)fcntl(in_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(in_pipe[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_pipe[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(err_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(err_pipe[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    (void)fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

    char **envp = gr_clone_env_with_home(gr->grok_home);
    if (!envp) {
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        return NULL;
    }

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in_pipe[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, err_pipe[1], STDERR_FILENO);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    (void)posix_spawnattr_setpgroup(&attr, 0);

    char *argv_std[] = { bin, (char *)"agent", (char *)"--no-leader", (char *)"stdio", NULL };
    char *argv_yolo[] = {
        bin, (char *)"agent", (char *)"--no-leader", (char *)"--always-approve",
        (char *)"stdio", NULL
    };
    pid_t pid = -1;
    int rc = posix_spawn(&pid, bin, &fa, &attr, always_approve ? argv_yolo : argv_std, envp);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    gr_free_env(envp);

    close(in_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[1]);

    if (rc != 0 || pid <= 0) {
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(err_pipe[0]);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Failed To Start Grok ACP Process");
        return NULL;
    }

    GrokAcpDaemon *d = (GrokAcpDaemon *)calloc(1u, sizeof(*d));
    if (!d) {
        close(in_pipe[1]); close(out_pipe[0]); close(err_pipe[0]);
        (void)kill(-pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        return NULL;
    }
    d->gr = gr;
    d->always_approve = always_approve;
    d->pid = pid;
    d->stdin_fd = in_pipe[1];
    d->stdout_fd = out_pipe[0];
    d->stderr_fd = err_pipe[0];
    d->refcount = 2; /* 1 for caller, 1 for reader thread */
    d->last_rpc_ms = monotonic_ms();
    (void)snprintf(d->default_auth_method, sizeof(d->default_auth_method), "cached_token");
    pthread_mutex_init(&d->write_mu, NULL);
    pthread_mutex_init(&d->mu, NULL);
    pthread_cond_init(&d->rpc_cv, NULL);
    pthread_cond_init(&d->exit_cv, NULL);

    pthread_mutex_lock(&gr->mu);
    gr->active_workers++;
    pthread_mutex_unlock(&gr->mu);

    pthread_t rtid;
    if (pthread_create(&rtid, NULL, gr_acp_reader_thread, d) != 0) {
        pthread_mutex_lock(&gr->mu);
        gr->active_workers--;
        pthread_cond_broadcast(&gr->stop_cv);
        pthread_mutex_unlock(&gr->mu);
        close(d->stdin_fd); close(d->stdout_fd); close(d->stderr_fd);
        (void)kill(-pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        d->refcount = 1;
        gr_daemon_unref(d);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Failed To Start Grok ACP Reader");
        return NULL;
    }
    (void)pthread_detach(rtid);

    /* Step 1: initialize handshake */
    yyjson_mut_doc *idoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *iparams = yyjson_mut_obj(idoc);
    yyjson_mut_obj_add_int(idoc, iparams, "protocolVersion", 1);
    yyjson_mut_val *cinfo = yyjson_mut_obj(idoc);
    yyjson_mut_obj_add_str(idoc, cinfo, "name", "fastcontrol");
    yyjson_mut_obj_add_str(idoc, cinfo, "version", "0.2.35");
    yyjson_mut_obj_add_val(idoc, iparams, "clientInfo", cinfo);
    yyjson_mut_obj_add_val(idoc, iparams, "clientCapabilities", yyjson_mut_obj(idoc));

    yyjson_doc *init_resp = NULL;
    int rpc_code = 0;
    char call_err[256] = {0};
    bool ok = gr_acp_call_doc(d, "initialize", idoc, iparams, GR_CALL_TIMEOUT_MS,
                              &init_resp, &rpc_code, call_err, sizeof(call_err));
    yyjson_mut_doc_free(idoc);
    if (!ok) {
        gr_daemon_close(d);
        gr_daemon_unref(d);
        if (err_buf) {
            (void)snprintf(err_buf, err_cap, "%s",
                           gr_looks_like_auth_err(call_err, rpc_code) ? GR_ERR_SIGN_IN : call_err);
        }
        return NULL;
    }

    yyjson_val *ires = yyjson_obj_get(yyjson_doc_get_root(init_resp), "result");
    bool has_auth_methods = false;
    if (ires && yyjson_is_obj(ires)) {
        yyjson_val *ac = yyjson_obj_get(ires, "agentCapabilities");
        yyjson_val *sc = yyjson_is_obj(ac) ? yyjson_obj_get(ac, "sessionCapabilities") : NULL;
        if (!sc && yyjson_is_obj(ac)) sc = yyjson_obj_get(ac, "session_capabilities");
        yyjson_val *res_cap = yyjson_is_obj(sc) ? yyjson_obj_get(sc, "resume") : NULL;
        d->supports_resume = (res_cap != NULL && !yyjson_is_null(res_cap) &&
                              !(yyjson_is_bool(res_cap) && !yyjson_get_bool(res_cap)));
        yyjson_val *auth_cap = yyjson_is_obj(ac) ? yyjson_obj_get(ac, "auth") : NULL;
        d->has_auth_cap = (auth_cap != NULL && !yyjson_is_null(auth_cap) &&
                           !(yyjson_is_bool(auth_cap) && !yyjson_get_bool(auth_cap)));
        yyjson_val *am = yyjson_obj_get(ires, "authMethods");
        has_auth_methods = (am && yyjson_is_arr(am) && yyjson_arr_size(am) > 0u);

        yyjson_val *imeta = yyjson_obj_get(ires, "_meta");
        if (imeta && yyjson_is_obj(imeta)) {
            const char *dam = gr_jstr(imeta, "defaultAuthMethodId");
            if (dam[0] != '\0') {
                (void)snprintf(d->default_auth_method, sizeof(d->default_auth_method), "%s", dam);
            }
            d->grok_shell = gr_jbool(imeta, "grokShell", false);
            yyjson_val *ms = yyjson_obj_get(imeta, "modelState");
            if (ms && yyjson_is_obj(ms)) {
                gr_update_catalog_from_models_val(gr, ms);
            }
        }
    }
    yyjson_doc_free(init_resp);

    /* Step 2: authenticate */
    yyjson_mut_doc *adoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *aparams = yyjson_mut_obj(adoc);
    yyjson_mut_obj_add_strcpy(adoc, aparams, "methodId", d->default_auth_method);
    rpc_code = 0;
    call_err[0] = '\0';
    ok = gr_acp_call_doc(d, "authenticate", adoc, aparams, GR_CALL_TIMEOUT_MS,
                         NULL, &rpc_code, call_err, sizeof(call_err));
    yyjson_mut_doc_free(adoc);
    if (!ok) {
        bool allow_skip = (rpc_code == -32601 && !d->has_auth_cap && !has_auth_methods);
        if (!allow_skip) {
            gr_daemon_close(d);
            gr_daemon_unref(d);
            if (err_buf) {
                (void)snprintf(err_buf, err_cap, "%s",
                               gr_looks_like_auth_err(call_err, rpc_code) ? GR_ERR_SIGN_IN : call_err);
            }
            return NULL;
        }
    }

    return d;
}

static GrokAcpDaemon *gr_ensure_daemon(
    GrokManager *gr,
    bool always_approve,
    char *err_buf,
    size_t err_cap
) {
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';
    if (!grok_has_auth(gr)) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "%s", GR_ERR_SIGN_IN);
        return NULL;
    }

    int slot = always_approve ? 1 : 0;
    for (;;) {
        pthread_mutex_lock(&gr->mu);
        if (gr->stopping) {
            pthread_mutex_unlock(&gr->mu);
            if (err_buf) (void)snprintf(err_buf, err_cap, "Relay Is Shutting Down");
            return NULL;
        }
        GrokAcpDaemon *existing = gr->daemons[slot];
        if (existing) {
            pthread_mutex_lock(&existing->mu);
            bool alive = !existing->closed && !existing->closing;
            if (alive) {
                existing->refcount++;
                existing->idle_since_ms = 0u;
                existing->last_rpc_ms = monotonic_ms();
            }
            pthread_mutex_unlock(&existing->mu);
            if (alive) {
                pthread_mutex_unlock(&gr->mu);
                return existing;
            }
        }
        if (gr->daemon_dialing[slot]) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100L * 1000L * 1000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
            (void)pthread_cond_timedwait(&gr->stop_cv, &gr->mu, &ts);
            pthread_mutex_unlock(&gr->mu);
            continue;
        }
        gr->daemon_dialing[slot] = true;
        pthread_mutex_unlock(&gr->mu);

        GrokAcpDaemon *fresh = gr_daemon_spawn_and_init(gr, always_approve, err_buf, err_cap);

        pthread_mutex_lock(&gr->mu);
        gr->daemon_dialing[slot] = false;
        if (!fresh) {
            pthread_cond_broadcast(&gr->stop_cv);
            pthread_mutex_unlock(&gr->mu);
            return NULL;
        }
        if (gr->stopping) {
            pthread_cond_broadcast(&gr->stop_cv);
            pthread_mutex_unlock(&gr->mu);
            gr_daemon_close(fresh);
            gr_daemon_unref(fresh);
            if (err_buf) (void)snprintf(err_buf, err_cap, "Relay Is Shutting Down");
            return NULL;
        }
        GrokAcpDaemon *old = gr->daemons[slot];
        gr_daemon_ref(fresh); /* manager slot ref */
        gr->daemons[slot] = fresh;
        pthread_cond_broadcast(&gr->stop_cv);
        pthread_mutex_unlock(&gr->mu);

        if (old) {
            gr_daemon_close(old);
            gr_daemon_unref(old);
        }
        return fresh;
    }
}

/* --- ACP session control helpers --- */

static void gr_add_session_meta(yyjson_mut_doc *doc, yyjson_mut_val *params, const char *perm_mode) {
    yyjson_mut_val *meta = yyjson_mut_obj(doc);
    bool yolo = (perm_mode && strcmp(perm_mode, "bypassPermissions") == 0);
    bool auto_m = (perm_mode && strcmp(perm_mode, "auto") == 0);
    yyjson_mut_obj_add_bool(doc, meta, "yoloMode", yolo);
    yyjson_mut_obj_add_bool(doc, meta, "autoMode", auto_m);
    yyjson_mut_obj_add_val(doc, params, "_meta", meta);
}

/*
 * Applies live Grok permission mode changes using non-blocking _x.ai
 * notifications (matching grok_ops.go: real Grok CLI hangs on session/set_mode).
 */
static bool gr_apply_mode_notifications(GrokAcpDaemon *d, const char *sid,
                                        const char *prev_mode, const char *next_mode) {
    if (!d || !sid || sid[0] == '\0') return false;
    const char *prev = (prev_mode && prev_mode[0]) ? prev_mode : "default";
    const char *next = (next_mode && next_mode[0]) ? next_mode : "default";

    if (strcmp(next, "plan") == 0) {
        if (strcmp(prev, "plan") != 0) {
            if (strcmp(prev, "default") != 0) {
                yyjson_mut_doc *ydoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *yp = yyjson_mut_obj(ydoc);
                yyjson_mut_obj_add_strcpy(ydoc, yp, "sessionId", sid);
                yyjson_mut_obj_add_bool(ydoc, yp, "yolo_mode", false);
                yyjson_mut_obj_add_bool(ydoc, yp, "auto_mode", false);
                yyjson_mut_obj_add_str(ydoc, yp, "permission_mode", "plan");
                bool ok = gr_acp_notify(d, "_x.ai/yolo_mode_changed", ydoc, yp);
                yyjson_mut_doc_free(ydoc);
                if (!ok) return false;
            }
            yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *pp = yyjson_mut_obj(pdoc);
            yyjson_mut_obj_add_strcpy(pdoc, pp, "sessionId", sid);
            bool ok = gr_acp_notify(d, "_x.ai/toggle_plan_mode", pdoc, pp);
            yyjson_mut_doc_free(pdoc);
            return ok;
        }
        return true;
    }

    if (strcmp(prev, "plan") == 0) {
        yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *pp = yyjson_mut_obj(pdoc);
        yyjson_mut_obj_add_strcpy(pdoc, pp, "sessionId", sid);
        bool ok = gr_acp_notify(d, "_x.ai/toggle_plan_mode", pdoc, pp);
        yyjson_mut_doc_free(pdoc);
        if (!ok) return false;
    }

    yyjson_mut_doc *ydoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *yp = yyjson_mut_obj(ydoc);
    yyjson_mut_obj_add_strcpy(ydoc, yp, "sessionId", sid);
    yyjson_mut_obj_add_bool(ydoc, yp, "yolo_mode", strcmp(next, "bypassPermissions") == 0);
    yyjson_mut_obj_add_bool(ydoc, yp, "auto_mode", strcmp(next, "auto") == 0);
    yyjson_mut_obj_add_strcpy(ydoc, yp, "permission_mode", next);
    bool ok = gr_acp_notify(d, "_x.ai/yolo_mode_changed", ydoc, yp);
    yyjson_mut_doc_free(ydoc);
    return ok;
}

static bool gr_acp_set_config_option(
    GrokAcpDaemon *d,
    const char *sid,
    const char *config_id,
    const char *value,
    int *out_rpc_code,
    char *err_buf,
    size_t err_cap
) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *p = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, p, "sessionId", sid);
    yyjson_mut_obj_add_strcpy(doc, p, "configId", config_id);
    yyjson_mut_obj_add_strcpy(doc, p, "value", value ? value : "");
    bool ok = gr_acp_call_doc(d, "session/set_config_option", doc, p, GR_CALL_TIMEOUT_MS,
                              NULL, out_rpc_code, err_buf, err_cap);
    yyjson_mut_doc_free(doc);
    return ok;
}

static bool gr_acp_set_model(
    GrokAcpDaemon *d,
    const char *sid,
    const char *model,
    char *err_buf,
    size_t err_cap
) {
    int code = 0;
    if (gr_acp_set_config_option(d, sid, "model", model, &code, err_buf, err_cap)) {
        return true;
    }
    if (code != -32601) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *p = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, p, "sessionId", sid);
    yyjson_mut_obj_add_strcpy(doc, p, "modelId", model);
    bool ok = gr_acp_call_doc(d, "session/set_model", doc, p, GR_CALL_TIMEOUT_MS,
                              NULL, NULL, err_buf, err_cap);
    yyjson_mut_doc_free(doc);
    return ok;
}

static void gr_apply_session_state_to_run(GrokRun *run, yyjson_val *res) {
    if (!run || !res || !yyjson_is_obj(res)) return;
    pthread_mutex_lock(&run->mu);
    yyjson_val *opts = yyjson_obj_get(res, "configOptions");
    if (opts && yyjson_is_arr(opts)) {
        size_t i = 0u, mx = 0u;
        yyjson_val *el = NULL;
        yyjson_arr_foreach(opts, i, mx, el) {
            if (!yyjson_is_obj(el)) continue;
            const char *oid = gr_jstr(el, "id");
            const char *val = gr_jstr(el, "currentValue");
            if (strcmp(oid, "model") == 0 && val[0] != '\0') {
                (void)snprintf(run->model, sizeof(run->model), "%s", val);
            } else if ((strcmp(oid, "reasoning_effort") == 0 || strcmp(oid, "thought_level") == 0) &&
                       val[0] != '\0') {
                gr_lower_copy(val, run->effort, sizeof(run->effort));
            }
        }
    }
    yyjson_val *models = yyjson_obj_get(res, "models");
    if (models && yyjson_is_obj(models)) {
        const char *cm = gr_jstr(models, "currentModelId");
        if (cm[0] != '\0' && run->model[0] == '\0') {
            (void)snprintf(run->model, sizeof(run->model), "%s", cm);
        }
    }
    yyjson_val *meta = yyjson_obj_get(res, "_meta");
    yyjson_val *detail = yyjson_is_obj(meta) ? yyjson_obj_get(meta, "x.ai/sessionDetail") : NULL;
    if (detail && yyjson_is_obj(detail)) {
        const char *dt = gr_jstr(detail, "title");
        if (dt[0] != '\0' && run->title[0] == '\0') {
            gr_trim_copy(dt, run->title, sizeof(run->title));
        }
        const char *dm = gr_jstr(detail, "currentModelId");
        if (dm[0] != '\0' && run->model[0] == '\0') {
            (void)snprintf(run->model, sizeof(run->model), "%s", dm);
        }
    }
    pthread_mutex_unlock(&run->mu);

    if (models && yyjson_is_obj(models)) {
        gr_update_catalog_from_models_val(run->gr, models);
    }
}

static bool gr_apply_session_prefs(
    GrokRun *run,
    const char *model,
    const char *effort,
    const char *perm_mode,
    bool strict,
    bool fresh_session,
    char *err_buf,
    size_t err_cap
) {
    char sid[128], cur_model[128], cur_effort[32], cur_mode[32];
    pthread_mutex_lock(&run->mu);
    GrokAcpDaemon *d = run->daemon;
    if (d) gr_daemon_ref(d);
    (void)snprintf(sid, sizeof(sid), "%s", run->id);
    (void)snprintf(cur_model, sizeof(cur_model), "%s", run->model);
    (void)snprintf(cur_effort, sizeof(cur_effort), "%s", run->effort);
    (void)snprintf(cur_mode, sizeof(cur_mode), "%s", run->permission_mode);
    pthread_mutex_unlock(&run->mu);

    if (!d) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Grok Session Is Not Active");
        return false;
    }

    bool ok = true;
    if (model && model[0] != '\0' && strcmp(model, cur_model) != 0) {
        if (!gr_acp_set_model(d, sid, model, err_buf, err_cap)) {
            if (strict) ok = false;
        } else {
            pthread_mutex_lock(&run->mu);
            (void)snprintf(run->model, sizeof(run->model), "%s", model);
            pthread_mutex_unlock(&run->mu);
        }
    }
    if (ok && effort && effort[0] != '\0' && strcasecmp(effort, cur_effort) != 0) {
        char low_e[32];
        gr_lower_copy(effort, low_e, sizeof(low_e));
        if (!gr_acp_set_config_option(d, sid, "reasoning_effort", low_e, NULL, err_buf, err_cap)) {
            if (strict) ok = false;
        } else {
            pthread_mutex_lock(&run->mu);
            (void)snprintf(run->effort, sizeof(run->effort), "%s", low_e);
            pthread_mutex_unlock(&run->mu);
        }
    }
    if (ok && perm_mode && perm_mode[0] != '\0') {
        const char *norm = gr_normalize_permission_mode(perm_mode);
        if (norm[0] != '\0') {
            bool mode_ok = true;
            if (fresh_session) {
                if (strcmp(norm, "plan") == 0) {
                    yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
                    yyjson_mut_val *pp = yyjson_mut_obj(pdoc);
                    yyjson_mut_obj_add_strcpy(pdoc, pp, "sessionId", sid);
                    mode_ok = gr_acp_notify(d, "_x.ai/toggle_plan_mode", pdoc, pp);
                    yyjson_mut_doc_free(pdoc);
                } else if (strcmp(norm, "acceptEdits") == 0) {
                    mode_ok = gr_apply_mode_notifications(d, sid, "default", "acceptEdits");
                }
            } else if (strcmp(norm, cur_mode) != 0 || strcmp(norm, "plan") == 0 ||
                       strcmp(norm, "acceptEdits") == 0) {
                mode_ok = gr_apply_mode_notifications(d, sid, cur_mode, norm);
            }
            if (!mode_ok && strict) {
                if (err_buf) (void)snprintf(err_buf, err_cap, "Could Not Apply Grok Execution Mode");
                ok = false;
            } else {
                pthread_mutex_lock(&run->mu);
                (void)snprintf(run->permission_mode, sizeof(run->permission_mode), "%s", norm);
                pthread_mutex_unlock(&run->mu);
            }
        }
    }
    gr_daemon_unref(d);
    return ok;
}

static void gr_run_detach_and_close(GrokRun *run, uint64_t close_timeout_ms) {
    if (!run) return;
    bool was_running = false;
    char sid[128] = {0};
    GrokAcpDaemon *d = NULL;

    pthread_mutex_lock(&run->mu);
    was_running = run->running;
    run->alive = false;
    run->running = false;
    run->active_prompts = 0;
    (void)snprintf(sid, sizeof(sid), "%s", run->id);
    d = run->daemon;
    if (d) gr_daemon_ref(d);
    pthread_mutex_unlock(&run->mu);

    if (was_running) {
        gr_run_set_running_transition(run, false);
    }

    if (d) {
        gr_acp_cancel_all_pending(d, sid);
        if (sid[0] != '\0' && close_timeout_ms > 0u) {
            yyjson_mut_doc *cdoc = yyjson_mut_doc_new(NULL);
            if (cdoc) {
                yyjson_mut_val *cp = yyjson_mut_obj(cdoc);
                yyjson_mut_obj_add_strcpy(cdoc, cp, "sessionId", sid);
                (void)gr_acp_call_doc(d, "session/close", cdoc, cp, close_timeout_ms,
                                      NULL, NULL, NULL, 0u);
                yyjson_mut_doc_free(cdoc);
            }
        }
        pthread_mutex_lock(&d->mu);
        if (d->attached_runs > 0u) d->attached_runs--;
        if (d->attached_runs == 0u && d->pending_new == 0) {
            d->idle_since_ms = monotonic_ms();
        }
        pthread_mutex_unlock(&d->mu);
        gr_daemon_unref(d);
    }
}

/* --- Session discovery & threads serialization --- */

static int gr_thread_cmp(const void *a, const void *b) {
    const GrokThread *ta = (const GrokThread *)a;
    const GrokThread *tb = (const GrokThread *)b;
    if (ta->recency_ms != tb->recency_ms) {
        return tb->recency_ms > ta->recency_ms ? 1 : -1;
    }
    return strcmp(ta->id, tb->id);
}

static void gr_append_thread_json(
    yyjson_mut_doc *doc,
    yyjson_mut_val *arr,
    const GrokThread *t,
    const GrokPref *pref,
    const GrokRun *live_run
) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, o, "provider", "grok");
    yyjson_mut_obj_add_strcpy(doc, o, "id", t->id);
    yyjson_mut_obj_add_strcpy(doc, o, "title", t->title[0] ? t->title : "Grok Session");
    if (pref && pref->display_title[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "displayTitle", pref->display_title);
    }
    yyjson_mut_obj_add_strcpy(doc, o, "preview", t->preview[0] ? t->preview : t->title);
    yyjson_mut_obj_add_strcpy(doc, o, "cwd", t->cwd);
    yyjson_mut_obj_add_str(doc, o, "source", "grok");
    yyjson_mut_obj_add_strcpy(doc, o, "origin", t->origin[0] ? t->origin : "app");
    if (t->branch[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "branch", t->branch);
    }
    if (pref && pref->pinned) {
        yyjson_mut_obj_add_bool(doc, o, "pinned", true);
    }

    bool live = false;
    bool running = false;
    bool attention = false;
    int64_t recency = t->recency_ms;
    int64_t turn_at = 0;
    const char *m_use = (pref && pref->model[0] != '\0') ? pref->model : t->model;
    const char *e_use = (pref && pref->has_effort) ? pref->effort : t->effort;
    char run_model[128] = {0};
    char run_effort[32] = {0};
    char run_last_msg[300] = {0};
    char run_last_err[300] = {0};

    if (live_run) {
        GrokRun *mr = (GrokRun *)live_run;
        pthread_mutex_lock(&mr->mu);
        live = mr->alive;
        running = mr->running;
        attention = (mr->request_count > 0u);
        if (mr->recency_ms > recency) recency = mr->recency_ms;
        turn_at = mr->turn_started_ms;
        if (mr->model[0] != '\0') (void)snprintf(run_model, sizeof(run_model), "%s", mr->model);
        if (mr->effort[0] != '\0') (void)snprintf(run_effort, sizeof(run_effort), "%s", mr->effort);
        if (mr->last_msg[0] != '\0') (void)snprintf(run_last_msg, sizeof(run_last_msg), "%s", mr->last_msg);
        if (mr->last_err[0] != '\0') (void)snprintf(run_last_err, sizeof(run_last_err), "%s", mr->last_err);
        pthread_mutex_unlock(&mr->mu);
        if (run_model[0] != '\0') m_use = run_model;
        if (run_effort[0] != '\0') e_use = run_effort;
    }

    yyjson_mut_obj_add_sint(doc, o, "recency", recency);
    yyjson_mut_obj_add_bool(doc, o, "active", t->active || live || running || t->external);
    yyjson_mut_obj_add_bool(doc, o, "live", live);
    yyjson_mut_obj_add_bool(doc, o, "running", running);
    if (attention) yyjson_mut_obj_add_bool(doc, o, "attention", true);
    if (turn_at > 0) yyjson_mut_obj_add_sint(doc, o, "turnAt", turn_at);
    if (m_use[0] != '\0') yyjson_mut_obj_add_strcpy(doc, o, "model", m_use);
    if (e_use[0] != '\0') yyjson_mut_obj_add_strcpy(doc, o, "effort", e_use);
    if (run_last_msg[0] != '\0') yyjson_mut_obj_add_strcpy(doc, o, "lastMsg", run_last_msg);
    if (run_last_err[0] != '\0') yyjson_mut_obj_add_strcpy(doc, o, "lastErr", run_last_err);

    if (t->cwd[0] != '\0') {
        char gid[80];
        gr_make_group_id(t->cwd, gid, sizeof(gid));
        yyjson_mut_val *gids = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_strcpy(doc, gids, gid);
        yyjson_mut_obj_add_val(doc, o, "groupIds", gids);
    }
    yyjson_mut_arr_add_val(arr, o);
}

static void gr_scan_sessions_locked(GrokManager *gr, bool force) {
    uint64_t now_ms = monotonic_ms();
    if (!force && gr->last_scan_ms > 0u && (now_ms - gr->last_scan_ms) < 5000u) {
        return;
    }

    char sess_root[PATH_MAX];
    (void)snprintf(sess_root, sizeof(sess_root), "%s/sessions", gr->grok_home);
    DIR *top = opendir(sess_root);
    if (!top) {
        gr->last_scan_ms = now_ms;
        return;
    }

    GrokThread *list = NULL;
    size_t count = 0u;
    size_t cap = 0u;
    int64_t now_unix_ms = unix_time_ms();

    struct dirent *proj_ent;
    while ((proj_ent = readdir(top)) != NULL) {
        if (proj_ent->d_name[0] == '.') continue;
        char proj_path[PATH_MAX];
        int pn = snprintf(proj_path, sizeof(proj_path), "%s/%s", sess_root, proj_ent->d_name);
        if (pn <= 0 || (size_t)pn >= sizeof(proj_path)) continue;
        struct stat pst;
        if (stat(proj_path, &pst) != 0 || !S_ISDIR(pst.st_mode)) continue;

        DIR *pdir = opendir(proj_path);
        if (!pdir) continue;
        struct dirent *sent;
        while ((sent = readdir(pdir)) != NULL) {
            if (sent->d_name[0] == '.') continue;
            char sdir[PATH_MAX];
            int sn = snprintf(sdir, sizeof(sdir), "%s/%s", proj_path, sent->d_name);
            if (sn <= 0 || (size_t)sn >= sizeof(sdir)) continue;
            char sum_path[PATH_MAX];
            int smn = snprintf(sum_path, sizeof(sum_path), "%s/summary.json", sdir);
            if (smn <= 0 || (size_t)smn >= sizeof(sum_path)) continue;

            size_t rlen = 0u;
            char *raw = gr_read_file_bounded(sum_path, 262144u, &rlen);
            if (!raw) continue;
            yyjson_doc *doc = yyjson_read(raw, rlen, 0);
            free(raw);
            if (!doc) continue;

            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *info = yyjson_obj_get(root, "info");
            const char *sid = gr_jstr(info, "id");
            if (sid[0] == '\0') sid = sent->d_name;
            const char *cwd = gr_jstr(info, "cwd");
            const char *title = gr_jstr(root, "generated_title");
            if (title[0] == '\0') title = gr_jstr(root, "session_summary");
            const char *summary = gr_jstr(root, "session_summary");
            const char *model = gr_jstr(root, "current_model_id");
            const char *effort = gr_jstr(root, "reasoning_effort");
            const char *branch = gr_jstr(root, "head_branch");
            const char *kind = gr_jstr(root, "session_kind");
            int64_t upd = gr_parse_rfc3339_ms(gr_jstr(root, "last_active_at"));
            if (upd == 0) upd = gr_parse_rfc3339_ms(gr_jstr(root, "updated_at"));
            int64_t crt = gr_parse_rfc3339_ms(gr_jstr(root, "created_at"));
            if (upd == 0) upd = crt;

            if (count == cap) {
                size_t ncap = cap > 0u ? cap * 2u : 32u;
                GrokThread *g = (GrokThread *)realloc(list, ncap * sizeof(*list));
                if (g) { list = g; cap = ncap; }
            }
            if (count < cap) {
                GrokThread *t = &list[count++];
                memset(t, 0, sizeof(*t));
                (void)snprintf(t->id, sizeof(t->id), "%s", sid);
                (void)snprintf(t->title, sizeof(t->title), "%s", title[0] ? title : "Grok Session");
                (void)snprintf(t->preview, sizeof(t->preview), "%s", summary[0] ? summary : t->title);
                (void)snprintf(t->cwd, sizeof(t->cwd), "%s", cwd);
                (void)snprintf(t->session_dir, sizeof(t->session_dir), "%s", sdir);
                (void)snprintf(t->model, sizeof(t->model), "%s", model);
                (void)snprintf(t->effort, sizeof(t->effort), "%s", effort);
                (void)snprintf(t->branch, sizeof(t->branch), "%s", branch);
                (void)snprintf(t->origin, sizeof(t->origin), "%s",
                               (strcmp(kind, "automated") == 0 || strcmp(kind, "subagent") == 0 ||
                                strcmp(kind, "headless") == 0) ? "cli" : "app");
                t->recency_ms = upd;
                t->created_ms = crt;
                t->external = gr_find_external_holder(gr, sid, NULL);
                t->active = t->external || (upd > 0 && (now_unix_ms - upd) < 15LL * 60LL * 1000LL);
            }
            yyjson_doc_free(doc);
        }
        closedir(pdir);
    }
    closedir(top);

    if (count > 1u) {
        qsort(list, count, sizeof(*list), gr_thread_cmp);
    }
    free(gr->threads);
    gr->threads = list;
    gr->thread_count = count;
    gr->last_scan_ms = now_ms;
}

static GrokRun *gr_find_run_locked(GrokManager *gr, const char *id) {
    for (size_t i = 0u; i < gr->run_count; i++) {
        if (strcmp(gr->runs[i]->id, id) == 0) return gr->runs[i];
    }
    return NULL;
}

static char *gr_build_threads_json_locked(GrokManager *gr, size_t *out_len) {
    if (out_len) *out_len = 0u;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "threads");
    yyjson_mut_obj_add_str(doc, root, "provider", "grok");
    yyjson_mut_val *tarr = yyjson_mut_arr(doc);

    typedef struct GrGrp {
        char cwd[PATH_MAX];
        char gid[80];
        char origin[16];
    } GrGrp;
    GrGrp *grps = NULL;
    size_t gcount = 0u;
    size_t gcap = 0u;

    /* Emit live in-memory runs that haven't appeared on disk yet. */
    for (size_t ri = 0u; ri < gr->run_count; ri++) {
        GrokRun *r = gr->runs[ri];
        bool on_disk = false;
        for (size_t ti = 0u; ti < gr->thread_count; ti++) {
            if (strcmp(gr->threads[ti].id, r->id) == 0) { on_disk = true; break; }
        }
        if (on_disk) continue;
        const GrokPref *pref = gr_find_pref_locked(gr, r->id);
        if (pref && pref->archived) continue;
        GrokThread synth;
        memset(&synth, 0, sizeof(synth));
        pthread_mutex_lock(&r->mu);
        (void)snprintf(synth.id, sizeof(synth.id), "%s", r->id);
        (void)snprintf(synth.title, sizeof(synth.title), "%s", r->title[0] ? r->title : "New Chat");
        (void)snprintf(synth.preview, sizeof(synth.preview), "%s", synth.title);
        (void)snprintf(synth.cwd, sizeof(synth.cwd), "%s", r->cwd);
        (void)snprintf(synth.model, sizeof(synth.model), "%s", r->model);
        (void)snprintf(synth.effort, sizeof(synth.effort), "%s", r->effort);
        (void)snprintf(synth.origin, sizeof(synth.origin), "app");
        synth.recency_ms = r->recency_ms > 0 ? r->recency_ms : unix_time_ms();
        synth.active = true;
        pthread_mutex_unlock(&r->mu);
        gr_append_thread_json(doc, tarr, &synth, pref, r);
    }

    for (size_t i = 0u; i < gr->thread_count; i++) {
        const GrokThread *t = &gr->threads[i];
        const GrokPref *pref = gr_find_pref_locked(gr, t->id);
        if (pref && pref->archived) continue;
        const GrokRun *live_run = gr_find_run_locked(gr, t->id);

        gr_append_thread_json(doc, tarr, t, pref, live_run);
        if (t->cwd[0] != '\0') {
            bool found = false;
            for (size_t gi = 0u; gi < gcount; gi++) {
                if (strcmp(grps[gi].cwd, t->cwd) == 0) { found = true; break; }
            }
            if (!found) {
                if (gcount == gcap) {
                    size_t ncap = gcap > 0u ? gcap * 2u : 16u;
                    GrGrp *ng = (GrGrp *)realloc(grps, ncap * sizeof(*grps));
                    if (ng) { grps = ng; gcap = ncap; }
                }
                if (gcount < gcap) {
                    GrGrp *g = &grps[gcount++];
                    (void)snprintf(g->cwd, sizeof(g->cwd), "%s", t->cwd);
                    gr_make_group_id(t->cwd, g->gid, sizeof(g->gid));
                    (void)snprintf(g->origin, sizeof(g->origin), "%s", t->origin);
                }
            }
        }
    }
    yyjson_mut_obj_add_val(doc, root, "threads", tarr);

    yyjson_mut_val *garr = yyjson_mut_arr(doc);
    for (size_t gi = 0u; gi < gcount; gi++) {
        yyjson_mut_val *go = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, go, "id", grps[gi].gid);
        yyjson_mut_obj_add_strcpy(doc, go, "name", gr_path_basename(grps[gi].cwd));
        yyjson_mut_obj_add_str(doc, go, "kind", "project");
        yyjson_mut_obj_add_int(doc, go, "order", (int)gi);
        yyjson_mut_val *rarr = yyjson_mut_arr(doc);
        yyjson_mut_arr_add_strcpy(doc, rarr, grps[gi].cwd);
        yyjson_mut_obj_add_val(doc, go, "roots", rarr);
        yyjson_mut_obj_add_strcpy(doc, go, "origin", grps[gi].origin[0] ? grps[gi].origin : "app");
        yyjson_mut_arr_add_val(garr, go);
    }
    free(grps);
    yyjson_mut_obj_add_val(doc, root, "groups", garr);

    char *json = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    return json;
}

static bool gr_find_session_snapshot(
    GrokManager *gr,
    const char *id,
    GrokThread *out_snap,
    GrokPref *out_pref,
    char out_home[PATH_MAX]
) {
    memset(out_snap, 0, sizeof(*out_snap));
    memset(out_pref, 0, sizeof(*out_pref));
    if (out_home) out_home[0] = '\0';
    if (!gr || !id || id[0] == '\0') return false;

    bool found = false;
    pthread_mutex_lock(&gr->mu);
    gr_scan_sessions_locked(gr, false);
    for (size_t i = 0u; i < gr->thread_count; i++) {
        if (strcmp(gr->threads[i].id, id) == 0) {
            *out_snap = gr->threads[i];
            found = true;
            break;
        }
    }
    if (!found) {
        gr_scan_sessions_locked(gr, true);
        for (size_t i = 0u; i < gr->thread_count; i++) {
            if (strcmp(gr->threads[i].id, id) == 0) {
                *out_snap = gr->threads[i];
                found = true;
                break;
            }
        }
    }
    const GrokPref *pref = gr_find_pref_locked(gr, id);
    if (pref) *out_pref = *pref;
    if (out_home) (void)snprintf(out_home, PATH_MAX, "%s", gr->home_dir);
    pthread_mutex_unlock(&gr->mu);
    return found && out_snap->session_dir[0] != '\0';
}

static void gr_broadcast_threads(GrokManager *gr) {
    if (!gr || !gr->hub) return;
    pthread_mutex_lock(&gr->mu);
    gr_scan_sessions_locked(gr, true);
    size_t len = 0u;
    char *json = gr_build_threads_json_locked(gr, &len);
    pthread_mutex_unlock(&gr->mu);
    if (json) {
        hub_broadcast_all(gr->hub, json, len);
        free(json);
    }
}

/* --- Open / More / Diff (live-first, disk fallback, NEVER spawns grok) --- */

static bool gr_open_session(GrokManager *gr, Client *client, const char *id, bool is_more) {
    if (!gr || !client || !id || id[0] == '\0') return false;
    gr_watch_add(gr, client, id, is_more);

    GrokRun *run = gr_find_run_ref(gr, id);
    if (run) {
        GrokPref pref_copy;
        memset(&pref_copy, 0, sizeof(pref_copy));
        bool has_pref = false;
        bool allow_full = true;
        pthread_mutex_lock(&gr->mu);
        allow_full = gr->allow_full_access;
        const GrokPref *pp = gr_find_pref_locked(gr, id);
        if (pp) { pref_copy = *pp; has_pref = true; }
        pthread_mutex_unlock(&gr->mu);

        pthread_mutex_lock(&run->mu);
        bool alive = run->alive;
        if (alive) {
            run->last_activity_ms = monotonic_ms();
            run->unwatched_since_ms = 0u;
            size_t start_idx = 0u;
            bool has_older = false;
            if (!is_more && run->session.turn_count > GR_OPEN_WINDOW_TURNS) {
                start_idx = run->session.turn_count - GR_OPEN_WINDOW_TURNS;
                has_older = true;
            }
            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            if (doc) {
                yyjson_mut_val *root = yyjson_mut_obj(doc);
                yyjson_mut_doc_set_root(doc, root);
                yyjson_mut_obj_add_str(doc, root, "t", "open");
                yyjson_mut_obj_add_str(doc, root, "provider", "grok");
                yyjson_mut_obj_add_strcpy(doc, root, "id", run->id);
                if (is_more) yyjson_mut_obj_add_bool(doc, root, "more", true);
                yyjson_mut_val *tarr = yyjson_mut_arr(doc);
                for (size_t ti = start_idx; ti < run->session.turn_count; ti++) {
                    yyjson_mut_arr_add_val(tarr, gr_turn_to_json(doc, &run->session.turns[ti]));
                }
                yyjson_mut_obj_add_val(doc, root, "meta",
                                       gr_run_meta_to_json_locked(doc, run, has_pref ? &pref_copy : NULL,
                                                                  allow_full, has_older));
                yyjson_mut_obj_add_val(doc, root, "turns", tarr);
                pthread_mutex_unlock(&run->mu);
                gr_emit_doc(gr, client, doc);
                yyjson_mut_doc_free(doc);
                gr_run_unref(run);
                return true;
            }
        }
        pthread_mutex_unlock(&run->mu);
        gr_run_unref(run);
    }

    GrokThread snap;
    GrokPref pref;
    char home_copy[PATH_MAX];
    if (!gr_find_session_snapshot(gr, id, &snap, &pref, home_copy)) {
        return false;
    }

    bool is_external = gr_find_external_holder(gr, id, NULL);
    int64_t def_ms = snap.created_ms > 0 ? snap.created_ms : snap.recency_ms;
    GrokParsedSession parsed;
    gr_parse_session_updates(snap.session_dir, home_copy, def_ms, true, &parsed);

    size_t start_idx = 0u;
    bool has_older = false;
    if (!is_more && parsed.turn_count > GR_OPEN_WINDOW_TURNS) {
        start_idx = parsed.turn_count - GR_OPEN_WINDOW_TURNS;
        has_older = true;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        gr_parsed_free(&parsed);
        return false;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "open");
    yyjson_mut_obj_add_str(doc, root, "provider", "grok");
    yyjson_mut_obj_add_strcpy(doc, root, "id", snap.id);
    if (is_more) yyjson_mut_obj_add_bool(doc, root, "more", true);

    yyjson_mut_val *turns_arr = yyjson_mut_arr(doc);
    for (size_t ti = start_idx; ti < parsed.turn_count; ti++) {
        yyjson_mut_arr_add_val(turns_arr, gr_turn_to_json(doc, &parsed.turns[ti]));
    }

    yyjson_mut_val *meta = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, meta, "provider", "grok");
    const char *pm = pref.permission_mode[0] ? pref.permission_mode : "default";
    yyjson_mut_obj_add_strcpy(doc, meta, "permissionMode", pm);
    yyjson_mut_obj_add_bool(doc, meta, "allowFullAccess", gr->allow_full_access);
    gr_add_modes_array(doc, meta, gr->allow_full_access);
    const char *title_use = pref.display_title[0]
        ? pref.display_title
        : (snap.title[0] ? snap.title : "Grok Session");
    yyjson_mut_obj_add_strcpy(doc, meta, "title", title_use);
    if (snap.cwd[0] != '\0') yyjson_mut_obj_add_strcpy(doc, meta, "cwd", snap.cwd);
    if (snap.branch[0] != '\0') yyjson_mut_obj_add_strcpy(doc, meta, "branch", snap.branch);
    const char *m_use = pref.model[0] ? pref.model : snap.model;
    if (m_use[0] != '\0') yyjson_mut_obj_add_strcpy(doc, meta, "model", m_use);
    const char *e_use = pref.has_effort ? pref.effort : snap.effort;
    if (e_use[0] != '\0') yyjson_mut_obj_add_strcpy(doc, meta, "effort", e_use);
    if (parsed.last_turn_ms > 0) yyjson_mut_obj_add_sint(doc, meta, "turnAt", parsed.last_turn_ms);
    if (has_older) yyjson_mut_obj_add_bool(doc, meta, "hasOlder", true);
    yyjson_mut_obj_add_str(doc, meta, "mode", is_external ? "external" : "tail");
    yyjson_mut_obj_add_bool(doc, meta, "running", false);

    yyjson_mut_obj_add_val(doc, root, "meta", meta);
    yyjson_mut_obj_add_val(doc, root, "turns", turns_arr);
    gr_emit_doc(gr, client, doc);
    yyjson_mut_doc_free(doc);
    gr_parsed_free(&parsed);
    return true;
}

static void gr_handle_diff(
    GrokManager *gr,
    Client *client,
    const char *id,
    const char *key,
    const char *nonce
) {
    StrBuf diff_all;
    strbuf_init(&diff_all);
    bool found = false;

    /* Check live run diff map first. */
    GrokRun *run = gr_find_run_ref(gr, id);
    if (run) {
        found = true;
        pthread_mutex_lock(&run->mu);
        if (key && key[0] != '\0') {
            for (size_t i = 0u; i < run->diff_count; i++) {
                if (strcmp(run->diffs[i].key, key) == 0 && run->diffs[i].diff) {
                    (void)strbuf_append_str(&diff_all, run->diffs[i].diff);
                    break;
                }
            }
        } else if (run->diff_count > 0u && run->diffs[run->diff_count - 1u].diff) {
            (void)strbuf_append_str(&diff_all, run->diffs[run->diff_count - 1u].diff);
        }
        pthread_mutex_unlock(&run->mu);
        gr_run_unref(run);
    }

    if (diff_all.len == 0u) {
        GrokThread snap;
        GrokPref pref;
        char home_copy[PATH_MAX];
        if (gr_find_session_snapshot(gr, id, &snap, &pref, home_copy)) {
            found = true;
            GrokParsedSession parsed;
            gr_parse_session_updates(snap.session_dir, home_copy, 0, false, &parsed);
            if (key && key[0] != '\0') {
                for (size_t ti = 0u; ti < parsed.turn_count; ti++) {
                    const GrokTurn *turn = &parsed.turns[ti];
                    if (strcmp(turn->key, key) != 0) continue;
                    for (size_t ii = 0u; ii < turn->item_count; ii++) {
                        const GrokItem *it = &turn->items[ii];
                        if (strcmp(it->k, "file") == 0 && it->body && it->body[0] != '\0') {
                            if (diff_all.len > 0u && diff_all.data[diff_all.len - 1u] != '\n') {
                                (void)strbuf_append(&diff_all, "\n", 1u);
                            }
                            size_t rem = diff_all.len < GR_MAX_DIFF_BYTES
                                       ? (GR_MAX_DIFF_BYTES - diff_all.len) : 0u;
                            size_t blen = strlen(it->body);
                            if (blen > rem) {
                                blen = rem;
                                while (blen > 0u && (((unsigned char)it->body[blen]) & 0xC0u) == 0x80u) {
                                    blen--;
                                }
                            }
                            if (blen > 0u) (void)strbuf_append(&diff_all, it->body, blen);
                        }
                    }
                    break;
                }
            } else {
                for (size_t ti = parsed.turn_count; ti > 0u; ti--) {
                    const GrokTurn *turn = &parsed.turns[ti - 1u];
                    bool turn_has_body = false;
                    for (size_t ii = 0u; ii < turn->item_count; ii++) {
                        const GrokItem *it = &turn->items[ii];
                        if (strcmp(it->k, "file") == 0 && it->body && it->body[0] != '\0') {
                            turn_has_body = true;
                            if (diff_all.len > 0u && diff_all.data[diff_all.len - 1u] != '\n') {
                                (void)strbuf_append(&diff_all, "\n", 1u);
                            }
                            size_t rem = diff_all.len < GR_MAX_DIFF_BYTES
                                       ? (GR_MAX_DIFF_BYTES - diff_all.len) : 0u;
                            size_t blen = strlen(it->body);
                            if (blen > rem) {
                                blen = rem;
                                while (blen > 0u && (((unsigned char)it->body[blen]) & 0xC0u) == 0x80u) {
                                    blen--;
                                }
                            }
                            if (blen > 0u) (void)strbuf_append(&diff_all, it->body, blen);
                        }
                    }
                    if (turn_has_body) break;
                }
            }
            gr_parsed_free(&parsed);
        }
    }

    yyjson_mut_doc *ddoc = yyjson_mut_doc_new(NULL);
    if (ddoc) {
        yyjson_mut_val *dr = yyjson_mut_obj(ddoc);
        yyjson_mut_doc_set_root(ddoc, dr);
        yyjson_mut_obj_add_str(ddoc, dr, "t", "diff");
        yyjson_mut_obj_add_str(ddoc, dr, "provider", "grok");
        yyjson_mut_obj_add_strcpy(ddoc, dr, "id", id ? id : "");
        yyjson_mut_obj_add_strcpy(ddoc, dr, "key", key ? key : "");
        yyjson_mut_obj_add_strcpy(ddoc, dr, "diff", diff_all.data ? diff_all.data : "");
        yyjson_mut_obj_add_strcpy(ddoc, dr, "text", diff_all.data ? diff_all.data : "");
        gr_emit_doc(gr, client, ddoc);
        yyjson_mut_doc_free(ddoc);
    }
    strbuf_free(&diff_all);
    gr_send_ack(gr, client, "diff", id, nonce, found, found ? NULL : "Session Not Found");
}

/* --- Prompt execution & Run attachment --- */

typedef struct GrPromptTask {
    GrokRun *run;
    char *prompt_params_json;
    size_t prompt_params_len;
    char turn_key[32];
    int64_t started_at;
} GrPromptTask;

static void *gr_prompt_thread(void *arg) {
    GrPromptTask *task = (GrPromptTask *)arg;
    GrokRun *run = task->run;
    GrokManager *gr = run->gr;

    pthread_mutex_lock(&run->mu);
    GrokAcpDaemon *d = run->daemon;
    if (d) gr_daemon_ref(d);
    pthread_mutex_unlock(&run->mu);

    yyjson_doc *resp = NULL;
    char err_buf[256] = {0};
    bool ok = false;
    if (d) {
        yyjson_doc *pdoc_ro = yyjson_read(task->prompt_params_json, task->prompt_params_len, 0);
        yyjson_mut_doc *pdoc = pdoc_ro ? yyjson_doc_mut_copy(pdoc_ro, NULL) : NULL;
        yyjson_doc_free(pdoc_ro);
        if (pdoc) {
            yyjson_mut_val *pval = yyjson_mut_doc_get_root(pdoc);
            ok = gr_acp_call_doc(d, "session/prompt", pdoc, pval, 0u,
                                 &resp, NULL, err_buf, sizeof(err_buf));
            yyjson_mut_doc_free(pdoc);
        }
        pthread_mutex_lock(&d->mu);
        d->last_rpc_ms = monotonic_ms();
        pthread_mutex_unlock(&d->mu);
        gr_daemon_unref(d);
    } else {
        (void)snprintf(err_buf, sizeof(err_buf), "Grok Session Has Stopped");
    }

    int64_t now_unix = unix_time_ms();
    uint64_t now_mono = monotonic_ms();
    bool transition_stopped = false;
    char ev_kind[24] = {0};
    char ev_title[256] = {0};
    char ev_text[300] = {0};
    char ev_cwd[PATH_MAX] = {0};
    char sid[128] = {0};

    char stop_reason[64] = {0};
    int64_t usage_used = 0;
    int64_t usage_size = 0;
    if (ok && resp) {
        yyjson_val *res = yyjson_obj_get(yyjson_doc_get_root(resp), "result");
        if (res && yyjson_is_obj(res)) {
            gr_lower_copy(gr_jstr(res, "stopReason"), stop_reason, sizeof(stop_reason));
            yyjson_val *u = yyjson_obj_get(res, "usage");
            if (u && yyjson_is_obj(u)) {
                usage_used = gr_jint(u, "used", 0);
                usage_size = gr_jint(u, "size", 0);
            }
        }
    }
    if (resp) yyjson_doc_free(resp);

    pthread_mutex_lock(&run->mu);
    run->last_activity_ms = now_mono;
    run->recency_ms = now_unix;
    if (usage_used > 0) run->ctx_used = usage_used;
    if (usage_size > 0) run->ctx_max = usage_size;
    if (run->active_prompts > 0) run->active_prompts--;
    bool was_running = run->running;
    if (was_running && run->active_prompts == 0) {
        run->running = false;
        transition_stopped = true;
        GrokTurn *target = NULL;
        for (size_t i = run->session.turn_count; i > 0u; i--) {
            if (strcmp(run->session.turns[i - 1u].key, task->turn_key) == 0) {
                target = &run->session.turns[i - 1u];
                break;
            }
        }
        if (!target && run->session.turn_count > 0u) {
            target = &run->session.turns[run->session.turn_count - 1u];
        }
        if (target) {
            if (target->duration_ms == 0 && task->started_at > 0 && now_unix >= task->started_at) {
                target->duration_ms = now_unix - task->started_at;
            }
            if (run->cancelled || strcmp(stop_reason, "cancelled") == 0 ||
                strcmp(stop_reason, "canceled") == 0) {
                (void)snprintf(target->status, sizeof(target->status), "interrupted");
                gr_set_str(&target->error, NULL);
            } else if (!ok) {
                (void)snprintf(target->status, sizeof(target->status), "failed");
                gr_set_clipped(&target->error, err_buf[0] ? err_buf : "Grok Turn Failed", 240u);
                (void)snprintf(run->last_err, sizeof(run->last_err), "%s",
                               target->error ? target->error : "Grok Turn Failed");
                (void)snprintf(ev_kind, sizeof(ev_kind), "failed");
                (void)snprintf(ev_text, sizeof(ev_text), "%s", run->last_err);
            } else {
                (void)snprintf(target->status, sizeof(target->status), "completed");
                (void)snprintf(ev_kind, sizeof(ev_kind), "completed");
                (void)snprintf(ev_text, sizeof(ev_text), "%s", run->last_msg);
            }
        }
        run->active_turn_key[0] = '\0';
        run->stream_kind[0] = '\0';
        run->stream_item_idx = -1;
        for (size_t i = 0u; i < run->opt_user_count; i++) free(run->opt_users[i]);
        free(run->opt_users);
        run->opt_users = NULL;
        run->opt_user_count = 0u;
        run->opt_images = 0;
        (void)snprintf(sid, sizeof(sid), "%s", run->id);
        (void)snprintf(ev_title, sizeof(ev_title), "%s", run->title[0] ? run->title : "Grok");
        (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", run->cwd);
    }
    pthread_mutex_unlock(&run->mu);

    if (transition_stopped) {
        gr_run_set_running_transition(run, false);
    }
    gr_run_publish(run, true);
    gr_broadcast_threads(gr);
    if (ev_kind[0] != '\0' && sid[0] != '\0') {
        gr_broadcast_event(gr, sid, ev_kind, ev_title, ev_text, ev_cwd);
    }

    free(task->prompt_params_json);
    free(task);
    gr_run_unref(run);

    pthread_mutex_lock(&gr->mu);
    gr->active_workers--;
    pthread_cond_broadcast(&gr->stop_cv);
    pthread_mutex_unlock(&gr->mu);
    return NULL;
}

static bool gr_build_prompt_params_json(
    const GrokManager *gr,
    const char *sid,
    const char *text,
    const char *const *images,
    size_t image_count,
    const char *const *files,
    size_t file_count,
    char **out_json,
    size_t *out_len,
    char *err_buf,
    size_t err_cap
) {
    *out_json = NULL;
    *out_len = 0u;
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';

    while (text && *text && isspace((unsigned char)*text)) text++;
    size_t tlen = text ? strlen(text) : 0u;
    while (tlen > 0u && isspace((unsigned char)text[tlen - 1u])) tlen--;

    if (tlen == 0u && image_count == 0u && file_count == 0u) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Message Is Empty");
        return false;
    }
    if (image_count > GR_MAX_MEDIA) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Choose Up To 12 Images");
        return false;
    }
    if (file_count > GR_MAX_MEDIA) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Choose Up To 12 Files");
        return false;
    }

    char uploads_dir[PATH_MAX];
    (void)snprintf(uploads_dir, sizeof(uploads_dir), "%s/.fastcontrol/uploads",
                   gr ? gr->home_dir : "");

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strcpy(doc, root, "sessionId", sid);
    yyjson_mut_val *blocks = yyjson_mut_arr(doc);

    StrBuf combined_text;
    strbuf_init(&combined_text);
    if (tlen > 0u) (void)strbuf_append(&combined_text, text, tlen);

    if (file_count > 0u) {
        (void)strbuf_append_str(&combined_text,
                                "\n\nAttached files on this computer (read these files as needed):");
        for (size_t i = 0u; i < file_count; i++) {
            const char *fp = files[i];
            struct stat st;
            bool is_abs = (fp && (fp[0] == '/'
#ifdef _WIN32
                || (isalpha((unsigned char)fp[0]) && fp[1] == ':' && (fp[2] == '/' || fp[2] == '\\'))
#endif
            ));
            if (!is_abs || lstat(fp, &st) != 0 || !S_ISREG(st.st_mode)) {
                strbuf_free(&combined_text);
                yyjson_mut_doc_free(doc);
                if (err_buf) (void)snprintf(err_buf, err_cap, "Uploaded File Is Unavailable");
                return false;
            }
            (void)strbuf_append_str(&combined_text, "\n");
            (void)strbuf_append_str(&combined_text, fp);
        }
    }

    if (combined_text.len > 0u) {
        yyjson_mut_val *tb = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, tb, "type", "text");
        yyjson_mut_obj_add_strncpy(doc, tb, "text", combined_text.data, combined_text.len);
        yyjson_mut_arr_add_val(blocks, tb);
    }
    strbuf_free(&combined_text);

    for (size_t i = 0u; i < image_count; i++) {
        const char *ip = images[i];
        struct stat st;
        bool is_abs = (ip && (ip[0] == '/'
#ifdef _WIN32
            || (isalpha((unsigned char)ip[0]) && ip[1] == ':' && (ip[2] == '/' || ip[2] == '\\'))
#endif
        ));
        if (!is_abs || lstat(ip, &st) != 0 || !S_ISREG(st.st_mode) ||
            st.st_size <= 0 || (size_t)st.st_size > GR_MAX_IMAGE_BYTES) {
            yyjson_mut_doc_free(doc);
            if (err_buf) (void)snprintf(err_buf, err_cap, "Uploaded Image Is Too Large Or Unavailable");
            return false;
        }
        /* Reject paths outside ~/.fastcontrol/uploads/ when home_dir is configured. */
        if (uploads_dir[0] != '\0') {
            char real_up[PATH_MAX], real_ip[PATH_MAX];
            if (realpath(uploads_dir, real_up) && realpath(ip, real_ip)) {
                size_t ulen = strlen(real_up);
#ifdef _WIN32
                if (strncasecmp(real_ip, real_up, ulen) != 0 ||
                    (real_ip[ulen] != '/' && real_ip[ulen] != '\\')) {
#else
                if (strncmp(real_ip, real_up, ulen) != 0 || real_ip[ulen] != '/') {
#endif
                    yyjson_mut_doc_free(doc);
                    if (err_buf) (void)snprintf(err_buf, err_cap, "Uploaded Image Path Is Not Allowed");
                    return false;
                }
            }
        }
        uint8_t *raw = NULL;
        size_t rlen = 0u;
        if (!read_file_bounded(ip, GR_MAX_IMAGE_BYTES, &raw, &rlen) || !raw || rlen == 0u) {
            free(raw);
            yyjson_mut_doc_free(doc);
            if (err_buf) (void)snprintf(err_buf, err_cap, "Uploaded Image Is Unavailable");
            return false;
        }
        const char *mime = gr_image_mime_from_magic(raw, rlen);
        if (mime[0] == '\0') {
            free(raw);
            yyjson_mut_doc_free(doc);
            if (err_buf) (void)snprintf(err_buf, err_cap, "Unsupported Image Format");
            return false;
        }
        char *b64 = gr_base64_encode(raw, rlen);
        free(raw);
        if (!b64) {
            yyjson_mut_doc_free(doc);
            if (err_buf) (void)snprintf(err_buf, err_cap, "Out Of Memory");
            return false;
        }
        yyjson_mut_val *ib = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, ib, "type", "image");
        yyjson_mut_obj_add_strcpy(doc, ib, "data", b64);
        yyjson_mut_obj_add_str(doc, ib, "mimeType", mime);
        free(b64);
        yyjson_mut_arr_add_val(blocks, ib);
    }

    yyjson_mut_obj_add_val(doc, root, "prompt", blocks);
    *out_json = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    if (!*out_json) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Out Of Memory");
        return false;
    }
    return true;
}

static bool gr_run_start_prompt(
    GrokRun *run,
    const char *text,
    const char *const *images,
    size_t image_count,
    const char *const *files,
    size_t file_count,
    char *err_buf,
    size_t err_cap
) {
    if (!run || !run->gr) return false;
    GrokManager *gr = run->gr;

    char *params_json = NULL;
    size_t params_len = 0u;
    if (!gr_build_prompt_params_json(gr, run->id, text, images, image_count, files, file_count,
                                     &params_json, &params_len, err_buf, err_cap)) {
        return false;
    }

    int64_t now_unix = unix_time_ms();
    uint64_t now_mono = monotonic_ms();
    bool steering = false;
    char turn_key[32] = {0};
    int64_t started_at = now_unix;
    char ev_sid[128] = {0};
    char ev_title[256] = {0};
    char ev_cwd[PATH_MAX] = {0};

    pthread_mutex_lock(&run->mu);
    if (!run->alive || !run->daemon) {
        pthread_mutex_unlock(&run->mu);
        free(params_json);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Grok Session Has Stopped");
        return false;
    }
    steering = run->running;
    run->running = true;
    run->active_prompts++;
    run->cancelled = false;
    run->last_activity_ms = now_mono;
    run->recency_ms = now_unix;
    run->last_err[0] = '\0';

    if (!steering) run->active_turn_key[0] = '\0';
    GrokTurn *turn = gr_run_ensure_live_turn_locked(run, now_unix);
    if (turn) {
        (void)snprintf(turn->status, sizeof(turn->status), "inProgress");
        gr_set_str(&turn->error, NULL);
        run->stream_kind[0] = '\0';
        run->stream_item_idx = -1;
        GrokItem *uit = gr_turn_add_item(turn);
        if (uit) {
            (void)snprintf(uit->id, sizeof(uit->id), "%s:user:%d", turn->key, run->item_seq++);
            (void)snprintf(uit->k, sizeof(uit->k), "user");
            uit->text = gr_strdup(text ? text : "");
            for (size_t i = 0u; i < image_count && i < GR_MAX_MEDIA; i++) {
                gr_medialist_add_take(&uit->images, gr_strdup(images[i]));
            }
        }
        (void)snprintf(turn_key, sizeof(turn_key), "%s", turn->key);
        started_at = turn->started_at;
    }
    if (text && text[0] != '\0') {
        char **g = (char **)realloc(run->opt_users, (run->opt_user_count + 1u) * sizeof(*g));
        if (g) {
            run->opt_users = g;
            run->opt_users[run->opt_user_count++] = gr_strdup(text);
        }
        if (run->title[0] == '\0') gr_trim_copy(text, run->title, sizeof(run->title));
    }
    run->opt_images += (int)image_count;
    (void)snprintf(ev_sid, sizeof(ev_sid), "%s", run->id);
    (void)snprintf(ev_title, sizeof(ev_title), "%s", run->title[0] ? run->title : "Grok");
    (void)snprintf(ev_cwd, sizeof(ev_cwd), "%s", run->cwd);
    pthread_mutex_unlock(&run->mu);

    if (!steering) {
        gr_run_set_running_transition(run, true);
        gr_broadcast_event(gr, ev_sid, "started", ev_title, "", ev_cwd);
    }
    gr_run_publish(run, true);

    GrPromptTask *task = (GrPromptTask *)calloc(1u, sizeof(*task));
    if (!task) {
        free(params_json);
        bool became_idle = false;
        pthread_mutex_lock(&run->mu);
        if (run->active_prompts > 0) run->active_prompts--;
        if (run->active_prompts == 0) {
            run->running = false;
            became_idle = true;
        }
        pthread_mutex_unlock(&run->mu);
        if (became_idle) {
            gr_run_set_running_transition(run, false);
        }
        if (err_buf) (void)snprintf(err_buf, err_cap, "Out Of Memory");
        return false;
    }
    gr_run_ref(run);
    task->run = run;
    task->prompt_params_json = params_json;
    task->prompt_params_len = params_len;
    (void)snprintf(task->turn_key, sizeof(task->turn_key), "%s", turn_key);
    task->started_at = started_at;

    pthread_mutex_lock(&gr->mu);
    gr->active_workers++;
    pthread_mutex_unlock(&gr->mu);

    pthread_t ptid;
    if (pthread_create(&ptid, NULL, gr_prompt_thread, task) != 0) {
        pthread_mutex_lock(&gr->mu);
        gr->active_workers--;
        pthread_cond_broadcast(&gr->stop_cv);
        pthread_mutex_unlock(&gr->mu);
        bool became_idle = false;
        pthread_mutex_lock(&run->mu);
        if (run->active_prompts > 0) run->active_prompts--;
        if (run->active_prompts == 0) {
            run->running = false;
            became_idle = true;
        }
        pthread_mutex_unlock(&run->mu);
        if (became_idle) {
            gr_run_set_running_transition(run, false);
        }
        gr_run_unref(run);
        free(task->prompt_params_json);
        free(task);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Failed To Start Prompt Worker");
        return false;
    }
    (void)pthread_detach(ptid);
    return true;
}

static GrokRun *gr_run_create(GrokManager *gr, GrokAcpDaemon *d, const char *sid,
                              const char *cwd, const char *perm_mode) {
    GrokRun *run = (GrokRun *)calloc(1u, sizeof(*run));
    if (!run) return NULL;
    run->gr = gr;
    gr_daemon_ref(d);
    run->daemon = d;
    (void)snprintf(run->id, sizeof(run->id), "%s", sid);
    (void)snprintf(run->cwd, sizeof(run->cwd), "%s", cwd ? cwd : "");
    (void)snprintf(run->permission_mode, sizeof(run->permission_mode), "%s",
                   (perm_mode && perm_mode[0]) ? perm_mode : "default");
    run->refcount = 1;
    run->alive = true;
    run->last_activity_ms = monotonic_ms();
    run->recency_ms = unix_time_ms();
    run->stream_item_idx = -1;
    pthread_mutex_init(&run->mu, NULL);
    return run;
}

static GrokRun *gr_ensure_run(GrokManager *gr, const char *id, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';
    if (!gr || !id || id[0] == '\0') {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Grok Session Not Found");
        return NULL;
    }
    if (!grok_has_auth(gr)) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "%s", GR_ERR_SIGN_IN);
        return NULL;
    }

    GrokRun *existing = gr_find_run_ref(gr, id);
    if (existing) {
        pthread_mutex_lock(&existing->mu);
        bool alive = existing->alive;
        pthread_mutex_unlock(&existing->mu);
        if (alive) return existing;
        gr_run_unref(existing);
    }

    if (gr_find_external_holder(gr, id, NULL)) {
        if (err_buf) {
            (void)snprintf(err_buf, err_cap,
                           "This Session Is Open In A Terminal On The Computer. Use Take Over First");
        }
        return NULL;
    }

    GrokThread snap;
    GrokPref pref;
    char home_copy[PATH_MAX];
    if (!gr_find_session_snapshot(gr, id, &snap, &pref, home_copy)) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Grok Session Not Found");
        return NULL;
    }

    const char *cwd = snap.cwd[0] ? snap.cwd : home_copy;
    struct stat cst;
    if (stat(cwd, &cst) != 0 || !S_ISDIR(cst.st_mode)) cwd = home_copy;

    const char *perm_mode = pref.permission_mode[0] ? pref.permission_mode : "default";
    bool always_approve = (strcmp(perm_mode, "bypassPermissions") == 0 && gr->allow_full_access);

    GrokAcpDaemon *d = gr_ensure_daemon(gr, always_approve, err_buf, err_cap);
    if (!d) return NULL;

    GrokRun *run = gr_run_create(gr, d, id, cwd, perm_mode);
    if (!run) {
        gr_daemon_unref(d);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Out Of Memory");
        return NULL;
    }

    /* Seed live run with existing disk history. */
    int64_t def_ms = snap.created_ms > 0 ? snap.created_ms : snap.recency_ms;
    gr_parse_session_updates(snap.session_dir, home_copy, def_ms, true, &run->session);
    run->loading = true;
    run->recency_ms = snap.recency_ms > 0 ? snap.recency_ms : unix_time_ms();
    if (snap.title[0]) (void)snprintf(run->title, sizeof(run->title), "%s", snap.title);
    if (snap.branch[0]) (void)snprintf(run->branch, sizeof(run->branch), "%s", snap.branch);
    if (snap.model[0]) (void)snprintf(run->model, sizeof(run->model), "%s", snap.model);
    if (snap.effort[0]) (void)snprintf(run->effort, sizeof(run->effort), "%s", snap.effort);

    /* Register run atomically (deduplicating concurrent gr_ensure_run for same id). */
    pthread_mutex_lock(&gr->mu);
    if (gr->stopping) {
        pthread_mutex_unlock(&gr->mu);
        gr_run_unref(run);
        gr_daemon_unref(d);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Relay Is Shutting Down");
        return NULL;
    }
    GrokRun *dup = gr_find_run_locked(gr, id);
    if (dup) {
        pthread_mutex_lock(&dup->mu);
        bool dup_alive = dup->alive;
        pthread_mutex_unlock(&dup->mu);
        if (dup_alive) {
            gr_run_ref(dup);
            pthread_mutex_unlock(&gr->mu);
            gr_run_unref(run);
            gr_daemon_unref(d);
            return dup;
        }
    }
    if (gr->run_count == gr->run_cap) {
        size_t ncap = gr->run_cap > 0u ? gr->run_cap * 2u : 8u;
        GrokRun **nr = (GrokRun **)realloc(gr->runs, ncap * sizeof(*nr));
        if (nr) { gr->runs = nr; gr->run_cap = ncap; }
    }
    if (gr->run_count < gr->run_cap) {
        gr_run_ref(run); /* manager ref */
        gr->runs[gr->run_count++] = run;
    }
    pthread_mutex_unlock(&gr->mu);

    pthread_mutex_lock(&d->mu);
    d->attached_runs++;
    d->idle_since_ms = 0u;
    bool try_resume_first = d->supports_resume;
    pthread_mutex_unlock(&d->mu);

    const char *m1 = try_resume_first ? "session/resume" : "session/load";
    const char *m2 = try_resume_first ? "session/load" : "session/resume";
    yyjson_doc *sresp = NULL;
    bool attached = false;

    for (int attempt = 0; attempt < 2 && !attached; attempt++) {
        yyjson_mut_doc *sdoc = yyjson_mut_doc_new(NULL);
        if (!sdoc) break;
        yyjson_mut_val *sp = yyjson_mut_obj(sdoc);
        yyjson_mut_obj_add_strcpy(sdoc, sp, "sessionId", id);
        yyjson_mut_obj_add_strcpy(sdoc, sp, "cwd", cwd);
        yyjson_mut_obj_add_val(sdoc, sp, "mcpServers", yyjson_mut_arr(sdoc));
        gr_add_session_meta(sdoc, sp, perm_mode);
        attached = gr_acp_call_doc(d, attempt == 0 ? m1 : m2, sdoc, sp, GR_CALL_TIMEOUT_MS,
                                   &sresp, NULL, err_buf, err_cap);
        yyjson_mut_doc_free(sdoc);
    }

    if (!attached) {
        pthread_mutex_lock(&gr->mu);
        for (size_t i = 0u; i < gr->run_count; i++) {
            if (gr->runs[i] == run) {
                gr->runs[i] = gr->runs[--gr->run_count];
                gr_run_unref(run);
                break;
            }
        }
        pthread_mutex_unlock(&gr->mu);
        pthread_mutex_lock(&d->mu);
        if (d->attached_runs > 0u) d->attached_runs--;
        if (d->attached_runs == 0u && d->pending_new == 0) d->idle_since_ms = monotonic_ms();
        pthread_mutex_unlock(&d->mu);
        gr_run_unref(run);
        gr_daemon_unref(d);
        return NULL;
    }

    pthread_mutex_lock(&run->mu);
    run->loading = false;
    pthread_mutex_unlock(&run->mu);

    if (sresp) {
        gr_apply_session_state_to_run(run, yyjson_obj_get(yyjson_doc_get_root(sresp), "result"));
        yyjson_doc_free(sresp);
    }

    (void)gr_apply_session_prefs(run, pref.model, pref.has_effort ? pref.effort : "",
                                 perm_mode, false, false, NULL, 0u);
    gr_daemon_unref(d);
    return run;
}

/* --- Interactive Approve / Answer handlers --- */

static bool gr_resolve_perm_option(
    const GrokPendingReq *req,
    const char *option_id,
    const char *decision,
    char out_chosen[128],
    bool *out_cancelled,
    char *err_buf,
    size_t err_cap
) {
    out_chosen[0] = '\0';
    *out_cancelled = false;
    char oid[128], dec[64];
    gr_trim_copy(option_id, oid, sizeof(oid));
    gr_trim_copy(decision, dec, sizeof(dec));

    if (oid[0] != '\0') {
        if (req->option_count > 0u) {
            for (size_t i = 0u; i < req->option_count; i++) {
                if (strcmp(req->options[i].id, oid) == 0) {
                    (void)snprintf(out_chosen, 128u, "%s", oid);
                    return true;
                }
            }
            if (err_buf) (void)snprintf(err_buf, err_cap, "Unknown Approval Option");
            return false;
        }
        (void)snprintf(out_chosen, 128u, "%s", oid);
        return true;
    }

    if (strcmp(dec, "cancel") == 0) {
        *out_cancelled = true;
        return true;
    }

    if (strcmp(dec, "accept") == 0 || strcmp(dec, "acceptForSession") == 0) {
        const char *first = (strcmp(dec, "acceptForSession") == 0) ? "allow_always" : "allow_once";
        const char *second = (strcmp(dec, "acceptForSession") == 0) ? "allow_once" : "allow_always";
        for (int pass = 0; pass < 3; pass++) {
            for (size_t i = 0u; i < req->option_count; i++) {
                const char *k = req->options[i].kind;
                if ((pass == 0 && strcasecmp(k, first) == 0) ||
                    (pass == 1 && strcasecmp(k, second) == 0) ||
                    (pass == 2 && strcasestr(k, "allow") != NULL)) {
                    (void)snprintf(out_chosen, 128u, "%s", req->options[i].id);
                    return true;
                }
            }
        }
        if (req->option_count > 0u) {
            (void)snprintf(out_chosen, 128u, "%s", req->options[0].id);
            return true;
        }
        if (err_buf) (void)snprintf(err_buf, err_cap, "No Approval Option Available");
        return false;
    }

    if (strcmp(dec, "decline") == 0) {
        for (int pass = 0; pass < 3; pass++) {
            for (size_t i = 0u; i < req->option_count; i++) {
                const char *k = req->options[i].kind;
                if ((pass == 0 && strcasecmp(k, "reject_once") == 0) ||
                    (pass == 1 && strcasecmp(k, "reject_always") == 0) ||
                    (pass == 2 && strcasestr(k, "reject") != NULL)) {
                    (void)snprintf(out_chosen, 128u, "%s", req->options[i].id);
                    return true;
                }
            }
        }
        *out_cancelled = true;
        return true;
    }

    if (err_buf) (void)snprintf(err_buf, err_cap, "Unknown Approval Decision");
    return false;
}

static bool gr_handle_approve_sync(
    GrokManager *gr,
    const char *id,
    const char *req_id_in,
    const char *option_id,
    const char *decision,
    const char *feedback,
    char *err_buf,
    size_t err_cap
) {
    GrokRun *run = gr_find_run_ref(gr, id);
    if (!run) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Grok Session Is Not Active");
        return false;
    }

    char req_id[128];
    gr_trim_copy(req_id_in, req_id, sizeof(req_id));
    bool is_exit_plan = false;
    char chosen[128] = {0};
    bool cancelled = false;
    char exit_outcome[32] = {0};
    GrokAcpDaemon *d = NULL;

    pthread_mutex_lock(&run->mu);
    if (!run->alive || !run->daemon) {
        pthread_mutex_unlock(&run->mu);
        gr_run_unref(run);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Grok Session Is Not Active");
        return false;
    }
    const GrokPendingReq *hit = NULL;
    for (size_t i = 0u; i < run->request_count; i++) {
        if (req_id[0] != '\0') {
            if (strcmp(run->requests[i].id, req_id) == 0) { hit = &run->requests[i]; break; }
        } else if (strcmp(run->requests[i].method, "session/request_permission") == 0 ||
                   strcmp(run->requests[i].method, "_x.ai/exit_plan_mode") == 0) {
            hit = &run->requests[i];
            (void)snprintf(req_id, sizeof(req_id), "%s", hit->id);
            break;
        }
    }
    if (!hit) {
        pthread_mutex_unlock(&run->mu);
        gr_run_unref(run);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Request Is No Longer Pending");
        return false;
    }

    is_exit_plan = (strcmp(hit->method, "_x.ai/exit_plan_mode") == 0);
    bool valid = false;
    if (is_exit_plan) {
        char olow[64], dlow[64];
        gr_lower_copy(option_id, olow, sizeof(olow));
        gr_lower_copy(decision, dlow, sizeof(dlow));
        const char *pick = olow[0] ? olow : dlow;
        if (strcmp(pick, "approve") == 0 || strcmp(pick, "approved") == 0 ||
            strcmp(pick, "accept") == 0 || strcmp(pick, "acceptforsession") == 0 ||
            strcmp(pick, "allow_once") == 0 || strcmp(pick, "allow_always") == 0) {
            (void)snprintf(exit_outcome, sizeof(exit_outcome), "approved");
            valid = true;
        } else if (strcmp(pick, "revise") == 0 || strcmp(pick, "feedback") == 0 ||
                   strcmp(pick, "edit") == 0) {
            (void)snprintf(exit_outcome, sizeof(exit_outcome), "revise");
            valid = true;
        } else if (strcmp(pick, "decline") == 0 || strcmp(pick, "reject") == 0 ||
                   strcmp(pick, "reject_once") == 0 || strcmp(pick, "reject_always") == 0 ||
                   strcmp(pick, "abandoned") == 0 || strcmp(pick, "cancel") == 0 ||
                   strcmp(pick, "cancelled") == 0) {
            (void)snprintf(exit_outcome, sizeof(exit_outcome), "abandoned");
            valid = true;
        } else if (err_buf) {
            (void)snprintf(err_buf, err_cap, "Unknown Approval Option");
        }
    } else {
        valid = gr_resolve_perm_option(hit, option_id, decision, chosen, &cancelled, err_buf, err_cap);
    }

    if (!valid) {
        pthread_mutex_unlock(&run->mu);
        gr_run_unref(run);
        return false;
    }
    d = run->daemon;
    gr_daemon_ref(d);
    pthread_mutex_unlock(&run->mu);

    char raw_id[128] = {0};
    if (!gr_acp_pop_server_req(d, req_id, raw_id, NULL)) {
        gr_daemon_unref(d);
        gr_run_unref(run);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Request Is No Longer Pending");
        return false;
    }

    yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
    bool wrote = false;
    if (rdoc) {
        yyjson_mut_val *res = yyjson_mut_obj(rdoc);
        yyjson_mut_doc_set_root(rdoc, res);
        if (is_exit_plan) {
            yyjson_mut_obj_add_strcpy(rdoc, res, "outcome", exit_outcome);
            char fb[1024];
            gr_trim_copy(feedback, fb, sizeof(fb));
            if (fb[0] != '\0') yyjson_mut_obj_add_strcpy(rdoc, res, "feedback", fb);
            else yyjson_mut_obj_add_null(rdoc, res, "feedback");
        } else {
            yyjson_mut_val *out = yyjson_mut_obj(rdoc);
            if (cancelled || chosen[0] == '\0') {
                yyjson_mut_obj_add_str(rdoc, out, "outcome", "cancelled");
            } else {
                yyjson_mut_obj_add_str(rdoc, out, "outcome", "selected");
                yyjson_mut_obj_add_strcpy(rdoc, out, "optionId", chosen);
            }
            yyjson_mut_obj_add_val(rdoc, res, "outcome", out);
        }
        size_t rlen = 0u;
        char *rs = yyjson_mut_to_str(rdoc, &rlen);
        yyjson_mut_doc_free(rdoc);
        if (rs) {
            wrote = gr_acp_write_raw_response(d, raw_id, rs);
            free(rs);
        }
    }

    pthread_mutex_lock(&d->mu);
    d->last_rpc_ms = monotonic_ms();
    pthread_mutex_unlock(&d->mu);
    gr_daemon_unref(d);

    if (!wrote) {
        gr_run_unref(run);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Failed To Send Approval Response");
        return false;
    }

    pthread_mutex_lock(&run->mu);
    gr_run_remove_req_locked(run, req_id);
    if (is_exit_plan && strcmp(exit_outcome, "approved") == 0 &&
        strcmp(run->permission_mode, "plan") == 0) {
        (void)snprintf(run->permission_mode, sizeof(run->permission_mode), "default");
    }
    run->last_activity_ms = monotonic_ms();
    pthread_mutex_unlock(&run->mu);

    gr_run_publish(run, true);
    gr_run_unref(run);
    return true;
}

static bool gr_handle_answer_sync(
    GrokManager *gr,
    const char *id,
    yyjson_val *root,
    char *err_buf,
    size_t err_cap
) {
    GrokRun *run = gr_find_run_ref(gr, id);
    if (!run) {
        if (err_buf) (void)snprintf(err_buf, err_cap, "Grok Session Is Not Active");
        return false;
    }

    const char *raw_req_id = gr_jstr(root, "reqId");
    if (raw_req_id[0] == '\0') raw_req_id = gr_jstr(root, "requestId");
    char req_id[128];
    gr_trim_copy(raw_req_id, req_id, sizeof(req_id));

    const char *raw_act = gr_jstr(root, "action");
    if (raw_act[0] == '\0') raw_act = gr_jstr(root, "decision");
    char act[64];
    gr_lower_copy(raw_act, act, sizeof(act));
    yyjson_val *answers_obj = yyjson_obj_get(root, "answers");

    GrokAcpDaemon *d = NULL;
    char *result_json = NULL;

    pthread_mutex_lock(&run->mu);
    if (!run->alive || !run->daemon) {
        pthread_mutex_unlock(&run->mu);
        gr_run_unref(run);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Grok Session Is Not Active");
        return false;
    }
    const GrokPendingReq *hit = NULL;
    for (size_t i = 0u; i < run->request_count; i++) {
        if (req_id[0] != '\0') {
            if (strcmp(run->requests[i].id, req_id) == 0) { hit = &run->requests[i]; break; }
        } else if (strcmp(run->requests[i].method, "_x.ai/ask_user_question") == 0 ||
                   strcmp(run->requests[i].method, "_x.ai/mcp/elicit") == 0) {
            hit = &run->requests[i];
            (void)snprintf(req_id, sizeof(req_id), "%s", hit->id);
            break;
        }
    }
    if (!hit) {
        pthread_mutex_unlock(&run->mu);
        gr_run_unref(run);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Request Is No Longer Pending");
        return false;
    }

    yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
    if (!rdoc) {
        pthread_mutex_unlock(&run->mu);
        gr_run_unref(run);
        return false;
    }
    yyjson_mut_val *res = yyjson_mut_obj(rdoc);
    yyjson_mut_doc_set_root(rdoc, res);

    bool ok = true;
    if (strcmp(hit->method, "_x.ai/ask_user_question") == 0) {
        const char *outcome = "accepted";
        if (act[0] == '\0' || strcmp(act, "accept") == 0 || strcmp(act, "accepted") == 0) {
            outcome = "accepted";
        } else if (strcmp(act, "cancel") == 0 || strcmp(act, "cancelled") == 0 ||
                   strcmp(act, "canceled") == 0 || strcmp(act, "decline") == 0) {
            outcome = "cancelled";
        } else if (strcmp(act, "chat") == 0 || strcmp(act, "chat_about_this") == 0) {
            outcome = "chat_about_this";
        } else if (strcmp(act, "skip") == 0 || strcmp(act, "skip_interview") == 0) {
            outcome = "skip_interview";
        } else {
            ok = false;
            if (err_buf) (void)snprintf(err_buf, err_cap, "Unknown Question Action");
        }

        if (ok) {
            yyjson_mut_obj_add_str(rdoc, res, "outcome", outcome);
            if (strcmp(outcome, "accepted") == 0 || strcmp(outcome, "chat_about_this") == 0) {
                yyjson_mut_val *ans_arr = yyjson_mut_arr(rdoc);
                yyjson_mut_val *ann_obj = yyjson_mut_obj(rdoc);
                int total_answered = 0;

                for (size_t qi = 0u; qi < hit->question_count; qi++) {
                    const GrokQuestionItem *q = &hit->questions[qi];
                    yyjson_val *raw_v = yyjson_is_obj(answers_obj) ? yyjson_obj_get(answers_obj, q->id) : NULL;
                    if (!raw_v && q->question && yyjson_is_obj(answers_obj)) {
                        raw_v = yyjson_obj_get(answers_obj, q->question);
                    }
                    if (!raw_v && hit->question_count == 1u && yyjson_is_obj(answers_obj)) {
                        raw_v = yyjson_obj_get(answers_obj, "response");
                    }

                    yyjson_mut_val *aq = yyjson_mut_obj(rdoc);
                    yyjson_mut_obj_add_strcpy(rdoc, aq, "question", q->question ? q->question : "");
                    yyjson_mut_val *opts_a = yyjson_mut_arr(rdoc);
                    yyjson_mut_val *desc_a = yyjson_mut_arr(rdoc);
                    for (size_t oi = 0u; oi < q->opt_count; oi++) {
                        yyjson_mut_arr_add_strcpy(rdoc, opts_a, q->options[oi] ? q->options[oi] : "");
                        yyjson_mut_arr_add_strcpy(rdoc, desc_a, q->descs[oi] ? q->descs[oi] : "");
                    }
                    yyjson_mut_obj_add_val(rdoc, aq, "options", opts_a);
                    yyjson_mut_obj_add_val(rdoc, aq, "descriptions", desc_a);
                    yyjson_mut_obj_add_bool(rdoc, aq, "multiSelect", q->multi_select);

                    yyjson_mut_val *picked_a = yyjson_mut_arr(rdoc);
                    StrBuf typed_b;
                    strbuf_init(&typed_b);
                    size_t picked_n = 0u;

                    size_t val_count = 0u;
                    if (raw_v && yyjson_is_str(raw_v)) val_count = 1u;
                    else if (raw_v && yyjson_is_arr(raw_v)) val_count = yyjson_arr_size(raw_v);

                    for (size_t vi = 0u; vi < val_count; vi++) {
                        yyjson_val *el = yyjson_is_arr(raw_v) ? yyjson_arr_get(raw_v, vi) : raw_v;
                        if (!el || !yyjson_is_str(el)) continue;
                        char val_s[1024];
                        gr_trim_copy(yyjson_get_str(el), val_s, sizeof(val_s));
                        if (val_s[0] == '\0') continue;

                        bool matched_opt = false;
                        for (size_t oi = 0u; oi < q->opt_count; oi++) {
                            if ((q->options[oi] && strcmp(q->options[oi], val_s) == 0) ||
                                (q->opt_ids[oi] && q->opt_ids[oi][0] && strcmp(q->opt_ids[oi], val_s) == 0)) {
                                yyjson_mut_arr_add_strcpy(rdoc, picked_a,
                                                          q->options[oi] ? q->options[oi] : val_s);
                                picked_n++;
                                if (q->previews[oi] && q->previews[oi][0] != '\0') {
                                    yyjson_mut_val *ao = yyjson_mut_obj(rdoc);
                                    yyjson_mut_obj_add_strcpy(rdoc, ao, "preview", q->previews[oi]);
                                    yyjson_mut_val *ak = yyjson_mut_strcpy(rdoc, q->id);
                                    if (ak) (void)yyjson_mut_obj_add(ann_obj, ak, ao);
                                }
                                matched_opt = true;
                                break;
                            }
                        }
                        if (!matched_opt) {
                            if (typed_b.len > 0u) (void)strbuf_append_str(&typed_b, ", ");
                            (void)strbuf_append_str(&typed_b, val_s);
                        }
                    }

                    if (picked_n > 0u || typed_b.len > 0u) total_answered++;
                    yyjson_mut_obj_add_val(rdoc, aq, "picked", picked_a);
                    if (typed_b.len > 0u) {
                        yyjson_mut_obj_add_strncpy(rdoc, aq, "typed", typed_b.data, typed_b.len);
                    }
                    strbuf_free(&typed_b);
                    yyjson_mut_arr_add_val(ans_arr, aq);
                }

                if (strcmp(outcome, "accepted") == 0 && hit->question_count > 0u && total_answered == 0) {
                    ok = false;
                    if (err_buf) (void)snprintf(err_buf, err_cap, "Answer Every Question");
                } else if (strcmp(outcome, "accepted") == 0) {
                    yyjson_mut_obj_add_val(rdoc, res, "answers", ans_arr);
                    yyjson_mut_obj_add_val(rdoc, res, "annotations", ann_obj);
                } else {
                    yyjson_mut_obj_add_val(rdoc, res, "partial_answers", ans_arr);
                }
            }
        }
    } else {
        /* _x.ai/mcp/elicit */
        const char *eact = "accept";
        if (strcmp(act, "cancel") == 0 || strcmp(act, "decline") == 0) {
            eact = act;
        } else if (act[0] != '\0' && strcmp(act, "accept") != 0) {
            ok = false;
            if (err_buf) (void)snprintf(err_buf, err_cap, "Unknown Elicitation Action");
        }
        if (ok) {
            yyjson_mut_obj_add_strcpy(rdoc, res, "action", eact);
            if (strcmp(eact, "accept") == 0) {
                yyjson_mut_val *content = yyjson_mut_obj(rdoc);
                if (answers_obj && yyjson_is_obj(answers_obj)) {
                    size_t ai = 0u, amax = 0u;
                    yyjson_val *ak = NULL, *av = NULL;
                    yyjson_obj_foreach(answers_obj, ai, amax, ak, av) {
                        if (!yyjson_is_str(ak)) continue;
                        const char *ks = yyjson_get_str(ak);
                        yyjson_mut_val *mk = yyjson_mut_strcpy(rdoc, ks);
                        if (!mk) continue;
                        if (yyjson_is_arr(av) && yyjson_arr_size(av) == 1u) {
                            yyjson_val *el = yyjson_arr_get(av, 0u);
                            if (yyjson_is_str(el)) {
                                (void)yyjson_mut_obj_add(content, mk,
                                                         yyjson_mut_strcpy(rdoc, yyjson_get_str(el)));
                            }
                        } else if (yyjson_is_str(av)) {
                            (void)yyjson_mut_obj_add(content, mk,
                                                     yyjson_mut_strcpy(rdoc, yyjson_get_str(av)));
                        } else {
                            (void)yyjson_mut_obj_add(content, mk, yyjson_val_mut_copy(rdoc, av));
                        }
                    }
                }
                yyjson_mut_obj_add_val(rdoc, res, "content", content);
            }
        }
    }

    if (ok) {
        size_t rlen = 0u;
        result_json = yyjson_mut_to_str(rdoc, &rlen);
        d = run->daemon;
        gr_daemon_ref(d);
    }
    yyjson_mut_doc_free(rdoc);
    pthread_mutex_unlock(&run->mu);

    if (!ok || !result_json || !d) {
        free(result_json);
        if (d) gr_daemon_unref(d);
        gr_run_unref(run);
        return false;
    }

    char raw_id[128] = {0};
    if (!gr_acp_pop_server_req(d, req_id, raw_id, NULL)) {
        free(result_json);
        gr_daemon_unref(d);
        gr_run_unref(run);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Request Is No Longer Pending");
        return false;
    }

    bool wrote = gr_acp_write_raw_response(d, raw_id, result_json);
    free(result_json);
    pthread_mutex_lock(&d->mu);
    d->last_rpc_ms = monotonic_ms();
    pthread_mutex_unlock(&d->mu);
    gr_daemon_unref(d);

    if (!wrote) {
        gr_run_unref(run);
        if (err_buf) (void)snprintf(err_buf, err_cap, "Failed To Send Answer");
        return false;
    }

    pthread_mutex_lock(&run->mu);
    gr_run_remove_req_locked(run, req_id);
    run->last_activity_ms = monotonic_ms();
    pthread_mutex_unlock(&run->mu);

    gr_run_publish(run, true);
    gr_run_unref(run);
    return true;
}

/* --- Async WS worker for interactive ops (send, new, wake, takeover, models, compact, fork) --- */

typedef struct GrAsyncOp {
    GrokManager *gr;
    Client *client;
    char op[32];
    char id[128];
    char nonce[128];
    char *raw_json;
    size_t raw_len;
} GrAsyncOp;

static void gr_extract_str_arr(yyjson_val *arr, char ***out_items, size_t *out_count) {
    *out_items = NULL;
    *out_count = 0u;
    if (!arr || !yyjson_is_arr(arr)) return;
    size_t n = yyjson_arr_size(arr);
    if (n == 0u) return;
    if (n > GR_MAX_MEDIA) n = GR_MAX_MEDIA;
    char **items = (char **)calloc(n, sizeof(char *));
    if (!items) return;
    size_t c = 0u;
    for (size_t i = 0u; i < n; i++) {
        yyjson_val *el = yyjson_arr_get(arr, i);
        if (el && yyjson_is_str(el)) {
            const char *s = yyjson_get_str(el);
            if (s && s[0] != '\0') items[c++] = gr_strdup(s);
        }
    }
    *out_items = items;
    *out_count = c;
}

static void gr_free_str_arr(char **items, size_t count) {
    for (size_t i = 0u; i < count; i++) free(items[i]);
    free(items);
}

static void gr_worker_handle_models(GrokManager *gr, Client *client) {
    pthread_mutex_lock(&gr->models_mu);
    if (!grok_has_auth(gr)) {
        pthread_mutex_unlock(&gr->models_mu);
        gr_emit_models_frame(gr, client, GR_ERR_SIGN_IN);
        return;
    }

    uint64_t now_ms = monotonic_ms();
    bool fresh = false;
    pthread_mutex_lock(&gr->mu);
    fresh = (gr->catalog.live_loaded && gr->catalog.count > 0u &&
             (now_ms - gr->catalog.updated_ms) < GR_MODELS_CACHE_TTL_MS);
    pthread_mutex_unlock(&gr->mu);
    if (fresh) {
        pthread_mutex_unlock(&gr->models_mu);
        gr_emit_models_frame(gr, client, NULL);
        return;
    }

    char err_buf[256] = {0};
    GrokAcpDaemon *d = gr_ensure_daemon(gr, false, err_buf, sizeof(err_buf));
    if (d) {
        yyjson_doc *mresp = NULL;
        if (gr_acp_call_doc(d, "_x.ai/models/list", NULL, NULL, 20000u,
                            &mresp, NULL, err_buf, sizeof(err_buf)) && mresp) {
            gr_update_catalog_from_models_val(gr, yyjson_obj_get(yyjson_doc_get_root(mresp), "result"));
            yyjson_doc_free(mresp);
            err_buf[0] = '\0';
        }
        pthread_mutex_lock(&d->mu);
        d->last_rpc_ms = monotonic_ms();
        if (d->attached_runs == 0u && d->pending_new == 0) {
            d->idle_since_ms = monotonic_ms();
        }
        pthread_mutex_unlock(&d->mu);
        gr_daemon_unref(d);
    }
    pthread_mutex_unlock(&gr->models_mu);

    bool have_any = false;
    pthread_mutex_lock(&gr->mu);
    have_any = (gr->catalog.count > 0u);
    pthread_mutex_unlock(&gr->mu);
    gr_emit_models_frame(gr, client, have_any ? NULL : err_buf);
}

static void *gr_async_op_thread(void *arg) {
    GrAsyncOp *task = (GrAsyncOp *)arg;
    GrokManager *gr = task->gr;
    Client *client = task->client;

    yyjson_doc *doc = task->raw_json ? yyjson_read(task->raw_json, task->raw_len, 0) : NULL;
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    char err_buf[256] = {0};

    if (strcmp(task->op, "models") == 0) {
        gr_worker_handle_models(gr, client);
    } else if (strcmp(task->op, "new") == 0) {
        if (!grok_has_auth(gr)) {
            gr_send_ack(gr, client, "new", task->id, task->nonce, false, GR_ERR_SIGN_IN);
        } else {
            char cwd[PATH_MAX];
            gr_trim_copy(gr_jstr(root, "cwd"), cwd, sizeof(cwd));
            if (cwd[0] == '\0') (void)snprintf(cwd, sizeof(cwd), "%s", gr->home_dir);
            struct stat cst;
            if (stat(cwd, &cst) != 0 || !S_ISDIR(cst.st_mode)) {
                gr_send_ack(gr, client, "new", task->id, task->nonce, false,
                            "Project Folder Is Unavailable");
            } else {
                const char *text = gr_jstr(root, "text");
                char **images = NULL, **files = NULL;
                size_t img_n = 0u, file_n = 0u;
                gr_extract_str_arr(yyjson_obj_get(root, "images"), &images, &img_n);
                gr_extract_str_arr(yyjson_obj_get(root, "files"), &files, &file_n);

                char model[128], effort[32];
                gr_trim_copy(gr_jstr(root, "model"), model, sizeof(model));
                gr_lower_copy(gr_jstr(root, "effort"), effort, sizeof(effort));
                const char *raw_pm = gr_jstr(root, "permissionMode");
                const char *pm = raw_pm[0] ? gr_normalize_permission_mode(raw_pm) : "default";

                if (effort[0] != '\0' && !gr_valid_effort(gr, effort)) {
                    gr_send_ack(gr, client, "new", task->id, task->nonce, false, "Unknown Grok Effort");
                } else if (!gr_valid_permission_mode(gr, pm)) {
                    gr_send_ack(gr, client, "new", task->id, task->nonce, false,
                                "Unknown Grok Execution Mode");
                } else {
                    bool always_approve = (strcmp(pm, "bypassPermissions") == 0 && gr->allow_full_access);
                    GrokAcpDaemon *d = gr_ensure_daemon(gr, always_approve, err_buf, sizeof(err_buf));
                    if (!d) {
                        gr_send_ack(gr, client, "new", task->id, task->nonce, false, err_buf);
                    } else {
                        pthread_mutex_lock(&d->mu);
                        d->pending_new++;
                        d->idle_since_ms = 0u;
                        pthread_mutex_unlock(&d->mu);

                        yyjson_mut_doc *ndoc = yyjson_mut_doc_new(NULL);
                        yyjson_mut_val *np = yyjson_mut_obj(ndoc);
                        yyjson_mut_obj_add_strcpy(ndoc, np, "cwd", cwd);
                        yyjson_mut_obj_add_val(ndoc, np, "mcpServers", yyjson_mut_arr(ndoc));
                        gr_add_session_meta(ndoc, np, pm);
                        yyjson_doc *nresp = NULL;
                        bool nok = gr_acp_call_doc(d, "session/new", ndoc, np, GR_CALL_TIMEOUT_MS,
                                                   &nresp, NULL, err_buf, sizeof(err_buf));
                        yyjson_mut_doc_free(ndoc);

                        char sid[128] = {0};
                        if (nok && nresp) {
                            yyjson_val *res = yyjson_obj_get(yyjson_doc_get_root(nresp), "result");
                            gr_trim_copy(gr_jstr(res, "sessionId"), sid, sizeof(sid));
                        }
                        if (!nok || sid[0] == '\0') {
                            pthread_mutex_lock(&d->mu);
                            if (d->pending_new > 0) d->pending_new--;
                            if (d->attached_runs == 0u && d->pending_new == 0) {
                                d->idle_since_ms = monotonic_ms();
                            }
                            pthread_mutex_unlock(&d->mu);
                            if (nresp) yyjson_doc_free(nresp);
                            gr_daemon_unref(d);
                            gr_send_ack(gr, client, "new", task->id, task->nonce, false,
                                        err_buf[0] ? err_buf : "Grok Did Not Return A Session ID");
                        } else {
                            GrokRun *run = gr_run_create(gr, d, sid, cwd, pm);
                            if (!run) {
                                pthread_mutex_lock(&d->mu);
                                if (d->pending_new > 0) d->pending_new--;
                                if (d->attached_runs == 0u && d->pending_new == 0) {
                                    d->idle_since_ms = monotonic_ms();
                                }
                                pthread_mutex_unlock(&d->mu);
                                if (nresp) yyjson_doc_free(nresp);
                                gr_daemon_unref(d);
                                gr_send_ack(gr, client, "new", task->id, task->nonce, false, "Out Of Memory");
                            } else {
                                if (nresp) {
                                    gr_apply_session_state_to_run(
                                        run, yyjson_obj_get(yyjson_doc_get_root(nresp), "result"));
                                    yyjson_doc_free(nresp);
                                }
                                pthread_mutex_lock(&d->mu);
                                if (d->pending_new > 0) d->pending_new--;
                                d->attached_runs++;
                                d->idle_since_ms = 0u;
                                pthread_mutex_unlock(&d->mu);

                                if (!gr_apply_session_prefs(run, model, effort, pm, true, true,
                                                            err_buf, sizeof(err_buf))) {
                                    gr_run_detach_and_close(run, 2000u);
                                    gr_run_unref(run);
                                    gr_daemon_unref(d);
                                    gr_send_ack(gr, client, "new", task->id, task->nonce, false, err_buf);
                                } else {
                                    pthread_mutex_lock(&gr->mu);
                                    if (gr->run_count == gr->run_cap) {
                                        size_t ncap = gr->run_cap > 0u ? gr->run_cap * 2u : 8u;
                                        GrokRun **nr = (GrokRun **)realloc(gr->runs, ncap * sizeof(*nr));
                                        if (nr) { gr->runs = nr; gr->run_cap = ncap; }
                                    }
                                    if (gr->run_count < gr->run_cap) {
                                        gr_run_ref(run);
                                        gr->runs[gr->run_count++] = run;
                                    }
                                GrokPref *pp = gr_upsert_pref_locked(gr, sid);
                                if (pp) {
                                    if (model[0]) (void)snprintf(pp->model, sizeof(pp->model), "%s", model);
                                    if (effort[0]) {
                                        pp->has_effort = true;
                                        (void)snprintf(pp->effort, sizeof(pp->effort), "%s", effort);
                                    }
                                    (void)snprintf(pp->permission_mode, sizeof(pp->permission_mode), "%s", pm);
                                    (void)gr_state_save_locked(gr);
                                }
                                pthread_mutex_unlock(&gr->mu);

                                bool pok = gr_run_start_prompt(run, text, (const char *const *)images, img_n,
                                                               (const char *const *)files, file_n,
                                                               err_buf, sizeof(err_buf));
                                gr_run_unref(run);
                                gr_daemon_unref(d);
                                gr_send_ack_extra(gr, client, "new", task->id, task->nonce,
                                                  pok, pok ? NULL : err_buf, "thread", sid, false, false);
                                if (pok) gr_broadcast_threads(gr);
                                }
                            }
                        }
                    }
                }
                gr_free_str_arr(images, img_n);
                gr_free_str_arr(files, file_n);
            }
        }
    } else if (strcmp(task->op, "send") == 0) {
        if (!grok_has_auth(gr)) {
            gr_send_ack(gr, client, "send", task->id, task->nonce, false, GR_ERR_SIGN_IN);
        } else {
            const char *text = gr_jstr(root, "text");
            bool takeover = gr_jbool(root, "takeover", false);
            char **images = NULL, **files = NULL;
            size_t img_n = 0u, file_n = 0u;
            gr_extract_str_arr(yyjson_obj_get(root, "images"), &images, &img_n);
            gr_extract_str_arr(yyjson_obj_get(root, "files"), &files, &file_n);

            bool ok = true;
            if (takeover) {
                ok = gr_release_external(gr, task->id, err_buf, sizeof(err_buf));
            }
            GrokRun *run = ok ? gr_ensure_run(gr, task->id, err_buf, sizeof(err_buf)) : NULL;
            if (!run) {
                gr_send_ack(gr, client, "send", task->id, task->nonce, false,
                            err_buf[0] ? err_buf : "Grok Session Is Not Active");
            } else {
                bool pok = gr_run_start_prompt(run, text, (const char *const *)images, img_n,
                                               (const char *const *)files, file_n,
                                               err_buf, sizeof(err_buf));
                gr_run_unref(run);
                gr_send_ack_extra(gr, client, "send", task->id, task->nonce,
                                  pok, pok ? NULL : err_buf, NULL, NULL, true, false);
            }
            gr_free_str_arr(images, img_n);
            gr_free_str_arr(files, file_n);
        }
    } else if (strcmp(task->op, "wake") == 0 || strcmp(task->op, "takeover") == 0) {
        if (!grok_has_auth(gr)) {
            gr_send_ack(gr, client, task->op, task->id, task->nonce, false, GR_ERR_SIGN_IN);
        } else {
            bool ok = gr_release_external(gr, task->id, err_buf, sizeof(err_buf));
            GrokRun *run = ok ? gr_ensure_run(gr, task->id, err_buf, sizeof(err_buf)) : NULL;
            if (!run) {
                gr_send_ack(gr, client, task->op, task->id, task->nonce, false,
                            err_buf[0] ? err_buf : "Could Not Attach To Grok Session");
            } else {
                const char *text = gr_jstr(root, "text");
                if (strcmp(task->op, "takeover") == 0 && gr_str_has_non_ws(text)) {
                    char **images = NULL, **files = NULL;
                    size_t img_n = 0u, file_n = 0u;
                    gr_extract_str_arr(yyjson_obj_get(root, "images"), &images, &img_n);
                    gr_extract_str_arr(yyjson_obj_get(root, "files"), &files, &file_n);
                    ok = gr_run_start_prompt(run, text, (const char *const *)images, img_n,
                                             (const char *const *)files, file_n,
                                             err_buf, sizeof(err_buf));
                    gr_free_str_arr(images, img_n);
                    gr_free_str_arr(files, file_n);
                }
                gr_run_unref(run);
                (void)gr_open_session(gr, client, task->id, false);
                gr_send_ack(gr, client, task->op, task->id, task->nonce, ok, ok ? NULL : err_buf);
                if (ok) gr_broadcast_threads(gr);
            }
        }
    } else if (strcmp(task->op, "compact") == 0) {
        if (!grok_has_auth(gr)) {
            gr_send_ack(gr, client, "compact", task->id, task->nonce, false, GR_ERR_SIGN_IN);
        } else {
            bool takeover = gr_jbool(root, "takeover", false);
            bool ok = !takeover || gr_release_external(gr, task->id, err_buf, sizeof(err_buf));
            GrokRun *run = ok ? gr_ensure_run(gr, task->id, err_buf, sizeof(err_buf)) : NULL;
            if (!run) {
                gr_send_ack(gr, client, "compact", task->id, task->nonce, false, err_buf);
            } else {
                pthread_mutex_lock(&run->mu);
                GrokAcpDaemon *d = run->daemon;
                if (d) gr_daemon_ref(d);
                pthread_mutex_unlock(&run->mu);
                if (d) {
                    yyjson_mut_doc *cdoc = yyjson_mut_doc_new(NULL);
                    yyjson_mut_val *cp = yyjson_mut_obj(cdoc);
                    yyjson_mut_obj_add_strcpy(cdoc, cp, "session_id", task->id);
                    ok = gr_acp_call_doc(d, "_x.ai/compact_conversation", cdoc, cp,
                                         GR_CALL_TIMEOUT_MS, NULL, NULL, err_buf, sizeof(err_buf));
                    yyjson_mut_doc_free(cdoc);
                    gr_daemon_unref(d);
                } else {
                    ok = false;
                }
                gr_run_unref(run);
                gr_send_ack(gr, client, "compact", task->id, task->nonce, ok, ok ? NULL : err_buf);
            }
        }
    } else if (strcmp(task->op, "fork") == 0) {
        if (!grok_has_auth(gr)) {
            gr_send_ack(gr, client, "fork", task->id, task->nonce, false, GR_ERR_SIGN_IN);
        } else {
            GrokAcpDaemon *d = gr_ensure_daemon(gr, false, err_buf, sizeof(err_buf));
            if (!d) {
                gr_send_ack(gr, client, "fork", task->id, task->nonce, false, err_buf);
            } else {
                yyjson_mut_doc *fdoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *fp = yyjson_mut_obj(fdoc);
                yyjson_mut_obj_add_strcpy(fdoc, fp, "sourceSessionId", task->id);
                yyjson_doc *fresp = NULL;
                bool ok = gr_acp_call_doc(d, "_x.ai/session/fork", fdoc, fp, GR_CALL_TIMEOUT_MS,
                                          &fresp, NULL, err_buf, sizeof(err_buf));
                yyjson_mut_doc_free(fdoc);
                char new_sid[128] = {0};
                if (ok && fresp) {
                    yyjson_val *res = yyjson_obj_get(yyjson_doc_get_root(fresp), "result");
                    yyjson_val *inner = yyjson_is_obj(res) ? yyjson_obj_get(res, "result") : NULL;
                    if (inner && yyjson_is_obj(inner)) res = inner;
                    const char *ns = gr_jstr(res, "sessionId");
                    if (ns[0] == '\0') ns = gr_jstr(res, "session_id");
                    gr_trim_copy(ns, new_sid, sizeof(new_sid));
                }
                if (fresp) yyjson_doc_free(fresp);
                pthread_mutex_lock(&d->mu);
                if (d->attached_runs == 0u && d->pending_new == 0) d->idle_since_ms = monotonic_ms();
                pthread_mutex_unlock(&d->mu);
                gr_daemon_unref(d);
                if (!ok || new_sid[0] == '\0') {
                    gr_send_ack(gr, client, "fork", task->id, task->nonce, false,
                                err_buf[0] ? err_buf : "Grok Did Not Return A Forked Session ID");
                } else {
                    gr_broadcast_threads(gr);
                    gr_send_ack_extra(gr, client, "fork", task->id, task->nonce,
                                      true, NULL, "thread", new_sid, false, false);
                }
            }
        }
    }

    if (doc) yyjson_doc_free(doc);
    free(task->raw_json);
    free(task);

    pthread_mutex_lock(&gr->mu);
    gr->active_workers--;
    pthread_cond_broadcast(&gr->stop_cv);
    pthread_mutex_unlock(&gr->mu);
    return NULL;
}

static bool gr_dispatch_async_op(
    GrokManager *gr,
    Client *client,
    const char *op,
    const char *id,
    const char *nonce,
    yyjson_val *root
) {
    GrAsyncOp *task = (GrAsyncOp *)calloc(1u, sizeof(*task));
    if (!task) return false;
    task->gr = gr;
    task->client = client;
    (void)snprintf(task->op, sizeof(task->op), "%s", op);
    (void)snprintf(task->id, sizeof(task->id), "%s", id ? id : "");
    (void)snprintf(task->nonce, sizeof(task->nonce), "%s", nonce ? nonce : "");
    if (root) {
        size_t len = 0u;
        task->raw_json = yyjson_val_write(root, 0, &len);
        task->raw_len = len;
    }

    pthread_mutex_lock(&gr->mu);
    if (gr->stopping) {
        pthread_mutex_unlock(&gr->mu);
        free(task->raw_json);
        free(task);
        return false;
    }
    gr->active_workers++;
    pthread_mutex_unlock(&gr->mu);

    pthread_t tid;
    if (pthread_create(&tid, NULL, gr_async_op_thread, task) != 0) {
        pthread_mutex_lock(&gr->mu);
        gr->active_workers--;
        pthread_cond_broadcast(&gr->stop_cv);
        pthread_mutex_unlock(&gr->mu);
        free(task->raw_json);
        free(task);
        return false;
    }
    (void)pthread_detach(tid);
    return true;
}

/* --- Idle reaping & Dormancy-respecting monitor thread --- */

static void gr_reap_idle_daemons(GrokManager *gr, bool immediate_dormant) {
    uint64_t now_ms = monotonic_ms();
    GrokAcpDaemon *to_close[2] = {NULL, NULL};

    pthread_mutex_lock(&gr->mu);
    if (gr->stopping) {
        pthread_mutex_unlock(&gr->mu);
        return;
    }
    bool has_watchers = gr_has_watchers_locked(gr, NULL);
    for (int slot = 0; slot < 2; slot++) {
        GrokAcpDaemon *d = gr->daemons[slot];
        if (!d) continue;
        pthread_mutex_lock(&d->mu);
        if (d->closed || d->closing || d->attached_runs > 0u || d->pending_new > 0 || has_watchers) {
            d->idle_since_ms = 0u;
            pthread_mutex_unlock(&d->mu);
            continue;
        }
        if (immediate_dormant) {
            d->closing = true;
            to_close[slot] = d;
            gr->daemons[slot] = NULL;
            pthread_mutex_unlock(&d->mu);
            continue;
        }
        if (d->idle_since_ms == 0u) {
            d->idle_since_ms = now_ms;
            pthread_mutex_unlock(&d->mu);
            continue;
        }
        if ((now_ms - d->idle_since_ms) >= GR_DAEMON_IDLE_TIMEOUT_MS) {
            d->closing = true;
            to_close[slot] = d;
            gr->daemons[slot] = NULL;
        }
        pthread_mutex_unlock(&d->mu);
    }
    pthread_mutex_unlock(&gr->mu);

    for (int slot = 0; slot < 2; slot++) {
        if (to_close[slot]) {
            gr_daemon_close(to_close[slot]);
            gr_daemon_unref(to_close[slot]);
        }
    }
}

static void gr_reap_idle_runs(GrokManager *gr) {
    uint64_t now_ms = monotonic_ms();
    GrokRun **to_close = NULL;
    size_t close_n = 0u;

    pthread_mutex_lock(&gr->mu);
    if (gr->stopping) {
        pthread_mutex_unlock(&gr->mu);
        return;
    }
    size_t keep = 0u;
    for (size_t i = 0u; i < gr->run_count; i++) {
        GrokRun *r = gr->runs[i];
        bool watched = gr_has_watchers_locked(gr, r->id);
        bool reap = false;
        if (!watched) {
            pthread_mutex_lock(&r->mu);
            if (!r->running && r->active_prompts == 0 && !r->loading && r->request_count == 0u) {
                uint64_t since = r->last_activity_ms;
                if (r->unwatched_since_ms > since) since = r->unwatched_since_ms;
                if (since > 0u && (now_ms - since) >= GR_IDLE_SESSION_TIMEOUT_MS) {
                    reap = true;
                }
            }
            pthread_mutex_unlock(&r->mu);
        }
        if (reap) {
            GrokRun **g = (GrokRun **)realloc(to_close, (close_n + 1u) * sizeof(*g));
            if (g) {
                to_close = g;
                to_close[close_n++] = r; /* transfers manager ref */
            } else {
                gr->runs[keep++] = r;
            }
        } else {
            gr->runs[keep++] = r;
        }
    }
    gr->run_count = keep;
    pthread_mutex_unlock(&gr->mu);

    for (size_t i = 0u; i < close_n; i++) {
        gr_run_detach_and_close(to_close[i], 2000u);
        gr_run_unref(to_close[i]);
    }
    free(to_close);
}

static void gr_flush_dirty_runs(GrokManager *gr) {
    GrokRun **dirty = NULL;
    size_t dirty_n = 0u;
    pthread_mutex_lock(&gr->mu);
    for (size_t i = 0u; i < gr->run_count; i++) {
        GrokRun *r = gr->runs[i];
        pthread_mutex_lock(&r->mu);
        bool is_dirty = r->dirty_publish;
        pthread_mutex_unlock(&r->mu);
        if (is_dirty) {
            GrokRun **g = (GrokRun **)realloc(dirty, (dirty_n + 1u) * sizeof(*g));
            if (g) {
                dirty = g;
                gr_run_ref(r);
                dirty[dirty_n++] = r;
            }
        }
    }
    pthread_mutex_unlock(&gr->mu);

    for (size_t i = 0u; i < dirty_n; i++) {
        gr_run_publish(dirty[i], true);
        gr_run_unref(dirty[i]);
    }
    free(dirty);
}

static void *gr_monitor_thread(void *arg) {
    GrokManager *gr = (GrokManager *)arg;

    for (;;) {
        pthread_mutex_lock(&gr->mu);
        bool stopping = gr->stopping;
        pthread_mutex_unlock(&gr->mu);
        if (stopping) break;

        if (gr->hub && !hub_is_active(gr->hub)) {
            /* Dormancy: immediately reap idle ACP daemons and block until ActivityGate wakes (0.0% CPU). */
            gr_reap_idle_daemons(gr, true);
            (void)hub_wait_active(gr->hub, -1);
            continue;
        }

        gr_flush_dirty_runs(gr);
        gr_reap_idle_runs(gr);
        gr_reap_idle_daemons(gr, false);

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += (time_t)(GR_POLL_INTERVAL_MS / 1000u);
        ts.tv_nsec += (long)((GR_POLL_INTERVAL_MS % 1000u) * 1000000u);
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }

        pthread_mutex_lock(&gr->mu);
        if (!gr->stopping) {
            (void)pthread_cond_timedwait(&gr->stop_cv, &gr->mu, &ts);
        }
        pthread_mutex_unlock(&gr->mu);
    }
    return NULL;
}

/* --- Settings / permissionMode / effort handler --- */

static void gr_handle_settings_op(
    GrokManager *gr,
    Client *client,
    const char *op,
    const char *id,
    const char *nonce,
    yyjson_val *root
) {
    if (!id || id[0] == '\0') {
        gr_send_ack(gr, client, op, id, nonce, false, "Session ID Is Required");
        return;
    }

    bool has_model = false;
    bool has_effort = false;
    bool has_mode = false;
    char model[128] = {0};
    char effort[32] = {0};
    char mode[32] = {0};

    if (strcmp(op, "permissionMode") == 0) {
        const char *raw = gr_jstr(root, "permissionMode");
        if (raw[0] == '\0') raw = gr_jstr(root, "mode");
        if (raw[0] == '\0') raw = gr_jstr(root, "value");
        const char *norm = raw[0] ? gr_normalize_permission_mode(raw) : "default";
        if (!gr_valid_permission_mode(gr, norm)) {
            gr_send_ack(gr, client, op, id, nonce, false, "Unknown Grok Execution Mode");
            return;
        }
        has_mode = true;
        (void)snprintf(mode, sizeof(mode), "%s", norm);
    } else if (strcmp(op, "effort") == 0) {
        yyjson_val *ev = yyjson_obj_get(root, "effort");
        if (!ev) ev = yyjson_obj_get(root, "value");
        if (!ev) {
            gr_send_ack(gr, client, op, id, nonce, false, "Nothing To Change");
            return;
        }
        const char *raw = yyjson_is_str(ev) ? yyjson_get_str(ev) : "";
        gr_lower_copy(raw, effort, sizeof(effort));
        if (effort[0] != '\0' && !gr_valid_effort(gr, effort)) {
            gr_send_ack(gr, client, op, id, nonce, false, "Unknown Grok Effort");
            return;
        }
        has_effort = true;
    } else {
        yyjson_val *mv = yyjson_obj_get(root, "model");
        yyjson_val *ev = yyjson_obj_get(root, "effort");
        yyjson_val *pv = yyjson_obj_get(root, "permissionMode");
        if (!mv && !ev && !pv) {
            gr_send_ack(gr, client, op, id, nonce, false, "Nothing To Change");
            return;
        }
        if (mv && yyjson_is_str(mv)) {
            gr_trim_copy(yyjson_get_str(mv), model, sizeof(model));
            has_model = true;
        }
        if (ev) {
            const char *raw = yyjson_is_str(ev) ? yyjson_get_str(ev) : "";
            gr_lower_copy(raw, effort, sizeof(effort));
            if (effort[0] != '\0' && !gr_valid_effort(gr, effort)) {
                gr_send_ack(gr, client, op, id, nonce, false, "Unknown Grok Effort");
                return;
            }
            has_effort = true;
        }
        if (pv && yyjson_is_str(pv)) {
            const char *raw = yyjson_get_str(pv);
            const char *norm = raw[0] ? gr_normalize_permission_mode(raw) : "default";
            if (!gr_valid_permission_mode(gr, norm)) {
                gr_send_ack(gr, client, op, id, nonce, false, "Unknown Grok Execution Mode");
                return;
            }
            has_mode = true;
            (void)snprintf(mode, sizeof(mode), "%s", norm);
        }
    }

    GrokRun *run = gr_find_run_ref(gr, id);
    if (run) {
        char err_buf[256] = {0};
        bool live_ok = true;
        pthread_mutex_lock(&run->mu);
        bool alive = run->alive;
        GrokAcpDaemon *d = alive ? run->daemon : NULL;
        if (d) gr_daemon_ref(d);
        char prev_mode[32];
        (void)snprintf(prev_mode, sizeof(prev_mode), "%s", run->permission_mode);
        pthread_mutex_unlock(&run->mu);

        if (d) {
            if (has_model && model[0] != '\0') {
                live_ok = gr_acp_set_model(d, id, model, err_buf, sizeof(err_buf));
                if (live_ok) {
                    pthread_mutex_lock(&run->mu);
                    (void)snprintf(run->model, sizeof(run->model), "%s", model);
                    pthread_mutex_unlock(&run->mu);
                }
            }
            if (live_ok && has_effort) {
                if (effort[0] != '\0') {
                    live_ok = gr_acp_set_config_option(d, id, "reasoning_effort", effort,
                                                       NULL, err_buf, sizeof(err_buf));
                } else {
                    (void)gr_acp_set_config_option(d, id, "reasoning_effort", "", NULL, NULL, 0u);
                }
                if (live_ok) {
                    pthread_mutex_lock(&run->mu);
                    (void)snprintf(run->effort, sizeof(run->effort), "%s", effort);
                    pthread_mutex_unlock(&run->mu);
                }
            }
            if (live_ok && has_mode) {
                live_ok = gr_apply_mode_notifications(d, id, prev_mode, mode);
                if (live_ok) {
                    pthread_mutex_lock(&run->mu);
                    (void)snprintf(run->permission_mode, sizeof(run->permission_mode), "%s", mode);
                    pthread_mutex_unlock(&run->mu);
                } else {
                    (void)snprintf(err_buf, sizeof(err_buf), "Could Not Apply Grok Execution Mode");
                }
            }
            pthread_mutex_lock(&d->mu);
            d->last_rpc_ms = monotonic_ms();
            pthread_mutex_unlock(&d->mu);
            gr_daemon_unref(d);
        }
        if (!live_ok) {
            gr_run_unref(run);
            gr_send_ack(gr, client, op, id, nonce, false,
                        err_buf[0] ? err_buf : "Could Not Update Grok Settings");
            return;
        }
        gr_run_publish(run, true);
        gr_run_unref(run);
    }

    pthread_mutex_lock(&gr->mu);
    GrokPref *p = gr_upsert_pref_locked(gr, id);
    if (p) {
        if (has_model && model[0] != '\0') (void)snprintf(p->model, sizeof(p->model), "%s", model);
        if (has_effort) {
            p->has_effort = true;
            (void)snprintf(p->effort, sizeof(p->effort), "%s", effort);
        }
        if (has_mode) (void)snprintf(p->permission_mode, sizeof(p->permission_mode), "%s", mode);
        (void)gr_state_save_locked(gr);
    }
    pthread_mutex_unlock(&gr->mu);

    (void)gr_open_session(gr, client, id, false);
    gr_send_ack(gr, client, op, id, nonce, true, NULL);
}

/* --- Public lifecycle & WS API --- */

GrokManager *grok_create(Hub *hub, const char *home_dir) {
    GrokManager *gr = (GrokManager *)calloc(1u, sizeof(*gr));
    if (!gr) return NULL;
    gr->hub = hub;
    gr->allow_full_access = true;
    (void)snprintf(gr->home_dir, sizeof(gr->home_dir), "%s", home_dir ? home_dir : "");
    const char *env_gh = getenv("GROK_HOME");
    if (env_gh && env_gh[0] != '\0') {
        (void)snprintf(gr->grok_home, sizeof(gr->grok_home), "%s", env_gh);
    } else {
        (void)snprintf(gr->grok_home, sizeof(gr->grok_home), "%s/.grok", gr->home_dir);
    }
    atomic_init(&gr->active_runs, 0u);
    pthread_mutex_init(&gr->client_mu, NULL);
    pthread_mutex_init(&gr->mu, NULL);
    pthread_cond_init(&gr->stop_cv, NULL);
    pthread_mutex_init(&gr->models_mu, NULL);
    pthread_mutex_lock(&gr->mu);
    gr_state_load_locked(gr);
    pthread_mutex_unlock(&gr->mu);
    return gr;
}

void grok_start(GrokManager *gr) {
    if (!gr) return;
    /* Never prewarm Grok ACP on startup; only index local sessions and start idle monitor. */
    pthread_mutex_lock(&gr->mu);
    gr_scan_sessions_locked(gr, true);
    if (!gr->started && !gr->stopping) {
        if (pthread_create(&gr->monitor_tid, NULL, gr_monitor_thread, gr) == 0) {
            gr->started = true;
        }
    }
    pthread_mutex_unlock(&gr->mu);
}

void grok_stop(GrokManager *gr) {
    if (!gr) return;

    bool join_mon = false;
    pthread_t mtid;
    GrokRun **runs_to_close = NULL;
    size_t run_n = 0u;
    GrokAcpDaemon *daemons_to_close[2] = {NULL, NULL};

    pthread_mutex_lock(&gr->mu);
    gr->stopping = true;
    join_mon = gr->started;
    mtid = gr->monitor_tid;
    gr->started = false;
    runs_to_close = gr->runs;
    run_n = gr->run_count;
    gr->runs = NULL;
    gr->run_count = 0u;
    gr->run_cap = 0u;
    for (int s = 0; s < 2; s++) {
        daemons_to_close[s] = gr->daemons[s];
        gr->daemons[s] = NULL;
    }
    pthread_cond_broadcast(&gr->stop_cv);
    pthread_mutex_unlock(&gr->mu);

    if (gr->hub) {
        hub_wake_waiters(gr->hub);
    }

    if (join_mon) {
        (void)pthread_join(mtid, NULL);
    }

    for (size_t i = 0u; i < run_n; i++) {
        gr_run_detach_and_close(runs_to_close[i], 500u);
        gr_run_unref(runs_to_close[i]);
    }
    free(runs_to_close);

    for (int s = 0; s < 2; s++) {
        if (daemons_to_close[s]) {
            gr_daemon_close(daemons_to_close[s]);
            gr_daemon_unref(daemons_to_close[s]);
        }
    }

    /* Wait for all reader, prompt, and async op threads to exit cleanly. */
    pthread_mutex_lock(&gr->mu);
    while (gr->active_workers > 0) {
        pthread_cond_wait(&gr->stop_cv, &gr->mu);
    }
    pthread_mutex_unlock(&gr->mu);
}

void grok_destroy(GrokManager *gr) {
    if (!gr) return;
    grok_stop(gr);

    pthread_mutex_lock(&gr->mu);
    free(gr->threads);
    gr->threads = NULL;
    gr->thread_count = 0u;
    free(gr->prefs);
    gr->prefs = NULL;
    gr->pref_count = 0u;
    gr->pref_cap = 0u;
    free(gr->watches);
    gr->watches = NULL;
    gr->watch_count = 0u;
    gr->watch_cap = 0u;
    gr_catalog_free(&gr->catalog);
    pthread_mutex_unlock(&gr->mu);

    pthread_mutex_lock(&gr->client_mu);
    free(gr->clients);
    gr->clients = NULL;
    gr->client_count = 0u;
    gr->client_cap = 0u;
    pthread_mutex_unlock(&gr->client_mu);

    pthread_mutex_destroy(&gr->models_mu);
    pthread_cond_destroy(&gr->stop_cv);
    pthread_mutex_destroy(&gr->mu);
    pthread_mutex_destroy(&gr->client_mu);
    free(gr);
}

bool grok_available(const GrokManager *gr) {
    if (!gr) return false;
    char bin[PATH_MAX];
    if (gr_find_binary(gr, bin, sizeof(bin))) return true;
    char sess_dir[PATH_MAX];
    (void)snprintf(sess_dir, sizeof(sess_dir), "%s/sessions", gr->grok_home);
    struct stat st;
    return (stat(sess_dir, &st) == 0 && S_ISDIR(st.st_mode));
}

bool grok_signed_in(const GrokManager *gr) {
    return grok_has_auth(gr);
}

size_t grok_running_count(const GrokManager *gr) {
    if (!gr) return 0u;
    return atomic_load_explicit(&gr->active_runs, memory_order_relaxed);
}

void grok_append_active_sessions(GrokManager *gr, yyjson_mut_doc *doc, yyjson_mut_val *arr) {
    if (!gr || !doc || !arr) return;
    pthread_mutex_lock(&gr->mu);
    for (size_t i = 0u; i < gr->run_count; i++) {
        GrokRun *r = gr->runs[i];
        if (!r) continue;
        pthread_mutex_lock(&r->mu);
        bool running = r->alive && (r->running || r->active_prompts > 0);
        bool needs_you = r->alive && r->request_count > 0u;
        if (running || needs_you) {
            yyjson_mut_val *o = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, o, "provider", "grok");
            yyjson_mut_obj_add_strcpy(doc, o, "id", r->id);
            yyjson_mut_obj_add_strcpy(doc, o, "title", r->title[0] ? r->title : "Grok");
            yyjson_mut_obj_add_bool(doc, o, "running", running);
            yyjson_mut_obj_add_bool(doc, o, "needsYou", needs_you);
            yyjson_mut_obj_add_bool(doc, o, "hasSwarm", false);
            yyjson_mut_obj_add_bool(doc, o, "swarmActive", false);
            yyjson_mut_obj_add_int(doc, o, "swarmWorking", 0);
            yyjson_mut_obj_add_int(doc, o, "swarmTotal", 0);
            yyjson_mut_obj_add_sint(doc, o, "updatedAt", r->recency_ms);
            yyjson_mut_arr_add_val(arr, o);
        }
        pthread_mutex_unlock(&r->mu);
    }
    pthread_mutex_unlock(&gr->mu);
}

void grok_send_threads(GrokManager *gr, Client *client) {
    if (!gr || !client) return;
    gr_client_register(gr, client);
    pthread_mutex_lock(&gr->mu);
    gr_scan_sessions_locked(gr, false);
    size_t len = 0u;
    char *json = gr_build_threads_json_locked(gr, &len);
    pthread_mutex_unlock(&gr->mu);
    if (json) {
        gr_push_safe(gr, client, json, len);
        free(json);
    }
}

void grok_send_models(GrokManager *gr, Client *client) {
    if (!gr || !client) return;
    gr_client_register(gr, client);
    /* Strictly check auth guard before ever launching a worker or ACP daemon. */
    if (!grok_has_auth(gr)) {
        gr_emit_models_frame(gr, client, GR_ERR_SIGN_IN);
        return;
    }
    uint64_t now_ms = monotonic_ms();
    bool fresh = false;
    pthread_mutex_lock(&gr->mu);
    fresh = (gr->catalog.live_loaded && gr->catalog.count > 0u &&
             (now_ms - gr->catalog.updated_ms) < GR_MODELS_CACHE_TTL_MS);
    pthread_mutex_unlock(&gr->mu);
    if (fresh) {
        gr_emit_models_frame(gr, client, NULL);
        return;
    }
    if (!gr_dispatch_async_op(gr, client, "models", "", "", NULL)) {
        gr_emit_models_frame(gr, client, NULL);
    }
}

void grok_send_projects(GrokManager *gr, Client *client) {
    if (!gr || !client) return;
    gr_client_register(gr, client);
    pthread_mutex_lock(&gr->mu);
    gr_scan_sessions_locked(gr, false);

    typedef struct GrProj {
        char cwd[PATH_MAX];
        char origin[16];
        int threads;
        int64_t recency;
    } GrProj;
    GrProj *projs = NULL;
    size_t pcount = 0u;
    size_t pcap = 0u;
    for (size_t i = 0u; i < gr->thread_count; i++) {
        const GrokThread *t = &gr->threads[i];
        if (t->cwd[0] == '\0') continue;
        const GrokPref *pref = gr_find_pref_locked(gr, t->id);
        if (pref && pref->archived) continue;

        GrProj *found = NULL;
        for (size_t j = 0u; j < pcount; j++) {
            if (strcmp(projs[j].cwd, t->cwd) == 0) { found = &projs[j]; break; }
        }
        if (!found) {
            if (pcount == pcap) {
                size_t ncap = pcap > 0u ? pcap * 2u : 16u;
                GrProj *g = (GrProj *)realloc(projs, ncap * sizeof(*projs));
                if (!g) break;
                projs = g;
                pcap = ncap;
            }
            found = &projs[pcount++];
            memset(found, 0, sizeof(*found));
            (void)snprintf(found->cwd, sizeof(found->cwd), "%s", t->cwd);
            (void)snprintf(found->origin, sizeof(found->origin), "%s", t->origin);
        }
        found->threads++;
        if (t->recency_ms > found->recency) found->recency = t->recency_ms;
    }
    char home_copy[PATH_MAX];
    (void)snprintf(home_copy, sizeof(home_copy), "%s", gr->home_dir);
    pthread_mutex_unlock(&gr->mu);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc) {
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "t", "projects");
        yyjson_mut_obj_add_str(doc, root, "provider", "grok");
        yyjson_mut_obj_add_strcpy(doc, root, "home", home_copy);
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        for (size_t i = 0u; i < pcount; i++) {
            yyjson_mut_val *po = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, po, "cwd", projs[i].cwd);
            yyjson_mut_obj_add_int(doc, po, "threads", projs[i].threads);
            yyjson_mut_obj_add_sint(doc, po, "recency", projs[i].recency);
            yyjson_mut_obj_add_strcpy(doc, po, "origin", projs[i].origin[0] ? projs[i].origin : "app");
            yyjson_mut_arr_add_val(arr, po);
        }
        yyjson_mut_obj_add_val(doc, root, "projects", arr);
        gr_emit_doc(gr, client, doc);
        yyjson_mut_doc_free(doc);
    }
    free(projs);
}

bool grok_handle_ws(GrokManager *gr, Client *client, const char *op, yyjson_val *root) {
    if (!gr || !client || !op) return false;
    gr_client_register(gr, client);
    const char *id = gr_jstr(root, "id");
    const char *nonce = gr_jstr(root, "nonce");

    if (strcmp(op, "threads") == 0) {
        grok_send_threads(gr, client);
        return true;
    }
    if (strcmp(op, "models") == 0) {
        grok_send_models(gr, client);
        return true;
    }
    if (strcmp(op, "projects") == 0) {
        grok_send_projects(gr, client);
        return true;
    }
    if (strcmp(op, "project") == 0) {
        const char *cwd = gr_jstr(root, "cwd");
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "project");
            yyjson_mut_obj_add_str(doc, r, "provider", "grok");
            yyjson_mut_obj_add_strcpy(doc, r, "cwd", cwd);
            yyjson_mut_val *tarr = yyjson_mut_arr(doc);
            pthread_mutex_lock(&gr->mu);
            gr_scan_sessions_locked(gr, false);
            for (size_t i = 0u; gr->threads && i < gr->thread_count; i++) {
                const GrokPref *pref = gr_find_pref_locked(gr, gr->threads[i].id);
                if (pref && pref->archived) continue;
                if (strcmp(gr->threads[i].cwd, cwd) == 0) {
                    const GrokRun *lr = gr_find_run_locked(gr, gr->threads[i].id);
                    gr_append_thread_json(doc, tarr, &gr->threads[i], pref, lr);
                }
            }
            pthread_mutex_unlock(&gr->mu);
            yyjson_mut_obj_add_val(doc, r, "threads", tarr);
            gr_emit_doc(gr, client, doc);
            yyjson_mut_doc_free(doc);
        }
        return true;
    }
    if (strcmp(op, "group") == 0) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "ack");
            yyjson_mut_obj_add_str(doc, r, "op", "group");
            yyjson_mut_obj_add_str(doc, r, "provider", "grok");
            yyjson_mut_obj_add_strcpy(doc, r, "id", id);
            if (nonce[0] != '\0') yyjson_mut_obj_add_strcpy(doc, r, "nonce", nonce);
            yyjson_mut_obj_add_bool(doc, r, "ok", true);
            yyjson_mut_val *tarr = yyjson_mut_arr(doc);
            pthread_mutex_lock(&gr->mu);
            gr_scan_sessions_locked(gr, false);
            for (size_t i = 0u; i < gr->thread_count; i++) {
                const GrokPref *pref = gr_find_pref_locked(gr, gr->threads[i].id);
                if (pref && pref->archived) continue;
                char gid[80];
                gr_make_group_id(gr->threads[i].cwd, gid, sizeof(gid));
                if (gid[0] != '\0' && strcmp(gid, id) == 0) {
                    const GrokRun *lr = gr_find_run_locked(gr, gr->threads[i].id);
                    gr_append_thread_json(doc, tarr, &gr->threads[i], pref, lr);
                }
            }
            pthread_mutex_unlock(&gr->mu);
            yyjson_mut_obj_add_val(doc, r, "threads", tarr);
            gr_emit_doc(gr, client, doc);
            yyjson_mut_doc_free(doc);
        }
        return true;
    }
    if (strcmp(op, "search") == 0) {
        const char *q = gr_jstr(root, "query");
        if (q[0] == '\0') q = gr_jstr(root, "q");
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "ack");
            yyjson_mut_obj_add_str(doc, r, "op", "search");
            yyjson_mut_obj_add_str(doc, r, "provider", "grok");
            yyjson_mut_obj_add_strcpy(doc, r, "id", id);
            if (nonce[0] != '\0') yyjson_mut_obj_add_strcpy(doc, r, "nonce", nonce);
            yyjson_mut_obj_add_bool(doc, r, "ok", true);
            yyjson_mut_val *tarr = yyjson_mut_arr(doc);
            if (q[0] != '\0') {
                size_t matched = 0u;
                char seen_ids[48][128];
                size_t seen_n = 0u;
                pthread_mutex_lock(&gr->mu);
                gr_scan_sessions_locked(gr, false);
                for (size_t i = 0u; i < gr->thread_count && matched < 40u; i++) {
                    const GrokThread *t = &gr->threads[i];
                    const GrokPref *pref = gr_find_pref_locked(gr, t->id);
                    if (pref && pref->archived) continue;
                    bool title_hit = (pref && pref->display_title[0] != '\0' &&
                                      strcasestr(pref->display_title, q) != NULL);
                    if (title_hit || strcasestr(t->title, q) || strcasestr(t->preview, q) ||
                        strcasestr(t->cwd, q) || strcasestr(t->id, q)) {
                        const GrokRun *lr = gr_find_run_locked(gr, t->id);
                        gr_append_thread_json(doc, tarr, t, pref, lr);
                        if (seen_n < 48u) (void)snprintf(seen_ids[seen_n++], 128u, "%s", t->id);
                        matched++;
                    }
                }
                char db_path[PATH_MAX];
                (void)snprintf(db_path, sizeof(db_path), "%s/sessions/session_search.sqlite", gr->grok_home);
                pthread_mutex_unlock(&gr->mu);

                if (matched < 40u) {
                    sqlite3 *db = NULL;
                    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, NULL) == SQLITE_OK && db) {
                        sqlite3_busy_timeout(db, 150);
                        char like_pat[300];
                        (void)snprintf(like_pat, sizeof(like_pat), "%%%s%%", q);
                        const char *sql =
                            "SELECT session_id, cwd, updated_at, title FROM session_docs "
                            "WHERE title LIKE ?1 OR content LIKE ?1 OR cwd LIKE ?1 "
                            "ORDER BY updated_at DESC LIMIT 40";
                        sqlite3_stmt *stmt = NULL;
                        if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
                            sqlite3_bind_text(stmt, 1, like_pat, -1, SQLITE_TRANSIENT);
                            while (sqlite3_step(stmt) == SQLITE_ROW && matched < 40u) {
                                const char *sid = (const char *)sqlite3_column_text(stmt, 0);
                                if (!sid || sid[0] == '\0') continue;
                                bool dup = false;
                                for (size_t si = 0u; si < seen_n; si++) {
                                    if (strcmp(seen_ids[si], sid) == 0) { dup = true; break; }
                                }
                                if (dup) continue;

                                GrokPref pref_copy;
                                bool has_pref = false;
                                pthread_mutex_lock(&gr->mu);
                                const GrokPref *pref_ptr = gr_find_pref_locked(gr, sid);
                                if (pref_ptr) { pref_copy = *pref_ptr; has_pref = true; }
                                pthread_mutex_unlock(&gr->mu);
                                if (has_pref && pref_copy.archived) continue;

                                GrokThread tmp;
                                memset(&tmp, 0, sizeof(tmp));
                                (void)snprintf(tmp.id, sizeof(tmp.id), "%s", sid);
                                const char *cwd = (const char *)sqlite3_column_text(stmt, 1);
                                int64_t uat = sqlite3_column_int64(stmt, 2);
                                const char *tt = (const char *)sqlite3_column_text(stmt, 3);
                                (void)snprintf(tmp.cwd, sizeof(tmp.cwd), "%s", cwd ? cwd : "");
                                (void)snprintf(tmp.title, sizeof(tmp.title), "%s",
                                               (tt && tt[0]) ? tt : "Grok Session");
                                (void)snprintf(tmp.preview, sizeof(tmp.preview), "%s", tmp.title);
                                tmp.recency_ms = (uat > 0 && uat < 100000000000LL) ? uat * 1000LL : uat;
                                gr_append_thread_json(doc, tarr, &tmp, has_pref ? &pref_copy : NULL, NULL);
                                if (seen_n < 48u) (void)snprintf(seen_ids[seen_n++], 128u, "%s", sid);
                                matched++;
                            }
                            sqlite3_finalize(stmt);
                        }
                    }
                    if (db) {
                        sqlite3_close(db);
                    }
                }
            }
            yyjson_mut_obj_add_val(doc, r, "threads", tarr);
            gr_emit_doc(gr, client, doc);
            yyjson_mut_doc_free(doc);
        }
        return true;
    }
    if (strcmp(op, "open") == 0 || strcmp(op, "more") == 0) {
        bool is_more = (strcmp(op, "more") == 0);
        bool ok = gr_open_session(gr, client, id, is_more);
        gr_send_ack(gr, client, op, id, nonce, ok, ok ? NULL : "Grok Session Not Found");
        return true;
    }
    if (strcmp(op, "diff") == 0) {
        gr_handle_diff(gr, client, id, gr_jstr(root, "key"), nonce);
        return true;
    }
    if (strcmp(op, "close") == 0) {
        gr_watch_remove(gr, client, id);
        return true;
    }
    if (strcmp(op, "settings") == 0 || strcmp(op, "permissionMode") == 0 ||
        strcmp(op, "effort") == 0) {
        gr_handle_settings_op(gr, client, op, id, nonce, root);
        return true;
    }
    if (strcmp(op, "rename") == 0) {
        const char *raw_title = gr_jstr(root, "text");
        if (raw_title[0] == '\0') raw_title = gr_jstr(root, "title");
        char clean_title[256];
        gr_trim_copy(raw_title, clean_title, sizeof(clean_title));
        if (id[0] == '\0' || clean_title[0] == '\0') {
            gr_send_ack(gr, client, "rename", id, nonce, false,
                        id[0] == '\0' ? "Session ID Is Required" : "Title Is Required");
            return true;
        }
        bool saved = false;
        pthread_mutex_lock(&gr->mu);
        GrokPref *p = gr_upsert_pref_locked(gr, id);
        if (p) {
            (void)snprintf(p->display_title, sizeof(p->display_title), "%s", clean_title);
            saved = gr_state_save_locked(gr);
        }
        pthread_mutex_unlock(&gr->mu);

        /* Best-effort live title update if run already active (never spawns a new daemon). */
        GrokRun *run = gr_find_run_ref(gr, id);
        if (run) {
            pthread_mutex_lock(&run->mu);
            (void)snprintf(run->title, sizeof(run->title), "%s", clean_title);
            GrokAcpDaemon *d = run->alive ? run->daemon : NULL;
            if (d) gr_daemon_ref(d);
            pthread_mutex_unlock(&run->mu);
            if (d) {
                yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
                if (rdoc) {
                    yyjson_mut_val *rp = yyjson_mut_obj(rdoc);
                    yyjson_mut_obj_add_strcpy(rdoc, rp, "sessionId", id);
                    yyjson_mut_obj_add_strcpy(rdoc, rp, "title", clean_title);
                    (void)gr_acp_call_doc(d, "_x.ai/session/rename", rdoc, rp, 5000u,
                                          NULL, NULL, NULL, 0u);
                    yyjson_mut_doc_free(rdoc);
                }
                gr_daemon_unref(d);
            }
            gr_run_publish(run, true);
            gr_run_unref(run);
        }
        if (saved) gr_broadcast_threads(gr);
        gr_send_ack_extra(gr, client, "rename", id, nonce, saved,
                          saved ? NULL : "Could Not Save Title", "title", clean_title, false, false);
        return true;
    }
    if (strcmp(op, "archive") == 0 || strcmp(op, "unarchive") == 0) {
        if (id[0] == '\0') {
            gr_send_ack(gr, client, op, id, nonce, false, "Session ID Is Required");
            return true;
        }
        bool want_archived = (strcmp(op, "archive") == 0);
        if (want_archived) {
            GrokRun *run = gr_find_run_ref(gr, id);
            if (run) {
                pthread_mutex_lock(&run->mu);
                bool busy = run->running;
                pthread_mutex_unlock(&run->mu);
                if (busy) {
                    gr_run_unref(run);
                    gr_send_ack(gr, client, op, id, nonce, false, "Stop This Session Before Archiving");
                    return true;
                }
                pthread_mutex_lock(&gr->mu);
                for (size_t i = 0u; i < gr->run_count; i++) {
                    if (gr->runs[i] == run) {
                        gr->runs[i] = gr->runs[--gr->run_count];
                        gr_run_unref(run);
                        break;
                    }
                }
                pthread_mutex_unlock(&gr->mu);
                gr_run_detach_and_close(run, 2000u);
                gr_run_unref(run);
            }
        }
        bool saved = false;
        pthread_mutex_lock(&gr->mu);
        GrokPref *p = gr_upsert_pref_locked(gr, id);
        if (p) {
            p->archived = want_archived;
            saved = gr_state_save_locked(gr);
        }
        pthread_mutex_unlock(&gr->mu);
        if (saved) gr_broadcast_threads(gr);
        gr_send_ack(gr, client, op, id, nonce, saved, saved ? NULL : "Could Not Save State");
        return true;
    }
    if (strcmp(op, "pin") == 0 || strcmp(op, "unpin") == 0) {
        if (id[0] == '\0') {
            gr_send_ack(gr, client, op, id, nonce, false, "Session ID Is Required");
            return true;
        }
        bool want_pin = (strcmp(op, "pin") == 0);
        bool saved = false;
        pthread_mutex_lock(&gr->mu);
        GrokPref *p = gr_upsert_pref_locked(gr, id);
        if (p) {
            p->pinned = want_pin;
            saved = gr_state_save_locked(gr);
        }
        pthread_mutex_unlock(&gr->mu);
        if (saved) gr_broadcast_threads(gr);
        gr_send_ack(gr, client, op, id, nonce, saved, saved ? NULL : "Could Not Save State");
        return true;
    }
    if (strcmp(op, "agents") == 0) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *r = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, r);
            yyjson_mut_obj_add_str(doc, r, "t", "ack");
            yyjson_mut_obj_add_str(doc, r, "provider", "grok");
            yyjson_mut_obj_add_str(doc, r, "op", "agents");
            yyjson_mut_obj_add_strcpy(doc, r, "id", id);
            if (nonce[0] != '\0') yyjson_mut_obj_add_strcpy(doc, r, "nonce", nonce);
            yyjson_mut_obj_add_bool(doc, r, "ok", true);
            yyjson_mut_obj_add_val(doc, r, "agents", yyjson_mut_arr(doc));
            gr_emit_doc(gr, client, doc);
            yyjson_mut_doc_free(doc);
        }
        return true;
    }
    if (strcmp(op, "send") == 0 || strcmp(op, "new") == 0 ||
        strcmp(op, "wake") == 0 || strcmp(op, "takeover") == 0 ||
        strcmp(op, "compact") == 0 || strcmp(op, "fork") == 0) {
        if (!grok_has_auth(gr)) {
            gr_send_ack(gr, client, op, id, nonce, false, GR_ERR_SIGN_IN);
            return true;
        }
        if (!gr_dispatch_async_op(gr, client, op, id, nonce, root)) {
            gr_send_ack(gr, client, op, id, nonce, false, "Could Not Start Grok Worker");
        }
        return true;
    }
    if (strcmp(op, "stop") == 0) {
        GrokRun *run = gr_find_run_ref(gr, id);
        if (!run) {
            gr_send_ack(gr, client, "stop", id, nonce, false, "Grok Is Not Running");
            return true;
        }
        GrokAcpDaemon *d = NULL;
        pthread_mutex_lock(&run->mu);
        bool alive = run->alive;
        if (alive) {
            run->cancelled = true;
            for (size_t ri = 0u; ri < run->request_count; ri++) {
                gr_pending_req_free(&run->requests[ri]);
            }
            free(run->requests);
            run->requests = NULL;
            run->request_count = 0u;
            run->last_activity_ms = monotonic_ms();
            d = run->daemon;
            if (d) gr_daemon_ref(d);
        }
        pthread_mutex_unlock(&run->mu);

        bool ok = false;
        if (d) {
            gr_acp_cancel_all_pending(d, id);
            yyjson_mut_doc *cdoc = yyjson_mut_doc_new(NULL);
            if (cdoc) {
                yyjson_mut_val *cp = yyjson_mut_obj(cdoc);
                yyjson_mut_obj_add_strcpy(cdoc, cp, "sessionId", id);
                ok = gr_acp_notify(d, "session/cancel", cdoc, cp);
                yyjson_mut_doc_free(cdoc);
            }
            pthread_mutex_lock(&d->mu);
            d->last_rpc_ms = monotonic_ms();
            pthread_mutex_unlock(&d->mu);
            gr_daemon_unref(d);
        }
        gr_run_publish(run, true);
        gr_run_unref(run);
        gr_send_ack(gr, client, "stop", id, nonce, ok, ok ? NULL : "Grok Is Not Running");
        return true;
    }
    if (strcmp(op, "approve") == 0) {
        const char *req_id = gr_jstr(root, "reqId");
        if (req_id[0] == '\0') req_id = gr_jstr(root, "requestId");
        const char *opt_id = gr_jstr(root, "optionId");
        const char *dec = gr_jstr(root, "decision");
        const char *fb = gr_jstr(root, "feedback");
        if (fb[0] == '\0') fb = gr_jstr(root, "text");
        char err_buf[256] = {0};
        bool ok = gr_handle_approve_sync(gr, id, req_id, opt_id, dec, fb, err_buf, sizeof(err_buf));
        gr_send_ack(gr, client, "approve", id, nonce, ok, ok ? NULL : err_buf);
        return true;
    }
    if (strcmp(op, "answer") == 0) {
        char err_buf[256] = {0};
        bool ok = gr_handle_answer_sync(gr, id, root, err_buf, sizeof(err_buf));
        gr_send_ack(gr, client, "answer", id, nonce, ok, ok ? NULL : err_buf);
        return true;
    }
    return false;
}

void grok_client_closed(GrokManager *gr, Client *client) {
    if (!gr || !client) return;
    uint64_t now_ms = monotonic_ms();

    /* Lock hierarchy: client_mu -> mu -> run->mu */
    pthread_mutex_lock(&gr->client_mu);
    for (size_t i = 0u; i < gr->client_count; i++) {
        if (gr->clients[i] == client) {
            gr->clients[i] = gr->clients[--gr->client_count];
            break;
        }
    }
    pthread_mutex_lock(&gr->mu);
    size_t wi = 0u;
    for (size_t i = 0u; i < gr->watch_count; i++) {
        if (gr->watches[i].client == client) continue;
        if (wi != i) gr->watches[wi] = gr->watches[i];
        wi++;
    }
    gr->watch_count = wi;
    for (size_t i = 0u; i < gr->run_count; i++) {
        if (!gr_has_watchers_locked(gr, gr->runs[i]->id)) {
            pthread_mutex_lock(&gr->runs[i]->mu);
            if (gr->runs[i]->unwatched_since_ms == 0u) {
                gr->runs[i]->unwatched_since_ms = now_ms;
            }
            pthread_mutex_unlock(&gr->runs[i]->mu);
        }
    }
    pthread_mutex_unlock(&gr->mu);
    pthread_mutex_unlock(&gr->client_mu);
}
