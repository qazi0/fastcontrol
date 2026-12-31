#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include "md_platform_internal.h"
#include "screen/md_wire.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <pthread.h>

struct EncodeFrameMeta {
    uint64_t pts_us;
    uint64_t capture_start_us;
    uint32_t frame_id;
};

struct MdHardwareEncoder {
    VTCompressionSessionRef session;
    MdVideoCodec codec;
    uint16_t width;
    uint16_t height;
    uint16_t fps;
    uint32_t bitrate_kbps;
    MdEncodedFrameCallback cb;
    void *cb_ctx;

    std::atomic<bool> force_idr;
    std::atomic<bool> destroyed;
    std::atomic<uint32_t> in_flight;
    std::atomic<uint64_t> last_pts_us;
    bool using_hardware;
    bool chroma_444;

    pthread_mutex_t output_mutex;
    uint8_t *annexb_buf;
    size_t annexb_cap;
    uint8_t *contig_buf;
    size_t contig_cap;
    bool sent_first_keyframe;
};

static const uint16_t kMacEncMaxW = 8192u;
static const uint16_t kMacEncMaxH = 4320u;
static const uint64_t kNoLastPts = UINT64_MAX;

static uint16_t align_even_dim(uint16_t v, uint16_t max_v) {
    uint16_t max_even = (uint16_t)(max_v & ~1u);
    if (v < 64u) {
        return 64u;
    }
    if (v > max_even) {
        return max_even;
    }
    uint16_t aligned = (uint16_t)(v & ~1u);
    if (aligned < 64u) {
        aligned = 64u;
    }
    return aligned;
}

static bool ensure_buf(uint8_t **buf, size_t *cap, size_t needed) {
    if (needed <= *cap) {
        return true;
    }
    size_t next_cap = (*cap == 0u) ? (256u * 1024u) : *cap;
    while (next_cap < needed) {
        if (next_cap > (SIZE_MAX / 2u)) {
            return false;
        }
        next_cap *= 2u;
    }
    uint8_t *p = (uint8_t *)std::realloc(*buf, next_cap);
    if (!p) {
        return false;
    }
    *buf = p;
    *cap = next_cap;
    return true;
}

static bool append_annexb_nalu(MdHardwareEncoder *enc,
                               size_t *out_len,
                               const uint8_t *data,
                               size_t len) {
    if (len == 0u) {
        return true;
    }
    size_t needed = *out_len + 4u + len;
    if (needed > MD_MAX_VIDEO_FRAME_LEN) {
        return false;
    }
    if (!ensure_buf(&enc->annexb_buf, &enc->annexb_cap, needed)) {
        return false;
    }
    uint8_t *dst = enc->annexb_buf + *out_len;
    dst[0] = 0x00u;
    dst[1] = 0x00u;
    dst[2] = 0x00u;
    dst[3] = 0x01u;
    std::memcpy(dst + 4u, data, len);
    *out_len = needed;
    return true;
}

static uint32_t read_be_len(const uint8_t *p, int nbytes) {
    uint32_t v = 0u;
    for (int i = 0; i < nbytes; ++i) {
        v = (v << 8u) | (uint32_t)p[i];
    }
    return v;
}

static bool is_sample_keyframe(CMSampleBufferRef sample_buf) {
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample_buf, false);
    if (!attachments || CFArrayGetCount(attachments) == 0) {
        return true;
    }
    CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
    if (!dict) {
        return true;
    }
    CFBooleanRef not_sync = (CFBooleanRef)CFDictionaryGetValue(dict, kCMSampleAttachmentKey_NotSync);
    if (!not_sync) {
        return true;
    }
    return !CFBooleanGetValue(not_sync);
}

static void vt_output_callback(void *output_callback_ref_con,
                               void *source_frame_ref_con,
                               OSStatus status,
                               VTEncodeInfoFlags info_flags,
                               CMSampleBufferRef sample_buf) {
    @autoreleasepool {
        EncodeFrameMeta *meta = (EncodeFrameMeta *)source_frame_ref_con;
        MdHardwareEncoder *enc = (MdHardwareEncoder *)output_callback_ref_con;

        uint64_t pts_us = meta ? meta->pts_us : 0u;
        uint64_t capture_start_us = meta ? meta->capture_start_us : md_now_us();
        uint32_t frame_id = meta ? meta->frame_id : 0u;
        delete meta;

        if (!enc) {
            return;
        }
        uint32_t prev_inf = enc->in_flight.load(std::memory_order_relaxed);
        while (prev_inf > 0u &&
               !enc->in_flight.compare_exchange_weak(prev_inf, prev_inf - 1u, std::memory_order_acq_rel)) {
        }
        if (enc->destroyed.load(std::memory_order_acquire)) {
            return;
        }
        if (status != noErr) {
            enc->force_idr.store(true, std::memory_order_release);
            return;
        }
        if (!sample_buf || (info_flags & kVTEncodeInfo_FrameDropped) != 0u) {
            /* Do NOT force an IDR on rate-control frame drops: VideoToolbox keeps its reference
             * picture intact, whereas forcing an IDR on drop triggers a 100% IDR drop storm. */
            return;
        }
        if (!CMSampleBufferDataIsReady(sample_buf)) {
            return;
        }

        pthread_mutex_lock(&enc->output_mutex);

        bool keyframe = is_sample_keyframe(sample_buf);
        CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sample_buf);
        if (!fmt) {
            pthread_mutex_unlock(&enc->output_mutex);
            return;
        }

        int nal_hdr_len = 4;
        size_t out_len = 0u;

        if (enc->codec == MD_CODEC_HEVC) {
            size_t param_count = 0u;
            OSStatus ps_err = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                fmt, 0, NULL, NULL, &param_count, &nal_hdr_len);
            if (ps_err != noErr) {
                nal_hdr_len = 4;
                param_count = 0u;
            }
            if (keyframe || !enc->sent_first_keyframe) {
                for (size_t i = 0u; i < param_count; ++i) {
                    const uint8_t *ps_ptr = NULL;
                    size_t ps_size = 0u;
                    if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                            fmt, i, &ps_ptr, &ps_size, NULL, NULL) == noErr &&
                        ps_ptr != NULL && ps_size > 0u) {
                        if (!append_annexb_nalu(enc, &out_len, ps_ptr, ps_size)) {
                            pthread_mutex_unlock(&enc->output_mutex);
                            return;
                        }
                    }
                }
            }
        } else {
            size_t param_count = 0u;
            OSStatus ps_err = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                fmt, 0, NULL, NULL, &param_count, &nal_hdr_len);
            if (ps_err != noErr) {
                nal_hdr_len = 4;
                param_count = 0u;
            }
            if (keyframe || !enc->sent_first_keyframe) {
                for (size_t i = 0u; i < param_count; ++i) {
                    const uint8_t *ps_ptr = NULL;
                    size_t ps_size = 0u;
                    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                            fmt, i, &ps_ptr, &ps_size, NULL, NULL) == noErr &&
                        ps_ptr != NULL && ps_size > 0u) {
                        if (!append_annexb_nalu(enc, &out_len, ps_ptr, ps_size)) {
                            pthread_mutex_unlock(&enc->output_mutex);
                            return;
                        }
                    }
                }
            }
        }

        if (nal_hdr_len != 1 && nal_hdr_len != 2 && nal_hdr_len != 4) {
            nal_hdr_len = 4;
        }

        CMBlockBufferRef block_buf = CMSampleBufferGetDataBuffer(sample_buf);
        if (!block_buf) {
            pthread_mutex_unlock(&enc->output_mutex);
            return;
        }

        size_t total_len = CMBlockBufferGetDataLength(block_buf);
        if (total_len == 0u || total_len > MD_MAX_VIDEO_FRAME_LEN) {
            pthread_mutex_unlock(&enc->output_mutex);
            return;
        }

        const uint8_t *src_bytes = NULL;
        if (CMBlockBufferIsRangeContiguous(block_buf, 0, total_len)) {
            size_t length_at_offset = 0u;
            char *data_ptr = NULL;
            if (CMBlockBufferGetDataPointer(block_buf, 0, &length_at_offset, NULL, &data_ptr) != kCMBlockBufferNoErr ||
                !data_ptr || length_at_offset < total_len) {
                pthread_mutex_unlock(&enc->output_mutex);
                return;
            }
            src_bytes = (const uint8_t *)data_ptr;
        } else {
            if (!ensure_buf(&enc->contig_buf, &enc->contig_cap, total_len)) {
                pthread_mutex_unlock(&enc->output_mutex);
                return;
            }
            if (CMBlockBufferCopyDataBytes(block_buf, 0, total_len, enc->contig_buf) != kCMBlockBufferNoErr) {
                pthread_mutex_unlock(&enc->output_mutex);
                return;
            }
            src_bytes = enc->contig_buf;
        }

        size_t offset = 0u;
        while (offset + (size_t)nal_hdr_len <= total_len) {
            uint32_t nalu_len = read_be_len(src_bytes + offset, nal_hdr_len);
            offset += (size_t)nal_hdr_len;
            if (nalu_len == 0u || offset + (size_t)nalu_len > total_len) {
                break;
            }
            if (!append_annexb_nalu(enc, &out_len, src_bytes + offset, (size_t)nalu_len)) {
                pthread_mutex_unlock(&enc->output_mutex);
                return;
            }
            offset += (size_t)nalu_len;
        }

        if (out_len > 0u) {
            if (keyframe) {
                enc->sent_first_keyframe = true;
            }
            uint64_t now_us = md_now_us();
            uint32_t elapsed_us = (now_us >= capture_start_us)
                                      ? (uint32_t)(now_us - capture_start_us)
                                      : 0u;
            if (enc->cb) {
                enc->cb(enc->cb_ctx,
                        enc->annexb_buf,
                        out_len,
                        frame_id,
                        pts_us,
                        enc->codec,
                        enc->width,
                        enc->height,
                        keyframe,
                        elapsed_us);
            }
        }

        pthread_mutex_unlock(&enc->output_mutex);
    }
}

static void apply_rate_properties(VTCompressionSessionRef session,
                                  uint32_t bitrate_kbps,
                                  uint32_t fps) {
    if (bitrate_kbps < 500u) {
        bitrate_kbps = 500u;
    }
    if (bitrate_kbps > 65000u) {
        bitrate_kbps = 65000u;
    }
    if (fps < 10u) {
        fps = 10u;
    }
    if (fps > 240u) {
        fps = 240u;
    }

    int32_t avg_bps = (int32_t)(bitrate_kbps * 1000u);
    CFNumberRef avg_bps_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &avg_bps);
    if (avg_bps_num) {
        VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, avg_bps_num);
        CFRelease(avg_bps_num);
    }

    /* Keep generous 2.0x/1.0s peak burst allowance (512 KB/s floor) matching LightDesk so
     * non-LLRC/H.264 sessions stay bounded without tripping premature IDR drops. */
    uint64_t peak_u64 = ((uint64_t)bitrate_kbps * 1000u / 8u) * 2u;
    if (peak_u64 < 524288u) {
        peak_u64 = 524288u;
    }
    int32_t peak_bytes_per_sec = (int32_t)peak_u64;
    double window_sec = 1.0;
    CFNumberRef peak_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &peak_bytes_per_sec);
    CFNumberRef win_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &window_sec);
    if (peak_num && win_num) {
        const void *vals[2] = {peak_num, win_num};
        CFArrayRef limits = CFArrayCreate(kCFAllocatorDefault, vals, 2, &kCFTypeArrayCallBacks);
        if (limits) {
            VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, limits);
            CFRelease(limits);
        }
    }
    if (peak_num) {
        CFRelease(peak_num);
    }
    if (win_num) {
        CFRelease(win_num);
    }

    int32_t rate_fps_i32 = (int32_t)fps;
    CFNumberRef fps_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &rate_fps_i32);
    if (fps_num) {
        VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, fps_num);
        CFRelease(fps_num);
    }

    int32_t key_interval = (int32_t)(fps * 10u);
    CFNumberRef key_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &key_interval);
    if (key_num) {
        VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, key_num);
        CFRelease(key_num);
    }
}

MdStatus md_hw_encoder_create(MdVideoCodec codec,
                              uint16_t width,
                              uint16_t height,
                              uint16_t fps,
                              uint32_t bitrate_kbps,
                              MdEncodedFrameCallback cb,
                              void *cb_ctx,
                              MdHardwareEncoder **out_enc) {
    return md_hw_encoder_create_ex(codec, width, height, fps, bitrate_kbps, false, cb, cb_ctx, out_enc);
}

static OSStatus create_and_prepare_vt_session(MdHardwareEncoder *enc,
                                              MdVideoCodec codec,
                                              uint16_t width,
                                              uint16_t height,
                                              bool want_444,
                                              bool *out_required_hw_ok) {
    if (enc->session) {
        VTCompressionSessionInvalidate(enc->session);
        CFRelease(enc->session);
        enc->session = NULL;
    }

    enc->codec = codec;
    enc->width = width;
    enc->height = height;
    enc->chroma_444 = (want_444 && codec == MD_CODEC_HEVC);

    CMVideoCodecType vt_codec = (codec == MD_CODEC_HEVC)
                                    ? kCMVideoCodecType_HEVC
                                    : kCMVideoCodecType_H264;
    OSType src_pix_fmt = enc->chroma_444
                             ? kCVPixelFormatType_32BGRA
                             : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;

    NSMutableDictionary *encoder_spec = [NSMutableDictionary dictionary];
    encoder_spec[(id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder] = @YES;
    encoder_spec[(id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder] = @YES;

    NSDictionary *src_attrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey : @(src_pix_fmt),
        (id)kCVPixelBufferWidthKey : @(enc->width),
        (id)kCVPixelBufferHeightKey : @(enc->height),
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{}
    };

    OSStatus err = VTCompressionSessionCreate(kCFAllocatorDefault,
                                              (int32_t)enc->width,
                                              (int32_t)enc->height,
                                              vt_codec,
                                              (__bridge CFDictionaryRef)encoder_spec,
                                              (__bridge CFDictionaryRef)src_attrs,
                                              kCFAllocatorDefault,
                                              vt_output_callback,
                                              enc,
                                              &enc->session);
    bool required_hw_succeeded = (err == noErr && enc->session != NULL);
    if (!required_hw_succeeded) {
        [encoder_spec removeObjectForKey:(id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder];
        err = VTCompressionSessionCreate(kCFAllocatorDefault,
                                         (int32_t)enc->width,
                                         (int32_t)enc->height,
                                         vt_codec,
                                         (__bridge CFDictionaryRef)encoder_spec,
                                         (__bridge CFDictionaryRef)src_attrs,
                                         kCFAllocatorDefault,
                                         vt_output_callback,
                                         enc,
                                         &enc->session);
    }
    if (out_required_hw_ok) {
        *out_required_hw_ok = required_hw_succeeded;
    }
    if (err != noErr || !enc->session) {
        return (err != noErr) ? err : -1;
    }

    VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_AllowTemporalCompression, kCFBooleanTrue);
    if (@available(macOS 14.0, *)) {
        VTSessionSetProperty(enc->session,
                             kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
                             kCFBooleanTrue);
    }

    int32_t zero_delay = 0;
    CFNumberRef zero_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &zero_delay);
    if (zero_num) {
        VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_MaxFrameDelayCount, zero_num);
        CFRelease(zero_num);
    }

    CFStringRef profile = (codec == MD_CODEC_HEVC)
                              ? (enc->chroma_444 ? CFSTR("HEVC_Main444_AutoLevel")
                                                 : kVTProfileLevel_HEVC_Main_AutoLevel)
                              : kVTProfileLevel_H264_High_AutoLevel;
    OSStatus prof_err = VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_ProfileLevel, profile);
    if (prof_err != noErr && enc->chroma_444) {
        enc->chroma_444 = false;
        VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_ProfileLevel,
                             kVTProfileLevel_HEVC_Main_AutoLevel);
    }

    VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_ColorPrimaries,
                         kCVImageBufferColorPrimaries_ITU_R_709_2);
    VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_TransferFunction,
                         kCVImageBufferTransferFunction_ITU_R_709_2);
    VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_YCbCrMatrix,
                         kCVImageBufferYCbCrMatrix_ITU_R_709_2);

    double key_dur = 10.0;
    CFNumberRef key_dur_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &key_dur);
    if (key_dur_num) {
        VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, key_dur_num);
        CFRelease(key_dur_num);
    }

    apply_rate_properties(enc->session, enc->bitrate_kbps, enc->fps);
    OSStatus prep_err = VTCompressionSessionPrepareToEncodeFrames(enc->session);
    if (prep_err != noErr && enc->chroma_444) {
        /* Fall back cleanly to standard HEVC Main 4:2:0 if 4:4:4 prepare fails on this Mac. */
        enc->chroma_444 = false;
        VTSessionSetProperty(enc->session, kVTCompressionPropertyKey_ProfileLevel,
                             kVTProfileLevel_HEVC_Main_AutoLevel);
        prep_err = VTCompressionSessionPrepareToEncodeFrames(enc->session);
    }
    if (prep_err != noErr) {
        VTCompressionSessionInvalidate(enc->session);
        CFRelease(enc->session);
        enc->session = NULL;
        return prep_err;
    }
    return noErr;
}

MdStatus md_hw_encoder_create_ex(MdVideoCodec codec,
                                 uint16_t width,
                                 uint16_t height,
                                 uint16_t fps,
                                 uint32_t bitrate_kbps,
                                 bool chroma_444,
                                 MdEncodedFrameCallback cb,
                                 void *cb_ctx,
                                 MdHardwareEncoder **out_enc) {
    if (!out_enc || !cb) {
        return MD_ERR_INVALID_ARG;
    }
    if (codec != MD_CODEC_HEVC && codec != MD_CODEC_H264) {
        return MD_ERR_UNSUPPORTED;
    }

    @autoreleasepool {
        MdHardwareEncoder *enc = new MdHardwareEncoder();
        enc->session = NULL;
        enc->codec = codec;
        enc->width = align_even_dim(width, kMacEncMaxW);
        enc->height = align_even_dim(height, kMacEncMaxH);
        enc->fps = (fps >= 10u && fps <= 240u) ? fps : 60u;
        enc->bitrate_kbps = (bitrate_kbps >= 500u) ? bitrate_kbps : 65000u;
        enc->cb = cb;
        enc->cb_ctx = cb_ctx;
        enc->force_idr.store(true, std::memory_order_relaxed);
        enc->destroyed.store(false, std::memory_order_relaxed);
        enc->in_flight.store(0u, std::memory_order_relaxed);
        enc->last_pts_us.store(kNoLastPts, std::memory_order_relaxed);
        enc->using_hardware = false;
        enc->chroma_444 = (chroma_444 && codec == MD_CODEC_HEVC);
        enc->annexb_buf = NULL;
        enc->annexb_cap = 0u;
        enc->contig_buf = NULL;
        enc->contig_cap = 0u;
        enc->sent_first_keyframe = false;
        pthread_mutex_init(&enc->output_mutex, NULL);

        bool required_hw_succeeded = false;
        OSStatus prep_err = create_and_prepare_vt_session(enc,
                                                          codec,
                                                          enc->width,
                                                          enc->height,
                                                          chroma_444,
                                                          &required_hw_succeeded);
        if (prep_err != noErr && codec == MD_CODEC_H264 &&
            (enc->width > 4096u || enc->height > 4096u)) {
            /* Hardware H.264 rejected dimensions above 4096: fall back gracefully to HEVC
             * to preserve full native resolution, or clamp H.264 to 4096x2304 if HEVC fails. */
            prep_err = create_and_prepare_vt_session(enc,
                                                     MD_CODEC_HEVC,
                                                     enc->width,
                                                     enc->height,
                                                     false,
                                                     &required_hw_succeeded);
            if (prep_err != noErr) {
                double dw = (double)enc->width;
                double dh = (double)enc->height;
                if (dw > 4096.0) {
                    double r = 4096.0 / dw;
                    dw *= r;
                    dh *= r;
                }
                if (dh > 2304.0) {
                    double r = 2304.0 / dh;
                    dw *= r;
                    dh *= r;
                }
                uint16_t cw = align_even_dim((uint16_t)dw, 4096u);
                uint16_t ch = align_even_dim((uint16_t)dh, 2304u);
                prep_err = create_and_prepare_vt_session(enc,
                                                         MD_CODEC_H264,
                                                         cw,
                                                         ch,
                                                         false,
                                                         &required_hw_succeeded);
            }
        }
        if (prep_err != noErr || !enc->session) {
            pthread_mutex_destroy(&enc->output_mutex);
            delete enc;
            return MD_ERR_UNSUPPORTED;
        }

        CFTypeRef hw_val = NULL;
        OSStatus hw_err = VTSessionCopyProperty(
            enc->session,
            kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
            kCFAllocatorDefault,
            &hw_val);
        if (hw_err == noErr && hw_val != NULL) {
            if (CFGetTypeID(hw_val) == CFBooleanGetTypeID()) {
                enc->using_hardware = CFBooleanGetValue((CFBooleanRef)hw_val);
            }
            CFRelease(hw_val);
        } else if (required_hw_succeeded) {
            bool not_sw = true;
            CFTypeRef enc_id = NULL;
            if (VTSessionCopyProperty(enc->session,
                                      kVTCompressionPropertyKey_EncoderID,
                                      kCFAllocatorDefault,
                                      &enc_id) == noErr && enc_id != NULL) {
                if (CFGetTypeID(enc_id) == CFStringGetTypeID()) {
                    NSString *id_str = (__bridge NSString *)enc_id;
                    if ([id_str.lowercaseString containsString:@"software"]) {
                        not_sw = false;
                    }
                }
                CFRelease(enc_id);
            }
            enc->using_hardware = not_sw;
        }

        *out_enc = enc;
        return MD_OK;
    }
}

bool md_hw_encoder_is_chroma_444(const MdHardwareEncoder *enc) {
    return enc != NULL && enc->chroma_444;
}

MdVideoCodec md_hw_encoder_get_codec(const MdHardwareEncoder *enc) {
    return enc ? enc->codec : MD_CODEC_HEVC;
}

bool md_hw_encoder_is_hardware_accelerated(const MdHardwareEncoder *enc) {
    return enc != NULL && enc->using_hardware;
}

MdStatus md_hw_encoder_encode_pixel_buffer(MdHardwareEncoder *enc,
                                           CVPixelBufferRef pixel_buf,
                                           uint32_t frame_id,
                                           uint64_t pts_us,
                                           uint64_t capture_start_us,
                                           bool force_keyframe) {
    if (!enc || !enc->session || !pixel_buf) {
        return MD_ERR_INVALID_ARG;
    }

    @autoreleasepool {
        bool pending_idr = enc->force_idr.exchange(false, std::memory_order_acq_rel);
        bool want_idr = force_keyframe || pending_idr;

        /* Cap in-flight async frames so a slower Apple Silicon encoder never queues up
         * hundreds of milliseconds of stale frames when capture FPS exceeds encode FPS. */
        uint32_t max_in_flight = (enc->fps > 60u) ? 3u : 2u;
        if (!want_idr && enc->in_flight.load(std::memory_order_acquire) >= max_in_flight) {
            return MD_ERR_BUSY;
        }

        NSDictionary *frame_props = nil;
        if (want_idr) {
            frame_props = @{ (id)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES };
        }

        /* Enforce strictly monotonic PTS across sleep/wake, forced keyframes, and synthetic frames
         * so VideoToolbox never stalls on backward or duplicate timestamps. Preserve 0-based
         * first-frame timestamps (kNoLastPts sentinel) and step backward jumps smoothly so VT's
         * rate controller never sees compressed sub-millisecond intervals. */
        uint64_t frame_step_us = (enc->fps > 0u) ? (1000000ULL / (uint64_t)enc->fps) : 16667ULL;
        uint64_t mono_pts_us = pts_us;
        uint64_t prev_pts = enc->last_pts_us.load(std::memory_order_relaxed);
        for (;;) {
            uint64_t next_pts = mono_pts_us;
            if (prev_pts != kNoLastPts && mono_pts_us <= prev_pts) {
                uint64_t back_delta = prev_pts - mono_pts_us;
                uint64_t step = (back_delta >= frame_step_us) ? frame_step_us : 1000ULL;
                next_pts = prev_pts + step;
            }
            if (enc->last_pts_us.compare_exchange_weak(prev_pts, next_pts, std::memory_order_acq_rel)) {
                mono_pts_us = next_pts;
                break;
            }
        }

        EncodeFrameMeta *meta = new EncodeFrameMeta();
        meta->pts_us = mono_pts_us;
        meta->capture_start_us = capture_start_us;
        meta->frame_id = (frame_id != 0u) ? frame_id : 1u;

        CMTime pts = CMTimeMake((int64_t)mono_pts_us, 1000000);
        CMTime dur = CMTimeMake(1, (int32_t)enc->fps);
        VTEncodeInfoFlags info_flags = 0u;

        enc->in_flight.fetch_add(1u, std::memory_order_acq_rel);
        OSStatus err = VTCompressionSessionEncodeFrame(enc->session,
                                                       pixel_buf,
                                                       pts,
                                                       dur,
                                                       (__bridge CFDictionaryRef)frame_props,
                                                       meta,
                                                       &info_flags);
        if (err != noErr) {
            uint32_t prev_inf = enc->in_flight.load(std::memory_order_relaxed);
            while (prev_inf > 0u &&
                   !enc->in_flight.compare_exchange_weak(prev_inf, prev_inf - 1u, std::memory_order_acq_rel)) {
            }
            delete meta;
            return MD_ERR_IO;
        }
        return MD_OK;
    }
}

MdStatus md_hw_encoder_force_keyframe(MdHardwareEncoder *enc) {
    if (!enc) {
        return MD_ERR_INVALID_ARG;
    }
    enc->force_idr.store(true, std::memory_order_release);
    return MD_OK;
}

MdStatus md_hw_encoder_reconfigure(MdHardwareEncoder *enc,
                                   uint32_t bitrate_kbps,
                                   uint32_t fps) {
    if (!enc || !enc->session) {
        return MD_ERR_INVALID_ARG;
    }
    @autoreleasepool {
        if (bitrate_kbps > 0u) {
            enc->bitrate_kbps = bitrate_kbps;
        }
        if (fps >= 10u && fps <= 240u) {
            enc->fps = (uint16_t)fps;
        }
        apply_rate_properties(enc->session, enc->bitrate_kbps, enc->fps);
        return MD_OK;
    }
}

MdStatus md_hw_encoder_flush(MdHardwareEncoder *enc) {
    if (!enc || !enc->session) {
        return MD_ERR_INVALID_ARG;
    }
    @autoreleasepool {
        OSStatus err = VTCompressionSessionCompleteFrames(enc->session, kCMTimeInvalid);
        return (err == noErr) ? MD_OK : MD_ERR_IO;
    }
}

void md_hw_encoder_destroy(MdHardwareEncoder *enc) {
    if (!enc) {
        return;
    }
    @autoreleasepool {
        enc->destroyed.store(true, std::memory_order_release);
        if (enc->session) {
            VTCompressionSessionCompleteFrames(enc->session, kCMTimeInvalid);
            VTCompressionSessionInvalidate(enc->session);
            CFRelease(enc->session);
            enc->session = NULL;
        }
        pthread_mutex_lock(&enc->output_mutex);
        std::free(enc->annexb_buf);
        std::free(enc->contig_buf);
        enc->annexb_buf = NULL;
        enc->contig_buf = NULL;
        pthread_mutex_unlock(&enc->output_mutex);
        pthread_mutex_destroy(&enc->output_mutex);
        delete enc;
    }
}
