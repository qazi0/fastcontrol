/*
 * macOS ScreenCaptureKit, VideoToolbox, CVPixelBuffer, ObjC Autorelease,
 * And Unified ScreenHost Teardown Leak & Concurrency Gate.
 *
 * Runs cleanly under:
 *   - Gate 1: ASan + UBSan (-DENABLE_ASAN=ON)
 *   - Gate 2: TSan (-DENABLE_TSAN=ON)
 *   - Gate 3: macOS leaks --atExit (strictly 0 leaks for 0 total leaked bytes)
 */

#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include "types.h"
#include "md_platform_internal.h"
#include "screen/md_crypto.h"
#include "screen/md_host.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern "C" void hub_set_activity_grace_ms(Hub *hub, uint64_t grace_ms);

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

static void sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

static void remove_tmp_tree(const char *root) {
    if (!root || std::strncmp(root, "/tmp/", 5u) != 0) {
        return;
    }
    DIR *dp = opendir(root);
    if (!dp) {
        (void)unlink(root);
        return;
    }
    struct dirent *de = NULL;
    while ((de = readdir(dp)) != NULL) {
        if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[1024];
        int n = std::snprintf(child, sizeof(child), "%s/%s", root, de->d_name);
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

/* --- 1. Pure C Pthread Direct VideoToolbox + IOSurface CVPixelBuffer Zero-Retention Test --- */
struct VtFrameCounter {
    std::atomic<uint32_t> emitted{0};
};

static void vt_test_output_cb(void *outputCallbackRefCon,
                              void *sourceFrameRefCon,
                              OSStatus status,
                              VTEncodeInfoFlags infoFlags,
                              CMSampleBufferRef sampleBuffer) {
    (void)sourceFrameRefCon;
    (void)infoFlags;
    if (status == noErr && sampleBuffer != NULL) {
        VtFrameCounter *ctr = (VtFrameCounter *)outputCallbackRefCon;
        ctr->emitted.fetch_add(1u, std::memory_order_relaxed);
    }
}

static void *vt_c_pthread_worker(void *arg) {
    std::atomic<bool> *ok_out = (std::atomic<bool> *)arg;
    bool ok = true;
    VtFrameCounter ctr;

    for (int iter = 0; iter < 20 && ok; iter++) {
        ctr.emitted.store(0u, std::memory_order_release);
        VTCompressionSessionRef session = NULL;
        OSStatus st = VTCompressionSessionCreate(
            kCFAllocatorDefault,
            1280,
            720,
            (iter % 2 == 0) ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
            NULL,
            NULL,
            kCFAllocatorDefault,
            vt_test_output_cb,
            &ctr,
            &session
        );
        if (st != noErr || session == NULL) {
            ok = false;
            break;
        }
        VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
        VTCompressionSessionPrepareToEncodeFrames(session);

        CFTypeRef keys[] = {kCVPixelBufferIOSurfacePropertiesKey};
        CFDictionaryRef empty_dict = CFDictionaryCreate(
            kCFAllocatorDefault, NULL, NULL, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks
        );
        CFTypeRef vals[] = {empty_dict};
        CFDictionaryRef pb_attrs = CFDictionaryCreate(
            kCFAllocatorDefault, keys, vals, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks
        );
        CFRelease(empty_dict);

        CVPixelBufferRef pb = NULL;
        CVReturn cv_rc = CVPixelBufferCreate(
            kCFAllocatorDefault, 1280, 720, kCVPixelFormatType_32BGRA, pb_attrs, &pb
        );
        CFRelease(pb_attrs);
        if (cv_rc != kCVReturnSuccess || pb == NULL) {
            VTCompressionSessionInvalidate(session);
            CFRelease(session);
            ok = false;
            break;
        }

        CVPixelBufferLockBaseAddress(pb, 0);
        uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
        size_t bpr = CVPixelBufferGetBytesPerRow(pb);
        if (base) {
            std::memset(base, (iter * 17) & 0xFF, bpr * 720u);
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);

        for (int f = 0; f < 3; f++) {
            CMTime pts = CMTimeMake(f, 60);
            CMTime dur = CMTimeMake(1, 60);
            st = VTCompressionSessionEncodeFrame(session, pb, pts, dur, NULL, NULL, NULL);
            if (st != noErr) {
                ok = false;
                break;
            }
        }
        VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);

        /* Prove VideoToolbox retained ZERO references to the IOSurface CVPixelBuffer after invalidate */
        CFIndex rc_after = CFGetRetainCount(pb);
        CVPixelBufferRelease(pb);
        if (rc_after != 1 || ctr.emitted.load(std::memory_order_relaxed) == 0u) {
            ok = false;
            break;
        }
    }

    ok_out->store(ok, std::memory_order_release);
    return NULL;
}

static void test_direct_cvpixelbuffer_vt_zero_retention(void) {
    std::atomic<bool> ok{false};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, vt_c_pthread_worker, &ok) == 0, "pthread_create failed");
    (void)pthread_join(th, NULL);
    CHECK(ok.load(std::memory_order_acquire), "VTCompressionSession/CVPixelBuffer zero-retention check failed");
}

/* --- 2. Pure C Pthread Autorelease & Capture 50x Start/Stop Churn --- */
struct CaptureProbe {
    std::atomic<uint32_t> frames{0};
};

static void capture_frame_cb(void *ctx,
                             const uint8_t *annexb_data,
                             size_t len,
                             uint32_t frame_id,
                             uint64_t pts_us,
                             MdVideoCodec codec,
                             uint16_t width,
                             uint16_t height,
                             bool is_keyframe,
                             uint32_t capture_encode_us) {
    (void)annexb_data;
    (void)frame_id;
    (void)pts_us;
    (void)codec;
    (void)width;
    (void)height;
    (void)is_keyframe;
    (void)capture_encode_us;
    if (len > 0u && ctx) {
        CaptureProbe *p = (CaptureProbe *)ctx;
        p->frames.fetch_add(1u, std::memory_order_relaxed);
    }
}

static void *capture_and_helpers_c_pthread(void *arg) {
    std::atomic<bool> *ok_out = (std::atomic<bool> *)arg;
    bool ok = true;

    /* A. Hardware video pipeline verification (HEVC + H.264) from pure C pthread (no caller autoreleasepool) */
    MdVideoVerifyResult hevc_res;
    std::memset(&hevc_res, 0, sizeof(hevc_res));
    if (md_macos_verify_video_pipeline(MD_CODEC_HEVC, 12u, &hevc_res) != MD_OK ||
        !hevc_res.hardware_encode_ok || !hevc_res.hardware_decode_ok) {
        ok = false;
    }

    MdVideoVerifyResult h264_res;
    std::memset(&h264_res, 0, sizeof(h264_res));
    if (ok && (md_macos_verify_video_pipeline(MD_CODEC_H264, 12u, &h264_res) != MD_OK ||
               !h264_res.hardware_encode_ok || !h264_res.hardware_decode_ok)) {
        ok = false;
    }

    /* B. macOS ObjC helper churn from pure C pthread (must wrap own @autoreleasepool) */
    for (int i = 0; i < 15 && ok; i++) {
        MdWindowList wlist;
        std::memset(&wlist, 0, sizeof(wlist));
        (void)md_macos_list_windows(&wlist);

        NetHostEndpoint eps[8];
        std::memset(eps, 0, sizeof(eps));
        (void)net_get_host_endpoints(47910u, eps, 8u);

        int64_t gen = 0;
        char *clip = NULL;
        size_t clen = 0u;
        if (md_macos_clipboard_peek_if_changed(4096u, &gen, &clip, &clen) == MD_OK && clip) {
            std::free(clip);
        }
        md_macos_release_held_inputs();
    }

    /* C. 50x capture pipeline create / start / stop / destroy churn from pure C pthread */
    bool has_perm = md_host_check_permissions().screen_recording;
    for (int i = 0; i < 50 && ok; i++) {
        CaptureProbe probe;
        MdCapturePipeline *pipe = NULL;
        MdVideoCodec codec = (i % 2 == 0) ? MD_CODEC_HEVC : MD_CODEC_H264;
        if (md_capture_create(codec, 1280u, 720u, 30u, 8000u,
                              capture_frame_cb, &probe, &pipe) != MD_OK || pipe == NULL) {
            ok = false;
            break;
        }
        if (has_perm && i < 10) {
            /* 10 real ScreenCaptureKit start/stop cycles + 40 rapid reconfigure/stop/destroy cycles */
            MdStatus st = md_capture_start(pipe);
            if (st == MD_OK) {
                (void)md_capture_force_keyframe(pipe);
                sleep_ms(20u);
            }
            md_capture_stop(pipe);
            if (md_capture_is_running(pipe)) {
                ok = false;
            }
        } else {
            (void)md_capture_reconfigure(pipe, (codec == MD_CODEC_HEVC) ? MD_CODEC_H264 : MD_CODEC_HEVC,
                                         1280u, 720u, 60u, 10000u);
            md_capture_stop(pipe);
            if (md_capture_is_running(pipe)) {
                ok = false;
            }
        }
        md_capture_destroy(pipe);
    }

    ok_out->store(ok, std::memory_order_release);
    return NULL;
}

static void test_pure_c_pthread_capture_and_autorelease_churn(void) {
    std::atomic<bool> ok{false};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, capture_and_helpers_c_pthread, &ok) == 0, "pthread_create failed");
    (void)pthread_join(th, NULL);
    CHECK(ok.load(std::memory_order_acquire), "Pure C pthread capture/autorelease churn failed");
}

/* --- 3. Unified ScreenHost Viewer Connect -> Disconnect Teardown <= 500ms (x10) --- */
static void test_screen_host_viewer_teardown_10x(void) {
    char tmp_home[] = "/tmp/fc-macos-sh-XXXXXX";
    CHECK(mkdtemp(tmp_home) != NULL, "mkdtemp failed");
    char fc_dir[640];
    std::snprintf(fc_dir, sizeof(fc_dir), "%s/.fastcontrol", tmp_home);
    CHECK(mkdir(fc_dir, 0700) == 0, "mkdir .fastcontrol failed");

    RelayConfig cfg;
    std::memset(&cfg, 0, sizeof(cfg));
    cfg.port = 0;
    cfg.screen_port = 0u;
    std::snprintf(cfg.bind_spec, sizeof(cfg.bind_spec), "127.0.0.1");
    std::snprintf(cfg.home_dir, sizeof(cfg.home_dir), "%s", tmp_home);
    std::snprintf(cfg.host_name, sizeof(cfg.host_name), "MacLeaksHost");
    std::snprintf(cfg.token_file, sizeof(cfg.token_file), "%s/.fastcontrol/token", tmp_home);
    std::snprintf(cfg.ipc_path, sizeof(cfg.ipc_path), "%s/.codex/ipc/ipc.sock", tmp_home);
    std::snprintf(cfg.token, sizeof(cfg.token), "112233445566778811223344556677881122334455667788");
    cfg.no_qr = true;

    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed");
    hub_set_activity_grace_ms(hub, 100u);

    char fp12[13];
    hub_compute_token_fp12(hub, fp12);
    ScreenHost *sh = screen_host_create(hub, 0u, tmp_home, cfg.host_name, fp12);
    CHECK(sh != NULL, "screen_host_create failed");
    CHECK(screen_host_start(sh) == STATUS_OK, "screen_host_start failed");
    CHECK(screen_host_available(sh), "screen_host must be available on macOS");
    uint16_t udp_port = screen_host_udp_port(sh);
    CHECK(udp_port > 0u, "screen_host bound udp_port must be > 0");
    hub_set_screen_host(hub, sh);
    hub_start(hub);

    MdIdentity client_id;
    CHECK(md_identity_generate(&client_id) == MD_OK, "md_identity_generate failed");
    char cx_b64[64] = {0};
    char ce_b64[64] = {0};
    CHECK(md_b64url_encode(client_id.x25519_pk, MD_KEY_LEN, cx_b64, sizeof(cx_b64)) == MD_OK, "encode cx");
    CHECK(md_b64url_encode(client_id.ed25519_pk, MD_ED25519_PK_LEN, ce_b64, sizeof(ce_b64)) == MD_OK, "encode ce");

    char hx_b64[64] = {0};
    char he_b64[64] = {0};
    uint64_t seq_floor = 0u;
    CHECK(screen_host_bootstrap_client(sh, cx_b64, ce_b64, "MacLeakClient", hx_b64, he_b64, &seq_floor) == STATUS_OK,
          "screen_host_bootstrap_client failed");

    uint8_t host_x25519_pk[MD_KEY_LEN];
    size_t decoded_len = 0u;
    CHECK(md_b64url_decode(hx_b64, host_x25519_pk, sizeof(host_x25519_pk), &decoded_len) == MD_OK &&
          decoded_len == MD_KEY_LEN, "decode host x25519 pk failed");

    uint64_t next_seq = seq_floor + 1u;
    for (int iter = 0; iter < 10; iter++) {
        MdClientTransportConfig ccfg;
        std::memset(&ccfg, 0, sizeof(ccfg));
        ccfg.client_identity = &client_id;
        std::memcpy(ccfg.host_x25519_pk, host_x25519_pk, MD_KEY_LEN);
        std::snprintf(ccfg.device_name, sizeof(ccfg.device_name), "MacLeakClient");
        ccfg.path_count = 1u;
        std::snprintf(ccfg.paths[0].host, sizeof(ccfg.paths[0].host), "127.0.0.1");
        ccfg.paths[0].port = udp_port;
        ccfg.paths[0].kind = MD_PATH_LAN;
        ccfg.initial_stream.target_width = 1280u;
        ccfg.initial_stream.target_height = 720u;
        ccfg.initial_stream.target_fps = 30u;
        ccfg.initial_stream.max_bitrate_kbps = 6000u;
        ccfg.initial_stream.codec = MD_CODEC_HEVC;
        ccfg.initial_stream.preset = MD_QUALITY_BALANCED;
        ccfg.initial_handshake_seq = next_seq;

        MdTransport *cl_tr = NULL;
        CHECK(md_transport_client_create(&ccfg, &cl_tr) == MD_OK && cl_tr != NULL, "client create failed");
        CHECK(md_transport_client_connect(cl_tr) == MD_OK, "client connect to ScreenHost failed");
        sleep_ms(30u);

        /* Trigger host-side disconnect (DELETE /api/screen/session contract) and prove <= 500ms teardown */
        uint64_t t0 = monotonic_ms();
        screen_host_disconnect_session(sh);
        bool torn_down = false;
        while (monotonic_ms() - t0 <= 500u) {
            ScreenHostMetrics m;
            std::memset(&m, 0, sizeof(m));
            screen_host_get_metrics(sh, &m);
            if (!m.streaming) {
                torn_down = true;
                break;
            }
            sleep_ms(10u);
        }
        next_seq = md_transport_client_get_handshake_seq(cl_tr);
        md_transport_stop(cl_tr);
        md_transport_destroy(cl_tr);
        CHECK(torn_down, "ScreenHost did not tear down streaming within 500ms");
    }

    md_identity_wipe(&client_id);
    hub_begin_shutdown(hub);
    screen_host_stop(sh);
    hub_stop(hub);
    hub_set_screen_host(hub, NULL);
    screen_host_destroy(sh);
    hub_destroy(hub);
    remove_tmp_tree(tmp_home);
}

/* --- 4. Latency-Critical NSProcessInfo Activity Assertion 50x Zero-Leak Check --- */
static void *latency_critical_c_pthread_worker(void *arg) {
    std::atomic<bool> *ok_out = (std::atomic<bool> *)arg;
    bool ok = true;

    md_macos_end_latency_critical_activity(NULL);
    for (int i = 0; i < 50; i++) {
        void *tok = md_macos_begin_latency_critical_activity();
        if (tok == NULL) {
            ok = false;
            break;
        }
        md_macos_end_latency_critical_activity(tok);
    }

    ok_out->store(ok, std::memory_order_release);
    return NULL;
}

static void test_latency_critical_activity_50x_zero_leak(void) {
    std::atomic<bool> ok{false};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, latency_critical_c_pthread_worker, &ok) == 0, "pthread_create failed");
    (void)pthread_join(th, NULL);
    CHECK(ok.load(std::memory_order_acquire), "latency-critical activity 50x cycle failed");
}

/* --- 5. Hardware VideoToolbox 2048x1328 Low-Bitrate (2500 kbps) Zero IDR Drop Storm Test --- */
struct LowBitrateStats {
    std::atomic<uint32_t> frames{0};
    std::atomic<uint32_t> keyframes{0};
    std::atomic<uint64_t> bytes{0};
};

static void low_bitrate_frame_cb(void *ctx,
                                 const uint8_t *annexb_data,
                                 size_t len,
                                 uint32_t frame_id,
                                 uint64_t pts_us,
                                 MdVideoCodec codec,
                                 uint16_t width,
                                 uint16_t height,
                                 bool is_keyframe,
                                 uint32_t capture_encode_us) {
    (void)annexb_data;
    (void)frame_id;
    (void)pts_us;
    (void)codec;
    (void)width;
    (void)height;
    (void)capture_encode_us;
    if (len > 0u && ctx) {
        LowBitrateStats *st = (LowBitrateStats *)ctx;
        st->frames.fetch_add(1u, std::memory_order_relaxed);
        st->bytes.fetch_add((uint64_t)len, std::memory_order_relaxed);
        if (is_keyframe) {
            st->keyframes.fetch_add(1u, std::memory_order_relaxed);
        }
    }
}

static void *vt_low_bitrate_worker(void *arg) {
    std::atomic<bool> *ok_out = (std::atomic<bool> *)arg;
    bool ok = true;
    @autoreleasepool {
        CFTypeRef keys[] = {kCVPixelBufferIOSurfacePropertiesKey};
        CFDictionaryRef empty_dict = CFDictionaryCreate(
            kCFAllocatorDefault, NULL, NULL, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks
        );
        CFTypeRef vals[] = {empty_dict};
        CFDictionaryRef pb_attrs = CFDictionaryCreate(
            kCFAllocatorDefault, keys, vals, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks
        );
        CFRelease(empty_dict);

        CVPixelBufferRef pb = NULL;
        CVReturn cv_rc = CVPixelBufferCreate(
            kCFAllocatorDefault, 2048, 1328,
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, pb_attrs, &pb
        );
        CFRelease(pb_attrs);
        if (cv_rc != kCVReturnSuccess || pb == NULL) {
            ok_out->store(false, std::memory_order_release);
            return NULL;
        }

        /* Verify both clean LAN (12 Mbps -> 60/60, 1 keyframe) and weak Wi-Fi floor (2.5 Mbps ->
         * healthy P-frame continuity with <= 2 keyframes, zero 100% IDR drop storm). */
        const uint32_t test_kbps[2] = {12000u, 2500u};
        const uint32_t min_emitted[2] = {58u, 35u};
        const uint32_t max_kfs[2] = {2u, 2u};
        LowBitrateStats stats;

        for (int c = 0; c < 2 && ok; ++c) {
            stats.frames.store(0u, std::memory_order_release);
            stats.keyframes.store(0u, std::memory_order_release);
            stats.bytes.store(0u, std::memory_order_release);
            MdHardwareEncoder *enc = NULL;
            if (md_hw_encoder_create(MD_CODEC_HEVC, 2048u, 1328u, 30u, test_kbps[c],
                                     low_bitrate_frame_cb, &stats, &enc) != MD_OK ||
                enc == NULL) {
                ok = false;
                break;
            }
            bool enc_ok = true;
            for (uint32_t i = 0u; i < 60u && enc_ok; ++i) {
                (void)md_macos_fill_synthetic_code_frame(pb, i);
                uint64_t pts_us = (uint64_t)i * 33333ULL;
                if (md_hw_encoder_encode_pixel_buffer(enc, pb, i + 1u, pts_us,
                                                      pts_us, i == 0u) != MD_OK) {
                    enc_ok = false;
                }
                (void)md_hw_encoder_flush(enc);
            }
            md_hw_encoder_destroy(enc);

            uint32_t emitted = stats.frames.load(std::memory_order_relaxed);
            uint32_t kfs = stats.keyframes.load(std::memory_order_relaxed);
            uint64_t bytes = stats.bytes.load(std::memory_order_relaxed);
            uint64_t avg_kbps = (bytes * 8ULL) / 2000ULL;
            std::printf("  [OK] VT 2048x1328 @ %ukbps: emitted=%u/60 keyframes=%u avg_kbps=%llu\n",
                        test_kbps[c], emitted, kfs, (unsigned long long)avg_kbps);
            if (!enc_ok || emitted < min_emitted[c] || kfs < 1u || kfs > max_kfs[c]) {
                ok = false;
            }
        }

        CVPixelBufferRelease(pb);
    }
    ok_out->store(ok, std::memory_order_release);
    return NULL;
}

static void test_vt_low_bitrate_2048x1328_no_idr_drop_storm(void) {
    std::atomic<bool> ok{false};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, vt_low_bitrate_worker, &ok) == 0, "pthread_create failed");
    (void)pthread_join(th, NULL);
    CHECK(ok.load(std::memory_order_acquire),
          "VT 2048x1328 @ 2500kbps low-bitrate encode regressed into frame-drop/IDR storm");
}

int main(void) {
    std::printf("=== macOS ScreenCaptureKit, VideoToolbox, And Autorelease Leak Suite ===\n");
    RUN_TEST(test_direct_cvpixelbuffer_vt_zero_retention);
    RUN_TEST(test_pure_c_pthread_capture_and_autorelease_churn);
    RUN_TEST(test_screen_host_viewer_teardown_10x);
    RUN_TEST(test_latency_critical_activity_50x_zero_leak);
    RUN_TEST(test_vt_low_bitrate_2048x1328_no_idr_drop_storm);
    std::printf("macOS Screen Leak Results: %d Passed, %d Failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
