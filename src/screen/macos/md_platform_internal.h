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

MdStatus md_hw_encoder_create(MdVideoCodec codec,
                              uint16_t width,
                              uint16_t height,
                              uint16_t fps,
                              uint32_t bitrate_kbps,
                              MdEncodedFrameCallback cb,
                              void *cb_ctx,
                              MdHardwareEncoder **out_enc);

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

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_PLATFORM_INTERNAL_H */
