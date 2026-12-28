/*
 * Unified Multi-Threaded Concurrency And Contention Stress Suite.
 *
 * Runs cleanly under:
 *   - Gate 1: ASan + UBSan (-DENABLE_ASAN=ON)
 *   - Gate 2: TSan (-DENABLE_TSAN=ON)
 *
 * Stresses:
 *   1. Concurrent WS clients + Control Panel settings/get + Agent ops.
 *   2. Screen viewer connect -> video/mouse/ctrl + rebind roam -> disconnect x50.
 *   3. Concurrent voice dictation PCM chunk streaming + abrupt shutdown.
 *   4. Concurrent Antigravity watch/open/wake/agents/swarm + mid-flight stop.
 *   5. Concurrent loopback HTTP requests + mid-traffic server shutdown.
 *
 * Strictly C17 (-Wall -Wextra -Wpedantic -Wshadow -Werror -fstack-protector-strong).
 */

#include "types.h"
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

static uint16_t pick_free_tcp_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0u;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    uint16_t port = 0u;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        socklen_t alen = (socklen_t)sizeof(addr);
        if (getsockname(fd, (struct sockaddr *)&addr, &alen) == 0) {
            port = ntohs(addr.sin_port);
        }
    }
    close(fd);
    return port;
}

static void make_test_config(RelayConfig *cfg, const char *tmp_home, int port) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->port = port;
    cfg->screen_port = 0u;
    (void)snprintf(cfg->bind_spec, sizeof(cfg->bind_spec), "127.0.0.1");
    (void)snprintf(cfg->home_dir, sizeof(cfg->home_dir), "%s", tmp_home);
    (void)snprintf(cfg->host_name, sizeof(cfg->host_name), "TestTsanHost");
    (void)snprintf(cfg->token_file, sizeof(cfg->token_file), "%s/.fastcontrol/token", tmp_home);
    (void)snprintf(cfg->ipc_path, sizeof(cfg->ipc_path), "%s/.codex/ipc/ipc.sock", tmp_home);
    (void)snprintf(cfg->token, sizeof(cfg->token), "fedcba9876543210fedcba9876543210fedcba9876543210");
    cfg->no_qr = true;
    cfg->no_screen = false;
}

/* --- Test 1: Concurrent WS Clients, Control Panel Mutations, And Broadcasts --- */
typedef struct WsWorkerCtx {
    Hub *hub;
    int worker_id;
    atomic_uint_fast64_t msgs_sent;
    atomic_uint_fast64_t frames_rx;
} WsWorkerCtx;

static void ws_sink_send(void *ctx, const char *json_utf8, size_t len) {
    WsWorkerCtx *w = (WsWorkerCtx *)ctx;
    (void)json_utf8;
    if (len > 0u) {
        atomic_fetch_add_explicit(&w->frames_rx, 1u, memory_order_relaxed);
    }
}

static void ws_sink_close(void *ctx) {
    (void)ctx;
}

static void *ws_churn_worker(void *arg) {
    WsWorkerCtx *w = (WsWorkerCtx *)arg;
    for (int round = 0; round < 10; round++) {
        Client *cl = hub_client_attach(w->hub, w, ws_sink_send, ws_sink_close, (round % 4 == 3));
        if (!cl) {
            break;
        }
        const char *cp_get = "{\"op\":\"controlPanelGet\"}";
        hub_handle_ws_message(w->hub, cl, cp_get, strlen(cp_get));

        char cp_set[256];
        int n = snprintf(
            cp_set, sizeof(cp_set),
            "{\"op\":\"controlPanelSet\",\"autoSyncClipboard\":%s,\"cursorHighlightGlow\":%s,"
            "\"mouseMode\":\"%s\",\"sttProvider\":\"%s\"}",
            ((w->worker_id + round) % 2 == 0) ? "true" : "false",
            ((w->worker_id + round) % 2 == 1) ? "true" : "false",
            ((round % 2) == 0) ? "trackpad" : "direct",
            ((round % 3) == 0) ? "parakeet" : (((round % 3) == 1) ? "whisper" : "android")
        );
        if (n > 0 && (size_t)n < sizeof(cp_set)) {
            hub_handle_ws_message(w->hub, cl, cp_set, (size_t)n);
        }

        const char *ops[] = {
            "{\"provider\":\"antigravity\",\"op\":\"agents\",\"id\":\"tsan-conv-1\"}",
            "{\"provider\":\"antigravity\",\"op\":\"swarm\",\"id\":\"tsan-conv-1\"}",
            "{\"provider\":\"grok\",\"op\":\"search\",\"q\":\"tsan\"}",
            "{\"provider\":\"codex\",\"op\":\"list\"}",
            "{\"provider\":\"claude\",\"op\":\"list\"}"
        };
        for (size_t k = 0u; k < sizeof(ops) / sizeof(ops[0]); k++) {
            hub_handle_ws_message(w->hub, cl, ops[k], strlen(ops[k]));
            atomic_fetch_add_explicit(&w->msgs_sent, 1u, memory_order_relaxed);
        }

        size_t jlen = 0u;
        char *jstr = control_panel_build_json(w->hub, &jlen);
        free(jstr);

        hub_client_detach(w->hub, cl);
    }
    return NULL;
}

static void test_concurrent_ws_clients_and_control_panel(void) {
    char tmp_home[] = "/tmp/fc-tsan-ws-XXXXXX";
    CHECK(mkdtemp(tmp_home) != NULL, "mkdtemp failed");

    char fc_dir[640];
    char grok_dir[640];
    char grok_auth[700];
    (void)snprintf(fc_dir, sizeof(fc_dir), "%s/.fastcontrol", tmp_home);
    (void)snprintf(grok_dir, sizeof(grok_dir), "%s/.grok", tmp_home);
    (void)snprintf(grok_auth, sizeof(grok_auth), "%s/auth.json", grok_dir);
    CHECK(mkdir(fc_dir, 0700) == 0, "mkdir .fastcontrol failed");
    CHECK(mkdir(grok_dir, 0700) == 0, "mkdir .grok failed");
    CHECK(write_text_file(grok_auth, "{}"), "write grok auth failed");

    RelayConfig cfg;
    make_test_config(&cfg, tmp_home, 0);
    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed");
    hub_set_activity_grace_ms(hub, 100u);
    control_panel_init(hub);
    hub_start(hub);

    enum { N_WORKERS = 12 };
    pthread_t threads[N_WORKERS];
    WsWorkerCtx ctxs[N_WORKERS];
    for (int i = 0; i < N_WORKERS; i++) {
        memset(&ctxs[i], 0, sizeof(ctxs[i]));
        ctxs[i].hub = hub;
        ctxs[i].worker_id = i;
        atomic_init(&ctxs[i].msgs_sent, 0u);
        atomic_init(&ctxs[i].frames_rx, 0u);
        CHECK(pthread_create(&threads[i], NULL, ws_churn_worker, &ctxs[i]) == 0, "pthread_create failed");
    }
    for (int i = 0; i < N_WORKERS; i++) {
        (void)pthread_join(threads[i], NULL);
    }

    hub_begin_shutdown(hub);
    hub_stop(hub);
    hub_destroy(hub);
    remove_tmp_tree(tmp_home);
}

/* --- Test 2: Screen Viewer Start/Stop x50 Racing Video, Fast Mouse, And Roam Rebind --- */
typedef struct ScreenStateProbe {
    atomic_int state;
    atomic_uint_fast64_t frames_rx;
} ScreenStateProbe;

static void probe_video_cb(void *ctx,
                           const uint8_t *frame_data,
                           size_t frame_len,
                           uint32_t frame_id,
                           uint64_t pts_us,
                           MdVideoCodec codec,
                           uint16_t width,
                           uint16_t height,
                           uint8_t flags) {
    ScreenStateProbe *p = (ScreenStateProbe *)ctx;
    (void)frame_data;
    (void)frame_id;
    (void)pts_us;
    (void)codec;
    (void)width;
    (void)height;
    (void)flags;
    if (frame_len > 0u) {
        atomic_fetch_add_explicit(&p->frames_rx, 1u, memory_order_relaxed);
    }
}

static void probe_state_cb(void *ctx, MdSessionState state, const MdTelemetrySnapshot *telemetry) {
    ScreenStateProbe *p = (ScreenStateProbe *)ctx;
    (void)telemetry;
    atomic_store_explicit(&p->state, (int)state, memory_order_release);
}

static bool wait_probe_state(const ScreenStateProbe *p, MdSessionState want, uint32_t timeout_ms) {
    uint64_t dl = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < dl) {
        if (atomic_load_explicit(&p->state, memory_order_acquire) == (int)want) {
            return true;
        }
        sleep_ms(3u);
    }
    return atomic_load_explicit(&p->state, memory_order_acquire) == (int)want;
}

typedef struct CycleRaceCtx {
    MdTransport *host_tr;
    MdTransport *cl_tr;
    atomic_bool stop;
    uint32_t base_frame_id;
} CycleRaceCtx;

static void *video_blast_worker(void *arg) {
    CycleRaceCtx *c = (CycleRaceCtx *)arg;
    uint8_t buf[2048];
    memset(buf, 0x3C, sizeof(buf));
    uint32_t fid = c->base_frame_id;
    while (!atomic_load_explicit(&c->stop, memory_order_acquire)) {
        uint32_t cur = fid++;
        (void)md_transport_host_send_video(
            c->host_tr, buf, sizeof(buf), cur, md_now_us(),
            MD_CODEC_HEVC, 1280u, 720u, (cur % 4u == 0u) ? MD_VIDEO_FLAG_KEYFRAME : 0u
        );
        sleep_ms(1u);
    }
    return NULL;
}

static void *mouse_blast_worker(void *arg) {
    CycleRaceCtx *c = (CycleRaceCtx *)arg;
    uint32_t step = 0u;
    while (!atomic_load_explicit(&c->stop, memory_order_acquire)) {
        MdMouseEvent mev;
        memset(&mev, 0, sizeof(mev));
        mev.action = MD_MOUSE_MOVE_ABS;
        mev.x = (int32_t)((step * 37u) % 65535u);
        mev.y = (int32_t)((step * 53u) % 65535u);
        uint8_t wire[32];
        size_t wlen = 0u;
        if (md_input_encode_mouse(&mev, wire, sizeof(wire), &wlen) == MD_OK) {
            (void)md_transport_client_send_mouse_fast(c->cl_tr, wire, wlen);
        }
        if ((step % 5u) == 0u) {
            const char *txt = "ping";
            (void)md_transport_client_send_ctrl(c->cl_tr, MD_CTRL_CLIPBOARD_TEXT, (const uint8_t *)txt, 4u);
        }
        step++;
        sleep_ms(1u);
    }
    return NULL;
}

static void *roam_rebind_worker(void *arg) {
    CycleRaceCtx *c = (CycleRaceCtx *)arg;
    /* Trigger rebind_socket while mouse_blast_worker calls send_mouse_fast */
    (void)md_transport_client_resume(c->cl_tr, true);
    (void)md_transport_client_request_idr(c->cl_tr);
    return NULL;
}

static void test_screen_viewer_50x_roam_and_input_race(void) {
    char tmp_dir[] = "/tmp/fc-tsan-screen-XXXXXX";
    CHECK(mkdtemp(tmp_dir) != NULL, "mkdtemp failed");
    char store_path[640];
    (void)snprintf(store_path, sizeof(store_path), "%s/screen_devices.dat", tmp_dir);

    MdIdentity host_id;
    MdIdentity client_id;
    CHECK(md_identity_generate(&host_id) == MD_OK, "host id gen failed");
    CHECK(md_identity_generate(&client_id) == MD_OK, "client id gen failed");

    MdDeviceStore store;
    md_device_store_init(&store, store_path);
    md_device_store_set_token_fp(&store, "abcdef012345");

    ScreenStateProbe hprobe;
    atomic_init(&hprobe.state, (int)MD_STATE_IDLE);
    atomic_init(&hprobe.frames_rx, 0u);

    MdHostTransportConfig hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.listen_port = 0u;
    hcfg.host_identity = &host_id;
    hcfg.device_store = &store;
    (void)snprintf(hcfg.host_name, sizeof(hcfg.host_name), "TsanHost");
    hcfg.callbacks.user_ctx = &hprobe;
    hcfg.callbacks.on_session_state = probe_state_cb;

    MdTransport *host_tr = NULL;
    CHECK(md_transport_host_create(&hcfg, &host_tr) == MD_OK && host_tr != NULL, "host create failed");
    CHECK(md_transport_host_start(host_tr) == MD_OK, "host start failed");
    uint16_t port = md_transport_get_bound_port(host_tr);
    CHECK(port > 0u, "host port 0");

    uint64_t seq_floor = 0u;
    CHECK(md_transport_host_register_device(host_tr, client_id.x25519_pk, client_id.ed25519_pk,
                                            "TsanPixel", &seq_floor) == MD_OK,
          "register device failed");

    uint64_t next_seq = seq_floor + 1u;
    for (int iter = 0; iter < 50; iter++) {
        ScreenStateProbe cprobe;
        atomic_init(&cprobe.state, (int)MD_STATE_IDLE);
        atomic_init(&cprobe.frames_rx, 0u);

        MdClientTransportConfig ccfg;
        memset(&ccfg, 0, sizeof(ccfg));
        ccfg.client_identity = &client_id;
        memcpy(ccfg.host_x25519_pk, host_id.x25519_pk, MD_KEY_LEN);
        (void)snprintf(ccfg.device_name, sizeof(ccfg.device_name), "TsanPixel");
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
        ccfg.callbacks.user_ctx = &cprobe;
        ccfg.callbacks.on_video_frame = probe_video_cb;
        ccfg.callbacks.on_session_state = probe_state_cb;

        MdTransport *cl_tr = NULL;
        CHECK(md_transport_client_create(&ccfg, &cl_tr) == MD_OK && cl_tr != NULL, "client create failed");
        CHECK(md_transport_client_connect(cl_tr) == MD_OK, "client connect failed");
        CHECK(wait_probe_state(&hprobe, MD_STATE_CONNECTED, 2000u), "host did not connect");

        CycleRaceCtx race;
        race.host_tr = host_tr;
        race.cl_tr = cl_tr;
        atomic_init(&race.stop, false);
        race.base_frame_id = (uint32_t)(iter * 100 + 1);

        pthread_t tv;
        pthread_t tm;
        pthread_t tr_roam;
        bool do_roam = (iter % 2 == 0);
        CHECK(pthread_create(&tv, NULL, video_blast_worker, &race) == 0, "video worker create failed");
        CHECK(pthread_create(&tm, NULL, mouse_blast_worker, &race) == 0, "mouse worker create failed");
        if (do_roam) {
            CHECK(pthread_create(&tr_roam, NULL, roam_rebind_worker, &race) == 0, "roam worker create failed");
        }
        sleep_ms(12u);
        atomic_store_explicit(&race.stop, true, memory_order_release);
        if (do_roam) {
            (void)pthread_join(tr_roam, NULL);
        }
        (void)pthread_join(tm, NULL);
        (void)pthread_join(tv, NULL);

        next_seq = md_transport_client_get_handshake_seq(cl_tr);
        if (iter % 2 == 0) {
            (void)md_transport_client_disconnect(cl_tr);
        } else {
            md_transport_host_disconnect_peer(host_tr);
        }
        md_transport_stop(cl_tr);
        md_transport_destroy(cl_tr);
        CHECK(wait_probe_state(&hprobe, MD_STATE_IDLE, 2000u), "host did not return to IDLE");
    }

    md_transport_stop(host_tr);
    md_transport_destroy(host_tr);
    md_identity_wipe(&host_id);
    md_identity_wipe(&client_id);
    remove_tmp_tree(tmp_dir);
}

/* --- Test 3: Concurrent Voice Dictation PCM Stream + Abrupt Shutdown --- */
typedef struct VoiceWorkerCtx {
    SpeechManager *sp;
    int worker_id;
    atomic_bool *stop_flag;
} VoiceWorkerCtx;

static void *voice_churn_worker(void *arg) {
    VoiceWorkerCtx *v = (VoiceWorkerCtx *)arg;
    uint8_t pcm[2048];
    memset(pcm, 0x11, sizeof(pcm));
    int iter = 0;
    while (!atomic_load_explicit(v->stop_flag, memory_order_acquire) && iter < 40) {
        if ((v->worker_id % 2) == 0) {
            (void)speech_dictate_pcm_chunk(v->sp, pcm, sizeof(pcm), 0u, 0x01u, 0u);
            (void)speech_dictate_pcm_chunk(v->sp, pcm, sizeof(pcm), 0u, 0x00u, 1u);
            (void)speech_dictate_pcm_chunk(v->sp, NULL, 0u, 0u, 0x04u, 2u);
        } else {
            speech_set_provider(v->sp, (iter % 2 == 0) ? "parakeet" : "whisper");
            size_t len = 0u;
            char *json = speech_status_json(v->sp, &len);
            free(json);
            (void)speech_dictate_pcm_chunk(v->sp, pcm, sizeof(pcm), 0u, 0x00u, 77u);
        }
        iter++;
    }
    return NULL;
}

static void test_concurrent_voice_dictation_and_shutdown(void) {
    char tmp_home[] = "/tmp/fc-tsan-voice-XXXXXX";
    CHECK(mkdtemp(tmp_home) != NULL, "mkdtemp failed");
    char fc_dir[640];
    (void)snprintf(fc_dir, sizeof(fc_dir), "%s/.fastcontrol", tmp_home);
    CHECK(mkdir(fc_dir, 0700) == 0, "mkdir .fastcontrol failed");

    SpeechManager *sp = speech_create(tmp_home);
    CHECK(sp != NULL, "speech_create failed");

    atomic_bool stop_flag;
    atomic_init(&stop_flag, false);
    enum { N_VWORKERS = 4 };
    pthread_t vt[N_VWORKERS];
    VoiceWorkerCtx vctx[N_VWORKERS];
    for (int i = 0; i < N_VWORKERS; i++) {
        vctx[i].sp = sp;
        vctx[i].worker_id = i;
        vctx[i].stop_flag = &stop_flag;
        CHECK(pthread_create(&vt[i], NULL, voice_churn_worker, &vctx[i]) == 0, "voice pthread_create failed");
    }

    sleep_ms(30u);
    speech_begin_shutdown(sp);
    atomic_store_explicit(&stop_flag, true, memory_order_release);
    for (int i = 0; i < N_VWORKERS; i++) {
        (void)pthread_join(vt[i], NULL);
    }
    speech_destroy(sp);
    remove_tmp_tree(tmp_home);
}

/* --- Test 4: Concurrent Antigravity Watch/Swarm Ops Racing Mid-Flight hub_stop --- */
typedef struct AgyRaceCtx {
    Hub *hub;
    int worker_id;
    atomic_bool *stop_flag;
} AgyRaceCtx;

static void agy_noop_send(void *ctx, const char *json_utf8, size_t len) {
    (void)ctx;
    (void)json_utf8;
    (void)len;
}

static void agy_noop_close(void *ctx) {
    (void)ctx;
}

static void *agy_race_worker(void *arg) {
    AgyRaceCtx *a = (AgyRaceCtx *)arg;
    Client *cl = hub_client_attach(a->hub, a, agy_noop_send, agy_noop_close, false);
    if (!cl) {
        return NULL;
    }
    char cid[64];
    (void)snprintf(cid, sizeof(cid), "tsan-agy-%d", a->worker_id % 2);
    char open_msg[192];
    char wake_msg[192];
    char swarm_msg[192];
    char agents_msg[192];
    char close_msg[192];
    (void)snprintf(open_msg, sizeof(open_msg), "{\"provider\":\"antigravity\",\"op\":\"open\",\"id\":\"%s\"}", cid);
    (void)snprintf(wake_msg, sizeof(wake_msg), "{\"provider\":\"antigravity\",\"op\":\"wake\",\"id\":\"%s\"}", cid);
    (void)snprintf(swarm_msg, sizeof(swarm_msg), "{\"provider\":\"antigravity\",\"op\":\"swarm\",\"id\":\"%s\"}", cid);
    (void)snprintf(agents_msg, sizeof(agents_msg), "{\"provider\":\"antigravity\",\"op\":\"agents\",\"id\":\"%s\"}", cid);
    (void)snprintf(close_msg, sizeof(close_msg), "{\"provider\":\"antigravity\",\"op\":\"close\",\"id\":\"%s\"}", cid);

    int rounds = 0;
    while (!atomic_load_explicit(a->stop_flag, memory_order_acquire) && rounds < 25) {
        hub_handle_ws_message(a->hub, cl, open_msg, strlen(open_msg));
        hub_handle_ws_message(a->hub, cl, wake_msg, strlen(wake_msg));
        hub_handle_ws_message(a->hub, cl, swarm_msg, strlen(swarm_msg));
        hub_handle_ws_message(a->hub, cl, agents_msg, strlen(agents_msg));
        hub_handle_ws_message(a->hub, cl, close_msg, strlen(close_msg));
        rounds++;
    }
    hub_client_detach(a->hub, cl);
    return NULL;
}

static void test_concurrent_antigravity_watch_and_stop_race(void) {
    for (int trial = 0; trial < 3; trial++) {
        char tmp_home[] = "/tmp/fc-tsan-agy-XXXXXX";
        CHECK(mkdtemp(tmp_home) != NULL, "mkdtemp failed");
        char fc_dir[640];
        (void)snprintf(fc_dir, sizeof(fc_dir), "%s/.fastcontrol", tmp_home);
        CHECK(mkdir(fc_dir, 0700) == 0, "mkdir failed");

        RelayConfig cfg;
        make_test_config(&cfg, tmp_home, 0);
        Hub *hub = hub_create(&cfg);
        CHECK(hub != NULL, "hub_create failed");
        hub_set_activity_grace_ms(hub, 50u);
        hub_start(hub);

        atomic_bool stop_flag;
        atomic_init(&stop_flag, false);
        enum { N_AGY = 6 };
        pthread_t threads[N_AGY];
        AgyRaceCtx ctxs[N_AGY];
        for (int i = 0; i < N_AGY; i++) {
            ctxs[i].hub = hub;
            ctxs[i].worker_id = i;
            ctxs[i].stop_flag = &stop_flag;
            CHECK(pthread_create(&threads[i], NULL, agy_race_worker, &ctxs[i]) == 0, "agy worker create failed");
        }
        sleep_ms(20u);
        /* Begin shutdown while workers are still issuing ops */
        hub_begin_shutdown(hub);
        atomic_store_explicit(&stop_flag, true, memory_order_release);
        for (int i = 0; i < N_AGY; i++) {
            (void)pthread_join(threads[i], NULL);
        }
        hub_stop(hub);
        hub_destroy(hub);
        remove_tmp_tree(tmp_home);
    }
}

/* --- Test 5: Concurrent Loopback HTTP Requests Against Live HttpServer + Mid-Traffic Stop --- */
typedef struct HttpWorkerCtx {
    uint16_t port;
    const char *token;
    atomic_bool *stop_flag;
    atomic_uint_fast64_t ok_count;
} HttpWorkerCtx;

static bool do_http_request(uint16_t port, const char *req_str) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    size_t len = strlen(req_str);
    size_t pos = 0u;
    while (pos < len) {
        ssize_t w = send(fd, req_str + pos, len - pos, 0);
        if (w <= 0) {
            close(fd);
            return false;
        }
        pos += (size_t)w;
    }
    char resp[512];
    ssize_t r = recv(fd, resp, sizeof(resp) - 1u, 0);
    close(fd);
    if (r <= 0) {
        return false;
    }
    resp[r] = '\0';
    return strstr(resp, "200") != NULL;
}

static void *http_load_worker(void *arg) {
    HttpWorkerCtx *h = (HttpWorkerCtx *)arg;
    char get_req[512];
    char del_req[512];
    (void)snprintf(
        get_req, sizeof(get_req),
        "GET /api/control-panel HTTP/1.1\r\n"
        "Host: 127.0.0.1:%u\r\n"
        "Authorization: Bearer %s\r\n"
        "Connection: close\r\n\r\n",
        (unsigned)h->port, h->token
    );
    (void)snprintf(
        del_req, sizeof(del_req),
        "DELETE /api/screen/session HTTP/1.1\r\n"
        "Host: 127.0.0.1:%u\r\n"
        "Authorization: Bearer %s\r\n"
        "Connection: close\r\n\r\n",
        (unsigned)h->port, h->token
    );

    int iter = 0;
    while (!atomic_load_explicit(h->stop_flag, memory_order_acquire) && iter < 20) {
        if (do_http_request(h->port, (iter % 3 == 0) ? del_req : get_req)) {
            atomic_fetch_add_explicit(&h->ok_count, 1u, memory_order_relaxed);
        }
        iter++;
    }
    return NULL;
}

static void test_concurrent_http_requests_and_shutdown(void) {
    char tmp_home[] = "/tmp/fc-tsan-http-XXXXXX";
    CHECK(mkdtemp(tmp_home) != NULL, "mkdtemp failed");
    char fc_dir[640];
    (void)snprintf(fc_dir, sizeof(fc_dir), "%s/.fastcontrol", tmp_home);
    CHECK(mkdir(fc_dir, 0700) == 0, "mkdir failed");

    uint16_t port = pick_free_tcp_port();
    CHECK(port > 0u, "pick_free_tcp_port failed");

    RelayConfig cfg;
    make_test_config(&cfg, tmp_home, (int)port);
    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed");
    control_panel_init(hub);
    hub_start(hub);

    const char *bind_ips[] = {"127.0.0.1"};
    HttpServer *srv = NULL;
    CHECK(http_server_start(hub, NULL, bind_ips, 1u, (int)port, &srv) == STATUS_OK && srv != NULL,
          "http_server_start failed");

    atomic_bool stop_flag;
    atomic_init(&stop_flag, false);
    enum { N_HTTP = 6 };
    pthread_t threads[N_HTTP];
    HttpWorkerCtx ctxs[N_HTTP];
    for (int i = 0; i < N_HTTP; i++) {
        ctxs[i].port = port;
        ctxs[i].token = cfg.token;
        ctxs[i].stop_flag = &stop_flag;
        atomic_init(&ctxs[i].ok_count, 0u);
        CHECK(pthread_create(&threads[i], NULL, http_load_worker, &ctxs[i]) == 0, "http worker create failed");
    }

    sleep_ms(80u);
    /* Stop server while concurrent HTTP workers are actively hitting endpoints */
    http_server_stop(srv);
    atomic_store_explicit(&stop_flag, true, memory_order_release);
    for (int i = 0; i < N_HTTP; i++) {
        (void)pthread_join(threads[i], NULL);
    }

    uint64_t total_ok = 0u;
    for (int i = 0; i < N_HTTP; i++) {
        total_ok += atomic_load_explicit(&ctxs[i].ok_count, memory_order_relaxed);
    }
    CHECK(total_ok > 0u, "expected at least one successful concurrent HTTP request before stop");

    http_server_destroy(srv);
    hub_begin_shutdown(hub);
    hub_stop(hub);
    hub_destroy(hub);
    remove_tmp_tree(tmp_home);
}

int main(void) {
    printf("=== Unified Concurrency And TSan Contention Stress Suite ===\n");
    RUN_TEST(test_concurrent_ws_clients_and_control_panel);
    RUN_TEST(test_screen_viewer_50x_roam_and_input_race);
    RUN_TEST(test_concurrent_voice_dictation_and_shutdown);
    RUN_TEST(test_concurrent_antigravity_watch_and_stop_race);
    RUN_TEST(test_concurrent_http_requests_and_shutdown);
    printf("Unified Concurrency Results: %d Passed, %d Failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
