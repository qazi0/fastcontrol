#ifndef FASTCONTROL_SCREEN_MD_TYPES_H
#define FASTCONTROL_SCREEN_MD_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MD_APP_NAME        "MachDesk"
#define MD_VERSION_MAJOR   1
#define MD_VERSION_MINOR   0
#define MD_VERSION_PATCH   0
#define MD_VERSION_STR     "1.0.0"

#define MD_PROTO_VERSION   1u
#define MD_WIRE_MAGIC      0x4D44534Bu /* 'MDSK' */
#define MD_DEFAULT_PORT    47910u
#define MD_BONJOUR_TYPE    "_machdesk._udp."

#define MD_MAX_NAME_LEN    64u
#define MD_MAX_TITLE_LEN   128u
#define MD_MAX_HOST_LEN    64u
#define MD_MAX_PATHS       4u

typedef enum MdStatus {
    MD_OK = 0,
    MD_ERR_INVALID_ARG = -1,
    MD_ERR_NOMEM = -2,
    MD_ERR_BUFFER_TOO_SMALL = -3,
    MD_ERR_CRYPTO = -4,
    MD_ERR_AUTH = -5,
    MD_ERR_REPLAY = -6,
    MD_ERR_EXPIRED = -7,
    MD_ERR_IO = -8,
    MD_ERR_SOCKET = -9,
    MD_ERR_TIMEOUT = -10,
    MD_ERR_NOT_PAIRED = -11,
    MD_ERR_PROTOCOL = -12,
    MD_ERR_UNSUPPORTED = -13,
    MD_ERR_PERMISSION = -14,
    MD_ERR_BUSY = -15
} MdStatus;

typedef enum MdVideoCodec {
    MD_CODEC_HEVC = 1,
    MD_CODEC_H264 = 2
} MdVideoCodec;

typedef enum MdQualityPreset {
    MD_QUALITY_CRISP_TEXT = 0,
    MD_QUALITY_BALANCED = 1,
    MD_QUALITY_LOW_BANDWIDTH = 2
} MdQualityPreset;

typedef enum MdPathKind {
    MD_PATH_UNKNOWN = 0,
    MD_PATH_LAN = 1,
    MD_PATH_TAILSCALE = 2,
    MD_PATH_DIRECT = 3
} MdPathKind;

typedef enum MdSessionState {
    MD_STATE_IDLE = 0,
    MD_STATE_PAIRING = 1,
    MD_STATE_HANDSHAKING = 2,
    MD_STATE_CONNECTED = 3,
    MD_STATE_RESUMING = 4,
    MD_STATE_DISCONNECTED = 5
} MdSessionState;

typedef struct MdEndpoint {
    char host[MD_MAX_HOST_LEN];
    uint16_t port;
    MdPathKind kind;
} MdEndpoint;

/* Backward-compatible bit flags carried inside MdStreamConfig.hi_dpi (bit 0 = HiDPI). */
#define MD_STREAM_FLAG_HIDPI         (1u << 0)
#define MD_STREAM_FLAG_CHROMA_444    (1u << 1)
#define MD_STREAM_FLAG_CLIENT_CURSOR (1u << 2)
#define MD_STREAM_FLAG_AUDIO         (1u << 3)

#define MD_AUDIO_FMT_PCM16           1u

typedef struct MdStreamConfig {
    uint16_t target_width;
    uint16_t target_height;
    uint16_t target_fps;
    uint16_t max_bitrate_kbps;
    MdVideoCodec codec;
    MdQualityPreset preset;
    uint32_t focus_window_id;
    uint8_t crop_to_window;
    uint8_t hi_dpi;
} MdStreamConfig;

typedef struct MdTelemetrySnapshot {
    uint32_t fps_x10;
    uint32_t capture_encode_us;
    uint32_t decode_us;
    uint32_t rtt_us;
    uint32_t reconnect_last_us;
    uint32_t bitrate_kbps;
    uint32_t packet_loss_permille;
    uint64_t fec_recovered;
    uint64_t frames_sent;
    uint64_t frames_received;
    uint64_t frames_dropped;
    uint64_t bytes_sent;
    uint64_t bytes_received;
    uint16_t video_width;
    uint16_t video_height;
    uint32_t focused_window_id;
    uint32_t cropped_window_id;
    MdPathKind active_path;
    MdVideoCodec codec;
    MdSessionState session_state;
    bool video_active;
    char peer_ip[MD_MAX_HOST_LEN];
    char peer_name[MD_MAX_NAME_LEN];
} MdTelemetrySnapshot;

const char *md_status_str(MdStatus status);
uint64_t md_now_us(void);
uint64_t md_now_unix_s(void);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_TYPES_H */
