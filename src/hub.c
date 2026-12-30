/*
 * fastcontrol: Central Hub Router, Client Queue, and Recovery Manager
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "types.h"
#include "screen/fc_gui.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#else
#include <signal.h>
#endif
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#ifndef _WIN32
extern char **environ;
#endif

#define MAX_ADDRS 32u
#define MAX_RECOVERY_PEERS 16u
#define MAX_RECOVERY_URLS 12u
#define MAX_RECOVERY_HOSTS 4u
#define MAX_UPLOAD_FILES 12u
#define DEFAULT_ACTIVITY_GRACE_MS 15000u

typedef struct QueueMsg {
    char *data;
    size_t len;
} QueueMsg;

typedef struct ThreadSub {
    char provider[24];
    char thread_id[128];
} ThreadSub;

struct Client {
    Hub *hub;
    void *ws_ctx;
    WsSendFn send_fn;
    WsCloseFn close_fn;
    bool events_only;

    /* Guarded by hub->mu */
    bool events;
    ThreadSub *subs;
    size_t subs_len;
    size_t subs_cap;
    struct Client *next;

    /* Leaf lock for bounded outgoing queue and refcount teardown */
    pthread_mutex_t q_mu;
    pthread_cond_t q_cv;
    pthread_cond_t ref_cv;
    int refcount;
    bool closed;
    bool close_notified;
    bool detached;
    QueueMsg queue[MAX_CLIENT_QUEUE];
    size_t q_head;
    size_t q_tail;
    size_t q_count;
    pthread_t writer_thread;
    bool writer_started;
};

typedef struct RecoveryPeer {
    char id[65];
    char name[121];
    char user[65];
    char host_key_alias[254];
    char urls[MAX_RECOVERY_URLS][256];
    size_t url_count;
    char hosts[MAX_RECOVERY_HOSTS][254];
    size_t host_count;
    bool active;
    bool has_finished;
    uint64_t finished_ms;
} RecoveryPeer;

struct Hub {
    RelayConfig cfg;
    UsageManager *usage;
    SpeechManager *speech;
    CodexEngine *codex;
    ClaudeManager *claude;
    AntigravityManager *antigravity;
    GrokManager *grok;
    ScreenHost *screen_host;
    FcGuiEngine *gui;

    pthread_mutex_t mu;
    pthread_mutex_t gui_mu;
    pthread_mutex_t settings_mu;
    HostSettings host_settings;
    atomic_uint_fast64_t cp_rev;
    Client *clients;
    atomic_size_t client_count;
    char addrs[MAX_ADDRS][256];
    size_t addr_count;
    char tls_pin[65];
    char pair_code[7];
    uint64_t pair_code_expires_ms;
    int pair_code_attempts;
    int last_running_count;
    bool started;
    atomic_bool stopping;

    /* Recovery peers loaded from ~/.fastcontrol/recovery-peers.json */
    pthread_mutex_t rec_mu;
    RecoveryPeer peers[MAX_RECOVERY_PEERS];
    size_t peer_count;

    /* Tracks detached background worker threads for clean shutdown */
    pthread_mutex_t jobs_mu;
    pthread_cond_t jobs_cv;
    int active_jobs;

    /* Activity gate (pure leaf lock: never hold while acquiring hub->mu or calling providers) */
    pthread_mutex_t activity_mu;
    pthread_cond_t activity_cv;
    size_t fg_clients;
    int active_turns;
    uint64_t last_active_ms;
    uint64_t grace_ms;
};

/* --- Refcount helpers --- */

static void client_ref(Client *client) {
    pthread_mutex_lock(&client->q_mu);
    client->refcount++;
    pthread_mutex_unlock(&client->q_mu);
}

static void client_unref(Client *client) {
    pthread_mutex_lock(&client->q_mu);
    client->refcount--;
    if (client->refcount <= 1) {
        pthread_cond_broadcast(&client->ref_cv);
    }
    pthread_mutex_unlock(&client->q_mu);
}

static void hub_job_enter(Hub *hub) {
    pthread_mutex_lock(&hub->jobs_mu);
    hub->active_jobs++;
    pthread_mutex_unlock(&hub->jobs_mu);
}

static void hub_job_leave(Hub *hub) {
    pthread_mutex_lock(&hub->jobs_mu);
    hub->active_jobs--;
    if (hub->active_jobs == 0) {
        pthread_cond_broadcast(&hub->jobs_cv);
    }
    pthread_mutex_unlock(&hub->jobs_mu);
}

/* --- JSON response helpers (100% yyjson) --- */

static void send_ack(
    Client *client,
    const char *op,
    const char *id,
    const char *nonce,
    const char *provider,
    bool ok,
    const char *msg
) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "ack");
    yyjson_mut_obj_add_str(doc, root, "op", op ? op : "");
    if (id) {
        yyjson_mut_obj_add_str(doc, root, "id", id);
    }
    yyjson_mut_obj_add_str(doc, root, "nonce", nonce ? nonce : "");
    if (provider && provider[0] != '\0') {
        yyjson_mut_obj_add_str(doc, root, "provider", provider);
    }
    yyjson_mut_obj_add_bool(doc, root, "ok", ok);
    if (!ok && msg && msg[0] != '\0') {
        yyjson_mut_obj_add_str(doc, root, "msg", msg);
    }
    size_t len = 0u;
    char *json = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (json) {
        (void)client_push(client, json, len);
        free(json);
    }
}

static void send_pong(Client *client) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "t", "pong");
    size_t len = 0u;
    char *json = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (json) {
        (void)client_push(client, json, len);
        free(json);
    }
}

/* --- Recovery configuration parser (matching recovery.go) --- */

static bool valid_recovery_id(const char *s) {
    if (!s || s[0] == '\0') {
        return false;
    }
    size_t n = strlen(s);
    if (n > 64u) {
        return false;
    }
    unsigned char first = (unsigned char)s[0];
    if (!isalnum(first)) {
        return false;
    }
    for (size_t i = 1u; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '_' && c != '.' && c != '-') {
            return false;
        }
    }
    return true;
}

static bool valid_recovery_host(const char *s) {
    if (!s || s[0] == '\0') {
        return false;
    }
    size_t n = strlen(s);
    if (n > 253u) {
        return false;
    }
    unsigned char first = (unsigned char)s[0];
    if (!isalnum(first)) {
        return false;
    }
    for (size_t i = 1u; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '.' && c != ':' && c != '-') {
            return false;
        }
    }
    return true;
}

static bool valid_recovery_url(const char *u) {
    if (!u) {
        return false;
    }
    const char *rest = NULL;
    if (strncmp(u, "http://", 7u) == 0) {
        rest = u + 7;
    } else if (strncmp(u, "https://", 8u) == 0) {
        rest = u + 8;
    } else {
        return false;
    }
    if (rest[0] == '\0') {
        return false;
    }
    if (strchr(rest, '@') != NULL || strchr(rest, '?') != NULL || strchr(rest, '#') != NULL) {
        return false;
    }
    const char *slash = strchr(rest, '/');
    if (slash) {
        if (slash == rest || slash[1] != '\0') {
            return false;
        }
    }
    return strlen(u) < 256u;
}

static void load_recovery_peers(Hub *hub) {
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/.fastcontrol/recovery-peers.json", hub->cfg.home_dir);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        return;
    }
    if (!S_ISREG(st.st_mode) || st.st_size > (off_t)(64u * 1024u) || (st.st_mode & 0022) != 0) {
        fprintf(stderr, "fastcontrol: recovery configuration must be a regular private file under 64 KiB\n");
        return;
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    if (!read_file_bounded(path, 64u * 1024u, &raw, &raw_len)) {
        return;
    }
    yyjson_doc *doc = yyjson_read((const char *)raw, raw_len, 0);
    free(raw);
    if (!doc) {
        fprintf(stderr, "fastcontrol: invalid peer configuration\n");
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_arr(root) || yyjson_arr_size(root) > MAX_RECOVERY_PEERS) {
        yyjson_doc_free(doc);
        return;
    }

    RecoveryPeer parsed[MAX_RECOVERY_PEERS];
    memset(parsed, 0, sizeof(parsed));
    size_t count = 0u;
    bool valid = true;

    size_t idx = 0u;
    size_t max = 0u;
    yyjson_val *item = NULL;
    yyjson_arr_foreach(root, idx, max, item) {
        if (!yyjson_is_obj(item)) {
            valid = false;
            break;
        }
        /* Reject unknown fields matching DisallowUnknownFields */
        size_t oi = 0u;
        size_t omax = 0u;
        yyjson_val *ok = NULL;
        yyjson_val *ov = NULL;
        yyjson_obj_foreach(item, oi, omax, ok, ov) {
            const char *ks = yyjson_get_str(ok);
            if (!ks || (strcmp(ks, "id") != 0 && strcmp(ks, "name") != 0 &&
                        strcmp(ks, "urls") != 0 && strcmp(ks, "user") != 0 &&
                        strcmp(ks, "hosts") != 0 && strcmp(ks, "hostKeyAlias") != 0)) {
                valid = false;
                break;
            }
        }
        if (!valid) {
            break;
        }

        const char *id = yyjson_get_str(yyjson_obj_get(item, "id"));
        const char *name = yyjson_get_str(yyjson_obj_get(item, "name"));
        const char *user = yyjson_get_str(yyjson_obj_get(item, "user"));
        const char *alias = yyjson_get_str(yyjson_obj_get(item, "hostKeyAlias"));
        yyjson_val *urls = yyjson_obj_get(item, "urls");
        yyjson_val *hosts = yyjson_obj_get(item, "hosts");

        if (!valid_recovery_id(id) || !name || !valid_recovery_id(user) ||
            !valid_recovery_host(alias) || !yyjson_is_arr(urls) || !yyjson_is_arr(hosts)) {
            valid = false;
            break;
        }
        size_t name_len = strlen(name);
        bool has_nonspace = false;
        for (size_t c = 0u; c < name_len; c++) {
            if (!isspace((unsigned char)name[c])) {
                has_nonspace = true;
                break;
            }
        }
        if (!has_nonspace || name_len > 120u) {
            valid = false;
            break;
        }
        size_t url_n = yyjson_arr_size(urls);
        size_t host_n = yyjson_arr_size(hosts);
        if (url_n == 0u || url_n > MAX_RECOVERY_URLS || host_n == 0u || host_n > MAX_RECOVERY_HOSTS) {
            valid = false;
            break;
        }
        /* Duplicate check on id and user@hostKeyAlias */
        for (size_t prev = 0u; prev < count; prev++) {
            if (strcmp(parsed[prev].id, id) == 0 ||
                (strcmp(parsed[prev].user, user) == 0 && strcmp(parsed[prev].host_key_alias, alias) == 0)) {
                valid = false;
                break;
            }
        }
        if (!valid) {
            break;
        }

        RecoveryPeer *p = &parsed[count];
        (void)snprintf(p->id, sizeof(p->id), "%s", id);
        (void)snprintf(p->name, sizeof(p->name), "%s", name);
        (void)snprintf(p->user, sizeof(p->user), "%s", user);
        (void)snprintf(p->host_key_alias, sizeof(p->host_key_alias), "%s", alias);

        size_t ui = 0u;
        size_t umax = 0u;
        yyjson_val *uv = NULL;
        yyjson_arr_foreach(urls, ui, umax, uv) {
            const char *us = yyjson_get_str(uv);
            if (!valid_recovery_url(us)) {
                valid = false;
                break;
            }
            (void)snprintf(p->urls[p->url_count++], sizeof(p->urls[0]), "%s", us);
        }
        size_t hi = 0u;
        size_t hmax = 0u;
        yyjson_val *hv = NULL;
        yyjson_arr_foreach(hosts, hi, hmax, hv) {
            const char *hs = yyjson_get_str(hv);
            if (!valid_recovery_host(hs)) {
                valid = false;
                break;
            }
            (void)snprintf(p->hosts[p->host_count++], sizeof(p->hosts[0]), "%s", hs);
        }
        if (!valid) {
            break;
        }
        count++;
    }

    yyjson_doc_free(doc);
    if (valid) {
        memcpy(hub->peers, parsed, count * sizeof(RecoveryPeer));
        hub->peer_count = count;
    }
}

/* --- SSH recovery via posix_spawn (zero system()/popen()) --- */

static int run_ssh_cmd(
    Hub *hub,
    const RecoveryPeer *peer,
    const char *host,
    const char *remote_cmd,
    uint64_t deadline_ms,
    const atomic_bool *cancel_flag
) {
    if (hub_stopping(hub) || (cancel_flag && atomic_load(cancel_flag))) {
        return -3;
    }
    if (monotonic_ms() >= deadline_ms) {
        return -2;
    }
    char alias_opt[300];
    char target[330];
    (void)snprintf(alias_opt, sizeof(alias_opt), "HostKeyAlias=%s", peer->host_key_alias);
    (void)snprintf(target, sizeof(target), "%s@%s", peer->user, host);

    char *argv[] = {
        (char *)"ssh",
        (char *)"-F", (char *)"none",
        (char *)"-T",
        (char *)"-o", (char *)"BatchMode=yes",
        (char *)"-o", (char *)"StrictHostKeyChecking=yes",
        (char *)"-o", (char *)"ConnectTimeout=4",
        (char *)"-o", (char *)"ConnectionAttempts=1",
        (char *)"-o", (char *)"ServerAliveInterval=5",
        (char *)"-o", (char *)"ServerAliveCountMax=1",
        (char *)"-o", alias_opt,
        target,
        (char *)remote_cmd,
        NULL
    };

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        return -1;
    }
    (void)posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    (void)posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return -1;
    }
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif

    pid_t pid = 0;
#ifdef _WIN32
    const char *ssh_bin = "C:\\Windows\\System32\\OpenSSH\\ssh.exe";
    if (access(ssh_bin, F_OK) != 0) {
        ssh_bin = "ssh.exe";
    }
    int rc = posix_spawn(&pid, ssh_bin, &actions, &attr, argv, environ);
#else
    int rc = posix_spawn(&pid, "/usr/bin/ssh", &actions, &attr, argv, environ);
#endif
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) {
        return -1;
    }

    int status = 0;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            if (WIFEXITED(status)) {
                return WEXITSTATUS(status);
            }
            return -1;
        }
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        bool stopped = hub_stopping(hub) || (cancel_flag && atomic_load(cancel_flag));
        bool timed_out = (!stopped && monotonic_ms() >= deadline_ms);
        if (stopped || timed_out) {
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            return stopped ? -3 : -2;
        }
        struct timespec ts = { 0, 25000000L };
        (void)nanosleep(&ts, NULL);
    }
}

typedef struct ProbeGroup {
    Hub *hub;
    const RecoveryPeer *peer;
    uint64_t deadline_ms;
    atomic_bool cancel;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool found;
    char winner_host[254];
    size_t done_count;
    size_t total_count;
} ProbeGroup;

typedef struct ProbeArg {
    ProbeGroup *group;
    size_t host_idx;
} ProbeArg;

static void *recover_probe_worker(void *arg) {
    ProbeArg *pa = (ProbeArg *)arg;
    ProbeGroup *grp = pa->group;
    const char *host = grp->peer->hosts[pa->host_idx];
    int rc = run_ssh_cmd(grp->hub, grp->peer, host, "true", grp->deadline_ms, &grp->cancel);

    pthread_mutex_lock(&grp->mu);
    if (rc == 0 && !grp->found) {
        grp->found = true;
        (void)snprintf(grp->winner_host, sizeof(grp->winner_host), "%s", host);
        atomic_store(&grp->cancel, true);
    }
    grp->done_count++;
    pthread_cond_broadcast(&grp->cv);
    pthread_mutex_unlock(&grp->mu);
    return NULL;
}

typedef struct RecoverTask {
    Hub *hub;
    Client *client;
    char peer_id[65];
    char nonce[128];
} RecoverTask;

static void *recover_thread_main(void *arg) {
    RecoverTask *task = (RecoverTask *)arg;
    Hub *hub = task->hub;
    Client *client = task->client;

    RecoveryPeer peer_copy;
    memset(&peer_copy, 0, sizeof(peer_copy));
    bool found = false;
    bool busy = false;
    size_t peer_idx = 0u;

    pthread_mutex_lock(&hub->rec_mu);
    uint64_t now = monotonic_ms();
    for (size_t i = 0u; i < hub->peer_count; i++) {
        if (strcmp(hub->peers[i].id, task->peer_id) == 0) {
            found = true;
            peer_idx = i;
            if (hub->peers[i].active ||
                (hub->peers[i].has_finished && now - hub->peers[i].finished_ms < 10000u)) {
                busy = true;
            } else {
                hub->peers[i].active = true;
                peer_copy = hub->peers[i];
            }
            break;
        }
    }
    pthread_mutex_unlock(&hub->rec_mu);

    if (!found) {
        send_ack(client, "recover", NULL, task->nonce, NULL, false,
                    "This computer is not configured for remote recovery");
    } else if (busy) {
        send_ack(client, "recover", NULL, task->nonce, NULL, false,
                    "Recovery already requested. Wait for the computer to reconnect");
    } else {
        uint64_t total_deadline = monotonic_ms() + 50000u;

        ProbeGroup grp;
        memset(&grp, 0, sizeof(grp));
        grp.hub = hub;
        grp.peer = &peer_copy;
        grp.deadline_ms = total_deadline;
        atomic_init(&grp.cancel, false);
        pthread_mutex_init(&grp.mu, NULL);
        pthread_cond_init(&grp.cv, NULL);
        grp.total_count = peer_copy.host_count;

        pthread_t probe_tids[MAX_RECOVERY_HOSTS];
        bool probe_started[MAX_RECOVERY_HOSTS];
        ProbeArg probe_args[MAX_RECOVERY_HOSTS];
        memset(probe_started, 0, sizeof(probe_started));

        size_t launched = 0u;
        for (size_t h = 0u; h < peer_copy.host_count; h++) {
            probe_args[h].group = &grp;
            probe_args[h].host_idx = h;
            if (pthread_create(&probe_tids[h], NULL, recover_probe_worker, &probe_args[h]) == 0) {
                probe_started[h] = true;
                launched++;
            }
        }

        pthread_mutex_lock(&grp.mu);
        grp.total_count = launched;
        while (!grp.found && grp.done_count < grp.total_count) {
            if (hub_stopping(hub) || monotonic_ms() >= total_deadline) {
                atomic_store(&grp.cancel, true);
                break;
            }
            pthread_mutex_unlock(&grp.mu);
            struct timespec ts = { 0, 25000000L };
            (void)nanosleep(&ts, NULL);
            pthread_mutex_lock(&grp.mu);
        }
        atomic_store(&grp.cancel, true);
        pthread_mutex_unlock(&grp.mu);

        for (size_t h = 0u; h < peer_copy.host_count; h++) {
            if (probe_started[h]) {
                (void)pthread_join(probe_tids[h], NULL);
            }
        }

        char chosen_host[254];
        chosen_host[0] = '\0';
        if (grp.found) {
            (void)snprintf(chosen_host, sizeof(chosen_host), "%s", grp.winner_host);
        }
        pthread_cond_destroy(&grp.cv);
        pthread_mutex_destroy(&grp.mu);

        if (hub_stopping(hub)) {
            /* Relay is shutting down; abort quietly */
        } else if (chosen_host[0] == '\0') {
            if (monotonic_ms() >= total_deadline) {
                send_ack(client, "recover", NULL, task->nonce, NULL, false,
                            "Recovery timed out. The Mac may need a network connection or local attention");
            } else {
                send_ack(client, "recover", NULL, task->nonce, NULL, false,
                            "SSH could not reach the computer. It must be awake, connected and allow SSH access from this helper");
            }
        } else {
            int rc = run_ssh_cmd(hub, &peer_copy, chosen_host,
                                    "bash \"$HOME/.fastcontrol/repair.command\" --remote",
                                    total_deadline, NULL);
            if (rc == 0) {
                send_ack(client, "recover", NULL, task->nonce, NULL, true, NULL);
            } else if (rc == -3) {
                /* Shutting down */
            } else if (rc == -2) {
                send_ack(client, "recover", NULL, task->nonce, NULL, false,
                            "Recovery timed out. The Mac may need a network connection or local attention");
            } else if (rc == 75) {
                send_ack(client, "recover", NULL, task->nonce, NULL, false,
                            "A voice upload is in progress. Try recovery after it finishes");
            } else {
                char msg[256];
                (void)snprintf(msg, sizeof(msg),
                               "The recovery script did not complete. Check SSH access and fastcontrol installation on %s",
                               peer_copy.name);
                send_ack(client, "recover", NULL, task->nonce, NULL, false, msg);
            }
        }

        pthread_mutex_lock(&hub->rec_mu);
        if (peer_idx < hub->peer_count) {
            hub->peers[peer_idx].active = false;
            hub->peers[peer_idx].has_finished = true;
            hub->peers[peer_idx].finished_ms = monotonic_ms();
        }
        pthread_mutex_unlock(&hub->rec_mu);
    }

    client_unref(client);
    free(task);
    hub_job_leave(hub);
    return NULL;
}

/* --- Upload path normalization (matching uploads.go + ops.go checkUploads) --- */

#ifdef _WIN32
static bool hub_path_is_sep(char c) {
    return c == '/' || c == '\\';
}
#endif

static bool hub_path_is_abs(const char *p) {
    if (!p || p[0] == '\0') {
        return false;
    }
    if (p[0] == '/') {
        return true;
    }
#ifdef _WIN32
    if (isalpha((unsigned char)p[0]) && p[1] == ':' && hub_path_is_sep(p[2])) {
        return true;
    }
#endif
    return false;
}

static bool hub_dir_eq(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    if (alen != blen) {
        return false;
    }
#ifdef _WIN32
    for (size_t i = 0u; i < alen; i++) {
        char ca = (a[i] == '\\') ? '/' : (char)tolower((unsigned char)a[i]);
        char cb = (b[i] == '\\') ? '/' : (char)tolower((unsigned char)b[i]);
        if (ca != cb) {
            return false;
        }
    }
    return true;
#else
    return memcmp(a, b, alen) == 0;
#endif
}

static bool check_upload_path(const char *home_dir, const char *path, char *err_buf, size_t err_cap) {
    if (!hub_path_is_abs(path)) {
        (void)snprintf(err_buf, err_cap, "File Is Not An Upload");
        return false;
    }
    size_t plen = strlen(path);
    if (strstr(path, "/../") != NULL || (plen >= 3u && strcmp(path + plen - 3u, "/..") == 0)
#ifdef _WIN32
        || strstr(path, "\\..\\") != NULL || strstr(path, "\\../") != NULL || strstr(path, "/..\\") != NULL ||
        (plen >= 3u && strcmp(path + plen - 3u, "\\..") == 0)
#endif
    ) {
        (void)snprintf(err_buf, err_cap, "File Is Not An Upload");
        return false;
    }
    char upload_dir[PATH_MAX];
    int dn = snprintf(upload_dir, sizeof(upload_dir), "%s/.fastcontrol/uploads", home_dir);
    if (dn < 0 || (size_t)dn >= sizeof(upload_dir)) {
        (void)snprintf(err_buf, err_cap, "File Is Not An Upload");
        return false;
    }
    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) {
        slash = bslash;
    }
#endif
    if (!slash || slash == path) {
        (void)snprintf(err_buf, err_cap, "File Is Not An Upload");
        return false;
    }
    size_t dir_len = (size_t)(slash - path);
    const char *base = slash + 1;
    if (!hub_dir_eq(path, dir_len, upload_dir)) {
        (void)snprintf(err_buf, err_cap, "File Is Not An Upload");
        return false;
    }
    if (base[0] == '\0' || base[0] == '.') {
        (void)snprintf(err_buf, err_cap, "Uploaded File Is Unavailable: %s", base);
        return false;
    }
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > (off_t)MAX_UPLOAD_BYTES) {
        (void)snprintf(err_buf, err_cap, "Uploaded File Is Unavailable: %s", base);
        return false;
    }
    return true;
}

static bool normalize_uploaded_files(
    const Hub *hub,
    yyjson_val *root,
    const char *provider,
    yyjson_doc **out_doc,
    char *err_buf,
    size_t err_cap
) {
    *out_doc = NULL;
    yyjson_val *files_val = yyjson_obj_get(root, "files");
    if (!files_val) {
        return true;
    }
    bool files_is_null = yyjson_is_null(files_val);
    if (!files_is_null && (!yyjson_is_arr(files_val) || yyjson_arr_size(files_val) > MAX_UPLOAD_FILES)) {
        (void)snprintf(err_buf, err_cap, "Choose Up To 12 Files");
        return false;
    }

    yyjson_val *text_val = yyjson_obj_get(root, "text");
    const char *orig_text = "";
    if (text_val && !yyjson_is_null(text_val)) {
        if (!yyjson_is_str(text_val)) {
            (void)snprintf(err_buf, err_cap, "Invalid Message Text");
            return false;
        }
        orig_text = yyjson_get_str(text_val);
    }

    StrBuf combined;
    strbuf_init(&combined);
    if (!strbuf_append_str(&combined, orig_text)) {
        strbuf_free(&combined);
        (void)snprintf(err_buf, err_cap, "Out Of Memory");
        return false;
    }

    size_t fcount = files_is_null ? 0u : yyjson_arr_size(files_val);
    if (fcount > 0u) {
        if (!strbuf_append_str(&combined, "\n\nAttached files on this computer (read these files as needed):")) {
            strbuf_free(&combined);
            (void)snprintf(err_buf, err_cap, "Out Of Memory");
            return false;
        }
        size_t idx = 0u;
        size_t max = 0u;
        yyjson_val *fv = NULL;
        yyjson_arr_foreach(files_val, idx, max, fv) {
            if (!yyjson_is_str(fv)) {
                strbuf_free(&combined);
                (void)snprintf(err_buf, err_cap, "Choose Up To 12 Files");
                return false;
            }
            const char *fpath = yyjson_get_str(fv);
            if (!check_upload_path(hub->cfg.home_dir, fpath, err_buf, err_cap)) {
                strbuf_free(&combined);
                return false;
            }
            const char *slash = strrchr(fpath, '/');
            const char *name = slash ? slash + 1 : fpath;
            if (strlen(name) > 37u && name[36] == '-') {
                name += 37;
            }
            if (!strbuf_append_str(&combined, "\n[")) {
                strbuf_free(&combined);
                return false;
            }
            for (const char *p = name; *p != '\0'; p++) {
                if (*p == ']') {
                    (void)strbuf_append_str(&combined, "\\]");
                } else {
                    (void)strbuf_append(&combined, p, 1u);
                }
            }
            (void)strbuf_append_str(&combined, "](<");
            for (const char *p = fpath; *p != '\0'; p++) {
                if (*p == '>') {
                    (void)strbuf_append_str(&combined, "%3E");
                } else {
                    (void)strbuf_append(&combined, p, 1u);
                }
            }
            (void)strbuf_append_str(&combined, ">)");
        }
    }

    /* Trim leading and trailing whitespace matching Go strings.TrimSpace */
    const char *start = combined.data ? combined.data : "";
    while (*start != '\0' && isspace((unsigned char)*start)) {
        start++;
    }
    size_t trimmed_len = strlen(start);
    while (trimmed_len > 0u && isspace((unsigned char)start[trimmed_len - 1u])) {
        trimmed_len--;
    }

    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    if (!mdoc) {
        strbuf_free(&combined);
        return false;
    }
    yyjson_mut_val *mroot = yyjson_mut_obj(mdoc);
    yyjson_mut_doc_set_root(mdoc, mroot);

    bool keep_files = (provider && strcmp(provider, "antigravity") == 0 && !files_is_null && fcount > 0u);
    size_t oi = 0u;
    size_t omax = 0u;
    yyjson_val *k = NULL;
    yyjson_val *v = NULL;
    yyjson_obj_foreach(root, oi, omax, k, v) {
        const char *ks = yyjson_get_str(k);
        if (!ks || strcmp(ks, "text") == 0) {
            continue;
        }
        if (strcmp(ks, "files") == 0 && !keep_files) {
            continue;
        }
        yyjson_mut_val *mk = yyjson_mut_strcpy(mdoc, ks);
        yyjson_mut_val *mv = yyjson_val_mut_copy(mdoc, v);
        if (mk && mv) {
            (void)yyjson_mut_obj_add(mroot, mk, mv);
        }
    }
    if (text_val || fcount > 0u) {
        yyjson_mut_obj_add_strncpy(mdoc, mroot, "text", start, trimmed_len);
    }
    strbuf_free(&combined);

    size_t jlen = 0u;
    char *jstr = yyjson_mut_to_str(mdoc, &jlen);
    yyjson_mut_doc_free(mdoc);
    if (!jstr) {
        return false;
    }
    *out_doc = yyjson_read(jstr, jlen, 0);
    free(jstr);
    return *out_doc != NULL;
}

/* --- Per-client writer thread & bounded backpressure --- */

static void *client_writer_main(void *arg) {
    Client *client = (Client *)arg;
    for (;;) {
        pthread_mutex_lock(&client->q_mu);
        while (client->q_count == 0u && !client->closed && !client->detached) {
            pthread_cond_wait(&client->q_cv, &client->q_mu);
        }
        if (client->detached || (client->closed && client->q_count == 0u)) {
            pthread_mutex_unlock(&client->q_mu);
            break;
        }
        QueueMsg msg = client->queue[client->q_head];
        client->queue[client->q_head].data = NULL;
        client->queue[client->q_head].len = 0u;
        client->q_head = (client->q_head + 1u) % MAX_CLIENT_QUEUE;
        client->q_count--;
        WsSendFn send_fn = client->send_fn;
        void *ws_ctx = client->ws_ctx;
        pthread_mutex_unlock(&client->q_mu);

        if (send_fn && msg.data) {
            send_fn(ws_ctx, msg.data, msg.len);
        }
        free(msg.data);
    }
    return NULL;
}

bool client_push(Client *client, const char *json_utf8, size_t len) {
    if (!client || !json_utf8 || len == 0u) {
        return false;
    }
    char *copy = (char *)malloc(len + 1u);
    if (!copy) {
        return false;
    }
    memcpy(copy, json_utf8, len);
    copy[len] = '\0';

    bool should_close = false;
    WsCloseFn close_fn = NULL;
    void *ws_ctx = NULL;

    pthread_mutex_lock(&client->q_mu);
    if (client->closed || client->detached) {
        pthread_mutex_unlock(&client->q_mu);
        free(copy);
        return false;
    }
    if (client->q_count >= MAX_CLIENT_QUEUE) {
        /* Slow consumer backpressure: disconnect cleanly */
        client->closed = true;
        if (!client->close_notified) {
            client->close_notified = true;
            should_close = true;
            close_fn = client->close_fn;
            ws_ctx = client->ws_ctx;
        }
        pthread_cond_broadcast(&client->q_cv);
        pthread_mutex_unlock(&client->q_mu);
        free(copy);
        if (should_close && close_fn) {
            close_fn(ws_ctx);
        }
        return false;
    }
    client->queue[client->q_tail].data = copy;
    client->queue[client->q_tail].len = len;
    client->q_tail = (client->q_tail + 1u) % MAX_CLIENT_QUEUE;
    client->q_count++;
    pthread_cond_signal(&client->q_cv);
    pthread_mutex_unlock(&client->q_mu);
    return true;
}

bool client_events_only(const Client *client) {
    return client ? client->events_only : false;
}

/* --- Subscription tracking (guarded by hub->mu) --- */

static const char *norm_provider(const char *provider) {
    if (provider && strcmp(provider, "claude") == 0) {
        return "claude";
    }
    if (provider && strcmp(provider, "antigravity") == 0) {
        return "antigravity";
    }
    if (provider && strcmp(provider, "grok") == 0) {
        return "grok";
    }
    return "codex";
}

static void client_sub_add_locked(Client *client, const char *provider, const char *thread_id) {
    if (!client || !thread_id || thread_id[0] == '\0') {
        return;
    }
    const char *norm = norm_provider(provider);
    for (size_t i = 0u; i < client->subs_len; i++) {
        if (strcmp(client->subs[i].provider, norm) == 0 &&
            strcmp(client->subs[i].thread_id, thread_id) == 0) {
            return;
        }
    }
    if (client->subs_len == client->subs_cap) {
        size_t new_cap = client->subs_cap > 0u ? client->subs_cap * 2u : 8u;
        ThreadSub *grown = (ThreadSub *)realloc(client->subs, new_cap * sizeof(ThreadSub));
        if (!grown) {
            return;
        }
        client->subs = grown;
        client->subs_cap = new_cap;
    }
    ThreadSub *entry = &client->subs[client->subs_len++];
    (void)snprintf(entry->provider, sizeof(entry->provider), "%s", norm);
    (void)snprintf(entry->thread_id, sizeof(entry->thread_id), "%s", thread_id);
}

static void client_sub_remove_locked(Client *client, const char *provider, const char *thread_id) {
    if (!client || !thread_id || thread_id[0] == '\0') {
        return;
    }
    const char *norm = norm_provider(provider);
    for (size_t i = 0u; i < client->subs_len; i++) {
        if (strcmp(client->subs[i].provider, norm) == 0 &&
            strcmp(client->subs[i].thread_id, thread_id) == 0) {
            client->subs[i] = client->subs[client->subs_len - 1u];
            client->subs_len--;
            return;
        }
    }
}

static bool client_is_subbed_locked(const Client *client, const char *provider, const char *thread_id) {
    const char *norm = norm_provider(provider);
    for (size_t i = 0u; i < client->subs_len; i++) {
        if (strcmp(client->subs[i].provider, norm) == 0 &&
            strcmp(client->subs[i].thread_id, thread_id) == 0) {
            return true;
        }
    }
    return false;
}

/* --- Hub lifecycle --- */

Hub *hub_create(const RelayConfig *cfg) {
    if (!cfg) {
        return NULL;
    }
    Hub *hub = (Hub *)calloc(1u, sizeof(Hub));
    if (!hub) {
        return NULL;
    }
    hub->cfg = *cfg;
    hub->last_running_count = -1;
    atomic_init(&hub->stopping, false);
    pthread_mutex_init(&hub->mu, NULL);
    pthread_mutex_init(&hub->gui_mu, NULL);
    pthread_mutex_init(&hub->settings_mu, NULL);
    hub->host_settings.auto_sync_clipboard = true;
    hub->host_settings.cursor_highlight_glow = true;
    snprintf(hub->host_settings.mouse_mode, sizeof(hub->host_settings.mouse_mode), "trackpad");
    snprintf(hub->host_settings.stt_provider, sizeof(hub->host_settings.stt_provider), "parakeet");
    snprintf(hub->host_settings.freefall_provider, sizeof(hub->host_settings.freefall_provider), "chatgpt:");
    atomic_init(&hub->cp_rev, 1u);
    pthread_mutex_init(&hub->rec_mu, NULL);
    pthread_mutex_init(&hub->jobs_mu, NULL);
    pthread_cond_init(&hub->jobs_cv, NULL);
    pthread_mutex_init(&hub->activity_mu, NULL);
    pthread_cond_init(&hub->activity_cv, NULL);
    hub->fg_clients = 0u;
    hub->active_turns = 0;
    hub->grace_ms = DEFAULT_ACTIVITY_GRACE_MS;
    hub->last_active_ms = monotonic_ms();

    load_recovery_peers(hub);

    hub->usage = usage_create(hub->cfg.home_dir, hub->cfg.host_name);
    hub->speech = speech_create(hub->cfg.home_dir);
    hub->codex = codex_create(hub, &hub->cfg);
    hub->claude = claude_create(hub, &hub->cfg);
    hub->antigravity = antigravity_create(hub, hub->cfg.home_dir);
    hub->grok = grok_create(hub, hub->cfg.home_dir);
    return hub;
}

bool hub_stopping(Hub *hub) {
    return hub ? atomic_load(&hub->stopping) : true;
}

size_t hub_client_count(const Hub *hub) {
    return hub ? atomic_load_explicit(&hub->client_count, memory_order_acquire) : 0u;
}

static bool hub_is_active_locked(const Hub *hub) {
    if (hub->fg_clients > 0u || hub->active_turns > 0) {
        return true;
    }
    if (hub->grace_ms == 0u) {
        return false;
    }
    uint64_t now = monotonic_ms();
    if (now < hub->last_active_ms) {
        return true;
    }
    return (now - hub->last_active_ms) < hub->grace_ms;
}

bool hub_is_active(const Hub *hub) {
    if (!hub) {
        return true;
    }
    Hub *mhub = (Hub *)(uintptr_t)hub;
    if (hub_stopping(mhub)) {
        return false;
    }
    pthread_mutex_lock(&mhub->activity_mu);
    bool active = hub_is_active_locked(hub);
    pthread_mutex_unlock(&mhub->activity_mu);
    return active;
}

bool hub_wait_active(Hub *hub, int timeout_ms) {
    if (!hub) {
        return true;
    }
    if (hub_stopping(hub)) {
        return false;
    }

    struct timespec deadline_ts;
    memset(&deadline_ts, 0, sizeof(deadline_ts));
    if (timeout_ms > 0) {
        clock_gettime(CLOCK_REALTIME, &deadline_ts);
        uint64_t add_ns = (uint64_t)timeout_ms * 1000000ull;
        uint64_t total_ns = (uint64_t)deadline_ts.tv_nsec + (add_ns % 1000000000ull);
        deadline_ts.tv_sec += (time_t)(add_ns / 1000000000ull) + (time_t)(total_ns / 1000000000ull);
        deadline_ts.tv_nsec = (long)(total_ns % 1000000000ull);
    }

    pthread_mutex_lock(&hub->activity_mu);
    while (!hub_stopping(hub)) {
        if (hub_is_active_locked(hub)) {
            pthread_mutex_unlock(&hub->activity_mu);
            return true;
        }
        if (timeout_ms == 0) {
            pthread_mutex_unlock(&hub->activity_mu);
            return false;
        }
        if (timeout_ms < 0) {
            (void)pthread_cond_wait(&hub->activity_cv, &hub->activity_mu);
        } else {
            int rc = pthread_cond_timedwait(&hub->activity_cv, &hub->activity_mu, &deadline_ts);
            if (rc == ETIMEDOUT) {
                bool active = !hub_stopping(hub) && hub_is_active_locked(hub);
                pthread_mutex_unlock(&hub->activity_mu);
                return active;
            }
        }
    }
    pthread_mutex_unlock(&hub->activity_mu);
    return false;
}

void hub_touch_activity(Hub *hub) {
    if (!hub) {
        return;
    }
    pthread_mutex_lock(&hub->activity_mu);
    hub->last_active_ms = monotonic_ms();
    pthread_cond_broadcast(&hub->activity_cv);
    pthread_mutex_unlock(&hub->activity_mu);
}

void hub_wake_waiters(Hub *hub) {
    if (!hub) {
        return;
    }
    pthread_mutex_lock(&hub->activity_mu);
    pthread_cond_broadcast(&hub->activity_cv);
    pthread_mutex_unlock(&hub->activity_mu);
}

/* Adjust dormancy grace window (used by unit tests to avoid 15s waits). */
void hub_set_activity_grace_ms(Hub *hub, uint64_t grace_ms) {
    if (!hub) {
        return;
    }
    pthread_mutex_lock(&hub->activity_mu);
    hub->grace_ms = grace_ms;
    if (hub_is_active_locked(hub)) {
        pthread_cond_broadcast(&hub->activity_cv);
    }
    pthread_mutex_unlock(&hub->activity_mu);
}

void hub_start(Hub *hub) {
    if (!hub) {
        return;
    }
    pthread_mutex_lock(&hub->mu);
    if (hub->started) {
        pthread_mutex_unlock(&hub->mu);
        return;
    }
    hub->started = true;
    pthread_mutex_unlock(&hub->mu);

    hub_touch_activity(hub);

    if (hub->codex) {
        codex_start(hub->codex);
    }
    if (hub->claude) {
        claude_start(hub->claude);
    }
    if (hub->antigravity) {
        antigravity_start(hub->antigravity);
    }
    if (hub->grok) {
        grok_start(hub->grok);
    }
}

void hub_begin_shutdown(Hub *hub) {
    if (!hub) {
        return;
    }
    atomic_store(&hub->stopping, true);
    pthread_mutex_lock(&hub->activity_mu);
    pthread_cond_broadcast(&hub->activity_cv);
    pthread_mutex_unlock(&hub->activity_mu);
    if (hub->speech) {
        speech_begin_shutdown(hub->speech);
    }
}

void hub_stop(Hub *hub) {
    if (!hub) {
        return;
    }
    hub_begin_shutdown(hub);

    /* Close all connected clients in fixed stack batches (never silently drops >64 on OOM). */
    for (;;) {
        Client *batch[64];
        size_t count = 0u;
        pthread_mutex_lock(&hub->mu);
        for (Client *c = hub->clients; c != NULL && count < 64u; c = c->next) {
            pthread_mutex_lock(&c->q_mu);
            bool already = c->closed && c->close_notified;
            pthread_mutex_unlock(&c->q_mu);
            if (!already) {
                client_ref(c);
                batch[count++] = c;
            }
        }
        pthread_mutex_unlock(&hub->mu);
        if (count == 0u) {
            break;
        }
        for (size_t i = 0u; i < count; i++) {
            Client *c = batch[i];
            bool should_close = false;
            WsCloseFn close_fn = NULL;
            void *ws_ctx = NULL;
            pthread_mutex_lock(&c->q_mu);
            c->closed = true;
            if (!c->close_notified) {
                c->close_notified = true;
                should_close = true;
                close_fn = c->close_fn;
                ws_ctx = c->ws_ctx;
            }
            pthread_cond_broadcast(&c->q_cv);
            pthread_mutex_unlock(&c->q_mu);
            if (should_close && close_fn) {
                close_fn(ws_ctx);
            }
            client_unref(c);
        }
    }

    if (hub->grok) {
        grok_stop(hub->grok);
    }
    if (hub->antigravity) {
        antigravity_stop(hub->antigravity);
    }
    if (hub->codex) {
        codex_stop(hub->codex);
    }
    if (hub->claude) {
        claude_stop(hub->claude);
    }
}

void hub_destroy(Hub *hub) {
    if (!hub) {
        return;
    }
    hub_stop(hub);

    /* Wait for any detached background jobs (recovery, async refresh) */
    pthread_mutex_lock(&hub->jobs_mu);
    while (hub->active_jobs > 0) {
        pthread_cond_wait(&hub->jobs_cv, &hub->jobs_mu);
    }
    pthread_mutex_unlock(&hub->jobs_mu);

    pthread_mutex_lock(&hub->gui_mu);
    FcGuiEngine *gui = hub->gui;
    hub->gui = NULL;
    pthread_mutex_unlock(&hub->gui_mu);
    if (gui) {
        fc_gui_engine_destroy(gui);
    }

    if (hub->grok) {
        grok_destroy(hub->grok);
        hub->grok = NULL;
    }
    if (hub->antigravity) {
        antigravity_destroy(hub->antigravity);
        hub->antigravity = NULL;
    }
    if (hub->claude) {
        claude_destroy(hub->claude);
        hub->claude = NULL;
    }
    if (hub->codex) {
        codex_destroy(hub->codex);
        hub->codex = NULL;
    }
    if (hub->speech) {
        speech_destroy(hub->speech);
        hub->speech = NULL;
    }
    if (hub->usage) {
        usage_destroy(hub->usage);
        hub->usage = NULL;
    }

    pthread_cond_destroy(&hub->activity_cv);
    pthread_mutex_destroy(&hub->activity_mu);
    pthread_cond_destroy(&hub->jobs_cv);
    pthread_mutex_destroy(&hub->jobs_mu);
    pthread_mutex_destroy(&hub->rec_mu);
    pthread_mutex_destroy(&hub->settings_mu);
    pthread_mutex_destroy(&hub->gui_mu);
    pthread_mutex_destroy(&hub->mu);
    free(hub);
}

/* --- Live activity count & Hello builder --- */

static int hub_compute_running_count(const Hub *hub) {
    if (!hub) {
        return 0;
    }
    size_t total = 0u;
    if (hub->codex) {
        total += codex_running_count(hub->codex);
    }
    if (hub->claude) {
        total += claude_running_count(hub->claude);
    }
    if (hub->antigravity) {
        total += antigravity_running_count(hub->antigravity);
    }
    if (hub->grok) {
        total += grok_running_count(hub->grok);
    }
    if (total > (size_t)INT_MAX) {
        total = (size_t)INT_MAX;
    }
    return (int)total;
}

static char *build_hello_locked(
    const Hub *hub,
    bool desktop_connected,
    int running_count,
    bool has_codex,
    const char *codex_sync_mode,
    bool has_claude,
    bool has_antigravity,
    bool has_grok,
    bool has_screen,
    uint16_t udp_port,
    bool has_parakeet,
    bool has_whisper,
    bool has_freefall,
    size_t *out_len
) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "t", "hello");
    yyjson_mut_obj_add_str(doc, root, "host", hub->cfg.host_name);
    yyjson_mut_obj_add_bool(doc, root, "desktop", desktop_connected);
    yyjson_mut_obj_add_int(doc, root, "running", running_count);
    yyjson_mut_obj_add_int(doc, root, "v", 3);
    if (udp_port > 0u) {
        yyjson_mut_obj_add_uint(doc, root, "udpPort", udp_port);
    }
    if (codex_sync_mode && codex_sync_mode[0] != '\0') {
        yyjson_mut_obj_add_str(doc, root, "codexSyncMode", codex_sync_mode);
    }

    yyjson_mut_val *addrs_arr = yyjson_mut_arr(doc);
    for (size_t i = 0u; i < hub->addr_count; i++) {
        yyjson_mut_arr_add_str(doc, addrs_arr, hub->addrs[i]);
    }
    yyjson_mut_obj_add_val(doc, root, "addrs", addrs_arr);

    yyjson_mut_obj_add_bool(doc, root, "heartbeat", true);
#ifdef __APPLE__
    yyjson_mut_obj_add_str(doc, root, "platform", "darwin");
    bool has_clipboard = true;
#elif defined(_WIN32)
    yyjson_mut_obj_add_str(doc, root, "platform", "windows");
    bool has_clipboard = true;
#else
    yyjson_mut_obj_add_str(doc, root, "platform", "linux");
    bool has_clipboard = false;
#endif

    yyjson_mut_val *caps = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, caps, "agents", true);
    yyjson_mut_obj_add_bool(doc, caps, "screen", has_screen);
    yyjson_mut_obj_add_bool(doc, caps, "gui", fc_gui_platform_available());
    yyjson_mut_obj_add_bool(doc, caps, "voice", has_parakeet || has_whisper || has_freefall);
    yyjson_mut_obj_add_bool(doc, caps, "clipboard", has_clipboard);
    yyjson_mut_obj_add_bool(doc, caps, "freefall", has_freefall);
    yyjson_mut_val *sp_arr = yyjson_mut_arr(doc);
    if (has_parakeet) yyjson_mut_arr_add_str(doc, sp_arr, "parakeet");
    if (has_whisper) yyjson_mut_arr_add_str(doc, sp_arr, "whisper");
    yyjson_mut_obj_add_val(doc, caps, "speech", sp_arr);
    yyjson_mut_obj_add_val(doc, root, "capabilities", caps);

    yyjson_mut_val *peers_arr = yyjson_mut_arr(doc);
    for (size_t i = 0u; i < hub->peer_count; i++) {
        yyjson_mut_val *pobj = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, pobj, "id", hub->peers[i].id);
        yyjson_mut_obj_add_str(doc, pobj, "name", hub->peers[i].name);
        yyjson_mut_val *uarr = yyjson_mut_arr(doc);
        for (size_t u = 0u; u < hub->peers[i].url_count; u++) {
            yyjson_mut_arr_add_str(doc, uarr, hub->peers[i].urls[u]);
        }
        yyjson_mut_obj_add_val(doc, pobj, "urls", uarr);
        yyjson_mut_arr_add_val(peers_arr, pobj);
    }
    yyjson_mut_obj_add_val(doc, root, "recoveryPeers", peers_arr);

    yyjson_mut_val *providers = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, providers, "codex", has_codex);
    yyjson_mut_obj_add_bool(doc, providers, "claude", has_claude);
    yyjson_mut_obj_add_bool(doc, providers, "antigravity", has_antigravity);
    yyjson_mut_obj_add_bool(doc, providers, "grok", has_grok);
    yyjson_mut_obj_add_val(doc, root, "providers", providers);

    char *json = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    return json;
}

/* --- Client attach / detach --- */

Client *hub_client_attach(
    Hub *hub,
    void *ws_ctx,
    WsSendFn send_fn,
    WsCloseFn close_fn,
    bool events_only
) {
    if (!hub) {
        return NULL;
    }
    Client *client = (Client *)calloc(1u, sizeof(Client));
    if (!client) {
        return NULL;
    }
    client->hub = hub;
    client->ws_ctx = ws_ctx;
    client->send_fn = send_fn;
    client->close_fn = close_fn;
    client->events_only = events_only;
    client->events = events_only;
    client->refcount = 1;
    pthread_mutex_init(&client->q_mu, NULL);
    pthread_cond_init(&client->q_cv, NULL);
    pthread_cond_init(&client->ref_cv, NULL);

    if (pthread_create(&client->writer_thread, NULL, client_writer_main, client) != 0) {
        pthread_cond_destroy(&client->ref_cv);
        pthread_cond_destroy(&client->q_cv);
        pthread_mutex_destroy(&client->q_mu);
        free(client);
        return NULL;
    }
    client->writer_started = true;

    /* Query provider & capability state outside hub->mu to avoid lock-order inversions */
    bool desktop = hub->codex ? codex_desktop_connected(hub->codex) : false;
    bool has_codex = hub->codex ? codex_available(hub->codex) : false;
    const char *sync_mode = hub->codex ? codex_sync_mode(hub->codex) : "standalone";
    bool has_claude = hub->claude ? claude_available(hub->claude) : false;
    bool has_antigravity = hub->antigravity ? antigravity_available(hub->antigravity) : false;
    bool has_grok = hub->grok ? grok_available(hub->grok) : false;
    bool has_screen = screen_host_available(hub->screen_host);
    uint16_t udp_port = has_screen ? screen_host_udp_port(hub->screen_host) : 0u;
    bool has_parakeet = speech_parakeet_ready(hub->speech);
    bool has_whisper = speech_whisper_ready(hub->speech);
    bool has_freefall = host_freefall_available();
    int running_count = hub_compute_running_count(hub);

    /* Serialize attach + hello snapshot against hub_set_addresses & hub_stop */
    pthread_mutex_lock(&hub->mu);
    if (hub_stopping(hub)) {
        pthread_mutex_unlock(&hub->mu);
        pthread_mutex_lock(&client->q_mu);
        client->detached = true;
        client->closed = true;
        pthread_cond_broadcast(&client->q_cv);
        pthread_mutex_unlock(&client->q_mu);
        (void)pthread_join(client->writer_thread, NULL);
        pthread_cond_destroy(&client->ref_cv);
        pthread_cond_destroy(&client->q_cv);
        pthread_mutex_destroy(&client->q_mu);
        free(client);
        return NULL;
    }
    client->next = hub->clients;
    hub->clients = client;
    atomic_fetch_add_explicit(&hub->client_count, 1u, memory_order_release);

    size_t hello_len = 0u;
    char *hello_json = build_hello_locked(
        hub, desktop, running_count, has_codex, sync_mode,
        has_claude, has_antigravity, has_grok,
        has_screen, udp_port, has_parakeet, has_whisper, has_freefall,
        &hello_len
    );
    if (hello_json) {
        (void)client_push(client, hello_json, hello_len);
    }
    pthread_mutex_unlock(&hub->mu);

    /* Update ActivityGate outside hub->mu (activity_mu is a pure leaf lock). */
    pthread_mutex_lock(&hub->activity_mu);
    if (!events_only) {
        hub->fg_clients++;
        hub->last_active_ms = monotonic_ms();
        pthread_cond_broadcast(&hub->activity_cv);
    } else if (hub->active_turns > 0) {
        pthread_cond_broadcast(&hub->activity_cv);
    }
    pthread_mutex_unlock(&hub->activity_mu);

    free(hello_json);
    if (!events_only && hub->codex && has_codex) {
        codex_send_threads(hub->codex, client);
    }
    return client;
}

void hub_client_detach(Hub *hub, Client *client) {
    if (!hub || !client) {
        return;
    }

    bool removed = false;
    pthread_mutex_lock(&hub->mu);
    Client **pp = &hub->clients;
    while (*pp) {
        if (*pp == client) {
            *pp = client->next;
            client->next = NULL;
            atomic_fetch_sub_explicit(&hub->client_count, 1u, memory_order_release);
            removed = true;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&hub->mu);

    if (removed && !client->events_only) {
        pthread_mutex_lock(&hub->activity_mu);
        if (hub->fg_clients > 0u) {
            hub->fg_clients--;
        }
        if (hub->fg_clients == 0u && hub->active_turns == 0) {
            hub->last_active_ms = monotonic_ms();
        }
        pthread_mutex_unlock(&hub->activity_mu);
    }

    bool should_close = false;
    WsCloseFn close_fn = NULL;
    void *ws_ctx = NULL;

    pthread_mutex_lock(&client->q_mu);
    client->detached = true;
    client->closed = true;
    if (!client->close_notified) {
        client->close_notified = true;
        should_close = true;
        close_fn = client->close_fn;
        ws_ctx = client->ws_ctx;
    }
    pthread_cond_broadcast(&client->q_cv);
    pthread_mutex_unlock(&client->q_mu);

    if (should_close && close_fn) {
        close_fn(ws_ctx);
    }

    if (hub->codex) {
        codex_client_closed(hub->codex, client);
    }
    if (hub->claude) {
        claude_client_closed(hub->claude, client);
    }
    if (hub->antigravity) {
        antigravity_client_closed(hub->antigravity, client);
    }
    if (hub->grok) {
        grok_client_closed(hub->grok, client);
    }

    if (client->writer_started) {
        (void)pthread_join(client->writer_thread, NULL);
        client->writer_started = false;
    }

    /* Wait for any in-flight broadcasts or async tasks holding a ref */
    pthread_mutex_lock(&client->q_mu);
    while (client->refcount > 1) {
        pthread_cond_wait(&client->ref_cv, &client->q_mu);
    }
    while (client->q_count > 0u) {
        free(client->queue[client->q_head].data);
        client->queue[client->q_head].data = NULL;
        client->queue[client->q_head].len = 0u;
        client->q_head = (client->q_head + 1u) % MAX_CLIENT_QUEUE;
        client->q_count--;
    }
    pthread_mutex_unlock(&client->q_mu);

    free(client->subs);
    pthread_cond_destroy(&client->ref_cv);
    pthread_cond_destroy(&client->q_cv);
    pthread_mutex_destroy(&client->q_mu);
    free(client);
}

/* --- Broadcast helpers --- */

typedef enum BroadcastFilter {
    BCAST_ALL_INCL_EVENTS = 0,
    BCAST_NON_EVENTS_ONLY = 1,
    BCAST_EVENTS_ENABLED = 2,
    BCAST_THREAD_SUB = 3
} BroadcastFilter;

static void hub_broadcast_filtered(
    Hub *hub,
    const char *json_utf8,
    size_t len,
    BroadcastFilter filter,
    const char *provider,
    const char *thread_id
) {
    if (!hub || !json_utf8 || len == 0u) {
        return;
    }
    Client *stack_clients[64];
    Client **snap = stack_clients;
    size_t count = 0u;
    size_t cap = 64u;

    pthread_mutex_lock(&hub->mu);
    for (Client *c = hub->clients; c != NULL; c = c->next) {
        bool match = false;
        switch (filter) {
            case BCAST_ALL_INCL_EVENTS:
                match = true;
                break;
            case BCAST_NON_EVENTS_ONLY:
                match = !c->events_only;
                break;
            case BCAST_EVENTS_ENABLED:
                match = c->events;
                break;
            case BCAST_THREAD_SUB:
                match = (thread_id != NULL && client_is_subbed_locked(c, provider, thread_id));
                break;
        }
        if (!match) {
            continue;
        }
        if (count == cap) {
            size_t new_cap = cap * 2u;
            Client **grown = (snap == stack_clients)
                ? (Client **)malloc(new_cap * sizeof(Client *))
                : (Client **)realloc(snap, new_cap * sizeof(Client *));
            if (!grown) {
                break;
            }
            if (snap == stack_clients) {
                memcpy(grown, stack_clients, count * sizeof(Client *));
            }
            snap = grown;
            cap = new_cap;
        }
        client_ref(c);
        snap[count++] = c;
    }
    pthread_mutex_unlock(&hub->mu);

    for (size_t i = 0u; i < count; i++) {
        (void)client_push(snap[i], json_utf8, len);
        client_unref(snap[i]);
    }
    if (snap != stack_clients) {
        free(snap);
    }
}

void hub_broadcast_all(Hub *hub, const char *json_utf8, size_t len) {
    hub_broadcast_filtered(hub, json_utf8, len, BCAST_NON_EVENTS_ONLY, NULL, NULL);
}

void hub_broadcast_thread(
    Hub *hub,
    const char *provider,
    const char *thread_id,
    const char *json_utf8,
    size_t len
) {
    hub_broadcast_filtered(hub, json_utf8, len, BCAST_THREAD_SUB, provider, thread_id);
}

void hub_broadcast_events(Hub *hub, const char *json_utf8, size_t len) {
    hub_broadcast_filtered(hub, json_utf8, len, BCAST_EVENTS_ENABLED, NULL, NULL);
}

void hub_notify_activity(Hub *hub) {
    if (!hub || hub_stopping(hub)) {
        return;
    }
    int running = hub_compute_running_count(hub);

    /* Update ActivityGate outside hub->mu (activity_mu is a pure leaf lock). */
    pthread_mutex_lock(&hub->activity_mu);
    int prev_turns = hub->active_turns;
    hub->active_turns = running;
    if (running > 0) {
        hub->last_active_ms = monotonic_ms();
        pthread_cond_broadcast(&hub->activity_cv);
    } else if (prev_turns > 0 && hub->fg_clients == 0u) {
        hub->last_active_ms = monotonic_ms();
    }
    pthread_mutex_unlock(&hub->activity_mu);

    char *act_json = NULL;
    size_t act_len = 0u;

    pthread_mutex_lock(&hub->mu);
    if (running != hub->last_running_count) {
        hub->last_running_count = running;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "t", "activity");
            yyjson_mut_obj_add_int(doc, root, "running", running);
            act_json = yyjson_mut_to_str(doc, &act_len);
            yyjson_mut_doc_free(doc);
        }
    }
    pthread_mutex_unlock(&hub->mu);

    if (act_json) {
        hub_broadcast_filtered(hub, act_json, act_len, BCAST_ALL_INCL_EVENTS, NULL, NULL);
        free(act_json);
    }
}

/* --- Async refresh helper for op: "events" --- */

static void *async_events_refresh(void *arg) {
    Hub *hub = (Hub *)arg;
    if (hub->codex && !hub_stopping(hub)) {
        codex_refresh_list(hub->codex);
    }
    if (hub->claude && !hub_stopping(hub)) {
        claude_refresh_list(hub->claude);
    }
    if (!hub_stopping(hub)) {
        hub_notify_activity(hub);
    }
    hub_job_leave(hub);
    return NULL;
}

/* --- WebSocket command dispatch (100% parity with hub.go) --- */

void hub_handle_ws_message(Hub *hub, Client *client, const char *json_utf8, size_t len) {
    if (!hub || !client || !json_utf8 || len == 0u || len > MAX_WS_MSG_BYTES) {
        return;
    }
    yyjson_doc *doc = yyjson_read(json_utf8, len, 0);
    if (!doc) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    const char *op = yyjson_get_str(yyjson_obj_get(root, "op"));
    if (!op || op[0] == '\0') {
        yyjson_doc_free(doc);
        return;
    }
    const char *provider = yyjson_get_str(yyjson_obj_get(root, "provider"));
    const char *nonce = yyjson_get_str(yyjson_obj_get(root, "nonce"));
    const char *id = yyjson_get_str(yyjson_obj_get(root, "id"));
    if (!provider) {
        provider = "";
    }
    if (!nonce) {
        nonce = "";
    }
    if (!id) {
        id = "";
    }

    /* 1. Heartbeat ping */
    if (strcmp(op, "ping") == 0) {
        send_pong(client);
        yyjson_doc_free(doc);
        return;
    }

    if (strcmp(op, "events") != 0) {
        hub_touch_activity(hub);
    }

    /* 2. Remote peer recovery */
    if (strcmp(op, "recover") == 0) {
        bool ok_fields = valid_recovery_id(id);
        size_t oi = 0u;
        size_t omax = 0u;
        yyjson_val *ok = NULL;
        yyjson_val *ov = NULL;
        yyjson_obj_foreach(root, oi, omax, ok, ov) {
            const char *ks = yyjson_get_str(ok);
            if (!ks || (strcmp(ks, "op") != 0 && strcmp(ks, "id") != 0 &&
                        strcmp(ks, "nonce") != 0 && strcmp(ks, "provider") != 0)) {
                ok_fields = false;
                break;
            }
        }
        if (!ok_fields) {
            send_ack(client, "recover", NULL, nonce, NULL, false, "Invalid recovery request");
            yyjson_doc_free(doc);
            return;
        }
        RecoverTask *task = (RecoverTask *)calloc(1u, sizeof(RecoverTask));
        if (!task) {
            send_ack(client, "recover", NULL, nonce, NULL, false, "Out of memory");
            yyjson_doc_free(doc);
            return;
        }
        task->hub = hub;
        task->client = client;
        (void)snprintf(task->peer_id, sizeof(task->peer_id), "%s", id);
        (void)snprintf(task->nonce, sizeof(task->nonce), "%s", nonce);
        client_ref(client);
        hub_job_enter(hub);
        pthread_t tid;
        if (pthread_create(&tid, NULL, recover_thread_main, task) == 0) {
            (void)pthread_detach(tid);
        } else {
            client_unref(client);
            hub_job_leave(hub);
            free(task);
            send_ack(client, "recover", NULL, nonce, NULL, false, "Could not start recovery worker");
        }
        yyjson_doc_free(doc);
        return;
    }

    /* 3. Normalize uploaded non-image file attachments once before routing */
    yyjson_doc *mutated_doc = NULL;
    yyjson_val *active_root = root;
    if (strcmp(op, "send") == 0 || strcmp(op, "new") == 0) {
        char err_buf[256];
        err_buf[0] = '\0';
        if (!normalize_uploaded_files(hub, root, provider, &mutated_doc, err_buf, sizeof(err_buf))) {
            send_ack(client, op, id, nonce, provider, false, err_buf[0] ? err_buf : "Invalid file attachment");
            yyjson_doc_free(doc);
            return;
        }
        if (mutated_doc) {
            active_root = yyjson_doc_get_root(mutated_doc);
        }
    }

    /* 4. Global events subscription toggle (handled by Hub for all providers) */
    if (strcmp(op, "events") == 0) {
        yyjson_val *on_val = yyjson_obj_get(active_root, "on");
        bool on = yyjson_is_bool(on_val) ? yyjson_get_bool(on_val) : false;
        pthread_mutex_lock(&hub->mu);
        client->events = on;
        pthread_mutex_unlock(&hub->mu);
        send_ack(client, "events", id, nonce, NULL, true, NULL);
        if (on && !hub_stopping(hub)) {
            if (hub->codex || hub->claude) {
                hub_job_enter(hub);
                pthread_t tid;
                if (pthread_create(&tid, NULL, async_events_refresh, hub) == 0) {
                    (void)pthread_detach(tid);
                } else {
                    hub_job_leave(hub);
                }
            }
            if (hub->antigravity && !client->events_only && antigravity_available(hub->antigravity)) {
                antigravity_send_threads(hub->antigravity, client);
            }
        }
        yyjson_doc_free(mutated_doc);
        yyjson_doc_free(doc);
        return;
    }

    /* 4b. Unified Host Control Panel, Screen Bootstrap & Freefall WS ops (before provider routing) */
    if (strcmp(op, "controlPanelGet") == 0) {
        size_t cp_len = 0u;
        char *cp_json = control_panel_build_json(hub, &cp_len);
        if (cp_json) {
            (void)client_push(client, cp_json, cp_len);
            free(cp_json);
        }
        yyjson_doc_free(mutated_doc);
        yyjson_doc_free(doc);
        return;
    }
    if (strcmp(op, "controlPanelSet") == 0) {
        char err_buf[128] = "";
        bool ok = control_panel_apply_settings_val(hub, active_root, err_buf, sizeof(err_buf));
        send_ack(client, "controlPanelSet", id, nonce, NULL, ok, ok ? NULL : err_buf);
        if (ok) {
            size_t cp_len = 0u;
            char *cp_json = control_panel_build_json(hub, &cp_len);
            if (cp_json) {
                hub_broadcast_all(hub, cp_json, cp_len);
                free(cp_json);
            }
        }
        yyjson_doc_free(mutated_doc);
        yyjson_doc_free(doc);
        return;
    }
    if (strcmp(op, "screenBootstrap") == 0) {
        HttpRequest fake_req;
        HttpResponse fake_resp;
        memset(&fake_req, 0, sizeof(fake_req));
        memset(&fake_resp, 0, sizeof(fake_resp));
        fake_resp.file_fd = -1;
        snprintf(fake_req.method, sizeof(fake_req.method), "POST");
        fake_req.body = (const uint8_t *)json_utf8;
        fake_req.body_len = len;
        handle_screen_bootstrap_post(hub, &fake_req, &fake_resp);
        if (fake_resp.body && fake_resp.body_len > 0u) {
            yyjson_doc *rdoc = yyjson_read((const char *)fake_resp.body, fake_resp.body_len, 0);
            if (rdoc) {
                yyjson_mut_doc *mdoc = yyjson_doc_mut_copy(rdoc, NULL);
                yyjson_doc_free(rdoc);
                if (mdoc) {
                    yyjson_mut_val *mroot = yyjson_mut_doc_get_root(mdoc);
                    if (mroot && yyjson_mut_is_obj(mroot)) {
                        yyjson_mut_obj_add_str(mdoc, mroot, "t", "screenBootstrap");
                        if (nonce[0] != '\0') {
                            yyjson_mut_obj_add_strcpy(mdoc, mroot, "nonce", nonce);
                        }
                    }
                    size_t out_l = 0u;
                    char *out_s = yyjson_mut_to_str(mdoc, &out_l);
                    yyjson_mut_doc_free(mdoc);
                    if (out_s) {
                        (void)client_push(client, out_s, out_l);
                        free(out_s);
                    }
                }
            }
        }
        if (fake_resp.owns_body && fake_resp.body) {
            free(fake_resp.body);
        }
        yyjson_doc_free(mutated_doc);
        yyjson_doc_free(doc);
        return;
    }
    if (strcmp(op, "freefallTask") == 0) {
        yyjson_val *vt = yyjson_obj_get(active_root, "text");
        const char *text = (vt && yyjson_is_str(vt)) ? yyjson_get_str(vt) : NULL;
        size_t tlen = text ? strlen(text) : 0u;
        if (!text || tlen == 0u || tlen > 4096u) {
            send_ack(client, "freefallTask", id, nonce, NULL, false, "Task Text Must Be 1 To 4096 Bytes");
        } else {
            yyjson_val *vp = yyjson_obj_get(active_root, "provider");
            if (vp && yyjson_is_str(vp) && yyjson_get_str(vp)[0] != '\0') {
                const char *ps = yyjson_get_str(vp);
                (void)host_freefall_set_provider(ps, strlen(ps));
            }
            RelayStatus fst = host_freefall_run_task(text, tlen);
            send_ack(client, "freefallTask", id, nonce, NULL, fst == STATUS_OK,
                     fst == STATUS_OK ? NULL : "Freefall Unavailable");
        }
        yyjson_doc_free(mutated_doc);
        yyjson_doc_free(doc);
        return;
    }
    if (strcmp(op, "freefallStop") == 0) {
        (void)host_freefall_stop();
        send_ack(client, "freefallStop", id, nonce, NULL, true, NULL);
        yyjson_doc_free(mutated_doc);
        yyjson_doc_free(doc);
        return;
    }

    /* 5. Validate provider */
    bool is_claude = (strcmp(provider, "claude") == 0);
    bool is_antigravity = (strcmp(provider, "antigravity") == 0);
    bool is_grok = (strcmp(provider, "grok") == 0);
    bool is_codex = (provider[0] == '\0' || strcmp(provider, "codex") == 0);
    if (!is_claude && !is_antigravity && !is_grok && !is_codex) {
        send_ack(client, op, NULL, nonce, NULL, false, "Unknown Provider");
        yyjson_doc_free(mutated_doc);
        yyjson_doc_free(doc);
        return;
    }

    /* 6. Maintain per-client thread subscriptions for hub_broadcast_thread */
    const char *sub_provider = is_claude ? "claude" :
                               (is_antigravity ? "antigravity" :
                               (is_grok ? "grok" : "codex"));
    if ((strcmp(op, "open") == 0 || strcmp(op, "agentOpen") == 0) && id[0] != '\0') {
        pthread_mutex_lock(&hub->mu);
        client_sub_add_locked(client, sub_provider, id);
        pthread_mutex_unlock(&hub->mu);
    } else if (strcmp(op, "close") == 0 && id[0] != '\0') {
        pthread_mutex_lock(&hub->mu);
        client_sub_remove_locked(client, sub_provider, id);
        pthread_mutex_unlock(&hub->mu);
    }

    /* 7. Dispatch to provider engine */
    if (is_claude) {
        if (!hub->claude) {
            send_ack(client, op, id, nonce, "claude", false, "Install Claude Code On This Mac");
        } else if (strcmp(op, "threads") == 0) {
            claude_send_threads(hub->claude, client);
        } else if (strcmp(op, "models") == 0) {
            claude_send_models(hub->claude, client);
        } else if (strcmp(op, "projects") == 0) {
            claude_send_projects(hub->claude, client);
        } else {
            bool handled = claude_handle_ws(hub->claude, client, op, active_root);
            if (!handled) {
                char msg[128];
                (void)snprintf(msg, sizeof(msg), "unknown op %s", op);
                send_ack(client, op, id, nonce, "claude", false, msg);
            }
        }
    } else if (is_antigravity) {
        if (!hub->antigravity) {
            send_ack(client, op, id, nonce, "antigravity", false, "Antigravity Is Not Available");
        } else if (strcmp(op, "threads") == 0) {
            antigravity_send_threads(hub->antigravity, client);
        } else if (strcmp(op, "models") == 0) {
            antigravity_send_models(hub->antigravity, client);
        } else if (strcmp(op, "projects") == 0) {
            antigravity_send_projects(hub->antigravity, client);
        } else {
            bool handled = antigravity_handle_ws(hub->antigravity, client, op, active_root);
            if (!handled) {
                char msg[128];
                (void)snprintf(msg, sizeof(msg), "unknown op %s", op);
                send_ack(client, op, id, nonce, "antigravity", false, msg);
            }
        }
    } else if (is_grok) {
        if (!hub->grok) {
            send_ack(client, op, id, nonce, "grok", false, "Grok Is Not Available");
        } else if (strcmp(op, "threads") == 0) {
            grok_send_threads(hub->grok, client);
        } else if (strcmp(op, "models") == 0) {
            grok_send_models(hub->grok, client);
        } else if (strcmp(op, "projects") == 0) {
            grok_send_projects(hub->grok, client);
        } else {
            bool handled = grok_handle_ws(hub->grok, client, op, active_root);
            if (!handled) {
                char msg[128];
                (void)snprintf(msg, sizeof(msg), "unknown op %s", op);
                send_ack(client, op, id, nonce, "grok", false, msg);
            }
        }
    } else {
        if (!hub->codex) {
            send_ack(client, op, id, nonce, NULL, false, "Codex Is Not Available");
        } else if (strcmp(op, "threads") == 0) {
            codex_send_threads(hub->codex, client);
        } else if (strcmp(op, "models") == 0) {
            codex_send_models(hub->codex, client);
        } else if (strcmp(op, "projects") == 0) {
            codex_send_projects(hub->codex, client);
        } else {
            bool handled = codex_handle_ws(hub->codex, client, op, active_root);
            if (!handled) {
                char msg[128];
                (void)snprintf(msg, sizeof(msg), "unknown op %s", op);
                send_ack(client, op, id, nonce, NULL, false, msg);
            }
        }
    }

    yyjson_doc_free(mutated_doc);
    yyjson_doc_free(doc);
}

/* --- Address & TLS metadata --- */

void hub_set_addresses(Hub *hub, const char *const *urls, size_t count, const char *tls_pin) {
    if (!hub) {
        return;
    }
    if (count > MAX_ADDRS) {
        count = MAX_ADDRS;
    }

    char *net_json = NULL;
    size_t net_len = 0u;

    pthread_mutex_lock(&hub->mu);
    if (tls_pin != NULL) {
        (void)snprintf(hub->tls_pin, sizeof(hub->tls_pin), "%s", tls_pin);
    }

    bool changed = (count != hub->addr_count);
    if (!changed && urls != NULL) {
        for (size_t i = 0u; i < count; i++) {
            const char *u = urls[i] ? urls[i] : "";
            if (strcmp(hub->addrs[i], u) != 0) {
                changed = true;
                break;
            }
        }
    }

    if (changed) {
        hub->addr_count = 0u;
        if (urls != NULL) {
            for (size_t i = 0u; i < count; i++) {
                if (urls[i] && urls[i][0] != '\0') {
                    (void)snprintf(hub->addrs[hub->addr_count], sizeof(hub->addrs[0]), "%s", urls[i]);
                    hub->addr_count++;
                }
            }
        }
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "t", "network");
            yyjson_mut_val *arr = yyjson_mut_arr(doc);
            for (size_t i = 0u; i < hub->addr_count; i++) {
                yyjson_mut_arr_add_str(doc, arr, hub->addrs[i]);
            }
            yyjson_mut_obj_add_val(doc, root, "addrs", arr);
            net_json = yyjson_mut_to_str(doc, &net_len);
            yyjson_mut_doc_free(doc);
        }
    }
    pthread_mutex_unlock(&hub->mu);

    if (net_json) {
        hub_broadcast_filtered(hub, net_json, net_len, BCAST_ALL_INCL_EVENTS, NULL, NULL);
        free(net_json);
    }
}

size_t hub_get_addresses(
    Hub *hub,
    char out_urls[][256],
    size_t max_urls,
    char *out_pin,
    size_t pin_cap
) {
    if (!hub) {
        if (out_pin && pin_cap > 0u) {
            out_pin[0] = '\0';
        }
        return 0u;
    }
    pthread_mutex_lock(&hub->mu);
    if (out_pin && pin_cap > 0u) {
        (void)snprintf(out_pin, pin_cap, "%s", hub->tls_pin);
    }
    size_t total = hub->addr_count;
    size_t copied = 0u;
    if (out_urls && max_urls > 0u) {
        copied = total < max_urls ? total : max_urls;
        for (size_t i = 0u; i < copied; i++) {
            (void)snprintf(out_urls[i], 256u, "%s", hub->addrs[i]);
        }
    } else {
        copied = total;
    }
    pthread_mutex_unlock(&hub->mu);
    return copied;
}

const RelayConfig *hub_config(const Hub *hub) {
    return hub ? &hub->cfg : NULL;
}

UsageManager *hub_usage(Hub *hub) {
    return hub ? hub->usage : NULL;
}

SpeechManager *hub_speech(Hub *hub) {
    return hub ? hub->speech : NULL;
}

CodexEngine *hub_codex(Hub *hub) {
    return hub ? hub->codex : NULL;
}

ClaudeManager *hub_claude(Hub *hub) {
    return hub ? hub->claude : NULL;
}

AntigravityManager *hub_antigravity(Hub *hub) {
    return hub ? hub->antigravity : NULL;
}

GrokManager *hub_grok(Hub *hub) {
    return hub ? hub->grok : NULL;
}

void hub_set_screen_host(Hub *hub, ScreenHost *sh) {
    if (!hub) return;
    pthread_mutex_lock(&hub->mu);
    hub->screen_host = sh;
    pthread_mutex_unlock(&hub->mu);
}

ScreenHost *hub_screen_host(Hub *hub) {
    if (!hub) return NULL;
    pthread_mutex_lock(&hub->mu);
    ScreenHost *sh = hub->screen_host;
    pthread_mutex_unlock(&hub->mu);
    return sh;
}

FcGuiEngine *hub_gui(Hub *hub) {
    if (!hub) return NULL;
    pthread_mutex_lock(&hub->gui_mu);
    if (!hub->gui && !hub_stopping(hub)) {
        hub->gui = fc_gui_engine_create(hub);
    }
    FcGuiEngine *eng = hub->gui;
    pthread_mutex_unlock(&hub->gui_mu);
    return eng;
}

void hub_compute_token_fp12(const Hub *hub, char out_fp12[13]) {
    if (!out_fp12) return;
    out_fp12[0] = '\0';
    if (!hub || hub->cfg.token[0] == '\0') return;
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char *)hub->cfg.token, strlen(hub->cfg.token), digest);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 6u; i++) {
        out_fp12[i * 2u] = hex[(digest[i] >> 4) & 0x0Fu];
        out_fp12[i * 2u + 1u] = hex[digest[i] & 0x0Fu];
    }
    out_fp12[12] = '\0';
}

bool hub_generate_pair_code(Hub *hub, char out_code[7], uint32_t *out_ttl_sec) {
    if (!hub || !out_code) return false;
    uint32_t v = 0u;
    for (;;) {
        unsigned char raw[4];
        if (RAND_bytes(raw, (int)sizeof(raw)) != 1) {
            return false;
        }
        v = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) |
            ((uint32_t)raw[2] << 8) | (uint32_t)raw[3];
        /* Rejection-sample for unbiased modulo 1,000,000. */
        if (v < 4294000000u) break;
    }
    unsigned int num = (unsigned int)(v % 1000000u);
    char code[7];
    snprintf(code, sizeof(code), "%06u", num);
    uint64_t ttl_ms = 300000u; /* 5 minutes */

    pthread_mutex_lock(&hub->mu);
    memcpy(hub->pair_code, code, sizeof(hub->pair_code));
    hub->pair_code_expires_ms = monotonic_ms() + ttl_ms;
    hub->pair_code_attempts = 0;
    pthread_mutex_unlock(&hub->mu);

    memcpy(out_code, code, 7u);
    if (out_ttl_sec) *out_ttl_sec = 300u;
    return true;
}

bool hub_exchange_pair_code(Hub *hub, const char *code) {
    if (!hub || !code) return false;
    char digits[8];
    size_t dlen = 0u;
    for (const char *p = code; *p != '\0'; p++) {
        if (*p == ' ' || *p == '-' || *p == '\t' || *p == '\r' || *p == '\n') continue;
        if (!isdigit((unsigned char)*p) || dlen >= 6u) {
            return false;
        }
        digits[dlen++] = *p;
    }
    if (dlen != 6u) return false;
    digits[6] = '\0';

    uint64_t now = monotonic_ms();
    bool matched = false;
    pthread_mutex_lock(&hub->mu);
    if (hub->pair_code[0] != '\0' &&
        now <= hub->pair_code_expires_ms &&
        hub->pair_code_attempts < 5) {
        if (constant_time_eq(hub->pair_code, 6u, digits, 6u)) {
            matched = true;
            memset(hub->pair_code, 0, sizeof(hub->pair_code));
            hub->pair_code_expires_ms = 0u;
            hub->pair_code_attempts = 0;
        } else {
            hub->pair_code_attempts++;
            if (hub->pair_code_attempts >= 5) {
                memset(hub->pair_code, 0, sizeof(hub->pair_code));
                hub->pair_code_expires_ms = 0u;
            }
        }
    } else if (hub->pair_code[0] != '\0' && now > hub->pair_code_expires_ms) {
        memset(hub->pair_code, 0, sizeof(hub->pair_code));
        hub->pair_code_expires_ms = 0u;
        hub->pair_code_attempts = 0;
    }
    pthread_mutex_unlock(&hub->mu);
    return matched;
}

uint64_t hub_bump_control_panel_rev(Hub *hub) {
    if (!hub) return 0u;
    return atomic_fetch_add_explicit(&hub->cp_rev, 1u, memory_order_acq_rel) + 1u;
}

uint64_t hub_control_panel_rev(Hub *hub) {
    if (!hub) return 0u;
    return atomic_load_explicit(&hub->cp_rev, memory_order_acquire);
}

void hub_get_host_settings(Hub *hub, HostSettings *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!hub) {
        out->auto_sync_clipboard = true;
        out->cursor_highlight_glow = true;
        snprintf(out->mouse_mode, sizeof(out->mouse_mode), "trackpad");
        snprintf(out->stt_provider, sizeof(out->stt_provider), "parakeet");
        snprintf(out->freefall_provider, sizeof(out->freefall_provider), "chatgpt:");
        return;
    }
    pthread_mutex_lock(&hub->settings_mu);
    *out = hub->host_settings;
    pthread_mutex_unlock(&hub->settings_mu);
}

void hub_set_host_settings(Hub *hub, const HostSettings *in) {
    if (!hub || !in) return;
    pthread_mutex_lock(&hub->settings_mu);
    hub->host_settings = *in;
    pthread_mutex_unlock(&hub->settings_mu);
}

void hub_append_recovery_peers_arr(Hub *hub, yyjson_mut_doc *doc, yyjson_mut_val *arr) {
    if (!hub || !doc || !arr) return;
    pthread_mutex_lock(&hub->rec_mu);
    for (size_t i = 0u; i < hub->peer_count; i++) {
        yyjson_mut_val *pobj = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, pobj, "id", hub->peers[i].id);
        yyjson_mut_obj_add_strcpy(doc, pobj, "name", hub->peers[i].name);
        yyjson_mut_val *uarr = yyjson_mut_arr(doc);
        for (size_t u = 0u; u < hub->peers[i].url_count; u++) {
            yyjson_mut_arr_add_strcpy(doc, uarr, hub->peers[i].urls[u]);
        }
        yyjson_mut_obj_add_val(doc, pobj, "urls", uarr);
        yyjson_mut_arr_add_val(arr, pobj);
    }
    pthread_mutex_unlock(&hub->rec_mu);
}
