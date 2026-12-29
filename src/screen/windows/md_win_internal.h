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
const char *md_win_capture_get_backend_name(const MdCapturePipeline *pipe);
bool md_win_capture_has_retained_resources(const MdCapturePipeline *pipe);
void md_win_capture_set_prefer_nvenc(MdCapturePipeline *pipe, bool prefer_nvenc);
void md_win_capture_set_continuous_mode(MdCapturePipeline *pipe, bool continuous);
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

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_WIN_INTERNAL_H */
