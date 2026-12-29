#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include "md_platform_internal.h"
#include "screen/md_wire.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

struct MdHardwareDecoder {
    MdVideoCodec codec;
    CMVideoFormatDescriptionRef fmt_desc;
    VTDecompressionSessionRef session;
    bool using_hardware;

    std::vector<uint8_t> vps;
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
    std::vector<uint8_t> avcc_scratch;
};

struct DecodeCbResult {
    bool decoded;
    uint32_t width;
    uint32_t height;
    uint64_t checksum;
};

static void vt_decode_callback(void *decompression_output_ref_con,
                               void *source_frame_ref_con,
                               OSStatus status,
                               VTDecodeInfoFlags info_flags,
                               CVImageBufferRef image_buffer,
                               CMTime presentation_timestamp,
                               CMTime presentation_duration) {
    (void)decompression_output_ref_con;
    (void)info_flags;
    (void)presentation_timestamp;
    (void)presentation_duration;

    DecodeCbResult *res = (DecodeCbResult *)source_frame_ref_con;
    if (!res || status != noErr || !image_buffer) {
        return;
    }

    res->decoded = true;
    res->width = (uint32_t)CVPixelBufferGetWidth(image_buffer);
    res->height = (uint32_t)CVPixelBufferGetHeight(image_buffer);

    if (CVPixelBufferLockBaseAddress(image_buffer, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        size_t plane_cnt = CVPixelBufferGetPlaneCount(image_buffer);
        const uint8_t *y_plane = (plane_cnt > 0u)
                                     ? (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image_buffer, 0)
                                     : (const uint8_t *)CVPixelBufferGetBaseAddress(image_buffer);
        size_t y_stride = (plane_cnt > 0u)
                              ? CVPixelBufferGetBytesPerRowOfPlane(image_buffer, 0)
                              : CVPixelBufferGetBytesPerRow(image_buffer);
        size_t y_h = (plane_cnt > 0u) ? CVPixelBufferGetHeightOfPlane(image_buffer, 0) : CVPixelBufferGetHeight(image_buffer);
        size_t y_w = (plane_cnt > 0u) ? CVPixelBufferGetWidthOfPlane(image_buffer, 0) : CVPixelBufferGetWidth(image_buffer);
        uint64_t sum = 0u;
        if (y_plane && y_h > 0u && y_w > 0u) {
            for (size_t row = 0u; row < y_h; row += 16u) {
                const uint8_t *line = y_plane + row * y_stride;
                for (size_t col = 0u; col < y_w; col += 16u) {
                    sum += line[col];
                }
            }
        }
        res->checksum = sum;
        CVPixelBufferUnlockBaseAddress(image_buffer, kCVPixelBufferLock_ReadOnly);
    }
}

static void destroy_decoder_session(MdHardwareDecoder *dec) {
    if (dec->session) {
        VTDecompressionSessionWaitForAsynchronousFrames(dec->session);
        VTDecompressionSessionInvalidate(dec->session);
        CFRelease(dec->session);
        dec->session = NULL;
    }
    if (dec->fmt_desc) {
        CFRelease(dec->fmt_desc);
        dec->fmt_desc = NULL;
    }
    dec->using_hardware = false;
}

static bool rebuild_decoder_session(MdHardwareDecoder *dec) {
    @autoreleasepool {
        destroy_decoder_session(dec);

        OSStatus fmt_err = -1;
        if (dec->codec == MD_CODEC_HEVC) {
            if (dec->vps.empty() || dec->sps.empty() || dec->pps.empty()) {
                return false;
            }
            const uint8_t *ptrs[3] = {dec->vps.data(), dec->sps.data(), dec->pps.data()};
            size_t sizes[3] = {dec->vps.size(), dec->sps.size(), dec->pps.size()};
            fmt_err = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                kCFAllocatorDefault, 3, ptrs, sizes, 4, NULL, &dec->fmt_desc);
        } else {
            if (dec->sps.empty() || dec->pps.empty()) {
                return false;
            }
            const uint8_t *ptrs[2] = {dec->sps.data(), dec->pps.data()};
            size_t sizes[2] = {dec->sps.size(), dec->pps.size()};
            fmt_err = CMVideoFormatDescriptionCreateFromH264ParameterSets(
                kCFAllocatorDefault, 2, ptrs, sizes, 4, &dec->fmt_desc);
        }

        if (fmt_err != noErr || !dec->fmt_desc) {
            return false;
        }

        NSDictionary *decoder_spec = @{
            (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES
        };

        VTDecompressionOutputCallbackRecord cb_rec;
        cb_rec.decompressionOutputCallback = vt_decode_callback;
        cb_rec.decompressionOutputRefCon = dec;

        /* Pass NULL dst_attrs so VideoToolbox outputs native 4:2:0 or 4:4:4 hardware buffers. */
        OSStatus err = VTDecompressionSessionCreate(kCFAllocatorDefault,
                                                    dec->fmt_desc,
                                                    (__bridge CFDictionaryRef)decoder_spec,
                                                    NULL,
                                                    &cb_rec,
                                                    &dec->session);
        if (err != noErr || !dec->session) {
            destroy_decoder_session(dec);
            return false;
        }
        VTSessionSetProperty(dec->session, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);

        CFTypeRef hw_val = NULL;
        if (VTSessionCopyProperty(dec->session,
                                  kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                  kCFAllocatorDefault,
                                  &hw_val) == noErr && hw_val != NULL) {
            if (CFGetTypeID(hw_val) == CFBooleanGetTypeID()) {
                dec->using_hardware = CFBooleanGetValue((CFBooleanRef)hw_val);
            }
            CFRelease(hw_val);
        }
        return true;
    }
}

static size_t find_start_code(const uint8_t *data, size_t len, size_t from, size_t *out_sc_len) {
    for (size_t i = from; i + 3u <= len; ++i) {
        if (data[i] == 0x00u && data[i + 1u] == 0x00u) {
            if (data[i + 2u] == 0x01u) {
                *out_sc_len = 3u;
                return i;
            }
            if (i + 4u <= len && data[i + 2u] == 0x00u && data[i + 3u] == 0x01u) {
                *out_sc_len = 4u;
                return i;
            }
        }
    }
    *out_sc_len = 0u;
    return len;
}

MdStatus md_hw_decoder_create(MdVideoCodec codec, MdHardwareDecoder **out_dec) {
    if (!out_dec || (codec != MD_CODEC_HEVC && codec != MD_CODEC_H264)) {
        return MD_ERR_INVALID_ARG;
    }
    MdHardwareDecoder *dec = new MdHardwareDecoder();
    dec->codec = codec;
    dec->fmt_desc = NULL;
    dec->session = NULL;
    dec->using_hardware = false;
    *out_dec = dec;
    return MD_OK;
}

bool md_hw_decoder_is_hardware_accelerated(const MdHardwareDecoder *dec) {
    return dec != NULL && dec->using_hardware;
}

MdStatus md_hw_decoder_decode_annexb(MdHardwareDecoder *dec,
                                     const uint8_t *annexb_data,
                                     size_t annexb_len,
                                     MdDecodedFrameInfo *out_info) {
    if (!dec || !annexb_data || annexb_len < 5u || !out_info) {
        return MD_ERR_INVALID_ARG;
    }
    @autoreleasepool {
        std::memset(out_info, 0, sizeof(*out_info));

        uint64_t t0 = md_now_us();
        bool params_changed = false;
        dec->avcc_scratch.clear();

        size_t pos = 0u;
        size_t sc_len = 0u;
        pos = find_start_code(annexb_data, annexb_len, 0u, &sc_len);
        while (pos < annexb_len && sc_len > 0u) {
            size_t nalu_start = pos + sc_len;
            size_t next_sc_len = 0u;
            size_t next_pos = find_start_code(annexb_data, annexb_len, nalu_start, &next_sc_len);
            size_t nalu_len = (next_pos > nalu_start) ? (next_pos - nalu_start) : 0u;

            if (nalu_len > 0u) {
                const uint8_t *nalu = annexb_data + nalu_start;
                bool is_param_set = false;
                if (dec->codec == MD_CODEC_HEVC) {
                    uint8_t nalu_type = (uint8_t)((nalu[0] >> 1u) & 0x3Fu);
                    if (nalu_type == 32u) {
                        is_param_set = true;
                        if (dec->vps.size() != nalu_len || std::memcmp(dec->vps.data(), nalu, nalu_len) != 0) {
                            dec->vps.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                    } else if (nalu_type == 33u) {
                        is_param_set = true;
                        if (dec->sps.size() != nalu_len || std::memcmp(dec->sps.data(), nalu, nalu_len) != 0) {
                            dec->sps.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                    } else if (nalu_type == 34u) {
                        is_param_set = true;
                        if (dec->pps.size() != nalu_len || std::memcmp(dec->pps.data(), nalu, nalu_len) != 0) {
                            dec->pps.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                    }
                } else {
                    uint8_t nalu_type = (uint8_t)(nalu[0] & 0x1Fu);
                    if (nalu_type == 7u) {
                        is_param_set = true;
                        if (dec->sps.size() != nalu_len || std::memcmp(dec->sps.data(), nalu, nalu_len) != 0) {
                            dec->sps.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                    } else if (nalu_type == 8u) {
                        is_param_set = true;
                        if (dec->pps.size() != nalu_len || std::memcmp(dec->pps.data(), nalu, nalu_len) != 0) {
                            dec->pps.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                    }
                }

                if (!is_param_set) {
                    uint32_t be = (uint32_t)nalu_len;
                    dec->avcc_scratch.push_back((uint8_t)((be >> 24u) & 0xFFu));
                    dec->avcc_scratch.push_back((uint8_t)((be >> 16u) & 0xFFu));
                    dec->avcc_scratch.push_back((uint8_t)((be >> 8u) & 0xFFu));
                    dec->avcc_scratch.push_back((uint8_t)(be & 0xFFu));
                    dec->avcc_scratch.insert(dec->avcc_scratch.end(), nalu, nalu + nalu_len);
                }
            }

            pos = next_pos;
            sc_len = next_sc_len;
        }

        if ((params_changed || !dec->session) && !rebuild_decoder_session(dec)) {
            return MD_ERR_PROTOCOL;
        }
        if (!dec->session || !dec->fmt_desc || dec->avcc_scratch.empty()) {
            return MD_ERR_PROTOCOL;
        }

        CMBlockBufferRef block_buf = NULL;
        OSStatus err = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault,
                                                          NULL,
                                                          dec->avcc_scratch.size(),
                                                          kCFAllocatorDefault,
                                                          NULL,
                                                          0,
                                                          dec->avcc_scratch.size(),
                                                          0,
                                                          &block_buf);
        if (err != kCMBlockBufferNoErr || !block_buf) {
            return MD_ERR_NOMEM;
        }
        err = CMBlockBufferReplaceDataBytes(dec->avcc_scratch.data(),
                                            block_buf,
                                            0,
                                            dec->avcc_scratch.size());
        if (err != kCMBlockBufferNoErr) {
            CFRelease(block_buf);
            return MD_ERR_IO;
        }

        size_t sample_size = dec->avcc_scratch.size();
        CMSampleBufferRef sample_buf = NULL;
        err = CMSampleBufferCreateReady(kCFAllocatorDefault,
                                        block_buf,
                                        dec->fmt_desc,
                                        1,
                                        0,
                                        NULL,
                                        1,
                                        &sample_size,
                                        &sample_buf);
        CFRelease(block_buf);
        if (err != noErr || !sample_buf) {
            return MD_ERR_IO;
        }

        DecodeCbResult cb_res;
        std::memset(&cb_res, 0, sizeof(cb_res));
        VTDecodeInfoFlags out_flags = 0u;

        err = VTDecompressionSessionDecodeFrame(dec->session,
                                                sample_buf,
                                                0u,
                                                &cb_res,
                                                &out_flags);
        CFRelease(sample_buf);

        uint64_t t1 = md_now_us();
        if (err != noErr || !cb_res.decoded) {
            return MD_ERR_IO;
        }

        out_info->decoded = true;
        out_info->hardware_accelerated = dec->using_hardware;
        out_info->width = cb_res.width;
        out_info->height = cb_res.height;
        out_info->decode_us = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;
        out_info->luma_checksum = cb_res.checksum;
        return MD_OK;
    }
}

void md_hw_decoder_destroy(MdHardwareDecoder *dec) {
    if (!dec) {
        return;
    }
    @autoreleasepool {
        destroy_decoder_session(dec);
        delete dec;
    }
}

MdStatus md_macos_fill_synthetic_code_frame(CVPixelBufferRef pixel_buf, uint32_t frame_index) {
    if (!pixel_buf) {
        return MD_ERR_INVALID_ARG;
    }
    if (CVPixelBufferLockBaseAddress(pixel_buf, 0) != kCVReturnSuccess) {
        return MD_ERR_IO;
    }

    uint8_t *y_plane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pixel_buf, 0);
    size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buf, 0);
    size_t y_w = CVPixelBufferGetWidthOfPlane(pixel_buf, 0);
    size_t y_h = CVPixelBufferGetHeightOfPlane(pixel_buf, 0);

    uint8_t *uv_plane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pixel_buf, 1);
    size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel_buf, 1);
    size_t uv_h = CVPixelBufferGetHeightOfPlane(pixel_buf, 1);

    if (!y_plane || !uv_plane) {
        CVPixelBufferUnlockBaseAddress(pixel_buf, 0);
        return MD_ERR_IO;
    }

    for (size_t y = 0u; y < y_h; ++y) {
        uint8_t *row = y_plane + y * y_stride;
        uint8_t bg = (y < 48u) ? 34u : 22u;
        std::memset(row, bg, y_w);

        if (y_w > 244u) {
            row[240] = 68u;
            row[241] = 68u;
        }

        if (y >= 72u && y < y_h - 48u) {
            size_t line_idx = (y - 72u) / 28u;
            size_t sub_y = (y - 72u) % 28u;
            if (sub_y >= 6u && sub_y <= 18u) {
                size_t indent = 280u + ((line_idx % 4u) * 32u);
                size_t line_len = 220u + ((line_idx * 73u + frame_index * 11u) % 720u);
                size_t max_x = std::min(y_w - 40u, indent + line_len);
                for (size_t x = indent; x < max_x; ++x) {
                    size_t cell = (x - indent) % 10u;
                    bool stroke = (cell < 6u) && (((x + y + line_idx) % 3u) != 0u);
                    if (stroke) {
                        row[x] = 228u;
                    }
                }
            }
        }
    }

    size_t caret_x = 280u + ((frame_index * 24u) % (y_w > 600u ? (y_w - 400u) : 200u));
    size_t caret_y0 = 100u + ((frame_index % 12u) * 28u);
    for (size_t y = caret_y0; y < std::min(caret_y0 + 22u, y_h); ++y) {
        uint8_t *row = y_plane + y * y_stride;
        for (size_t x = caret_x; x < std::min(caret_x + 4u, y_w); ++x) {
            row[x] = 235u;
        }
    }

    for (size_t y = 0u; y < uv_h; ++y) {
        uint8_t *row = uv_plane + y * uv_stride;
        std::memset(row, 128, uv_stride);
        if (y < 24u && uv_stride >= 160u) {
            for (size_t x = 32u; x < 140u; x += 2u) {
                row[x] = 176u;
                row[x + 1u] = 108u;
            }
        }
    }

    CVPixelBufferUnlockBaseAddress(pixel_buf, 0);
    return MD_OK;
}

struct VerifyEncState {
    MdHardwareDecoder *dec;
    std::vector<uint32_t> encode_us;
    std::vector<uint32_t> decode_us;
    uint32_t frames_encoded;
    uint32_t frames_decoded;
    uint32_t keyframe_bytes;
    uint32_t width;
    uint32_t height;
    bool decode_hw_accelerated;
};

static void verify_encoded_cb(void *ctx,
                              const uint8_t *annexb_data,
                              size_t len,
                              uint32_t frame_id,
                              uint64_t pts_us,
                              MdVideoCodec codec,
                              uint16_t width,
                              uint16_t height,
                              bool is_keyframe,
                              uint32_t capture_encode_us) {
    (void)frame_id;
    (void)pts_us;
    (void)codec;

    VerifyEncState *st = (VerifyEncState *)ctx;
    st->frames_encoded++;
    st->encode_us.push_back(capture_encode_us);
    st->width = width;
    st->height = height;
    if (is_keyframe && st->keyframe_bytes == 0u) {
        st->keyframe_bytes = (uint32_t)len;
    }

    MdDecodedFrameInfo dec_info;
    if (md_hw_decoder_decode_annexb(st->dec, annexb_data, len, &dec_info) == MD_OK &&
        dec_info.decoded &&
        dec_info.width == width &&
        dec_info.height == height &&
        dec_info.luma_checksum > 0u) {
        st->frames_decoded++;
        st->decode_us.push_back(dec_info.decode_us);
        if (dec_info.hardware_accelerated) {
            st->decode_hw_accelerated = true;
        }
    }
}

static uint32_t percentile_u32(std::vector<uint32_t> &vals, double p) {
    if (vals.empty()) {
        return 0u;
    }
    std::sort(vals.begin(), vals.end());
    size_t idx = (size_t)(p * (double)(vals.size() - 1u) + 0.5);
    if (idx >= vals.size()) {
        idx = vals.size() - 1u;
    }
    return vals[idx];
}

MdStatus md_macos_verify_video_pipeline(MdVideoCodec codec,
                                        uint32_t frame_count,
                                        MdVideoVerifyResult *out_res) {
    if (!out_res) {
        return MD_ERR_INVALID_ARG;
    }
    @autoreleasepool {
        std::memset(out_res, 0, sizeof(*out_res));
        if (frame_count == 0u) {
            frame_count = 30u;
        }
        if (frame_count > 180u) {
            frame_count = 180u;
        }

        const uint16_t kWidth = 1920u;
        const uint16_t kHeight = 1080u;

        MdHardwareDecoder *dec = NULL;
        MdStatus st = md_hw_decoder_create(codec, &dec);
        if (st != MD_OK) {
            return st;
        }

        VerifyEncState enc_st;
        enc_st.dec = dec;
        enc_st.frames_encoded = 0u;
        enc_st.frames_decoded = 0u;
        enc_st.keyframe_bytes = 0u;
        enc_st.width = kWidth;
        enc_st.height = kHeight;
        enc_st.decode_hw_accelerated = false;

        MdHardwareEncoder *enc = NULL;
        st = md_hw_encoder_create(codec, kWidth, kHeight, 60u, 14000u, verify_encoded_cb, &enc_st, &enc);
        if (st != MD_OK) {
            md_hw_decoder_destroy(dec);
            return st;
        }

        bool enc_hw_accelerated = md_hw_encoder_is_hardware_accelerated(enc);

        NSDictionary *pb_attrs = @{
            (id)kCVPixelBufferIOSurfacePropertiesKey : @{}
        };
        CVPixelBufferRef pb = NULL;
        CVReturn cv_ret = CVPixelBufferCreate(kCFAllocatorDefault,
                                              kWidth,
                                              kHeight,
                                              kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                              (__bridge CFDictionaryRef)pb_attrs,
                                              &pb);
        if (cv_ret != kCVReturnSuccess || !pb) {
            md_hw_encoder_destroy(enc);
            md_hw_decoder_destroy(dec);
            return MD_ERR_NOMEM;
        }

        for (uint32_t i = 0u; i < frame_count; ++i) {
            (void)md_macos_fill_synthetic_code_frame(pb, i);
            uint64_t now = md_now_us();
            (void)md_hw_encoder_encode_pixel_buffer(enc, pb, i + 1u, (uint64_t)i * 16667u, now, (i == 0u));
            (void)md_hw_encoder_flush(enc);
        }

        CFRelease(pb);
        md_hw_encoder_destroy(enc);
        md_hw_decoder_destroy(dec);

        out_res->frames_encoded = enc_st.frames_encoded;
        out_res->frames_decoded = enc_st.frames_decoded;
        out_res->hardware_encode_ok = (enc_st.frames_encoded == frame_count) && enc_hw_accelerated;
        out_res->hardware_decode_ok = (enc_st.frames_decoded == frame_count) && enc_st.decode_hw_accelerated;
        out_res->median_encode_us = percentile_u32(enc_st.encode_us, 0.50);
        out_res->p95_encode_us = percentile_u32(enc_st.encode_us, 0.95);
        out_res->median_decode_us = percentile_u32(enc_st.decode_us, 0.50);
        out_res->width = enc_st.width;
        out_res->height = enc_st.height;
        out_res->keyframe_bytes = enc_st.keyframe_bytes;
        return MD_OK;
    }
}
