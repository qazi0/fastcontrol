#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_WIN32)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#endif

#include "screen/md_agent.h"
#include "screen/md_input.h"
#include "screen/md_types.h"
#include "screen/md_wire.h"
#include "md_endian.h"

#if defined(_WIN32)
#include "fc_win32_compat.h"
#else
#include <string.h>
#include <time.h>
#endif

#define MD_NACK_WIRE_LEN        16u
#define MD_HS_INIT_BASE_LEN     34u
#define MD_HS_INIT_PAIR_LEN     (34u + 16u + 32u + 64u + MD_MAX_NAME_LEN)
#define MD_HS_RESP_WIRE_LEN     (24u + MD_MAX_NAME_LEN)
#define MD_STREAM_CFG_WIRE_LEN  16u
#define MD_MOUSE_WIRE_LEN       12u
#define MD_SCROLL_WIRE_LEN      10u
#define MD_KEY_WIRE_LEN         4u
#define MD_MACRO_WIRE_LEN       2u
#define MD_FOCUS_WIRE_LEN       6u

const char *md_status_str(MdStatus status) {
    switch (status) {
        case MD_OK:                  return "OK";
        case MD_ERR_INVALID_ARG:     return "Invalid argument";
        case MD_ERR_NOMEM:           return "Out of memory";
        case MD_ERR_BUFFER_TOO_SMALL:return "Buffer too small";
        case MD_ERR_CRYPTO:          return "Crypto failure";
        case MD_ERR_AUTH:            return "Authentication failed";
        case MD_ERR_REPLAY:          return "Replay detected";
        case MD_ERR_EXPIRED:         return "Expired";
        case MD_ERR_IO:              return "I/O error";
        case MD_ERR_SOCKET:          return "Socket error";
        case MD_ERR_TIMEOUT:         return "Timed out";
        case MD_ERR_NOT_PAIRED:      return "Device not paired";
        case MD_ERR_PROTOCOL:        return "Protocol error";
        case MD_ERR_UNSUPPORTED:     return "Unsupported";
        case MD_ERR_PERMISSION:      return "Permission required";
        case MD_ERR_BUSY:            return "Busy";
        default:                     return "Unknown error";
    }
}

#if defined(_WIN32)
static INIT_ONCE g_md_qpc_once = INIT_ONCE_STATIC_INIT;
static LARGE_INTEGER g_md_qpc_freq;

static BOOL CALLBACK md_qpc_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    QueryPerformanceFrequency(&g_md_qpc_freq);
    if (g_md_qpc_freq.QuadPart <= 0) {
        g_md_qpc_freq.QuadPart = 10000000LL;
    }
    return TRUE;
}

uint64_t md_now_us(void) {
    InitOnceExecuteOnce(&g_md_qpc_once, md_qpc_init_cb, NULL, NULL);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    uint64_t freq = (uint64_t)g_md_qpc_freq.QuadPart;
    uint64_t counts = (now.QuadPart > 0) ? (uint64_t)now.QuadPart : 0u;
    return (counts / freq) * 1000000ULL + ((counts % freq) * 1000000ULL) / freq;
}

uint64_t md_now_unix_s(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    const uint64_t epoch_diff = 116444736000000000ULL;
    if (ticks < epoch_diff) {
        return 0u;
    }
    return (ticks - epoch_diff) / 10000000ULL;
}
#else
uint64_t md_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

uint64_t md_now_unix_s(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0u;
    }
    if (ts.tv_sec < 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec;
}
#endif

static bool md_valid_pkt_type(uint8_t pkt_type) {
    return pkt_type >= (uint8_t)MD_PKT_HANDSHAKE_INIT &&
           pkt_type <= (uint8_t)MD_PKT_KEEPALIVE;
}

static bool md_valid_codec(uint8_t codec) {
    return codec == (uint8_t)MD_CODEC_HEVC || codec == (uint8_t)MD_CODEC_H264;
}

static bool md_valid_preset(uint8_t preset) {
    return preset <= (uint8_t)MD_QUALITY_LOW_BANDWIDTH;
}

static bool md_valid_path_kind(uint8_t path_kind) {
    return path_kind <= (uint8_t)MD_PATH_DIRECT;
}

static size_t md_bounded_strlen(const char *s, size_t max_len) {
    size_t n = 0u;
    while (n < max_len && s[n] != '\0') {
        ++n;
    }
    return n;
}

MdStatus md_wire_encode_outer(const MdOuterHeader *hdr, uint8_t *out, size_t out_cap) {
    if (!hdr || !out) {
        return MD_ERR_INVALID_ARG;
    }
    if (out_cap < MD_OUTER_HDR_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u32_le(out + 0u, hdr->magic);
    out[4u] = hdr->version;
    out[5u] = hdr->pkt_type;
    md_put_u16_le(out + 6u, hdr->flags);
    md_put_u64_le(out + 8u, hdr->session_id);
    md_put_u64_le(out + 16u, hdr->counter);
    return MD_OK;
}

MdStatus md_wire_decode_outer(const uint8_t *in, size_t in_len, MdOuterHeader *hdr) {
    if (!in || !hdr) {
        return MD_ERR_INVALID_ARG;
    }
    if (in_len < MD_OUTER_HDR_LEN) {
        return MD_ERR_PROTOCOL;
    }
    uint32_t magic = md_get_u32_le(in + 0u);
    uint8_t version = in[4u];
    uint8_t pkt_type = in[5u];
    if (magic != MD_WIRE_MAGIC || version != (uint8_t)MD_PROTO_VERSION || !md_valid_pkt_type(pkt_type)) {
        return MD_ERR_PROTOCOL;
    }
    hdr->magic = magic;
    hdr->version = version;
    hdr->pkt_type = pkt_type;
    hdr->flags = md_get_u16_le(in + 6u);
    hdr->session_id = md_get_u64_le(in + 8u);
    hdr->counter = md_get_u64_le(in + 16u);
    return MD_OK;
}

static bool md_valid_video_shard_hdr(const MdVideoShardHeader *hdr) {
    bool is_parity = (hdr->flags & MD_VIDEO_FLAG_PARITY) != 0u;
    uint16_t max_len = is_parity ? (uint16_t)MD_MAX_VIDEO_PARITY_SHARD
                                 : (uint16_t)MD_MAX_VIDEO_DATA_SHARD;
    if (hdr->payload_len > max_len) {
        return false;
    }
    if (hdr->data_shards == 0u || hdr->data_shards > MD_MAX_SHARDS_PER_FRAME) {
        return false;
    }
    if (hdr->parity_shards > MD_MAX_SHARDS_PER_FRAME) {
        return false;
    }
    if ((uint32_t)hdr->shard_idx >= (uint32_t)hdr->data_shards + (uint32_t)hdr->parity_shards) {
        return false;
    }
    if (is_parity) {
        if (hdr->shard_idx < hdr->data_shards) {
            return false;
        }
    } else {
        if (hdr->shard_idx >= hdr->data_shards) {
            return false;
        }
    }
    if (!md_valid_codec(hdr->codec)) {
        return false;
    }
    return true;
}

MdStatus md_wire_encode_video_shard(const MdVideoShardHeader *hdr,
                                    const uint8_t *payload,
                                    uint8_t *out,
                                    size_t out_cap,
                                    size_t *out_len) {
    if (!hdr || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (!md_valid_video_shard_hdr(hdr)) {
        return MD_ERR_INVALID_ARG;
    }
    if (hdr->payload_len > 0u && !payload) {
        return MD_ERR_INVALID_ARG;
    }
    size_t total = MD_VIDEO_SHARD_HDR_LEN + (size_t)hdr->payload_len;
    if (out_cap < total) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u32_le(out + 0u, hdr->frame_id);
    md_put_u64_le(out + 4u, hdr->pts_us);
    md_put_u16_le(out + 12u, hdr->width);
    md_put_u16_le(out + 14u, hdr->height);
    md_put_u16_le(out + 16u, hdr->shard_idx);
    md_put_u16_le(out + 18u, hdr->data_shards);
    md_put_u16_le(out + 20u, hdr->parity_shards);
    md_put_u16_le(out + 22u, hdr->payload_len);
    out[24u] = hdr->codec;
    out[25u] = hdr->flags;
    md_put_u16_le(out + 26u, hdr->fec_group_id);
    if (hdr->payload_len > 0u) {
        memcpy(out + MD_VIDEO_SHARD_HDR_LEN, payload, hdr->payload_len);
    }
    *out_len = total;
    return MD_OK;
}

MdStatus md_wire_decode_video_shard(const uint8_t *in,
                                    size_t in_len,
                                    MdVideoShardHeader *hdr,
                                    const uint8_t **payload_ptr) {
    if (!in || !hdr || !payload_ptr) {
        return MD_ERR_INVALID_ARG;
    }
    if (in_len < MD_VIDEO_SHARD_HDR_LEN) {
        return MD_ERR_PROTOCOL;
    }
    MdVideoShardHeader tmp;
    tmp.frame_id = md_get_u32_le(in + 0u);
    tmp.pts_us = md_get_u64_le(in + 4u);
    tmp.width = md_get_u16_le(in + 12u);
    tmp.height = md_get_u16_le(in + 14u);
    tmp.shard_idx = md_get_u16_le(in + 16u);
    tmp.data_shards = md_get_u16_le(in + 18u);
    tmp.parity_shards = md_get_u16_le(in + 20u);
    tmp.payload_len = md_get_u16_le(in + 22u);
    tmp.codec = in[24u];
    tmp.flags = in[25u];
    tmp.fec_group_id = md_get_u16_le(in + 26u);

    if (!md_valid_video_shard_hdr(&tmp)) {
        return MD_ERR_PROTOCOL;
    }
    if (in_len != MD_VIDEO_SHARD_HDR_LEN + (size_t)tmp.payload_len) {
        return MD_ERR_PROTOCOL;
    }
    *hdr = tmp;
    *payload_ptr = (tmp.payload_len > 0u) ? (in + MD_VIDEO_SHARD_HDR_LEN) : NULL;
    return MD_OK;
}

MdStatus md_wire_encode_nack(const MdVideoNack *nack,
                             uint8_t *out,
                             size_t out_cap,
                             size_t *out_len) {
    if (!nack || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (out_cap < MD_NACK_WIRE_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u32_le(out + 0u, nack->frame_id);
    md_put_u16_le(out + 4u, nack->base_shard);
    md_put_u16_le(out + 6u, nack->flags);
    md_put_u64_le(out + 8u, nack->missing_mask);
    *out_len = MD_NACK_WIRE_LEN;
    return MD_OK;
}

MdStatus md_wire_decode_nack(const uint8_t *in, size_t in_len, MdVideoNack *nack) {
    if (!in || !nack) {
        return MD_ERR_INVALID_ARG;
    }
    if (in_len != MD_NACK_WIRE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    nack->frame_id = md_get_u32_le(in + 0u);
    nack->base_shard = md_get_u16_le(in + 4u);
    nack->flags = md_get_u16_le(in + 6u);
    nack->missing_mask = md_get_u64_le(in + 8u);
    return MD_OK;
}

MdStatus md_wire_encode_reliable(const MdReliableHeader *hdr,
                                 const uint8_t *payload,
                                 uint8_t *out,
                                 size_t out_cap,
                                 size_t *out_len) {
    if (!hdr || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (hdr->total_len > MD_MAX_CTRL_PAYLOAD) {
        return MD_ERR_INVALID_ARG;
    }
    if (hdr->payload_len > 0u) {
        if (!payload) {
            return MD_ERR_INVALID_ARG;
        }
        if (hdr->frag_offset > hdr->total_len ||
            (uint32_t)hdr->payload_len > hdr->total_len - hdr->frag_offset) {
            return MD_ERR_INVALID_ARG;
        }
    }
    size_t total = MD_RELIABLE_HDR_LEN + (size_t)hdr->payload_len;
    if (out_cap < total) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u32_le(out + 0u, hdr->seq);
    md_put_u32_le(out + 4u, hdr->ack);
    md_put_u32_le(out + 8u, hdr->ack_bits);
    out[12u] = hdr->ctrl_kind;
    out[13u] = hdr->frag_flags;
    md_put_u16_le(out + 14u, hdr->payload_len);
    md_put_u32_le(out + 16u, hdr->total_len);
    md_put_u32_le(out + 20u, hdr->frag_offset);
    if (hdr->payload_len > 0u) {
        memcpy(out + MD_RELIABLE_HDR_LEN, payload, hdr->payload_len);
    }
    *out_len = total;
    return MD_OK;
}

MdStatus md_wire_decode_reliable(const uint8_t *in,
                                 size_t in_len,
                                 MdReliableHeader *hdr,
                                 const uint8_t **payload_ptr) {
    if (!in || !hdr || !payload_ptr) {
        return MD_ERR_INVALID_ARG;
    }
    if (in_len < MD_RELIABLE_HDR_LEN) {
        return MD_ERR_PROTOCOL;
    }
    MdReliableHeader tmp;
    tmp.seq = md_get_u32_le(in + 0u);
    tmp.ack = md_get_u32_le(in + 4u);
    tmp.ack_bits = md_get_u32_le(in + 8u);
    tmp.ctrl_kind = in[12u];
    tmp.frag_flags = in[13u];
    tmp.payload_len = md_get_u16_le(in + 14u);
    tmp.total_len = md_get_u32_le(in + 16u);
    tmp.frag_offset = md_get_u32_le(in + 20u);

    if (in_len != MD_RELIABLE_HDR_LEN + (size_t)tmp.payload_len) {
        return MD_ERR_PROTOCOL;
    }
    if (tmp.total_len > MD_MAX_CTRL_PAYLOAD) {
        return MD_ERR_PROTOCOL;
    }
    if (tmp.payload_len > 0u) {
        if (tmp.frag_offset > tmp.total_len ||
            (uint32_t)tmp.payload_len > tmp.total_len - tmp.frag_offset) {
            return MD_ERR_PROTOCOL;
        }
    }
    *hdr = tmp;
    *payload_ptr = (tmp.payload_len > 0u) ? (in + MD_RELIABLE_HDR_LEN) : NULL;
    return MD_OK;
}

MdStatus md_wire_encode_hs_init_payload(const MdHandshakeInitPayload *p,
                                        uint8_t *out,
                                        size_t out_cap,
                                        size_t *out_len) {
    if (!p || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    bool pairing = (p->hs_flags & MD_HS_FLAG_PAIRING) != 0u;
    size_t need = pairing ? MD_HS_INIT_PAIR_LEN : MD_HS_INIT_BASE_LEN;
    if (out_cap < need) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u64_le(out + 0u, p->handshake_seq);
    md_put_u64_le(out + 8u, p->client_time_us);
    md_put_u16_le(out + 16u, p->viewport_width);
    md_put_u16_le(out + 18u, p->viewport_height);
    md_put_u16_le(out + 20u, p->target_fps);
    md_put_u16_le(out + 22u, p->max_bitrate_kbps);
    out[24u] = p->codec;
    out[25u] = p->preset;
    md_put_u32_le(out + 26u, p->focus_window_id);
    out[30u] = p->hs_flags;
    out[31u] = p->crop_to_window ? 1u : 0u;
    out[32u] = p->hi_dpi;
    out[33u] = p->path_kind;
    if (pairing) {
        memcpy(out + 34u, p->pair_token, 16u);
        memcpy(out + 50u, p->client_ed25519_pk, 32u);
        memcpy(out + 82u, p->binding_sig, 64u);
        memset(out + 146u, 0, MD_MAX_NAME_LEN);
        size_t nlen = md_bounded_strlen(p->device_name, MD_MAX_NAME_LEN - 1u);
        if (nlen > 0u) {
            memcpy(out + 146u, p->device_name, nlen);
        }
    }
    *out_len = need;
    return MD_OK;
}

MdStatus md_wire_decode_hs_init_payload(const uint8_t *in,
                                        size_t in_len,
                                        MdHandshakeInitPayload *p) {
    if (!in || !p) {
        return MD_ERR_INVALID_ARG;
    }
    if (in_len < MD_HS_INIT_BASE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    memset(p, 0, sizeof(*p));
    p->handshake_seq = md_get_u64_le(in + 0u);
    p->client_time_us = md_get_u64_le(in + 8u);
    p->viewport_width = md_get_u16_le(in + 16u);
    p->viewport_height = md_get_u16_le(in + 18u);
    p->target_fps = md_get_u16_le(in + 20u);
    p->max_bitrate_kbps = md_get_u16_le(in + 22u);
    p->codec = in[24u];
    p->preset = in[25u];
    p->focus_window_id = md_get_u32_le(in + 26u);
    p->hs_flags = in[30u];
    p->crop_to_window = in[31u] ? 1u : 0u;
    p->hi_dpi = in[32u];
    p->path_kind = in[33u];

    if (!md_valid_codec(p->codec) || !md_valid_preset(p->preset) ||
        !md_valid_path_kind(p->path_kind)) {
        return MD_ERR_PROTOCOL;
    }
    bool pairing = (p->hs_flags & MD_HS_FLAG_PAIRING) != 0u;
    if (pairing) {
        if (in_len != MD_HS_INIT_PAIR_LEN) {
            return MD_ERR_PROTOCOL;
        }
        memcpy(p->pair_token, in + 34u, 16u);
        memcpy(p->client_ed25519_pk, in + 50u, 32u);
        memcpy(p->binding_sig, in + 82u, 64u);
        memcpy(p->device_name, in + 146u, MD_MAX_NAME_LEN);
        p->device_name[MD_MAX_NAME_LEN - 1u] = '\0';
    } else {
        if (in_len != MD_HS_INIT_BASE_LEN) {
            return MD_ERR_PROTOCOL;
        }
    }
    return MD_OK;
}

MdStatus md_wire_encode_hs_resp_payload(const MdHandshakeRespPayload *p,
                                        uint8_t *out,
                                        size_t out_cap,
                                        size_t *out_len) {
    if (!p || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (out_cap < MD_HS_RESP_WIRE_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u64_le(out + 0u, p->session_id);
    md_put_u64_le(out + 8u, p->server_time_us);
    md_put_u16_le(out + 16u, p->display_width);
    md_put_u16_le(out + 18u, p->display_height);
    md_put_u16_le(out + 20u, p->stream_fps);
    out[22u] = p->codec;
    out[23u] = p->paired_now;
    memset(out + 24u, 0, MD_MAX_NAME_LEN);
    size_t nlen = md_bounded_strlen(p->host_name, MD_MAX_NAME_LEN - 1u);
    if (nlen > 0u) {
        memcpy(out + 24u, p->host_name, nlen);
    }
    *out_len = MD_HS_RESP_WIRE_LEN;
    return MD_OK;
}

MdStatus md_wire_decode_hs_resp_payload(const uint8_t *in,
                                        size_t in_len,
                                        MdHandshakeRespPayload *p) {
    if (!in || !p) {
        return MD_ERR_INVALID_ARG;
    }
    if (in_len != MD_HS_RESP_WIRE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    memset(p, 0, sizeof(*p));
    p->session_id = md_get_u64_le(in + 0u);
    p->server_time_us = md_get_u64_le(in + 8u);
    p->display_width = md_get_u16_le(in + 16u);
    p->display_height = md_get_u16_le(in + 18u);
    p->stream_fps = md_get_u16_le(in + 20u);
    p->codec = in[22u];
    p->paired_now = in[23u];
    if (!md_valid_codec(p->codec)) {
        return MD_ERR_PROTOCOL;
    }
    memcpy(p->host_name, in + 24u, MD_MAX_NAME_LEN);
    p->host_name[MD_MAX_NAME_LEN - 1u] = '\0';
    return MD_OK;
}

MdStatus md_wire_encode_stream_config(const MdStreamConfig *cfg,
                                      uint8_t *out,
                                      size_t out_cap,
                                      size_t *out_len) {
    if (!cfg || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (out_cap < MD_STREAM_CFG_WIRE_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u16_le(out + 0u, cfg->target_width);
    md_put_u16_le(out + 2u, cfg->target_height);
    md_put_u16_le(out + 4u, cfg->target_fps);
    md_put_u16_le(out + 6u, cfg->max_bitrate_kbps);
    out[8u] = (uint8_t)cfg->codec;
    out[9u] = (uint8_t)cfg->preset;
    md_put_u32_le(out + 10u, cfg->focus_window_id);
    out[14u] = cfg->crop_to_window ? 1u : 0u;
    out[15u] = cfg->hi_dpi;
    *out_len = MD_STREAM_CFG_WIRE_LEN;
    return MD_OK;
}

MdStatus md_wire_decode_stream_config(const uint8_t *in,
                                      size_t in_len,
                                      MdStreamConfig *cfg) {
    if (!in || !cfg) {
        return MD_ERR_INVALID_ARG;
    }
    if (in_len != MD_STREAM_CFG_WIRE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    uint8_t codec = in[8u];
    uint8_t preset = in[9u];
    if (!md_valid_codec(codec) || !md_valid_preset(preset)) {
        return MD_ERR_PROTOCOL;
    }
    cfg->target_width = md_get_u16_le(in + 0u);
    cfg->target_height = md_get_u16_le(in + 2u);
    cfg->target_fps = md_get_u16_le(in + 4u);
    cfg->max_bitrate_kbps = md_get_u16_le(in + 6u);
    cfg->codec = (MdVideoCodec)codec;
    cfg->preset = (MdQualityPreset)preset;
    cfg->focus_window_id = md_get_u32_le(in + 10u);
    cfg->crop_to_window = in[14u] ? 1u : 0u;
    cfg->hi_dpi = in[15u];
    return MD_OK;
}

/* ---- Input codecs (md_input.h) ---- */

MdStatus md_input_encode_mouse(const MdMouseEvent *ev, uint8_t *out, size_t cap, size_t *out_len) {
    if (!ev || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (ev->action < (uint8_t)MD_MOUSE_MOVE_ABS || ev->action > (uint8_t)MD_MOUSE_UP_AT_CURSOR) {
        return MD_ERR_INVALID_ARG;
    }
    if (ev->button > (uint8_t)MD_BTN_MIDDLE) {
        return MD_ERR_INVALID_ARG;
    }
    if (cap < MD_MOUSE_WIRE_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    out[0u] = ev->action;
    out[1u] = ev->button;
    out[2u] = ev->click_count;
    out[3u] = ev->modifiers;
    md_put_i32_le(out + 4u, ev->x);
    md_put_i32_le(out + 8u, ev->y);
    *out_len = MD_MOUSE_WIRE_LEN;
    return MD_OK;
}

MdStatus md_input_decode_mouse(const uint8_t *in, size_t len, MdMouseEvent *ev) {
    if (!in || !ev) {
        return MD_ERR_INVALID_ARG;
    }
    if (len != MD_MOUSE_WIRE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    if (in[0u] < (uint8_t)MD_MOUSE_MOVE_ABS || in[0u] > (uint8_t)MD_MOUSE_UP_AT_CURSOR) {
        return MD_ERR_PROTOCOL;
    }
    if (in[1u] > (uint8_t)MD_BTN_MIDDLE) {
        return MD_ERR_PROTOCOL;
    }
    ev->action = in[0u];
    ev->button = in[1u];
    ev->click_count = in[2u];
    ev->modifiers = in[3u];
    ev->x = md_get_i32_le(in + 4u);
    ev->y = md_get_i32_le(in + 8u);
    return MD_OK;
}

MdStatus md_input_encode_scroll(const MdScrollEvent *ev, uint8_t *out, size_t cap, size_t *out_len) {
    if (!ev || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (cap < MD_SCROLL_WIRE_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_i32_le(out + 0u, ev->dx_px);
    md_put_i32_le(out + 4u, ev->dy_px);
    out[8u] = ev->modifiers;
    out[9u] = ev->phase;
    *out_len = MD_SCROLL_WIRE_LEN;
    return MD_OK;
}

MdStatus md_input_decode_scroll(const uint8_t *in, size_t len, MdScrollEvent *ev) {
    if (!in || !ev) {
        return MD_ERR_INVALID_ARG;
    }
    if (len != MD_SCROLL_WIRE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    if (in[9u] > 3u) {
        return MD_ERR_PROTOCOL;
    }
    ev->dx_px = md_get_i32_le(in + 0u);
    ev->dy_px = md_get_i32_le(in + 4u);
    ev->modifiers = in[8u];
    ev->phase = in[9u];
    return MD_OK;
}

MdStatus md_input_encode_key(const MdKeyEvent *ev, uint8_t *out, size_t cap, size_t *out_len) {
    if (!ev || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (cap < MD_KEY_WIRE_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u16_le(out + 0u, ev->mac_keycode);
    out[2u] = ev->is_down ? 1u : 0u;
    out[3u] = ev->modifiers;
    *out_len = MD_KEY_WIRE_LEN;
    return MD_OK;
}

MdStatus md_input_decode_key(const uint8_t *in, size_t len, MdKeyEvent *ev) {
    if (!in || !ev) {
        return MD_ERR_INVALID_ARG;
    }
    if (len != MD_KEY_WIRE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    ev->mac_keycode = md_get_u16_le(in + 0u);
    ev->is_down = in[2u] ? 1u : 0u;
    ev->modifiers = in[3u];
    return MD_OK;
}

MdStatus md_input_encode_macro(MdMacroKind kind, uint8_t *out, size_t cap, size_t *out_len) {
    if (!out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (kind < MD_MACRO_APPROVE_ENTER || kind > MD_MACRO_ENTER) {
        return MD_ERR_INVALID_ARG;
    }
    if (cap < MD_MACRO_WIRE_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u16_le(out, (uint16_t)kind);
    *out_len = MD_MACRO_WIRE_LEN;
    return MD_OK;
}

MdStatus md_input_decode_macro(const uint8_t *in, size_t len, MdMacroKind *kind) {
    if (!in || !kind) {
        return MD_ERR_INVALID_ARG;
    }
    if (len != MD_MACRO_WIRE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    uint16_t raw = md_get_u16_le(in);
    if (raw < (uint16_t)MD_MACRO_APPROVE_ENTER || raw > (uint16_t)MD_MACRO_ENTER) {
        return MD_ERR_PROTOCOL;
    }
    *kind = (MdMacroKind)raw;
    return MD_OK;
}

MdStatus md_input_encode_focus_window(const MdFocusWindowCmd *cmd, uint8_t *out, size_t cap, size_t *out_len) {
    if (!cmd || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (cap < MD_FOCUS_WIRE_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u32_le(out + 0u, cmd->window_id);
    out[4u] = cmd->crop_to_window ? 1u : 0u;
    out[5u] = cmd->raise_window ? 1u : 0u;
    *out_len = MD_FOCUS_WIRE_LEN;
    return MD_OK;
}

MdStatus md_input_decode_focus_window(const uint8_t *in, size_t len, MdFocusWindowCmd *cmd) {
    if (!in || !cmd) {
        return MD_ERR_INVALID_ARG;
    }
    if (len != MD_FOCUS_WIRE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    cmd->window_id = md_get_u32_le(in + 0u);
    cmd->crop_to_window = in[4u] ? 1u : 0u;
    cmd->raise_window = in[5u] ? 1u : 0u;
    return MD_OK;
}

MdStatus md_input_encode_android_action(const MdAndroidActionCmd *cmd,
                                        uint8_t *out,
                                        size_t cap,
                                        size_t *out_len) {
    if (!cmd || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (cmd->action_id < (uint8_t)MD_ANDROID_ACTION_BACK ||
        cmd->action_id > (uint8_t)MD_ANDROID_ACTION_NOTIFICATIONS) {
        return MD_ERR_INVALID_ARG;
    }
    if (cmd->action_id == (uint8_t)MD_ANDROID_ACTION_SCREEN_OFF &&
        cmd->arg > MD_ANDROID_SCREEN_TOGGLE) {
        return MD_ERR_INVALID_ARG;
    }
    if (cap < MD_ANDROID_ACTION_WIRE_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    out[0u] = cmd->action_id;
    out[1u] = cmd->arg;
    *out_len = MD_ANDROID_ACTION_WIRE_LEN;
    return MD_OK;
}

MdStatus md_input_decode_android_action(const uint8_t *in,
                                        size_t len,
                                        MdAndroidActionCmd *cmd) {
    if (!in || !cmd) {
        return MD_ERR_INVALID_ARG;
    }
    if (len != MD_ANDROID_ACTION_WIRE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    uint8_t action_id = in[0u];
    uint8_t arg = in[1u];
    if (action_id < (uint8_t)MD_ANDROID_ACTION_BACK ||
        action_id > (uint8_t)MD_ANDROID_ACTION_NOTIFICATIONS) {
        return MD_ERR_PROTOCOL;
    }
    if (action_id == (uint8_t)MD_ANDROID_ACTION_SCREEN_OFF &&
        arg > MD_ANDROID_SCREEN_TOGGLE) {
        return MD_ERR_PROTOCOL;
    }
    cmd->action_id = action_id;
    cmd->arg = arg;
    return MD_OK;
}

MdStatus md_input_encode_android_state(const MdAndroidStateMsg *state,
                                       uint8_t *out,
                                       size_t cap,
                                       size_t *out_len) {
    if (!state || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (state->capture_mode > MD_ANDROID_CAPTURE_TIER2) {
        return MD_ERR_INVALID_ARG;
    }
    if (cap < MD_ANDROID_STATE_WIRE_LEN) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    out[0u] = state->screen_off ? 1u : 0u;
    out[1u] = state->capture_mode;
    out[2u] = state->locked ? 1u : 0u;
    out[3u] = 0u;
    *out_len = MD_ANDROID_STATE_WIRE_LEN;
    return MD_OK;
}

MdStatus md_input_decode_android_state(const uint8_t *in,
                                       size_t len,
                                       MdAndroidStateMsg *state) {
    if (!in || !state) {
        return MD_ERR_INVALID_ARG;
    }
    if (len != MD_ANDROID_STATE_WIRE_LEN) {
        return MD_ERR_PROTOCOL;
    }
    if (in[1u] > MD_ANDROID_CAPTURE_TIER2) {
        return MD_ERR_PROTOCOL;
    }
    state->screen_off = in[0u] ? 1u : 0u;
    state->capture_mode = in[1u];
    state->locked = in[2u] ? 1u : 0u;
    state->reserved = in[3u];
    return MD_OK;
}

/* ---- Agent & Window list codecs (md_agent.h) ---- */

MdStatus md_agent_encode_window_list(const MdWindowList *list,
                                     uint8_t *out,
                                     size_t out_cap,
                                     size_t *out_len) {
    if (!list || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (list->count > MD_MAX_WINDOWS) {
        return MD_ERR_INVALID_ARG;
    }
    size_t pos = 0u;
    if (out_cap < 10u) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u16_le(out + 0u, list->count);
    md_put_u32_le(out + 2u, list->active_window_id);
    md_put_u16_le(out + 6u, list->display_width);
    md_put_u16_le(out + 8u, list->display_height);
    pos = 10u;

    for (uint16_t i = 0u; i < list->count; ++i) {
        const MdWindowInfo *w = &list->items[i];
        size_t app_len = md_bounded_strlen(w->app_name, MD_MAX_NAME_LEN - 1u);
        size_t title_len = md_bounded_strlen(w->title, MD_MAX_TITLE_LEN - 1u);
        size_t need = 24u + 1u + app_len + 1u + title_len;
        if (pos + need > out_cap) {
            return MD_ERR_BUFFER_TOO_SMALL;
        }
        md_put_u32_le(out + pos + 0u, w->window_id);
        md_put_i32_le(out + pos + 4u, w->pid);
        md_put_i32_le(out + pos + 8u, w->x);
        md_put_i32_le(out + pos + 12u, w->y);
        md_put_u16_le(out + pos + 16u, w->width);
        md_put_u16_le(out + pos + 18u, w->height);
        out[pos + 20u] = w->is_onscreen;
        out[pos + 21u] = w->is_focused;
        out[pos + 22u] = w->is_coding_app;
        out[pos + 23u] = w->reserved;
        pos += 24u;

        out[pos++] = (uint8_t)app_len;
        if (app_len > 0u) {
            memcpy(out + pos, w->app_name, app_len);
            pos += app_len;
        }
        out[pos++] = (uint8_t)title_len;
        if (title_len > 0u) {
            memcpy(out + pos, w->title, title_len);
            pos += title_len;
        }
    }
    *out_len = pos;
    return MD_OK;
}

MdStatus md_agent_decode_window_list(const uint8_t *in,
                                     size_t in_len,
                                     MdWindowList *list) {
    if (!in || !list) {
        return MD_ERR_INVALID_ARG;
    }
    if (in_len < 10u) {
        return MD_ERR_PROTOCOL;
    }
    memset(list, 0, sizeof(*list));
    uint16_t count = md_get_u16_le(in + 0u);
    if (count > MD_MAX_WINDOWS) {
        return MD_ERR_PROTOCOL;
    }
    list->count = count;
    list->active_window_id = md_get_u32_le(in + 2u);
    list->display_width = md_get_u16_le(in + 6u);
    list->display_height = md_get_u16_le(in + 8u);
    size_t pos = 10u;

    for (uint16_t i = 0u; i < count; ++i) {
        if (pos + 25u > in_len) {
            return MD_ERR_PROTOCOL;
        }
        MdWindowInfo *w = &list->items[i];
        w->window_id = md_get_u32_le(in + pos + 0u);
        w->pid = md_get_i32_le(in + pos + 4u);
        w->x = md_get_i32_le(in + pos + 8u);
        w->y = md_get_i32_le(in + pos + 12u);
        w->width = md_get_u16_le(in + pos + 16u);
        w->height = md_get_u16_le(in + pos + 18u);
        w->is_onscreen = in[pos + 20u];
        w->is_focused = in[pos + 21u];
        w->is_coding_app = in[pos + 22u];
        w->reserved = in[pos + 23u];
        pos += 24u;

        uint8_t app_len = in[pos++];
        if (app_len >= MD_MAX_NAME_LEN || pos + (size_t)app_len + 1u > in_len) {
            return MD_ERR_PROTOCOL;
        }
        if (app_len > 0u) {
            memcpy(w->app_name, in + pos, app_len);
            pos += app_len;
        }
        w->app_name[app_len] = '\0';

        uint8_t title_len = in[pos++];
        if (title_len >= MD_MAX_TITLE_LEN || pos + (size_t)title_len > in_len) {
            return MD_ERR_PROTOCOL;
        }
        if (title_len > 0u) {
            memcpy(w->title, in + pos, title_len);
            pos += title_len;
        }
        w->title[title_len] = '\0';
    }
    if (pos != in_len) {
        return MD_ERR_PROTOCOL;
    }
    return MD_OK;
}

MdStatus md_agent_encode_agent_list(const MdAgentList *list,
                                    uint8_t *out,
                                    size_t out_cap,
                                    size_t *out_len) {
    if (!list || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (list->count > MD_MAX_AGENTS) {
        return MD_ERR_INVALID_ARG;
    }
    if (out_cap < 10u) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    md_put_u16_le(out + 0u, list->count);
    md_put_u64_le(out + 2u, list->sampled_at_unix);
    size_t pos = 10u;

    for (uint16_t i = 0u; i < list->count; ++i) {
        const MdAgentSession *s = &list->items[i];
        size_t sid_len = md_bounded_strlen(s->session_id, MD_MAX_NAME_LEN - 1u);
        size_t title_len = md_bounded_strlen(s->title, sizeof(s->title) - 1u);
        size_t detail_len = md_bounded_strlen(s->detail, MD_MAX_TITLE_LEN - 1u);
        size_t need = 18u + 1u + sid_len + 1u + title_len + 1u + detail_len;
        if (pos + need > out_cap) {
            return MD_ERR_BUFFER_TOO_SMALL;
        }
        out[pos + 0u] = s->kind;
        out[pos + 1u] = s->state;
        md_put_u32_le(out + pos + 2u, s->window_id);
        md_put_i32_le(out + pos + 6u, s->pid);
        md_put_u64_le(out + pos + 10u, s->updated_at_unix);
        pos += 18u;

        out[pos++] = (uint8_t)sid_len;
        if (sid_len > 0u) {
            memcpy(out + pos, s->session_id, sid_len);
            pos += sid_len;
        }
        out[pos++] = (uint8_t)title_len;
        if (title_len > 0u) {
            memcpy(out + pos, s->title, title_len);
            pos += title_len;
        }
        out[pos++] = (uint8_t)detail_len;
        if (detail_len > 0u) {
            memcpy(out + pos, s->detail, detail_len);
            pos += detail_len;
        }
    }
    *out_len = pos;
    return MD_OK;
}

MdStatus md_agent_decode_agent_list(const uint8_t *in,
                                    size_t in_len,
                                    MdAgentList *list) {
    if (!in || !list) {
        return MD_ERR_INVALID_ARG;
    }
    if (in_len < 10u) {
        return MD_ERR_PROTOCOL;
    }
    memset(list, 0, sizeof(*list));
    uint16_t count = md_get_u16_le(in + 0u);
    if (count > MD_MAX_AGENTS) {
        return MD_ERR_PROTOCOL;
    }
    list->count = count;
    list->sampled_at_unix = md_get_u64_le(in + 2u);
    size_t pos = 10u;

    for (uint16_t i = 0u; i < count; ++i) {
        if (pos + 19u > in_len) {
            return MD_ERR_PROTOCOL;
        }
        MdAgentSession *s = &list->items[i];
        s->kind = in[pos + 0u];
        s->state = in[pos + 1u];
        s->window_id = md_get_u32_le(in + pos + 2u);
        s->pid = md_get_i32_le(in + pos + 6u);
        s->updated_at_unix = md_get_u64_le(in + pos + 10u);
        pos += 18u;

        uint8_t sid_len = in[pos++];
        if (sid_len >= MD_MAX_NAME_LEN || pos + (size_t)sid_len + 1u > in_len) {
            return MD_ERR_PROTOCOL;
        }
        if (sid_len > 0u) {
            memcpy(s->session_id, in + pos, sid_len);
            pos += sid_len;
        }
        s->session_id[sid_len] = '\0';

        uint8_t title_len = in[pos++];
        if (title_len >= sizeof(s->title) || pos + (size_t)title_len + 1u > in_len) {
            return MD_ERR_PROTOCOL;
        }
        if (title_len > 0u) {
            memcpy(s->title, in + pos, title_len);
            pos += title_len;
        }
        s->title[title_len] = '\0';

        uint8_t detail_len = in[pos++];
        if (detail_len >= MD_MAX_TITLE_LEN || pos + (size_t)detail_len > in_len) {
            return MD_ERR_PROTOCOL;
        }
        if (detail_len > 0u) {
            memcpy(s->detail, in + pos, detail_len);
            pos += detail_len;
        }
        s->detail[detail_len] = '\0';
    }
    if (pos != in_len) {
        return MD_ERR_PROTOCOL;
    }
    return MD_OK;
}
