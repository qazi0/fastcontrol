/*
 * fastcontrol: Native macOS Remote Viewer & SPKI Pin Tests + Live E2E Harness
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include "md_platform_internal.h"
#include "screen/md_input.h"
#include "screen/md_transport.h"
#include "types.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

static int g_failures = 0;

#define EXPECT_TRUE(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        g_failures++; \
    } \
} while (0)

static void remove_temp_tree(const char *path) {
    @autoreleasepool {
        NSString *p = [NSString stringWithUTF8String:path];
        [[NSFileManager defaultManager] removeItemAtPath:p error:nil];
    }
}

static int pick_free_loopback_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_in sin;
    std::memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    int port = 0;
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0) {
        socklen_t sl = sizeof(sin);
        if (getsockname(fd, (struct sockaddr *)&sin, &sl) == 0) {
            port = (int)ntohs(sin.sin_port);
        }
    }
    close(fd);
    return port;
}

static void test_spki_pin_verification(void) {
    char tmp_dir[] = "/tmp/fc-spki-test-XXXXXX";
    EXPECT_TRUE(mkdtemp(tmp_dir) != NULL, "mkdtemp for SPKI test");

    const char *sans[2] = {"127.0.0.1", "localhost"};
    TlsContext *tls = NULL;
    char pin_hex[65];
    RelayStatus st = tls_create(tmp_dir, sans, 2u, &tls, pin_hex);
    EXPECT_TRUE(st == STATUS_OK && tls != NULL, "tls_create succeeded");
    EXPECT_TRUE(std::strlen(pin_hex) == 64u, "pin_hex is 64 chars");

    char cert_path[512];
    std::snprintf(cert_path, sizeof(cert_path), "%s/cert.pem", tmp_dir);
    char parsed_pin[65];
    EXPECT_TRUE(fc_macos_pem_file_spki_pin(cert_path, parsed_pin), "pem file pin extraction succeeded");
    EXPECT_TRUE(std::strcmp(parsed_pin, pin_hex) == 0, "extracted pin matches tls_create byte-for-byte");

    FILE *fp = std::fopen(cert_path, "rb");
    EXPECT_TRUE(fp != NULL, "open cert.pem");
    X509 *cert = fp ? PEM_read_X509(fp, NULL, NULL, NULL) : NULL;
    if (fp) std::fclose(fp);
    EXPECT_TRUE(cert != NULL, "parse X509 cert");

    unsigned char *der = NULL;
    int der_len = cert ? i2d_X509(cert, &der) : 0;
    EXPECT_TRUE(der_len > 0 && der != NULL, "i2d_X509 produced DER");

    EXPECT_TRUE(fc_macos_cert_der_matches_spki_pin(der, (size_t)der_len, pin_hex),
                "exact pin matches DER cert");

    char upper_pin[65];
    for (size_t i = 0u; i < 64u; ++i) {
        char c = pin_hex[i];
        upper_pin[i] = (c >= 'a' && c <= 'f') ? (char)(c - 'a' + 'A') : c;
    }
    upper_pin[64] = '\0';
    EXPECT_TRUE(fc_macos_cert_der_matches_spki_pin(der, (size_t)der_len, upper_pin),
                "uppercase pin matches DER cert");

    char wrong_pin[65];
    std::memcpy(wrong_pin, pin_hex, 65u);
    wrong_pin[0] = (wrong_pin[0] == 'a') ? 'b' : 'a';
    EXPECT_TRUE(!fc_macos_cert_der_matches_spki_pin(der, (size_t)der_len, wrong_pin),
                "1-char tampered pin rejected");
    EXPECT_TRUE(!fc_macos_cert_der_matches_spki_pin(der, (size_t)der_len, "abcd"),
                "short pin rejected");
    const uint8_t garbage[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    EXPECT_TRUE(!fc_macos_cert_der_matches_spki_pin(garbage, sizeof(garbage), pin_hex),
                "corrupt DER rejected");

    OPENSSL_free(der);
    X509_free(cert);
    tls_destroy(tls);
    remove_temp_tree(tmp_dir);
    std::printf("[PASS] test_spki_pin_verification\n");
}

static void test_geometry_and_coordinates(void) {
    double rx = 0, ry = 0, rw = 0, rh = 0;
    /* 16:9 inside 16:10 -> letterbox */
    fc_macos_viewer_compute_video_rect(1440.0, 900.0, 1920u, 1080u, &rx, &ry, &rw, &rh);
    EXPECT_TRUE(std::fabs(rx - 0.0) < 0.01 && std::fabs(ry - 45.0) < 0.01, "letterbox origin");
    EXPECT_TRUE(std::fabs(rw - 1440.0) < 0.01 && std::fabs(rh - 810.0) < 0.01, "letterbox size");

    int32_t nx = -1, ny = -1;
    /* Top-left of video in bottom-up NSView coordinates is (rx, ry + rh) -> (0, 0). */
    EXPECT_TRUE(fc_macos_viewer_map_point(rx, ry + rh, rx, ry, rw, rh, &nx, &ny), "top-left inside");
    EXPECT_TRUE(nx == 0 && ny == 0, "top-left maps to (0, 0)");

    /* Bottom-right of video is (rx + rw, ry) -> (65535, 65535). */
    EXPECT_TRUE(fc_macos_viewer_map_point(rx + rw, ry, rx, ry, rw, rh, &nx, &ny), "bottom-right inside");
    EXPECT_TRUE(nx == 65535 && ny == 65535, "bottom-right maps to (65535, 65535)");

    /* Center maps to ~(32768, 32768). */
    EXPECT_TRUE(fc_macos_viewer_map_point(720.0, 450.0, rx, ry, rw, rh, &nx, &ny), "center inside");
    EXPECT_TRUE(std::abs(nx - 32768) <= 1 && std::abs(ny - 32768) <= 1, "center maps to midpoint");

    /* Above letterbox bar returns inside=false and clamps y to 0. */
    EXPECT_TRUE(!fc_macos_viewer_map_point(720.0, 899.0, rx, ry, rw, rh, &nx, &ny), "letterbox bar outside");
    EXPECT_TRUE(ny == 0, "letterbox bar clamps to top edge");

    /* 4:3 inside 16:9 -> pillarbox */
    fc_macos_viewer_compute_video_rect(1920.0, 1080.0, 1600u, 1200u, &rx, &ry, &rw, &rh);
    EXPECT_TRUE(std::fabs(rx - 240.0) < 0.01 && std::fabs(ry - 0.0) < 0.01, "pillarbox origin");
    EXPECT_TRUE(std::fabs(rw - 1440.0) < 0.01 && std::fabs(rh - 1080.0) < 0.01, "pillarbox size");
    std::printf("[PASS] test_geometry_and_coordinates\n");
}

static void test_swap_cmd_ctrl_translation(void) {
    uint16_t kc = 0;
    uint8_t mods = 0;

    fc_macos_viewer_translate_key(kVK_ANSI_C, MD_MOD_CMD | MD_MOD_SHIFT, false, &kc, &mods);
    EXPECT_TRUE(kc == kVK_ANSI_C && mods == (MD_MOD_CMD | MD_MOD_SHIFT), "no-swap identity");

    fc_macos_viewer_translate_key(kVK_ANSI_C, MD_MOD_CMD | MD_MOD_SHIFT, true, &kc, &mods);
    EXPECT_TRUE(kc == kVK_ANSI_C && mods == (MD_MOD_CTRL | MD_MOD_SHIFT), "swap Cmd+Shift+C -> Ctrl+Shift+C");

    fc_macos_viewer_translate_key(kVK_Command, MD_MOD_CMD, true, &kc, &mods);
    EXPECT_TRUE(kc == kVK_Control && mods == MD_MOD_CTRL, "swap left Command -> Control");

    fc_macos_viewer_translate_key(kVK_Control, MD_MOD_CTRL, true, &kc, &mods);
    EXPECT_TRUE(kc == kVK_Command && mods == MD_MOD_CMD, "swap left Control -> Command");

    fc_macos_viewer_translate_key(kVK_RightCommand, MD_MOD_CMD | MD_MOD_OPT, true, &kc, &mods);
    EXPECT_TRUE(kc == kVK_RightControl && mods == (MD_MOD_CTRL | MD_MOD_OPT), "swap right Command preserving Option");
    std::printf("[PASS] test_swap_cmd_ctrl_translation\n");
}

struct LiveProbeState {
    std::atomic<bool> connected{false};
    std::atomic<bool> failed{false};
    std::atomic<uint32_t> frames{0};
    std::atomic<uint32_t> decoded{0};
    std::atomic<uint32_t> first_idr_bytes{0};
    std::atomic<bool> hw_decode{false};
    std::atomic<uint16_t> width{0};
    std::atomic<uint16_t> height{0};
    MdHardwareDecoder *dec{NULL};
    MdVideoCodec dec_codec{(MdVideoCodec)0};
    std::string platform;
    std::string host_name;
    std::string error_msg;
};

static void probe_on_frame(void *ctx,
                           const uint8_t *annexb,
                           size_t len,
                           uint32_t frame_id,
                           uint64_t pts_us,
                           MdVideoCodec codec,
                           uint16_t width,
                           uint16_t height,
                           uint8_t flags) {
    (void)frame_id; (void)pts_us; (void)flags;
    LiveProbeState *st = (LiveProbeState *)ctx;
    if (!st) return;
    st->frames.fetch_add(1u, std::memory_order_relaxed);
    if ((flags & MD_VIDEO_FLAG_KEYFRAME) != 0u && st->first_idr_bytes.load(std::memory_order_relaxed) == 0u) {
        st->first_idr_bytes.store((uint32_t)len, std::memory_order_relaxed);
    }
    if (width > 0u) st->width.store(width, std::memory_order_relaxed);
    if (height > 0u) st->height.store(height, std::memory_order_relaxed);

    if (!st->dec || st->dec_codec != codec) {
        if (st->dec) {
            md_hw_decoder_destroy(st->dec);
            st->dec = NULL;
        }
        if (md_hw_decoder_create(codec, &st->dec) == MD_OK) {
            st->dec_codec = codec;
        }
    }
    if (st->dec) {
        MdDecodedFrameInfo info;
        if (md_hw_decoder_decode_annexb(st->dec, annexb, len, &info) == MD_OK &&
            info.decoded && info.luma_checksum > 0u) {
            st->decoded.fetch_add(1u, std::memory_order_relaxed);
            if (info.width > 0u) st->width.store((uint16_t)info.width, std::memory_order_relaxed);
            if (info.height > 0u) st->height.store((uint16_t)info.height, std::memory_order_relaxed);
            if (info.hardware_accelerated) {
                st->hw_decode.store(true, std::memory_order_relaxed);
            }
        }
    }
}

static void probe_on_state(void *ctx,
                           const char *phase,
                           const char *platform,
                           const char *host_name,
                           const char *error_msg) {
    LiveProbeState *st = (LiveProbeState *)ctx;
    if (!st || !phase) return;
    if (platform && platform[0]) st->platform = platform;
    if (host_name && host_name[0]) st->host_name = host_name;
    if (std::strcmp(phase, "connected") == 0) {
        st->connected.store(true, std::memory_order_release);
    } else if (std::strcmp(phase, "failed") == 0) {
        st->error_msg = error_msg ? error_msg : "failed";
        st->failed.store(true, std::memory_order_release);
    }
}

static void test_live_loopback_mac_to_mac_e2e(void) {
    char tmp_home[] = "/tmp/fc-mac-e2e-XXXXXX";
    EXPECT_TRUE(mkdtemp(tmp_home) != NULL, "mkdtemp for loopback E2E");
    int http_port = pick_free_loopback_port();
    EXPECT_TRUE(http_port > 0, "picked free loopback HTTP port");

    RelayConfig hcfg;
    std::memset(&hcfg, 0, sizeof(hcfg));
    hcfg.port = http_port;
    hcfg.screen_port = 0u; /* Ephemeral UDP port - never touches 47910! */
    std::snprintf(hcfg.bind_spec, sizeof(hcfg.bind_spec), "127.0.0.1");
    std::snprintf(hcfg.home_dir, sizeof(hcfg.home_dir), "%s", tmp_home);
    std::snprintf(hcfg.host_name, sizeof(hcfg.host_name), "LoopbackMac");
    std::snprintf(hcfg.token, sizeof(hcfg.token), "0123456789abcdef0123456789abcdef0123456789abcdef");
    std::snprintf(hcfg.token_file, sizeof(hcfg.token_file), "%s/.fastcontrol/token", tmp_home);

    Hub *hub = hub_create(&hcfg);
    EXPECT_TRUE(hub != NULL, "hub_create");

    char fp12[13];
    hub_compute_token_fp12(hub, fp12);
    ScreenHost *sh = screen_host_create(hub, 0u, hcfg.home_dir, hcfg.host_name, fp12);
    EXPECT_TRUE(sh != NULL, "screen_host_create on ephemeral UDP port");
    hub_set_screen_host(hub, sh);
    control_panel_init(hub);
    EXPECT_TRUE(screen_host_start(sh) == STATUS_OK, "screen_host_start");
    hub_start(hub);

    const char *bind_ips[1] = {"127.0.0.1"};
    HttpServer *srv = NULL;
    EXPECT_TRUE(http_server_start(hub, NULL, bind_ips, 1u, http_port, &srv) == STATUS_OK,
                "http_server_start on ephemeral HTTP port");

    LiveProbeState probe;
    FcMacViewerConfig vcfg;
    std::memset(&vcfg, 0, sizeof(vcfg));
    std::snprintf(vcfg.server_id, sizeof(vcfg.server_id), "loopback-mac");
    std::snprintf(vcfg.base_url, sizeof(vcfg.base_url), "http://127.0.0.1:%d", http_port);
    std::snprintf(vcfg.token, sizeof(vcfg.token), "%s", hcfg.token);
    std::snprintf(vcfg.host_name, sizeof(vcfg.host_name), "LoopbackMac");
    std::snprintf(vcfg.data_dir, sizeof(vcfg.data_dir), "%s/.fastcontrol", tmp_home);
    vcfg.target_width = 1920u;
    vcfg.target_height = 1080u;
    vcfg.target_fps = 60u;
    vcfg.max_bitrate_kbps = 16000u;
    vcfg.codec = MD_CODEC_HEVC;
    vcfg.preset = MD_QUALITY_CRISP_TEXT;

    FcMacViewerCallbacks cbs;
    std::memset(&cbs, 0, sizeof(cbs));
    cbs.user_ctx = &probe;
    cbs.on_frame = probe_on_frame;
    cbs.on_state = probe_on_state;

    FcMacViewerSession *sess = NULL;
    EXPECT_TRUE(fc_mac_viewer_session_create(&vcfg, &cbs, &sess) == MD_OK && sess != NULL,
                "fc_mac_viewer_session_create");
    EXPECT_TRUE(fc_mac_viewer_session_connect(sess) == MD_OK,
                "fc_mac_viewer_session_connect bootstrap + UDP Noise IK");

    for (int i = 0; i < 60; ++i) {
        if (probe.connected.load(std::memory_order_acquire) &&
            (!CGPreflightScreenCaptureAccess() || probe.decoded.load(std::memory_order_relaxed) >= 2u)) {
            break;
        }
        usleep(50000);
    }

    EXPECT_TRUE(probe.connected.load(std::memory_order_acquire), "viewer reached MD_STATE_CONNECTED");
    EXPECT_TRUE(probe.platform == "darwin", "bootstrap reported darwin platform");

    MdTelemetrySnapshot snap;
    fc_mac_viewer_session_get_telemetry(sess, &snap);
    std::printf("[INFO] loopback Mac-to-Mac: connected=%d frames=%u decoded=%u hw=%d res=%ux%u rtt_us=%u fps=%.1f\n",
                (int)probe.connected.load(),
                (unsigned)probe.frames.load(),
                (unsigned)probe.decoded.load(),
                (int)probe.hw_decode.load(),
                (unsigned)probe.width.load(),
                (unsigned)probe.height.load(),
                (unsigned)snap.rtt_us,
                (double)snap.fps_x10 / 10.0);

    if (CGPreflightScreenCaptureAccess()) {
        EXPECT_TRUE(probe.frames.load(std::memory_order_relaxed) >= 1u, "received live HEVC frames on Mac host");
        EXPECT_TRUE(probe.decoded.load(std::memory_order_relaxed) >= 1u, "decoded live HEVC frames via VideoToolbox");
        EXPECT_TRUE(probe.hw_decode.load(std::memory_order_relaxed), "Apple Silicon hardware decode confirmed");
    }

    fc_mac_viewer_session_disconnect(sess);
    fc_mac_viewer_session_destroy(sess);
    if (probe.dec) {
        md_hw_decoder_destroy(probe.dec);
        probe.dec = NULL;
    }

    hub_begin_shutdown(hub);
    http_server_stop(srv);
    http_server_destroy(srv);
    screen_host_stop(sh);
    hub_set_screen_host(hub, NULL);
    screen_host_destroy(sh);
    hub_stop(hub);
    hub_destroy(hub);
    remove_temp_tree(tmp_home);
    std::printf("[PASS] test_live_loopback_mac_to_mac_e2e\n");
}

static void run_optional_remote_live_e2e(void) {
    const char *url = std::getenv("FASTCONTROL_LIVE_URL");
    const char *tok = std::getenv("FASTCONTROL_LIVE_TOKEN");
    const char *pin = std::getenv("FASTCONTROL_LIVE_PIN");
    if (!url || !url[0] || !tok || !tok[0]) return;

    char tmp_dir[] = "/tmp/fc-remote-e2e-XXXXXX";
    EXPECT_TRUE(mkdtemp(tmp_dir) != NULL, "mkdtemp for remote E2E");

    LiveProbeState probe;
    FcMacViewerConfig vcfg;
    std::memset(&vcfg, 0, sizeof(vcfg));
    std::snprintf(vcfg.server_id, sizeof(vcfg.server_id), "remote-live");
    std::snprintf(vcfg.base_url, sizeof(vcfg.base_url), "%s", url);
    std::snprintf(vcfg.token, sizeof(vcfg.token), "%s", tok);
    if (pin && std::strlen(pin) == 64u) {
        std::snprintf(vcfg.tls_pin, sizeof(vcfg.tls_pin), "%s", pin);
    }
    std::snprintf(vcfg.host_name, sizeof(vcfg.host_name), "RemoteHost");
    std::snprintf(vcfg.data_dir, sizeof(vcfg.data_dir), "%s", tmp_dir);
    vcfg.target_width = 1920u;
    vcfg.target_height = 1080u;
    vcfg.target_fps = 120u;
    vcfg.max_bitrate_kbps = 24000u;
    vcfg.codec = MD_CODEC_HEVC;
    vcfg.preset = MD_QUALITY_CRISP_TEXT;

    FcMacViewerCallbacks cbs;
    std::memset(&cbs, 0, sizeof(cbs));
    cbs.user_ctx = &probe;
    cbs.on_frame = probe_on_frame;
    cbs.on_state = probe_on_state;

    FcMacViewerSession *sess = NULL;
    EXPECT_TRUE(fc_mac_viewer_session_create(&vcfg, &cbs, &sess) == MD_OK && sess != NULL,
                "remote viewer session create");
    uint64_t t0 = md_now_us();
    MdStatus cst = fc_mac_viewer_session_connect(sess);
    EXPECT_TRUE(cst == MD_OK, "remote viewer connect");

    uint64_t first_frame_us = 0u;
    bool sent_reconfig = false;
    uint32_t frames_before_reconfig = 0u;
    for (int i = 0; i < 60; ++i) {
        uint32_t f = probe.frames.load(std::memory_order_relaxed);
        if (f > 0u && first_frame_us == 0u) {
            first_frame_us = md_now_us() - t0;
        }
        /* Simulate full-screen resize reconfigure + mouse sweep mid-stream to prove zero freeze. */
        if (!sent_reconfig && f >= 3u) {
            sent_reconfig = true;
            frames_before_reconfig = f;
            MdStreamConfig sc;
            std::memset(&sc, 0, sizeof(sc));
            sc.target_width = 1920u;
            sc.target_height = 1080u;
            sc.target_fps = 120u;
            sc.max_bitrate_kbps = 28000u;
            sc.codec = MD_CODEC_HEVC;
            sc.preset = MD_QUALITY_CRISP_TEXT;
            sc.hi_dpi = 1u;
            (void)fc_mac_viewer_session_set_stream_config(sess, &sc);
        }
        if (sent_reconfig && (i % 2 == 0)) {
            MdMouseEvent mev;
            std::memset(&mev, 0, sizeof(mev));
            mev.action = MD_MOUSE_MOVE_ABS;
            mev.x = 20000 + (i * 250);
            mev.y = 32768;
            (void)fc_mac_viewer_session_send_mouse(sess, &mev, true);
        }
        if (probe.failed.load(std::memory_order_acquire)) break;
        usleep(50000);
    }

    MdTelemetrySnapshot snap;
    fc_mac_viewer_session_get_telemetry(sess, &snap);
    std::printf("[LIVE_REMOTE_E2E] host=%s platform=%s connected=%d first_frame_ms=%.1f idr_kb=%.1f frames=%u post_reconfig=%u decoded=%u hw_decode=%d res=%ux%u rtt_ms=%.2f cap_enc_ms=%.2f fps=%.1f path=%d\n",
                probe.host_name.c_str(),
                probe.platform.c_str(),
                (int)probe.connected.load(),
                (double)first_frame_us / 1000.0,
                (double)probe.first_idr_bytes.load() / 1024.0,
                (unsigned)probe.frames.load(),
                (unsigned)(probe.frames.load() > frames_before_reconfig ? probe.frames.load() - frames_before_reconfig : 0u),
                (unsigned)probe.decoded.load(),
                (int)probe.hw_decode.load(),
                (unsigned)probe.width.load(),
                (unsigned)probe.height.load(),
                (double)snap.rtt_us / 1000.0,
                (double)snap.capture_encode_us / 1000.0,
                (double)snap.fps_x10 / 10.0,
                (int)snap.active_path);

    EXPECT_TRUE(probe.connected.load(std::memory_order_acquire), "remote live host connected");
    EXPECT_TRUE(probe.decoded.load(std::memory_order_relaxed) >= 1u, "remote live host decoded real hardware HEVC frames");
    EXPECT_TRUE(probe.hw_decode.load(std::memory_order_relaxed), "remote live host used Apple Silicon hardware decoder");
    EXPECT_TRUE(sent_reconfig && probe.frames.load(std::memory_order_relaxed) >= frames_before_reconfig + 5u,
                "remote live host kept streaming smoothly after mid-stream reconfigure + mouse movement");

    fc_mac_viewer_session_disconnect(sess);
    fc_mac_viewer_session_destroy(sess);
    if (probe.dec) {
        md_hw_decoder_destroy(probe.dec);
        probe.dec = NULL;
    }
    remove_temp_tree(tmp_dir);
    std::printf("[PASS] run_optional_remote_live_e2e\n");
}

int main(void) {
    @autoreleasepool {
        test_spki_pin_verification();
        test_geometry_and_coordinates();
        test_swap_cmd_ctrl_translation();
        test_live_loopback_mac_to_mac_e2e();
        run_optional_remote_live_e2e();
    }
    if (g_failures > 0) {
        std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ALL MAC VIEWER TESTS PASSED\n");
    return 0;
}
