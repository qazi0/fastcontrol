/*
 * fastcontrol: Native Linux PipeWire + VAAPI Screen Host Internal Contract
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef FASTCONTROL_SCREEN_MD_LINUX_INTERNAL_H
#define FASTCONTROL_SCREEN_MD_LINUX_INTERNAL_H

#include "screen/md_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * VAAPI encoder (md_encoder_linux.c)
 * ========================================================================= */

typedef struct MdLinuxEncoder MdLinuxEncoder;

/* What a viewer that names no bitrate gets, as on the other hosts. */
#define MD_LINUX_DEFAULT_KBPS 65000u
/* The largest side the hosts stream, when the GPU can encode it. */
#define MD_LINUX_MAX_DIM      8192u

/* One captured RGB image: either a single-plane DMA-BUF or a CPU mapping. */
typedef struct MdLinuxImage {
    uint32_t drm_format; /* DRM_FORMAT_* */
    uint16_t width;
    uint16_t height;
    uint32_t stride;
    uint32_t offset;
    int dmabuf_fd; /* -1 when data is a CPU mapping */
    uint64_t modifier;
    const uint8_t *data;
} MdLinuxImage;

/* True when a render node on this machine can encode the codec. The largest picture it takes,
 * at most MD_LINUX_MAX_DIM a side, is stored in *out_max_w and *out_max_h unless they are NULL. */
bool md_linux_encoder_supports(MdVideoCodec codec, uint16_t *out_max_w, uint16_t *out_max_h);

/* Falls back to the other codec when the requested one has no hardware encoder; read the
 * codec actually used with md_linux_encoder_codec(). */
MdStatus md_linux_encoder_create(MdVideoCodec codec,
                                 uint16_t width,
                                 uint16_t height,
                                 uint16_t fps,
                                 uint32_t bitrate_kbps,
                                 MdLinuxEncoder **out_enc);
MdVideoCodec md_linux_encoder_codec(const MdLinuxEncoder *enc);

/* Scale and convert an image into the encoder's BT.709 NV12 input. The image can be
 * released as soon as this returns, and can then be encoded any number of times. */
MdStatus md_linux_encoder_load(MdLinuxEncoder *enc, const MdLinuxImage *img);

/* Encode the loaded image. *out_data stays valid until the next call on this encoder. */
MdStatus md_linux_encoder_encode(MdLinuxEncoder *enc,
                                 bool force_keyframe,
                                 const uint8_t **out_data,
                                 size_t *out_len,
                                 bool *out_keyframe);
void md_linux_encoder_set_rate(MdLinuxEncoder *enc, uint32_t bitrate_kbps, uint32_t fps);
void md_linux_encoder_destroy(MdLinuxEncoder *enc);

/* =========================================================================
 * Compositor session: screen cast, input and clipboard (md_session_linux.c)
 *
 * One thread (the capture worker) opens, services and closes a session. While it is open,
 * the notify functions may be called from any thread.
 * ========================================================================= */

typedef struct MdLinuxSession MdLinuxSession;

typedef enum MdLinuxBackend {
    MD_LINUX_BACKEND_PORTAL = 0, /* xdg-desktop-portal: asks at the machine once */
    MD_LINUX_BACKEND_MUTTER = 1  /* GNOME's own API: no prompt, for unattended machines */
} MdLinuxBackend;

/* FASTCONTROL_SCREEN_BACKEND=portal (default) or mutter. */
MdLinuxBackend md_linux_backend(void);

typedef struct MdLinuxStreamInfo {
    uint32_t node_id;
    int pipewire_fd; /* -1 = connect to the user's PipeWire daemon; the caller owns it */
} MdLinuxStreamInfo;

/* Blocks until the session is streaming, the person at the machine answers the portal's
 * dialog, or cancel_fd becomes readable. MD_ERR_PERMISSION means the request was refused. */
MdStatus md_linux_session_open(const char *data_dir,
                               bool embed_cursor,
                               int cancel_fd,
                               MdLinuxSession **out_session,
                               MdLinuxStreamInfo *out_info);
/* Descriptors to poll for reading and writing before calling md_linux_session_service(). */
struct pollfd;
size_t md_linux_session_poll_fds(MdLinuxSession *session, struct pollfd *fds, size_t cap);
typedef enum MdLinuxSessionState {
    MD_LINUX_SESSION_OPEN = 0,
    MD_LINUX_SESSION_CLOSED, /* closed by the compositor or by the person at the machine */
    MD_LINUX_SESSION_LOST,   /* the service behind it or the bus connection is gone */
    MD_LINUX_SESSION_STALE   /* the displays changed: close it and open another */
} MdLinuxSessionState;
MdLinuxSessionState md_linux_session_service(MdLinuxSession *session);
void md_linux_session_close(MdLinuxSession *session);
/* Pixel size of the stream, needed to place absolute pointer positions. */
void md_linux_session_set_frame_size(MdLinuxSession *session, uint16_t width, uint16_t height);

/* Input, applied to the open session (MD_ERR_IO when there is none). Keycodes are evdev. */
MdStatus md_linux_notify_pointer(double norm_x, double norm_y);
MdStatus md_linux_notify_pointer_rel(double dx, double dy);
MdStatus md_linux_notify_button(uint32_t evdev_button, bool down);
/* Pixels; positive scrolls right and down. */
MdStatus md_linux_notify_axis(double dx, double dy);
MdStatus md_linux_notify_keycode(uint32_t evdev_key, bool down);
MdStatus md_linux_notify_keysym(uint32_t keysym, bool down);

/* Clipboard, available while a session is open. While a viewer is connected but the session is
 * still opening, the last content set is kept and offered once it is up. */
void md_linux_clipboard_set_viewer(bool connected);
MdStatus md_linux_clipboard_set(const char *const *mime_types,
                                const uint8_t *data,
                                size_t len);
/* Host text is read only while watching is on. */
void md_linux_clipboard_watch(bool enabled);
/* Newest text copied at the host since the last md_linux_clipboard_ack_gen(). */
MdStatus md_linux_clipboard_peek_if_changed(int64_t *out_gen, char **out_utf8, size_t *out_len);
void md_linux_clipboard_ack_gen(int64_t gen);

/* =========================================================================
 * Capture pipeline extras (md_capture_linux.c)
 * ========================================================================= */

typedef void (*MdLinuxCursorShapeCallback)(void *ctx,
                                           bool visible,
                                           uint8_t format,
                                           uint16_t width,
                                           uint16_t height,
                                           uint16_t hot_x,
                                           uint16_t hot_y,
                                           uint32_t shape_id,
                                           const uint8_t *bgra,
                                           size_t bgra_len);

typedef void (*MdLinuxCursorMoveCallback)(void *ctx);

/* False when this machine has no hardware encoder for either codec. */
bool md_linux_capture_supported(void);
/* Why the pipeline stopped running. MD_ERR_PERMISSION: the person at the machine refused or
 * ended the share, so starting it again would only ask them again. */
MdStatus md_linux_capture_exit_status(const MdCapturePipeline *pipe);
/* data_dir holds the portal's restore token. Call before md_capture_start(). */
void md_linux_capture_set_data_dir(MdCapturePipeline *pipe, const char *data_dir);
void md_linux_capture_set_client_cursor(MdCapturePipeline *pipe,
                                        bool client_cursor,
                                        MdLinuxCursorShapeCallback shape_cb,
                                        MdLinuxCursorMoveCallback move_cb,
                                        void *cb_ctx);

/* =========================================================================
 * Input translation and cursor position (md_input_linux.c)
 * ========================================================================= */

/* macOS virtual keycode (the wire format) to evdev, or 0 when there is no equivalent. */
uint32_t md_linux_evdev_from_mac_keycode(uint16_t mac_keycode);
/* Unicode code point to an X11 keysym, or 0 for control characters without a key. */
uint32_t md_linux_keysym_from_codepoint(uint32_t codepoint);

MdStatus md_linux_inject_mouse(const MdMouseEvent *ev);
MdStatus md_linux_inject_scroll(const MdScrollEvent *ev);
MdStatus md_linux_inject_key(const MdKeyEvent *ev);
MdStatus md_linux_inject_text(const char *utf8_text, size_t len);
MdStatus md_linux_inject_macro(MdMacroKind kind);
void md_linux_wake_display(void);
void md_linux_release_held_inputs(void);
/* Forget held inputs without sending releases, once the session that held them is gone. */
void md_linux_forget_held_inputs(void);

/* Pointer position in stream pixels, reported by the compositor. */
void md_linux_set_cursor_pos(int32_t x, int32_t y);
void md_linux_set_display_size(uint16_t width, uint16_t height);
bool md_linux_get_cursor_norm(uint16_t *out_nx,
                              uint16_t *out_ny,
                              uint16_t *out_disp_w,
                              uint16_t *out_disp_h);

MdStatus md_linux_set_clipboard_text(const char *utf8_text, size_t len);
MdStatus md_linux_set_clipboard_image(const uint8_t *img_bytes, size_t len);
MdStatus md_linux_set_clipboard_image_and_paste(const uint8_t *img_bytes, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_LINUX_INTERNAL_H */
