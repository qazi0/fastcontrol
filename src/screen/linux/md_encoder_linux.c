/*
 * fastcontrol: VAAPI H.264 / HEVC Low-Latency Encoder
 *
 * One reference, no B frames and no periodic keyframes: every frame is decodable as soon as it
 * arrives, and an IDR is produced only when the transport asks for one.
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "md_linux_internal.h"

#include "screen/md_wire.h"

#include <drm_fourcc.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#define FIRST_RENDER_NODE 128
#define LAST_RENDER_NODE  143
#define MAX_PROFILES      64
#define MAX_ENTRYPOINTS   16

#define H264_LOG2_MAX_FRAME_NUM 8u
#define HEVC_LOG2_MAX_POC_LSB   8u
#define HEVC_NAL_TRAIL_R        1u
#define HEVC_NAL_IDR_W_RADL     19u
#define HEVC_MAX_NUM_MERGE_CAND 5u
#define COLOUR_BT709            1u
#define INITIAL_QP              26u
/* What every encoder is taken to manage when the driver does not name its largest picture. */
#define FALLBACK_MAX_DIM        4096u

#define HEADER_CAP 256u

/* =========================================================================
 * RBSP bit writer
 * ========================================================================= */

typedef struct BitWriter {
    uint8_t buf[HEADER_CAP];
    size_t bits;
} BitWriter;

static void put_bits(BitWriter *w, uint32_t value, unsigned count) {
    while (count > 0u) {
        count--;
        if (w->bits / 8u >= sizeof(w->buf)) return;
        if (((value >> count) & 1u) != 0u) {
            w->buf[w->bits / 8u] |= (uint8_t)(0x80u >> (w->bits % 8u));
        }
        w->bits++;
    }
}

static void put_ue(BitWriter *w, uint32_t value) {
    uint32_t code = value + 1u;
    unsigned len = 0u;
    while ((code >> len) > 1u) len++;
    put_bits(w, 0u, len);
    put_bits(w, code, len + 1u);
}

static void put_se(BitWriter *w, int32_t value) {
    put_ue(w, value > 0 ? (uint32_t)value * 2u - 1u : (uint32_t)(-value) * 2u);
}

static void put_trailing_bits(BitWriter *w) {
    put_bits(w, 1u, 1u);
    while (w->bits % 8u != 0u) put_bits(w, 0u, 1u);
}

/* Start code, NAL header and payload with emulation prevention bytes. Returns the new length. */
static size_t append_nal(uint8_t *out, size_t cap, size_t at,
                         const uint8_t *header, size_t header_len, const BitWriter *rbsp) {
    static const uint8_t start_code[4] = {0u, 0u, 0u, 1u};
    size_t payload = (rbsp->bits + 7u) / 8u;
    if (at + sizeof(start_code) + header_len + payload + payload / 2u > cap) return at;
    memcpy(out + at, start_code, sizeof(start_code));
    at += sizeof(start_code);
    memcpy(out + at, header, header_len);
    at += header_len;
    unsigned zeros = 0u;
    for (size_t i = 0u; i < payload; ++i) {
        uint8_t b = rbsp->buf[i];
        if (zeros >= 2u && b <= 3u) {
            out[at++] = 3u;
            zeros = 0u;
        }
        out[at++] = b;
        zeros = (b == 0u) ? zeros + 1u : 0u;
    }
    return at;
}

/* =========================================================================
 * Encoder state
 * ========================================================================= */

struct MdLinuxEncoder {
    int drm_fd;
    VADisplay dpy;
    MdVideoCodec codec;
    VAProfile profile;
    VAEntrypoint entrypoint;

    uint16_t width;
    uint16_t height;
    uint16_t coded_w; /* codec block size and hardware alignment, cropped in the SPS */
    uint16_t coded_h;
    uint32_t fps;
    uint32_t bitrate_kbps;
    bool rate_dirty;

    VAConfigID enc_cfg;
    VAContextID enc_ctx;
    VAConfigID vpp_cfg;
    VAContextID vpp_ctx;
    VASurfaceID input;
    VASurfaceID recon[2];
    unsigned recon_cur;
    VABufferID coded_buf;

    /* CPU upload path, sized to the captured image. */
    VASurfaceID upload;
    VAImage upload_img;
    uint32_t upload_fourcc;
    uint16_t upload_w;
    uint16_t upload_h;

    bool loaded;
    bool have_ref;
    uint32_t frame_idx; /* pictures since the last IDR */
    uint16_t idr_pic_id;

    uint32_t packed_headers;
    VAConfigAttribValEncHEVCFeatures hevc_features;
    VAConfigAttribValEncHEVCBlockSizes hevc_blocks;

    uint8_t *out;
    size_t out_cap;
};

static uint16_t align_up(uint32_t v, uint32_t a) {
    return (uint16_t)((v + a - 1u) / a * a);
}

/* =========================================================================
 * Device and profile selection
 * ========================================================================= */

static bool find_encode_profile(VADisplay dpy, MdVideoCodec codec,
                                VAProfile *out_profile, VAEntrypoint *out_entry) {
    static const VAProfile h264[] = {VAProfileH264High, VAProfileH264Main,
                                     VAProfileH264ConstrainedBaseline};
    static const VAProfile hevc[] = {VAProfileHEVCMain};
    const VAProfile *wanted = (codec == MD_CODEC_H264) ? h264 : hevc;
    size_t wanted_count = (codec == MD_CODEC_H264) ? sizeof(h264) / sizeof(h264[0])
                                                   : sizeof(hevc) / sizeof(hevc[0]);
    VAProfile profiles[MAX_PROFILES];
    int count = 0;
    if (vaMaxNumProfiles(dpy) > MAX_PROFILES ||
        vaQueryConfigProfiles(dpy, profiles, &count) != VA_STATUS_SUCCESS) {
        return false;
    }
    for (size_t w = 0u; w < wanted_count; ++w) {
        for (int i = 0; i < count; ++i) {
            if (profiles[i] != wanted[w]) continue;
            VAEntrypoint entries[MAX_ENTRYPOINTS];
            int entry_count = 0;
            if (vaMaxNumEntrypoints(dpy) > MAX_ENTRYPOINTS ||
                vaQueryConfigEntrypoints(dpy, wanted[w], entries, &entry_count) != VA_STATUS_SUCCESS) {
                continue;
            }
            for (int e = 0; e < entry_count; ++e) {
                if (entries[e] == VAEntrypointEncSlice || entries[e] == VAEntrypointEncSliceLP) {
                    *out_profile = wanted[w];
                    *out_entry = entries[e];
                    return true;
                }
            }
        }
    }
    return false;
}

static bool open_encode_device(MdVideoCodec codec, int *out_fd, VADisplay *out_dpy,
                               VAProfile *out_profile, VAEntrypoint *out_entry) {
    for (int node = FIRST_RENDER_NODE; node <= LAST_RENDER_NODE; ++node) {
        char path[64];
        (void)snprintf(path, sizeof(path), "/dev/dri/renderD%d", node);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        VADisplay dpy = vaGetDisplayDRM(fd);
        if (dpy != NULL) {
            (void)vaSetInfoCallback(dpy, NULL, NULL);
            (void)vaSetErrorCallback(dpy, NULL, NULL);
            int major = 0;
            int minor = 0;
            if (vaInitialize(dpy, &major, &minor) == VA_STATUS_SUCCESS &&
                find_encode_profile(dpy, codec, out_profile, out_entry)) {
                *out_fd = fd;
                *out_dpy = dpy;
                return true;
            }
            (void)vaTerminate(dpy);
        }
        close(fd);
    }
    return false;
}

static uint16_t max_dim(uint32_t attrib) {
    if (attrib == VA_ATTRIB_NOT_SUPPORTED || attrib == 0u) return FALLBACK_MAX_DIM;
    return (uint16_t)(attrib < MD_LINUX_MAX_DIM ? attrib : MD_LINUX_MAX_DIM);
}

bool md_linux_encoder_supports(MdVideoCodec codec, uint16_t *out_max_w, uint16_t *out_max_h) {
    int fd = -1;
    VADisplay dpy = NULL;
    VAProfile profile = VAProfileNone;
    VAEntrypoint entry = VAEntrypointEncSlice;
    if (!open_encode_device(codec, &fd, &dpy, &profile, &entry)) return false;
    VAConfigAttrib size[2] = {
        {.type = VAConfigAttribMaxPictureWidth, .value = VA_ATTRIB_NOT_SUPPORTED},
        {.type = VAConfigAttribMaxPictureHeight, .value = VA_ATTRIB_NOT_SUPPORTED}};
    (void)vaGetConfigAttributes(dpy, profile, entry, size, 2);
    if (out_max_w != NULL) *out_max_w = max_dim(size[0].value);
    if (out_max_h != NULL) *out_max_h = max_dim(size[1].value);
    (void)vaTerminate(dpy);
    close(fd);
    return true;
}

/* =========================================================================
 * Parameter sets
 * ========================================================================= */

typedef struct CodecLevel {
    uint8_t idc;
    uint32_t max_frame_blocks;
    uint32_t max_blocks_per_s;
} CodecLevel;

static uint8_t pick_level(const CodecLevel *levels, size_t count, uint32_t frame, uint32_t fps) {
    for (size_t i = 0u; i < count; ++i) {
        if (frame <= levels[i].max_frame_blocks &&
            (uint64_t)frame * fps <= levels[i].max_blocks_per_s) {
            return levels[i].idc;
        }
    }
    return levels[count - 1u].idc;
}

static uint8_t h264_level(const MdLinuxEncoder *enc) {
    /* Macroblocks, H.264 table A-1. */
    static const CodecLevel levels[] = {
        {31u, 3600u, 108000u}, {40u, 8192u, 245760u}, {42u, 8704u, 522240u},
        {51u, 36864u, 983040u}, {52u, 36864u, 2073600u}, {62u, 139264u, 16711680u}};
    return pick_level(levels, sizeof(levels) / sizeof(levels[0]),
                      (uint32_t)(enc->coded_w / 16u) * (enc->coded_h / 16u), enc->fps);
}

static uint8_t hevc_level(const MdLinuxEncoder *enc) {
    /* Luma samples, HEVC table A-8; the idc is 30 times the level. */
    static const CodecLevel levels[] = {
        {93u, 983040u, 33177600u}, {120u, 2228224u, 66846720u}, {123u, 2228224u, 133693440u},
        {150u, 8912896u, 267386880u}, {153u, 8912896u, 534773760u}, {156u, 8912896u, 1069547520u},
        {186u, 35651584u, 4278190080u}};
    return pick_level(levels, sizeof(levels) / sizeof(levels[0]),
                      (uint32_t)enc->coded_w * enc->coded_h, enc->fps);
}

/* video_signal_type for BT.709 limited range, identical in both codecs' VUI. */
static void put_vui_colour(BitWriter *w) {
    put_bits(w, 0u, 1u); /* aspect_ratio_info_present_flag */
    put_bits(w, 0u, 1u); /* overscan_info_present_flag */
    put_bits(w, 1u, 1u); /* video_signal_type_present_flag */
    put_bits(w, 5u, 3u); /* video_format: unspecified */
    put_bits(w, 0u, 1u); /* video_full_range_flag */
    put_bits(w, 1u, 1u); /* colour_description_present_flag */
    put_bits(w, COLOUR_BT709, 8u);
    put_bits(w, COLOUR_BT709, 8u);
    put_bits(w, COLOUR_BT709, 8u);
    put_bits(w, 0u, 1u); /* chroma_loc_info_present_flag */
}

static bool h264_high(const MdLinuxEncoder *enc) {
    return enc->profile == VAProfileH264High;
}

static bool h264_cabac(const MdLinuxEncoder *enc) {
    return enc->profile != VAProfileH264ConstrainedBaseline;
}

/* SPS and PPS. */
static size_t write_h264_sets(const MdLinuxEncoder *enc, uint8_t *out, size_t cap) {
    BitWriter w = {0};
    uint32_t profile_idc = h264_high(enc) ? 100u : (h264_cabac(enc) ? 77u : 66u);
    put_bits(&w, profile_idc, 8u);
    put_bits(&w, h264_cabac(enc) ? 0u : 0xC0u, 8u); /* constraint flags */
    put_bits(&w, h264_level(enc), 8u);
    put_ue(&w, 0u); /* seq_parameter_set_id */
    if (h264_high(enc)) {
        put_ue(&w, 1u);      /* chroma_format_idc: 4:2:0 */
        put_ue(&w, 0u);      /* bit_depth_luma_minus8 */
        put_ue(&w, 0u);      /* bit_depth_chroma_minus8 */
        put_bits(&w, 0u, 2u); /* transform bypass, scaling matrix */
    }
    put_ue(&w, H264_LOG2_MAX_FRAME_NUM - 4u);
    put_ue(&w, 2u);       /* pic_order_cnt_type 2: output order is decode order */
    put_ue(&w, 1u);       /* max_num_ref_frames */
    put_bits(&w, 0u, 1u); /* gaps_in_frame_num_value_allowed_flag */
    put_ue(&w, enc->coded_w / 16u - 1u);
    put_ue(&w, enc->coded_h / 16u - 1u);
    put_bits(&w, 1u, 1u); /* frame_mbs_only_flag */
    put_bits(&w, 1u, 1u); /* direct_8x8_inference_flag */
    bool crop = enc->coded_w != enc->width || enc->coded_h != enc->height;
    put_bits(&w, crop ? 1u : 0u, 1u);
    if (crop) {
        put_ue(&w, 0u);
        put_ue(&w, (uint32_t)(enc->coded_w - enc->width) / 2u);
        put_ue(&w, 0u);
        put_ue(&w, (uint32_t)(enc->coded_h - enc->height) / 2u);
    }
    put_bits(&w, 1u, 1u); /* vui_parameters_present_flag */
    put_vui_colour(&w);
    put_bits(&w, 0u, 1u); /* timing_info_present_flag */
    put_bits(&w, 0u, 1u); /* nal_hrd_parameters_present_flag */
    put_bits(&w, 0u, 1u); /* vcl_hrd_parameters_present_flag */
    put_bits(&w, 0u, 1u); /* pic_struct_present_flag */
    put_bits(&w, 1u, 1u); /* bitstream_restriction_flag: decoders may output at once */
    put_bits(&w, 1u, 1u); /* motion_vectors_over_pic_boundaries_flag */
    put_ue(&w, 0u);       /* max_bytes_per_pic_denom */
    put_ue(&w, 0u);       /* max_bits_per_mb_denom */
    put_ue(&w, 15u);      /* log2_max_mv_length_horizontal */
    put_ue(&w, 15u);      /* log2_max_mv_length_vertical */
    put_ue(&w, 0u);       /* max_num_reorder_frames */
    put_ue(&w, 1u);       /* max_dec_frame_buffering */
    put_trailing_bits(&w);
    static const uint8_t sps_nal[1] = {0x67u};
    size_t at = append_nal(out, cap, 0u, sps_nal, sizeof(sps_nal), &w);

    memset(&w, 0, sizeof(w));
    put_ue(&w, 0u); /* pic_parameter_set_id */
    put_ue(&w, 0u); /* seq_parameter_set_id */
    put_bits(&w, h264_cabac(enc) ? 1u : 0u, 1u);
    put_bits(&w, 0u, 1u); /* bottom_field_pic_order_in_frame_present_flag */
    put_ue(&w, 0u);       /* num_slice_groups_minus1 */
    put_ue(&w, 0u);       /* num_ref_idx_l0_default_active_minus1 */
    put_ue(&w, 0u);       /* num_ref_idx_l1_default_active_minus1 */
    put_bits(&w, 0u, 3u); /* weighted_pred_flag, weighted_bipred_idc */
    put_se(&w, 0);        /* pic_init_qp_minus26 */
    put_se(&w, 0);        /* pic_init_qs_minus26 */
    put_se(&w, 0);        /* chroma_qp_index_offset */
    put_bits(&w, 1u, 1u); /* deblocking_filter_control_present_flag */
    put_bits(&w, 0u, 2u); /* constrained_intra_pred_flag, redundant_pic_cnt_present_flag */
    if (h264_high(enc)) {
        put_bits(&w, 1u, 1u); /* transform_8x8_mode_flag */
        put_bits(&w, 0u, 1u); /* pic_scaling_matrix_present_flag */
        put_se(&w, 0);        /* second_chroma_qp_index_offset */
    }
    put_trailing_bits(&w);
    static const uint8_t pps_nal[1] = {0x68u};
    return append_nal(out, cap, at, pps_nal, sizeof(pps_nal), &w);
}

static void put_hevc_profile_tier_level(const MdLinuxEncoder *enc, BitWriter *w) {
    put_bits(w, 0u, 2u); /* general_profile_space */
    put_bits(w, 0u, 1u); /* general_tier_flag */
    put_bits(w, 1u, 5u); /* general_profile_idc: Main */
    put_bits(w, 0x60000000u, 32u); /* compatible with Main and Main 10 */
    put_bits(w, 1u, 1u); /* general_progressive_source_flag */
    put_bits(w, 0u, 1u); /* general_interlaced_source_flag */
    put_bits(w, 1u, 1u); /* general_non_packed_constraint_flag */
    put_bits(w, 1u, 1u); /* general_frame_only_constraint_flag */
    put_bits(w, 0u, 32u);
    put_bits(w, 0u, 12u);
    put_bits(w, hevc_level(enc), 8u);
}

static size_t append_hevc_nal(uint8_t *out, size_t cap, size_t at, unsigned type,
                              const BitWriter *w) {
    uint8_t nal[2] = {(uint8_t)(type << 1u), 1u};
    return append_nal(out, cap, at, nal, sizeof(nal), w);
}

/* VPS, SPS and PPS. */
static size_t write_hevc_sets(const MdLinuxEncoder *enc, uint8_t *out, size_t cap) {
    BitWriter v = {0};
    put_bits(&v, 0u, 4u);      /* vps_video_parameter_set_id */
    put_bits(&v, 3u, 2u);      /* base layer internal and available */
    put_bits(&v, 0u, 6u);      /* vps_max_layers_minus1 */
    put_bits(&v, 0u, 3u);      /* vps_max_sub_layers_minus1 */
    put_bits(&v, 1u, 1u);      /* vps_temporal_id_nesting_flag */
    put_bits(&v, 0xFFFFu, 16u);
    put_hevc_profile_tier_level(enc, &v);
    put_bits(&v, 1u, 1u);      /* vps_sub_layer_ordering_info_present_flag */
    put_ue(&v, 1u);            /* max_dec_pic_buffering_minus1 */
    put_ue(&v, 0u);            /* max_num_reorder_pics */
    put_ue(&v, 0u);            /* max_latency_increase_plus1 */
    put_bits(&v, 0u, 6u);      /* vps_max_layer_id */
    put_ue(&v, 0u);            /* vps_num_layer_sets_minus1 */
    put_bits(&v, 0u, 1u);      /* vps_timing_info_present_flag */
    put_bits(&v, 0u, 1u);      /* vps_extension_flag */
    put_trailing_bits(&v);
    size_t at = append_hevc_nal(out, cap, 0u, 32u, &v);

    BitWriter w = {0};
    put_bits(&w, 0u, 4u); /* sps_video_parameter_set_id */
    put_bits(&w, 0u, 3u); /* sps_max_sub_layers_minus1 */
    put_bits(&w, 1u, 1u); /* sps_temporal_id_nesting_flag */
    put_hevc_profile_tier_level(enc, &w);
    put_ue(&w, 0u); /* sps_seq_parameter_set_id */
    put_ue(&w, 1u); /* chroma_format_idc: 4:2:0 */
    put_ue(&w, enc->coded_w);
    put_ue(&w, enc->coded_h);
    bool crop = enc->coded_w != enc->width || enc->coded_h != enc->height;
    put_bits(&w, crop ? 1u : 0u, 1u);
    if (crop) {
        put_ue(&w, 0u);
        put_ue(&w, (uint32_t)(enc->coded_w - enc->width) / 2u);
        put_ue(&w, 0u);
        put_ue(&w, (uint32_t)(enc->coded_h - enc->height) / 2u);
    }
    put_ue(&w, 0u); /* bit_depth_luma_minus8 */
    put_ue(&w, 0u); /* bit_depth_chroma_minus8 */
    put_ue(&w, HEVC_LOG2_MAX_POC_LSB - 4u);
    put_bits(&w, 1u, 1u); /* sps_sub_layer_ordering_info_present_flag */
    put_ue(&w, 1u);       /* max_dec_pic_buffering_minus1 */
    put_ue(&w, 0u);       /* max_num_reorder_pics: decoders may output at once */
    put_ue(&w, 0u);       /* max_latency_increase_plus1 */
    const VAConfigAttribValEncHEVCBlockSizes *b = &enc->hevc_blocks;
    put_ue(&w, b->bits.log2_min_luma_coding_block_size_minus3);
    put_ue(&w, b->bits.log2_max_coding_tree_block_size_minus3 -
                   b->bits.log2_min_luma_coding_block_size_minus3);
    put_ue(&w, b->bits.log2_min_luma_transform_block_size_minus2);
    put_ue(&w, b->bits.log2_max_luma_transform_block_size_minus2 -
                   b->bits.log2_min_luma_transform_block_size_minus2);
    put_ue(&w, b->bits.max_max_transform_hierarchy_depth_inter);
    put_ue(&w, b->bits.max_max_transform_hierarchy_depth_intra);
    put_bits(&w, 0u, 1u); /* scaling_list_enabled_flag */
    put_bits(&w, enc->hevc_features.bits.amp != 0u ? 1u : 0u, 1u);
    put_bits(&w, enc->hevc_features.bits.sao != 0u ? 1u : 0u, 1u);
    put_bits(&w, 0u, 1u); /* pcm_enabled_flag */
    put_ue(&w, 1u);       /* num_short_term_ref_pic_sets: always the previous picture */
    put_ue(&w, 1u);       /* num_negative_pics */
    put_ue(&w, 0u);       /* num_positive_pics */
    put_ue(&w, 0u);       /* delta_poc_s0_minus1 */
    put_bits(&w, 1u, 1u); /* used_by_curr_pic_s0_flag */
    put_bits(&w, 0u, 1u); /* long_term_ref_pics_present_flag */
    put_bits(&w, 0u, 1u); /* sps_temporal_mvp_enabled_flag */
    put_bits(&w, enc->hevc_features.bits.strong_intra_smoothing != 0u ? 1u : 0u, 1u);
    put_bits(&w, 1u, 1u); /* vui_parameters_present_flag */
    put_vui_colour(&w);
    put_bits(&w, 0u, 3u); /* neutral chroma, field_seq, frame_field_info */
    put_bits(&w, 0u, 1u); /* default_display_window_flag */
    put_bits(&w, 0u, 1u); /* vui_timing_info_present_flag */
    put_bits(&w, 0u, 1u); /* bitstream_restriction_flag */
    put_bits(&w, 0u, 1u); /* sps_extension_present_flag */
    put_trailing_bits(&w);
    at = append_hevc_nal(out, cap, at, 33u, &w);

    bool qp_delta = enc->hevc_features.bits.cu_qp_delta != 0u;
    memset(&w, 0, sizeof(w));
    put_ue(&w, 0u);       /* pps_pic_parameter_set_id */
    put_ue(&w, 0u);       /* pps_seq_parameter_set_id */
    put_bits(&w, 0u, 1u); /* dependent_slice_segments_enabled_flag */
    put_bits(&w, 0u, 1u); /* output_flag_present_flag */
    put_bits(&w, 0u, 3u); /* num_extra_slice_header_bits */
    put_bits(&w, 0u, 1u); /* sign_data_hiding_enabled_flag */
    put_bits(&w, 0u, 1u); /* cabac_init_present_flag */
    put_ue(&w, 0u);       /* num_ref_idx_l0_default_active_minus1 */
    put_ue(&w, 0u);       /* num_ref_idx_l1_default_active_minus1 */
    put_se(&w, 0);        /* init_qp_minus26 */
    put_bits(&w, 0u, 1u); /* constrained_intra_pred_flag */
    put_bits(&w, 0u, 1u); /* transform_skip_enabled_flag */
    put_bits(&w, qp_delta ? 1u : 0u, 1u);
    if (qp_delta) put_ue(&w, 0u); /* diff_cu_qp_delta_depth */
    put_se(&w, 0);        /* pps_cb_qp_offset */
    put_se(&w, 0);        /* pps_cr_qp_offset */
    put_bits(&w, 0u, 1u); /* pps_slice_chroma_qp_offsets_present_flag */
    put_bits(&w, 0u, 2u); /* weighted_pred_flag, weighted_bipred_flag */
    put_bits(&w, 0u, 1u); /* transquant_bypass_enabled_flag */
    put_bits(&w, 0u, 2u); /* tiles_enabled_flag, entropy_coding_sync_enabled_flag */
    put_bits(&w, 1u, 1u); /* pps_loop_filter_across_slices_enabled_flag */
    put_bits(&w, 0u, 1u); /* deblocking_filter_control_present_flag */
    put_bits(&w, 0u, 1u); /* pps_scaling_list_data_present_flag */
    put_bits(&w, 0u, 1u); /* lists_modification_present_flag */
    put_ue(&w, 0u);       /* log2_parallel_merge_level_minus2 */
    put_bits(&w, 0u, 1u); /* slice_segment_header_extension_present_flag */
    put_bits(&w, 0u, 1u); /* pps_extension_present_flag */
    put_trailing_bits(&w);
    return append_hevc_nal(out, cap, at, 34u, &w);
}

/* The driver replaces slice_qp_delta with its rate control's choice, so slice headers end on
 * an exact bit count instead of trailing bits. Returns that count. */
static size_t write_slice_header(const MdLinuxEncoder *enc, bool idr, uint8_t *out, size_t cap) {
    BitWriter w = {0};
    uint8_t nal[2];
    size_t nal_len;
    if (enc->codec == MD_CODEC_H264) {
        nal[0] = idr ? 0x65u : 0x41u;
        nal_len = 1u;
        put_ue(&w, 0u);            /* first_mb_in_slice */
        put_ue(&w, idr ? 7u : 5u); /* slice_type */
        put_ue(&w, 0u);            /* pic_parameter_set_id */
        put_bits(&w, enc->frame_idx & ((1u << H264_LOG2_MAX_FRAME_NUM) - 1u), H264_LOG2_MAX_FRAME_NUM);
        if (idr) {
            put_ue(&w, enc->idr_pic_id);
            put_bits(&w, 0u, 2u); /* no_output_of_prior_pics_flag, long_term_reference_flag */
        } else {
            put_bits(&w, 0u, 1u); /* num_ref_idx_active_override_flag */
            put_bits(&w, 0u, 1u); /* ref_pic_list_modification_flag_l0 */
            put_bits(&w, 0u, 1u); /* adaptive_ref_pic_marking_mode_flag */
            if (h264_cabac(enc)) put_ue(&w, 0u); /* cabac_init_idc */
        }
        put_se(&w, 0); /* slice_qp_delta */
        put_ue(&w, 0u); /* disable_deblocking_filter_idc */
        put_se(&w, 0); /* slice_alpha_c0_offset_div2 */
        put_se(&w, 0); /* slice_beta_offset_div2 */
    } else {
        nal[0] = (uint8_t)((idr ? HEVC_NAL_IDR_W_RADL : HEVC_NAL_TRAIL_R) << 1u);
        nal[1] = 1u;
        nal_len = 2u;
        put_bits(&w, 1u, 1u);           /* first_slice_segment_in_pic_flag */
        if (idr) put_bits(&w, 0u, 1u);  /* no_output_of_prior_pics_flag */
        put_ue(&w, 0u);                 /* slice_pic_parameter_set_id */
        put_ue(&w, idr ? 2u : 1u);      /* slice_type */
        if (!idr) {
            put_bits(&w, enc->frame_idx & ((1u << HEVC_LOG2_MAX_POC_LSB) - 1u), HEVC_LOG2_MAX_POC_LSB);
            put_bits(&w, 1u, 1u); /* short_term_ref_pic_set_sps_flag */
        }
        if (enc->hevc_features.bits.sao != 0u) put_bits(&w, 3u, 2u); /* luma and chroma SAO */
        if (!idr) {
            put_bits(&w, 0u, 1u); /* num_ref_idx_active_override_flag */
            put_ue(&w, 5u - HEVC_MAX_NUM_MERGE_CAND);
        }
        put_se(&w, 0);        /* slice_qp_delta */
        put_bits(&w, 1u, 1u); /* slice_loop_filter_across_slices_enabled_flag */
    }
    size_t len = append_nal(out, cap, 0u, nal, nal_len, &w);
    return len * 8u - (8u - w.bits % 8u) % 8u;
}

/* =========================================================================
 * Creation
 * ========================================================================= */

static bool create_vpp(MdLinuxEncoder *enc) {
    if (vaCreateConfig(enc->dpy, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &enc->vpp_cfg) !=
        VA_STATUS_SUCCESS) {
        return false;
    }
    return vaCreateContext(enc->dpy, enc->vpp_cfg, enc->coded_w, enc->coded_h, VA_PROGRESSIVE,
                           &enc->input, 1, &enc->vpp_ctx) == VA_STATUS_SUCCESS;
}

static uint32_t config_attrib(const MdLinuxEncoder *enc, VAConfigAttribType type) {
    VAConfigAttrib attr = {.type = type, .value = 0u};
    if (vaGetConfigAttributes(enc->dpy, enc->profile, enc->entrypoint, &attr, 1) !=
        VA_STATUS_SUCCESS) {
        return VA_ATTRIB_NOT_SUPPORTED;
    }
    return attr.value;
}

static void query_hevc_tools(MdLinuxEncoder *enc) {
    enc->hevc_features.value = config_attrib(enc, VAConfigAttribEncHEVCFeatures);
    enc->hevc_blocks.value = config_attrib(enc, VAConfigAttribEncHEVCBlockSizes);
    if (enc->hevc_features.value == VA_ATTRIB_NOT_SUPPORTED) {
        enc->hevc_features.value = 0u;
        enc->hevc_features.bits.cu_qp_delta = 1u;
    }
    if (enc->hevc_blocks.value == VA_ATTRIB_NOT_SUPPORTED) {
        /* 32x32 tree blocks, 8x8 minimum coding block, 4x4 to 32x32 transforms. */
        enc->hevc_blocks.value = 0u;
        enc->hevc_blocks.bits.log2_max_coding_tree_block_size_minus3 = 2u;
        enc->hevc_blocks.bits.log2_max_luma_transform_block_size_minus2 = 3u;
        enc->hevc_blocks.bits.max_max_transform_hierarchy_depth_inter = 2u;
        enc->hevc_blocks.bits.max_max_transform_hierarchy_depth_intra = 2u;
    }
}

/* Some hardware needs larger alignment than the codec's own block size. */
static void choose_coded_size(MdLinuxEncoder *enc) {
    uint32_t align_w = 16u;
    uint32_t align_h = 16u;
    if (enc->codec == MD_CODEC_HEVC) {
        align_w = align_h = 8u << enc->hevc_blocks.bits.log2_min_luma_coding_block_size_minus3;
    }
    VASurfaceAttrib attrs[64];
    unsigned int count = sizeof(attrs) / sizeof(attrs[0]);
    if (vaQuerySurfaceAttributes(enc->dpy, enc->enc_cfg, attrs, &count) == VA_STATUS_SUCCESS) {
        for (unsigned int i = 0u; i < count; ++i) {
            if (attrs[i].type != VASurfaceAttribAlignmentSize) continue;
            uint32_t hw_w = 1u << ((uint32_t)attrs[i].value.value.i & 0xFu);
            uint32_t hw_h = 1u << (((uint32_t)attrs[i].value.value.i >> 4u) & 0xFu);
            if (hw_w > align_w) align_w = hw_w;
            if (hw_h > align_h) align_h = hw_h;
        }
    }
    enc->coded_w = align_up(enc->width, align_w);
    enc->coded_h = align_up(enc->height, align_h);
}

static bool create_encode_context(MdLinuxEncoder *enc) {
    uint32_t rc = config_attrib(enc, VAConfigAttribRateControl);
    enc->packed_headers = config_attrib(enc, VAConfigAttribEncPackedHeaders);
    if (enc->packed_headers == VA_ATTRIB_NOT_SUPPORTED) enc->packed_headers = 0u;
    enc->packed_headers &= VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE;

    if ((rc & VA_RC_CBR) == 0u) return false;
    VAConfigAttrib attrs[3] = {
        {.type = VAConfigAttribRTFormat, .value = VA_RT_FORMAT_YUV420},
        {.type = VAConfigAttribRateControl, .value = VA_RC_CBR},
        {.type = VAConfigAttribEncPackedHeaders, .value = enc->packed_headers}};
    int attr_count = enc->packed_headers != 0u ? 3 : 2;
    if (vaCreateConfig(enc->dpy, enc->profile, enc->entrypoint, attrs, attr_count, &enc->enc_cfg) !=
        VA_STATUS_SUCCESS) {
        return false;
    }
    if (enc->codec == MD_CODEC_HEVC) query_hevc_tools(enc);
    choose_coded_size(enc);

    VASurfaceAttrib nv12 = {.type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE};
    nv12.value.type = VAGenericValueTypeInteger;
    nv12.value.value.i = VA_FOURCC_NV12;
    if (vaCreateSurfaces(enc->dpy, VA_RT_FORMAT_YUV420, enc->coded_w, enc->coded_h, &enc->input, 1,
                         &nv12, 1) != VA_STATUS_SUCCESS) {
        enc->input = VA_INVALID_SURFACE;
        return false;
    }
    if (vaCreateSurfaces(enc->dpy, VA_RT_FORMAT_YUV420, enc->coded_w, enc->coded_h, enc->recon, 2,
                         &nv12, 1) != VA_STATUS_SUCCESS) {
        enc->recon[0] = enc->recon[1] = VA_INVALID_SURFACE;
        return false;
    }
    if (vaCreateContext(enc->dpy, enc->enc_cfg, enc->coded_w, enc->coded_h, VA_PROGRESSIVE,
                        enc->recon, 2, &enc->enc_ctx) != VA_STATUS_SUCCESS) {
        return false;
    }
    enc->out_cap = (size_t)enc->coded_w * enc->coded_h * 3u / 2u + 4096u;
    if (vaCreateBuffer(enc->dpy, enc->enc_ctx, VAEncCodedBufferType, (unsigned int)enc->out_cap, 1,
                       NULL, &enc->coded_buf) != VA_STATUS_SUCCESS) {
        enc->coded_buf = VA_INVALID_ID;
        return false;
    }
    enc->out = (uint8_t *)malloc(enc->out_cap);
    return enc->out != NULL;
}

MdStatus md_linux_encoder_create(MdVideoCodec codec, uint16_t width, uint16_t height, uint16_t fps,
                                 uint32_t bitrate_kbps, MdLinuxEncoder **out_enc) {
    if (out_enc == NULL || width < 16u || height < 16u || (width & 1u) != 0u || (height & 1u) != 0u) {
        return MD_ERR_INVALID_ARG;
    }
    *out_enc = NULL;
    MdLinuxEncoder *enc = (MdLinuxEncoder *)calloc(1u, sizeof(*enc));
    if (enc == NULL) return MD_ERR_NOMEM;
    enc->drm_fd = -1;
    enc->width = width;
    enc->height = height;
    enc->enc_cfg = enc->vpp_cfg = VA_INVALID_ID;
    enc->enc_ctx = enc->vpp_ctx = VA_INVALID_ID;
    enc->input = enc->upload = VA_INVALID_SURFACE;
    enc->recon[0] = enc->recon[1] = VA_INVALID_SURFACE;
    enc->coded_buf = VA_INVALID_ID;
    enc->upload_img.image_id = VA_INVALID_ID;
    md_linux_encoder_set_rate(enc, bitrate_kbps, fps);

    MdVideoCodec other = (codec == MD_CODEC_H264) ? MD_CODEC_HEVC : MD_CODEC_H264;
    enc->codec = codec;
    if (!open_encode_device(codec, &enc->drm_fd, &enc->dpy, &enc->profile, &enc->entrypoint)) {
        enc->codec = other;
        if (!open_encode_device(other, &enc->drm_fd, &enc->dpy, &enc->profile, &enc->entrypoint)) {
            free(enc);
            return MD_ERR_UNSUPPORTED;
        }
    }
    if (!create_encode_context(enc) || !create_vpp(enc)) {
        md_linux_encoder_destroy(enc);
        return MD_ERR_IO;
    }
    *out_enc = enc;
    return MD_OK;
}

MdVideoCodec md_linux_encoder_codec(const MdLinuxEncoder *enc) {
    return enc != NULL ? enc->codec : MD_CODEC_H264;
}

void md_linux_encoder_set_rate(MdLinuxEncoder *enc, uint32_t bitrate_kbps, uint32_t fps) {
    if (enc == NULL) return;
    if (bitrate_kbps > 0u) enc->bitrate_kbps = bitrate_kbps;
    if (fps > 0u) enc->fps = fps;
    if (enc->bitrate_kbps < 500u) enc->bitrate_kbps = 500u;
    if (enc->fps == 0u) enc->fps = 60u;
    enc->rate_dirty = true;
}

static void release_upload(MdLinuxEncoder *enc) {
    if (enc->upload_img.image_id != VA_INVALID_ID) {
        (void)vaDestroyImage(enc->dpy, enc->upload_img.image_id);
        enc->upload_img.image_id = VA_INVALID_ID;
    }
    if (enc->upload != VA_INVALID_SURFACE) {
        (void)vaDestroySurfaces(enc->dpy, &enc->upload, 1);
        enc->upload = VA_INVALID_SURFACE;
    }
}

void md_linux_encoder_destroy(MdLinuxEncoder *enc) {
    if (enc == NULL) return;
    if (enc->dpy != NULL) {
        release_upload(enc);
        if (enc->coded_buf != VA_INVALID_ID) (void)vaDestroyBuffer(enc->dpy, enc->coded_buf);
        if (enc->vpp_ctx != VA_INVALID_ID) (void)vaDestroyContext(enc->dpy, enc->vpp_ctx);
        if (enc->enc_ctx != VA_INVALID_ID) (void)vaDestroyContext(enc->dpy, enc->enc_ctx);
        if (enc->input != VA_INVALID_SURFACE) (void)vaDestroySurfaces(enc->dpy, &enc->input, 1);
        if (enc->recon[0] != VA_INVALID_SURFACE) (void)vaDestroySurfaces(enc->dpy, enc->recon, 2);
        if (enc->vpp_cfg != VA_INVALID_ID) (void)vaDestroyConfig(enc->dpy, enc->vpp_cfg);
        if (enc->enc_cfg != VA_INVALID_ID) (void)vaDestroyConfig(enc->dpy, enc->enc_cfg);
        (void)vaTerminate(enc->dpy);
    }
    if (enc->drm_fd >= 0) close(enc->drm_fd);
    free(enc->out);
    free(enc);
}

/* =========================================================================
 * Image input: scale and convert to NV12 on the GPU
 * ========================================================================= */

static uint32_t va_fourcc_from_drm(uint32_t drm_format) {
    switch (drm_format) {
        case DRM_FORMAT_XRGB8888: return VA_FOURCC_BGRX;
        case DRM_FORMAT_ARGB8888: return VA_FOURCC_BGRA;
        case DRM_FORMAT_XBGR8888: return VA_FOURCC_RGBX;
        case DRM_FORMAT_ABGR8888: return VA_FOURCC_RGBA;
        default:                  return 0u;
    }
}

static MdStatus import_dmabuf(MdLinuxEncoder *enc, const MdLinuxImage *img, uint32_t fourcc,
                              VASurfaceID *out) {
    VADRMPRIMESurfaceDescriptor desc;
    memset(&desc, 0, sizeof(desc));
    desc.fourcc = fourcc;
    desc.width = img->width;
    desc.height = img->height;
    desc.num_objects = 1u;
    desc.objects[0].fd = img->dmabuf_fd;
    desc.objects[0].size = img->offset + img->stride * img->height;
    desc.objects[0].drm_format_modifier = img->modifier;
    desc.num_layers = 1u;
    desc.layers[0].drm_format = img->drm_format;
    desc.layers[0].num_planes = 1u;
    desc.layers[0].offset[0] = img->offset;
    desc.layers[0].pitch[0] = img->stride;

    VASurfaceAttrib attrs[3];
    memset(attrs, 0, sizeof(attrs));
    attrs[0].type = VASurfaceAttribPixelFormat;
    attrs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[0].value.type = VAGenericValueTypeInteger;
    attrs[0].value.value.i = (int)fourcc;
    attrs[1].type = VASurfaceAttribMemoryType;
    attrs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[1].value.type = VAGenericValueTypeInteger;
    attrs[1].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    attrs[2].type = VASurfaceAttribExternalBufferDescriptor;
    attrs[2].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[2].value.type = VAGenericValueTypePointer;
    attrs[2].value.value.p = &desc;
    return vaCreateSurfaces(enc->dpy, VA_RT_FORMAT_RGB32, img->width, img->height, out, 1, attrs, 3) ==
                   VA_STATUS_SUCCESS
               ? MD_OK
               : MD_ERR_UNSUPPORTED;
}

static bool ensure_upload(MdLinuxEncoder *enc, const MdLinuxImage *img, uint32_t fourcc) {
    if (enc->upload != VA_INVALID_SURFACE && enc->upload_fourcc == fourcc &&
        enc->upload_w == img->width && enc->upload_h == img->height) {
        return true;
    }
    release_upload(enc);
    VASurfaceAttrib attr = {.type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE};
    attr.value.type = VAGenericValueTypeInteger;
    attr.value.value.i = (int)fourcc;
    if (vaCreateSurfaces(enc->dpy, VA_RT_FORMAT_RGB32, img->width, img->height, &enc->upload, 1, &attr,
                         1) != VA_STATUS_SUCCESS) {
        enc->upload = VA_INVALID_SURFACE;
        return false;
    }
    VAImageFormat fmt = {.fourcc = fourcc, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 32u};
    if (vaCreateImage(enc->dpy, &fmt, img->width, img->height, &enc->upload_img) != VA_STATUS_SUCCESS) {
        enc->upload_img.image_id = VA_INVALID_ID;
        release_upload(enc);
        return false;
    }
    enc->upload_fourcc = fourcc;
    enc->upload_w = img->width;
    enc->upload_h = img->height;
    return true;
}

static MdStatus upload_pixels(MdLinuxEncoder *enc, const MdLinuxImage *img, uint32_t fourcc) {
    if (!ensure_upload(enc, img, fourcc)) return MD_ERR_IO;
    uint8_t *dst = NULL;
    if (vaMapBuffer(enc->dpy, enc->upload_img.buf, (void **)&dst) != VA_STATUS_SUCCESS) return MD_ERR_IO;
    size_t row = (size_t)img->width * 4u;
    for (uint32_t y = 0u; y < img->height; ++y) {
        memcpy(dst + enc->upload_img.offsets[0] + (size_t)y * enc->upload_img.pitches[0],
               img->data + img->offset + (size_t)y * img->stride, row);
    }
    (void)vaUnmapBuffer(enc->dpy, enc->upload_img.buf);
    return vaPutImage(enc->dpy, enc->upload, enc->upload_img.image_id, 0, 0, img->width, img->height, 0,
                      0, img->width, img->height) == VA_STATUS_SUCCESS
               ? MD_OK
               : MD_ERR_IO;
}

MdStatus md_linux_encoder_load(MdLinuxEncoder *enc, const MdLinuxImage *img) {
    if (enc == NULL || img == NULL || img->width == 0u || img->height == 0u ||
        img->stride < (uint32_t)img->width * 4u) {
        return MD_ERR_INVALID_ARG;
    }
    uint32_t fourcc = va_fourcc_from_drm(img->drm_format);
    if (fourcc == 0u) return MD_ERR_UNSUPPORTED;

    VASurfaceID src = VA_INVALID_SURFACE;
    bool imported = img->dmabuf_fd >= 0;
    MdStatus st = imported ? import_dmabuf(enc, img, fourcc, &src) : upload_pixels(enc, img, fourcc);
    if (st != MD_OK) return st;
    if (!imported) src = enc->upload;

    VARectangle src_rect = {0, 0, img->width, img->height};
    VARectangle dst_rect = {0, 0, enc->width, enc->height};
    VAProcPipelineParameterBuffer pipe;
    memset(&pipe, 0, sizeof(pipe));
    pipe.surface = src;
    pipe.surface_region = &src_rect;
    pipe.surface_color_standard = VAProcColorStandardSRGB;
    pipe.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
    pipe.output_region = &dst_rect;
    pipe.output_background_color = 0xFF000000u;
    pipe.output_color_standard = VAProcColorStandardBT709;
    pipe.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
    pipe.filter_flags = VA_FILTER_SCALING_HQ;

    VABufferID buf = VA_INVALID_ID;
    st = MD_ERR_IO;
    if (vaCreateBuffer(enc->dpy, enc->vpp_ctx, VAProcPipelineParameterBufferType, sizeof(pipe), 1, &pipe,
                       &buf) == VA_STATUS_SUCCESS) {
        if (vaBeginPicture(enc->dpy, enc->vpp_ctx, enc->input) == VA_STATUS_SUCCESS) {
            VAStatus render = vaRenderPicture(enc->dpy, enc->vpp_ctx, &buf, 1);
            VAStatus end = vaEndPicture(enc->dpy, enc->vpp_ctx);
            /* The caller hands the source buffer back to the compositor right after this. */
            if (render == VA_STATUS_SUCCESS && end == VA_STATUS_SUCCESS &&
                vaSyncSurface(enc->dpy, enc->input) == VA_STATUS_SUCCESS) {
                st = MD_OK;
            }
        }
        (void)vaDestroyBuffer(enc->dpy, buf);
    }
    if (imported) (void)vaDestroySurfaces(enc->dpy, &src, 1);
    if (st == MD_OK) enc->loaded = true;
    return st;
}

/* =========================================================================
 * Encoding
 * ========================================================================= */

#define MAX_PICTURE_BUFFERS 12u

typedef struct PictureBuffers {
    VABufferID ids[MAX_PICTURE_BUFFERS];
    int count;
    bool ok;
} PictureBuffers;

static void add_buffer(MdLinuxEncoder *enc, PictureBuffers *pb, VABufferType type, const void *data,
                       size_t size) {
    if (!pb->ok || pb->count >= (int)MAX_PICTURE_BUFFERS ||
        vaCreateBuffer(enc->dpy, enc->enc_ctx, type, (unsigned int)size, 1, (void *)(uintptr_t)data,
                       &pb->ids[pb->count]) != VA_STATUS_SUCCESS) {
        pb->ok = false;
        return;
    }
    pb->count++;
}

static void add_misc(MdLinuxEncoder *enc, PictureBuffers *pb, VAEncMiscParameterType type,
                     const void *data, size_t size) {
    uint8_t raw[sizeof(VAEncMiscParameterBuffer) + 128u];
    VAEncMiscParameterBuffer head;
    if (size > 128u) return;
    memset(raw, 0, sizeof(raw));
    memset(&head, 0, sizeof(head));
    head.type = type;
    memcpy(raw, &head, sizeof(head));
    memcpy(raw + sizeof(head), data, size);
    add_buffer(enc, pb, VAEncMiscParameterBufferType, raw, sizeof(head) + size);
}

static void add_packed(MdLinuxEncoder *enc, PictureBuffers *pb, uint32_t type, const uint8_t *data,
                       size_t bits) {
    VAEncPackedHeaderParameterBuffer param;
    memset(&param, 0, sizeof(param));
    param.type = type;
    param.bit_length = (uint32_t)bits;
    param.has_emulation_bytes = 1u;
    add_buffer(enc, pb, VAEncPackedHeaderParameterBufferType, &param, sizeof(param));
    add_buffer(enc, pb, VAEncPackedHeaderDataBufferType, data, (bits + 7u) / 8u);
}

/* On a keyframe this has to follow the sequence parameters: Mesa resets the frame rate to 30 when it
 * reads those, and would then spend twice the bitrate at 60 fps. */
static void add_rate_control(MdLinuxEncoder *enc, PictureBuffers *pb) {
    uint32_t bps = enc->bitrate_kbps * 1000u;
    VAEncMiscParameterRateControl rc;
    memset(&rc, 0, sizeof(rc));
    rc.bits_per_second = bps;
    rc.target_percentage = 100u;
    rc.window_size = 500u;
    rc.initial_qp = INITIAL_QP;
    rc.rc_flags.bits.disable_bit_stuffing = 1u;
    rc.rc_flags.bits.disable_frame_skip = 1u;
    add_misc(enc, pb, VAEncMiscParameterTypeRateControl, &rc, sizeof(rc));
    VAEncMiscParameterFrameRate fr;
    memset(&fr, 0, sizeof(fr));
    fr.framerate = enc->fps;
    add_misc(enc, pb, VAEncMiscParameterTypeFrameRate, &fr, sizeof(fr));
    VAEncMiscParameterHRD hrd;
    memset(&hrd, 0, sizeof(hrd));
    hrd.buffer_size = bps / 2u;
    hrd.initial_buffer_fullness = bps / 2u / 4u * 3u;
    add_misc(enc, pb, VAEncMiscParameterTypeHRD, &hrd, sizeof(hrd));
}

static void add_slice_header(MdLinuxEncoder *enc, PictureBuffers *pb, bool idr) {
    if ((enc->packed_headers & VA_ENC_PACKED_HEADER_SLICE) == 0u) return;
    uint8_t header[64];
    size_t bits = write_slice_header(enc, idr, header, sizeof(header));
    add_packed(enc, pb, VAEncPackedHeaderSlice, header, bits);
}

static void add_h264_picture(MdLinuxEncoder *enc, PictureBuffers *pb, bool idr) {
    uint16_t frame_num = (uint16_t)(enc->frame_idx & ((1u << H264_LOG2_MAX_FRAME_NUM) - 1u));
    if (idr) {
        VAEncSequenceParameterBufferH264 seq;
        memset(&seq, 0, sizeof(seq));
        seq.level_idc = h264_level(enc);
        seq.intra_period = 0u;
        seq.intra_idr_period = 0u;
        seq.ip_period = 1u;
        seq.bits_per_second = enc->bitrate_kbps * 1000u;
        seq.max_num_ref_frames = 1u;
        seq.picture_width_in_mbs = enc->coded_w / 16u;
        seq.picture_height_in_mbs = enc->coded_h / 16u;
        seq.seq_fields.bits.chroma_format_idc = 1u;
        seq.seq_fields.bits.frame_mbs_only_flag = 1u;
        seq.seq_fields.bits.direct_8x8_inference_flag = 1u;
        seq.seq_fields.bits.log2_max_frame_num_minus4 = H264_LOG2_MAX_FRAME_NUM - 4u;
        seq.seq_fields.bits.pic_order_cnt_type = 2u;
        if (enc->coded_w != enc->width || enc->coded_h != enc->height) {
            seq.frame_cropping_flag = 1u;
            seq.frame_crop_right_offset = (uint32_t)(enc->coded_w - enc->width) / 2u;
            seq.frame_crop_bottom_offset = (uint32_t)(enc->coded_h - enc->height) / 2u;
        }
        add_buffer(enc, pb, VAEncSequenceParameterBufferType, &seq, sizeof(seq));
    }
    if (idr || enc->rate_dirty) add_rate_control(enc, pb);

    VAEncPictureParameterBufferH264 pic;
    memset(&pic, 0, sizeof(pic));
    for (size_t i = 0u; i < 16u; ++i) {
        pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
        pic.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    pic.CurrPic.picture_id = enc->recon[enc->recon_cur];
    pic.CurrPic.frame_idx = frame_num;
    pic.CurrPic.TopFieldOrderCnt = pic.CurrPic.BottomFieldOrderCnt = (int32_t)(enc->frame_idx * 2u);
    VAPictureH264 ref;
    memset(&ref, 0, sizeof(ref));
    ref.picture_id = enc->recon[enc->recon_cur ^ 1u];
    ref.frame_idx = (enc->frame_idx - 1u) & ((1u << H264_LOG2_MAX_FRAME_NUM) - 1u);
    ref.flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    ref.TopFieldOrderCnt = ref.BottomFieldOrderCnt = (int32_t)(enc->frame_idx * 2u) - 2;
    if (!idr) pic.ReferenceFrames[0] = ref;
    pic.coded_buf = enc->coded_buf;
    pic.frame_num = frame_num;
    pic.pic_init_qp = INITIAL_QP;
    pic.pic_fields.bits.idr_pic_flag = idr ? 1u : 0u;
    pic.pic_fields.bits.reference_pic_flag = 1u;
    pic.pic_fields.bits.entropy_coding_mode_flag = h264_cabac(enc) ? 1u : 0u;
    pic.pic_fields.bits.transform_8x8_mode_flag = h264_high(enc) ? 1u : 0u;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = 1u;
    add_buffer(enc, pb, VAEncPictureParameterBufferType, &pic, sizeof(pic));

    VAEncSliceParameterBufferH264 slice;
    memset(&slice, 0, sizeof(slice));
    slice.num_macroblocks = (uint32_t)(enc->coded_w / 16u) * (enc->coded_h / 16u);
    slice.macroblock_info = VA_INVALID_ID;
    slice.slice_type = idr ? 2u : 0u;
    slice.idr_pic_id = enc->idr_pic_id;
    slice.direct_spatial_mv_pred_flag = 1u;
    for (size_t i = 0u; i < 32u; ++i) {
        slice.RefPicList0[i].picture_id = slice.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
        slice.RefPicList0[i].flags = slice.RefPicList1[i].flags = VA_PICTURE_H264_INVALID;
    }
    if (!idr) slice.RefPicList0[0] = ref;
    add_slice_header(enc, pb, idr);
    add_buffer(enc, pb, VAEncSliceParameterBufferType, &slice, sizeof(slice));
}

static void add_hevc_picture(MdLinuxEncoder *enc, PictureBuffers *pb, bool idr) {
    const VAConfigAttribValEncHEVCBlockSizes *b = &enc->hevc_blocks;
    bool sao = enc->hevc_features.bits.sao != 0u;
    if (idr) {
        VAEncSequenceParameterBufferHEVC seq;
        memset(&seq, 0, sizeof(seq));
        seq.general_profile_idc = 1u;
        seq.general_level_idc = hevc_level(enc);
        seq.ip_period = 1u;
        seq.bits_per_second = enc->bitrate_kbps * 1000u;
        seq.pic_width_in_luma_samples = enc->coded_w;
        seq.pic_height_in_luma_samples = enc->coded_h;
        seq.seq_fields.bits.chroma_format_idc = 1u;
        seq.seq_fields.bits.strong_intra_smoothing_enabled_flag =
            enc->hevc_features.bits.strong_intra_smoothing != 0u ? 1u : 0u;
        seq.seq_fields.bits.amp_enabled_flag = enc->hevc_features.bits.amp != 0u ? 1u : 0u;
        seq.seq_fields.bits.sample_adaptive_offset_enabled_flag = sao ? 1u : 0u;
        seq.seq_fields.bits.low_delay_seq = 1u;
        seq.log2_min_luma_coding_block_size_minus3 =
            (uint8_t)b->bits.log2_min_luma_coding_block_size_minus3;
        seq.log2_diff_max_min_luma_coding_block_size =
            (uint8_t)(b->bits.log2_max_coding_tree_block_size_minus3 -
                      b->bits.log2_min_luma_coding_block_size_minus3);
        seq.log2_min_transform_block_size_minus2 =
            (uint8_t)b->bits.log2_min_luma_transform_block_size_minus2;
        seq.log2_diff_max_min_transform_block_size =
            (uint8_t)(b->bits.log2_max_luma_transform_block_size_minus2 -
                      b->bits.log2_min_luma_transform_block_size_minus2);
        seq.max_transform_hierarchy_depth_inter =
            (uint8_t)b->bits.max_max_transform_hierarchy_depth_inter;
        seq.max_transform_hierarchy_depth_intra =
            (uint8_t)b->bits.max_max_transform_hierarchy_depth_intra;
        add_buffer(enc, pb, VAEncSequenceParameterBufferType, &seq, sizeof(seq));
    }
    if (idr || enc->rate_dirty) add_rate_control(enc, pb);

    VAEncPictureParameterBufferHEVC pic;
    memset(&pic, 0, sizeof(pic));
    pic.decoded_curr_pic.picture_id = enc->recon[enc->recon_cur];
    pic.decoded_curr_pic.pic_order_cnt = (int32_t)enc->frame_idx;
    for (size_t i = 0u; i < 15u; ++i) {
        pic.reference_frames[i].picture_id = VA_INVALID_SURFACE;
        pic.reference_frames[i].flags = VA_PICTURE_HEVC_INVALID;
    }
    VAPictureHEVC ref;
    memset(&ref, 0, sizeof(ref));
    ref.picture_id = enc->recon[enc->recon_cur ^ 1u];
    ref.pic_order_cnt = (int32_t)enc->frame_idx - 1;
    ref.flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
    if (!idr) pic.reference_frames[0] = ref;
    pic.coded_buf = enc->coded_buf;
    pic.collocated_ref_pic_index = 0xFFu;
    pic.pic_init_qp = INITIAL_QP;
    pic.nal_unit_type = idr ? HEVC_NAL_IDR_W_RADL : HEVC_NAL_TRAIL_R;
    pic.pic_fields.bits.idr_pic_flag = idr ? 1u : 0u;
    pic.pic_fields.bits.coding_type = idr ? 1u : 2u;
    pic.pic_fields.bits.reference_pic_flag = 1u;
    pic.pic_fields.bits.cu_qp_delta_enabled_flag = enc->hevc_features.bits.cu_qp_delta != 0u ? 1u : 0u;
    pic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1u;
    add_buffer(enc, pb, VAEncPictureParameterBufferType, &pic, sizeof(pic));

    uint32_t ctb = 8u << b->bits.log2_max_coding_tree_block_size_minus3;
    VAEncSliceParameterBufferHEVC slice;
    memset(&slice, 0, sizeof(slice));
    slice.num_ctu_in_slice =
        ((enc->coded_w + ctb - 1u) / ctb) * ((enc->coded_h + ctb - 1u) / ctb);
    slice.slice_type = idr ? 2u : 1u;
    for (size_t i = 0u; i < 15u; ++i) {
        slice.ref_pic_list0[i].picture_id = slice.ref_pic_list1[i].picture_id = VA_INVALID_SURFACE;
        slice.ref_pic_list0[i].flags = slice.ref_pic_list1[i].flags = VA_PICTURE_HEVC_INVALID;
    }
    if (!idr) slice.ref_pic_list0[0] = ref;
    slice.max_num_merge_cand = HEVC_MAX_NUM_MERGE_CAND;
    slice.slice_fields.bits.last_slice_of_pic_flag = 1u;
    slice.slice_fields.bits.slice_sao_luma_flag = sao ? 1u : 0u;
    slice.slice_fields.bits.slice_sao_chroma_flag = sao ? 1u : 0u;
    slice.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag = 1u;
    slice.slice_fields.bits.collocated_from_l0_flag = 1u;
    add_slice_header(enc, pb, idr);
    add_buffer(enc, pb, VAEncSliceParameterBufferType, &slice, sizeof(slice));
}

static MdStatus read_coded(MdLinuxEncoder *enc, size_t *io_len) {
    VACodedBufferSegment *seg = NULL;
    if (vaMapBuffer(enc->dpy, enc->coded_buf, (void **)&seg) != VA_STATUS_SUCCESS) return MD_ERR_IO;
    MdStatus st = MD_OK;
    size_t len = *io_len;
    for (; seg != NULL; seg = (VACodedBufferSegment *)seg->next) {
        if ((seg->status & VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK) != 0u ||
            seg->size > enc->out_cap - len) {
            st = MD_ERR_BUFFER_TOO_SMALL;
            break;
        }
        memcpy(enc->out + len, seg->buf, seg->size);
        len += seg->size;
    }
    (void)vaUnmapBuffer(enc->dpy, enc->coded_buf);
    if (st == MD_OK && (len == *io_len || len > MD_MAX_VIDEO_FRAME_LEN)) st = MD_ERR_IO;
    *io_len = len;
    return st;
}

MdStatus md_linux_encoder_encode(MdLinuxEncoder *enc, bool force_keyframe, const uint8_t **out_data,
                                 size_t *out_len, bool *out_keyframe) {
    if (enc == NULL || out_data == NULL || out_len == NULL || out_keyframe == NULL || !enc->loaded) {
        return MD_ERR_INVALID_ARG;
    }
    bool idr = force_keyframe || !enc->have_ref;
    if (idr) {
        enc->frame_idx = 0u;
        enc->idr_pic_id ^= 1u;
    }

    size_t len = 0u;
    PictureBuffers pb = {.count = 0, .ok = true};
    if (idr) {
        uint8_t sets[HEADER_CAP * 3u];
        size_t sets_len = enc->codec == MD_CODEC_H264 ? write_h264_sets(enc, sets, sizeof(sets))
                                                      : write_hevc_sets(enc, sets, sizeof(sets));
        if ((enc->packed_headers & VA_ENC_PACKED_HEADER_SEQUENCE) != 0u) {
            add_packed(enc, &pb, VAEncPackedHeaderSequence, sets, sets_len * 8u);
        } else {
            /* The driver takes no parameter sets, so put them in front of its slices. */
            memcpy(enc->out, sets, sets_len);
            len = sets_len;
        }
    }
    if (enc->codec == MD_CODEC_H264) {
        add_h264_picture(enc, &pb, idr);
    } else {
        add_hevc_picture(enc, &pb, idr);
    }

    MdStatus st = MD_ERR_IO;
    if (pb.ok && vaBeginPicture(enc->dpy, enc->enc_ctx, enc->input) == VA_STATUS_SUCCESS) {
        VAStatus render = vaRenderPicture(enc->dpy, enc->enc_ctx, pb.ids, pb.count);
        VAStatus end = vaEndPicture(enc->dpy, enc->enc_ctx);
        if (render == VA_STATUS_SUCCESS && end == VA_STATUS_SUCCESS &&
            vaSyncSurface(enc->dpy, enc->input) == VA_STATUS_SUCCESS) {
            st = read_coded(enc, &len);
        }
    }
    for (int i = 0; i < pb.count; ++i) (void)vaDestroyBuffer(enc->dpy, pb.ids[i]);

    if (st != MD_OK) {
        enc->have_ref = false; /* the reference may be damaged: restart with an IDR */
        return st;
    }
    enc->rate_dirty = false;
    enc->have_ref = true;
    enc->frame_idx++;
    enc->recon_cur ^= 1u;
    *out_data = enc->out;
    *out_len = len;
    *out_keyframe = idr;
    return MD_OK;
}
