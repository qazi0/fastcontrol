/*
 * fastcontrol: Native Windows Remote Viewer, SPKI Pin, Hardware MFT Decoder,
 * And Live Cross-Platform Windows-to-Mac / Loopback E2E Verification Suite
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "md_win_internal.h"
#include "screen/md_input.h"
#include "screen/md_transport.h"
#include "types.h"

#include <openssl/pem.h>
#include <openssl/x509.h>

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

static std::string make_temp_dir(const char *prefix) {
    char tmp_root[MAX_PATH]{};
    DWORD n = GetTempPathA((DWORD)sizeof(tmp_root), tmp_root);
    if (n == 0u || n >= sizeof(tmp_root)) {
        std::snprintf(tmp_root, sizeof(tmp_root), ".");
    }
    char dir[MAX_PATH]{};
    std::snprintf(dir, sizeof(dir), "%s%s_%lu_%u",
                  tmp_root, prefix, (unsigned long)GetCurrentProcessId(),
                  (unsigned int)(GetTickCount64() & 0xFFFFu));
    (void)CreateDirectoryA(dir, nullptr);
    return std::string(dir);
}

static void remove_dir_files(const std::string &dir) {
    std::string pattern = dir + "\\*";
    WIN32_FIND_DATAA fd{};
    HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (std::strcmp(fd.cFileName, ".") == 0 || std::strcmp(fd.cFileName, "..") == 0) continue;
            std::string sub = dir + "\\" + fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
                remove_dir_files(sub);
            } else {
                (void)DeleteFileA(sub.c_str());
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    (void)RemoveDirectoryA(dir.c_str());
}

static int pick_free_loopback_port(void) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    struct sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    int port = 0;
    if (bind(s, reinterpret_cast<struct sockaddr *>(&sin), (int)sizeof(sin)) == 0) {
        int sl = (int)sizeof(sin);
        if (getsockname(s, reinterpret_cast<struct sockaddr *>(&sin), &sl) == 0) {
            port = (int)ntohs(sin.sin_port);
        }
    }
    closesocket(s);
    return port;
}

static void test_spki_pin_verification(void) {
    std::string tmp_dir = make_temp_dir("fc_win_spki");
    const char *sans[2] = {"127.0.0.1", "localhost"};
    TlsContext *tls = nullptr;
    char pin_hex[65]{};
    RelayStatus st = tls_create(tmp_dir.c_str(), sans, 2u, &tls, pin_hex);
    EXPECT_TRUE(st == STATUS_OK && tls != nullptr, "tls_create succeeded");
    EXPECT_TRUE(std::strlen(pin_hex) == 64u, "pin_hex is 64 chars");

    std::string cert_path = tmp_dir + "\\cert.pem";
    char parsed_pin[65]{};
    EXPECT_TRUE(fc_win_pem_file_spki_pin(cert_path.c_str(), parsed_pin),
                "fc_win_pem_file_spki_pin succeeded");
    EXPECT_TRUE(std::strcmp(parsed_pin, pin_hex) == 0,
                "Windows SPKI pin matches tls_create byte-for-byte");

    FILE *fp = std::fopen(cert_path.c_str(), "rb");
    EXPECT_TRUE(fp != nullptr, "open cert.pem");
    X509 *cert = fp ? PEM_read_X509(fp, nullptr, nullptr, nullptr) : nullptr;
    if (fp) std::fclose(fp);
    EXPECT_TRUE(cert != nullptr, "parse X509 cert");

    unsigned char *der = nullptr;
    int der_len = cert ? i2d_X509(cert, &der) : 0;
    EXPECT_TRUE(der_len > 0 && der != nullptr, "i2d_X509 produced DER");

    EXPECT_TRUE(fc_win_cert_der_matches_spki_pin(der, (size_t)der_len, pin_hex),
                "exact pin matches DER cert");

    char upper_pin[65]{};
    for (size_t i = 0u; i < 64u; ++i) {
        char c = pin_hex[i];
        upper_pin[i] = (c >= 'a' && c <= 'f') ? (char)(c - 'a' + 'A') : c;
    }
    EXPECT_TRUE(fc_win_cert_der_matches_spki_pin(der, (size_t)der_len, upper_pin),
                "uppercase pin matches DER cert");

    char wrong_pin[65]{};
    std::memcpy(wrong_pin, pin_hex, 65u);
    wrong_pin[0] = (wrong_pin[0] == 'a') ? 'b' : 'a';
    EXPECT_TRUE(!fc_win_cert_der_matches_spki_pin(der, (size_t)der_len, wrong_pin),
                "1-char tampered pin rejected");
    EXPECT_TRUE(!fc_win_cert_der_matches_spki_pin(der, (size_t)der_len, "abcd"),
                "short pin rejected");
    const uint8_t garbage[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    EXPECT_TRUE(!fc_win_cert_der_matches_spki_pin(garbage, sizeof(garbage), pin_hex),
                "corrupt DER rejected");

    OPENSSL_free(der);
    X509_free(cert);
    tls_destroy(tls);
    remove_dir_files(tmp_dir);
    std::printf("[PASS] test_spki_pin_verification\n");
}

static void test_geometry_and_coordinates(void) {
    double rx = 0, ry = 0, rw = 0, rh = 0;
    /* 16:9 inside 16:10 -> letterbox */
    fc_win_viewer_compute_video_rect(1440.0, 900.0, 1920u, 1080u, &rx, &ry, &rw, &rh);
    EXPECT_TRUE(std::fabs(rx - 0.0) < 0.01 && std::fabs(ry - 45.0) < 0.01, "letterbox origin");
    EXPECT_TRUE(std::fabs(rw - 1440.0) < 0.01 && std::fabs(rh - 810.0) < 0.01, "letterbox size");

    int32_t nx = -1, ny = -1;
    /* Top-left of video in Win32 top-down client coords is (rx, ry) -> (0, 0). */
    EXPECT_TRUE(fc_win_viewer_map_point(rx, ry, rx, ry, rw, rh, &nx, &ny), "top-left inside");
    EXPECT_TRUE(nx == 0 && ny == 0, "top-left maps to (0, 0)");

    /* Bottom-right of video is (rx + rw, ry + rh) -> (65535, 65535). */
    EXPECT_TRUE(fc_win_viewer_map_point(rx + rw, ry + rh, rx, ry, rw, rh, &nx, &ny), "bottom-right inside");
    EXPECT_TRUE(nx == 65535 && ny == 65535, "bottom-right maps to (65535, 65535)");

    /* Center maps to ~(32768, 32768). */
    EXPECT_TRUE(fc_win_viewer_map_point(720.0, 450.0, rx, ry, rw, rh, &nx, &ny), "center inside");
    EXPECT_TRUE(std::abs(nx - 32768) <= 1 && std::abs(ny - 32768) <= 1, "center maps to midpoint");

    /* Above letterbox bar returns inside=false and clamps y to 0. */
    EXPECT_TRUE(!fc_win_viewer_map_point(720.0, 10.0, rx, ry, rw, rh, &nx, &ny), "letterbox bar outside");
    EXPECT_TRUE(ny == 0, "letterbox bar clamps to top edge");

    /* 4:3 inside 16:9 -> pillarbox */
    fc_win_viewer_compute_video_rect(1920.0, 1080.0, 1600u, 1200u, &rx, &ry, &rw, &rh);
    EXPECT_TRUE(std::fabs(rx - 240.0) < 0.01 && std::fabs(ry - 0.0) < 0.01, "pillarbox origin");
    EXPECT_TRUE(std::fabs(rw - 1440.0) < 0.01 && std::fabs(rh - 1080.0) < 0.01, "pillarbox size");
    std::printf("[PASS] test_geometry_and_coordinates\n");
}

static void test_vk_mapping_and_swap_ctrl_cmd(void) {
    uint16_t kc = 0;
    EXPECT_TRUE(fc_win_vk_to_mac_keycode('C', 0u, &kc) && kc == 0x08u, "VK 'C' -> kVK_ANSI_C");
    EXPECT_TRUE(fc_win_vk_to_mac_keycode(VK_RETURN, 0u, &kc) && kc == 0x24u, "VK_RETURN -> kVK_Return");
    EXPECT_TRUE(fc_win_vk_to_mac_keycode(VK_ESCAPE, 0u, &kc) && kc == 0x35u, "VK_ESCAPE -> kVK_Escape");
    EXPECT_TRUE(fc_win_vk_to_mac_keycode(VK_LCONTROL, 0u, &kc) && kc == 0x3Bu, "VK_LCONTROL -> kVK_Control");
    EXPECT_TRUE(fc_win_vk_to_mac_keycode(VK_LWIN, 0x01000000u, &kc) && kc == 0x37u, "VK_LWIN -> kVK_Command");
    EXPECT_TRUE(fc_win_vk_to_mac_keycode(VK_LEFT, 0x01000000u, &kc) && kc == 0x7Bu, "VK_LEFT -> kVK_LeftArrow");

    uint16_t out_kc = 0;
    uint8_t out_mods = 0;
    fc_win_viewer_translate_key(0x08u, MD_MOD_CTRL | MD_MOD_SHIFT, false, &out_kc, &out_mods);
    EXPECT_TRUE(out_kc == 0x08u && out_mods == (MD_MOD_CTRL | MD_MOD_SHIFT), "no-swap identity");

    fc_win_viewer_translate_key(0x08u, MD_MOD_CTRL | MD_MOD_SHIFT, true, &out_kc, &out_mods);
    EXPECT_TRUE(out_kc == 0x08u && out_mods == (MD_MOD_CMD | MD_MOD_SHIFT), "swap Ctrl+Shift+C -> Cmd+Shift+C");

    fc_win_viewer_translate_key(0x3Bu, MD_MOD_CTRL, true, &out_kc, &out_mods);
    EXPECT_TRUE(out_kc == 0x37u && out_mods == MD_MOD_CMD, "swap left Control -> Command");

    fc_win_viewer_translate_key(0x37u, MD_MOD_CMD, true, &out_kc, &out_mods);
    EXPECT_TRUE(out_kc == 0x3Bu && out_mods == MD_MOD_CTRL, "swap left Command -> Control");
    std::printf("[PASS] test_vk_mapping_and_swap_ctrl_cmd\n");
}

static void test_decoder_codec_probe(void) {
    bool h264_ok = fc_win_decoder_supports_codec(MD_CODEC_H264);
    bool hevc_ok = fc_win_decoder_supports_codec(MD_CODEC_HEVC);
    std::printf("[INFO] Windows MFT decoder support: H264=%d HEVC=%d\n", (int)h264_ok, (int)hevc_ok);
    EXPECT_TRUE(h264_ok, "built-in Microsoft H.264 MFT decoder must be available on Windows");
    std::printf("[PASS] test_decoder_codec_probe\n");
}

struct WinProbeState {
    std::atomic<bool> connected{false};
    std::atomic<bool> failed{false};
    std::atomic<uint32_t> frames{0};
    std::atomic<uint32_t> decoded{0};
    std::atomic<bool> hw_decode{false};
    std::atomic<uint32_t> width{0};
    std::atomic<uint32_t> height{0};
    std::atomic<uint64_t> last_luma{0};
    FcWinTestDecoder *dec{nullptr};
    MdVideoCodec dec_codec{(MdVideoCodec)0};
    std::string platform;
    std::string host_name;
    std::string error_msg;
};

static void win_probe_on_frame(void *ctx,
                               const uint8_t *annexb,
                               size_t len,
                               uint32_t frame_id,
                               uint64_t pts_us,
                               MdVideoCodec codec,
                               uint16_t width,
                               uint16_t height,
                               uint8_t flags) {
    (void)frame_id;
    (void)flags;
    WinProbeState *st = static_cast<WinProbeState *>(ctx);
    if (!st) return;
    st->frames.fetch_add(1u, std::memory_order_relaxed);
    if (width > 0u) st->width.store(width, std::memory_order_relaxed);
    if (height > 0u) st->height.store(height, std::memory_order_relaxed);

    if (!st->dec || st->dec_codec != codec) {
        if (st->dec) {
            fc_win_test_decoder_destroy(st->dec);
            st->dec = nullptr;
        }
        if (fc_win_test_decoder_create(codec, &st->dec) == MD_OK) {
            st->dec_codec = codec;
        }
    }
    if (st->dec) {
        FcWinDecodedInfo info{};
        if (fc_win_test_decoder_decode(st->dec, annexb, len, pts_us, &info) == MD_OK && info.decoded) {
            st->decoded.fetch_add(1u, std::memory_order_relaxed);
            if (info.width > 0u) st->width.store(info.width, std::memory_order_relaxed);
            if (info.height > 0u) st->height.store(info.height, std::memory_order_relaxed);
            if (info.hardware_accelerated) st->hw_decode.store(true, std::memory_order_relaxed);
            if (info.luma_checksum > 0u) st->last_luma.store(info.luma_checksum, std::memory_order_relaxed);
        }
    }
}

static void win_probe_on_state(void *ctx,
                               const char *phase,
                               const char *platform,
                               const char *host_name,
                               const char *error_msg) {
    WinProbeState *st = static_cast<WinProbeState *>(ctx);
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

static void test_live_loopback_win_to_win_e2e(void) {
    std::string tmp_home = make_temp_dir("fc_win_e2e");
    int http_port = pick_free_loopback_port();
    EXPECT_TRUE(http_port > 0, "picked free loopback HTTP port");

    RelayConfig hcfg{};
    hcfg.port = http_port;
    hcfg.screen_port = 0u; /* Ephemeral UDP port - never collides with live port 47910. */
    std::snprintf(hcfg.bind_spec, sizeof(hcfg.bind_spec), "127.0.0.1");
    std::snprintf(hcfg.home_dir, sizeof(hcfg.home_dir), "%s", tmp_home.c_str());
    std::snprintf(hcfg.host_name, sizeof(hcfg.host_name), "LoopbackWin");
    std::snprintf(hcfg.token, sizeof(hcfg.token), "0123456789abcdef0123456789abcdef0123456789abcdef");
    std::snprintf(hcfg.token_file, sizeof(hcfg.token_file), "%s\\.fastcontrol\\token", tmp_home.c_str());

    Hub *hub = hub_create(&hcfg);
    EXPECT_TRUE(hub != nullptr, "hub_create");

    char fp12[13]{};
    hub_compute_token_fp12(hub, fp12);
    ScreenHost *sh = screen_host_create(hub, 0u, hcfg.home_dir, hcfg.host_name, fp12);
    EXPECT_TRUE(sh != nullptr, "screen_host_create");
    hub_set_screen_host(hub, sh);
    control_panel_init(hub);
    EXPECT_TRUE(screen_host_start(sh) == STATUS_OK, "screen_host_start");
    hub_start(hub);

    const char *bind_ips[1] = {"127.0.0.1"};
    HttpServer *srv = nullptr;
    EXPECT_TRUE(http_server_start(hub, nullptr, bind_ips, 1u, http_port, &srv) == STATUS_OK,
                "http_server_start");

    WinProbeState probe;
    FcWinViewerConfig vcfg{};
    std::snprintf(vcfg.server_id, sizeof(vcfg.server_id), "loopback-win");
    std::snprintf(vcfg.base_url, sizeof(vcfg.base_url), "http://127.0.0.1:%d", http_port);
    std::snprintf(vcfg.token, sizeof(vcfg.token), "%s", hcfg.token);
    std::snprintf(vcfg.host_name, sizeof(vcfg.host_name), "LoopbackWin");
    std::snprintf(vcfg.data_dir, sizeof(vcfg.data_dir), "%s\\.fastcontrol", tmp_home.c_str());
    vcfg.target_width = 1920u;
    vcfg.target_height = 1080u;
    vcfg.target_fps = 60u;
    vcfg.max_bitrate_kbps = 16000u;
    vcfg.codec = fc_win_decoder_supports_codec(MD_CODEC_HEVC) ? MD_CODEC_HEVC : MD_CODEC_H264;
    vcfg.preset = MD_QUALITY_CRISP_TEXT;

    FcWinViewerCallbacks cbs{};
    cbs.user_ctx = &probe;
    cbs.on_frame = win_probe_on_frame;
    cbs.on_state = win_probe_on_state;

    FcWinViewerSession *sess = nullptr;
    EXPECT_TRUE(fc_win_viewer_session_create(&vcfg, &cbs, &sess) == MD_OK && sess != nullptr,
                "fc_win_viewer_session_create");
    EXPECT_TRUE(fc_win_viewer_session_connect(sess) == MD_OK,
                "fc_win_viewer_session_connect");

    for (int i = 0; i < 60; ++i) {
        if (probe.connected.load(std::memory_order_acquire) &&
            probe.decoded.load(std::memory_order_relaxed) >= 2u) {
            break;
        }
        if (probe.failed.load(std::memory_order_acquire)) break;
        Sleep(50u);
    }

    MdTelemetrySnapshot snap{};
    fc_win_viewer_session_get_telemetry(sess, &snap);
    std::printf("[INFO] loopback Win-to-Win: connected=%d platform=%s frames=%u decoded=%u hw=%d res=%ux%u rtt_us=%u fps=%.1f luma=%llu\n",
                (int)probe.connected.load(),
                probe.platform.c_str(),
                (unsigned)probe.frames.load(),
                (unsigned)probe.decoded.load(),
                (int)probe.hw_decode.load(),
                (unsigned)probe.width.load(),
                (unsigned)probe.height.load(),
                (unsigned)snap.rtt_us,
                (double)snap.fps_x10 / 10.0,
                (unsigned long long)probe.last_luma.load());

    EXPECT_TRUE(probe.connected.load(std::memory_order_acquire), "loopback viewer reached connected");
    EXPECT_TRUE(probe.platform == "windows", "loopback host reported windows platform");

    fc_win_viewer_session_disconnect(sess);
    fc_win_viewer_session_destroy(sess);
    if (probe.dec) {
        fc_win_test_decoder_destroy(probe.dec);
        probe.dec = nullptr;
    }

    hub_begin_shutdown(hub);
    http_server_stop(srv);
    http_server_destroy(srv);
    screen_host_stop(sh);
    hub_set_screen_host(hub, nullptr);
    screen_host_destroy(sh);
    hub_stop(hub);
    hub_destroy(hub);
    remove_dir_files(tmp_home);
    std::printf("[PASS] test_live_loopback_win_to_win_e2e\n");
}

static void run_optional_remote_live_e2e(void) {
    const char *url = std::getenv("FASTCONTROL_LIVE_URL");
    const char *tok = std::getenv("FASTCONTROL_LIVE_TOKEN");
    const char *pin = std::getenv("FASTCONTROL_LIVE_PIN");
    if (!url || !url[0] || !tok || !tok[0]) return;

    std::string tmp_dir = make_temp_dir("fc_win_remote_e2e");

    WinProbeState probe;
    FcWinViewerConfig vcfg{};
    std::snprintf(vcfg.server_id, sizeof(vcfg.server_id), "remote-live");
    std::snprintf(vcfg.base_url, sizeof(vcfg.base_url), "%s", url);
    std::snprintf(vcfg.token, sizeof(vcfg.token), "%s", tok);
    if (pin && std::strlen(pin) == 64u) {
        std::snprintf(vcfg.tls_pin, sizeof(vcfg.tls_pin), "%s", pin);
    }
    std::snprintf(vcfg.host_name, sizeof(vcfg.host_name), "RemoteHost");
    std::snprintf(vcfg.data_dir, sizeof(vcfg.data_dir), "%s", tmp_dir.c_str());
    vcfg.target_width = 1920u;
    vcfg.target_height = 1080u;
    vcfg.target_fps = 120u;
    vcfg.max_bitrate_kbps = 24000u;
    vcfg.codec = fc_win_decoder_supports_codec(MD_CODEC_HEVC) ? MD_CODEC_HEVC : MD_CODEC_H264;
    vcfg.preset = MD_QUALITY_CRISP_TEXT;

    FcWinViewerCallbacks cbs{};
    cbs.user_ctx = &probe;
    cbs.on_frame = win_probe_on_frame;
    cbs.on_state = win_probe_on_state;

    FcWinViewerSession *sess = nullptr;
    EXPECT_TRUE(fc_win_viewer_session_create(&vcfg, &cbs, &sess) == MD_OK && sess != nullptr,
                "remote viewer session create");
    uint64_t t0 = md_now_us();
    MdStatus cst = fc_win_viewer_session_connect(sess);
    EXPECT_TRUE(cst == MD_OK, "remote viewer connect");

    uint64_t first_frame_us = 0u;
    for (int i = 0; i < 80; ++i) {
        if (probe.frames.load(std::memory_order_relaxed) > 0u && first_frame_us == 0u) {
            first_frame_us = md_now_us() - t0;
        }
        if (probe.failed.load(std::memory_order_acquire)) break;
        if (probe.decoded.load(std::memory_order_relaxed) >= 15u && i >= 30) break;
        Sleep(50u);
    }

    MdTelemetrySnapshot snap{};
    fc_win_viewer_session_get_telemetry(sess, &snap);
    std::printf("[LIVE_REMOTE_WIN_E2E] host=%s platform=%s codec=%s connected=%d first_frame_ms=%.1f frames=%u decoded=%u hw_decode=%d res=%ux%u rtt_ms=%.2f fps=%.1f path=%d luma=%llu err=%s\n",
                probe.host_name.c_str(),
                probe.platform.c_str(),
                vcfg.codec == MD_CODEC_HEVC ? "hevc" : "h264",
                (int)probe.connected.load(),
                (double)first_frame_us / 1000.0,
                (unsigned)probe.frames.load(),
                (unsigned)probe.decoded.load(),
                (int)probe.hw_decode.load(),
                (unsigned)probe.width.load(),
                (unsigned)probe.height.load(),
                (double)snap.rtt_us / 1000.0,
                (double)snap.fps_x10 / 10.0,
                (int)snap.active_path,
                (unsigned long long)probe.last_luma.load(),
                probe.error_msg.c_str());

    EXPECT_TRUE(probe.connected.load(std::memory_order_acquire), "remote live host connected");
    EXPECT_TRUE(probe.frames.load(std::memory_order_relaxed) >= 1u, "remote live host received video frames");
    EXPECT_TRUE(probe.decoded.load(std::memory_order_relaxed) >= 1u, "remote live host decoded real video frames");

    fc_win_viewer_session_disconnect(sess);
    fc_win_viewer_session_destroy(sess);
    if (probe.dec) {
        fc_win_test_decoder_destroy(probe.dec);
        probe.dec = nullptr;
    }
    remove_dir_files(tmp_dir);
    std::printf("[PASS] run_optional_remote_live_e2e\n");
}

int main(void) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    fc_win32_net_init();
    test_spki_pin_verification();
    test_geometry_and_coordinates();
    test_vk_mapping_and_swap_ctrl_cmd();
    test_decoder_codec_probe();
    test_live_loopback_win_to_win_e2e();
    run_optional_remote_live_e2e();

    if (g_failures > 0) {
        std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ALL WINDOWS VIEWER TESTS PASSED\n");
    return 0;
}
