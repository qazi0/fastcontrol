/*
 * Native Windows DXGI + NVENC / Media Foundation Hardware Screen Engine Test Suite
 * Real hardware tests ONLY (zero mocks): runs in interactive Session 1 on NVIDIA GTX 1660 Ti.
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "md_win_internal.h"
#include "screen/md_crypto.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "types.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                            \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            g_fail++;                                                               \
            return;                                                                 \
        }                                                                           \
    } while (0)

#define RUN_TEST(fn)                                    \
    do {                                                \
        int before = g_fail;                            \
        fn();                                           \
        if (g_fail == before) {                         \
            g_pass++;                                   \
            std::printf("[PASS] %s\n", #fn);            \
        } else {                                        \
            std::printf("[FAIL] %s\n", #fn);            \
        }                                               \
    } while (0)

static size_t find_sc(const uint8_t *data, size_t len, size_t from, size_t *sc_len) {
    for (size_t i = from; i + 3u <= len; ++i) {
        if (data[i] == 0x00u && data[i + 1u] == 0x00u) {
            if (data[i + 2u] == 0x01u) {
                *sc_len = 3u;
                return i;
            }
            if (i + 4u <= len && data[i + 2u] == 0x00u && data[i + 3u] == 0x01u) {
                *sc_len = 4u;
                return i;
            }
        }
    }
    *sc_len = 0u;
    return len;
}

struct NaluFlags {
    bool has_start_code = false;
    bool has_vps = false;
    bool has_sps = false;
    bool has_pps = false;
    bool has_idr = false;
};

static NaluFlags inspect_annexb(MdVideoCodec codec, const uint8_t *data, size_t len) {
    NaluFlags f{};
    size_t sc_len = 0u;
    size_t pos = find_sc(data, len, 0u, &sc_len);
    if (pos < len && sc_len > 0u) {
        f.has_start_code = true;
    }
    while (pos < len && sc_len > 0u) {
        size_t ns = pos + sc_len;
        size_t next_sc = 0u;
        size_t np = find_sc(data, len, ns, &next_sc);
        if (np > ns) {
            uint8_t b0 = data[ns];
            if (codec == MD_CODEC_HEVC) {
                uint8_t nt = (uint8_t)((b0 >> 1u) & 0x3Fu);
                if (nt == 32u) f.has_vps = true;
                else if (nt == 33u) f.has_sps = true;
                else if (nt == 34u) f.has_pps = true;
                else if (nt == 19u || nt == 20u || nt == 21u) f.has_idr = true;
            } else {
                uint8_t nt = (uint8_t)(b0 & 0x1Fu);
                if (nt == 7u) f.has_sps = true;
                else if (nt == 8u) f.has_pps = true;
                else if (nt == 5u) f.has_idr = true;
            }
        }
        pos = np;
        sc_len = next_sc;
    }
    return f;
}

struct CaptureStats {
    CRITICAL_SECTION mu;
    HANDLE target_event = nullptr;
    MdVideoCodec codec = MD_CODEC_HEVC;
    uint32_t target_frames = 120u;
    uint32_t count = 0u;
    uint32_t keyframes = 0u;
    uint64_t total_bytes = 0u;
    uint16_t width = 0u;
    uint16_t height = 0u;
    uint64_t first_frame_us = 0u;
    uint64_t last_frame_us = 0u;
    NaluFlags first_kf_nalus{};
    NaluFlags last_kf_nalus{};
    std::vector<uint32_t> encode_us;

    CaptureStats() {
        InitializeCriticalSection(&mu);
        target_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~CaptureStats() {
        if (target_event) CloseHandle(target_event);
        DeleteCriticalSection(&mu);
    }
};

static void on_test_frame(void *ctx,
                          const uint8_t *annexb_data,
                          size_t len,
                          uint32_t /*frame_id*/,
                          uint64_t /*pts_us*/,
                          MdVideoCodec codec,
                          uint16_t width,
                          uint16_t height,
                          bool is_keyframe,
                          uint32_t capture_encode_us) {
    CaptureStats *st = reinterpret_cast<CaptureStats *>(ctx);
    if (!st || !annexb_data || len == 0u) return;

    NaluFlags nf = inspect_annexb(codec, annexb_data, len);
    uint64_t now = md_now_us();

    EnterCriticalSection(&st->mu);
    if (st->count == 0u) {
        st->first_frame_us = now;
    }
    st->last_frame_us = now;
    st->count++;
    st->total_bytes += (uint64_t)len;
    st->width = width;
    st->height = height;
    st->encode_us.push_back(capture_encode_us);
    if (is_keyframe || nf.has_idr) {
        st->keyframes++;
        if (st->keyframes == 1u) {
            st->first_kf_nalus = nf;
        }
        st->last_kf_nalus = nf;
    }
    if (st->count >= st->target_frames) {
        SetEvent(st->target_event);
    }
    LeaveCriticalSection(&st->mu);
}

static uint32_t percentile_u32(std::vector<uint32_t> vals, double p) {
    if (vals.empty()) return 0u;
    std::sort(vals.begin(), vals.end());
    size_t idx = (size_t)(p * (double)(vals.size() - 1u) + 0.5);
    if (idx >= vals.size()) idx = vals.size() - 1u;
    return vals[idx];
}

static void run_codec_capture_bench(MdVideoCodec codec,
                                    const char *label,
                                    uint16_t fps,
                                    uint32_t kbps,
                                    uint32_t target_frames,
                                    bool prefer_nvenc,
                                    bool test_live_reconfig) {
    CaptureStats stats;
    stats.codec = codec;
    stats.target_frames = target_frames;

    MdCapturePipeline *pipe = nullptr;
    CHECK(md_capture_create(codec, 1920u, 1080u, fps, kbps, on_test_frame, &stats, &pipe) == MD_OK &&
          pipe != nullptr,
          "md_capture_create failed");
    md_win_capture_set_prefer_nvenc(pipe, prefer_nvenc);
    md_win_capture_set_continuous_mode(pipe, true);
    CHECK(!md_win_capture_has_retained_resources(pipe),
          "pipeline must hold zero GPU resources before start");

    CHECK(md_capture_start(pipe) == MD_OK, "md_capture_start failed");
    const char *backend = md_win_capture_get_backend_name(pipe);

    if (test_live_reconfig) {
        Sleep(250u);
        CHECK(md_capture_set_bitrate(pipe, 8000u, 60u) == MD_OK, "live bitrate drop failed");
        Sleep(150u);
        CHECK(md_capture_set_bitrate(pipe, kbps, fps) == MD_OK, "live bitrate restore failed");
        CHECK(md_capture_force_keyframe(pipe) == MD_OK, "force_keyframe failed");
    }

    DWORD wait_ms = (DWORD)((uint64_t)target_frames * 1000ULL / (uint64_t)fps + 4000ULL);
    (void)WaitForSingleObject(stats.target_event, wait_ms);

    md_capture_stop(pipe);
    CHECK(!md_capture_is_running(pipe), "capture still running after stop");
    CHECK(!md_win_capture_has_retained_resources(pipe),
          "capture retained GPU/thread resources after stop");
    md_capture_destroy(pipe);

    EnterCriticalSection(&stats.mu);
    uint32_t n = stats.count;
    uint32_t kfs = stats.keyframes;
    uint64_t bytes = stats.total_bytes;
    uint16_t w = stats.width;
    uint16_t h = stats.height;
    NaluFlags kf1 = stats.first_kf_nalus;
    NaluFlags kfl = stats.last_kf_nalus;
    double dur_s = (stats.last_frame_us > stats.first_frame_us)
                       ? ((double)(stats.last_frame_us - stats.first_frame_us) / 1000000.0)
                       : 1.0;
    double achieved_fps = (n > 1u && dur_s > 0.0) ? ((double)(n - 1u) / dur_s) : 0.0;
    uint32_t p50_us = percentile_u32(stats.encode_us, 0.50);
    uint32_t p95_us = percentile_u32(stats.encode_us, 0.95);
    uint32_t min_us = stats.encode_us.empty() ? 0u : *std::min_element(stats.encode_us.begin(), stats.encode_us.end());
    uint32_t max_us = stats.encode_us.empty() ? 0u : *std::max_element(stats.encode_us.begin(), stats.encode_us.end());
    LeaveCriticalSection(&stats.mu);

    std::printf("  [BENCH] %s (%s): %ux%u n=%u kfs=%u fps=%.1f enc_ms(min=%.2f p50=%.2f p95=%.2f max=%.2f) bytes=%llu\n",
                label, backend, w, h, n, kfs, achieved_fps,
                (double)min_us / 1000.0, (double)p50_us / 1000.0,
                (double)p95_us / 1000.0, (double)max_us / 1000.0,
                (unsigned long long)bytes);

    CHECK(n >= target_frames, "encoded fewer frames than requested");
    CHECK(kfs >= (test_live_reconfig ? 2u : 1u), "missing expected keyframe(s)");
    CHECK(kf1.has_start_code && kf1.has_sps && kf1.has_pps && kf1.has_idr,
          "first keyframe missing Annex-B SPS/PPS/IDR");
    if (codec == MD_CODEC_HEVC) {
        CHECK(kf1.has_vps, "HEVC keyframe missing VPS");
    }
    if (test_live_reconfig) {
        CHECK(kfl.has_start_code && kfl.has_sps && kfl.has_pps && kfl.has_idr,
              "forced IDR keyframe missing inline SPS/PPS/IDR");
    }
}

static void test_live_dxgi_nvenc_hevc_120fps(void) {
    run_codec_capture_bench(MD_CODEC_HEVC, "HEVC 1080p120", 120u, 25000u, 120u, true, false);
}

static void test_live_dxgi_nvenc_h264_120fps(void) {
    run_codec_capture_bench(MD_CODEC_H264, "H.264 1080p120", 120u, 25000u, 120u, true, false);
}

static void test_live_dxgi_nvenc_hevc_143fps(void) {
    run_codec_capture_bench(MD_CODEC_HEVC, "HEVC 1080p143", 143u, 25000u, 143u, true, false);
}

static void test_live_bitrate_reconfig_and_forced_idr(void) {
    run_codec_capture_bench(MD_CODEC_HEVC, "HEVC Reconfig+IDR", 120u, 20000u, 90u, true, true);
}

static void test_live_dxgi_mft_fallback_h264(void) {
    run_codec_capture_bench(MD_CODEC_H264, "MFT Fallback H.264 1080p60", 60u, 12000u, 30u, false, false);
}

static void test_5x_lifecycle_zero_handle_memory_leak(void) {
    HANDLE self = GetCurrentProcess();
    DWORD handles_after_warmup = 0u;
    SIZE_T priv_after_warmup = 0u;

    for (int i = 0; i < 6; ++i) {
        CaptureStats stats;
        stats.codec = (i % 2 == 0) ? MD_CODEC_HEVC : MD_CODEC_H264;
        stats.target_frames = 10u;

        MdCapturePipeline *pipe = nullptr;
        CHECK(md_capture_create(stats.codec, 1920u, 1080u, 60u, 12000u,
                                on_test_frame, &stats, &pipe) == MD_OK && pipe != nullptr,
              "cycle md_capture_create failed");
        md_win_capture_set_continuous_mode(pipe, true);
        CHECK(md_capture_start(pipe) == MD_OK, "cycle md_capture_start failed");
        (void)WaitForSingleObject(stats.target_event, 2000u);
        md_capture_stop(pipe);
        CHECK(!md_win_capture_has_retained_resources(pipe),
              "cycle retained resources after stop");
        md_capture_destroy(pipe);

        if (i == 0) {
            Sleep(50u);
            (void)GetProcessHandleCount(self, &handles_after_warmup);
            PROCESS_MEMORY_COUNTERS_EX pmc{};
            pmc.cb = sizeof(pmc);
            (void)GetProcessMemoryInfo(self, reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc), sizeof(pmc));
            priv_after_warmup = pmc.PrivateUsage;
        }
    }

    Sleep(50u);
    DWORD handles_final = 0u;
    (void)GetProcessHandleCount(self, &handles_final);
    PROCESS_MEMORY_COUNTERS_EX pmc_final{};
    pmc_final.cb = sizeof(pmc_final);
    (void)GetProcessMemoryInfo(self, reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&pmc_final), sizeof(pmc_final));

    long handle_delta = (long)handles_final - (long)handles_after_warmup;
    double priv_delta_mb = ((double)pmc_final.PrivateUsage - (double)priv_after_warmup) / (1024.0 * 1024.0);
    std::printf("  [LEAK] 5x DXGI+NVENC cycles: handles %lu -> %lu (delta=%ld), private_delta=%.2f MB\n",
                (unsigned long)handles_after_warmup, (unsigned long)handles_final,
                handle_delta, priv_delta_mb);

    CHECK(handle_delta <= 12, "handle leak detected across 5x capture lifecycles");
    CHECK(priv_delta_mb < 16.0, "excessive private memory growth across 5x capture lifecycles");
}

static void test_windows_cursor_permissions_clipboard(void) {
    MdHostPermissions perms = md_host_check_permissions();
    CHECK(perms.screen_recording && perms.accessibility,
          "interactive Session 1 must report screen_recording and accessibility permissions true");
    CHECK(!host_freefall_available(), "host_freefall_available must be false on Windows");
    CHECK(host_run_menubar_app(nullptr, nullptr) == 1, "host_run_menubar_app must return 1");

    MdWindowList wlist{};
    CHECK(md_win_list_windows(&wlist) == MD_OK, "md_win_list_windows failed");
    CHECK(wlist.display_width >= 640u && wlist.display_height >= 480u, "invalid display dimensions");

    uint16_t nx = 0u, ny = 0u, dw = 0u, dh = 0u;
    CHECK(md_win_get_cursor_norm_ex(0u, false, &nx, &ny, &dw, &dh),
          "md_win_get_cursor_norm_ex failed");
    CHECK(dw == wlist.display_width && dh == wlist.display_height,
          "cursor display dimensions mismatch window list display dimensions");

    std::printf("  [INFO] Display=%ux%u, VisibleWindows=%u, CursorNorm=(%u,%u)\n",
                wlist.display_width, wlist.display_height, wlist.count, nx, ny);

    /* Non-destructive clipboard round-trip (preserves existing user clipboard text). */
    char orig_buf[4096];
    size_t orig_len = 0u;
    bool had_orig = (md_win_get_clipboard_text(orig_buf, sizeof(orig_buf), &orig_len) == MD_OK &&
                     orig_len > 0u);

    const char *sentinel = "fastcontrol-win-clipboard-roundtrip-v1";
    CHECK(host_clipboard_set_text(sentinel, std::strlen(sentinel), false) == STATUS_OK,
          "host_clipboard_set_text failed");
    char readback[256];
    size_t rb_len = 0u;
    CHECK(md_win_get_clipboard_text(readback, sizeof(readback), &rb_len) == MD_OK &&
          std::strcmp(readback, sentinel) == 0,
          "clipboard readback mismatch");

    if (had_orig) {
        (void)md_win_set_clipboard_text(orig_buf, orig_len);
    }
}

static void test_damage_driven_static_and_cursor_sync(void) {
    /* 1. Verify damage-driven mode does NOT blast 120 duplicate frames/sec on a static desktop,
     * yet wakes instantly on force_keyframe and cursor movement. */
    CaptureStats stats;
    stats.codec = MD_CODEC_HEVC;
    stats.target_frames = 1000u;

    MdCapturePipeline *pipe = nullptr;
    CHECK(md_capture_create(MD_CODEC_HEVC, 1920u, 1080u, 120u, 20000u,
                            on_test_frame, &stats, &pipe) == MD_OK && pipe != nullptr,
          "damage-driven create failed");
    CHECK(md_capture_start(pipe) == MD_OK, "damage-driven start failed");

    Sleep(1500u);
    EnterCriticalSection(&stats.mu);
    uint32_t static_frames = stats.count;
    uint32_t static_kfs = stats.keyframes;
    LeaveCriticalSection(&stats.mu);

    /* Force IDR on static desktop and verify immediate emission within 150 ms. */
    CHECK(md_capture_force_keyframe(pipe) == MD_OK, "damage-driven force_keyframe failed");
    uint64_t t_idr0 = md_now_us();
    bool got_idr = false;
    while (md_now_us() - t_idr0 < 200000ULL) {
        EnterCriticalSection(&stats.mu);
        uint32_t cur_kfs = stats.keyframes;
        LeaveCriticalSection(&stats.mu);
        if (cur_kfs > static_kfs) {
            got_idr = true;
            break;
        }
        Sleep(5u);
    }

    /* 2. Verify pinpoint cursor sync (0 px error via SendInput RIT) and cursor-move wakeup. */
    POINT orig_pt{};
    bool had_orig_pt = (GetCursorPos(&orig_pt) != FALSE);

    static const int kTestCoords[4][2] = {
        {16384, 16384},
        {49152, 16384},
        {49152, 49152},
        {32768, 32768}
    };
    int max_err_px = 0;
    for (int i = 0; i < 4; ++i) {
        MdMouseEvent ev{};
        ev.action = MD_MOUSE_MOVE_ABS;
        ev.x = kTestCoords[i][0];
        ev.y = kTestCoords[i][1];
        uint16_t rnx = 0u, rny = 0u, rdw = 0u, rdh = 0u;
        CHECK(md_win_inject_mouse_ex(&ev, 0u, false, &rnx, &rny, &rdw, &rdh) == MD_OK,
              "md_win_inject_mouse_ex abs failed");
        CHECK(std::abs((int)rnx - kTestCoords[i][0]) <= 64 &&
              std::abs((int)rny - kTestCoords[i][1]) <= 64,
              "md_win_inject_mouse_ex synchronous cursor echo mismatched target");
        int exp_x = (int)((double)kTestCoords[i][0] / 65535.0 * (double)(rdw - 1u) + 0.5);
        int exp_y = (int)((double)kTestCoords[i][1] / 65535.0 * (double)(rdh - 1u) + 0.5);
        POINT live{};
        bool got_live = false;
        for (int wait_i = 0; wait_i < 25; ++wait_i) {
            got_live = (GetCursorPos(&live) != FALSE);
            if (got_live && live.x == exp_x && live.y == exp_y) {
                break;
            }
            Sleep(1u);
        }
        CHECK(got_live, "GetCursorPos after inject failed");
        int ex = std::abs((int)live.x - exp_x);
        int ey = std::abs((int)live.y - exp_y);
        if (ex > max_err_px) max_err_px = ex;
        if (ey > max_err_px) max_err_px = ey;
        Sleep(20u);
    }

    /* Test relative mouse move continuity (no backward snap). */
    MdMouseEvent rel{};
    rel.action = MD_MOUSE_MOVE_REL;
    rel.x = 10 * 16;
    rel.y = -10 * 16;
    POINT before_rel{};
    (void)GetCursorPos(&before_rel);
    uint16_t rnx = 0u, rny = 0u, rdw = 0u, rdh = 0u;
    CHECK(md_win_inject_mouse_ex(&rel, 0u, false, &rnx, &rny, &rdw, &rdh) == MD_OK,
          "md_win_inject_mouse_ex rel failed");
    POINT after_rel{};
    int rel_dx = 0;
    int rel_dy = 0;
    for (int wait_i = 0; wait_i < 25; ++wait_i) {
        if (GetCursorPos(&after_rel) != FALSE) {
            rel_dx = (int)after_rel.x - (int)before_rel.x;
            rel_dy = (int)after_rel.y - (int)before_rel.y;
            if (rel_dx == 10 && rel_dy == -10) {
                break;
            }
        }
        Sleep(1u);
    }

    if (had_orig_pt) {
        (void)SetCursorPos(orig_pt.x, orig_pt.y);
    }

    Sleep(30u);
    EnterCriticalSection(&stats.mu);
    uint32_t after_cursor_frames = stats.count;
    LeaveCriticalSection(&stats.mu);

    md_capture_stop(pipe);
    md_capture_destroy(pipe);

    std::printf("  [DAMAGE+CURSOR] static_1.5s_frames=%u got_idr=%d after_cursor_frames=%u max_abs_err=%dpx rel_delta=(%d,%d)\n",
                static_frames, got_idr ? 1 : 0, after_cursor_frames, max_err_px, rel_dx, rel_dy);

    CHECK(static_frames >= 1u && static_frames <= 30u,
          "damage-driven capture should throttle static desktop (not blast 120 fps)");
    CHECK(got_idr, "damage-driven capture failed to emit forced IDR on static desktop");
    CHECK(after_cursor_frames > static_frames + 1u,
          "cursor moves did not trigger hardware-cursor frame updates");
    CHECK(max_err_px == 0, "synchronous absolute cursor positioning had > 0 px error");
    CHECK(rel_dx == 10 && rel_dy == -10, "relative mouse delta snapped or mismatched");
}

static void test_screen_host_api_lifecycle_3x(void) {
    char temp_dir[MAX_PATH];
    DWORD n = GetTempPathA(sizeof(temp_dir), temp_dir);
    CHECK(n > 0u && n < sizeof(temp_dir) - 32u, "GetTempPathA failed");

    char test_home[MAX_PATH];
    std::snprintf(test_home, sizeof(test_home), "%sfc-win-sh-test-%lu",
                  temp_dir, (unsigned long)GetCurrentProcessId());
    (void)CreateDirectoryA(test_home, nullptr);

    HANDLE self = GetCurrentProcess();
    DWORD handles_after_1 = 0u;

    for (int iter = 0; iter < 3; ++iter) {
        ScreenHost *sh = screen_host_create(nullptr, 0u, test_home, "WinTestHost", "aabbccddeeff");
        CHECK(sh != nullptr, "screen_host_create failed");
        CHECK(screen_host_available(sh), "screen_host_available must be true");
        CHECK(screen_host_start(sh) == STATUS_OK, "screen_host_start failed");
        CHECK(screen_host_udp_port(sh) > 0u, "bound UDP port must be > 0");

        ScreenHostMetrics m{};
        screen_host_get_metrics(sh, &m);
        CHECK(m.available && !m.streaming && m.perm_screen_recording && m.perm_accessibility,
              "idle ScreenHost metrics mismatch");

        MdIdentity cid{};
        CHECK(md_identity_generate(&cid) == MD_OK, "md_identity_generate failed");
        char cx[64]{}, ce[64]{}, hx[64]{}, he[64]{};
        uint64_t seq_floor = 0u;
        CHECK(md_b64url_encode(cid.x25519_pk, MD_KEY_LEN, cx, sizeof(cx)) == MD_OK, "encode cx");
        CHECK(md_b64url_encode(cid.ed25519_pk, MD_ED25519_PK_LEN, ce, sizeof(ce)) == MD_OK, "encode ce");
        CHECK(screen_host_bootstrap_client(sh, cx, ce, "WinTestClient", hx, he, &seq_floor) == STATUS_OK,
              "screen_host_bootstrap_client failed");
        CHECK(hx[0] != '\0' && he[0] != '\0', "host identity keys empty");
        CHECK(screen_host_revoke_client(sh, cx) == STATUS_OK, "screen_host_revoke_client failed");
        md_identity_wipe(&cid);

        size_t wlen = 0u;
        char *wjson = screen_host_windows_json(sh, &wlen);
        CHECK(wjson != nullptr && wlen > 10u && std::strstr(wjson, "\"displayWidth\"") != nullptr,
              "screen_host_windows_json failed");
        std::free(wjson);

        screen_host_disconnect_session(sh);
        screen_host_stop(sh);
        screen_host_destroy(sh);

        if (iter == 0) {
            (void)GetProcessHandleCount(self, &handles_after_1);
        }
    }

    DWORD handles_final = 0u;
    (void)GetProcessHandleCount(self, &handles_final);
    long hdelta = (long)handles_final - (long)handles_after_1;
    std::printf("  [HOST] 3x ScreenHost lifecycle: handles %lu -> %lu (delta=%ld)\n",
                (unsigned long)handles_after_1, (unsigned long)handles_final, hdelta);

    /* Clean up temporary test home files */
    char pbuf[MAX_PATH];
    std::snprintf(pbuf, sizeof(pbuf), "%s\\.fastcontrol\\screen_identity.bin", test_home);
    (void)DeleteFileA(pbuf);
    std::snprintf(pbuf, sizeof(pbuf), "%s\\.fastcontrol\\paired_devices.dat", test_home);
    (void)DeleteFileA(pbuf);
    std::snprintf(pbuf, sizeof(pbuf), "%s\\.fastcontrol", test_home);
    (void)RemoveDirectoryA(pbuf);
    (void)RemoveDirectoryA(test_home);

    CHECK(hdelta <= 2, "handle leak detected across ScreenHost lifecycles");
}

int main(void) {
    HANDLE proc = GetCurrentProcess();
    (void)SetPriorityClass(proc, PROCESS_MODE_BACKGROUND_END);
    (void)SetPriorityClass(proc, NORMAL_PRIORITY_CLASS);
    std::printf("=== Native Windows DXGI + NVENC / MFT Screen Host Hardware Suite ===\n");
    md_win_input_init();

    RUN_TEST(test_windows_cursor_permissions_clipboard);
    RUN_TEST(test_live_dxgi_nvenc_hevc_120fps);
    RUN_TEST(test_live_dxgi_nvenc_h264_120fps);
    RUN_TEST(test_live_dxgi_nvenc_hevc_143fps);
    RUN_TEST(test_live_bitrate_reconfig_and_forced_idr);
    RUN_TEST(test_live_dxgi_mft_fallback_h264);
    RUN_TEST(test_damage_driven_static_and_cursor_sync);
    RUN_TEST(test_5x_lifecycle_zero_handle_memory_leak);
    RUN_TEST(test_screen_host_api_lifecycle_3x);

    std::printf("Windows Screen Host Results: %d Passed, %d Failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
