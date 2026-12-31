#ifndef FASTCONTROL_SCREEN_MD_TRANSPORT_H
#define FASTCONTROL_SCREEN_MD_TRANSPORT_H

#include "screen/md_crypto.h"
#include "screen/md_pairing.h"
#include "screen/md_types.h"
#include "screen/md_wire.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MdTransport MdTransport;

typedef void (*MdOnVideoFrameFn)(void *user_ctx,
                                 const uint8_t *frame_data,
                                 size_t frame_len,
                                 uint32_t frame_id,
                                 uint64_t pts_us,
                                 MdVideoCodec codec,
                                 uint16_t width,
                                 uint16_t height,
                                 uint8_t flags);

typedef void (*MdOnCtrlMsgFn)(void *user_ctx,
                              MdCtrlKind kind,
                              const uint8_t *payload,
                              size_t payload_len);

typedef void (*MdOnIdrRequestFn)(void *user_ctx);

typedef void (*MdOnBitrateTargetFn)(void *user_ctx,
                                    uint32_t target_kbps,
                                    uint32_t target_fps);

typedef void (*MdOnSessionStateFn)(void *user_ctx,
                                   MdSessionState state,
                                   const MdTelemetrySnapshot *telemetry);

typedef void (*MdOnDevicePairedFn)(void *user_ctx,
                                   const MdPairedDevice *device);

typedef void (*MdOnCursorPosFn)(void *user_ctx,
                                uint16_t norm_x,
                                uint16_t norm_y,
                                uint16_t disp_w,
                                uint16_t disp_h);

typedef void (*MdOnAudioFrameFn)(void *user_ctx,
                                 const uint8_t *audio_data,
                                 size_t audio_len,
                                 uint32_t seq,
                                 uint64_t pts_us,
                                 uint32_t sample_rate,
                                 uint8_t channels,
                                 uint8_t format,
                                 uint16_t frame_samples);

typedef struct MdTransportCallbacks {
    void *user_ctx;
    MdOnVideoFrameFn on_video_frame;
    MdOnCtrlMsgFn on_ctrl_msg;
    MdOnIdrRequestFn on_idr_requested;
    MdOnBitrateTargetFn on_bitrate_target;
    MdOnSessionStateFn on_session_state;
    MdOnDevicePairedFn on_device_paired;
    MdOnCursorPosFn on_cursor_pos;
    MdOnAudioFrameFn on_audio_frame;
} MdTransportCallbacks;

typedef struct MdHostTransportConfig {
    uint16_t listen_port;
    const MdIdentity *host_identity;
    MdDeviceStore *device_store;
    char host_name[MD_MAX_NAME_LEN];
    MdTransportCallbacks callbacks;
} MdHostTransportConfig;

typedef struct MdClientTransportConfig {
    const MdIdentity *client_identity;
    uint8_t host_x25519_pk[MD_KEY_LEN];
    char device_name[MD_MAX_NAME_LEN];
    MdEndpoint paths[MD_MAX_PATHS];
    size_t path_count;
    MdStreamConfig initial_stream;
    uint64_t initial_handshake_seq;
    MdTransportCallbacks callbacks;
} MdClientTransportConfig;

/* Host transport lifecycle. */
MdStatus md_transport_host_create(const MdHostTransportConfig *cfg, MdTransport **out_tr);
MdStatus md_transport_host_start(MdTransport *tr);
uint16_t md_transport_get_bound_port(const MdTransport *tr);
MdStatus md_transport_host_set_pairing_offer(MdTransport *tr, const MdPairingOffer *offer);
void md_transport_host_clear_pairing_offer(MdTransport *tr);
MdStatus md_transport_host_send_video(MdTransport *tr,
                                      const uint8_t *bitstream,
                                      size_t len,
                                      uint32_t frame_id,
                                      uint64_t pts_us,
                                      MdVideoCodec codec,
                                      uint16_t width,
                                      uint16_t height,
                                      uint8_t flags);
MdStatus md_transport_host_send_ctrl(MdTransport *tr,
                                     MdCtrlKind kind,
                                     const uint8_t *payload,
                                     size_t payload_len);
MdStatus md_transport_host_send_cursor_pos(MdTransport *tr,
                                           uint16_t norm_x,
                                           uint16_t norm_y);
MdStatus md_transport_host_send_cursor_pos_ex(MdTransport *tr,
                                              uint16_t norm_x,
                                              uint16_t norm_y,
                                              uint16_t disp_w,
                                              uint16_t disp_h);
MdStatus md_transport_host_send_audio(MdTransport *tr,
                                      const uint8_t *audio_data,
                                      size_t audio_len,
                                      uint32_t seq,
                                      uint64_t pts_us,
                                      uint32_t sample_rate,
                                      uint8_t channels,
                                      uint8_t format,
                                      uint16_t frame_samples);
void md_transport_host_disconnect_peer(MdTransport *tr);
MdStatus md_transport_host_register_device(MdTransport *tr,
                                           const uint8_t x25519_pk[MD_KEY_LEN],
                                           const uint8_t ed25519_pk[MD_ED25519_PK_LEN],
                                           const char *device_name,
                                           uint64_t *out_handshake_seq_floor);
MdStatus md_transport_host_revoke_device(MdTransport *tr, const uint8_t x25519_pk[MD_KEY_LEN]);
size_t md_transport_host_list_devices(const MdTransport *tr,
                                      MdPairedDevice *out_devices,
                                      size_t max_devices);
void md_transport_host_set_video_active(MdTransport *tr, bool active);
void md_transport_host_set_active_codec(MdTransport *tr, MdVideoCodec codec);
void md_transport_set_host_max_kbps(MdTransport *tr, uint32_t max_kbps);

/* Client transport lifecycle. */
MdStatus md_transport_client_create(const MdClientTransportConfig *cfg, MdTransport **out_tr);
MdStatus md_transport_client_set_paths(MdTransport *tr,
                                       const MdEndpoint *paths,
                                       size_t path_count);
/* One-time pairing connect (consumes pairing token on host). */
MdStatus md_transport_client_pair(MdTransport *tr, const uint8_t pair_token[MD_TOKEN_LEN]);
/* Normal zero-PIN paired connect. */
MdStatus md_transport_client_connect(MdTransport *tr);
/*
 * Bulletproof 0-RTT instant resume:
 * Rebinds local UDP socket if rebind_socket is true (network switch / screen wake),
 * races all configured LAN + Tailscale endpoints in parallel, migrates active session
 * in 0-RTT or falls back transparently to authenticated Noise IK 1-RTT re-auth,
 * and requests an immediate VideoToolbox IDR keyframe.
 */
MdStatus md_transport_client_resume(MdTransport *tr, bool rebind_socket);
MdStatus md_transport_client_send_ctrl(MdTransport *tr,
                                       MdCtrlKind kind,
                                       const uint8_t *payload,
                                       size_t payload_len);
MdStatus md_transport_client_send_mouse_fast(MdTransport *tr,
                                             const uint8_t *mouse_wire,
                                             size_t len);
MdStatus md_transport_client_set_stream_config(MdTransport *tr,
                                               const MdStreamConfig *cfg);
MdStatus md_transport_client_request_idr(MdTransport *tr);
MdStatus md_transport_client_disconnect(MdTransport *tr);
uint64_t md_transport_client_get_handshake_seq(const MdTransport *tr);

/* Shared stats and teardown. */
void md_transport_update_host_perf(MdTransport *tr,
                                   uint32_t capture_encode_us,
                                   uint32_t fps_x10,
                                   uint32_t bitrate_kbps,
                                   uint16_t width,
                                   uint16_t height,
                                   uint32_t focused_window_id,
                                   uint32_t cropped_window_id);
void md_transport_update_client_decode_us(MdTransport *tr, uint32_t decode_us);
void md_transport_get_telemetry(const MdTransport *tr, MdTelemetrySnapshot *out_snap);
void md_transport_stop(MdTransport *tr);
void md_transport_destroy(MdTransport *tr);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_TRANSPORT_H */
