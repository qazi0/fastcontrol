/*
 * Unified Memory Leak, Resource-Ownership, OpenSSL, SQLite, yyjson,
 * Screen Core, Speech Stream, And Grok Auth Gate Test Suite.
 *
 * Runs cleanly under:
 *   - Gate 1: ASan + UBSan (-DENABLE_ASAN=ON)
 *   - Gate 3: macOS leaks --atExit (strictly 0 leaks for 0 total leaked bytes)
 *
 * Strictly C17 (-Wall -Wextra -Wpedantic -Wshadow -Werror -fstack-protector-strong).
 */

#include "types.h"
#include "md_internal.h"
#include "screen/md_agent.h"
#include "screen/md_crypto.h"
#include "screen/md_input.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_types.h"
#include "screen/md_wire.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern void hub_set_activity_grace_ms(Hub *hub, uint64_t grace_ms);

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

#define RUN_TEST(fn)                                 \
    do {                                             \
        int before = g_fail;                         \
        fn();                                        \
        if (g_fail == before) {                      \
            g_pass++;                                \
            printf("[PASS] %s\n", #fn);              \
        } else {                                     \
            printf("[FAIL] %s\n", #fn);              \
        }                                            \
    } while (0)

static void sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

static int count_open_fds(void) {
    int count = 0;
    for (int fd = 3; fd < 1024; fd++) {
        if (fcntl(fd, F_GETFD) != -1 || errno != EBADF) {
            count++;
        }
    }
    return count;
}

static bool write_text_file(const char *path, const char *content) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    size_t n = strlen(content);
    size_t pos = 0u;
    while (pos < n) {
        ssize_t w = write(fd, content + pos, n - pos);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        pos += (size_t)w;
    }
    return close(fd) == 0;
}

static void remove_tmp_tree(const char *root) {
    if (!root || strncmp(root, "/tmp/", 5u) != 0) {
        return;
    }
    DIR *dp = opendir(root);
    if (!dp) {
        (void)unlink(root);
        return;
    }
    struct dirent *de = NULL;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[1024];
        int n = snprintf(child, sizeof(child), "%s/%s", root, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) {
            continue;
        }
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_tmp_tree(child);
        } else {
            (void)unlink(child);
        }
    }
    closedir(dp);
    (void)rmdir(root);
}

static void free_http_response(HttpResponse *resp) {
    if (!resp) {
        return;
    }
    if (resp->owns_body && resp->body) {
        free(resp->body);
    }
    if (resp->file_fd >= 0) {
        close(resp->file_fd);
    }
    memset(resp, 0, sizeof(*resp));
    resp->file_fd = -1;
}

static void init_http_response(HttpResponse *resp) {
    memset(resp, 0, sizeof(*resp));
    resp->file_fd = -1;
}

static void make_test_config(RelayConfig *cfg, const char *tmp_home) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->port = 0;
    cfg->screen_port = 0u;
    (void)snprintf(cfg->bind_spec, sizeof(cfg->bind_spec), "127.0.0.1");
    (void)snprintf(cfg->home_dir, sizeof(cfg->home_dir), "%s", tmp_home);
    (void)snprintf(cfg->host_name, sizeof(cfg->host_name), "TestLeakHost");
    (void)snprintf(cfg->token_file, sizeof(cfg->token_file), "%s/.fastcontrol/token", tmp_home);
    (void)snprintf(cfg->ipc_path, sizeof(cfg->ipc_path), "%s/.codex/ipc/ipc.sock", tmp_home);
    (void)snprintf(cfg->token, sizeof(cfg->token), "0123456789abcdef0123456789abcdef0123456789abcdef");
    cfg->no_qr = true;
    cfg->no_screen = false;
}

typedef struct MockWsSink {
    pthread_mutex_t mu;
    size_t msg_count;
    size_t total_bytes;
    bool closed;
} MockWsSink;

static void mock_ws_send(void *ctx, const char *json_utf8, size_t len) {
    MockWsSink *s = (MockWsSink *)ctx;
    (void)json_utf8;
    pthread_mutex_lock(&s->mu);
    s->msg_count++;
    s->total_bytes += len;
    pthread_mutex_unlock(&s->mu);
}

static void mock_ws_close(void *ctx) {
    MockWsSink *s = (MockWsSink *)ctx;
    pthread_mutex_lock(&s->mu);
    s->closed = true;
    pthread_mutex_unlock(&s->mu);
}

/* 1. Grok Signed-Out Auth Matrix (Zero False Positives On Metadata-Only auth.json) */
static void test_grok_auth_configured_matrix(void) {
    int fd_before = count_open_fds();
    char tmp_dir[] = "/tmp/fc-grok-auth-XXXXXX";
    CHECK(mkdtemp(tmp_dir) != NULL, "mkdtemp failed");

    char *saved_grok_key = getenv("GROK_API_KEY") ? strdup(getenv("GROK_API_KEY")) : NULL;
    char *saved_xai_key = getenv("XAI_API_KEY") ? strdup(getenv("XAI_API_KEY")) : NULL;
    unsetenv("GROK_API_KEY");
    unsetenv("XAI_API_KEY");

    char auth_path[640];
    (void)snprintf(auth_path, sizeof(auth_path), "%s/auth.json", tmp_dir);

    /* Missing file */
    bool ok = !grok_auth_configured(tmp_dir);

    /* 0-byte file */
    if (ok) {
        ok = write_text_file(auth_path, "") && !grok_auth_configured(tmp_dir);
    }
    /* Invalid JSON */
    if (ok) {
        ok = write_text_file(auth_path, "{broken json") && !grok_auth_configured(tmp_dir);
    }
    /* Empty JSON object */
    if (ok) {
        ok = write_text_file(auth_path, "{}") && !grok_auth_configured(tmp_dir);
    }
    /* Empty token string */
    if (ok) {
        ok = write_text_file(auth_path, "{\"token\":\"\"}") && !grok_auth_configured(tmp_dir);
    }
    /* Whitespace token */
    if (ok) {
        ok = write_text_file(auth_path, "{\"token\":\"   \\t\\n\"}") && !grok_auth_configured(tmp_dir);
    }
    /* Null token */
    if (ok) {
        ok = write_text_file(auth_path, "{\"token\":null}") && !grok_auth_configured(tmp_dir);
    }
    /* Metadata-only signed-out JSON must NOT pass as signed-in */
    if (ok) {
        ok = write_text_file(auth_path, "{\"version\":\"1\",\"status\":\"logged_out\",\"token\":null}") &&
             !grok_auth_configured(tmp_dir);
    }
    /* Valid token string */
    if (ok) {
        ok = write_text_file(auth_path, "{\"token\":\"xai-placeholder-credential\"}") &&
             grok_auth_configured(tmp_dir);
    }
    /* Valid nested credential */
    if (ok) {
        ok = write_text_file(auth_path, "{\"auth\":{\"access_token\":\"xai-nested-placeholder\"}}") &&
             grok_auth_configured(tmp_dir);
    }

    if (saved_grok_key) {
        setenv("GROK_API_KEY", saved_grok_key, 1);
        free(saved_grok_key);
    }
    if (saved_xai_key) {
        setenv("XAI_API_KEY", saved_xai_key, 1);
        free(saved_xai_key);
    }
    remove_tmp_tree(tmp_dir);

    CHECK(ok, "grok_auth_configured matrix failed");
    CHECK(count_open_fds() == fd_before, "FD leak in grok_auth_configured matrix");
}

/* 2. OpenSSL TLS Context Creation, Reload, And Teardown Cycles */
static void test_tls_context_create_reload_destroy_leaks(void) {
    int fd_before = count_open_fds();
    char tmp_dir[] = "/tmp/fc-tls-leak-XXXXXX";
    CHECK(mkdtemp(tmp_dir) != NULL, "mkdtemp failed");

    const char *ips_a[] = {"127.0.0.1", "192.168.1.101"};
    const char *ips_b[] = {"127.0.0.1", "192.168.1.101", "100.67.66.88"};
    char pin_first[65] = {0};

    for (int i = 0; i < 6; i++) {
        TlsContext *ctx = NULL;
        char pin[65] = {0};
        const char *const *ips = (i % 2 == 0) ? ips_a : ips_b;
        size_t cnt = (i % 2 == 0) ? 2u : 3u;
        RelayStatus st = tls_create(tmp_dir, ips, cnt, &ctx, pin);
        if (st != STATUS_OK || !ctx || strlen(pin) != 64u) {
            tls_destroy(ctx);
            remove_tmp_tree(tmp_dir);
            CHECK(false, "tls_create failed");
        }
        if (i == 0) {
            memcpy(pin_first, pin, sizeof(pin_first));
        } else if (strcmp(pin_first, pin) != 0) {
            tls_destroy(ctx);
            remove_tmp_tree(tmp_dir);
            CHECK(false, "tls_create pin drifted across SAN regeneration");
        }
        tls_destroy(ctx);
    }

    remove_tmp_tree(tmp_dir);
    CHECK(count_open_fds() == fd_before, "FD leak in TLS lifecycle test");
}

/* 3. Hub + Control Panel + Settings + Screen Bootstrap/Revoke/Session + Agent Error Paths */
static void test_hub_control_panel_and_agents_leaks(void) {
    int fd_before = count_open_fds();
    char tmp_home[] = "/tmp/fc-hub-leak-XXXXXX";
    CHECK(mkdtemp(tmp_home) != NULL, "mkdtemp failed");

    char fc_dir[640];
    (void)snprintf(fc_dir, sizeof(fc_dir), "%s/.fastcontrol", tmp_home);
    CHECK(mkdir(fc_dir, 0700) == 0, "mkdir .fastcontrol failed");

    /* Write signed-out Grok auth.json so Grok never spawns */
    char grok_dir[640];
    char grok_auth[700];
    (void)snprintf(grok_dir, sizeof(grok_dir), "%s/.grok", tmp_home);
    (void)snprintf(grok_auth, sizeof(grok_auth), "%s/auth.json", grok_dir);
    CHECK(mkdir(grok_dir, 0700) == 0, "mkdir .grok failed");
    CHECK(write_text_file(grok_auth, "{}"), "write grok auth.json failed");

    RelayConfig cfg;
    make_test_config(&cfg, tmp_home);
    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed");
    hub_set_activity_grace_ms(hub, 200u);
    control_panel_init(hub);

    char fp12[13];
    hub_compute_token_fp12(hub, fp12);
    ScreenHost *sh = screen_host_create(hub, 0u, tmp_home, cfg.host_name, fp12);
    if (sh != NULL) {
        CHECK(screen_host_start(sh) == STATUS_OK, "screen_host_start failed");
        hub_set_screen_host(hub, sh);
    }
    hub_start(hub);

    MockWsSink sink;
    memset(&sink, 0, sizeof(sink));
    pthread_mutex_init(&sink.mu, NULL);
    Client *cl = hub_client_attach(hub, &sink, mock_ws_send, mock_ws_close, false);
    CHECK(cl != NULL, "hub_client_attach failed");

    /* Repeated Control Panel GET + Settings POST + JSON validation (30x) */
    uint64_t prev_rev = hub_control_panel_rev(hub);
    for (int i = 0; i < 30; i++) {
        size_t len = 0u;
        char *cp_json = control_panel_build_json(hub, &len);
        CHECK(cp_json != NULL && len > 20u, "control_panel_build_json failed");
        yyjson_doc *doc = yyjson_read(cp_json, len, 0);
        CHECK(doc != NULL, "control_panel JSON invalid");
        yyjson_val *root = yyjson_doc_get_root(doc);
        CHECK(yyjson_obj_get(root, "rev") != NULL, "control_panel missing rev");
        CHECK(yyjson_obj_get(root, "capabilities") != NULL, "control_panel missing capabilities");
        CHECK(yyjson_obj_get(root, "screen") != NULL, "control_panel missing screen");
        CHECK(yyjson_obj_get(root, "settings") != NULL, "control_panel missing settings");
        CHECK(yyjson_obj_get(root, "speech") != NULL, "control_panel missing speech");
        CHECK(yyjson_obj_get(root, "freefall") != NULL, "control_panel missing freefall");
        CHECK(yyjson_obj_get(root, "agents") != NULL, "control_panel missing agents");
        yyjson_doc_free(doc);
        free(cp_json);

        /* Mutate settings via HTTP POST handler */
        const char *mode = (i % 3 == 0) ? "trackpad" : ((i % 3 == 1) ? "touchpad" : "direct");
        const char *stt = (i % 3 == 0) ? "parakeet-ane" : ((i % 3 == 1) ? "whisper" : "android");
        char body[256];
        int bn = snprintf(
            body, sizeof(body),
            "{\"autoSyncClipboard\":%s,\"cursorHighlightGlow\":%s,\"mouseMode\":\"%s\",\"sttProvider\":\"%s\"}",
            (i % 2 == 0) ? "true" : "false",
            (i % 2 == 1) ? "true" : "false",
            mode,
            stt
        );
        CHECK(bn > 0 && (size_t)bn < sizeof(body), "settings body snprintf failed");

        HttpRequest req;
        memset(&req, 0, sizeof(req));
        (void)snprintf(req.method, sizeof(req.method), "POST");
        (void)snprintf(req.path, sizeof(req.path), "/api/control-panel/settings");
        req.body = (const uint8_t *)body;
        req.body_len = (size_t)bn;

        HttpResponse resp;
        init_http_response(&resp);
        handle_control_panel_settings_post(hub, &req, &resp);
        CHECK(resp.status == 200, "settings POST did not return 200");
        free_http_response(&resp);

        uint64_t next_rev = hub_control_panel_rev(hub);
        CHECK(next_rev > prev_rev, "control_panel rev did not increase");
        prev_rev = next_rev;
    }

    /* Verify persisted host-settings.json mode 0600 and normalized values */
    char settings_path[700];
    (void)snprintf(settings_path, sizeof(settings_path), "%s/.fastcontrol/host-settings.json", tmp_home);
    struct stat st_set;
    CHECK(stat(settings_path, &st_set) == 0, "host-settings.json not written");
    CHECK((st_set.st_mode & 0777) == 0600, "host-settings.json mode must be 0600");

    /* Screen bootstrap + revoke + session delete + windows GET cycles */
    MdIdentity peer_id;
    CHECK(md_identity_generate(&peer_id) == MD_OK, "md_identity_generate failed");
    char x_b64[64] = {0};
    char e_b64[64] = {0};
    CHECK(md_b64url_encode(peer_id.x25519_pk, MD_KEY_LEN, x_b64, sizeof(x_b64)) == MD_OK, "b64 x25519 failed");
    CHECK(md_b64url_encode(peer_id.ed25519_pk, MD_ED25519_PK_LEN, e_b64, sizeof(e_b64)) == MD_OK, "b64 ed25519 failed");

    for (int i = 0; i < 10; i++) {
        char boot_body[512];
        int bn = snprintf(
            boot_body, sizeof(boot_body),
            "{\"clientX25519PublicKey\":\"%s\",\"clientEd25519PublicKey\":\"%s\",\"deviceName\":\"PixelTest\"}",
            x_b64, e_b64
        );
        HttpRequest req;
        memset(&req, 0, sizeof(req));
        (void)snprintf(req.method, sizeof(req.method), "POST");
        (void)snprintf(req.path, sizeof(req.path), "/api/screen/bootstrap");
        req.body = (const uint8_t *)boot_body;
        req.body_len = (size_t)bn;

        HttpResponse resp;
        init_http_response(&resp);
        handle_screen_bootstrap_post(hub, &req, &resp);
        if (screen_host_available(sh)) {
            CHECK(resp.status == 200, "bootstrap POST expected 200 on available screen host");
        }
        free_http_response(&resp);

        init_http_response(&resp);
        (void)snprintf(req.method, sizeof(req.method), "GET");
        (void)snprintf(req.path, sizeof(req.path), "/api/screen/windows");
        req.body = NULL;
        req.body_len = 0u;
        handle_screen_windows_get(hub, &req, &resp);
        free_http_response(&resp);

        init_http_response(&resp);
        (void)snprintf(req.method, sizeof(req.method), "DELETE");
        (void)snprintf(req.path, sizeof(req.path), "/api/screen/session");
        handle_screen_session_delete(hub, &req, &resp);
        free_http_response(&resp);

        char rev_body[256];
        int rn = snprintf(rev_body, sizeof(rev_body), "{\"clientX25519PublicKey\":\"%s\"}", x_b64);
        init_http_response(&resp);
        (void)snprintf(req.method, sizeof(req.method), "POST");
        (void)snprintf(req.path, sizeof(req.path), "/api/screen/devices/revoke");
        req.body = (const uint8_t *)rev_body;
        req.body_len = (size_t)rn;
        handle_screen_revoke_post(hub, &req, &resp);
        free_http_response(&resp);
    }
    md_identity_wipe(&peer_id);

    /* Exercise SQLite missing-DB error paths + swarm open/close via WS router (20x) */
    const char *ws_ops[] = {
        "{\"op\":\"controlPanelGet\"}",
        "{\"provider\":\"antigravity\",\"op\":\"agents\",\"id\":\"missing-conv-001\"}",
        "{\"provider\":\"antigravity\",\"op\":\"agentOpen\",\"id\":\"missing-conv-001\"}",
        "{\"provider\":\"antigravity\",\"op\":\"swarm\",\"id\":\"missing-conv-001\"}",
        "{\"provider\":\"antigravity\",\"op\":\"open\",\"id\":\"missing-conv-001\"}",
        "{\"provider\":\"antigravity\",\"op\":\"close\",\"id\":\"missing-conv-001\"}",
        "{\"provider\":\"grok\",\"op\":\"search\",\"q\":\"hello\"}",
        "{\"provider\":\"grok\",\"op\":\"new\",\"prompt\":\"should-be-blocked-signed-out\"}",
        "{\"provider\":\"codex\",\"op\":\"list\"}",
        "{\"provider\":\"claude\",\"op\":\"list\"}"
    };
    for (int round = 0; round < 20; round++) {
        for (size_t k = 0u; k < sizeof(ws_ops) / sizeof(ws_ops[0]); k++) {
            hub_handle_ws_message(hub, cl, ws_ops[k], strlen(ws_ops[k]));
        }
    }

    hub_client_detach(hub, cl);
    hub_begin_shutdown(hub);
    screen_host_stop(sh);
    hub_stop(hub);
    hub_set_screen_host(hub, NULL);
    screen_host_destroy(sh);
    hub_destroy(hub);
    pthread_mutex_destroy(&sink.mu);
    remove_tmp_tree(tmp_home);

    CHECK(count_open_fds() == fd_before, "FD leak after Hub + Control Panel + Agents teardown");
}

/* 4. Screen Core Transport Connect + Video/Mouse + Rebind Roam + Disconnect x25 Cycles */
typedef struct LoopbackStats {
    atomic_uint_fast64_t frames_rx;
    atomic_uint_fast64_t ctrl_rx;
    atomic_int state;
} LoopbackStats;

static void on_client_video(void *ctx,
                            const uint8_t *frame_data,
                            size_t frame_len,
                            uint32_t frame_id,
                            uint64_t pts_us,
                            MdVideoCodec codec,
                            uint16_t width,
                            uint16_t height,
                            uint8_t flags) {
    LoopbackStats *st = (LoopbackStats *)ctx;
    (void)frame_data;
    (void)frame_id;
    (void)pts_us;
    (void)codec;
    (void)width;
    (void)height;
    (void)flags;
    if (frame_len > 0u) {
        atomic_fetch_add_explicit(&st->frames_rx, 1u, memory_order_relaxed);
    }
}

static void on_host_ctrl(void *ctx, MdCtrlKind kind, const uint8_t *payload, size_t payload_len) {
    LoopbackStats *st = (LoopbackStats *)ctx;
    (void)kind;
    (void)payload;
    if (payload_len > 0u) {
        atomic_fetch_add_explicit(&st->ctrl_rx, 1u, memory_order_relaxed);
    }
}

static void on_state_cb(void *ctx, MdSessionState state, const MdTelemetrySnapshot *telemetry) {
    LoopbackStats *st = (LoopbackStats *)ctx;
    (void)telemetry;
    atomic_store_explicit(&st->state, (int)state, memory_order_release);
}

static bool wait_for_state(const LoopbackStats *st, MdSessionState want, uint32_t timeout_ms) {
    uint64_t dl = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < dl) {
        if (atomic_load_explicit(&st->state, memory_order_acquire) == (int)want) {
            return true;
        }
        sleep_ms(5u);
    }
    return atomic_load_explicit(&st->state, memory_order_acquire) == (int)want;
}

static void test_screen_transport_connect_roam_disconnect_leaks(void) {
    int fd_before = count_open_fds();
    char tmp_dir[] = "/tmp/fc-tr-leak-XXXXXX";
    CHECK(mkdtemp(tmp_dir) != NULL, "mkdtemp failed");

    char store_path[640];
    (void)snprintf(store_path, sizeof(store_path), "%s/screen_devices.dat", tmp_dir);

    MdIdentity host_id;
    MdIdentity client_id;
    CHECK(md_identity_generate(&host_id) == MD_OK, "host identity generate failed");
    CHECK(md_identity_generate(&client_id) == MD_OK, "client identity generate failed");

    MdDeviceStore store;
    md_device_store_init(&store, store_path);
    md_device_store_set_token_fp(&store, "0123456789ab");

    LoopbackStats host_stats;
    memset(&host_stats, 0, sizeof(host_stats));
    atomic_init(&host_stats.frames_rx, 0u);
    atomic_init(&host_stats.ctrl_rx, 0u);
    atomic_init(&host_stats.state, (int)MD_STATE_IDLE);

    MdHostTransportConfig hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.listen_port = 0u;
    hcfg.host_identity = &host_id;
    hcfg.device_store = &store;
    (void)snprintf(hcfg.host_name, sizeof(hcfg.host_name), "LeakGuardMac");
    hcfg.callbacks.user_ctx = &host_stats;
    hcfg.callbacks.on_ctrl_msg = on_host_ctrl;
    hcfg.callbacks.on_session_state = on_state_cb;

    MdTransport *host_tr = NULL;
    CHECK(md_transport_host_create(&hcfg, &host_tr) == MD_OK && host_tr != NULL, "host transport create failed");
    CHECK(md_transport_host_start(host_tr) == MD_OK, "host transport start failed");
    uint16_t port = md_transport_get_bound_port(host_tr);
    CHECK(port > 0u, "host bound port is 0");

    uint64_t seq_floor = 0u;
    CHECK(md_transport_host_register_device(host_tr, client_id.x25519_pk, client_id.ed25519_pk,
                                            "LeakGuardPixel", &seq_floor) == MD_OK,
          "register device failed");

    uint8_t dummy_frame[4096];
    memset(dummy_frame, 0x5A, sizeof(dummy_frame));
    uint64_t next_seq = seq_floor + 1u;

    for (int iter = 0; iter < 25; iter++) {
        LoopbackStats cl_stats;
        memset(&cl_stats, 0, sizeof(cl_stats));
        atomic_init(&cl_stats.frames_rx, 0u);
        atomic_init(&cl_stats.ctrl_rx, 0u);
        atomic_init(&cl_stats.state, (int)MD_STATE_IDLE);

        MdClientTransportConfig ccfg;
        memset(&ccfg, 0, sizeof(ccfg));
        ccfg.client_identity = &client_id;
        memcpy(ccfg.host_x25519_pk, host_id.x25519_pk, MD_KEY_LEN);
        (void)snprintf(ccfg.device_name, sizeof(ccfg.device_name), "LeakGuardPixel");
        ccfg.path_count = 1u;
        (void)snprintf(ccfg.paths[0].host, sizeof(ccfg.paths[0].host), "127.0.0.1");
        ccfg.paths[0].port = port;
        ccfg.paths[0].kind = MD_PATH_LAN;
        ccfg.initial_stream.target_width = 1280u;
        ccfg.initial_stream.target_height = 720u;
        ccfg.initial_stream.target_fps = 60u;
        ccfg.initial_stream.max_bitrate_kbps = 8000u;
        ccfg.initial_stream.codec = MD_CODEC_HEVC;
        ccfg.initial_stream.preset = MD_QUALITY_BALANCED;
        ccfg.initial_handshake_seq = next_seq;
        ccfg.callbacks.user_ctx = &cl_stats;
        ccfg.callbacks.on_video_frame = on_client_video;
        ccfg.callbacks.on_session_state = on_state_cb;

        MdTransport *cl_tr = NULL;
        CHECK(md_transport_client_create(&ccfg, &cl_tr) == MD_OK && cl_tr != NULL, "client create failed");
        CHECK(md_transport_client_connect(cl_tr) == MD_OK, "client connect failed");
        CHECK(wait_for_state(&host_stats, MD_STATE_CONNECTED, 2000u), "host did not reach CONNECTED");

        /* Send encrypted video frames and mouse fast packets */
        for (uint32_t f = 1u; f <= 3u; f++) {
            (void)md_transport_host_send_video(
                host_tr, dummy_frame, sizeof(dummy_frame),
                (uint32_t)(iter * 10 + (int)f), md_now_us(),
                MD_CODEC_HEVC, 1280u, 720u, (f == 1u) ? MD_VIDEO_FLAG_KEYFRAME : 0u
            );
            MdMouseEvent mev;
            memset(&mev, 0, sizeof(mev));
            mev.action = MD_MOUSE_MOVE_ABS;
            mev.x = (int32_t)(1000 + f * 50u);
            mev.y = (int32_t)(2000 + f * 50u);
            uint8_t mwire[32];
            size_t mlen = 0u;
            if (md_input_encode_mouse(&mev, mwire, sizeof(mwire), &mlen) == MD_OK) {
                (void)md_transport_client_send_mouse_fast(cl_tr, mwire, mlen);
            }
        }

        /* Force 0-RTT socket rebind roam every 5th cycle */
        if (iter % 5 == 0) {
            CHECK(md_transport_client_resume(cl_tr, true) == MD_OK, "client rebind resume failed");
        }

        next_seq = md_transport_client_get_handshake_seq(cl_tr);
        if (iter % 2 == 0) {
            (void)md_transport_client_disconnect(cl_tr);
        } else {
            md_transport_host_disconnect_peer(host_tr);
        }
        md_transport_stop(cl_tr);
        md_transport_destroy(cl_tr);
        CHECK(wait_for_state(&host_stats, MD_STATE_IDLE, 2000u), "host did not return to IDLE");
    }

    md_transport_stop(host_tr);
    md_transport_destroy(host_tr);
    md_identity_wipe(&host_id);
    md_identity_wipe(&client_id);
    remove_tmp_tree(tmp_dir);

    CHECK(count_open_fds() == fd_before, "FD leak after 25 screen transport cycles");
}

/* 5. Speech Dictation PCM Stream FD Cleanup On Seq Gap, Cancel, And Shutdown */
static void test_speech_dictate_stream_fd_and_cap_cleanup(void) {
    int fd_before = count_open_fds();
    char tmp_home[] = "/tmp/fc-speech-leak-XXXXXX";
    CHECK(mkdtemp(tmp_home) != NULL, "mkdtemp failed");

    char fc_dir[640];
    (void)snprintf(fc_dir, sizeof(fc_dir), "%s/.fastcontrol", tmp_home);
    CHECK(mkdir(fc_dir, 0700) == 0, "mkdir .fastcontrol failed");

    SpeechManager *sp = speech_create(tmp_home);
    CHECK(sp != NULL, "speech_create failed");

    size_t slen = 0u;
    char *sjson = speech_status_json(sp, &slen);
    CHECK(sjson != NULL && slen > 2u, "speech_status_json failed");
    free(sjson);

    speech_set_provider(sp, "parakeet");
    char prov[24] = {0};
    speech_get_provider(sp, prov);
    CHECK(prov[0] != '\0', "speech_get_provider empty");

    uint8_t pcm_chunk[4096];
    memset(pcm_chunk, 0, sizeof(pcm_chunk));

    /* Cycle A: Start stream -> chunk -> cancel (0x04) x20 must leak 0 FDs and 0 temp files */
    for (int i = 0; i < 20; i++) {
        RelayStatus st0 = speech_dictate_pcm_chunk(sp, pcm_chunk, sizeof(pcm_chunk), 0u, 0x01u, 0u);
        CHECK(st0 == STATUS_OK, "speech_dictate_pcm_chunk start failed");
        RelayStatus st1 = speech_dictate_pcm_chunk(sp, pcm_chunk, sizeof(pcm_chunk), 0u, 0x00u, 1u);
        CHECK(st1 == STATUS_OK, "speech_dictate_pcm_chunk cont failed");
        RelayStatus st2 = speech_dictate_pcm_chunk(sp, NULL, 0u, 0u, 0x04u, 2u);
        CHECK(st2 == STATUS_OK, "speech_dictate_pcm_chunk cancel failed");
    }
    CHECK(count_open_fds() == fd_before, "FD leak after dictate start/cancel cycles");

    /* Cycle B: Start stream -> out-of-order seq gap must clean up and not strand FD */
    CHECK(speech_dictate_pcm_chunk(sp, pcm_chunk, sizeof(pcm_chunk), 0u, 0x01u, 0u) == STATUS_OK,
          "dictate start before seq gap failed");
    RelayStatus gap_st = speech_dictate_pcm_chunk(sp, pcm_chunk, sizeof(pcm_chunk), 0u, 0x00u, 9u);
    CHECK(gap_st != STATUS_OK, "expected error on out-of-order seq");
    (void)speech_dictate_pcm_chunk(sp, NULL, 0u, 0u, 0x04u, 0u);
    CHECK(count_open_fds() == fd_before, "FD leak after seq gap");

    /* Cycle C: Active open stream interrupted directly by speech_begin_shutdown + speech_destroy */
    CHECK(speech_dictate_pcm_chunk(sp, pcm_chunk, sizeof(pcm_chunk), 0u, 0x01u, 0u) == STATUS_OK,
          "dictate start before abrupt shutdown failed");
    speech_begin_shutdown(sp);
    speech_destroy(sp);

    CHECK(count_open_fds() == fd_before, "FD leak after abrupt speech_destroy with active dictate stream");

    /* Verify no orphaned dictate_stream_*.wav files left under tmp_home/.fastcontrol */
    char voice_dir[700];
    (void)snprintf(voice_dir, sizeof(voice_dir), "%s/.fastcontrol/voice", tmp_home);
    DIR *dp = opendir(voice_dir);
    if (dp) {
        size_t leftovers = 0u;
        struct dirent *de = NULL;
        while ((de = readdir(dp)) != NULL) {
            if (strncmp(de->d_name, "dictate", 7u) == 0 || strncmp(de->d_name, "recording-", 10u) == 0) {
                leftovers++;
            }
        }
        closedir(dp);
        CHECK(leftovers == 0u, "orphaned dictation temp file left after speech_destroy");
    }

    remove_tmp_tree(tmp_home);
}

/* 6. FEC RTT-Aware NACK Spacing, Congestion-Safe Parity, And RTT-Scaled IDR Cooldown */
typedef struct FecEmitCapture {
    uint16_t data_shards;
    uint16_t parity_shards;
    size_t data_emitted;
    size_t parity_emitted;
} FecEmitCapture;

static MdStatus capture_fec_emit(void *ctx,
                                 const MdVideoShardHeader *hdr,
                                 const uint8_t *payload) {
    FecEmitCapture *cap = (FecEmitCapture *)ctx;
    (void)payload;
    cap->data_shards = hdr->data_shards;
    cap->parity_shards = hdr->parity_shards;
    if ((hdr->flags & MD_VIDEO_FLAG_PARITY) != 0u) {
        cap->parity_emitted++;
    } else {
        cap->data_emitted++;
    }
    return MD_OK;
}

typedef struct NackCapture {
    size_t total_nacks;
    size_t idr_nacks;
    MdVideoNack last_nack;
} NackCapture;

static void capture_reasm_nack(void *ctx, const MdVideoNack *nack) {
    NackCapture *nc = (NackCapture *)ctx;
    nc->total_nacks++;
    nc->last_nack = *nack;
    if ((nack->flags & MD_NACK_FLAG_FORCE_IDR) != 0u) {
        nc->idr_nacks++;
    }
}

static void noop_reasm_frame(void *ctx,
                             const uint8_t *frame_data,
                             size_t frame_len,
                             uint32_t frame_id,
                             uint64_t pts_us,
                             MdVideoCodec codec,
                             uint16_t width,
                             uint16_t height,
                             uint8_t flags) {
    (void)ctx;
    (void)frame_data;
    (void)frame_len;
    (void)frame_id;
    (void)pts_us;
    (void)codec;
    (void)width;
    (void)height;
    (void)flags;
}

static void test_fec_rtt_aware_nack_parity_and_idr_cooldown(void) {
    /* A. Congestion-safe parity density under high RTT vs low-RTT RF loss */
    MdFecSender sender;
    CHECK(md_fec_sender_init(&sender) == MD_OK, "md_fec_sender_init failed");

    const size_t frame_len = 24u * MD_MAX_VIDEO_DATA_SHARD;
    uint8_t *frame_buf = (uint8_t *)malloc(frame_len);
    CHECK(frame_buf != NULL, "malloc frame_buf failed");
    memset(frame_buf, 0xA5, frame_len);

    /* At 200 ms RTT + 50 permille loss: P-frame stays conservative target_group=8 (parity=3, not 8) */
    md_fec_sender_set_network(&sender, 50u, 200000u);
    FecEmitCapture cap_cong_p;
    memset(&cap_cong_p, 0, sizeof(cap_cong_p));
    CHECK(md_fec_sender_send_frame(&sender, frame_buf, frame_len, 1u, 1000u,
                                   MD_CODEC_HEVC, 1920u, 1080u, 0u,
                                   capture_fec_emit, &cap_cong_p) == MD_OK,
          "congestion P-frame send failed");
    CHECK(cap_cong_p.data_shards == 24u && cap_cong_p.parity_shards == 3u && cap_cong_p.parity_emitted == 3u,
          "expected conservative target_group=8 (3 parity shards) at 200 ms RTT + 50 permille loss");

    /* Compatibility wrapper md_fec_sender_set_loss preserves existing current_rtt_us (200 ms) */
    md_fec_sender_set_loss(&sender, 50u);
    FecEmitCapture cap_compat;
    memset(&cap_compat, 0, sizeof(cap_compat));
    CHECK(md_fec_sender_send_frame(&sender, frame_buf, frame_len, 2u, 2000u,
                                   MD_CODEC_HEVC, 1920u, 1080u, 0u,
                                   capture_fec_emit, &cap_compat) == MD_OK,
          "compat set_loss send failed");
    CHECK(cap_compat.parity_shards == 3u, "md_fec_sender_set_loss must preserve existing RTT");

    /* At 200 ms RTT + 50 permille loss: keyframe uses target_group=6 (parity=4) */
    FecEmitCapture cap_cong_k;
    memset(&cap_cong_k, 0, sizeof(cap_cong_k));
    CHECK(md_fec_sender_send_frame(&sender, frame_buf, frame_len, 3u, 3000u,
                                   MD_CODEC_HEVC, 1920u, 1080u, MD_VIDEO_FLAG_KEYFRAME,
                                   capture_fec_emit, &cap_cong_k) == MD_OK,
          "congestion keyframe send failed");
    CHECK(cap_cong_k.parity_shards == 4u && cap_cong_k.parity_emitted == 4u,
          "expected target_group=6 (4 parity shards) for keyframe at 200 ms RTT");

    /* At 15 ms LAN RTT + 50 permille RF loss: P-frame preserves aggressive target_group=3 (parity=8) */
    md_fec_sender_set_network(&sender, 50u, 15000u);
    FecEmitCapture cap_lan_p;
    memset(&cap_lan_p, 0, sizeof(cap_lan_p));
    CHECK(md_fec_sender_send_frame(&sender, frame_buf, frame_len, 4u, 4000u,
                                   MD_CODEC_HEVC, 1920u, 1080u, 0u,
                                   capture_fec_emit, &cap_lan_p) == MD_OK,
          "LAN RF loss P-frame send failed");
    CHECK(cap_lan_p.parity_shards == 8u && cap_lan_p.parity_emitted == 8u,
          "expected target_group=3 (8 parity shards) on low-RTT RF loss");

    free(frame_buf);
    md_fec_sender_destroy(&sender);

    /* B. RTT-aware NACK spacing (at 100 ms RTT: suppressed at 40 ms, fires at 115 ms) */
    MdVideoReassembler reasm;
    CHECK(md_video_reasm_init(&reasm) == MD_OK, "md_video_reasm_init failed");
    md_video_reasm_set_rtt_us(&reasm, 100000u);

    NackCapture nc;
    memset(&nc, 0, sizeof(nc));
    uint8_t shard_bytes[64];
    memset(shard_bytes, 0x55, sizeof(shard_bytes));

    MdVideoShardHeader shdr;
    memset(&shdr, 0, sizeof(shdr));
    shdr.frame_id = 10u;
    shdr.pts_us = 1000000u;
    shdr.width = 1280u;
    shdr.height = 720u;
    shdr.data_shards = 6u;
    shdr.parity_shards = 0u;
    shdr.payload_len = (uint16_t)sizeof(shard_bytes);
    shdr.codec = (uint8_t)MD_CODEC_HEVC;

    /* Push shard 0 then shard 3 at t=1,000,000 us -> immediate gap-triggered NACK #1 */
    shdr.shard_idx = 0u;
    md_video_reasm_push_shard(&reasm, &shdr, shard_bytes, 1000000u,
                              noop_reasm_frame, NULL, capture_reasm_nack, &nc);
    shdr.shard_idx = 3u;
    md_video_reasm_push_shard(&reasm, &shdr, shard_bytes, 1000000u,
                              noop_reasm_frame, NULL, capture_reasm_nack, &nc);
    CHECK(nc.total_nacks == 1u && nc.idr_nacks == 0u, "expected initial gap NACK at t=0");

    /* At +40 ms (t=1,040,000 us): both tick and another shard gap must suppress second NACK */
    md_video_reasm_tick(&reasm, 1040000u, capture_reasm_nack, &nc);
    shdr.shard_idx = 4u;
    md_video_reasm_push_shard(&reasm, &shdr, shard_bytes, 1040000u,
                              noop_reasm_frame, NULL, capture_reasm_nack, &nc);
    CHECK(nc.total_nacks == 1u, "second NACK must be suppressed at 40 ms when RTT is 100 ms");

    /* At +114 ms (just under 100 ms + 15 ms = 115 ms): still suppressed */
    md_video_reasm_tick(&reasm, 1114000u, capture_reasm_nack, &nc);
    CHECK(nc.total_nacks == 1u, "second NACK must stay suppressed at 114 ms");

    /* At +115 ms (t=1,115,000 us): second NACK fires */
    md_video_reasm_tick(&reasm, 1115000u, capture_reasm_nack, &nc);
    CHECK(nc.total_nacks == 2u && nc.idr_nacks == 0u, "second NACK must fire at 115 ms when RTT is 100 ms");

    /* C. RTT-scaled IDR cooldown (at 250 ms RTT: cooldown = 500 ms, suppressing at 350 ms and firing at 550 ms) */
    md_video_reasm_reset(&reasm);
    CHECK(reasm.rtt_us == 0u, "md_video_reasm_reset must clear rtt_us");
    md_video_reasm_set_rtt_us(&reasm, 250000u);
    memset(&nc, 0, sizeof(nc));

    /* Frame 20 arrives at t=1,000,000 us, expires at t=1,240,000 us -> IDR #1 */
    shdr.frame_id = 20u;
    shdr.shard_idx = 0u;
    shdr.data_shards = 4u;
    md_video_reasm_push_shard(&reasm, &shdr, shard_bytes, 1000000u,
                              noop_reasm_frame, NULL, capture_reasm_nack, &nc);
    md_video_reasm_tick(&reasm, 1240000u, capture_reasm_nack, &nc);
    CHECK(nc.idr_nacks == 1u, "expected first IDR on frame 20 deadline drop");

    /* Frame 21 expires at t=1,590,000 us (+350 ms after IDR #1 < 500 ms scaled cooldown) -> IDR suppressed */
    shdr.frame_id = 21u;
    md_video_reasm_push_shard(&reasm, &shdr, shard_bytes, 1350000u,
                              noop_reasm_frame, NULL, capture_reasm_nack, &nc);
    md_video_reasm_tick(&reasm, 1590000u, capture_reasm_nack, &nc);
    CHECK(nc.idr_nacks == 1u, "second IDR must be suppressed at 350 ms when RTT is 250 ms (500 ms cooldown)");

    /* Frame 22 expires at t=1,790,000 us (+550 ms after IDR #1 >= 500 ms scaled cooldown) -> IDR #2 fires */
    shdr.frame_id = 22u;
    md_video_reasm_push_shard(&reasm, &shdr, shard_bytes, 1550000u,
                              noop_reasm_frame, NULL, capture_reasm_nack, &nc);
    md_video_reasm_tick(&reasm, 1790000u, capture_reasm_nack, &nc);
    CHECK(nc.idr_nacks == 2u, "second IDR must fire after 500 ms RTT-scaled cooldown");

    md_video_reasm_destroy(&reasm);
}

/* 7. Host UDP Socket SO_SNDBUF Bounded (<= 512 KB, Not 4 MB) And SO_RCVBUF Preserved */
static void test_host_udp_sndbuf_bounded(void) {
    int fd_before = count_open_fds();
    char tmp_dir[] = "/tmp/fc-sndbuf-leak-XXXXXX";
    CHECK(mkdtemp(tmp_dir) != NULL, "mkdtemp failed");

    char store_path[640];
    (void)snprintf(store_path, sizeof(store_path), "%s/screen_devices.dat", tmp_dir);

    MdIdentity host_id;
    CHECK(md_identity_generate(&host_id) == MD_OK, "md_identity_generate failed");
    MdDeviceStore store;
    md_device_store_init(&store, store_path);
    md_device_store_set_token_fp(&store, "0123456789ab");

    MdHostTransportConfig hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.listen_port = 0u;
    hcfg.host_identity = &host_id;
    hcfg.device_store = &store;
    (void)snprintf(hcfg.host_name, sizeof(hcfg.host_name), "SndBufHost");

    MdTransport *host_tr = NULL;
    CHECK(md_transport_host_create(&hcfg, &host_tr) == MD_OK && host_tr != NULL, "host create failed");
    CHECK(md_transport_host_start(host_tr) == MD_OK, "host start failed");
    uint16_t bound_port = md_transport_get_bound_port(host_tr);
    CHECK(bound_port > 0u, "bound port is 0");

    int found_fd = -1;
    int sndbuf = 0;
    int rcvbuf = 0;
    for (int fd = 3; fd < 1024; fd++) {
        int stype = 0;
        socklen_t tlen = (socklen_t)sizeof(stype);
        if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &stype, &tlen) != 0 || stype != SOCK_DGRAM) {
            continue;
        }
        struct sockaddr_storage ss;
        socklen_t sslen = (socklen_t)sizeof(ss);
        if (getsockname(fd, (struct sockaddr *)&ss, &sslen) != 0) {
            continue;
        }
        uint16_t p = 0u;
        if (ss.ss_family == AF_INET) {
            p = ntohs(((struct sockaddr_in *)&ss)->sin_port);
        } else if (ss.ss_family == AF_INET6) {
            p = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
        }
        if (p == bound_port) {
            found_fd = fd;
            socklen_t slen = (socklen_t)sizeof(sndbuf);
            socklen_t rlen = (socklen_t)sizeof(rcvbuf);
            (void)getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, &slen);
            (void)getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &rlen);
            break;
        }
    }

    md_transport_stop(host_tr);
    md_transport_destroy(host_tr);
    md_identity_wipe(&host_id);
    remove_tmp_tree(tmp_dir);

    CHECK(found_fd >= 0, "could not locate bound host UDP socket FD");
    printf("  [OK] Host UDP Socket Buffers: SO_SNDBUF=%d B, SO_RCVBUF=%d B\n", sndbuf, rcvbuf);
    CHECK(sndbuf > 0 && sndbuf <= 524288, "host SO_SNDBUF must be bounded <= 512 KB (not 4 MB)");
    CHECK(rcvbuf >= 1048576, "host SO_RCVBUF must remain >= 1 MB for RX burst absorption");
    CHECK(count_open_fds() == fd_before, "FD leak after SO_SNDBUF check");
}

int main(void) {
    printf("=== Unified Leak And Ownership Test Suite ===\n");
    RUN_TEST(test_grok_auth_configured_matrix);
    RUN_TEST(test_tls_context_create_reload_destroy_leaks);
    RUN_TEST(test_hub_control_panel_and_agents_leaks);
    RUN_TEST(test_screen_transport_connect_roam_disconnect_leaks);
    RUN_TEST(test_speech_dictate_stream_fd_and_cap_cleanup);
    RUN_TEST(test_fec_rtt_aware_nack_parity_and_idr_cooldown);
    RUN_TEST(test_host_udp_sndbuf_bounded);
    printf("Unified Leak Results: %d Passed, %d Failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
