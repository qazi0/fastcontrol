/*
 * Real-socket and real-fixture Phase 2 session sync verification suite for fastcontrol.
 *
 * Tests:
 * 1. Codex Shared Daemon UDS WebSocket (initialize/initialized, dual-client thread/resume
 *    fan-out, turn/start vs turn/steer, serverRequest/resolved, thread/unsubscribe)
 * 2. Codex Tier 3 fcntl(F_GETLK) writer-lock conflict detection with real forked lock holder
 * 3. Antigravity daemon discovery & ranking (stale PID filtering, hub > cli over real TCP)
 * 4. Antigravity Connect-RPC split-chunk 5-byte envelope streaming, SendUserCascadeMessage
 *    payload verification, and csrfToken redaction on error responses
 * 5. Antigravity Hub restart automatic port re-discovery
 * 6. Claude Code native ~/.claude/sessions/<pid>.json registry (live PID + sysctl procStart,
 *    recycled-PID rejection, zero-read .key enforcement, idle desktop/bg auto-handoff, and
 *    owner_busy protection against active concurrent writes)
 *
 * Strictly -std=c17 -Wall -Wextra -Wpedantic -Wshadow -Werror -fstack-protector-strong.
 */

#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "types.h"
#include "../src/codex_internal.h"
#include "../src/antigravity_internal.h"
#include "../src/claude_registry.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif
static const char *g_self_exe = NULL;

static const char *sync_tmp_root(void) {
#ifdef _WIN32
    const char *t = getenv("TEMP");
    if (!t || !t[0]) t = getenv("TMP");
    return (t && t[0]) ? t : ".";
#else
    return "/tmp";
#endif
}

static char *sync_make_tmpdir(const char *prefix, char out_buf[256]) {
    snprintf(out_buf, 256, "%s/%s_XXXXXX", sync_tmp_root(), prefix);
    return mkdtemp(out_buf);
}

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); \
            g_fail++;                                                         \
            return;                                                           \
        }                                                                     \
    } while (0)

#define RUN_TEST(fn)                     \
    do {                                 \
        int before = g_fail;             \
        fn();                            \
        if (g_fail == before) {          \
            g_pass++;                    \
            printf("[PASS] %s\n", #fn);  \
        } else {                         \
            printf("[FAIL] %s\n", #fn);  \
        }                                \
    } while (0)

static bool write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

#ifndef _WIN32
static bool recv_exact_fd(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        got += (size_t)n;
    }
    return true;
}
#endif

static bool write_text_file(const char *path, const char *s) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t n = strlen(s);
    bool ok = (n == 0) || (fwrite(s, 1, n, f) == n);
    if (fclose(f) != 0) ok = false;
    return ok;
}

/* ============================================================================
 * Test 1: Codex Shared Daemon UDS WebSocket Multi-Client Fan-Out
 * ============================================================================ */

#ifndef _WIN32
typedef struct MockCodexWsServer {
    int listen_fd;
    atomic_bool stop;
    pthread_mutex_t mu;
    int client_fds[4];
    int client_count;
    int init_count;
    int initialized_count;
    int resume_count;
    int turn_start_count;
    int turn_steer_count;
    int approval_reply_count;
    int unsub_count;
    char last_steer_turn_id[64];
    pthread_t accept_th;
    pthread_t conn_ths[4];
    int conn_th_count;
} MockCodexWsServer;

static bool ws_send_server_text(int fd, const char *txt) {
    size_t len = strlen(txt);
    uint8_t hdr[10];
    size_t hlen = 2;
    hdr[0] = 0x81u;
    if (len < 126u) {
        hdr[1] = (uint8_t)len;
    } else if (len <= 65535u) {
        hdr[1] = 126u;
        hdr[2] = (uint8_t)((len >> 8) & 0xFFu);
        hdr[3] = (uint8_t)(len & 0xFFu);
        hlen = 4;
    } else {
        hdr[1] = 127u;
        uint64_t l64 = (uint64_t)len;
        for (int i = 0; i < 8; i++) {
            hdr[2 + i] = (uint8_t)((l64 >> (56 - i * 8)) & 0xFFu);
        }
        hlen = 10;
    }
    return write_all_fd(fd, hdr, hlen) && write_all_fd(fd, txt, len);
}

static bool ws_recv_client_text(int fd, char **out_txt) {
    *out_txt = NULL;
    for (;;) {
        uint8_t h2[2];
        if (!recv_exact_fd(fd, h2, 2)) return false;
        uint8_t op = (uint8_t)(h2[0] & 0x0Fu);
        bool masked = (h2[1] & 0x80u) != 0;
        uint64_t plen = (uint64_t)(h2[1] & 0x7Fu);
        if (plen == 126u) {
            uint8_t ext[2];
            if (!recv_exact_fd(fd, ext, 2)) return false;
            plen = ((uint64_t)ext[0] << 8) | ext[1];
        } else if (plen == 127u) {
            uint8_t ext[8];
            if (!recv_exact_fd(fd, ext, 8)) return false;
            plen = 0;
            for (int i = 0; i < 8; i++) plen = (plen << 8) | ext[i];
        }
        uint8_t mask[4] = {0, 0, 0, 0};
        if (masked && !recv_exact_fd(fd, mask, 4)) return false;
        if (plen > 2u * 1024u * 1024u) return false;
        char *buf = (char *)malloc((size_t)plen + 1u);
        if (!buf) return false;
        if (plen > 0 && !recv_exact_fd(fd, buf, (size_t)plen)) {
            free(buf);
            return false;
        }
        if (masked) {
            ws_unmask_payload((uint8_t *)buf, (size_t)plen, mask);
        }
        buf[plen] = '\0';
        if (op == 0x08u) {
            free(buf);
            return false;
        }
        if (op == 0x09u) {
            uint8_t pong[128];
            size_t copy = plen < 125u ? (size_t)plen : 125u;
            pong[0] = 0x8Au;
            pong[1] = (uint8_t)copy;
            if (copy > 0) memcpy(pong + 2, buf, copy);
            (void)write_all_fd(fd, pong, 2 + copy);
            free(buf);
            continue;
        }
        if (op == 0x0Au) {
            free(buf);
            continue;
        }
        *out_txt = buf;
        return true;
    }
}

typedef struct MockCodexConnArg {
    MockCodexWsServer *srv;
    int fd;
} MockCodexConnArg;

static void mock_codex_broadcast_locked(MockCodexWsServer *srv, const char *json) {
    for (int i = 0; i < srv->client_count; i++) {
        if (srv->client_fds[i] >= 0) {
            (void)ws_send_server_text(srv->client_fds[i], json);
        }
    }
}

static void *mock_codex_conn_main(void *arg) {
    MockCodexConnArg *ca = (MockCodexConnArg *)arg;
    MockCodexWsServer *srv = ca->srv;
    int fd = ca->fd;
    free(ca);

    /* Read HTTP/1.1 Upgrade request */
    char hdr[4096];
    size_t hlen = 0;
    while (hlen + 1 < sizeof(hdr)) {
        ssize_t n = recv(fd, hdr + hlen, 1, 0);
        if (n <= 0) {
            close(fd);
            return NULL;
        }
        hlen += (size_t)n;
        hdr[hlen] = '\0';
        if (hlen >= 4 && strcmp(hdr + hlen - 4, "\r\n\r\n") == 0) break;
    }

    const char *kpos = strstr(hdr, "Sec-WebSocket-Key:");
    if (!kpos) kpos = strstr(hdr, "sec-websocket-key:");
    if (!kpos) {
        close(fd);
        return NULL;
    }
    kpos += 18;
    while (*kpos == ' ' || *kpos == '\t') kpos++;
    char ws_key[128];
    size_t ki = 0;
    while (kpos[ki] != '\0' && kpos[ki] != '\r' && kpos[ki] != '\n' && ki + 1 < sizeof(ws_key)) {
        ws_key[ki] = kpos[ki];
        ki++;
    }
    ws_key[ki] = '\0';

    char accept_key[32];
    if (!ws_compute_accept_key(ws_key, accept_key)) {
        close(fd);
        return NULL;
    }
    char resp[256];
    int rlen = snprintf(resp, sizeof(resp),
                        "HTTP/1.1 101 Switching Protocols\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Accept: %s\r\n\r\n",
                        accept_key);
    if (!write_all_fd(fd, resp, (size_t)rlen)) {
        close(fd);
        return NULL;
    }

    pthread_mutex_lock(&srv->mu);
    int slot = -1;
    if (srv->client_count < 4) {
        slot = srv->client_count++;
        srv->client_fds[slot] = fd;
    }
    pthread_mutex_unlock(&srv->mu);

    while (!atomic_load(&srv->stop)) {
        char *txt = NULL;
        if (!ws_recv_client_text(fd, &txt)) break;
        yyjson_doc *doc = yyjson_read(txt, strlen(txt), 0);
        free(txt);
        if (!doc) continue;
        yyjson_val *root = yyjson_doc_get_root(doc);
        yyjson_val *id_val = yyjson_obj_get(root, "id");
        const char *method = yyjson_get_str(yyjson_obj_get(root, "method"));
        yyjson_val *params = yyjson_obj_get(root, "params");

        if (!method && id_val && yyjson_obj_get(root, "result")) {
            /* Client response to ServerRequest approval */
            pthread_mutex_lock(&srv->mu);
            srv->approval_reply_count++;
            mock_codex_broadcast_locked(
                srv,
                "{\"method\":\"serverRequest/resolved\",\"params\":{\"threadId\":\"th-sync-1\",\"requestId\":\"req-apr-1\"}}"
            );
            pthread_mutex_unlock(&srv->mu);
            yyjson_doc_free(doc);
            continue;
        }

        if (method && strcmp(method, "initialize") == 0) {
            pthread_mutex_lock(&srv->mu);
            srv->init_count++;
            pthread_mutex_unlock(&srv->mu);
        } else if (method && strcmp(method, "initialized") == 0) {
            pthread_mutex_lock(&srv->mu);
            srv->initialized_count++;
            pthread_mutex_unlock(&srv->mu);
            yyjson_doc_free(doc);
            continue;
        } else if (method && strcmp(method, "thread/resume") == 0) {
            pthread_mutex_lock(&srv->mu);
            srv->resume_count++;
            pthread_mutex_unlock(&srv->mu);
        } else if (method && strcmp(method, "turn/start") == 0) {
            pthread_mutex_lock(&srv->mu);
            srv->turn_start_count++;
            pthread_mutex_unlock(&srv->mu);
        } else if (method && strcmp(method, "turn/steer") == 0) {
            const char *exp = params ? yyjson_get_str(yyjson_obj_get(params, "expectedTurnId")) : NULL;
            pthread_mutex_lock(&srv->mu);
            srv->turn_steer_count++;
            if (exp) snprintf(srv->last_steer_turn_id, sizeof(srv->last_steer_turn_id), "%s", exp);
            pthread_mutex_unlock(&srv->mu);
        } else if (method && strcmp(method, "thread/unsubscribe") == 0) {
            pthread_mutex_lock(&srv->mu);
            srv->unsub_count++;
            pthread_mutex_unlock(&srv->mu);
        }

        if (id_val) {
            yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *rroot = yyjson_mut_obj(rdoc);
            yyjson_mut_doc_set_root(rdoc, rroot);
            yyjson_mut_obj_add_val(rdoc, rroot, "id", yyjson_val_mut_copy(rdoc, id_val));
            yyjson_mut_val *res = yyjson_mut_obj(rdoc);
            if (method && strcmp(method, "initialize") == 0) {
                yyjson_mut_obj_add_str(rdoc, res, "userAgent", "mock-codex-app-server/1.0");
            } else if (method && strcmp(method, "thread/resume") == 0) {
                yyjson_mut_obj_add_str(rdoc, res, "threadId", "th-sync-1");
            } else if (method && strcmp(method, "turn/start") == 0) {
                yyjson_mut_val *turn = yyjson_mut_obj(rdoc);
                yyjson_mut_obj_add_str(rdoc, turn, "id", "turn-live-1");
                yyjson_mut_obj_add_val(rdoc, res, "turn", turn);
            } else if (method && strcmp(method, "turn/steer") == 0) {
                yyjson_mut_obj_add_str(rdoc, res, "turnId", "turn-live-1");
            } else if (method && strcmp(method, "thread/unsubscribe") == 0) {
                yyjson_mut_obj_add_str(rdoc, res, "status", "unsubscribed");
            }
            yyjson_mut_obj_add_val(rdoc, rroot, "result", res);
            size_t jlen = 0;
            char *jstr = yyjson_mut_to_str(rdoc, &jlen);
            yyjson_mut_doc_free(rdoc);
            if (jstr) {
                pthread_mutex_lock(&srv->mu);
                (void)ws_send_server_text(fd, jstr);
                if (method && strcmp(method, "turn/start") == 0) {
                    /* Fan out live delta + approval request to ALL connected clients */
                    mock_codex_broadcast_locked(
                        srv,
                        "{\"method\":\"item/agentMessage/delta\",\"params\":{\"threadId\":\"th-sync-1\",\"turnId\":\"turn-live-1\",\"delta\":\"hello from shared daemon\"}}"
                    );
                    mock_codex_broadcast_locked(
                        srv,
                        "{\"id\":\"req-apr-1\",\"method\":\"item/commandExecution/requestApproval\",\"params\":{\"threadId\":\"th-sync-1\",\"command\":\"ls\"}}"
                    );
                }
                pthread_mutex_unlock(&srv->mu);
                free(jstr);
            }
        }
        yyjson_doc_free(doc);
    }

    pthread_mutex_lock(&srv->mu);
    if (slot >= 0) srv->client_fds[slot] = -1;
    pthread_mutex_unlock(&srv->mu);
    close(fd);
    return NULL;
}

static void *mock_codex_accept_main(void *arg) {
    MockCodexWsServer *srv = (MockCodexWsServer *)arg;
    while (!atomic_load(&srv->stop)) {
        struct pollfd pfd;
        pfd.fd = srv->listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int rc = poll(&pfd, 1, 50);
        if (rc <= 0) continue;
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        MockCodexConnArg *ca = (MockCodexConnArg *)calloc(1, sizeof(*ca));
        ca->srv = srv;
        ca->fd = cfd;
        pthread_mutex_lock(&srv->mu);
        int idx = srv->conn_th_count < 4 ? srv->conn_th_count++ : -1;
        pthread_mutex_unlock(&srv->mu);
        if (idx >= 0) {
            pthread_create(&srv->conn_ths[idx], NULL, mock_codex_conn_main, ca);
        } else {
            free(ca);
            close(cfd);
        }
    }
    return NULL;
}

typedef struct CodexClientObs {
    pthread_mutex_t mu;
    int delta_count;
    int resolved_count;
    int approval_req_count;
    char approval_req_id[64];
    CodexAppServer *as;
} CodexClientObs;

static void codex_obs_notify(void *ctx, const char *method, yyjson_val *params) {
    CodexClientObs *o = (CodexClientObs *)ctx;
    (void)params;
    pthread_mutex_lock(&o->mu);
    if (method && strcmp(method, "item/agentMessage/delta") == 0) o->delta_count++;
    if (method && strcmp(method, "serverRequest/resolved") == 0) o->resolved_count++;
    pthread_mutex_unlock(&o->mu);
}

static void codex_obs_request(void *ctx, yyjson_val *raw_id, const char *method, yyjson_val *params) {
    CodexClientObs *o = (CodexClientObs *)ctx;
    (void)params;
    pthread_mutex_lock(&o->mu);
    if (method && strcmp(method, "item/commandExecution/requestApproval") == 0) {
        o->approval_req_count++;
        const char *id_s = yyjson_get_str(raw_id);
        if (id_s) snprintf(o->approval_req_id, sizeof(o->approval_req_id), "%s", id_s);
    }
    pthread_mutex_unlock(&o->mu);
}

static void test_codex_shared_daemon_uds_ws(void) {
    char dir_tmpl[256];
    char *dir = sync_make_tmpdir("relay_sync_cx", dir_tmpl);
    CHECK(dir != NULL, "mkdtemp failed");
    char sock_path[256];
    snprintf(sock_path, sizeof(sock_path), "%s/app-server.sock", dir);

    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(lfd >= 0, "AF_UNIX socket failed");
    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    snprintf(su.sun_path, sizeof(su.sun_path), "%s", sock_path);
    CHECK(bind(lfd, (struct sockaddr *)&su, sizeof(su)) == 0, "AF_UNIX bind failed");
    CHECK(listen(lfd, 8) == 0, "AF_UNIX listen failed");

    MockCodexWsServer srv;
    memset(&srv, 0, sizeof(srv));
    srv.listen_fd = lfd;
    atomic_init(&srv.stop, false);
    pthread_mutex_init(&srv.mu, NULL);
    for (int i = 0; i < 4; i++) srv.client_fds[i] = -1;
    CHECK(pthread_create(&srv.accept_th, NULL, mock_codex_accept_main, &srv) == 0, "accept thread failed");

    CodexClientObs obs_a, obs_b;
    memset(&obs_a, 0, sizeof(obs_a));
    memset(&obs_b, 0, sizeof(obs_b));
    pthread_mutex_init(&obs_a.mu, NULL);
    pthread_mutex_init(&obs_b.mu, NULL);

    CodexAppServer *as_a = codex_appserver_create(sock_path, "", dir, codex_obs_notify, codex_obs_request, NULL, &obs_a);
    CodexAppServer *as_b = codex_appserver_create(sock_path, "", dir, codex_obs_notify, codex_obs_request, NULL, &obs_b);
    CHECK(as_a != NULL && as_b != NULL, "codex_appserver_create failed");
    CHECK(codex_appserver_daemon_socket_exists(as_a), "daemon socket should exist");
    CHECK(codex_appserver_connect_daemon(as_a) == STATUS_OK, "client A daemon WS connect failed");
    CHECK(codex_appserver_connect_daemon(as_b) == STATUS_OK, "client B daemon WS connect failed");
    CHECK(codex_appserver_mode(as_a) == APPSRV_DAEMON_WS, "client A mode not DAEMON_WS");
    CHECK(codex_appserver_mode(as_b) == APPSRV_DAEMON_WS, "client B mode not DAEMON_WS");

    /* Both clients call thread/resume simultaneously (multi-client attach) */
    yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *pr = yyjson_mut_obj(pdoc);
    yyjson_mut_obj_add_str(pdoc, pr, "threadId", "th-sync-1");
    yyjson_mut_obj_add_bool(pdoc, pr, "excludeTurns", true);
    AppServerResponse ra, rb;
    memset(&ra, 0, sizeof(ra));
    memset(&rb, 0, sizeof(rb));
    CHECK(codex_appserver_call(as_a, "thread/resume", pr, 3000, &ra) == STATUS_OK && ra.ok, "client A thread/resume failed");
    CHECK(codex_appserver_call(as_b, "thread/resume", pr, 3000, &rb) == STATUS_OK && rb.ok, "client B thread/resume failed");
    appserver_response_free(&ra);
    appserver_response_free(&rb);
    yyjson_mut_doc_free(pdoc);

    /* Client A starts turn -> BOTH A and B must receive fanned-out delta + approval ServerRequest */
    yyjson_mut_doc *sdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *sr = yyjson_mut_obj(sdoc);
    yyjson_mut_obj_add_str(sdoc, sr, "threadId", "th-sync-1");
    AppServerResponse rstart;
    memset(&rstart, 0, sizeof(rstart));
    CHECK(codex_appserver_call(as_a, "turn/start", sr, 3000, &rstart) == STATUS_OK && rstart.ok, "turn/start failed");
    appserver_response_free(&rstart);
    yyjson_mut_doc_free(sdoc);

    /* Client B steers active turn with expectedTurnId */
    yyjson_mut_doc *stdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *str = yyjson_mut_obj(stdoc);
    yyjson_mut_obj_add_str(stdoc, str, "threadId", "th-sync-1");
    yyjson_mut_obj_add_str(stdoc, str, "expectedTurnId", "turn-live-1");
    AppServerResponse rsteer;
    memset(&rsteer, 0, sizeof(rsteer));
    CHECK(codex_appserver_call(as_b, "turn/steer", str, 3000, &rsteer) == STATUS_OK && rsteer.ok, "turn/steer failed");
    appserver_response_free(&rsteer);
    yyjson_mut_doc_free(stdoc);

    /* Wait for fan-out notifications on both clients */
    for (int i = 0; i < 40; i++) {
        pthread_mutex_lock(&obs_a.mu);
        int da = obs_a.delta_count, aa = obs_a.approval_req_count;
        pthread_mutex_unlock(&obs_a.mu);
        pthread_mutex_lock(&obs_b.mu);
        int db = obs_b.delta_count, ab = obs_b.approval_req_count;
        pthread_mutex_unlock(&obs_b.mu);
        if (da > 0 && db > 0 && aa > 0 && ab > 0) break;
        usleep(20000);
    }

    pthread_mutex_lock(&obs_a.mu);
    int da = obs_a.delta_count, aa = obs_a.approval_req_count;
    pthread_mutex_unlock(&obs_a.mu);
    pthread_mutex_lock(&obs_b.mu);
    int db = obs_b.delta_count, ab = obs_b.approval_req_count;
    pthread_mutex_unlock(&obs_b.mu);
    CHECK(da >= 1 && db >= 1, "dual-client delta fan-out did not reach both clients");
    CHECK(aa >= 1 && ab >= 1, "approval ServerRequest did not reach both clients");

    /* Client A resolves approval -> server broadcasts serverRequest/resolved to BOTH clients */
    yyjson_doc *id_doc = yyjson_read("\"req-apr-1\"", 11, 0);
    yyjson_mut_doc *apdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *apval = yyjson_mut_obj(apdoc);
    yyjson_mut_obj_add_str(apdoc, apval, "decision", "accept");
    CHECK(codex_appserver_reply_raw_id(as_a, yyjson_doc_get_root(id_doc), apval) == STATUS_OK, "approval reply failed");
    yyjson_mut_doc_free(apdoc);
    yyjson_doc_free(id_doc);

    for (int i = 0; i < 40; i++) {
        pthread_mutex_lock(&obs_b.mu);
        int rb_res = obs_b.resolved_count;
        pthread_mutex_unlock(&obs_b.mu);
        if (rb_res > 0) break;
        usleep(20000);
    }
    pthread_mutex_lock(&obs_b.mu);
    int rb_res = obs_b.resolved_count;
    pthread_mutex_unlock(&obs_b.mu);
    CHECK(rb_res >= 1, "serverRequest/resolved fan-out did not reach peer client B");

    /* Unsubscribe cleanly */
    yyjson_mut_doc *udoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *ur = yyjson_mut_obj(udoc);
    yyjson_mut_obj_add_str(udoc, ur, "threadId", "th-sync-1");
    AppServerResponse runsub;
    memset(&runsub, 0, sizeof(runsub));
    CHECK(codex_appserver_call(as_a, "thread/unsubscribe", ur, 3000, &runsub) == STATUS_OK && runsub.ok, "thread/unsubscribe failed");
    appserver_response_free(&runsub);
    yyjson_mut_doc_free(udoc);

    codex_appserver_destroy(as_a);
    codex_appserver_destroy(as_b);

    atomic_store(&srv.stop, true);
    pthread_mutex_lock(&srv.mu);
    for (int i = 0; i < srv.client_count; i++) {
        if (srv.client_fds[i] >= 0) shutdown(srv.client_fds[i], SHUT_RDWR);
    }
    int nths = srv.conn_th_count;
    int init_c = srv.init_count, inited_c = srv.initialized_count, res_c = srv.resume_count;
    int start_c = srv.turn_start_count, steer_c = srv.turn_steer_count, unsub_c = srv.unsub_count;
    char steer_id[64];
    snprintf(steer_id, sizeof(steer_id), "%s", srv.last_steer_turn_id);
    pthread_mutex_unlock(&srv.mu);

    pthread_join(srv.accept_th, NULL);
    for (int i = 0; i < nths; i++) pthread_join(srv.conn_ths[i], NULL);
    close(lfd);
    pthread_mutex_destroy(&srv.mu);
    pthread_mutex_destroy(&obs_a.mu);
    pthread_mutex_destroy(&obs_b.mu);
    unlink(sock_path);
    rmdir(dir);

    CHECK(init_c == 2 && inited_c == 2, "both clients must complete initialize+initialized");
    CHECK(res_c == 2, "expected 2 thread/resume calls");
    CHECK(start_c == 1 && steer_c == 1 && strcmp(steer_id, "turn-live-1") == 0, "turn/start + turn/steer mismatch");
    CHECK(unsub_c == 1, "expected 1 thread/unsubscribe call");
}
#else
static void test_codex_shared_daemon_uds_ws(void) {
    /* Unix domain socket daemon transport is POSIX-only; Windows uses stdio://. */
}
#endif

/* ============================================================================
 * Test 2: Codex Tier 3 fcntl(F_GETLK) Writer-Lock Conflict Detection
 * ============================================================================ */

static void test_codex_writer_lock_conflict(void) {
    char dir_tmpl[256];
    char *dir = sync_make_tmpdir("relay_sync_lk", dir_tmpl);
    CHECK(dir != NULL, "mkdtemp lock dir failed");
    char locks_dir[512];
    snprintf(locks_dir, sizeof(locks_dir), "%s/thread-writer-locks", dir);
    CHECK(mkdir(locks_dir, 0700) == 0, "mkdir thread-writer-locks failed");
    char lock_file[768];
    snprintf(lock_file, sizeof(lock_file), "%s/th-locked-1.lock", locks_dir);
    CHECK(write_text_file(lock_file, ""), "create lock file failed");

    /* Unlocked initially */
    CodexLockInfo info;
    memset(&info, 0, sizeof(info));
    CHECK(!codex_check_writer_lock(dir, "th-locked-1", NULL, &info), "unlocked file reported locked");

    int ready_pipe[2], release_pipe[2];
    CHECK(pipe(ready_pipe) == 0 && pipe(release_pipe) == 0, "pipe failed");

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, release_pipe[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, ready_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, ready_pipe[0]);
    posix_spawn_file_actions_addclose(&fa, ready_pipe[1]);
    posix_spawn_file_actions_addclose(&fa, release_pipe[0]);
    posix_spawn_file_actions_addclose(&fa, release_pipe[1]);

    char *cargv[4];
    cargv[0] = (char *)g_self_exe;
    cargv[1] = (char *)"--hold-lock";
    cargv[2] = lock_file;
    cargv[3] = NULL;
    pid_t child = -1;
    int sp_rc = posix_spawn(&child, g_self_exe, &fa, NULL, cargv, environ);
    posix_spawn_file_actions_destroy(&fa);
    CHECK(sp_rc == 0 && child > 0, "posix_spawn --hold-lock failed");

    close(ready_pipe[1]);
    close(release_pipe[0]);
    char ready_byte = 0;
    ssize_t r = read(ready_pipe[0], &ready_byte, 1);
    close(ready_pipe[0]);
    CHECK(r == 1 && ready_byte == '1', "lock holder child did not signal ready");

    /* Must detect conflict held by child PID */
    memset(&info, 0, sizeof(info));
    bool is_locked = codex_check_writer_lock(dir, "th-locked-1", NULL, &info);
    char go = 'x';
    ssize_t w = write(release_pipe[1], &go, 1);
    (void)w;
    close(release_pipe[1]);
    int wstatus = 0;
    (void)waitpid(child, &wstatus, 0);

    CHECK(is_locked && info.locked, "codex_check_writer_lock missed active writer lock");
#ifndef _WIN32
    CHECK(info.owner_pid == child, "lock owner_pid mismatch vs forked lock holder");
#endif

    /* Unlocked again after child exits */
    memset(&info, 0, sizeof(info));
    CHECK(!codex_check_writer_lock(dir, "th-locked-1", NULL, &info), "lock remained reported after child exit");

    unlink(lock_file);
    rmdir(locks_dir);
    rmdir(dir);
}

/* ============================================================================
 * Tests 3-5: Antigravity Discovery, Split-Chunk Connect-RPC, Redaction, Restart
 * ============================================================================ */

static int bind_loopback_ephemeral(uint16_t *out_port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }
    socklen_t slen = sizeof(sa);
    if (getsockname(fd, (struct sockaddr *)&sa, &slen) != 0) {
        close(fd);
        return -1;
    }
    *out_port = ntohs(sa.sin_port);
    return fd;
}

typedef struct MockAgyServer {
    int listen_fd;
    uint16_t port;
    atomic_bool stop;
    char expected_csrf[128];
    char conv_id[64];
    pthread_mutex_t mu;
    int send_calls;
    char last_send_cascade[64];
    char last_send_text[128];
    pthread_t th;
} MockAgyServer;

static void send_chunked_bytewise(int fd, const uint8_t *data, size_t len, size_t chunk_step) {
    size_t pos = 0;
    while (pos < len) {
        size_t take = (len - pos < chunk_step) ? (len - pos) : chunk_step;
        char chdr[32];
        int n = snprintf(chdr, sizeof(chdr), "%zx\r\n", take);
        (void)write_all_fd(fd, chdr, (size_t)n);
        /* Split even inside a single chunk to exercise arbitrary TCP segmentation */
        for (size_t i = 0; i < take; i++) {
            (void)write_all_fd(fd, data + pos + i, 1);
        }
        (void)write_all_fd(fd, "\r\n", 2);
        pos += take;
    }
    (void)write_all_fd(fd, "0\r\n\r\n", 5);
}

static void *mock_agy_server_main(void *arg) {
    MockAgyServer *srv = (MockAgyServer *)arg;
    while (!atomic_load(&srv->stop)) {
        struct pollfd pfd;
        pfd.fd = srv->listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, 50) <= 0) continue;
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) continue;

        /* Read HTTP request headers + body */
        char req[16384];
        size_t rlen = 0;
        size_t hdr_end = 0;
        size_t clen = 0;
        while (rlen + 1 < sizeof(req)) {
            ssize_t n = recv(cfd, req + rlen, 1, 0);
            if (n <= 0) break;
            rlen += (size_t)n;
            req[rlen] = '\0';
            if (hdr_end == 0 && rlen >= 4 && strcmp(req + rlen - 4, "\r\n\r\n") == 0) {
                hdr_end = rlen;
                const char *cl = strstr(req, "Content-Length:");
                if (!cl) cl = strstr(req, "content-length:");
                if (cl) clen = (size_t)strtoull(cl + 15, NULL, 10);
                if (clen == 0) break;
            } else if (hdr_end > 0 && rlen - hdr_end >= clen) {
                break;
            }
        }
        if (hdr_end == 0) {
            close(cfd);
            continue;
        }
        const char *body = req + hdr_end;

        if (strstr(req, "StreamAgentStateUpdates") != NULL) {
            const char *h =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/connect+json\r\n"
                "Transfer-Encoding: chunked\r\n"
                "Connection: close\r\n\r\n";
            (void)write_all_fd(cfd, h, strlen(h));

            const char *msg1 = "{\"update\":{\"conversationId\":\"conv-split\",\"status\":\"CASCADE_RUN_STATUS_IDLE\"}}";
            const char *msg2 = "{}";
            uint32_t l1 = (uint32_t)strlen(msg1);
            uint32_t l2 = (uint32_t)strlen(msg2);
            size_t total = 5u + l1 + 5u + l2;
            uint8_t *env = (uint8_t *)malloc(total);
            env[0] = 0x00u;
            env[1] = (uint8_t)((l1 >> 24) & 0xFFu);
            env[2] = (uint8_t)((l1 >> 16) & 0xFFu);
            env[3] = (uint8_t)((l1 >> 8) & 0xFFu);
            env[4] = (uint8_t)(l1 & 0xFFu);
            memcpy(env + 5, msg1, l1);
            size_t off2 = 5u + l1;
            env[off2] = 0x02u;
            env[off2 + 1] = (uint8_t)((l2 >> 24) & 0xFFu);
            env[off2 + 2] = (uint8_t)((l2 >> 16) & 0xFFu);
            env[off2 + 3] = (uint8_t)((l2 >> 8) & 0xFFu);
            env[off2 + 4] = (uint8_t)(l2 & 0xFFu);
            memcpy(env + off2 + 5, msg2, l2);
            send_chunked_bytewise(cfd, env, total, 3);
            free(env);
        } else if (strstr(req, "SendUserCascadeMessage") != NULL) {
            yyjson_doc *bdoc = yyjson_read(body, rlen - hdr_end, 0);
            if (bdoc) {
                yyjson_val *br = yyjson_doc_get_root(bdoc);
                const char *cid = yyjson_get_str(yyjson_obj_get(br, "cascadeId"));
                yyjson_val *items = yyjson_obj_get(br, "items");
                const char *txt = (items && yyjson_is_arr(items) && yyjson_arr_size(items) > 0)
                    ? yyjson_get_str(yyjson_obj_get(yyjson_arr_get(items, 0), "text"))
                    : NULL;
                pthread_mutex_lock(&srv->mu);
                srv->send_calls++;
                if (cid) snprintf(srv->last_send_cascade, sizeof(srv->last_send_cascade), "%s", cid);
                if (txt) snprintf(srv->last_send_text, sizeof(srv->last_send_text), "%s", txt);
                pthread_mutex_unlock(&srv->mu);
                yyjson_doc_free(bdoc);
            }
            const char *ok = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}";
            (void)write_all_fd(cfd, ok, strlen(ok));
        } else if (strstr(req, "TestSecretLeak") != NULL) {
            char err_body[256];
            int eb = snprintf(err_body, sizeof(err_body),
                              "{\"code\":\"internal\",\"message\":\"echoed secret %s here\"}",
                              srv->expected_csrf);
            char resp_buf[512];
            int rn = snprintf(resp_buf, sizeof(resp_buf),
                              "HTTP/1.1 500 Internal Server Error\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
                              eb, err_body);
            (void)write_all_fd(cfd, resp_buf, (size_t)rn);
        } else if (strstr(req, "GetAllCascadeTrajectories") != NULL) {
            char jbody[512];
            int jb = snprintf(jbody, sizeof(jbody),
                              "{\"trajectorySummaries\":{\"%s\":{\"summary\":\"Mock Conv %s\",\"stepCount\":2,\"status\":\"CASCADE_RUN_STATUS_IDLE\",\"lastModifiedTime\":\"2026-12-28T03:00:00Z\"}}}",
                              srv->conv_id, srv->conv_id);
            char resp_buf[1024];
            int rn = snprintf(resp_buf, sizeof(resp_buf),
                              "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
                              jb, jbody);
            (void)write_all_fd(cfd, resp_buf, (size_t)rn);
        } else if (strstr(req, "ListConversations") != NULL) {
            const char *ok = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 19\r\nConnection: close\r\n\r\n{\"conversations\":[]}";
            (void)write_all_fd(cfd, ok, strlen(ok));
        } else {
            const char *ok = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}";
            (void)write_all_fd(cfd, ok, strlen(ok));
        }
        close(cfd);
    }
    return NULL;
}

typedef struct StreamObs {
    int msg_frames;
    int end_frames;
    char last_conv_id[64];
} StreamObs;

static bool on_agy_test_frame(void *ctx, uint8_t flags, const char *json_payload, size_t json_len) {
    StreamObs *o = (StreamObs *)ctx;
    if (flags == AGY_FRAME_IDLE_TICK) return true;
    if (flags == 0 && json_payload && json_len > 0) {
        o->msg_frames++;
        yyjson_doc *d = yyjson_read(json_payload, json_len, 0);
        if (d) {
            yyjson_val *u = yyjson_obj_get(yyjson_doc_get_root(d), "update");
            const char *cid = u ? yyjson_get_str(yyjson_obj_get(u, "conversationId")) : NULL;
            if (cid) snprintf(o->last_conv_id, sizeof(o->last_conv_id), "%s", cid);
            yyjson_doc_free(d);
        }
    } else if (flags == 2) {
        o->end_frames++;
    }
    return true;
}

static void test_antigravity_connect_rpc_and_discovery(void) {
    char dir_tmpl[256];
    char *dir = sync_make_tmpdir("relay_sync_agy", dir_tmpl);
    CHECK(dir != NULL, "mkdtemp agy failed");

    /* Start two real loopback TCP listeners: cli on port_cli, hub on port_hub */
    uint16_t port_cli = 0, port_hub = 0;
    int fd_cli = bind_loopback_ephemeral(&port_cli);
    int fd_hub = bind_loopback_ephemeral(&port_hub);
    CHECK(fd_cli >= 0 && fd_hub >= 0, "ephemeral TCP bind failed");

    MockAgyServer srv;
    memset(&srv, 0, sizeof(srv));
    srv.listen_fd = fd_hub;
    srv.port = port_hub;
    atomic_init(&srv.stop, false);
    snprintf(srv.expected_csrf, sizeof(srv.expected_csrf), "SECRET_CSRF_TOKEN_DO_NOT_LEAK_9911");
    snprintf(srv.conv_id, sizeof(srv.conv_id), "conv-hub-1");
    pthread_mutex_init(&srv.mu, NULL);
    CHECK(pthread_create(&srv.th, NULL, mock_agy_server_main, &srv) == 0, "mock agy thread failed");

    char f_stale[512], f_cli[512], f_hub[512], jbuf[512];
    snprintf(f_stale, sizeof(f_stale), "%s/hub_stale.json", dir);
    snprintf(f_cli, sizeof(f_cli), "%s/cli_live.json", dir);
    snprintf(f_hub, sizeof(f_hub), "%s/hub_live.json", dir);

    /* Stale PID file with higher version MUST be rejected */
    snprintf(jbuf, sizeof(jbuf),
             "{\"pid\":999999,\"httpPort\":%u,\"lsVersion\":\"9.9.9\",\"csrfToken\":\"stale\",\"subclientType\":\"hub\"}",
             (unsigned)port_hub);
    CHECK(write_text_file(f_stale, jbuf), "write stale json failed");

    snprintf(jbuf, sizeof(jbuf),
             "{\"pid\":%d,\"httpPort\":%u,\"lsVersion\":\"2.43.1\",\"csrfToken\":\"cli_tok\",\"subclientType\":\"cli\"}",
             (int)getpid(), (unsigned)port_cli);
    CHECK(write_text_file(f_cli, jbuf), "write cli json failed");

    snprintf(jbuf, sizeof(jbuf),
             "{\"pid\":%d,\"httpPort\":%u,\"lsVersion\":\"2.43.1\",\"csrfToken\":\"%s\",\"subclientType\":\"hub\"}",
             (int)getpid(), (unsigned)port_hub, srv.expected_csrf);
    CHECK(write_text_file(f_hub, jbuf), "write hub json failed");

    /* 1. Discovery must rank live hub ahead of live cli and ignore stale PID */
    AgyDaemonInfo info;
    memset(&info, 0, sizeof(info));
    CHECK(agy_discover_daemon_dir(dir, 500, &info), "agy_discover_daemon_dir failed");
    CHECK(info.http_port == port_hub, "discovery did not rank live hub over cli");
    CHECK(strcmp(info.subclient_type, "hub") == 0, "subclient_type must be hub");
    CHECK(info.csrf_token != NULL && strcmp(info.csrf_token, srv.expected_csrf) == 0, "csrf_token mismatch");

    /* 2. Streaming Connect-RPC across 1-byte split chunked writes */
    StreamObs sobs;
    memset(&sobs, 0, sizeof(sobs));
    int http_st = 0;
    char err_buf[256];
    err_buf[0] = '\0';
    atomic_bool stop_f = false;
    const char *sreq = "{\"conversationId\":\"conv-split\",\"subscriberId\":\"test-1\"}";
    RelayStatus st = agy_rpc_stream(&info, AGY_SVC_LS, "StreamAgentStateUpdates", AGY_HDR_LS_CSRF,
                                    sreq, strlen(sreq), 2000, -1, &stop_f,
                                    on_agy_test_frame, &sobs, &http_st, err_buf, sizeof(err_buf));
    CHECK(st == STATUS_OK && http_st == 200, "agy_rpc_stream failed");
    CHECK(sobs.msg_frames == 1 && sobs.end_frames == 1, "split-chunk Connect envelope counts wrong");
    CHECK(strcmp(sobs.last_conv_id, "conv-split") == 0, "streamed conversationId mismatch");

    /* 3. SendUserCascadeMessage payload shape + unary RPC */
    size_t plen = 0;
    char *payload = agy_build_send_payload("conv-hub-1", "steer live now", NULL, 0, NULL, 0, dir, NULL, NULL, &plen);
    CHECK(payload != NULL && plen > 0, "agy_build_send_payload failed");
    AgyRpcResponse uresp;
    memset(&uresp, 0, sizeof(uresp));
    st = agy_rpc_unary(&info, AGY_SVC_LS, "SendUserCascadeMessage", AGY_HDR_LS_CSRF,
                          payload, plen, 2000, -1, &stop_f, &uresp);
    free(payload);
    CHECK(st == STATUS_OK && uresp.http_status == 200, "SendUserCascadeMessage unary RPC failed");
    agy_rpc_response_free(&uresp);

    pthread_mutex_lock(&srv.mu);
    int scalls = srv.send_calls;
    char scid[64], stxt[128];
    snprintf(scid, sizeof(scid), "%s", srv.last_send_cascade);
    snprintf(stxt, sizeof(stxt), "%s", srv.last_send_text);
    pthread_mutex_unlock(&srv.mu);
    CHECK(scalls == 1 && strcmp(scid, "conv-hub-1") == 0 && strcmp(stxt, "steer live now") == 0,
          "SendUserCascadeMessage server-received payload mismatch");

    /* 3b. Image + non-image file attachments (inlineData, displayName, no data/uri, ContextScopeItem, fail-loud) */
    {
        char relay_dir[512], up_dir[512];
        snprintf(relay_dir, sizeof(relay_dir), "%s/.fastcontrol", dir);
        snprintf(up_dir, sizeof(up_dir), "%s/.fastcontrol/uploads", dir);
        CHECK(mkdir(relay_dir, 0700) == 0 && mkdir(up_dir, 0700) == 0, "mkdir uploads dir failed");

        char img_file[768], txt_file[768], wav_file[768], missing_img[768];
        snprintf(img_file, sizeof(img_file), "%s/11111111-2222-3333-4444-555555555555-photo.png", up_dir);
        snprintf(txt_file, sizeof(txt_file), "%s/aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee-notes.txt", up_dir);
        snprintf(wav_file, sizeof(wav_file), "%s/12345678-1234-4123-8123-123456789abc-my clip.wav", up_dir);
        snprintf(missing_img, sizeof(missing_img), "%s/99999999-9999-4999-8999-999999999999-missing.png", up_dir);

        static const uint8_t kPngBytes[16] = {
            0x89u, 'P', 'N', 'G', 0x0du, 0x0au, 0x1au, 0x0au,
            0x00u, 0x00u, 0x00u, 0x0du, 'I', 'H', 'D', 'R'
        };
        static const uint8_t kWavBytes[16] = {
            'R', 'I', 'F', 'F', 0x24u, 0x00u, 0x00u, 0x00u,
            'W', 'A', 'V', 'E', 'f', 'm', 't', ' '
        };
        FILE *fp_img = fopen(img_file, "wb");
        CHECK(fp_img != NULL && fwrite(kPngBytes, 1u, sizeof(kPngBytes), fp_img) == sizeof(kPngBytes), "write png failed");
        fclose(fp_img);
        CHECK(write_text_file(txt_file, "hello attachment\n"), "write txt failed");
        FILE *fp_wav = fopen(wav_file, "wb");
        CHECK(fp_wav != NULL && fwrite(kWavBytes, 1u, sizeof(kWavBytes), fp_wav) == sizeof(kWavBytes), "write wav failed");
        fclose(fp_wav);

        /* Missing image must fail loudly (return NULL), never silently send 0-image message */
        const char *bad_imgs[1] = { missing_img };
        size_t bad_len = 0u;
        char *bad_payload = agy_build_send_payload("conv-hub-1", "test", bad_imgs, 1u, NULL, 0u, dir, NULL, NULL, &bad_len);
        CHECK(bad_payload == NULL, "missing image must return NULL from agy_build_send_payload");

        const char *good_imgs[1] = { img_file };
        const char *good_files[2] = { txt_file, wav_file };
        size_t mlen = 0u;
        char *mpayload = agy_build_send_payload(
            "conv-hub-1", "check these", good_imgs, 1u, good_files, 2u,
            dir, "MODEL_TEST", "full-access", &mlen
        );
        CHECK(mpayload != NULL && mlen > 0u, "agy_build_send_payload with media+files failed");

        yyjson_doc *mdoc = yyjson_read(mpayload, mlen, 0);
        free(mpayload);
        CHECK(mdoc != NULL, "media payload invalid JSON");
        yyjson_val *mroot = yyjson_doc_get_root(mdoc);
        yyjson_val *media_arr = yyjson_obj_get(mroot, "media");
        yyjson_val *items_arr = yyjson_obj_get(mroot, "items");
        CHECK(yyjson_is_arr(media_arr) && yyjson_arr_size(media_arr) == 3u, "expected 3 media entries");
        CHECK(yyjson_is_arr(items_arr) && yyjson_arr_size(items_arr) == 3u, "expected 1 text + 2 file ContextScopeItems");

        /* Every media entry must use inlineData + displayName + description, NEVER data or uri */
        for (size_t mi = 0u; mi < 3u; mi++) {
            yyjson_val *mv = yyjson_arr_get(media_arr, mi);
            CHECK(yyjson_is_str(yyjson_obj_get(mv, "inlineData")) &&
                  yyjson_get_len(yyjson_obj_get(mv, "inlineData")) > 0u,
                  "media entry missing inlineData");
            CHECK(yyjson_obj_get(mv, "data") == NULL, "media entry must NOT contain data");
            CHECK(yyjson_obj_get(mv, "uri") == NULL, "media entry must NOT contain uri");
            CHECK(yyjson_is_str(yyjson_obj_get(mv, "displayName")), "media entry missing displayName");
            CHECK(yyjson_is_str(yyjson_obj_get(mv, "description")), "media entry missing description");
        }
        yyjson_val *m0 = yyjson_arr_get(media_arr, 0u);
        yyjson_val *m1 = yyjson_arr_get(media_arr, 1u);
        yyjson_val *m2 = yyjson_arr_get(media_arr, 2u);
        CHECK(strcmp(yyjson_get_str(yyjson_obj_get(m0, "mimeType")), "image/png") == 0, "m0 mimeType mismatch");
        CHECK(strcmp(yyjson_get_str(yyjson_obj_get(m0, "displayName")), "photo.png") == 0, "m0 uuid prefix not stripped");
        CHECK(strcmp(yyjson_get_str(yyjson_obj_get(m1, "mimeType")), "text/plain") == 0, "m1 mimeType mismatch");
        CHECK(strcmp(yyjson_get_str(yyjson_obj_get(m1, "displayName")), "notes.txt") == 0, "m1 uuid prefix not stripped");
        CHECK(strcmp(yyjson_get_str(yyjson_obj_get(m2, "mimeType")), "audio/wav") == 0, "m2 mimeType mismatch");
        CHECK(strcmp(yyjson_get_str(yyjson_obj_get(m2, "displayName")), "my clip.wav") == 0, "m2 uuid prefix not stripped");

        /* ContextScopeItem file entries in items[1] and items[2] */
        yyjson_val *it1_uri = yyjson_obj_get(yyjson_obj_get(yyjson_obj_get(yyjson_arr_get(items_arr, 1u), "item"), "file"), "absoluteUri");
        yyjson_val *it2_uri = yyjson_obj_get(yyjson_obj_get(yyjson_obj_get(yyjson_arr_get(items_arr, 2u), "item"), "file"), "absoluteUri");
        CHECK(yyjson_is_str(it1_uri) && strncmp(yyjson_get_str(it1_uri), "file://", 7u) == 0 &&
              strstr(yyjson_get_str(it1_uri), "notes.txt") != NULL, "items[1] file absoluteUri mismatch");
        CHECK(yyjson_is_str(it2_uri) && strncmp(yyjson_get_str(it2_uri), "file://", 7u) == 0 &&
              strstr(yyjson_get_str(it2_uri), "my%20clip.wav") != NULL, "items[2] space not URL-encoded");

        /* cascadeConfig permissionMode + requestedModel check */
        yyjson_val *pcfg = yyjson_obj_get(yyjson_obj_get(mroot, "cascadeConfig"), "plannerConfig");
        yyjson_val *pol = yyjson_obj_get(
            yyjson_obj_get(yyjson_obj_get(yyjson_obj_get(pcfg, "toolConfig"), "runCommand"), "autoCommandConfig"),
            "autoExecutionPolicy"
        );
        CHECK(yyjson_is_str(pol) && strcmp(yyjson_get_str(pol), "CASCADE_COMMANDS_AUTO_EXECUTION_EAGER") == 0,
              "full-access autoExecutionPolicy mismatch");
        yyjson_doc_free(mdoc);

        unlink(img_file);
        unlink(txt_file);
        unlink(wav_file);
        rmdir(up_dir);
        rmdir(relay_dir);
    }

    /* 4. Secret redaction: even if server echoes csrfToken in HTTP 500 body, err_msg must redact it */
    memset(&uresp, 0, sizeof(uresp));
    (void)agy_rpc_unary(&info, AGY_SVC_LS, "TestSecretLeak", AGY_HDR_LS_CSRF,
                           "{}", 2, 2000, -1, &stop_f, &uresp);
    CHECK(uresp.http_status == 500, "expected 500 from TestSecretLeak");
    CHECK(strstr(uresp.err_msg, srv.expected_csrf) == NULL, "SECURITY FAIL: csrfToken leaked into err_msg!");
    agy_rpc_response_free(&uresp);

    agy_daemon_info_clear(&info);
    CHECK(info.csrf_token == NULL, "agy_daemon_info_clear did not clear csrf_token");

    atomic_store(&srv.stop, true);
    pthread_join(srv.th, NULL);
    close(fd_hub);
    close(fd_cli);
    pthread_mutex_destroy(&srv.mu);
    unlink(f_stale);
    unlink(f_cli);
    unlink(f_hub);
    rmdir(dir);
}

typedef struct AgyClientSink {
    pthread_mutex_t mu;
    char last_threads_json[4096];
} AgyClientSink;

static void agy_sink_send(void *ws_ctx, const char *json, size_t len) {
    AgyClientSink *s = (AgyClientSink *)ws_ctx;
    if (strstr(json, "\"t\":\"threads\"") && strstr(json, "\"provider\":\"antigravity\"")) {
        pthread_mutex_lock(&s->mu);
        size_t copy = len < sizeof(s->last_threads_json) - 1 ? len : sizeof(s->last_threads_json) - 1;
        memcpy(s->last_threads_json, json, copy);
        s->last_threads_json[copy] = '\0';
        pthread_mutex_unlock(&s->mu);
    }
}

static void agy_sink_close(void *ws_ctx) { (void)ws_ctx; }

static void test_antigravity_restart_rediscovery(void) {
    char dir_tmpl[256];
    char *dir = sync_make_tmpdir("relay_sync_agyr", dir_tmpl);
    CHECK(dir != NULL, "mkdtemp restart failed");

    uint16_t p1 = 0, p2 = 0;
    int fd1 = bind_loopback_ephemeral(&p1);
    CHECK(fd1 >= 0, "bind p1 failed");

    MockAgyServer s1;
    memset(&s1, 0, sizeof(s1));
    s1.listen_fd = fd1;
    s1.port = p1;
    atomic_init(&s1.stop, false);
    snprintf(s1.expected_csrf, sizeof(s1.expected_csrf), "tok-gen-1");
    snprintf(s1.conv_id, sizeof(s1.conv_id), "conv-before-restart");
    pthread_mutex_init(&s1.mu, NULL);
    CHECK(pthread_create(&s1.th, NULL, mock_agy_server_main, &s1) == 0, "s1 thread failed");

    char f1[512], f2[512], jbuf[512];
    snprintf(f1, sizeof(f1), "%s/hub_%u.json", dir, (unsigned)p1);
    snprintf(jbuf, sizeof(jbuf),
             "{\"pid\":%d,\"httpPort\":%u,\"lsVersion\":\"2.43.1\",\"csrfToken\":\"tok-gen-1\",\"subclientType\":\"hub\"}",
             (int)getpid(), (unsigned)p1);
    CHECK(write_text_file(f1, jbuf), "write f1 failed");

    RelayConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = 8798;
    snprintf(cfg.bind_spec, sizeof(cfg.bind_spec), "127.0.0.1");
    snprintf(cfg.home_dir, sizeof(cfg.home_dir), "%s", dir);
    snprintf(cfg.host_name, sizeof(cfg.host_name), "sync-test");
    snprintf(cfg.token, sizeof(cfg.token), "0123456789abcdef0123456789abcdef");

    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed");
    AntigravityManager *ag = hub_antigravity(hub);
    CHECK(ag != NULL, "hub_antigravity NULL");
    antigravity_set_daemon_dir(ag, dir);
    antigravity_start(ag);

    AgyClientSink sink;
    memset(&sink, 0, sizeof(sink));
    pthread_mutex_init(&sink.mu, NULL);
    Client *client = hub_client_attach(hub, &sink, agy_sink_send, agy_sink_close, false);
    CHECK(client != NULL, "attach failed");

    bool saw_before = false;
    for (int i = 0; i < 40; i++) {
        antigravity_send_threads(ag, client);
        usleep(50000);
        pthread_mutex_lock(&sink.mu);
        if (strstr(sink.last_threads_json, "conv-before-restart") != NULL) saw_before = true;
        pthread_mutex_unlock(&sink.mu);
        if (saw_before) break;
    }
    CHECK(saw_before, "manager did not discover initial mock Hub LS port P1");

    /* Simulate Antigravity.app restart: kill s1, remove f1, start s2 on new port P2 */
    atomic_store(&s1.stop, true);
    pthread_join(s1.th, NULL);
    close(fd1);
    pthread_mutex_destroy(&s1.mu);
    unlink(f1);

    int fd2 = bind_loopback_ephemeral(&p2);
    CHECK(fd2 >= 0, "bind p2 failed");
    MockAgyServer s2;
    memset(&s2, 0, sizeof(s2));
    s2.listen_fd = fd2;
    s2.port = p2;
    atomic_init(&s2.stop, false);
    snprintf(s2.expected_csrf, sizeof(s2.expected_csrf), "tok-gen-2");
    snprintf(s2.conv_id, sizeof(s2.conv_id), "conv-after-restart");
    pthread_mutex_init(&s2.mu, NULL);
    CHECK(pthread_create(&s2.th, NULL, mock_agy_server_main, &s2) == 0, "s2 thread failed");

    snprintf(f2, sizeof(f2), "%s/hub_%u.json", dir, (unsigned)p2);
    snprintf(jbuf, sizeof(jbuf),
             "{\"pid\":%d,\"httpPort\":%u,\"lsVersion\":\"2.43.2\",\"csrfToken\":\"tok-gen-2\",\"subclientType\":\"hub\"}",
             (int)getpid(), (unsigned)p2);
    CHECK(write_text_file(f2, jbuf), "write f2 failed");

    bool saw_after = false;
    for (int i = 0; i < 60; i++) {
        antigravity_send_threads(ag, client);
        usleep(100000);
        pthread_mutex_lock(&sink.mu);
        if (strstr(sink.last_threads_json, "conv-after-restart") != NULL) saw_after = true;
        pthread_mutex_unlock(&sink.mu);
        if (saw_after) break;
    }

    hub_client_detach(hub, client);
    antigravity_stop(ag);
    hub_destroy(hub);
    pthread_mutex_destroy(&sink.mu);

    atomic_store(&s2.stop, true);
    pthread_join(s2.th, NULL);
    close(fd2);
    pthread_mutex_destroy(&s2.mu);
    unlink(f2);
    rmdir(dir);

    CHECK(saw_after, "manager did not re-discover new Hub LS port P2 after simulated restart");
}

/* ============================================================================
 * Test 6: Claude Code Native Registry & Single-Writer Handoff Policy
 * ============================================================================ */

static void test_claude_native_registry_and_handoff(void) {
    char dir_tmpl[256];
    char *dir = sync_make_tmpdir("relay_sync_cl", dir_tmpl);
    CHECK(dir != NULL, "mkdtemp claude sessions failed");

    /* Spawn a real live child process via posix_spawn (safe under macOS leaks/TSan) */
    int pfd[2];
    CHECK(pipe(pfd) == 0, "pipe failed");
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pfd[0], STDIN_FILENO);
    posix_spawn_file_actions_addclose(&fa, pfd[0]);
    posix_spawn_file_actions_addclose(&fa, pfd[1]);
    char *cargv[3];
    cargv[0] = (char *)g_self_exe;
    cargv[1] = (char *)"--wait-eof";
    cargv[2] = NULL;
    pid_t child = -1;
    int sp_rc = posix_spawn(&child, g_self_exe, &fa, NULL, cargv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[0]);
    CHECK(sp_rc == 0 && child > 0, "posix_spawn --wait-eof failed");

    int64_t child_start_sec = 0;
    char child_comm[64];
    child_comm[0] = '\0';
    CHECK(claude_pid_info(child, &child_start_sec, child_comm, sizeof(child_comm)), "claude_pid_info failed on live child");
    CHECK(child_start_sec > 1700000000LL, "child_start_sec invalid");

    /* 1. Valid live claude-desktop idle session record */
    char f_live[512], f_key[512], f_recycled[512], f_dead[512], jbuf[1024];
    snprintf(f_live, sizeof(f_live), "%s/%d.json", dir, (int)child);
    snprintf(jbuf, sizeof(jbuf),
             "{\"pid\":%d,\"sessionId\":\"11111111-1111-4111-8111-111111111111\","
             "\"cwd\":\"/tmp/proj\",\"entrypoint\":\"claude-desktop\",\"status\":\"idle\","
             "\"procStart\":\"%lld\",\"startedAt\":%lld}",
             (int)child, (long long)child_start_sec, (long long)(child_start_sec * 1000LL));
    CHECK(write_text_file(f_live, jbuf), "write live session json failed");

    /* 2. Companion .key file marked chmod 0000 (must NEVER be opened or read!) */
    snprintf(f_key, sizeof(f_key), "%s/%d.key", dir, (int)child);
    CHECK(write_text_file(f_key, "FORBIDDEN_SECRET_KEY"), "write .key failed");
    CHECK(chmod(f_key, 0000) == 0, "chmod 0000 .key failed");

    /* 3. Recycled PID record (live getpid(), but procStart decades off -> must be rejected!) */
    snprintf(f_recycled, sizeof(f_recycled), "%s/%d.json", dir, (int)getpid());
    snprintf(jbuf, sizeof(jbuf),
             "{\"pid\":%d,\"sessionId\":\"22222222-2222-4222-8222-222222222222\","
             "\"cwd\":\"/tmp/proj\",\"entrypoint\":\"claude-desktop\",\"status\":\"idle\","
             "\"procStart\":\"1000000000\",\"startedAt\":1000000000000}",
             (int)getpid());
    CHECK(write_text_file(f_recycled, jbuf), "write recycled session json failed");

    /* 4. Dead PID record -> must be rejected */
    snprintf(f_dead, sizeof(f_dead), "%s/999998.json", dir);
    snprintf(jbuf, sizeof(jbuf),
             "{\"pid\":999998,\"sessionId\":\"33333333-3333-4333-8333-333333333333\","
             "\"cwd\":\"/tmp/proj\",\"entrypoint\":\"claude-desktop\",\"status\":\"idle\","
             "\"procStart\":\"%lld\",\"startedAt\":%lld}",
             (long long)child_start_sec, (long long)(child_start_sec * 1000LL));
    CHECK(write_text_file(f_dead, jbuf), "write dead session json failed");

    ClaudeRegistry reg;
    memset(&reg, 0, sizeof(reg));
    CHECK(claude_registry_scan_dir(dir, true, &reg), "claude_registry_scan_dir failed");

    const ClaudeOwner *o_live = claude_registry_find(&reg, "11111111-1111-4111-8111-111111111111");
    const ClaudeOwner *o_recycled = claude_registry_find(&reg, "22222222-2222-4222-8222-222222222222");
    const ClaudeOwner *o_dead = claude_registry_find(&reg, "33333333-3333-4333-8333-333333333333");
    CHECK(o_live != NULL && o_live->kind == CLAUDE_OWNER_INTERACTIVE && o_live->pid == child,
          "live claude-desktop session not discovered");
    CHECK(o_recycled == NULL, "recycled PID session must be rejected via sysctl procStart");
    CHECK(o_dead == NULL, "dead PID session must be rejected");

    /* Merge background agents JSON and verify single-writer handoff policy matrix */
    const char *agents_json =
        "["
        "  {\"kind\":\"background\",\"id\":\"bg01idle\",\"sessionId\":\"44444444-4444-4444-8444-444444444444\",\"cwd\":\"/tmp\",\"state\":\"idle\"},"
        "  {\"kind\":\"background\",\"id\":\"bg02busy\",\"sessionId\":\"55555555-5555-4555-8555-555555555555\",\"cwd\":\"/tmp\",\"state\":\"running\"}"
        "]";
    claude_registry_merge_agents_json(&reg, agents_json, strlen(agents_json));

    /* Re-lookup after merge in case reg.owners was reallocated */
    o_live = claude_registry_find(&reg, "11111111-1111-4111-8111-111111111111");
    const ClaudeOwner *o_bg_idle = claude_registry_find(&reg, "44444444-4444-4444-8444-444444444444");
    const ClaudeOwner *o_bg_busy = claude_registry_find(&reg, "55555555-5555-4555-8555-555555555555");
    CHECK(o_live != NULL && o_bg_idle != NULL && o_bg_idle->kind == CLAUDE_OWNER_BG, "bg idle agent missing");
    CHECK(o_bg_busy != NULL && o_bg_busy->kind == CLAUDE_OWNER_BG, "bg running agent missing");

    /* Handoff decision checks */
    CHECK(claude_decide_handoff(NULL, false) == CLAUDE_HANDOFF_PROCEED, "unowned must proceed");
    CHECK(claude_decide_handoff(o_live, false) == CLAUDE_HANDOFF_STOP_DESKTOP_CHILD,
          "idle claude-desktop must auto-handoff");
    CHECK(claude_decide_handoff(o_bg_idle, false) == CLAUDE_HANDOFF_STOP_BG,
          "idle bg agent must auto-handoff");
    CHECK(claude_decide_handoff(o_bg_busy, false) == CLAUDE_HANDOFF_OWNER_BUSY,
          "running bg agent without takeover must return OWNER_BUSY");
    CHECK(claude_decide_handoff(o_bg_busy, true) == CLAUDE_HANDOFF_STOP_BG,
          "running bg agent with takeover=true must stop bg agent");

    /* Terminal CLI owner (not claude-desktop) must NEVER be silently killed without takeover */
    ClaudeOwner cli_owner;
    memset(&cli_owner, 0, sizeof(cli_owner));
    cli_owner.kind = CLAUDE_OWNER_INTERACTIVE;
    snprintf(cli_owner.entrypoint, sizeof(cli_owner.entrypoint), "cli");
    snprintf(cli_owner.status, sizeof(cli_owner.status), "idle");
    cli_owner.pid = child;
    CHECK(claude_decide_handoff(&cli_owner, false) == CLAUDE_HANDOFF_OWNER_BUSY,
          "terminal CLI owner must require explicit takeover");
    CHECK(claude_decide_handoff(&cli_owner, true) == CLAUDE_HANDOFF_FORCE_TAKEOVER,
          "terminal CLI owner with takeover=true must return FORCE_TAKEOVER");

    /* Active background helpers must block silent auto-handoff even when status == "idle" */
    ClaudeOwner desktop_helpers = *o_live;
    desktop_helpers.has_active_helpers = true;
    CHECK(claude_decide_handoff(&desktop_helpers, false) == CLAUDE_HANDOFF_OWNER_BUSY,
          "idle claude-desktop with active helpers must require explicit takeover");
    CHECK(claude_decide_handoff(&desktop_helpers, true) == CLAUDE_HANDOFF_FORCE_TAKEOVER,
          "idle claude-desktop with active helpers and takeover=true must return FORCE_TAKEOVER");

    ClaudeOwner bg_helpers = *o_bg_idle;
    bg_helpers.has_active_helpers = true;
    CHECK(claude_decide_handoff(&bg_helpers, false) == CLAUDE_HANDOFF_OWNER_BUSY,
          "idle bg agent with active helpers must require explicit takeover");
    CHECK(claude_decide_handoff(&bg_helpers, true) == CLAUDE_HANDOFF_STOP_BG,
          "idle bg agent with active helpers and takeover=true must stop bg agent");

    /* Disk subagent helper detection: finished vs in-flight */
    char sess_jsonl[512], sess_dir[512], sub_dir[512], agent_file[512];
    snprintf(sess_jsonl, sizeof(sess_jsonl), "%s/sess-helpers.jsonl", dir);
    snprintf(sess_dir, sizeof(sess_dir), "%s/sess-helpers", dir);
    snprintf(sub_dir, sizeof(sub_dir), "%s/sess-helpers/subagents", dir);
    snprintf(agent_file, sizeof(agent_file), "%s/agent-helper01.jsonl", sub_dir);
    CHECK(write_text_file(sess_jsonl, "{\"type\":\"user\"}\n"), "write sess_jsonl failed");
    CHECK(!claude_session_has_active_helpers(sess_jsonl, child_start_sec - 5, 0),
          "session without subagents dir must report no active helpers");
    CHECK(mkdir(sess_dir, 0700) == 0 && mkdir(sub_dir, 0700) == 0, "mkdir subagents failed");
    CHECK(write_text_file(
              agent_file,
              "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"stop_reason\":\"end_turn\",\"content\":[{\"type\":\"text\",\"text\":\"done\"}]}}\n"),
          "write finished subagent failed");
    CHECK(!claude_session_has_active_helpers(sess_jsonl, child_start_sec - 5, 0),
          "finished subagent with end_turn must not report active helpers");
    CHECK(write_text_file(
              agent_file,
              "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"tool_use\",\"id\":\"toolu_1\",\"name\":\"Bash\",\"input\":{\"command\":\"ls\"}}]}}\n"
              "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"toolu_1\",\"content\":\"ok\"}]}}\n"),
          "write active subagent failed");
    CHECK(claude_session_has_active_helpers(sess_jsonl, child_start_sec - 5, 0),
          "in-flight subagent without end_turn must report active helpers");
    unlink(agent_file);
    rmdir(sub_dir);
    rmdir(sess_dir);
    unlink(sess_jsonl);

    /* PID safety checks */
    CHECK(!claude_pid_safe_to_signal(0), "PID 0 must never be safe to signal");
    CHECK(!claude_pid_safe_to_signal(1), "PID 1 must never be safe to signal");
    CHECK(!claude_pid_safe_to_signal(-1), "PID -1 must never be safe to signal");

    /* Verify ct_apply_record deduplicates single-block assistant records lacking apiBlockIndex */
    {
        char dup_path[512];
        snprintf(dup_path, sizeof(dup_path), "%s/stream-dedup.jsonl", dir);
        const char *dup_jsonl =
            "{\"type\":\"user\",\"uuid\":\"u1\",\"timestamp\":\"2026-12-29T12:59:00.000Z\",\"message\":{\"role\":\"user\",\"content\":\"hello\"}}\n"
            "{\"type\":\"assistant\",\"uuid\":\"a1\",\"apiBlockIndex\":0,\"message\":{\"id\":\"msg_dup_1\",\"role\":\"assistant\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"checking\"}]}}\n"
            "{\"type\":\"assistant\",\"uuid\":\"a2\",\"apiBlockIndex\":1,\"message\":{\"id\":\"msg_dup_1\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"The session restarted and stopped helpers.\"}]}}\n"
            "{\"type\":\"assistant\",\"uuid\":\"a3\",\"message\":{\"id\":\"msg_dup_1\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"The session restarted and stopped helpers.\"}]}}\n";
        CHECK(write_text_file(dup_path, dup_jsonl), "write dup_jsonl failed");
        size_t tr_len = 0;
        char *tr_json = claude_transcript_parse_file_json(dup_path, 10, &tr_len);
        CHECK(tr_json != NULL && tr_len > 0, "claude_transcript_parse_file_json failed");
        const char *first_hit = strstr(tr_json, "The session restarted and stopped helpers.");
        CHECK(first_hit != NULL, "assistant text missing from transcript");
        CHECK(strstr(first_hit + 1, "The session restarted and stopped helpers.") == NULL,
              "single-block assistant without apiBlockIndex must not duplicate streamed text");
        CHECK(strstr(tr_json, "\"k\":\"reasoning\"") != NULL,
              "single-block assistant without apiBlockIndex must not clobber thinking block at :0");
        free(tr_json);
        unlink(dup_path);
    }

    /* Verify point-in-time turn fork (ct_fork_file_at) truncates cleanly after target turn */
    {
        extern bool ct_fork_file_at(const char *path, const char *source_id, const char *title,
                                    const char *up_to_turn_key,
                                    char out_child[37], char *err_buf, size_t err_cap);
        char multi_path[512];
        snprintf(multi_path, sizeof(multi_path), "%s/multi-turn-fork.jsonl", dir);
        const char *multi_jsonl =
            "{\"type\":\"user\",\"uuid\":\"turn-u1\",\"parentUuid\":null,\"timestamp\":\"2026-12-29T12:00:00.000Z\",\"message\":{\"role\":\"user\",\"content\":\"first question\"}}\n"
            "{\"type\":\"assistant\",\"uuid\":\"turn-a1\",\"parentUuid\":\"turn-u1\",\"timestamp\":\"2026-12-29T12:00:02.000Z\",\"message\":{\"id\":\"m1\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"first answer\"}]}}\n"
            "{\"type\":\"user\",\"uuid\":\"turn-u2\",\"parentUuid\":\"turn-a1\",\"timestamp\":\"2026-12-29T12:01:00.000Z\",\"message\":{\"role\":\"user\",\"content\":\"second question\"}}\n"
            "{\"type\":\"assistant\",\"uuid\":\"turn-a2\",\"parentUuid\":\"turn-u2\",\"timestamp\":\"2026-12-29T12:01:02.000Z\",\"message\":{\"id\":\"m2\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"second answer\"}]}}\n"
            "{\"type\":\"user\",\"uuid\":\"turn-u3\",\"parentUuid\":\"turn-a2\",\"timestamp\":\"2026-12-29T12:02:00.000Z\",\"message\":{\"role\":\"user\",\"content\":\"third question\"}}\n"
            "{\"type\":\"assistant\",\"uuid\":\"turn-a3\",\"parentUuid\":\"turn-u3\",\"timestamp\":\"2026-12-29T12:02:02.000Z\",\"message\":{\"id\":\"m3\",\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"third answer\"}]}}\n";
        CHECK(write_text_file(multi_path, multi_jsonl), "write multi_jsonl failed");

        char child1[37] = {0}, err1[256] = {0};
        CHECK(ct_fork_file_at(multi_path, "src-multi", "Multi (fork)", "turn-u1",
                              child1, err1, sizeof(err1)),
              "ct_fork_file_at(turn-u1) failed");
        char fork1_path[512];
        snprintf(fork1_path, sizeof(fork1_path), "%s/%s.jsonl", dir, child1);
        size_t f1_len = 0;
        char *f1_json = claude_transcript_parse_file_json(fork1_path, 10, &f1_len);
        CHECK(f1_json != NULL && f1_len > 0, "parse fork1 jsonl failed");
        CHECK(strstr(f1_json, "first question") != NULL && strstr(f1_json, "first answer") != NULL,
              "fork at turn 1 must preserve turn 1 content");
        CHECK(strstr(f1_json, "second question") == NULL && strstr(f1_json, "third answer") == NULL,
              "fork at turn 1 must exclude turns after turn 1");
        CHECK(strstr(f1_json, "\"parentId\":\"src-multi\"") != NULL,
              "fork at turn 1 must record forkedFrom source session");
        free(f1_json);
        unlink(fork1_path);

        char child_full[37] = {0}, err_full[256] = {0};
        CHECK(ct_fork_file_at(multi_path, "src-multi", "Multi Full (fork)", "turn-u3",
                              child_full, err_full, sizeof(err_full)),
              "ct_fork_file_at(turn-u3) failed");
        char fork3_path[512];
        snprintf(fork3_path, sizeof(fork3_path), "%s/%s.jsonl", dir, child_full);
        size_t f3_len = 0;
        char *f3_json = claude_transcript_parse_file_json(fork3_path, 10, &f3_len);
        CHECK(f3_json != NULL && f3_len > 0, "parse fork3 jsonl failed");
        CHECK(strstr(f3_json, "first answer") != NULL && strstr(f3_json, "third answer") != NULL,
              "fork at last turn must preserve all turns");
        free(f3_json);
        unlink(fork3_path);
        unlink(multi_path);
    }

    claude_registry_free(&reg);

    /* Release child process and clean up */
    close(pfd[1]);
    int st = 0;
    (void)waitpid(child, &st, 0);
    (void)chmod(f_key, 0600);
    unlink(f_live);
    unlink(f_key);
    unlink(f_recycled);
    unlink(f_dead);
    rmdir(dir);
}

extern bool agy_eval_completion_transition(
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
);
extern bool agy_stream_update_running_state(
    bool cur_running,
    const char *st_str,
    const char *ex_str,
    bool *out_changed
);
extern bool agy_should_expire_offline_pending(
    bool pending_complete,
    uint64_t idle_since_ms,
    uint64_t now_ms
);
extern bool claude_eval_completion_transition(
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
);
extern bool codex_eval_completion_transition(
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
);

static void test_completion_settle_and_busy_normalization(void) {
    /* 1. Antigravity stream frame: omitting status or UNSPECIFIED preserves running=true */
    bool changed = true;
    CHECK(agy_stream_update_running_state(true, "", "", &changed) == true && !changed,
          "partial frame without status must keep running=true");
    CHECK(agy_stream_update_running_state(true, "CASCADE_RUN_STATUS_UNSPECIFIED", "", &changed) == true && !changed,
          "UNSPECIFIED status must keep running=true");
    CHECK(agy_stream_update_running_state(true, "CASCADE_RUN_STATUS_IDLE", "", &changed) == false && changed,
          "explicit IDLE status must transition to false");
    CHECK(agy_stream_update_running_state(false, "", "CASCADE_RUN_STATUS_RUNNING", &changed) == true && changed,
          "explicit executableStatus RUNNING must transition to true");

    /* Offline pending_complete expiry: preserved across <30s RPC hiccups, expires at >=30s */
    CHECK(!agy_should_expire_offline_pending(false, 1000u, 50000u),
          "non-pending entry must never expire");
    CHECK(!agy_should_expire_offline_pending(true, 10000u, 39999u),
          "offline pending_complete must survive <30s transient RPC hiccup");
    CHECK(agy_should_expire_offline_pending(true, 10000u, 40000u),
          "offline pending_complete must expire at >=30s so hub dormancy re-engages");

    /* 2. Antigravity settle window: single dip + recovery absorbs flap without completed */
    bool nr = false, na = false, np = false, es = false, ec = false, ef = false, ea = false;
    uint64_t nis = 0u;
    uint32_t nip = 0u;
    CHECK(!agy_eval_completion_transition(true, true, false, false, 0u, 0u,
                                          false, false, false, 10000u,
                                          &nr, &na, &np, &nis, &nip, &es, &ec, &ef, &ea),
          "first idle poll must NOT emit completed");
    CHECK(!nr && np && nis == 10000u && nip == 1u && !ec && !ef && !ea,
          "first idle poll must enter pending_complete");
    /* Poll 2 at +3000ms: still below 6000ms settle threshold */
    CHECK(!agy_eval_completion_transition(true, nr, na, np, nis, nip,
                                          false, false, false, 13000u,
                                          &nr, &na, &np, &nis, &nip, &es, &ec, &ef, &ea),
          "idle for 3000ms must NOT emit completed yet");
    CHECK(np && nip == 2u && !ec, "must remain pending_complete at 3000ms");
    /* Resuming effective_running (e.g. coordinator wakeup or not_fully_idle) cancels pending_complete */
    CHECK(!agy_eval_completion_transition(true, nr, na, np, nis, nip,
                                          true, false, false, 15000u,
                                          &nr, &na, &np, &nis, &nip, &es, &ec, &ef, &ea),
          "resuming running must cancel pending_complete");
    CHECK(nr && !np && !es && !ec, "resuming from pending_complete must not spam started or completed");

    /* Sustained idle for >= 6000ms across >= 2 polls emits exactly one completed */
    (void)agy_eval_completion_transition(true, true, false, false, 0u, 0u,
                                         false, false, false, 20000u,
                                         &nr, &na, &np, &nis, &nip, &es, &ec, &ef, &ea);
    CHECK(!ec && np && nip == 1u, "start settle at 20000ms");
    CHECK(agy_eval_completion_transition(true, nr, na, np, nis, nip,
                                         false, false, false, 26000u,
                                         &nr, &na, &np, &nis, &nip, &es, &ec, &ef, &ea),
          "continuous idle for 6000ms across 2 polls must emit completed");
    CHECK(ec && !np && !nr, "confirmed completed must clear pending_complete");

    /* WAITING_FOR_USER (attention=true) suppresses completed completely and emits only attention */
    CHECK(!agy_eval_completion_transition(true, true, false, false, 0u, 0u,
                                          false, true, false, 30000u,
                                          &nr, &na, &np, &nis, &nip, &es, &ec, &ef, &ea),
          "running->attention must NEVER emit completed");
    CHECK(!ec && ea && na && !np, "running->attention must emit only attention");

    /* 3. Claude "busy" normalization in claude_registry + settle window */
    char tmp_dir[256];
    CHECK(sync_make_tmpdir("fc_claude_busy", tmp_dir) != NULL, "mkdtemp for claude busy test failed");
    char f_busy[512];
    snprintf(f_busy, sizeof(f_busy), "%s/99999.json", tmp_dir);
    FILE *fp = fopen(f_busy, "wb");
    CHECK(fp != NULL, "create busy json failed");
    fprintf(fp, "{\"pid\":%d,\"sessionId\":\"sess-busy-1\",\"cwd\":\"/tmp\",\"kind\":\"interactive\",\"status\":\"busy\"}\n",
            (int)getpid());
    fclose(fp);
    ClaudeRegistry reg;
    memset(&reg, 0, sizeof(reg));
    CHECK(claude_registry_scan_dir(tmp_dir, false, &reg), "scan busy dir failed");
    const ClaudeOwner *ow = claude_registry_find(&reg, "sess-busy-1");
    CHECK(ow != NULL && strcmp(ow->status, "running") == 0,
          "claude_registry must normalize status='busy' to 'running'");
    CHECK(claude_decide_handoff(ow, false) == CLAUDE_HANDOFF_OWNER_BUSY,
          "busy interactive session must report CLAUDE_HANDOFF_OWNER_BUSY");
    claude_registry_free(&reg);
    unlink(f_busy);
    rmdir(tmp_dir);

    /* Claude transition: busy stays running, blocked suppresses completed, idle settles at 6000ms */
    bool c_nr = false, c_nb = false, c_np = false, c_ec = false, c_ea = false;
    uint64_t c_nis = 0u;
    uint32_t c_nip = 0u;
    CHECK(!claude_eval_completion_transition(true, true, false, false, 0u, 0u, "busy", 1000u,
                                             &c_nr, &c_nb, &c_np, &c_nis, &c_nip, &c_ec, &c_ea),
          "claude busy must stay running");
    CHECK(c_nr && !c_np && !c_ec, "claude busy sets next_running=true");
    CHECK(!claude_eval_completion_transition(true, true, false, false, 0u, 0u, "blocked", 2000u,
                                             &c_nr, &c_nb, &c_np, &c_nis, &c_nip, &c_ec, &c_ea),
          "claude blocked must suppress completed");
    CHECK(c_nb && c_ea && !c_ec && !c_np, "claude blocked emits attention only");
    CHECK(!claude_eval_completion_transition(true, true, false, false, 0u, 0u, "idle", 5000u,
                                             &c_nr, &c_nb, &c_np, &c_nis, &c_nip, &c_ec, &c_ea),
          "claude first idle poll must wait");
    CHECK(c_np && c_nip == 1u, "claude pending_complete armed");
    CHECK(claude_eval_completion_transition(true, c_nr, c_nb, c_np, c_nis, c_nip, "idle", 11000u,
                                            &c_nr, &c_nb, &c_np, &c_nis, &c_nip, &c_ec, &c_ea),
          "claude second idle poll at +6000ms must emit completed");
    CHECK(c_ec && !c_np, "claude completed confirmed");

    /* 4. Codex transition: active subagent keeps parent running; attention suppresses completed; 6s settle */
    bool x_nr = false, x_na = false, x_np = false, x_es = false, x_ec = false, x_ef = false, x_ea = false;
    uint64_t x_nis = 0u;
    uint32_t x_nip = 0u;
    CHECK(!codex_eval_completion_transition(true, true, false, false, 0u, 0u,
                                            false, false, true, false, 1000u,
                                            &x_nr, &x_na, &x_np, &x_nis, &x_nip,
                                            &x_es, &x_ec, &x_ef, &x_ea),
          "codex parent with running subagent must NOT emit completed");
    CHECK(x_nr && !x_np && !x_ec, "codex running subagent keeps effective_running=true");
    CHECK(!codex_eval_completion_transition(true, true, false, false, 0u, 0u,
                                            false, true, false, false, 2000u,
                                            &x_nr, &x_na, &x_np, &x_nis, &x_nip,
                                            &x_es, &x_ec, &x_ef, &x_ea),
          "codex attention must suppress completed");
    CHECK(x_ea && !x_ec && !x_np, "codex attention emits only attention");
    CHECK(!codex_eval_completion_transition(true, true, false, false, 0u, 0u,
                                            false, false, false, false, 10000u,
                                            &x_nr, &x_na, &x_np, &x_nis, &x_nip,
                                            &x_es, &x_ec, &x_ef, &x_ea),
          "codex first idle poll must wait");
    CHECK(codex_eval_completion_transition(true, x_nr, x_na, x_np, x_nis, x_nip,
                                           false, false, false, false, 16000u,
                                           &x_nr, &x_na, &x_np, &x_nis, &x_nip,
                                           &x_es, &x_ec, &x_ef, &x_ea),
          "codex second idle poll at +6000ms must emit completed");
    CHECK(x_ec && !x_np, "codex completed confirmed");
}

int main(int argc, char **argv) {
#ifdef _WIN32
    fc_win32_net_init();
#endif
    g_self_exe = (argc > 0 && argv[0]) ? argv[0] : "./test_session_sync";
    if (argc == 3 && strcmp(argv[1], "--hold-lock") == 0) {
#ifdef _WIN32
        HANDLE lh = CreateFileA(argv[2], GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (lh == INVALID_HANDLE_VALUE) return 2;
        char ok = '1';
        ssize_t w = write(STDOUT_FILENO, &ok, 1);
        (void)w;
        char dummy = 0;
        ssize_t r = read(STDIN_FILENO, &dummy, 1);
        (void)r;
        CloseHandle(lh);
        return 0;
#else
        int lfd = open(argv[2], O_RDWR | O_CLOEXEC);
        if (lfd < 0) return 2;
        struct flock fl;
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 0;
        if (fcntl(lfd, F_SETLK, &fl) != 0) {
            close(lfd);
            return 3;
        }
        char ok = '1';
        ssize_t w = write(STDOUT_FILENO, &ok, 1);
        (void)w;
        char dummy = 0;
        ssize_t r = read(STDIN_FILENO, &dummy, 1);
        (void)r;
        close(lfd);
        return 0;
#endif
    }
    if (argc == 2 && strcmp(argv[1], "--wait-eof") == 0) {
        char dummy = 0;
        ssize_t r = read(STDIN_FILENO, &dummy, 1);
        (void)r;
        return 0;
    }

#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif

    RUN_TEST(test_codex_shared_daemon_uds_ws);
    RUN_TEST(test_codex_writer_lock_conflict);
    RUN_TEST(test_antigravity_connect_rpc_and_discovery);
    RUN_TEST(test_antigravity_restart_rediscovery);
    RUN_TEST(test_claude_native_registry_and_handoff);
    RUN_TEST(test_completion_settle_and_busy_normalization);

    printf("\ntest_session_sync summary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
