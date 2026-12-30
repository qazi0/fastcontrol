#ifndef FASTCONTROL_SCREEN_MD_WIRE_H
#define FASTCONTROL_SCREEN_MD_WIRE_H

#include "screen/md_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MD_MAX_UDP_PACKET      1380u
#define MD_OUTER_HDR_LEN       24u
#define MD_AEAD_TAG_LEN        16u
#define MD_MAX_PLAINTEXT_LEN   (MD_MAX_UDP_PACKET - MD_OUTER_HDR_LEN - MD_AEAD_TAG_LEN)
#define MD_VIDEO_SHARD_HDR_LEN  28u
#define MD_MAX_VIDEO_DATA_SHARD 1176u
#define MD_MAX_VIDEO_PARITY_SHARD 1180u
#define MD_MAX_VIDEO_SHARD      MD_MAX_VIDEO_PARITY_SHARD
#define MD_MAX_VIDEO_FRAME_LEN (8u * 1024u * 1024u)
#define MD_MAX_SHARDS_PER_FRAME 7200u
#define MD_FEC_GROUP_MAX_DATA   16u
#define MD_FEC_GROUP_MAX_PARITY 4u
#define MD_MAX_CTRL_PAYLOAD     (2u * 1024u * 1024u)
#define MD_AUDIO_HDR_LEN        20u
#define MD_MAX_AUDIO_PAYLOAD    1120u

/* Video shard flags */
#define MD_VIDEO_FLAG_KEYFRAME (1u << 0)
#define MD_VIDEO_FLAG_CONFIG   (1u << 1)
#define MD_VIDEO_FLAG_CROPPED  (1u << 2)
#define MD_VIDEO_FLAG_PARITY   (1u << 3)

typedef enum MdPktType {
    MD_PKT_HANDSHAKE_INIT = 0x01,
    MD_PKT_HANDSHAKE_RESP = 0x02,
    MD_PKT_DATA           = 0x03,
    MD_PKT_RESUME_PROBE   = 0x04,
    MD_PKT_RESUME_ACK     = 0x05,
    MD_PKT_REAUTH_HINT    = 0x06,
    MD_PKT_KEEPALIVE      = 0x07
} MdPktType;

typedef enum MdMsgType {
    MD_MSG_VIDEO_SHARD    = 0x10,
    MD_MSG_VIDEO_NACK     = 0x11,
    MD_MSG_RELIABLE_CTRL  = 0x12,
    MD_MSG_RELIABLE_ACK   = 0x13,
    MD_MSG_TELEMETRY      = 0x14,
    MD_MSG_MOUSE_FAST     = 0x15,
    MD_MSG_CURSOR_POS     = 0x16,
    MD_MSG_AUDIO_FRAME    = 0x17
} MdMsgType;

typedef enum MdCtrlKind {
    MD_CTRL_INPUT_MOUSE       = 0x20,
    MD_CTRL_INPUT_SCROLL      = 0x21,
    MD_CTRL_INPUT_KEY         = 0x22,
    MD_CTRL_INPUT_TEXT        = 0x23,
    MD_CTRL_INPUT_MACRO       = 0x24,
    MD_CTRL_CLIPBOARD_TEXT    = 0x25,
    MD_CTRL_CLIPBOARD_IMAGE   = 0x26,
    MD_CTRL_REQUEST_IDR       = 0x27,
    MD_CTRL_STREAM_CONFIG     = 0x28,
    MD_CTRL_WINDOW_LIST_REQ   = 0x29,
    MD_CTRL_WINDOW_LIST_RESP  = 0x2A,
    MD_CTRL_FOCUS_WINDOW      = 0x2B,
    MD_CTRL_AGENT_LIST_REQ    = 0x2C,
    MD_CTRL_AGENT_LIST_RESP   = 0x2D,
    MD_CTRL_WAKE_DISPLAY      = 0x2E,
    MD_CTRL_DISCONNECT        = 0x2F,
    MD_CTRL_CLIPBOARD_IMAGE_PASTE = 0x30,
    MD_CTRL_FREEFALL_TASK     = 0x31,
    MD_CTRL_FREEFALL_STOP     = 0x32,
    MD_CTRL_FREEFALL_CONFIG   = 0x33,
    MD_CTRL_VOICE_AUDIO       = 0x34,
    MD_CTRL_FREEFALL_EVENT    = 0x35,
    MD_CTRL_CURSOR_SHAPE      = 0x36,
    MD_CTRL_ANDROID_ACTION    = 0x37,
    MD_CTRL_ANDROID_STATE     = 0x38
} MdCtrlKind;

/* 24-byte outer UDP header (always authenticated as AAD on encrypted packets). */
typedef struct MdOuterHeader {
    uint32_t magic;
    uint8_t version;
    uint8_t pkt_type;
    uint16_t flags;
    uint64_t session_id;
    uint64_t counter;
} MdOuterHeader;

/* 28-byte inner video shard header (follows 1-byte MdMsgType). */
typedef struct MdVideoShardHeader {
    uint32_t frame_id;
    uint64_t pts_us;
    uint16_t width;
    uint16_t height;
    uint16_t shard_idx;
    uint16_t data_shards;
    uint16_t parity_shards;
    uint16_t payload_len;
    uint8_t codec;
    uint8_t flags;
    uint16_t fec_group_id;
} MdVideoShardHeader;

/* Selective NACK message (follows 1-byte MdMsgType). */
typedef struct MdVideoNack {
    uint32_t frame_id;
    uint16_t base_shard;
    uint16_t flags; /* bit 0 = force IDR immediately */
    uint64_t missing_mask;
} MdVideoNack;

#define MD_NACK_FLAG_FORCE_IDR (1u << 0)

/* Reliable control message chunk header (follows 1-byte MdMsgType). */
typedef struct MdReliableHeader {
    uint32_t seq;
    uint32_t ack;
    uint32_t ack_bits;
    uint8_t ctrl_kind;
    uint8_t frag_flags; /* bit 0 = first, bit 1 = last */
    uint16_t payload_len;
    uint32_t total_len;
    uint32_t frag_offset;
} MdReliableHeader;

#define MD_RELIABLE_HDR_LEN 24u
#define MD_FRAG_FIRST       (1u << 0)
#define MD_FRAG_LAST        (1u << 1)

/* Handshake payload flags */
#define MD_HS_FLAG_PAIRING  (1u << 0)
#define MD_HS_FLAG_WANT_IDR (1u << 1)

/* Fixed-size Noise IK Message 1 inner payload header (followed by optional pairing fields). */
typedef struct MdHandshakeInitPayload {
    uint64_t handshake_seq;
    uint64_t client_time_us;
    uint16_t viewport_width;
    uint16_t viewport_height;
    uint16_t target_fps;
    uint16_t max_bitrate_kbps;
    uint8_t codec;
    uint8_t preset;
    uint32_t focus_window_id;
    uint8_t hs_flags;
    uint8_t crop_to_window;
    uint8_t hi_dpi;
    uint8_t path_kind;
    /* Present when hs_flags & MD_HS_FLAG_PAIRING: */
    uint8_t pair_token[16];
    uint8_t client_ed25519_pk[32];
    uint8_t binding_sig[64];
    char device_name[MD_MAX_NAME_LEN];
} MdHandshakeInitPayload;

typedef struct MdHandshakeRespPayload {
    uint64_t session_id;
    uint64_t server_time_us;
    uint16_t display_width;
    uint16_t display_height;
    uint16_t stream_fps;
    uint8_t codec;
    uint8_t paired_now;
    char host_name[MD_MAX_NAME_LEN];
} MdHandshakeRespPayload;

/* Wire encode/decode helpers (strict little-endian, zero unaligned casts). */
MdStatus md_wire_encode_outer(const MdOuterHeader *hdr, uint8_t *out, size_t out_cap);
MdStatus md_wire_decode_outer(const uint8_t *in, size_t in_len, MdOuterHeader *hdr);

MdStatus md_wire_encode_video_shard(const MdVideoShardHeader *hdr,
                                    const uint8_t *payload,
                                    uint8_t *out,
                                    size_t out_cap,
                                    size_t *out_len);
MdStatus md_wire_decode_video_shard(const uint8_t *in,
                                    size_t in_len,
                                    MdVideoShardHeader *hdr,
                                    const uint8_t **payload_ptr);

MdStatus md_wire_encode_nack(const MdVideoNack *nack,
                             uint8_t *out,
                             size_t out_cap,
                             size_t *out_len);
MdStatus md_wire_decode_nack(const uint8_t *in, size_t in_len, MdVideoNack *nack);

MdStatus md_wire_encode_reliable(const MdReliableHeader *hdr,
                                 const uint8_t *payload,
                                 uint8_t *out,
                                 size_t out_cap,
                                 size_t *out_len);
MdStatus md_wire_decode_reliable(const uint8_t *in,
                                 size_t in_len,
                                 MdReliableHeader *hdr,
                                 const uint8_t **payload_ptr);

MdStatus md_wire_encode_hs_init_payload(const MdHandshakeInitPayload *p,
                                        uint8_t *out,
                                        size_t out_cap,
                                        size_t *out_len);
MdStatus md_wire_decode_hs_init_payload(const uint8_t *in,
                                        size_t in_len,
                                        MdHandshakeInitPayload *p);

MdStatus md_wire_encode_hs_resp_payload(const MdHandshakeRespPayload *p,
                                        uint8_t *out,
                                        size_t out_cap,
                                        size_t *out_len);
MdStatus md_wire_decode_hs_resp_payload(const uint8_t *in,
                                        size_t in_len,
                                        MdHandshakeRespPayload *p);

MdStatus md_wire_encode_stream_config(const MdStreamConfig *cfg,
                                      uint8_t *out,
                                      size_t out_cap,
                                      size_t *out_len);
MdStatus md_wire_decode_stream_config(const uint8_t *in,
                                      size_t in_len,
                                      MdStreamConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_WIRE_H */
