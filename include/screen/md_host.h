#ifndef FASTCONTROL_SCREEN_MD_HOST_H
#define FASTCONTROL_SCREEN_MD_HOST_H

#include "screen/md_agent.h"
#include "screen/md_input.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MdHostPermissions {
    bool screen_recording;
    bool accessibility;
} MdHostPermissions;

/* macOS permissions and LaunchAgent management (implemented in md_keychain.mm). */
MdHostPermissions md_host_check_permissions(void);
void md_host_request_screen_permission(void);
void md_host_request_accessibility_permission(void);
bool md_host_is_launchagent_installed(void);
MdStatus md_host_set_launchagent_enabled(bool enabled, const char *app_exec_path);

/* Platform subsystem primitives (exposed for direct E2E tests and host coordinator). */
typedef void (*MdEncodedFrameCallback)(void *ctx,
                                       const uint8_t *annexb_data,
                                       size_t len,
                                       uint32_t frame_id,
                                       uint64_t pts_us,
                                       MdVideoCodec codec,
                                       uint16_t width,
                                       uint16_t height,
                                       bool is_keyframe,
                                       uint32_t capture_encode_us);

typedef struct MdCapturePipeline MdCapturePipeline;

MdStatus md_capture_create(MdVideoCodec codec,
                           uint16_t width,
                           uint16_t height,
                           uint16_t fps,
                           uint32_t bitrate_kbps,
                           MdEncodedFrameCallback cb,
                           void *cb_ctx,
                           MdCapturePipeline **out_pipe);
MdStatus md_capture_start(MdCapturePipeline *pipe);
MdStatus md_capture_set_focus_window(MdCapturePipeline *pipe, uint32_t window_id, bool crop);
MdStatus md_capture_force_keyframe(MdCapturePipeline *pipe);
MdStatus md_capture_set_bitrate(MdCapturePipeline *pipe, uint32_t bitrate_kbps, uint32_t fps);
MdStatus md_capture_reconfigure(MdCapturePipeline *pipe,
                                MdVideoCodec codec,
                                uint16_t width,
                                uint16_t height,
                                uint16_t fps,
                                uint32_t bitrate_kbps);
bool md_capture_is_running(const MdCapturePipeline *pipe);
void md_capture_get_effective_focus(const MdCapturePipeline *pipe,
                                    uint32_t *out_window_id,
                                    bool *out_cropped);
MdVideoCodec md_capture_get_effective_codec(const MdCapturePipeline *pipe);
void md_capture_stop(MdCapturePipeline *pipe);
void md_capture_destroy(MdCapturePipeline *pipe);

/* Synthetic or real CVPixelBuffer -> VideoToolbox hardware encode + decode verification. */
typedef struct MdVideoVerifyResult {
    bool hardware_encode_ok;
    bool hardware_decode_ok;
    bool screen_capture_ok;
    uint32_t frames_encoded;
    uint32_t frames_decoded;
    uint32_t median_encode_us;
    uint32_t p95_encode_us;
    uint32_t median_decode_us;
    uint32_t width;
    uint32_t height;
    uint32_t keyframe_bytes;
} MdVideoVerifyResult;

MdStatus md_macos_verify_video_pipeline(MdVideoCodec codec,
                                        uint32_t frame_count,
                                        MdVideoVerifyResult *out_res);

/* Native macOS input, clipboard, wake, windows, and agentic discovery. */
void md_macos_wake_display(void);
MdStatus md_macos_inject_mouse(const MdMouseEvent *ev, uint32_t focus_window_id, bool cropped);
MdStatus md_macos_inject_scroll(const MdScrollEvent *ev);
MdStatus md_macos_inject_key(const MdKeyEvent *ev);
MdStatus md_macos_inject_text(const char *utf8_text, size_t len);
MdStatus md_macos_inject_macro(MdMacroKind kind);
void md_macos_release_held_inputs(void);
MdStatus md_macos_set_clipboard_text(const char *utf8_text, size_t len);
MdStatus md_macos_get_clipboard_text(char *out_buf, size_t cap, size_t *out_len);
bool md_macos_clipboard_poll_if_changed(char *out_buf, size_t cap, size_t *out_len);
/* Heap-allocated full-UTF8 clipboard peek (up to max_bytes); call ack only after send succeeds. */
MdStatus md_macos_clipboard_peek_if_changed(size_t max_bytes,
                                            int64_t *out_gen,
                                            char **out_utf8,
                                            size_t *out_len);
void md_macos_clipboard_ack_gen(int64_t gen);
MdStatus md_macos_set_clipboard_image(const uint8_t *img_bytes, size_t len);
MdStatus md_macos_set_clipboard_image_and_paste(const uint8_t *img_bytes, size_t len);

MdStatus md_macos_list_windows(MdWindowList *out_list);
MdStatus md_macos_focus_window(uint32_t window_id);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_HOST_H */
