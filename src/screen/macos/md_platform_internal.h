#ifndef FASTCONTROL_SCREEN_MD_PLATFORM_INTERNAL_H
#define FASTCONTROL_SCREEN_MD_PLATFORM_INTERNAL_H

#include "screen/md_crypto.h"
#include "screen/md_host.h"
#include "types.h"

#ifdef __OBJC__
#import <CoreVideo/CoreVideo.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Internal hardware VideoToolbox encoder wrapper (src/screen/macos/md_encoder.mm). */
typedef struct MdHardwareEncoder MdHardwareEncoder;

MdStatus md_hw_encoder_create_ex(MdVideoCodec codec,
                                 uint16_t width,
                                 uint16_t height,
                                 uint16_t fps,
                                 uint32_t bitrate_kbps,
                                 bool chroma_444,
                                 MdEncodedFrameCallback cb,
                                 void *cb_ctx,
                                 MdHardwareEncoder **out_enc);
MdStatus md_hw_encoder_create(MdVideoCodec codec,
                              uint16_t width,
                              uint16_t height,
                              uint16_t fps,
                              uint32_t bitrate_kbps,
                              MdEncodedFrameCallback cb,
                              void *cb_ctx,
                              MdHardwareEncoder **out_enc);
bool md_hw_encoder_is_chroma_444(const MdHardwareEncoder *enc);
MdVideoCodec md_hw_encoder_get_codec(const MdHardwareEncoder *enc);
void md_capture_set_chroma_444(MdCapturePipeline *pipe, bool chroma_444);
void md_capture_set_client_cursor(MdCapturePipeline *pipe, bool client_cursor);

typedef void (*MdCapturedAudioCallback)(void *ctx,
                                        const uint8_t *audio_data,
                                        size_t audio_len,
                                        uint32_t seq,
                                        uint64_t pts_us,
                                        uint32_t sample_rate,
                                        uint8_t channels,
                                        uint8_t format,
                                        uint16_t frame_samples);
void md_capture_set_audio(MdCapturePipeline *pipe,
                          bool enabled,
                          MdCapturedAudioCallback cb,
                          void *cb_ctx);
void md_mac_audio_restore_if_pending(void);

#ifdef __OBJC__
MdStatus md_hw_encoder_encode_pixel_buffer(MdHardwareEncoder *enc,
                                           CVPixelBufferRef pixel_buf,
                                           uint32_t frame_id,
                                           uint64_t pts_us,
                                           uint64_t capture_start_us,
                                           bool force_keyframe);

/* Fill a 420YpCbCr8BiPlanarVideoRange buffer with high-contrast dark IDE text bars. */
MdStatus md_macos_fill_synthetic_code_frame(CVPixelBufferRef pixel_buf,
                                            uint32_t frame_index);
#endif

bool md_hw_encoder_is_hardware_accelerated(const MdHardwareEncoder *enc);
MdStatus md_hw_encoder_force_keyframe(MdHardwareEncoder *enc);
MdStatus md_hw_encoder_reconfigure(MdHardwareEncoder *enc,
                                   uint32_t bitrate_kbps,
                                   uint32_t fps);
MdStatus md_hw_encoder_flush(MdHardwareEncoder *enc);
void md_hw_encoder_destroy(MdHardwareEncoder *enc);

/* Internal hardware VideoToolbox Annex-B decoder (src/screen/macos/md_decoder_verify.mm). */
typedef struct MdHardwareDecoder MdHardwareDecoder;

typedef struct MdDecodedFrameInfo {
    bool decoded;
    bool hardware_accelerated;
    uint32_t width;
    uint32_t height;
    uint32_t decode_us;
    uint64_t luma_checksum;
} MdDecodedFrameInfo;

MdStatus md_hw_decoder_create(MdVideoCodec codec, MdHardwareDecoder **out_dec);
MdStatus md_hw_decoder_decode_annexb(MdHardwareDecoder *dec,
                                     const uint8_t *annexb_data,
                                     size_t annexb_len,
                                     MdDecodedFrameInfo *out_info);
bool md_hw_decoder_is_hardware_accelerated(const MdHardwareDecoder *dec);
void md_hw_decoder_destroy(MdHardwareDecoder *dec);

/* Safe subprocess runner using posix_spawn with bounded read and single monotonic deadline. */
MdStatus md_macos_run_tool_bounded(const char *exec_path,
                                   char *const argv[],
                                   uint32_t timeout_ms,
                                   char *out_buf,
                                   size_t out_cap,
                                   size_t *out_len,
                                   int *out_exit_code);
MdStatus md_macos_run_tool_bounded_merged(const char *exec_path,
                                          char *const argv[],
                                          uint32_t timeout_ms,
                                          char *out_buf,
                                          size_t out_cap,
                                          size_t *out_len,
                                          int *out_exit_code);

/* Persistent screen identity storage (0600 ~/.fastcontrol/screen_identity.bin, optional Keychain). */
MdStatus md_macos_load_or_create_identity(const char *data_dir,
                                          bool allow_keychain,
                                          MdIdentity *out_id);

/* LaunchAgent control with explicit bootstrap flag. */
MdStatus md_macos_set_launchagent_enabled_opts(bool enabled,
                                               const char *app_exec_path,
                                               bool bootstrap_now);

/* Read current macOS cursor normalized (0..65535) within the captured display or cropped window. */
bool md_macos_get_cursor_norm(uint32_t focus_window_id,
                              bool cropped,
                              uint16_t *out_nx,
                              uint16_t *out_ny);
bool md_macos_get_cursor_norm_ex(uint32_t focus_window_id,
                                 bool cropped,
                                 uint16_t *out_nx,
                                 uint16_t *out_ny,
                                 uint16_t *out_disp_w,
                                 uint16_t *out_disp_h);

/* Dormant-safe clipboard paste preserving prior pasteboard contents. */
MdStatus md_macos_paste_text_preserve_clipboard(const char *utf8_text, size_t len);

/* Non-destructive validation helpers for tests (never touch user desktop or general pasteboard). */
MdStatus md_macos_validate_input_events(void);
MdStatus md_macos_validate_named_clipboard_roundtrip(void);

/* Capture pipeline introspection for tests (returns true if encoder or pixel buffer is retained). */
bool md_capture_has_retained_resources(const MdCapturePipeline *pipe);
void md_capture_simulate_stream_error(MdCapturePipeline *pipe);

/* Latency-critical NSProcessInfo activity assertion (held strictly while streaming). */
void *md_macos_begin_latency_critical_activity(void);
void md_macos_end_latency_critical_activity(void *token);

/* Shared SPKI SHA-256 certificate pin verification (matches src/tls.c byte-for-byte). */
bool fc_macos_cert_der_matches_spki_pin(const uint8_t *cert_der,
                                        size_t cert_der_len,
                                        const char *expected_pin_hex);
bool fc_macos_cert_der_spki_pin(const uint8_t *cert_der,
                                size_t cert_der_len,
                                char out_pin_hex[65]);
bool fc_macos_pem_file_spki_pin(const char *cert_pem_path, char out_pin_hex[65]);

#ifdef __OBJC__
#import <Security/Security.h>
bool fc_macos_trust_matches_spki_pin(SecTrustRef trust, const char *expected_pin_hex);
bool fc_macos_trust_spki_pin(SecTrustRef trust, char out_pin_hex[65]);
#endif

/* Pure viewer geometry and cross-platform keyboard translation helpers (tested directly). */
void fc_macos_viewer_compute_video_rect(double view_w,
                                        double view_h,
                                        uint16_t video_w,
                                        uint16_t video_h,
                                        double *out_x,
                                        double *out_y,
                                        double *out_w,
                                        double *out_h);
bool fc_macos_viewer_map_point(double px,
                               double py_bottom_up,
                               double rx,
                               double ry,
                               double rw,
                               double rh,
                               int32_t *out_nx,
                               int32_t *out_ny);
void fc_macos_viewer_translate_key(uint16_t in_keycode,
                                   uint8_t in_modifiers,
                                   bool swap_cmd_ctrl,
                                   uint16_t *out_keycode,
                                   uint8_t *out_modifiers);

/* Native macOS full-screen remote viewer session core (UI-independent for headless E2E tests). */
typedef struct FcMacViewerSession FcMacViewerSession;

typedef struct FcMacViewerConfig {
    char server_id[64];
    char base_url[256];
    char token[128];
    char tls_pin[65];
    char host_name[128];
    char host_platform[32];
    char data_dir[512];
    uint16_t target_width;
    uint16_t target_height;
    uint16_t target_fps;
    uint16_t max_bitrate_kbps;
    MdVideoCodec codec;
    MdQualityPreset preset;
    bool open_fullscreen;
    bool cursor_highlight;
    bool sync_clipboard;
    bool stream_audio;
} FcMacViewerConfig;

typedef void (*FcViewerFrameFn)(void *ctx,
                                const uint8_t *annexb,
                                size_t len,
                                uint32_t frame_id,
                                uint64_t pts_us,
                                MdVideoCodec codec,
                                uint16_t width,
                                uint16_t height,
                                uint8_t flags);
typedef void (*FcViewerStateFn)(void *ctx,
                                const char *phase,
                                const char *platform,
                                const char *host_name,
                                const char *error_msg);
typedef void (*FcViewerClipboardFn)(void *ctx, const char *utf8, size_t len);
typedef void (*FcViewerCursorFn)(void *ctx,
                                 uint16_t norm_x,
                                 uint16_t norm_y,
                                 uint16_t disp_w,
                                 uint16_t disp_h);
typedef void (*FcViewerCursorShapeFn)(void *ctx,
                                      bool visible,
                                      uint8_t format,
                                      uint16_t width,
                                      uint16_t height,
                                      uint16_t hot_x,
                                      uint16_t hot_y,
                                      uint32_t shape_id,
                                      const uint8_t *bgra,
                                      size_t bgra_len);
typedef void (*FcViewerAudioFn)(void *ctx,
                                const uint8_t *audio_data,
                                size_t audio_len,
                                uint32_t seq,
                                uint64_t pts_us,
                                uint32_t sample_rate,
                                uint8_t channels,
                                uint8_t format,
                                uint16_t frame_samples);
typedef void (*FcViewerAndroidStateFn)(void *ctx,
                                       bool screen_off,
                                       uint8_t capture_mode,
                                       bool locked);

typedef struct FcMacViewerCallbacks {
    void *user_ctx;
    FcViewerFrameFn on_frame;
    FcViewerStateFn on_state;
    FcViewerClipboardFn on_clipboard;
    FcViewerCursorFn on_cursor;
    FcViewerCursorShapeFn on_cursor_shape;
    FcViewerAudioFn on_audio;
    FcViewerAndroidStateFn on_android_state;
} FcMacViewerCallbacks;

MdStatus fc_mac_viewer_session_create(const FcMacViewerConfig *cfg,
                                      const FcMacViewerCallbacks *cbs,
                                      FcMacViewerSession **out_sess);
MdStatus fc_mac_viewer_session_connect(FcMacViewerSession *sess);
MdStatus fc_mac_viewer_session_resume(FcMacViewerSession *sess, bool rebind_socket);
MdStatus fc_mac_viewer_session_send_mouse(FcMacViewerSession *sess,
                                          const MdMouseEvent *ev,
                                          bool fast_path);
MdStatus fc_mac_viewer_session_send_scroll(FcMacViewerSession *sess,
                                           const MdScrollEvent *ev);
MdStatus fc_mac_viewer_session_send_key(FcMacViewerSession *sess,
                                        const MdKeyEvent *ev);
MdStatus fc_mac_viewer_session_send_text(FcMacViewerSession *sess,
                                         const char *utf8,
                                         size_t len);
MdStatus fc_mac_viewer_session_send_android_action(FcMacViewerSession *sess,
                                                   uint8_t action_id,
                                                   uint8_t arg);
MdStatus fc_mac_viewer_session_send_clipboard(FcMacViewerSession *sess,
                                              const char *utf8,
                                              size_t len);
MdStatus fc_mac_viewer_session_set_stream_config(FcMacViewerSession *sess,
                                                 const MdStreamConfig *cfg);
MdStatus fc_mac_viewer_session_request_idr(FcMacViewerSession *sess);
void fc_mac_viewer_session_get_telemetry(const FcMacViewerSession *sess,
                                         MdTelemetrySnapshot *out_snap);
void fc_mac_viewer_session_get_host_info(const FcMacViewerSession *sess,
                                         char *out_platform,
                                         size_t platform_cap,
                                         char *out_host_name,
                                         size_t host_cap,
                                         uint16_t *out_max_fps);
void fc_mac_viewer_session_disconnect(FcMacViewerSession *sess);
void fc_mac_viewer_session_destroy(FcMacViewerSession *sess);

/* Native AppKit full-screen remote desktop window controller (singleton active viewer). */
typedef void (*FcViewerUiEventFn)(void *ctx,
                                  bool covered,
                                  const char *phase,
                                  const char *error_msg);
bool fc_mac_viewer_open_window(const FcMacViewerConfig *cfg,
                               FcViewerUiEventFn on_ui_event,
                               void *ui_ctx);
void fc_mac_viewer_close_window(void);
bool fc_mac_viewer_is_window_open(void);
void fc_mac_viewer_set_cursor_highlight(bool enabled);
void fc_mac_viewer_set_sync_clipboard(bool enabled);
void fc_mac_viewer_set_stream_audio(bool enabled);
void fc_mac_viewer_set_stream_audio_android(bool enabled);
bool fc_mac_viewer_selftest_perf_guards(void);

/* Pure audio jitter/reorder buffer test interface (backed by FcMacAudioPlayer's DSP core). */
typedef struct FcMacAudioJitterBuf FcMacAudioJitterBuf;

typedef struct FcMacAudioJitterStats {
    uint64_t packets_rx;
    uint64_t packets_played;
    uint64_t reordered;
    uint64_t duplicates;
    uint64_t late_dropped;
    uint64_t plc_concealed;
    uint64_t underruns;
    uint64_t crossfade_trims;
    uint32_t target_ms;
    uint32_t buffered_ms;
} FcMacAudioJitterStats;

FcMacAudioJitterBuf *fc_mac_audio_jb_create(uint32_t sample_rate);
void fc_mac_audio_jb_destroy(FcMacAudioJitterBuf *jb);
void fc_mac_audio_jb_reset(FcMacAudioJitterBuf *jb, uint32_t sample_rate);
void fc_mac_audio_jb_push(FcMacAudioJitterBuf *jb,
                          const uint8_t *pcm,
                          size_t len,
                          uint32_t seq,
                          uint8_t channels,
                          uint64_t now_us);
size_t fc_mac_audio_jb_pull(FcMacAudioJitterBuf *jb,
                            int16_t *out_stereo_pcm,
                            size_t need_frames,
                            uint64_t now_us);
void fc_mac_audio_jb_get_stats(const FcMacAudioJitterBuf *jb,
                               FcMacAudioJitterStats *out_stats);

/* macOS desktop app first-launch self-setup and onboarding state helpers (src/screen/macos/md_mac_app.mm). */
typedef struct FcMacSelfSetupResult {
    bool in_applications;
    bool in_read_only_volume;
    bool cli_symlink_ready;
    bool plist_written;
    bool plist_ready;
    char app_path[1024];
    char plist_path[1024];
} FcMacSelfSetupResult;

bool fc_macos_ensure_self_setup_fs(const char *home_dir,
                                   const char *bundle_path_override,
                                   const char *exec_path_override,
                                   FcMacSelfSetupResult *out_res);

bool fc_macos_build_onboarding_state_json(const char *home_dir,
                                          bool daemon_running,
                                          bool daemon_has_perms,
                                          bool daemon_screen_recording,
                                          bool daemon_accessibility,
                                          bool screen_rec_requested,
                                          const char *pair_link,
                                          const char *pair_code,
                                          const char *pair_code_formatted,
                                          int pair_code_expires_in,
                                          const char *bundle_path_override,
                                          const char *exec_path_override,
                                          char *out_json,
                                          size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_PLATFORM_INTERNAL_H */
