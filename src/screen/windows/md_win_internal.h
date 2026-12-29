/*
 * fastcontrol: Native Windows DXGI + NVENC/MFT Screen Host Internal Contract
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef FASTCONTROL_SCREEN_MD_WIN_INTERNAL_H
#define FASTCONTROL_SCREEN_MD_WIN_INTERNAL_H

#include "screen/md_host.h"

#ifdef __cplusplus
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
extern "C" {
#else
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
#endif

typedef enum MdWinEncoderBackend {
    MD_WIN_ENC_NONE  = 0,
    MD_WIN_ENC_NVENC = 1,
    MD_WIN_ENC_MFT   = 2
} MdWinEncoderBackend;

typedef struct MdWinEncoder MdWinEncoder;

/* Hardware encoder (zero-copy DirectX NVENC primary + Media Foundation Hardware MFT fallback). */
MdStatus md_win_encoder_create_ex(struct ID3D11Device *device,
                                  struct ID3D11DeviceContext *ctx,
                                  MdVideoCodec codec,
                                  uint16_t width,
                                  uint16_t height,
                                  uint16_t fps,
                                  uint32_t bitrate_kbps,
                                  bool prefer_nvenc,
                                  bool chroma_444,
                                  MdEncodedFrameCallback cb,
                                  void *cb_ctx,
                                  MdWinEncoder **out_enc);
MdStatus md_win_encoder_create(struct ID3D11Device *device,
                               struct ID3D11DeviceContext *ctx,
                               MdVideoCodec codec,
                               uint16_t width,
                               uint16_t height,
                               uint16_t fps,
                               uint32_t bitrate_kbps,
                               bool prefer_nvenc,
                               MdEncodedFrameCallback cb,
                               void *cb_ctx,
                               MdWinEncoder **out_enc);

/* Returns DXGI_FORMAT_NV12 (103) or DXGI_FORMAT_B8G8R8A8_UNORM (87). */
uint32_t md_win_encoder_preferred_dxgi_format(const MdWinEncoder *enc);
bool md_win_encoder_is_chroma_444(const MdWinEncoder *enc);
bool md_win_encoder_supports_bgra(const MdWinEncoder *enc);
MdWinEncoderBackend md_win_encoder_backend(const MdWinEncoder *enc);
const char *md_win_encoder_backend_name(const MdWinEncoder *enc);

/* Encode a GPU ID3D11Texture2D matching encoder width, height, and preferred DXGI format. */
MdStatus md_win_encoder_encode_texture(MdWinEncoder *enc,
                                       struct ID3D11Texture2D *tex,
                                       uint32_t frame_id,
                                       uint64_t pts_us,
                                       uint64_t capture_start_us,
                                       bool force_keyframe);
MdStatus md_win_encoder_force_keyframe(MdWinEncoder *enc);
MdStatus md_win_encoder_reconfigure(MdWinEncoder *enc, uint32_t bitrate_kbps, uint32_t fps);
void md_win_encoder_destroy(MdWinEncoder *enc);

/* Capture pipeline introspection and test helpers (src/screen/windows/md_capture_win.cpp). */
typedef void (*MdWinCursorShapeCallback)(void *ctx,
                                         bool visible,
                                         uint8_t format,
                                         uint16_t width,
                                         uint16_t height,
                                         uint16_t hot_x,
                                         uint16_t hot_y,
                                         uint32_t shape_id,
                                         const uint8_t *bgra,
                                         size_t bgra_len);

typedef void (*MdWinAudioCallback)(void *ctx,
                                   const uint8_t *audio_data,
                                   size_t audio_len,
                                   uint32_t seq,
                                   uint64_t pts_us,
                                   uint32_t sample_rate,
                                   uint8_t channels,
                                   uint8_t format,
                                   uint16_t frame_samples);

const char *md_win_capture_get_backend_name(const MdCapturePipeline *pipe);
bool md_win_capture_has_retained_resources(const MdCapturePipeline *pipe);
void md_win_capture_set_prefer_nvenc(MdCapturePipeline *pipe, bool prefer_nvenc);
void md_win_capture_set_continuous_mode(MdCapturePipeline *pipe, bool continuous);
void md_win_capture_set_chroma_444(MdCapturePipeline *pipe, bool chroma_444);
void md_win_capture_set_client_cursor(MdCapturePipeline *pipe,
                                      bool client_cursor,
                                      MdWinCursorShapeCallback cb,
                                      void *cb_ctx);
void md_win_capture_set_audio(MdCapturePipeline *pipe,
                              bool enabled,
                              MdWinAudioCallback cb,
                              void *cb_ctx);
bool md_win_capture_get_output_size(const MdCapturePipeline *pipe,
                                    uint16_t *out_w,
                                    uint16_t *out_h);

/* Native Win32 input, cursor sync, window management, and clipboard (md_input_win.cpp). */
void md_win_input_init(void);
void md_win_wake_display(void);
MdStatus md_win_inject_mouse(const MdMouseEvent *ev, uint32_t focus_window_id, bool cropped);
MdStatus md_win_inject_mouse_ex(const MdMouseEvent *ev,
                                uint32_t focus_window_id,
                                bool cropped,
                                uint16_t *out_nx,
                                uint16_t *out_ny,
                                uint16_t *out_disp_w,
                                uint16_t *out_disp_h);
MdStatus md_win_inject_scroll(const MdScrollEvent *ev);
MdStatus md_win_inject_key(const MdKeyEvent *ev);
MdStatus md_win_inject_text(const char *utf8_text, size_t len);
MdStatus md_win_inject_macro(MdMacroKind kind);
void md_win_release_held_inputs(void);
bool md_win_get_cursor_norm_ex(uint32_t focus_window_id,
                               bool cropped,
                               uint16_t *out_nx,
                               uint16_t *out_ny,
                               uint16_t *out_disp_w,
                               uint16_t *out_disp_h);

MdStatus md_win_list_windows(MdWindowList *out_list);
MdStatus md_win_focus_window(uint32_t window_id);
bool md_win_get_window_bounds(uint32_t window_id,
                              int32_t *out_left,
                              int32_t *out_top,
                              int32_t *out_right,
                              int32_t *out_bottom);

MdStatus md_win_set_clipboard_text(const char *utf8_text, size_t len);
MdStatus md_win_get_clipboard_text(char *out_buf, size_t cap, size_t *out_len);
MdStatus md_win_clipboard_peek_if_changed(size_t max_bytes,
                                          int64_t *out_gen,
                                          char **out_utf8,
                                          size_t *out_len);
void md_win_clipboard_ack_gen(int64_t gen);
MdStatus md_win_set_clipboard_image(const uint8_t *img_bytes, size_t len);
MdStatus md_win_set_clipboard_image_and_paste(const uint8_t *img_bytes, size_t len);
MdStatus md_win_paste_text_preserve_clipboard(const char *utf8_text, size_t len);

/* Shared SPKI pin verification & WinHTTP pinned client (src/screen/windows/md_viewer_win.cpp). */
bool fc_win_cert_der_spki_pin(const uint8_t *cert_der, size_t cert_der_len, char out_pin_hex[65]);
bool fc_win_cert_der_matches_spki_pin(const uint8_t *cert_der,
                                      size_t cert_der_len,
                                      const char *expected_pin_hex);
bool fc_win_pem_file_spki_pin(const char *cert_pem_path, char out_pin_hex[65]);

/* Viewer geometry, Win32 VK->kVK mapping, and codec probe helpers. */
void fc_win_viewer_compute_video_rect(double view_w,
                                      double view_h,
                                      uint16_t video_w,
                                      uint16_t video_h,
                                      double *out_x,
                                      double *out_y,
                                      double *out_w,
                                      double *out_h);
bool fc_win_viewer_map_point(double px,
                             double py_top_down,
                             double rx,
                             double ry,
                             double rw,
                             double rh,
                             int32_t *out_nx,
                             int32_t *out_ny);
bool fc_win_vk_to_mac_keycode(uint32_t vk, uint32_t scan_and_flags, uint16_t *out_mac_kc);
void fc_win_viewer_translate_key(uint16_t in_keycode,
                                 uint8_t in_modifiers,
                                 bool swap_ctrl_cmd,
                                 uint16_t *out_keycode,
                                 uint8_t *out_modifiers);
bool fc_win_decoder_supports_codec(MdVideoCodec codec);

/* UI-independent Windows remote viewer session core (tested directly in headless E2E). */
typedef struct FcWinViewerSession FcWinViewerSession;

typedef struct FcWinViewerConfig {
    char server_id[64];
    char base_url[256];
    char token[128];
    char tls_pin[65];
    char host_name[128];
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
} FcWinViewerConfig;

typedef void (*FcWinViewerFrameFn)(void *ctx,
                                   const uint8_t *annexb,
                                   size_t len,
                                   uint32_t frame_id,
                                   uint64_t pts_us,
                                   MdVideoCodec codec,
                                   uint16_t width,
                                   uint16_t height,
                                   uint8_t flags);
typedef void (*FcWinViewerStateFn)(void *ctx,
                                   const char *phase,
                                   const char *platform,
                                   const char *host_name,
                                   const char *error_msg);
typedef void (*FcWinViewerClipboardFn)(void *ctx, const char *utf8, size_t len);
typedef void (*FcWinViewerCursorFn)(void *ctx,
                                    uint16_t norm_x,
                                    uint16_t norm_y,
                                    uint16_t disp_w,
                                    uint16_t disp_h);
typedef void (*FcWinViewerCursorShapeFn)(void *ctx,
                                         bool visible,
                                         uint8_t format,
                                         uint16_t width,
                                         uint16_t height,
                                         uint16_t hot_x,
                                         uint16_t hot_y,
                                         uint32_t shape_id,
                                         const uint8_t *bgra,
                                         size_t bgra_len);
typedef void (*FcWinViewerAudioFn)(void *ctx,
                                   const uint8_t *audio_data,
                                   size_t audio_len,
                                   uint32_t seq,
                                   uint64_t pts_us,
                                   uint32_t sample_rate,
                                   uint8_t channels,
                                   uint8_t format,
                                   uint16_t frame_samples);

typedef struct FcWinViewerCallbacks {
    void *user_ctx;
    FcWinViewerFrameFn on_frame;
    FcWinViewerStateFn on_state;
    FcWinViewerClipboardFn on_clipboard;
    FcWinViewerCursorFn on_cursor;
    FcWinViewerCursorShapeFn on_cursor_shape;
    FcWinViewerAudioFn on_audio;
} FcWinViewerCallbacks;

MdStatus fc_win_viewer_session_create(const FcWinViewerConfig *cfg,
                                      const FcWinViewerCallbacks *cbs,
                                      FcWinViewerSession **out_sess);
MdStatus fc_win_viewer_session_connect(FcWinViewerSession *sess);
MdStatus fc_win_viewer_session_send_mouse(FcWinViewerSession *sess,
                                          const MdMouseEvent *ev,
                                          bool fast_path);
MdStatus fc_win_viewer_session_send_scroll(FcWinViewerSession *sess,
                                           const MdScrollEvent *ev);
MdStatus fc_win_viewer_session_send_key(FcWinViewerSession *sess,
                                        const MdKeyEvent *ev);
MdStatus fc_win_viewer_session_send_clipboard(FcWinViewerSession *sess,
                                              const char *utf8,
                                              size_t len);
MdStatus fc_win_viewer_session_set_stream_config(FcWinViewerSession *sess,
                                                 const MdStreamConfig *cfg);
MdStatus fc_win_viewer_session_request_idr(FcWinViewerSession *sess);
void fc_win_viewer_session_get_telemetry(const FcWinViewerSession *sess,
                                         MdTelemetrySnapshot *out_snap);
void fc_win_viewer_session_disconnect(FcWinViewerSession *sess);
void fc_win_viewer_session_destroy(FcWinViewerSession *sess);

/* Headless hardware decoder verification handle for tests. */
typedef struct FcWinTestDecoder FcWinTestDecoder;
typedef struct FcWinDecodedInfo {
    bool decoded;
    bool hardware_accelerated;
    uint32_t width;
    uint32_t height;
    uint32_t decode_us;
    uint64_t luma_checksum;
} FcWinDecodedInfo;

MdStatus fc_win_test_decoder_create(MdVideoCodec codec, FcWinTestDecoder **out_dec);
MdStatus fc_win_test_decoder_decode(FcWinTestDecoder *dec,
                                    const uint8_t *annexb,
                                    size_t len,
                                    uint64_t pts_us,
                                    FcWinDecodedInfo *out_info);
void fc_win_test_decoder_destroy(FcWinTestDecoder *dec);

/* Win32 full-screen hardware viewer window controller. */
typedef void (*FcWinViewerUiEventFn)(void *ctx,
                                     bool covered,
                                     const char *phase,
                                     const char *error_msg);
bool fc_win_viewer_open_window(const FcWinViewerConfig *cfg,
                               FcWinViewerUiEventFn on_ui_event,
                               void *ui_ctx);
void fc_win_viewer_close_window(void);
bool fc_win_viewer_is_window_open(void);
void fc_win_viewer_set_cursor_highlight(bool enabled);
void fc_win_viewer_set_sync_clipboard(bool enabled);
void fc_win_viewer_set_stream_audio(bool enabled);

#ifdef __cplusplus
}

#include <string>
#include <utility>
#include <vector>

/* Shared SPKI-pinned WinHTTP synchronous helper (defined in md_viewer_win.cpp). */
bool fc_win_http_request_sync(const std::string &url_str,
                              const std::string &method,
                              const std::vector<std::pair<std::string, std::string>> &headers,
                              const uint8_t *body,
                              size_t body_len,
                              const char *expected_pin_hex,
                              bool allow_pin_exchange,
                              uint32_t timeout_ms,
                              int *out_status,
                              std::vector<std::pair<std::string, std::string>> *out_headers,
                              std::string *out_body,
                              char out_peer_pin[65],
                              std::string *out_error);
#endif

#endif /* FASTCONTROL_SCREEN_MD_WIN_INTERNAL_H */
