/*
 * fastcontrol: Native macOS Full-Screen Remote Desktop Viewer
 * Zero-copy VideoToolbox AVSampleBufferDisplayLayer + md_transport_client
 * Cross-platform Mac-to-Mac and Mac-to-Windows support.
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <Security/Security.h>
#import <VideoToolbox/VideoToolbox.h>

#include "md_platform_internal.h"
#include "screen/md_input.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_wire.h"
#include "types.h"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <arpa/inet.h>
#include <netdb.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

/* =========================================================================
 * Shared SPKI SHA-256 Pin Verification (Matches src/tls.c Byte-For-Byte)
 * ========================================================================= */

static bool normalize_pin_hex64(const char *in, char out[65]) {
    if (!in || !out) return false;
    size_t n = std::strlen(in);
    if (n != 64u) return false;
    for (size_t i = 0u; i < 64u; ++i) {
        char c = in[i];
        if (c >= '0' && c <= '9') {
            out[i] = c;
        } else if (c >= 'a' && c <= 'f') {
            out[i] = c;
        } else if (c >= 'A' && c <= 'F') {
            out[i] = (char)(c - 'A' + 'a');
        } else {
            return false;
        }
    }
    out[64] = '\0';
    return true;
}

static bool compute_x509_spki_hex(X509 *cert, char out_pin[65]) {
    if (!cert || !out_pin) return false;
    X509_PUBKEY *pubkey = X509_get_X509_PUBKEY(cert);
    if (!pubkey) return false;
    unsigned char *der = NULL;
    int der_len = i2d_X509_PUBKEY(pubkey, &der);
    if (der_len <= 0 || !der) return false;
    unsigned char digest[32];
    unsigned int dlen = 0u;
    int ok = EVP_Digest(der, (size_t)der_len, digest, &dlen, EVP_sha256(), NULL);
    OPENSSL_free(der);
    if (ok != 1 || dlen != 32u) return false;
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; ++i) {
        out_pin[i * 2u] = kHex[(digest[i] >> 4u) & 0x0Fu];
        out_pin[i * 2u + 1u] = kHex[digest[i] & 0x0Fu];
    }
    out_pin[64] = '\0';
    return true;
}

bool fc_macos_cert_der_spki_pin(const uint8_t *cert_der,
                                size_t cert_der_len,
                                char out_pin_hex[65]) {
    if (!cert_der || cert_der_len == 0u || !out_pin_hex) return false;
    out_pin_hex[0] = '\0';
    const unsigned char *p = (const unsigned char *)cert_der;
    X509 *cert = d2i_X509(NULL, &p, (long)cert_der_len);
    if (!cert) return false;
    bool ok = compute_x509_spki_hex(cert, out_pin_hex);
    X509_free(cert);
    return ok;
}

bool fc_macos_cert_der_matches_spki_pin(const uint8_t *cert_der,
                                        size_t cert_der_len,
                                        const char *expected_pin_hex) {
    if (!cert_der || cert_der_len == 0u || !expected_pin_hex) return false;
    char want[65];
    if (!normalize_pin_hex64(expected_pin_hex, want)) return false;
    char actual[65];
    if (!fc_macos_cert_der_spki_pin(cert_der, cert_der_len, actual)) return false;
    return constant_time_eq(actual, 64u, want, 64u);
}

bool fc_macos_pem_file_spki_pin(const char *cert_pem_path, char out_pin_hex[65]) {
    if (!cert_pem_path || !cert_pem_path[0] || !out_pin_hex) return false;
    out_pin_hex[0] = '\0';
    FILE *fp = std::fopen(cert_pem_path, "rb");
    if (!fp) return false;
    X509 *cert = PEM_read_X509(fp, NULL, NULL, NULL);
    std::fclose(fp);
    if (!cert) return false;
    bool ok = compute_x509_spki_hex(cert, out_pin_hex);
    X509_free(cert);
    return ok;
}

bool fc_macos_trust_spki_pin(SecTrustRef trust, char out_pin_hex[65]) {
    if (!trust || !out_pin_hex) return false;
    out_pin_hex[0] = '\0';
    CFArrayRef chain = SecTrustCopyCertificateChain(trust);
    if (!chain || CFArrayGetCount(chain) <= 0) {
        if (chain) CFRelease(chain);
        return false;
    }
    SecCertificateRef leaf = (SecCertificateRef)CFArrayGetValueAtIndex(chain, 0);
    if (!leaf) {
        CFRelease(chain);
        return false;
    }
    CFDataRef cert_data = SecCertificateCopyData(leaf);
    CFRelease(chain);
    if (!cert_data) return false;
    bool ok = fc_macos_cert_der_spki_pin(
        (const uint8_t *)CFDataGetBytePtr(cert_data),
        (size_t)CFDataGetLength(cert_data),
        out_pin_hex);
    CFRelease(cert_data);
    return ok;
}

bool fc_macos_trust_matches_spki_pin(SecTrustRef trust, const char *expected_pin_hex) {
    if (!trust || !expected_pin_hex || !expected_pin_hex[0]) return false;
    char want[65];
    if (!normalize_pin_hex64(expected_pin_hex, want)) return false;
    char actual[65];
    if (!fc_macos_trust_spki_pin(trust, actual)) return false;
    return constant_time_eq(actual, 64u, want, 64u);
}

/* =========================================================================
 * Pure Geometry And Cross-Platform Keyboard Helpers
 * ========================================================================= */

void fc_macos_viewer_compute_video_rect(double view_w,
                                        double view_h,
                                        uint16_t video_w,
                                        uint16_t video_h,
                                        double *out_x,
                                        double *out_y,
                                        double *out_w,
                                        double *out_h) {
    if (view_w <= 0.0 || view_h <= 0.0) {
        if (out_x) *out_x = 0.0;
        if (out_y) *out_y = 0.0;
        if (out_w) *out_w = 0.0;
        if (out_h) *out_h = 0.0;
        return;
    }
    double vw = (video_w > 0u) ? (double)video_w : view_w;
    double vh = (video_h > 0u) ? (double)video_h : view_h;
    double view_aspect = view_w / view_h;
    double vid_aspect = vw / vh;
    double rw = view_w;
    double rh = view_h;
    if (vid_aspect > view_aspect) {
        rh = view_w / vid_aspect;
    } else {
        rw = view_h * vid_aspect;
    }
    double rx = (view_w - rw) * 0.5;
    double ry = (view_h - rh) * 0.5;
    if (out_x) *out_x = rx;
    if (out_y) *out_y = ry;
    if (out_w) *out_w = rw;
    if (out_h) *out_h = rh;
}

bool fc_macos_viewer_map_point(double px,
                               double py_bottom_up,
                               double rx,
                               double ry,
                               double rw,
                               double rh,
                               int32_t *out_nx,
                               int32_t *out_ny) {
    if (rw <= 1.0 || rh <= 1.0) {
        if (out_nx) *out_nx = 0;
        if (out_ny) *out_ny = 0;
        return false;
    }
    bool inside = (px >= rx && px <= rx + rw && py_bottom_up >= ry && py_bottom_up <= ry + rh);
    double nx = (px - rx) / rw;
    double ny = 1.0 - ((py_bottom_up - ry) / rh);
    nx = std::max(0.0, std::min(nx, 1.0));
    ny = std::max(0.0, std::min(ny, 1.0));
    if (out_nx) *out_nx = (int32_t)std::llround(nx * 65535.0);
    if (out_ny) *out_ny = (int32_t)std::llround(ny * 65535.0);
    return inside;
}

void fc_macos_viewer_translate_key(uint16_t in_keycode,
                                   uint8_t in_modifiers,
                                   bool swap_cmd_ctrl,
                                   uint16_t *out_keycode,
                                   uint8_t *out_modifiers) {
    uint16_t kc = in_keycode;
    uint8_t mods = in_modifiers;
    if (swap_cmd_ctrl) {
        if (kc == (uint16_t)kVK_Command) {
            kc = (uint16_t)kVK_Control;
        } else if (kc == (uint16_t)kVK_RightCommand) {
            kc = (uint16_t)kVK_RightControl;
        } else if (kc == (uint16_t)kVK_Control) {
            kc = (uint16_t)kVK_Command;
        } else if (kc == (uint16_t)kVK_RightControl) {
            kc = (uint16_t)kVK_RightCommand;
        }
        bool has_cmd = (mods & MD_MOD_CMD) != 0u;
        bool has_ctrl = (mods & MD_MOD_CTRL) != 0u;
        mods &= (uint8_t)~(MD_MOD_CMD | MD_MOD_CTRL);
        if (has_cmd) mods |= MD_MOD_CTRL;
        if (has_ctrl) mods |= MD_MOD_CMD;
    }
    if (out_keycode) *out_keycode = kc;
    if (out_modifiers) *out_modifiers = mods;
}

static uint8_t ns_modifiers_to_md(NSEventModifierFlags flags) {
    uint8_t mods = 0u;
    if ((flags & NSEventModifierFlagShift) != 0u) mods |= MD_MOD_SHIFT;
    if ((flags & NSEventModifierFlagControl) != 0u) mods |= MD_MOD_CTRL;
    if ((flags & NSEventModifierFlagOption) != 0u) mods |= MD_MOD_OPT;
    if ((flags & NSEventModifierFlagCommand) != 0u) mods |= MD_MOD_CMD;
    if ((flags & NSEventModifierFlagFunction) != 0u) mods |= MD_MOD_FN;
    return mods;
}

static uint8_t cg_modifiers_to_md(CGEventFlags flags) {
    uint8_t mods = 0u;
    if ((flags & kCGEventFlagMaskShift) != 0u) mods |= MD_MOD_SHIFT;
    if ((flags & kCGEventFlagMaskControl) != 0u) mods |= MD_MOD_CTRL;
    if ((flags & kCGEventFlagMaskAlternate) != 0u) mods |= MD_MOD_OPT;
    if ((flags & kCGEventFlagMaskCommand) != 0u) mods |= MD_MOD_CMD;
    if ((flags & kCGEventFlagMaskSecondaryFn) != 0u) mods |= MD_MOD_FN;
    return mods;
}

/* =========================================================================
 * Pinned NSURLSession One-Shot HTTP Delegate
 * ========================================================================= */

@interface FcViewerPinDelegate : NSObject <NSURLSessionDelegate>
@property(nonatomic, copy) NSString *expectedPin;
@end

@implementation FcViewerPinDelegate
- (void)URLSession:(NSURLSession *)session
didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
 completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential * _Nullable))completionHandler {
    (void)session;
    if ([challenge.protectionSpace.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust]) {
        SecTrustRef trust = challenge.protectionSpace.serverTrust;
        if (self.expectedPin.length == 64 && trust != NULL) {
            if (fc_macos_trust_matches_spki_pin(trust, self.expectedPin.UTF8String)) {
                NSURLCredential *cred = [NSURLCredential credentialForTrust:trust];
                completionHandler(NSURLSessionAuthChallengeUseCredential, cred);
                return;
            }
            completionHandler(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
            return;
        }
    }
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
}
@end

/* =========================================================================
 * Annex-B To Zero-Copy CMSampleBuffer Converter
 * ========================================================================= */

class FcAnnexBConverter {
public:
    FcAnnexBConverter() = default;
    ~FcAnnexBConverter() { reset(); }

    void reset() {
        if (fmt_desc_) {
            CFRelease(fmt_desc_);
            fmt_desc_ = NULL;
        }
        vps_.clear();
        sps_.clear();
        pps_.clear();
        scratch_.clear();
        codec_ = (MdVideoCodec)0;
        width_ = 0u;
        height_ = 0u;
        pending_fmt_change_ = false;
        monotonic_pts_seq_ = 0u;
    }

    CMSampleBufferRef createSampleBuffer(const uint8_t *annexb,
                                         size_t len,
                                         uint64_t pts_us,
                                         MdVideoCodec codec,
                                         uint8_t flags,
                                         bool *out_is_keyframe,
                                         bool *out_format_changed,
                                         bool *out_is_config_only = NULL) {
        (void)pts_us;
        if (out_is_keyframe) *out_is_keyframe = false;
        if (out_format_changed) *out_format_changed = false;
        if (out_is_config_only) *out_is_config_only = false;
        if (!annexb || len < 5u) return NULL;
        if (codec != MD_CODEC_HEVC && codec != MD_CODEC_H264) return NULL;

        if (codec_ != codec) {
            reset();
            codec_ = codec;
        }

        bool params_changed = false;
        bool is_keyframe = ((flags & MD_VIDEO_FLAG_KEYFRAME) != 0u);
        bool has_vcl = false;
        scratch_.clear();
        scratch_.reserve(len + 64u);

        size_t sc_len = 0u;
        size_t pos = findStartCode(annexb, len, 0u, &sc_len);
        while (pos < len && sc_len > 0u) {
            size_t nalu_start = pos + sc_len;
            size_t next_sc_len = 0u;
            size_t next_pos = findStartCode(annexb, len, nalu_start, &next_sc_len);
            size_t nalu_len = (next_pos > nalu_start) ? (next_pos - nalu_start) : 0u;

            if (nalu_len > 0u) {
                const uint8_t *nalu = annexb + nalu_start;
                bool skip_nalu = false;
                if (codec == MD_CODEC_HEVC) {
                    uint8_t nt = (uint8_t)((nalu[0] >> 1u) & 0x3Fu);
                    if (nt == 32u) {
                        skip_nalu = true;
                        if (vps_.size() != nalu_len || std::memcmp(vps_.data(), nalu, nalu_len) != 0) {
                            vps_.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                    } else if (nt == 33u) {
                        skip_nalu = true;
                        if (sps_.size() != nalu_len || std::memcmp(sps_.data(), nalu, nalu_len) != 0) {
                            sps_.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                    } else if (nt == 34u) {
                        skip_nalu = true;
                        if (pps_.size() != nalu_len || std::memcmp(pps_.data(), nalu, nalu_len) != 0) {
                            pps_.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                    } else if (nt == 35u) {
                        skip_nalu = true; /* AUD */
                    } else if (nt <= 31u) {
                        has_vcl = true;
                        if (nt >= 16u && nt <= 21u) {
                            is_keyframe = true;
                        }
                    }
                } else {
                    uint8_t nt = (uint8_t)(nalu[0] & 0x1Fu);
                    if (nt == 7u) {
                        skip_nalu = true;
                        if (sps_.size() != nalu_len || std::memcmp(sps_.data(), nalu, nalu_len) != 0) {
                            sps_.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                    } else if (nt == 8u) {
                        skip_nalu = true;
                        if (pps_.size() != nalu_len || std::memcmp(pps_.data(), nalu, nalu_len) != 0) {
                            pps_.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                    } else if (nt == 9u) {
                        skip_nalu = true; /* AUD */
                    } else if (nt >= 1u && nt <= 5u) {
                        has_vcl = true;
                        if (nt == 5u) {
                            is_keyframe = true;
                        }
                    }
                }

                if (!skip_nalu) {
                    uint32_t be = (uint32_t)nalu_len;
                    scratch_.push_back((uint8_t)((be >> 24u) & 0xFFu));
                    scratch_.push_back((uint8_t)((be >> 16u) & 0xFFu));
                    scratch_.push_back((uint8_t)((be >> 8u) & 0xFFu));
                    scratch_.push_back((uint8_t)(be & 0xFFu));
                    scratch_.insert(scratch_.end(), nalu, nalu + nalu_len);
                }
            }
            pos = next_pos;
            sc_len = next_sc_len;
        }

        if (params_changed || !fmt_desc_) {
            if (!rebuildFormatDesc()) {
                if (!has_vcl && out_is_config_only) {
                    *out_is_config_only = true;
                }
                return NULL;
            }
            pending_fmt_change_ = true;
        }
        if (!has_vcl || !fmt_desc_ || scratch_.empty()) {
            /* Standalone SPS/PPS/VPS config packet or SEI-only non-VCL packet:
             * never enqueue non-VCL sample buffers into AVSampleBufferVideoRenderer. */
            if (!has_vcl && out_is_config_only) {
                *out_is_config_only = true;
            }
            return NULL;
        }
        if (out_format_changed) {
            *out_format_changed = pending_fmt_change_;
        }
        pending_fmt_change_ = false;

        CMBlockBufferRef block = NULL;
        OSStatus err = CMBlockBufferCreateWithMemoryBlock(
            kCFAllocatorDefault, NULL, scratch_.size(), kCFAllocatorDefault,
            NULL, 0, scratch_.size(), 0, &block);
        if (err != kCMBlockBufferNoErr || !block) {
            return NULL;
        }
        err = CMBlockBufferReplaceDataBytes(scratch_.data(), block, 0, scratch_.size());
        if (err != kCMBlockBufferNoErr) {
            CFRelease(block);
            return NULL;
        }

        /* Strictly monotonic local PTS paired with DisplayImmediately prevents AVSampleBufferVideoRenderer
         * backpressure stalls at 120 fps if the host resets encoder timestamps on rotation or reconfig. */
        CMSampleTimingInfo timing;
        timing.duration = kCMTimeInvalid;
        timing.presentationTimeStamp = CMTimeMake((int64_t)(++monotonic_pts_seq_), 1000000);
        timing.decodeTimeStamp = kCMTimeInvalid;

        size_t sample_size = scratch_.size();
        CMSampleBufferRef sb = NULL;
        err = CMSampleBufferCreateReady(kCFAllocatorDefault,
                                        block,
                                        fmt_desc_,
                                        1,
                                        1,
                                        &timing,
                                        1,
                                        &sample_size,
                                        &sb);
        CFRelease(block);
        if (err != noErr || !sb) {
            return NULL;
        }

        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sb, true);
        if (attachments && CFArrayGetCount(attachments) > 0) {
            CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
            if (dict) {
                CFDictionarySetValue(dict, kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
                if (!is_keyframe) {
                    CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
                }
            }
        }
        if (out_is_keyframe) *out_is_keyframe = is_keyframe;
        return sb;
    }

    uint16_t width() const { return width_; }
    uint16_t height() const { return height_; }

private:
    static size_t findStartCode(const uint8_t *data, size_t len, size_t from, size_t *out_sc) {
        for (size_t i = from; i + 3u <= len; ++i) {
            if (data[i] == 0x00u && data[i + 1u] == 0x00u) {
                if (data[i + 2u] == 0x01u) {
                    *out_sc = 3u;
                    return i;
                }
                if (i + 4u <= len && data[i + 2u] == 0x00u && data[i + 3u] == 0x01u) {
                    *out_sc = 4u;
                    return i;
                }
            }
        }
        *out_sc = 0u;
        return len;
    }

    bool rebuildFormatDesc() {
        if (fmt_desc_) {
            CFRelease(fmt_desc_);
            fmt_desc_ = NULL;
        }
        OSStatus err = -1;
        if (codec_ == MD_CODEC_HEVC) {
            if (vps_.empty() || sps_.empty() || pps_.empty()) return false;
            const uint8_t *ptrs[3] = {vps_.data(), sps_.data(), pps_.data()};
            size_t sizes[3] = {vps_.size(), sps_.size(), pps_.size()};
            err = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                kCFAllocatorDefault, 3, ptrs, sizes, 4, NULL, &fmt_desc_);
        } else if (codec_ == MD_CODEC_H264) {
            if (sps_.empty() || pps_.empty()) return false;
            const uint8_t *ptrs[2] = {sps_.data(), pps_.data()};
            size_t sizes[2] = {sps_.size(), pps_.size()};
            err = CMVideoFormatDescriptionCreateFromH264ParameterSets(
                kCFAllocatorDefault, 2, ptrs, sizes, 4, &fmt_desc_);
        }
        if (err != noErr || !fmt_desc_) {
            fmt_desc_ = NULL;
            return false;
        }
        CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt_desc_);
        width_ = (dims.width > 0 && dims.width <= 65535) ? (uint16_t)dims.width : 0u;
        height_ = (dims.height > 0 && dims.height <= 65535) ? (uint16_t)dims.height : 0u;
        return true;
    }

    MdVideoCodec codec_ = (MdVideoCodec)0;
    CMVideoFormatDescriptionRef fmt_desc_ = NULL;
    uint16_t width_ = 0u;
    uint16_t height_ = 0u;
    bool pending_fmt_change_ = false;
    uint64_t monotonic_pts_seq_ = 0u;
    std::vector<uint8_t> vps_;
    std::vector<uint8_t> sps_;
    std::vector<uint8_t> pps_;
    std::vector<uint8_t> scratch_;
};

/* =========================================================================
 * UI-Independent Viewer Session Core (Bootstrap + md_transport_client)
 * ========================================================================= */

static bool is_tailscale_ip_str(const char *host) {
    if (!host || !host[0]) return false;
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        uint32_t ip = ntohl(v4.s_addr);
        /* 100.64.0.0/10 CGNAT Tailscale range */
        return (ip & 0xFFC00000u) == 0x64400000u;
    }
    return std::strstr(host, ".ts.net") != NULL;
}

static bool is_loopback_host_str(const char *host) {
    if (!host || !host[0]) return false;
    if (std::strcmp(host, "localhost") == 0 || std::strcmp(host, "::1") == 0) return true;
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        return (ntohl(v4.s_addr) & 0xFF000000u) == 0x7F000000u;
    }
    return false;
}

static bool resolve_host_to_ip(const char *host,
                               bool allow_dns,
                               char out_ip[MD_MAX_HOST_LEN]) {
    if (!host || !host[0] || !out_ip) return false;
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        std::snprintf(out_ip, MD_MAX_HOST_LEN, "%s", host);
        return true;
    }
    if (!allow_dns) {
        return false;
    }
    struct addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        return false;
    }
    bool ok = false;
    for (struct addrinfo *it = res; it != NULL; it = it->ai_next) {
        if (it->ai_family == AF_INET) {
            const struct sockaddr_in *sin = (const struct sockaddr_in *)it->ai_addr;
            if (inet_ntop(AF_INET, &sin->sin_addr, out_ip, MD_MAX_HOST_LEN) != NULL) {
                ok = true;
                break;
            }
        }
    }
    freeaddrinfo(res);
    return ok;
}

static void append_unique_endpoint(MdEndpoint *paths,
                                   size_t *count,
                                   const char *host,
                                   uint16_t port,
                                   MdPathKind kind,
                                   bool allow_loopback,
                                   bool allow_dns) {
    if (!paths || !count || *count >= MD_MAX_PATHS || !host || !host[0] || port == 0u) return;
    char resolved[MD_MAX_HOST_LEN];
    if (!resolve_host_to_ip(host, allow_dns, resolved)) return;
    if (!allow_loopback && is_loopback_host_str(resolved)) return;
    for (size_t i = 0u; i < *count; ++i) {
        if (paths[i].port == port && std::strcmp(paths[i].host, resolved) == 0) {
            return;
        }
    }
    std::snprintf(paths[*count].host, sizeof(paths[*count].host), "%s", resolved);
    paths[*count].port = port;
    paths[*count].kind = kind;
    (*count)++;
}

static bool ensure_dir_0700(const char *path) {
    if (!path || !path[0]) return false;
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return true;
    return mkdir(path, 0700) == 0 || errno == EEXIST;
}

struct FcMacViewerSession {
    FcMacViewerConfig cfg;
    FcMacViewerCallbacks cbs;
    MdIdentity client_id;
    pthread_mutex_t mu;
    MdTransport *transport;
    void *latency_token;
    std::atomic<bool> stopping;
    std::atomic<bool> connected;
    std::atomic<uint64_t> frames_rx;
    std::atomic<uint64_t> fps_window_start_us;
    std::atomic<uint32_t> fps_window_frames;
    std::atomic<uint32_t> client_fps_x10;
    char host_platform[32];
    char host_name[128];
    uint16_t host_max_fps;
    char device_name[MD_MAX_NAME_LEN];
};

static void viewer_on_video_frame(void *user_ctx,
                                  const uint8_t *frame_data,
                                  size_t frame_len,
                                  uint32_t frame_id,
                                  uint64_t pts_us,
                                  MdVideoCodec codec,
                                  uint16_t width,
                                  uint16_t height,
                                  uint8_t flags) {
    FcMacViewerSession *s = (FcMacViewerSession *)user_ctx;
    if (!s || s->stopping.load(std::memory_order_acquire)) return;

    s->frames_rx.fetch_add(1u, std::memory_order_relaxed);
    uint64_t now_us = md_now_us();
    uint64_t win_start = s->fps_window_start_us.load(std::memory_order_relaxed);
    if (win_start == 0u) {
        s->fps_window_start_us.store(now_us, std::memory_order_relaxed);
        s->fps_window_frames.store(1u, std::memory_order_relaxed);
    } else {
        uint32_t n = s->fps_window_frames.fetch_add(1u, std::memory_order_relaxed) + 1u;
        uint64_t dt = (now_us > win_start) ? (now_us - win_start) : 0u;
        if (dt >= 500000u) {
            uint32_t fps_x10 = (uint32_t)((uint64_t)n * 10000000ULL / dt);
            s->client_fps_x10.store(fps_x10, std::memory_order_relaxed);
            s->fps_window_start_us.store(now_us, std::memory_order_relaxed);
            s->fps_window_frames.store(0u, std::memory_order_relaxed);
        }
    }

    if (s->cbs.on_frame) {
        s->cbs.on_frame(s->cbs.user_ctx, frame_data, frame_len, frame_id, pts_us, codec, width, height, flags);
    }
}

static void viewer_on_cursor_pos(void *user_ctx,
                                 uint16_t nx,
                                 uint16_t ny,
                                 uint16_t dw,
                                 uint16_t dh);
static void viewer_on_audio_frame(void *user_ctx,
                                  const uint8_t *audio_data,
                                  size_t audio_len,
                                  uint32_t seq,
                                  uint64_t pts_us,
                                  uint32_t sample_rate,
                                  uint8_t channels,
                                  uint8_t format,
                                  uint16_t frame_samples) {
    FcMacViewerSession *s = (FcMacViewerSession *)user_ctx;
    if (!s || s->stopping.load(std::memory_order_acquire)) return;
    if (s->cbs.on_audio) {
        s->cbs.on_audio(s->cbs.user_ctx, audio_data, audio_len, seq, pts_us,
                        sample_rate, channels, format, frame_samples);
    }
}

static void viewer_on_ctrl_msg(void *user_ctx,
                               MdCtrlKind kind,
                               const uint8_t *payload,
                               size_t payload_len) {
    FcMacViewerSession *s = (FcMacViewerSession *)user_ctx;
    if (!s || s->stopping.load(std::memory_order_acquire)) return;
    if (kind == MD_CTRL_CLIPBOARD_TEXT && payload && payload_len > 0u && s->cbs.on_clipboard) {
        s->cbs.on_clipboard(s->cbs.user_ctx, (const char *)payload, payload_len);
    } else if (kind == MD_CTRL_CURSOR_SHAPE && payload && payload_len >= 14u && s->cbs.on_cursor_shape) {
        bool visible = (payload[0] != 0u);
        uint8_t fmt = payload[1];
        uint16_t w = (uint16_t)payload[2] | ((uint16_t)payload[3] << 8u);
        uint16_t h = (uint16_t)payload[4] | ((uint16_t)payload[5] << 8u);
        uint16_t hx = (uint16_t)payload[6] | ((uint16_t)payload[7] << 8u);
        uint16_t hy = (uint16_t)payload[8] | ((uint16_t)payload[9] << 8u);
        uint32_t sid = (uint32_t)payload[10] | ((uint32_t)payload[11] << 8u) |
                       ((uint32_t)payload[12] << 16u) | ((uint32_t)payload[13] << 24u);
        const uint8_t *bgra = NULL;
        size_t bgra_len = 0u;
        if (visible && fmt == 1u && w > 0u && h > 0u && w <= 128u && h <= 128u) {
            size_t expected = (size_t)w * (size_t)h * 4u;
            if (payload_len >= 14u + expected) {
                bgra = payload + 14u;
                bgra_len = expected;
            }
        }
        s->cbs.on_cursor_shape(s->cbs.user_ctx, visible, fmt, w, h, hx, hy, sid, bgra, bgra_len);
    } else if (kind == MD_CTRL_ANDROID_STATE && payload && payload_len >= MD_ANDROID_STATE_WIRE_LEN &&
               s->cbs.on_android_state) {
        MdAndroidStateMsg astate;
        if (md_input_decode_android_state(payload, payload_len, &astate) == MD_OK) {
            s->cbs.on_android_state(s->cbs.user_ctx,
                                    astate.screen_off != 0u,
                                    astate.capture_mode,
                                    astate.locked != 0u);
        }
    }
}

static void viewer_on_session_state(void *user_ctx,
                                    MdSessionState state,
                                    const MdTelemetrySnapshot *telemetry) {
    (void)telemetry;
    FcMacViewerSession *s = (FcMacViewerSession *)user_ctx;
    if (!s || s->stopping.load(std::memory_order_acquire)) return;

    const char *phase = "connecting";
    if (state == MD_STATE_CONNECTED) {
        s->connected.store(true, std::memory_order_release);
        phase = "connected";
    } else if (state == MD_STATE_RESUMING) {
        s->connected.store(false, std::memory_order_release);
        phase = "reconnecting";
    } else if (state == MD_STATE_DISCONNECTED || state == MD_STATE_IDLE) {
        s->connected.store(false, std::memory_order_release);
        phase = "disconnected";
    }

    char plat[32];
    char hname[128];
    pthread_mutex_lock(&s->mu);
    std::snprintf(plat, sizeof(plat), "%s", s->host_platform);
    std::snprintf(hname, sizeof(hname), "%s", s->host_name);
    pthread_mutex_unlock(&s->mu);

    if (s->cbs.on_state) {
        s->cbs.on_state(s->cbs.user_ctx, phase, plat, hname, NULL);
    }
}

static void viewer_on_cursor_pos(void *user_ctx,
                                 uint16_t norm_x,
                                 uint16_t norm_y,
                                 uint16_t disp_w,
                                 uint16_t disp_h) {
    FcMacViewerSession *s = (FcMacViewerSession *)user_ctx;
    if (!s || s->stopping.load(std::memory_order_acquire)) return;
    if (s->cbs.on_cursor) {
        s->cbs.on_cursor(s->cbs.user_ctx, norm_x, norm_y, disp_w, disp_h);
    }
}

MdStatus fc_mac_viewer_session_create(const FcMacViewerConfig *cfg,
                                      const FcMacViewerCallbacks *cbs,
                                      FcMacViewerSession **out_sess) {
    if (!cfg || !out_sess || !cfg->base_url[0] || !cfg->token[0]) {
        return MD_ERR_INVALID_ARG;
    }
    *out_sess = NULL;

    FcMacViewerSession *s = new FcMacViewerSession();
    std::memset(&s->cfg, 0, sizeof(s->cfg));
    std::memset(&s->cbs, 0, sizeof(s->cbs));
    std::memset(&s->client_id, 0, sizeof(s->client_id));
    s->cfg = *cfg;
    if (cbs) s->cbs = *cbs;
    if (s->cfg.target_fps == 0u) s->cfg.target_fps = 120u;
    if (s->cfg.max_bitrate_kbps == 0u) s->cfg.max_bitrate_kbps = 65000u;
    if (s->cfg.codec != MD_CODEC_H264 && s->cfg.codec != MD_CODEC_HEVC) {
        s->cfg.codec = MD_CODEC_HEVC;
    }

    pthread_mutex_init(&s->mu, NULL);
    s->transport = NULL;
    s->latency_token = NULL;
    s->stopping.store(false, std::memory_order_relaxed);
    s->connected.store(false, std::memory_order_relaxed);
    s->frames_rx.store(0u, std::memory_order_relaxed);
    s->fps_window_start_us.store(0u, std::memory_order_relaxed);
    s->fps_window_frames.store(0u, std::memory_order_relaxed);
    s->client_fps_x10.store(0u, std::memory_order_relaxed);
    std::snprintf(s->host_platform, sizeof(s->host_platform), "%s",
                  cfg->host_platform[0] ? cfg->host_platform : "darwin");
    std::snprintf(s->host_name, sizeof(s->host_name), "%s",
                  cfg->host_name[0] ? cfg->host_name : "Computer");
    s->host_max_fps = 120u;

    @autoreleasepool {
        NSString *localName = [[NSHost currentHost] localizedName];
        if (localName.length > 0) {
            std::snprintf(s->device_name, sizeof(s->device_name), "%s", localName.UTF8String);
        } else {
            std::snprintf(s->device_name, sizeof(s->device_name), "Mac");
        }
    }

    char data_dir[512];
    if (cfg->data_dir[0]) {
        std::snprintf(data_dir, sizeof(data_dir), "%s", cfg->data_dir);
    } else {
        const char *home = std::getenv("HOME");
        std::snprintf(data_dir, sizeof(data_dir), "%s/.fastcontrol", (home && home[0]) ? home : "/tmp");
    }
    (void)ensure_dir_0700(data_dir);

    char id_path[560];
    std::snprintf(id_path, sizeof(id_path), "%s/mac_client_identity.bin", data_dir);
    MdStatus id_st = md_identity_load_or_create(id_path, &s->client_id);
    if (id_st != MD_OK) {
        pthread_mutex_destroy(&s->mu);
        delete s;
        return id_st;
    }

    *out_sess = s;
    return MD_OK;
}

static bool sync_pinned_http_request(const char *url_str,
                                     const char *method,
                                     const char *bearer_token,
                                     const char *tls_pin,
                                     const uint8_t *body,
                                     size_t body_len,
                                     double timeout_s,
                                     int *out_status,
                                     std::string *out_body,
                                     std::string *out_error) {
    if (out_status) *out_status = 0;
    if (out_body) out_body->clear();
    if (out_error) out_error->clear();

    @autoreleasepool {
        NSURL *url = [NSURL URLWithString:[NSString stringWithUTF8String:url_str]];
        if (!url) {
            if (out_error) *out_error = "Invalid Host URL";
            return false;
        }
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url
                                                           cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                       timeoutInterval:timeout_s];
        req.HTTPMethod = [NSString stringWithUTF8String:method];
        if (bearer_token && bearer_token[0]) {
            [req setValue:[NSString stringWithFormat:@"Bearer %s", bearer_token]
       forHTTPHeaderField:@"Authorization"];
        }
        if (body && body_len > 0u) {
            [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
            req.HTTPBody = [NSData dataWithBytes:body length:body_len];
        }

        NSURLSessionConfiguration *scfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        scfg.timeoutIntervalForRequest = timeout_s;
        scfg.timeoutIntervalForResource = timeout_s;
        scfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;

        FcViewerPinDelegate *del = [[FcViewerPinDelegate alloc] init];
        if (tls_pin && std::strlen(tls_pin) == 64u) {
            del.expectedPin = [NSString stringWithUTF8String:tls_pin];
        }
        NSURLSession *session = [NSURLSession sessionWithConfiguration:scfg
                                                              delegate:del
                                                         delegateQueue:nil];

        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block NSInteger status_code = 0;
        __block NSData *resp_data = nil;
        __block NSError *req_err = nil;

        NSURLSessionDataTask *task =
            [session dataTaskWithRequest:req
                       completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                           if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                               status_code = ((NSHTTPURLResponse *)response).statusCode;
                           }
                           resp_data = data;
                           req_err = error;
                           dispatch_semaphore_signal(sem);
                       }];
        [task resume];
        [session finishTasksAndInvalidate];

        dispatch_time_t wait_until = dispatch_time(DISPATCH_TIME_NOW,
                                                   (int64_t)((timeout_s + 1.0) * (double)NSEC_PER_SEC));
        if (dispatch_semaphore_wait(sem, wait_until) != 0) {
            [task cancel];
            if (out_error) *out_error = "Connection Timed Out";
            return false;
        }

        if (req_err != nil) {
            if (out_error) {
                NSString *desc = req_err.localizedDescription ?: @"Network Request Failed";
                *out_error = desc.UTF8String;
            }
            return false;
        }
        if (out_status) *out_status = (int)status_code;
        if (out_body && resp_data.length > 0) {
            out_body->assign((const char *)resp_data.bytes, resp_data.length);
        }
        return true;
    }
}

MdStatus fc_mac_viewer_session_connect(FcMacViewerSession *sess) {
    if (!sess) return MD_ERR_INVALID_ARG;
    if (sess->stopping.load(std::memory_order_acquire)) return MD_ERR_INVALID_ARG;

    char cx_b64[64];
    char ced_b64[64];
    if (md_b64url_encode(sess->client_id.x25519_pk, MD_KEY_LEN, cx_b64, sizeof(cx_b64)) != MD_OK ||
        md_b64url_encode(sess->client_id.ed25519_pk, MD_ED25519_PK_LEN, ced_b64, sizeof(ced_b64)) != MD_OK) {
        return MD_ERR_CRYPTO;
    }

    yyjson_mut_doc *bdoc = yyjson_mut_doc_new(NULL);
    if (!bdoc) return MD_ERR_NOMEM;
    yyjson_mut_val *broot = yyjson_mut_obj(bdoc);
    yyjson_mut_doc_set_root(bdoc, broot);
    yyjson_mut_obj_add_strcpy(bdoc, broot, "clientX25519Pk", cx_b64);
    yyjson_mut_obj_add_strcpy(bdoc, broot, "clientEd25519Pk", ced_b64);
    yyjson_mut_obj_add_strcpy(bdoc, broot, "deviceName", sess->device_name);
    size_t body_len = 0u;
    char *body_json = yyjson_mut_to_str(bdoc, &body_len);
    yyjson_mut_doc_free(bdoc);
    if (!body_json) return MD_ERR_NOMEM;

    char boot_url[320];
    std::string base_clean(sess->cfg.base_url);
    while (!base_clean.empty() && base_clean.back() == '/') {
        base_clean.pop_back();
    }
    std::snprintf(boot_url, sizeof(boot_url), "%s/api/screen/bootstrap", base_clean.c_str());

    int http_status = 0;
    std::string resp_body;
    std::string http_err;
    bool ok = sync_pinned_http_request(boot_url,
                                       "POST",
                                       sess->cfg.token,
                                       sess->cfg.tls_pin,
                                       (const uint8_t *)body_json,
                                       body_len,
                                       8.0,
                                       &http_status,
                                       &resp_body,
                                       &http_err);
    std::free(body_json);

    if (!ok || http_status != 200 || resp_body.empty()) {
        std::string msg = !http_err.empty() ? http_err :
                          (http_status == 401 ? "Pairing Token Rejected" :
                           http_status == 503 ? "Screen Streaming Unavailable On This Host" :
                           "Could Not Bootstrap Live Screen");
        if (sess->cbs.on_state) {
            sess->cbs.on_state(sess->cbs.user_ctx, "failed", sess->host_platform, sess->host_name, msg.c_str());
        }
        return (http_status == 401) ? MD_ERR_AUTH : MD_ERR_IO;
    }

    yyjson_doc *rdoc = yyjson_read(resp_body.data(), resp_body.size(), 0);
    if (!rdoc) {
        if (sess->cbs.on_state) {
            sess->cbs.on_state(sess->cbs.user_ctx, "failed", sess->host_platform, sess->host_name, "Invalid Bootstrap Response");
        }
        return MD_ERR_PROTOCOL;
    }
    yyjson_val *rroot = yyjson_doc_get_root(rdoc);
    if (!rroot || !yyjson_is_obj(rroot)) {
        yyjson_doc_free(rdoc);
        return MD_ERR_PROTOCOL;
    }

    yyjson_val *v_avail = yyjson_obj_get(rroot, "available");
    if (!v_avail || !yyjson_get_bool(v_avail)) {
        yyjson_val *v_err = yyjson_obj_get(rroot, "error");
        const char *emsg = (v_err && yyjson_is_str(v_err)) ? yyjson_get_str(v_err) : "Live Screen Unavailable";
        if (sess->cbs.on_state) {
            sess->cbs.on_state(sess->cbs.user_ctx, "failed", sess->host_platform, sess->host_name, emsg);
        }
        yyjson_doc_free(rdoc);
        return MD_ERR_UNSUPPORTED;
    }

    yyjson_val *v_port = yyjson_obj_get(rroot, "udpPort");
    yyjson_val *v_hx = yyjson_obj_get(rroot, "hostX25519Pk");
    yyjson_val *v_plat = yyjson_obj_get(rroot, "platform");
    yyjson_val *v_hname = yyjson_obj_get(rroot, "hostName");
    yyjson_val *v_seq = yyjson_obj_get(rroot, "handshakeSeqFloor");
    yyjson_val *v_mfps = yyjson_obj_get(rroot, "maxFps");
    yyjson_val *v_eps = yyjson_obj_get(rroot, "endpoints");

    uint16_t udp_port = (v_port && yyjson_is_uint(v_port)) ? (uint16_t)yyjson_get_uint(v_port) : MD_DEFAULT_PORT;
    if (!v_hx || !yyjson_is_str(v_hx)) {
        yyjson_doc_free(rdoc);
        return MD_ERR_PROTOCOL;
    }

    uint8_t host_x25519_pk[MD_KEY_LEN];
    size_t hx_len = 0u;
    if (md_b64url_decode(yyjson_get_str(v_hx), host_x25519_pk, sizeof(host_x25519_pk), &hx_len) != MD_OK ||
        hx_len != MD_KEY_LEN) {
        yyjson_doc_free(rdoc);
        return MD_ERR_PROTOCOL;
    }

    uint64_t seq_floor = (v_seq && yyjson_is_uint(v_seq)) ? yyjson_get_uint(v_seq) : 0u;
    uint16_t max_fps = (v_mfps && yyjson_is_uint(v_mfps)) ? (uint16_t)yyjson_get_uint(v_mfps) : 120u;
    if (max_fps < 30u || max_fps > 240u) max_fps = 120u;

    pthread_mutex_lock(&sess->mu);
    if (v_plat && yyjson_is_str(v_plat) && yyjson_get_str(v_plat)[0]) {
        std::snprintf(sess->host_platform, sizeof(sess->host_platform), "%s", yyjson_get_str(v_plat));
    }
    if (v_hname && yyjson_is_str(v_hname) && yyjson_get_str(v_hname)[0]) {
        std::snprintf(sess->host_name, sizeof(sess->host_name), "%s", yyjson_get_str(v_hname));
    }
    sess->host_max_fps = max_fps;
    pthread_mutex_unlock(&sess->mu);

    /* Build prioritized, deduplicated parallel UDP endpoints:
     * First pass collects literal numeric IPv4 addresses with zero blocking DNS;
     * second pass only falls back to getaddrinfo() if zero literal IPs exist,
     * eliminating 1-5 s .local / .ts.net DNS stalls before UDP connect starts. */
    MdEndpoint paths[MD_MAX_PATHS];
    size_t path_count = 0u;
    bool base_is_loopback = false;
    std::string base_host_str;
    std::string base_scheme_str = "https";
    uint16_t base_http_port = 8787u;
    @autoreleasepool {
        NSURL *bu = [NSURL URLWithString:[NSString stringWithUTF8String:base_clean.c_str()]];
        NSString *bhost = bu.host;
        if (bhost.length > 0) {
            base_host_str = bhost.UTF8String;
            base_is_loopback = is_loopback_host_str(base_host_str.c_str());
        }
        if (bu.scheme.length > 0) {
            base_scheme_str = bu.scheme.lowercaseString.UTF8String;
        }
        if (bu.port != nil && bu.port.intValue > 0 && bu.port.intValue <= 65535) {
            base_http_port = (uint16_t)bu.port.intValue;
        } else {
            base_http_port = (base_scheme_str == "http") ? 80u : 443u;
        }
    }

    /* Record any Tailscale IPv4 endpoints advertised by the host so paired Macs auto-persist
     * off-LAN Tailscale failover URLs into server.alts and SPKI pin index. Strictly require
     * literal CGNAT 100.64.0.0/10 IPv4 and HTTPS scheme parity when TLS pinning is active. */
    std::vector<std::string> discovered_ts_urls;
    bool pin_requires_https = (sess->cfg.tls_pin[0] != '\0');
    if (v_eps && yyjson_is_arr(v_eps) && sess->cfg.server_id[0] != '\0' &&
        (!pin_requires_https || base_scheme_str == "https")) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *item = NULL;
        yyjson_arr_foreach(v_eps, idx, max_i, item) {
            if (!yyjson_is_obj(item)) continue;
            yyjson_val *vh = yyjson_obj_get(item, "host");
            if (!vh || !yyjson_is_str(vh)) continue;
            const char *hstr = yyjson_get_str(vh);
            struct in_addr ts_v4;
            if (inet_pton(AF_INET, hstr, &ts_v4) == 1 && is_tailscale_ip_str(hstr)) {
                char ubuf[128];
                std::snprintf(ubuf, sizeof(ubuf), "%s://%s:%u",
                              base_scheme_str.c_str(), hstr, (unsigned)base_http_port);
                std::string ustr(ubuf);
                if (std::find(discovered_ts_urls.begin(), discovered_ts_urls.end(), ustr) ==
                    discovered_ts_urls.end()) {
                    discovered_ts_urls.push_back(ustr);
                }
            }
        }
    }
    if (!discovered_ts_urls.empty()) {
        @autoreleasepool {
            NSString *sid = [NSString stringWithUTF8String:sess->cfg.server_id];
            NSMutableArray<NSString *> *urlArr = [NSMutableArray arrayWithCapacity:discovered_ts_urls.size()];
            for (const std::string &u : discovered_ts_urls) {
                [urlArr addObject:[NSString stringWithUTF8String:u.c_str()]];
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                [[NSNotificationCenter defaultCenter]
                    postNotificationName:@"FcViewerDiscoveredEndpointNotification"
                                  object:nil
                                userInfo:@{ @"serverId" : sid, @"urls" : urlArr }];
            });
        }
    }

    auto collect_endpoints = [&](bool allow_dns) {
        if (!base_host_str.empty()) {
            MdPathKind bk = is_tailscale_ip_str(base_host_str.c_str()) ? MD_PATH_TAILSCALE : MD_PATH_LAN;
            append_unique_endpoint(paths, &path_count, base_host_str.c_str(), udp_port,
                                   bk, base_is_loopback, allow_dns);
        }
        if (v_eps && yyjson_is_arr(v_eps)) {
            size_t idx = 0u, max_i = 0u;
            yyjson_val *item = NULL;
            /* Pass 1: LAN endpoints */
            yyjson_arr_foreach(v_eps, idx, max_i, item) {
                if (!yyjson_is_obj(item)) continue;
                yyjson_val *vh = yyjson_obj_get(item, "host");
                yyjson_val *vp = yyjson_obj_get(item, "port");
                yyjson_val *vk = yyjson_obj_get(item, "kind");
                if (!vh || !yyjson_is_str(vh)) continue;
                uint16_t ep_port = (vp && yyjson_is_uint(vp)) ? (uint16_t)yyjson_get_uint(vp) : udp_port;
                const char *kstr = (vk && yyjson_is_str(vk)) ? yyjson_get_str(vk) : "lan";
                if (std::strcmp(kstr, "tailscale") != 0 && !is_tailscale_ip_str(yyjson_get_str(vh))) {
                    append_unique_endpoint(paths, &path_count, yyjson_get_str(vh), ep_port,
                                           MD_PATH_LAN, base_is_loopback, allow_dns);
                }
            }
            /* Pass 2: Tailscale endpoints */
            yyjson_arr_foreach(v_eps, idx, max_i, item) {
                if (!yyjson_is_obj(item)) continue;
                yyjson_val *vh = yyjson_obj_get(item, "host");
                yyjson_val *vp = yyjson_obj_get(item, "port");
                yyjson_val *vk = yyjson_obj_get(item, "kind");
                if (!vh || !yyjson_is_str(vh)) continue;
                uint16_t ep_port = (vp && yyjson_is_uint(vp)) ? (uint16_t)yyjson_get_uint(vp) : udp_port;
                const char *kstr = (vk && yyjson_is_str(vk)) ? yyjson_get_str(vk) : "lan";
                if (std::strcmp(kstr, "tailscale") == 0 || is_tailscale_ip_str(yyjson_get_str(vh))) {
                    append_unique_endpoint(paths, &path_count, yyjson_get_str(vh), ep_port,
                                           MD_PATH_TAILSCALE, base_is_loopback, allow_dns);
                }
            }
        }
    };
    collect_endpoints(false);
    if (path_count == 0u) {
        collect_endpoints(true);
    }
    yyjson_doc_free(rdoc);

    if (path_count == 0u) {
        if (sess->cbs.on_state) {
            sess->cbs.on_state(sess->cbs.user_ctx, "failed", sess->host_platform, sess->host_name, "No Reachable UDP Endpoints");
        }
        return MD_ERR_SOCKET;
    }

    if (sess->stopping.load(std::memory_order_acquire)) {
        return MD_ERR_INVALID_ARG;
    }

    MdClientTransportConfig tcfg;
    std::memset(&tcfg, 0, sizeof(tcfg));
    tcfg.client_identity = &sess->client_id;
    std::memcpy(tcfg.host_x25519_pk, host_x25519_pk, MD_KEY_LEN);
    std::snprintf(tcfg.device_name, sizeof(tcfg.device_name), "%s", sess->device_name);
    tcfg.path_count = path_count;
    for (size_t i = 0u; i < path_count; ++i) {
        tcfg.paths[i] = paths[i];
    }
    FcMacViewerConfig cfg_snap;
    bool is_android_host = false;
    pthread_mutex_lock(&sess->mu);
    cfg_snap = sess->cfg;
    is_android_host = (strcasecmp(sess->host_platform, "android") == 0);
    pthread_mutex_unlock(&sess->mu);

    tcfg.initial_stream.target_width = cfg_snap.target_width;
    tcfg.initial_stream.target_height = cfg_snap.target_height;
    tcfg.initial_stream.target_fps = std::min(cfg_snap.target_fps, max_fps);
    tcfg.initial_stream.max_bitrate_kbps = cfg_snap.max_bitrate_kbps;
    tcfg.initial_stream.codec = cfg_snap.codec;
    tcfg.initial_stream.preset = cfg_snap.preset;
    uint8_t sflags = MD_STREAM_FLAG_HIDPI;
    if (!is_android_host) {
        sflags |= MD_STREAM_FLAG_CLIENT_CURSOR;
        if (cfg_snap.codec == MD_CODEC_HEVC && cfg_snap.preset == MD_QUALITY_CRISP_TEXT) {
            sflags |= MD_STREAM_FLAG_CHROMA_444;
        }
    }
    if (cfg_snap.stream_audio) {
        sflags |= MD_STREAM_FLAG_AUDIO;
    }
    tcfg.initial_stream.hi_dpi = sflags;
    tcfg.initial_handshake_seq = seq_floor + 1u;
    tcfg.callbacks.user_ctx = sess;
    tcfg.callbacks.on_video_frame = viewer_on_video_frame;
    tcfg.callbacks.on_ctrl_msg = viewer_on_ctrl_msg;
    tcfg.callbacks.on_session_state = viewer_on_session_state;
    tcfg.callbacks.on_cursor_pos = viewer_on_cursor_pos;
    tcfg.callbacks.on_audio_frame = viewer_on_audio_frame;

    MdTransport *tr = NULL;
    MdStatus tst = md_transport_client_create(&tcfg, &tr);
    if (tst != MD_OK || !tr) {
        if (sess->cbs.on_state) {
            sess->cbs.on_state(sess->cbs.user_ctx, "failed", sess->host_platform, sess->host_name, "Transport Init Failed");
        }
        return tst != MD_OK ? tst : MD_ERR_NOMEM;
    }

    void *lat_tok = md_macos_begin_latency_critical_activity();
    pthread_mutex_lock(&sess->mu);
    if (sess->stopping.load(std::memory_order_acquire)) {
        pthread_mutex_unlock(&sess->mu);
        if (lat_tok) md_macos_end_latency_critical_activity(lat_tok);
        md_transport_destroy(tr);
        return MD_ERR_INVALID_ARG;
    }
    sess->transport = tr;
    sess->latency_token = lat_tok;
    pthread_mutex_unlock(&sess->mu);

    tst = md_transport_client_connect(tr);
    if (tst != MD_OK) {
        if (sess->cbs.on_state) {
            sess->cbs.on_state(sess->cbs.user_ctx, "failed", sess->host_platform, sess->host_name, "UDP Handshake Failed");
        }
        return tst;
    }
    (void)md_transport_client_send_ctrl(tr, MD_CTRL_WAKE_DISPLAY, NULL, 0u);
    return MD_OK;
}

MdStatus fc_mac_viewer_session_resume(FcMacViewerSession *sess, bool rebind_socket) {
    if (!sess) return MD_ERR_INVALID_ARG;
    pthread_mutex_lock(&sess->mu);
    MdTransport *tr = sess->transport;
    pthread_mutex_unlock(&sess->mu);
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_resume(tr, rebind_socket);
}

MdStatus fc_mac_viewer_session_send_mouse(FcMacViewerSession *sess,
                                          const MdMouseEvent *ev,
                                          bool fast_path) {
    if (!sess || !ev) return MD_ERR_INVALID_ARG;
    uint8_t wire[32];
    size_t wlen = 0u;
    MdStatus st = md_input_encode_mouse(ev, wire, sizeof(wire), &wlen);
    if (st != MD_OK) return st;

    pthread_mutex_lock(&sess->mu);
    MdTransport *tr = sess->transport;
    pthread_mutex_unlock(&sess->mu);
    if (!tr) return MD_ERR_INVALID_ARG;

    if (fast_path) {
        return md_transport_client_send_mouse_fast(tr, wire, wlen);
    }
    return md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_MOUSE, wire, wlen);
}

MdStatus fc_mac_viewer_session_send_scroll(FcMacViewerSession *sess,
                                           const MdScrollEvent *ev) {
    if (!sess || !ev) return MD_ERR_INVALID_ARG;
    uint8_t wire[32];
    size_t wlen = 0u;
    MdStatus st = md_input_encode_scroll(ev, wire, sizeof(wire), &wlen);
    if (st != MD_OK) return st;

    pthread_mutex_lock(&sess->mu);
    MdTransport *tr = sess->transport;
    pthread_mutex_unlock(&sess->mu);
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_SCROLL, wire, wlen);
}

MdStatus fc_mac_viewer_session_send_key(FcMacViewerSession *sess,
                                        const MdKeyEvent *ev) {
    if (!sess || !ev) return MD_ERR_INVALID_ARG;
    uint8_t wire[16];
    size_t wlen = 0u;
    MdStatus st = md_input_encode_key(ev, wire, sizeof(wire), &wlen);
    if (st != MD_OK) return st;

    pthread_mutex_lock(&sess->mu);
    MdTransport *tr = sess->transport;
    pthread_mutex_unlock(&sess->mu);
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_KEY, wire, wlen);
}

MdStatus fc_mac_viewer_session_send_text(FcMacViewerSession *sess,
                                         const char *utf8,
                                         size_t len) {
    if (!sess || !utf8 || len == 0u || len > 4096u) return MD_ERR_INVALID_ARG;
    pthread_mutex_lock(&sess->mu);
    MdTransport *tr = sess->transport;
    pthread_mutex_unlock(&sess->mu);
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_TEXT, (const uint8_t *)utf8, len);
}

MdStatus fc_mac_viewer_session_send_android_action(FcMacViewerSession *sess,
                                                   uint8_t action_id,
                                                   uint8_t arg) {
    if (!sess) return MD_ERR_INVALID_ARG;
    MdAndroidActionCmd cmd;
    cmd.action_id = action_id;
    cmd.arg = arg;
    uint8_t wire[MD_ANDROID_ACTION_WIRE_LEN];
    size_t wlen = 0u;
    MdStatus st = md_input_encode_android_action(&cmd, wire, sizeof(wire), &wlen);
    if (st != MD_OK) return st;

    pthread_mutex_lock(&sess->mu);
    MdTransport *tr = sess->transport;
    pthread_mutex_unlock(&sess->mu);
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_send_ctrl(tr, MD_CTRL_ANDROID_ACTION, wire, wlen);
}

MdStatus fc_mac_viewer_session_send_clipboard(FcMacViewerSession *sess,
                                              const char *utf8,
                                              size_t len) {
    if (!sess || !utf8 || len == 0u || len > 262144u) return MD_ERR_INVALID_ARG;
    pthread_mutex_lock(&sess->mu);
    MdTransport *tr = sess->transport;
    pthread_mutex_unlock(&sess->mu);
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_send_ctrl(tr, MD_CTRL_CLIPBOARD_TEXT, (const uint8_t *)utf8, len);
}

MdStatus fc_mac_viewer_session_set_stream_config(FcMacViewerSession *sess,
                                                 const MdStreamConfig *cfg) {
    if (!sess || !cfg) return MD_ERR_INVALID_ARG;
    pthread_mutex_lock(&sess->mu);
    sess->cfg.target_width = cfg->target_width;
    sess->cfg.target_height = cfg->target_height;
    sess->cfg.target_fps = cfg->target_fps;
    sess->cfg.max_bitrate_kbps = cfg->max_bitrate_kbps;
    sess->cfg.codec = cfg->codec;
    sess->cfg.preset = cfg->preset;
    sess->cfg.stream_audio = ((cfg->hi_dpi & MD_STREAM_FLAG_AUDIO) != 0u);
    MdTransport *tr = sess->transport;
    pthread_mutex_unlock(&sess->mu);
    if (!tr) return MD_ERR_BUSY;
    return md_transport_client_set_stream_config(tr, cfg);
}

MdStatus fc_mac_viewer_session_request_idr(FcMacViewerSession *sess) {
    if (!sess) return MD_ERR_INVALID_ARG;
    pthread_mutex_lock(&sess->mu);
    MdTransport *tr = sess->transport;
    pthread_mutex_unlock(&sess->mu);
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_request_idr(tr);
}

void fc_mac_viewer_session_get_telemetry(const FcMacViewerSession *sess,
                                         MdTelemetrySnapshot *out_snap) {
    if (!out_snap) return;
    std::memset(out_snap, 0, sizeof(*out_snap));
    if (!sess) return;
    FcMacViewerSession *ms = const_cast<FcMacViewerSession *>(sess);
    pthread_mutex_lock(&ms->mu);
    MdTransport *tr = ms->transport;
    pthread_mutex_unlock(&ms->mu);
    if (tr) {
        md_transport_get_telemetry(tr, out_snap);
    }
    uint32_t cfps = sess->client_fps_x10.load(std::memory_order_relaxed);
    if (cfps > 0u) {
        out_snap->fps_x10 = cfps;
    }
}

void fc_mac_viewer_session_get_host_info(const FcMacViewerSession *sess,
                                         char *out_platform,
                                         size_t platform_cap,
                                         char *out_host_name,
                                         size_t host_cap,
                                         uint16_t *out_max_fps) {
    if (!sess) return;
    FcMacViewerSession *ms = const_cast<FcMacViewerSession *>(sess);
    pthread_mutex_lock(&ms->mu);
    if (out_platform && platform_cap > 0u) {
        std::snprintf(out_platform, platform_cap, "%s", ms->host_platform);
    }
    if (out_host_name && host_cap > 0u) {
        std::snprintf(out_host_name, host_cap, "%s", ms->host_name);
    }
    if (out_max_fps) {
        *out_max_fps = ms->host_max_fps;
    }
    pthread_mutex_unlock(&ms->mu);
}

void fc_mac_viewer_session_disconnect(FcMacViewerSession *sess) {
    if (!sess) return;
    sess->stopping.store(true, std::memory_order_release);
    sess->connected.store(false, std::memory_order_release);

    pthread_mutex_lock(&sess->mu);
    MdTransport *tr = sess->transport;
    sess->transport = NULL;
    void *lat = sess->latency_token;
    sess->latency_token = NULL;
    pthread_mutex_unlock(&sess->mu);

    if (tr) {
        (void)md_transport_client_disconnect(tr);
        md_transport_stop(tr);
        md_transport_destroy(tr);
    }
    if (lat) {
        md_macos_end_latency_critical_activity(lat);
    }
}

void fc_mac_viewer_session_destroy(FcMacViewerSession *sess) {
    if (!sess) return;
    fc_mac_viewer_session_disconnect(sess);
    md_identity_wipe(&sess->client_id);
    pthread_mutex_destroy(&sess->mu);
    delete sess;
}

/* =========================================================================
 * Seq-Ordered Adaptive Audio Jitter Buffer + Smooth 3 ms PLC / Crossfade
 * ========================================================================= */

struct FcMacAudioJitterBuf {
    static constexpr size_t kMaxSlots = 64u;
    static constexpr size_t kSlotMask = kMaxSlots - 1u;
    static constexpr size_t kMaxPktFrames = 576u;
    static constexpr size_t kMaxFadeFrames = 288u; /* 3 ms up to 96 kHz */
    static constexpr size_t kHistFrames = 320u;    /* ~6.7 ms tail for WSOLA expand & PLC */
    static constexpr float kPi = 3.14159265358979323846f;

    struct PktSlot {
        bool valid = false;
        uint32_t seq = 0u;
        uint32_t frames = 0u;
        int16_t pcm[kMaxPktFrames * 2u] = {};
    };

    explicit FcMacAudioJitterBuf(uint32_t sample_rate = 48000u) {
        slots_.resize(kMaxSlots);
        reset(sample_rate);
    }

    static inline int32_t seqDiff(uint32_t a, uint32_t b) {
        return (int32_t)(a - b);
    }

    static inline int16_t clampI16(float v) {
        if (v >= 32767.0f) return 32767;
        if (v <= -32768.0f) return -32768;
        return (int16_t)std::lrintf(v);
    }

    size_t fadeFrames() const {
        size_t n = ((size_t)sample_rate_ * 3u) / 1000u; /* 3.0 ms */
        if (n < 32u) n = 32u;
        if (n > kMaxFadeFrames) n = kMaxFadeFrames;
        return n;
    }

    void reset(uint32_t sample_rate) {
        if (sample_rate < 8000u || sample_rate > 96000u) sample_rate = 48000u;
        sample_rate_ = sample_rate;
        pkt_frames_ = std::max<uint32_t>(40u, std::min<uint32_t>((uint32_t)kMaxPktFrames, sample_rate / 200u));
        clearSlots();
        has_seq_ = false;
        play_seq_ = 0u;
        highest_rx_seq_ = 0u;
        priming_ = true;
        faded_out_ = true;
        need_fade_in_ = true;
        fade_in_pos_ = 0u;
        trim_cooldown_ = 0u;
        expand_cooldown_ = 0u;
        tail_len_ = 0u;
        std::memset(tail_hist_, 0, sizeof(tail_hist_));
        last_rx_us_ = 0u;
        win_start_us_ = 0u;
        win_max_gap_ms_ = 0.0;
        prev_win_max_gap_ms_ = 0.0;
        target_ms_ = 45.0; /* absorbs 20 ms SCStream bursts + Wi-Fi jitter from frame 0, relaxes to 25 ms on LAN */
        packets_rx_ = 0u;
        packets_played_ = 0u;
        reordered_ = 0u;
        duplicates_ = 0u;
        late_dropped_ = 0u;
        plc_concealed_ = 0u;
        underruns_ = 0u;
        crossfade_trims_ = 0u;
    }

    bool hasQueuedAudio() const {
        return (queued_frames_ + (cur_frames_ - cur_off_)) > 0u;
    }

    void push(const uint8_t *pcm, size_t len, uint32_t seq, uint8_t channels, uint64_t now_us) {
        if (!pcm || len == 0u) return;

        int16_t tmp[kMaxPktFrames * 2u];
        uint32_t nf = 0u;
        if (channels == 1u) {
            size_t samples = std::min<size_t>(len / 2u, kMaxPktFrames);
            if (samples == 0u) return;
            for (size_t i = 0u; i < samples; ++i) {
                int16_t s_val = 0;
                std::memcpy(&s_val, pcm + i * 2u, sizeof(int16_t));
                tmp[i * 2u + 0u] = s_val;
                tmp[i * 2u + 1u] = s_val;
            }
            nf = (uint32_t)samples;
        } else {
            size_t frames = std::min<size_t>(len / 4u, kMaxPktFrames);
            if (frames == 0u) return;
            std::memcpy(tmp, pcm, frames * 4u);
            nf = (uint32_t)frames;
        }

        packets_rx_++;
        pkt_frames_ = nf;

        /* Track inter-burst gap envelope (ignoring <1.5 ms intra-burst packets and >150 ms silence pauses). */
        if (last_rx_us_ > 0u && now_us > last_rx_us_) {
            double dt_ms = (double)(now_us - last_rx_us_) / 1000.0;
            if (dt_ms >= 1.5 && dt_ms <= 150.0) {
                if (win_start_us_ == 0u) {
                    win_start_us_ = now_us;
                } else if (now_us >= win_start_us_ + 2000000ULL) {
                    prev_win_max_gap_ms_ = win_max_gap_ms_;
                    win_max_gap_ms_ = 0.0;
                    win_start_us_ = now_us;
                }
                if (dt_ms > win_max_gap_ms_) {
                    win_max_gap_ms_ = dt_ms;
                }
                double peak_gap = std::max(win_max_gap_ms_, prev_win_max_gap_ms_);
                double desired = std::max(25.0, std::min(110.0, peak_gap + 14.0));
                if (desired > target_ms_) {
                    target_ms_ = desired; /* fast attack on burst/jitter increase */
                } else {
                    target_ms_ = target_ms_ * 0.992 + desired * 0.008; /* gentle decay */
                }
            }
        }
        bool idle_resync = (has_seq_ && queued_frames_ == 0u && cur_off_ == cur_frames_ &&
                            last_rx_us_ > 0u && now_us > last_rx_us_ + 250000ULL);
        last_rx_us_ = now_us;

        if (!has_seq_) {
            clearSlots();
            has_seq_ = true;
            play_seq_ = seq;
            highest_rx_seq_ = seq;
            priming_ = true;
            faded_out_ = true;
            need_fade_in_ = true;
            fade_in_pos_ = 0u;
        } else {
            int32_t d = seqDiff(seq, play_seq_);
            if (d < -64 || d > 256 || (idle_resync && d != 0)) {
                /* Stream restarted or huge seq jump: resync cleanly without hanging. */
                clearSlots();
                play_seq_ = seq;
                highest_rx_seq_ = seq;
                priming_ = true;
                faded_out_ = true;
                need_fade_in_ = true;
                fade_in_pos_ = 0u;
            } else if (d < 0) {
                late_dropped_++;
                return;
            } else if ((size_t)d >= kMaxSlots) {
                /* Evict oldest slots so seq fits within our 64-slot ring. */
                uint32_t new_play = seq - (uint32_t)(kMaxSlots - 1u);
                while (seqDiff(new_play, play_seq_) > 0) {
                    PktSlot &ev = slots_[play_seq_ & kSlotMask];
                    if (ev.valid && ev.seq == play_seq_) {
                        queued_frames_ = (queued_frames_ >= ev.frames) ? (queued_frames_ - ev.frames) : 0u;
                        ev.valid = false;
                    }
                    play_seq_++;
                }
                need_fade_in_ = true;
                fade_in_pos_ = 0u;
            }
        }

        PktSlot &sl = slots_[seq & kSlotMask];
        if (sl.valid && sl.seq == seq) {
            duplicates_++;
            return;
        }
        if (seqDiff(seq, highest_rx_seq_) < 0) {
            reordered_++;
        } else {
            highest_rx_seq_ = seq;
        }
        if (sl.valid) {
            queued_frames_ = (queued_frames_ >= sl.frames) ? (queued_frames_ - sl.frames) : 0u;
        }
        std::memcpy(sl.pcm, tmp, (size_t)nf * 4u);
        sl.frames = nf;
        sl.seq = seq;
        sl.valid = true;
        queued_frames_ += nf;
    }

    size_t pull(int16_t *out, size_t need_frames, uint64_t now_us) {
        if (!out || need_frames == 0u) return 0u;
        const size_t fade_n = fadeFrames();
        const size_t total_avail = queued_frames_ + (size_t)(cur_frames_ - cur_off_);
        const double avail_ms = (sample_rate_ > 0u)
            ? ((double)total_avail * 1000.0 / (double)sample_rate_)
            : 0.0;

        if (priming_) {
            bool flushed_short_burst = (total_avail > 0u && last_rx_us_ > 0u &&
                                        now_us > last_rx_us_ + 40000ULL);
            if (avail_ms >= target_ms_ || flushed_short_burst) {
                priming_ = false;
            } else {
                std::memset(out, 0, need_frames * 4u);
                faded_out_ = true;
                need_fade_in_ = true;
                fade_in_pos_ = 0u;
                return need_frames;
            }
        }

        if (trim_cooldown_ > 0u) {
            trim_cooldown_--;
        }
        if (expand_cooldown_ > 0u) {
            expand_cooldown_--;
        }

        size_t written = 0u;
        while (written < need_frames) {
            if (cur_off_ < cur_frames_) {
                size_t n = std::min<size_t>(need_frames - written, (size_t)(cur_frames_ - cur_off_));
                int16_t *dst = out + written * 2u;
                const int16_t *src = cur_pcm_ + cur_off_ * 2u;
                if (cur_is_plc_) {
                    std::memcpy(dst, src, n * 4u);
                } else {
                    for (size_t i = 0u; i < n; ++i) {
                        int16_t l = src[i * 2u + 0u];
                        int16_t r = src[i * 2u + 1u];
                        if (need_fade_in_) {
                            float w = 0.5f * (1.0f - std::cos(kPi * (float)(fade_in_pos_ + 1u) /
                                                              (float)(fade_n + 1u)));
                            l = clampI16((float)l * w);
                            r = clampI16((float)r * w);
                            fade_in_pos_++;
                            if (fade_in_pos_ >= fade_n) {
                                need_fade_in_ = false;
                            }
                        }
                        dst[i * 2u + 0u] = l;
                        dst[i * 2u + 1u] = r;
                    }
                    appendTailHistory(dst, n);
                    faded_out_ = false;
                }
                cur_off_ += (uint32_t)n;
                written += n;
                continue;
            }

            /* Need next packet into cur_pcm_. First check smooth backlog catch-up trim. */
            const double max_backlog_ms = std::min(220.0, std::max(target_ms_ + 45.0, 95.0));
            const double cur_q_ms = (double)queued_frames_ * 1000.0 / (double)sample_rate_;
            if (cur_q_ms > max_backlog_ms && trim_cooldown_ == 0u) {
                PktSlot &p0 = slots_[play_seq_ & kSlotMask];
                PktSlot &p1 = slots_[(play_seq_ + 1u) & kSlotMask];
                if (p0.valid && p0.seq == play_seq_ && p1.valid && p1.seq == play_seq_ + 1u) {
                    /* Smooth 3 ms cosine crossfade from p0 into p1, dropping 1 packet cleanly. */
                    std::memcpy(cur_pcm_, p1.pcm, (size_t)p1.frames * 4u);
                    size_t cf_len = std::min<size_t>(fade_n, std::min<size_t>(p0.frames, p1.frames));
                    for (size_t i = 0u; i < cf_len; ++i) {
                        float w = 0.5f * (1.0f + std::cos(kPi * (float)(i + 1u) / (float)(cf_len + 1u)));
                        float l = (float)p0.pcm[i * 2u + 0u] * w + (float)p1.pcm[i * 2u + 0u] * (1.0f - w);
                        float r = (float)p0.pcm[i * 2u + 1u] * w + (float)p1.pcm[i * 2u + 1u] * (1.0f - w);
                        cur_pcm_[i * 2u + 0u] = clampI16(l);
                        cur_pcm_[i * 2u + 1u] = clampI16(r);
                    }
                    cur_frames_ = p1.frames;
                    cur_off_ = 0u;
                    cur_is_plc_ = false;
                    size_t dropped_f = (size_t)p0.frames + (size_t)p1.frames;
                    queued_frames_ = (queued_frames_ >= dropped_f) ? (queued_frames_ - dropped_f) : 0u;
                    p0.valid = false;
                    p1.valid = false;
                    play_seq_ += 2u;
                    packets_played_ += 2u;
                    crossfade_trims_++;
                    trim_cooldown_ = 4u;
                    continue;
                }
            }

            /* Proactive smooth WSOLA micro-expand when jitter target rises above current queue depth. */
            if (cur_q_ms >= 10.0 && cur_q_ms + 10.0 < target_ms_ &&
                expand_cooldown_ == 0u && !faded_out_ && tail_len_ >= 240u) {
                PktSlot &p_next = slots_[play_seq_ & kSlotMask];
                if (p_next.valid && p_next.seq == play_seq_ && p_next.frames >= 192u) {
                    size_t lag = findBestPitchLag(36u, 192u, 48u);
                    if (lag > p_next.frames) lag = p_next.frames;
                    if (lag > (size_t)tail_len_) lag = (size_t)tail_len_;
                    size_t base_hist = (size_t)tail_len_ - lag;
                    for (size_t i = 0u; i < lag; ++i) {
                        float w = 0.5f * (1.0f + std::cos(kPi * (float)(i + 1u) / (float)(lag + 1u)));
                        float l = (float)p_next.pcm[i * 2u + 0u] * w +
                                  (float)tail_hist_[(base_hist + i) * 2u + 0u] * (1.0f - w);
                        float r = (float)p_next.pcm[i * 2u + 1u] * w +
                                  (float)tail_hist_[(base_hist + i) * 2u + 1u] * (1.0f - w);
                        cur_pcm_[i * 2u + 0u] = clampI16(l);
                        cur_pcm_[i * 2u + 1u] = clampI16(r);
                    }
                    cur_frames_ = (uint32_t)lag;
                    cur_off_ = 0u;
                    cur_is_plc_ = false;
                    expand_cooldown_ = 4u;
                    continue;
                }
            }

            /* Normal ordered pop of play_seq_. */
            PktSlot &sl = slots_[play_seq_ & kSlotMask];
            if (sl.valid && sl.seq == play_seq_) {
                std::memcpy(cur_pcm_, sl.pcm, (size_t)sl.frames * 4u);
                cur_frames_ = sl.frames;
                cur_off_ = 0u;
                cur_is_plc_ = false;
                queued_frames_ = (queued_frames_ >= sl.frames) ? (queued_frames_ - sl.frames) : 0u;
                sl.valid = false;
                play_seq_++;
                packets_played_++;
                continue;
            }

            /* Missing play_seq_ while newer packets are already queued: smooth 3 ms mirrored PLC. */
            if (has_seq_ && queued_frames_ > 0u && seqDiff(highest_rx_seq_, play_seq_) > 0) {
                play_seq_++;
                plc_concealed_++;
                uint32_t plc_f = std::max<uint32_t>(32u, std::min<uint32_t>((uint32_t)kMaxPktFrames, pkt_frames_));
                synthesizeFadeOut(cur_pcm_, plc_f, fade_n);
                cur_frames_ = plc_f;
                cur_off_ = 0u;
                cur_is_plc_ = true;
                faded_out_ = true;
                need_fade_in_ = true;
                fade_in_pos_ = 0u;
                continue;
            }

            /* Buffer empty: genuine silence tail or real network underrun. */
            size_t rem = need_frames - written;
            int16_t *dst = out + written * 2u;
            if (!faded_out_) {
                bool tail_active = tailHasActiveAudio();
                synthesizeFadeOut(dst, rem, fade_n);
                faded_out_ = true;
                need_fade_in_ = true;
                fade_in_pos_ = 0u;
                if (tail_active && last_rx_us_ > 0u && now_us < last_rx_us_ + 150000ULL) {
                    underruns_++;
                    target_ms_ = std::min(110.0, target_ms_ + 15.0);
                    double est_gap = std::max(0.0, target_ms_ - 14.0);
                    if (est_gap > win_max_gap_ms_) win_max_gap_ms_ = est_gap;
                }
            } else {
                std::memset(dst, 0, rem * 4u);
            }
            priming_ = true;
            written = need_frames;
            break;
        }
        return need_frames;
    }

    void getStats(FcMacAudioJitterStats *out_stats) const {
        if (!out_stats) return;
        std::memset(out_stats, 0, sizeof(*out_stats));
        out_stats->packets_rx = packets_rx_;
        out_stats->packets_played = packets_played_;
        out_stats->reordered = reordered_;
        out_stats->duplicates = duplicates_;
        out_stats->late_dropped = late_dropped_;
        out_stats->plc_concealed = plc_concealed_;
        out_stats->underruns = underruns_;
        out_stats->crossfade_trims = crossfade_trims_;
        out_stats->target_ms = (uint32_t)std::llround(target_ms_);
        size_t total_f = queued_frames_ + (size_t)(cur_frames_ - cur_off_);
        out_stats->buffered_ms = (sample_rate_ > 0u)
            ? (uint32_t)std::llround((double)total_f * 1000.0 / (double)sample_rate_)
            : 0u;
    }

private:
    void clearSlots() {
        for (size_t i = 0u; i < kMaxSlots; ++i) {
            slots_[i].valid = false;
            slots_[i].frames = 0u;
        }
        queued_frames_ = 0u;
        cur_frames_ = 0u;
        cur_off_ = 0u;
        cur_is_plc_ = false;
    }

    bool tailHasActiveAudio() const {
        for (size_t i = 0u; i < (size_t)tail_len_ * 2u; ++i) {
            if (std::abs((int)tail_hist_[i]) > 8) return true;
        }
        return false;
    }

    void appendTailHistory(const int16_t *stereo, size_t n) {
        if (n == 0u) return;
        if (n >= kHistFrames) {
            std::memcpy(tail_hist_, stereo + (n - kHistFrames) * 2u, kHistFrames * 4u);
            tail_len_ = (uint32_t)kHistFrames;
            return;
        }
        size_t keep = std::min<size_t>((size_t)tail_len_, kHistFrames - n);
        if (keep > 0u) {
            std::memmove(tail_hist_, tail_hist_ + ((size_t)tail_len_ - keep) * 2u, keep * 4u);
        }
        std::memcpy(tail_hist_ + keep * 2u, stereo, n * 4u);
        tail_len_ = (uint32_t)(keep + n);
    }

    size_t findBestPitchLag(size_t min_lag, size_t max_lag, size_t cmp_len) const {
        if ((size_t)tail_len_ < min_lag + cmp_len) return min_lag;
        size_t hi = std::min<size_t>(max_lag, (size_t)tail_len_ - cmp_len);
        size_t best_lag = min_lag;
        uint64_t best_sad = UINT64_MAX;
        size_t ref_start = (size_t)tail_len_ - cmp_len;
        for (size_t lag = min_lag; lag <= hi; ++lag) {
            size_t cmp_start = ref_start - lag;
            uint64_t sad = 0u;
            for (size_t k = 0u; k < cmp_len; ++k) {
                int a = (int)tail_hist_[(ref_start + k) * 2u];
                int b = (int)tail_hist_[(cmp_start + k) * 2u];
                sad += (uint64_t)std::abs(a - b);
            }
            if (sad < best_sad) {
                best_sad = sad;
                best_lag = lag;
            }
        }
        return best_lag;
    }

    void synthesizeFadeOut(int16_t *dst, size_t frames, size_t fade_n) {
        std::memset(dst, 0, frames * 4u);
        if (faded_out_ || tail_len_ == 0u || frames == 0u) {
            tail_len_ = 0u;
            return;
        }
        /* Mirrored tail + smooth cosine taper: sample[0] == tail_last (zero step jump). */
        size_t flen = std::min<size_t>(frames, std::min<size_t>(fade_n, (size_t)tail_len_));
        for (size_t i = 0u; i < flen; ++i) {
            size_t src_idx = (size_t)tail_len_ - 1u - i;
            float w = 0.5f * (1.0f + std::cos(kPi * (float)(i + 1u) / (float)(flen + 1u)));
            dst[i * 2u + 0u] = clampI16((float)tail_hist_[src_idx * 2u + 0u] * w);
            dst[i * 2u + 1u] = clampI16((float)tail_hist_[src_idx * 2u + 1u] * w);
        }
        tail_len_ = 0u;
    }

    std::vector<PktSlot> slots_;
    uint32_t sample_rate_ = 48000u;
    uint32_t pkt_frames_ = 240u;
    bool has_seq_ = false;
    uint32_t play_seq_ = 0u;
    uint32_t highest_rx_seq_ = 0u;
    size_t queued_frames_ = 0u;
    int16_t cur_pcm_[kMaxPktFrames * 2u] = {};
    uint32_t cur_frames_ = 0u;
    uint32_t cur_off_ = 0u;
    bool cur_is_plc_ = false;
    int16_t tail_hist_[kHistFrames * 2u] = {};
    uint32_t tail_len_ = 0u;
    bool priming_ = true;
    bool faded_out_ = true;
    bool need_fade_in_ = true;
    uint32_t fade_in_pos_ = 0u;
    uint32_t trim_cooldown_ = 0u;
    uint32_t expand_cooldown_ = 0u;
    uint64_t last_rx_us_ = 0u;
    uint64_t win_start_us_ = 0u;
    double win_max_gap_ms_ = 0.0;
    double prev_win_max_gap_ms_ = 0.0;
    double target_ms_ = 35.0;
    uint64_t packets_rx_ = 0u;
    uint64_t packets_played_ = 0u;
    uint64_t reordered_ = 0u;
    uint64_t duplicates_ = 0u;
    uint64_t late_dropped_ = 0u;
    uint64_t plc_concealed_ = 0u;
    uint64_t underruns_ = 0u;
    uint64_t crossfade_trims_ = 0u;
};

FcMacAudioJitterBuf *fc_mac_audio_jb_create(uint32_t sample_rate) {
    return new FcMacAudioJitterBuf(sample_rate);
}

void fc_mac_audio_jb_destroy(FcMacAudioJitterBuf *jb) {
    delete jb;
}

void fc_mac_audio_jb_reset(FcMacAudioJitterBuf *jb, uint32_t sample_rate) {
    if (jb) jb->reset(sample_rate);
}

void fc_mac_audio_jb_push(FcMacAudioJitterBuf *jb,
                          const uint8_t *pcm,
                          size_t len,
                          uint32_t seq,
                          uint8_t channels,
                          uint64_t now_us) {
    if (jb) jb->push(pcm, len, seq, channels, now_us);
}

size_t fc_mac_audio_jb_pull(FcMacAudioJitterBuf *jb,
                            int16_t *out_stereo_pcm,
                            size_t need_frames,
                            uint64_t now_us) {
    return jb ? jb->pull(out_stereo_pcm, need_frames, now_us) : 0u;
}

void fc_mac_audio_jb_get_stats(const FcMacAudioJitterBuf *jb,
                               FcMacAudioJitterStats *out_stats) {
    if (jb) jb->getStats(out_stats);
}

/* =========================================================================
 * Low-Latency CoreAudio AudioQueue Playback (48 kHz Stereo PCM16)
 * ========================================================================= */

class FcMacAudioPlayer {
public:
    FcMacAudioPlayer() {
        pthread_mutex_init(&lifecycle_mu_, NULL);
        pthread_mutex_init(&mu_, NULL);
    }
    ~FcMacAudioPlayer() {
        stop();
        pthread_mutex_destroy(&mu_);
        pthread_mutex_destroy(&lifecycle_mu_);
    }

    bool start(uint32_t sample_rate = 48000u) {
        if (sample_rate < 8000u || sample_rate > 96000u) sample_rate = 48000u;

        pthread_mutex_lock(&lifecycle_mu_);
        pthread_mutex_lock(&mu_);
        AudioQueueRef cur_q = queue_;
        bool already_ok = (started_ && cur_q != NULL && sample_rate_ == sample_rate);
        pthread_mutex_unlock(&mu_);
        if (already_ok) {
            UInt32 is_running = 0u;
            UInt32 sz = sizeof(is_running);
            if (AudioQueueGetProperty(cur_q, kAudioQueueProperty_IsRunning, &is_running, &sz) == noErr &&
                is_running != 0u) {
                pthread_mutex_unlock(&lifecycle_mu_);
                return true;
            }
        }

        stopLocked();

        AudioStreamBasicDescription fmt;
        std::memset(&fmt, 0, sizeof(fmt));
        fmt.mSampleRate = (Float64)sample_rate;
        fmt.mFormatID = kAudioFormatLinearPCM;
        fmt.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
        fmt.mBitsPerChannel = 16u;
        fmt.mChannelsPerFrame = 2u;
        fmt.mFramesPerPacket = 1u;
        fmt.mBytesPerFrame = 4u;
        fmt.mBytesPerPacket = 4u;

        AudioQueueRef q = NULL;
        OSStatus err = AudioQueueNewOutput(&fmt, audioQueueCallback, this, NULL, NULL, 0, &q);
        if (err != noErr || !q) {
            std::fprintf(stderr, "[viewer-audio] AudioQueueNewOutput failed: %d (sr=%u)\n",
                         (int)err, (unsigned)sample_rate);
            pthread_mutex_lock(&mu_);
            last_start_fail_us_ = md_now_us();
            pthread_mutex_unlock(&mu_);
            pthread_mutex_unlock(&lifecycle_mu_);
            return false;
        }

        (void)AudioQueueSetParameter(q, kAudioQueueParam_Volume, 1.0f);

        /* 5 ms stereo PCM16 buffers match wire 240-sample frames (960 bytes @ 48 kHz). */
        const uint32_t buf_bytes = std::max<uint32_t>(384u, ((sample_rate / 200u) * 4u) & ~3u);

        pthread_mutex_lock(&mu_);
        queue_ = q;
        sample_rate_ = sample_rate;
        buf_bytes_ = buf_bytes;
        jb_.reset(sample_rate);
        started_ = true;
        last_cb_us_ = md_now_us();
        last_start_fail_us_ = 0u;
        uint32_t enqueued = 0u;
        for (int i = 0; i < kBufCount; ++i) {
            buffers_[i] = NULL;
            if (AudioQueueAllocateBuffer(q, buf_bytes, &buffers_[i]) == noErr && buffers_[i]) {
                buffers_[i]->mAudioDataByteSize = buf_bytes;
                std::memset(buffers_[i]->mAudioData, 0, buf_bytes);
                if (AudioQueueEnqueueBuffer(q, buffers_[i], 0, NULL) == noErr) {
                    enqueued++;
                }
            }
        }
        pthread_mutex_unlock(&mu_);

        OSStatus start_err = (enqueued > 0u) ? AudioQueueStart(q, NULL) : kAudioQueueErr_InvalidBuffer;
        if (start_err != noErr) {
            std::fprintf(stderr, "[viewer-audio] AudioQueueStart failed: %d (enqueued=%u sr=%u)\n",
                         (int)start_err, (unsigned)enqueued, (unsigned)sample_rate);
            stopLocked();
            pthread_mutex_lock(&mu_);
            last_start_fail_us_ = md_now_us();
            pthread_mutex_unlock(&mu_);
            pthread_mutex_unlock(&lifecycle_mu_);
            return false;
        }

        pthread_mutex_unlock(&lifecycle_mu_);
        return true;
    }

    void stop() {
        pthread_mutex_lock(&lifecycle_mu_);
        stopLocked();
        pthread_mutex_unlock(&lifecycle_mu_);
    }

    void enqueue(const uint8_t *pcm,
                 size_t len,
                 uint32_t seq,
                 uint32_t sample_rate,
                 uint8_t channels = 2u) {
        if (!pcm || len == 0u) return;
        uint32_t eff_sr = (sample_rate >= 8000u && sample_rate <= 96000u) ? sample_rate : 48000u;

        uint64_t now_us = md_now_us();
        bool need_restart = false;
        pthread_mutex_lock(&mu_);
        bool stalled = (started_ && jb_.hasQueuedAudio() && last_cb_us_ > 0u &&
                        now_us > last_cb_us_ + 750000u);
        if (!started_ || sample_rate_ != eff_sr || stalled) {
            if (last_start_fail_us_ == 0u || now_us > last_start_fail_us_ + 500000u) {
                need_restart = true;
            }
        }
        pthread_mutex_unlock(&mu_);

        if (need_restart) {
            if (!start(eff_sr)) {
                return;
            }
        }

        pthread_mutex_lock(&mu_);
        if (started_) {
            jb_.push(pcm, len, seq, channels, now_us);
        }
        pthread_mutex_unlock(&mu_);
    }

private:
    static const int kBufCount = 4;

    void stopLocked() {
        AudioQueueRef q = NULL;
        pthread_mutex_lock(&mu_);
        q = queue_;
        queue_ = NULL;
        started_ = false;
        jb_.reset(sample_rate_);
        pthread_mutex_unlock(&mu_);
        if (q) {
            (void)AudioQueueStop(q, true);
            (void)AudioQueueDispose(q, true);
        }
        pthread_mutex_lock(&mu_);
        for (int i = 0; i < kBufCount; ++i) buffers_[i] = NULL;
        pthread_mutex_unlock(&mu_);
    }

    static void audioQueueCallback(void *user_data, AudioQueueRef q, AudioQueueBufferRef buf) {
        FcMacAudioPlayer *self = static_cast<FcMacAudioPlayer *>(user_data);
        if (!self || !buf) return;
        uint32_t need_bytes = buf->mAudioDataBytesCapacity & ~3u;
        size_t need_frames = (size_t)need_bytes / 4u;
        int16_t *dst = static_cast<int16_t *>(buf->mAudioData);
        uint64_t now_us = md_now_us();

        pthread_mutex_lock(&self->mu_);
        bool alive = (self->started_ && self->queue_ == q);
        if (alive && need_frames > 0u) {
            self->last_cb_us_ = now_us;
            (void)self->jb_.pull(dst, need_frames, now_us);
        } else if (need_bytes > 0u) {
            std::memset(dst, 0, need_bytes);
        }
        pthread_mutex_unlock(&self->mu_);

        buf->mAudioDataByteSize = need_bytes;
        if (alive) {
            (void)AudioQueueEnqueueBuffer(q, buf, 0, NULL);
        }
    }

    pthread_mutex_t lifecycle_mu_;
    pthread_mutex_t mu_;
    AudioQueueRef queue_ = NULL;
    AudioQueueBufferRef buffers_[kBufCount] = {};
    uint32_t sample_rate_ = 48000u;
    uint32_t buf_bytes_ = 960u;
    bool started_ = false;
    uint64_t last_cb_us_ = 0u;
    uint64_t last_start_fail_us_ = 0u;
    FcMacAudioJitterBuf jb_;
};

/* =========================================================================
 * Native AppKit Full-Screen Remote Desktop Canvas + Auto-Hiding Toolbar
 * ========================================================================= */

enum FcViewerResMode : NSInteger {
    FC_RES_NATIVE = 0,
    FC_RES_1600P  = 1,
    FC_RES_1080P  = 2,
};

@class FcScreenViewerController;
@class FcAndroidNavButton;

static const CGFloat kFcAndroidHeaderH       = 48.0;
static const CGFloat kFcAndroidDockH         = 52.0;
static const CGFloat kFcAndroidChromeH       = 100.0;
static const CGFloat kFcAndroidNavBtnW       = 44.0;
static const CGFloat kFcAndroidNavBtnH       = 36.0;
static const CGFloat kFcAndroidNavGap        = 12.0;
static const CGFloat kFcAndroidNavGroupW     = 156.0; /* 3 * 44 + 2 * 12 */
static const CGFloat kFcAndroidDockPadX      = 12.0;
static const CGFloat kFcAndroidDockGap       = 8.0;
static const CGFloat kFcAndroidScreenOffMinW = 380.0;

static void fc_android_dock_layout(CGFloat w,
                                   CGFloat screen_off_w,
                                   CGFloat phone_w,
                                   CGFloat *out_nav_x,
                                   CGFloat *out_phone_x,
                                   BOOL *out_show_screen_off) {
    CGFloat phone_x = w - kFcAndroidDockPadX - phone_w;
    CGFloat nav_x = std::round((w - kFcAndroidNavGroupW) * 0.5);
    CGFloat nav_max_right = phone_x - kFcAndroidDockGap;
    if (nav_x + kFcAndroidNavGroupW > nav_max_right) {
        nav_x = std::max(kFcAndroidDockPadX, nav_max_right - kFcAndroidNavGroupW);
    }
    BOOL show_screen_off = (w >= kFcAndroidScreenOffMinW) &&
                           ((kFcAndroidDockPadX + screen_off_w + kFcAndroidDockGap) <= nav_x);
    if (out_nav_x) *out_nav_x = nav_x;
    if (out_phone_x) *out_phone_x = phone_x;
    if (out_show_screen_off) *out_show_screen_off = show_screen_off;
}

@interface FcDraggableHeaderView : NSView
@end

@implementation FcDraggableHeaderView
- (BOOL)mouseDownCanMoveWindow { return YES; }
- (void)mouseDown:(NSEvent *)event {
    [self.window performWindowDragWithEvent:event];
}
@end

@interface FcRemoteCanvasView : NSView
@property(nonatomic, weak) FcScreenViewerController *controller;
@property(nonatomic, strong, readonly) AVSampleBufferDisplayLayer *displayLayer;
@property(nonatomic, strong, readonly) CALayer *cursorRingLayer;
- (void)syncBackingScale;
@end

@interface FcScreenViewerController : NSObject <NSWindowDelegate> {
    FcMacViewerConfig _cfg;
    FcViewerUiEventFn _uiCb;
    void *_uiCtx;

    FcMacViewerSession *_session;
    FcAnnexBConverter _converter;
    pthread_mutex_t _decodeMu;
    dispatch_queue_t _decodeQueue;
    std::atomic<uint32_t> _decodeQueued;
    std::atomic<uint32_t> _lastEnqueuedFrameId;
    std::atomic<bool> _decodeForceFlush;
    std::atomic<bool> _awaitingKeyframe;
    std::atomic<uint64_t> _lastIdrReqUs;
    std::atomic<bool> _hasShownFirstFrame;
    std::atomic<uint16_t> _videoW;
    std::atomic<uint16_t> _videoH;
    std::atomic<uint16_t> _hostMaxFps;
    std::atomic<bool> _closing;
    std::atomic<bool> _isWindowsHost;
    std::atomic<bool> _isAndroidHost;
    std::atomic<bool> _androidScreenOff;
    std::atomic<bool> _swapCmdCtrl;
    std::atomic<bool> _captureShortcuts;
    std::atomic<bool> _cursorHighlight;
    std::atomic<bool> _syncClipboard;
    std::atomic<bool> _streamAudio;
    FcMacAudioPlayer _audioPlayer;

    NSWindow *_window;
    FcRemoteCanvasView *_canvasView;
    NSView *_toolbarPill;
    FcDraggableHeaderView *_androidHeaderBar;
    NSView *_androidHeaderLine;
    NSView *_androidDockBar;
    NSView *_androidDockLine;
    NSView *_statusDot;
    NSTextField *_hostLabel;
    NSTextField *_statsLabel;
    FcAndroidNavButton *_backBtn;
    FcAndroidNavButton *_homeBtn;
    FcAndroidNavButton *_recentsBtn;
    NSButton *_screenOffBtn;
    NSButton *_phoneMenuBtn;
    NSButton *_streamMenuBtn;
    NSButton *_audioBtn;
    NSButton *_swapBtn;
    NSButton *_shortcutBtn;
    NSButton *_fullScreenBtn;
    NSButton *_disconnectBtn;
    NSTextField *_centerStatusLabel;

    NSTimer *_statsTimer;
    NSTimer *_hideBarTimer;
    NSTimer *_resizeTimer;
    BOOL _toolbarVisible;
    BOOL _keepOnTop;
    BOOL _cursorHidden;
    BOOL _hasClientCursor;
    BOOL _remoteCursorVisible;
    BOOL _pointerInsideVideo;
    uint32_t _remoteCursorShapeId;
    NSCursor *_remoteCursor;
    uint16_t _lastFittedVideoW;
    uint16_t _lastFittedVideoH;
    uint8_t _androidCaptureMode;
    BOOL _androidLocked;
    BOOL _enteredInitialFullScreen;
    BOOL _enteringFullScreen;
    BOOL _exitingFullScreen;
    BOOL _pendingCloseAfterExitFS;
    NSInteger _lastPasteboardCount;
    std::set<uint16_t> _heldKeys;
    uint8_t _heldMouseButtons;

    /* 8 ms scroll coalescing state (main-thread only). */
    int32_t _scrollPendingDx;
    int32_t _scrollPendingDy;
    uint8_t _scrollPendingMods;
    uint8_t _scrollPendingPhase;
    BOOL _scrollHasPending;
    dispatch_source_t _scrollFlushTimer;

    CFMachPortRef _eventTap;
    CFRunLoopSourceRef _eventTapSource;
    id _wakeObserver;
    dispatch_group_t _connectGroup;
    FcViewerResMode _resMode;
    MdStreamConfig _appliedStreamCfg;
    BOOL _hasAppliedStreamCfg;
}
- (instancetype)initWithConfig:(const FcMacViewerConfig *)cfg
                    uiCallback:(FcViewerUiEventFn)cb
                         uiCtx:(void *)ctx;
- (BOOL)isAndroidHost;
- (void)openAndConnect;
- (void)focusWindow;
- (void)closeViewer;
- (void)toggleFullScreenSafe;
- (void)flushPendingScroll;
- (void)setCursorHighlightEnabled:(BOOL)enabled;
- (void)setSyncClipboardEnabled:(BOOL)enabled;
- (void)setStreamAudioEnabled:(BOOL)enabled;
- (void)enqueueAudioBytes:(const uint8_t *)pcm len:(size_t)len seq:(uint32_t)seq sampleRate:(uint32_t)sr channels:(uint8_t)ch;
- (void)handleMouseEvent:(NSEvent *)event kind:(MdMouseAction)action button:(MdMouseButton)btn;
- (void)handleScrollEvent:(NSEvent *)event;
- (void)handleKeyEvent:(NSEvent *)event isDown:(BOOL)isDown;
- (void)handleFlagsChanged:(NSEvent *)event;
- (void)handlePointerPositionInView:(NSPoint)pt;
- (void)handlePointerExited;
- (void)applyActiveCursor;
- (void)unhideCursorIfNeeded;
- (void)revealToolbarAutoHide:(BOOL)autoHide;
- (void)escapeShortcutCapture;
- (void)reenableEventTap;
- (void)updateVideoCursorFromHostX:(uint16_t)nx y:(uint16_t)ny;
- (void)handleRemoteCursorShapeVisible:(BOOL)visible
                                format:(uint8_t)fmt
                                 width:(uint16_t)w
                                height:(uint16_t)h
                                  hotX:(uint16_t)hx
                                  hotY:(uint16_t)hy
                               shapeId:(uint32_t)sid
                                  bgra:(NSData *)bgraData;
- (void)handleAndroidStateScreenOff:(BOOL)screenOff
                        captureMode:(uint8_t)captureMode
                             locked:(BOOL)locked;
- (void)fitWindowForAndroidVideoWidth:(uint16_t)vw height:(uint16_t)vh animate:(BOOL)animate;
@end

static NSColor *fc_rgb(CGFloat r, CGFloat g, CGFloat b, CGFloat a) {
    return [NSColor colorWithSRGBRed:r / 255.0 green:g / 255.0 blue:b / 255.0 alpha:a];
}

@implementation FcRemoteCanvasView {
    AVSampleBufferDisplayLayer *_displayLayer;
    CALayer *_cursorRingLayer;
    NSTrackingArea *_trackingArea;
}

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layer.backgroundColor = NSColor.blackColor.CGColor;

        _displayLayer = [[AVSampleBufferDisplayLayer alloc] init];
        _displayLayer.videoGravity = AVLayerVideoGravityResizeAspect;
        _displayLayer.backgroundColor = NSColor.blackColor.CGColor;
        _displayLayer.preventsDisplaySleepDuringVideoPlayback = YES;
        _displayLayer.frame = self.bounds;
        _displayLayer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        [self.layer addSublayer:_displayLayer];

        _cursorRingLayer = [CALayer layer];
        _cursorRingLayer.bounds = CGRectMake(0, 0, 28, 28);
        _cursorRingLayer.cornerRadius = 14;
        _cursorRingLayer.borderWidth = 2.0;
        _cursorRingLayer.borderColor = fc_rgb(237, 237, 237, 0.85).CGColor;
        _cursorRingLayer.backgroundColor = fc_rgb(237, 237, 237, 0.14).CGColor;
        _cursorRingLayer.hidden = YES;
        [self.layer addSublayer:_cursorRingLayer];
        [self syncBackingScale];
    }
    return self;
}

- (AVSampleBufferDisplayLayer *)displayLayer { return _displayLayer; }
- (CALayer *)cursorRingLayer { return _cursorRingLayer; }

- (void)syncBackingScale {
    CGFloat scale = self.window.backingScaleFactor;
    if (scale <= 0.0) {
        NSScreen *scr = self.window.screen ?: [NSScreen mainScreen];
        scale = (scr && scr.backingScaleFactor > 0.0) ? scr.backingScaleFactor : 2.0;
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    self.layer.contentsScale = scale;
    _displayLayer.contentsScale = scale;
    _cursorRingLayer.contentsScale = scale;
    [CATransaction commit];
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    [self syncBackingScale];
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    [self syncBackingScale];
}

- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)canBecomeKeyView { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (void)layout {
    [super layout];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _displayLayer.frame = self.bounds;
    [CATransaction commit];
    [self syncBackingScale];
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) {
        [self removeTrackingArea:_trackingArea];
        _trackingArea = nil;
    }
    NSTrackingAreaOptions opts = NSTrackingMouseMoved |
                                 NSTrackingMouseEnteredAndExited |
                                 NSTrackingCursorUpdate |
                                 NSTrackingActiveInKeyWindow |
                                 NSTrackingInVisibleRect;
    _trackingArea = [[NSTrackingArea alloc] initWithRect:self.bounds
                                                 options:opts
                                                   owner:self
                                                userInfo:nil];
    [self addTrackingArea:_trackingArea];
}

- (void)mouseMoved:(NSEvent *)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    [self.controller handlePointerPositionInView:pt];
    [self.controller handleMouseEvent:event kind:MD_MOUSE_MOVE_ABS button:MD_BTN_NONE];
}
- (void)mouseDragged:(NSEvent *)event {
    [self.controller applyActiveCursor];
    [self.controller handleMouseEvent:event kind:MD_MOUSE_MOVE_ABS button:MD_BTN_LEFT];
}
- (void)rightMouseDragged:(NSEvent *)event {
    [self.controller applyActiveCursor];
    [self.controller handleMouseEvent:event kind:MD_MOUSE_MOVE_ABS button:MD_BTN_RIGHT];
}
- (void)otherMouseDragged:(NSEvent *)event {
    [self.controller applyActiveCursor];
    [self.controller handleMouseEvent:event kind:MD_MOUSE_MOVE_ABS button:MD_BTN_MIDDLE];
}
- (void)mouseDown:(NSEvent *)event {
    [self.window makeFirstResponder:self];
    [self.controller applyActiveCursor];
    [self.controller handleMouseEvent:event kind:MD_MOUSE_DOWN button:MD_BTN_LEFT];
}
- (void)mouseUp:(NSEvent *)event {
    [self.controller handleMouseEvent:event kind:MD_MOUSE_UP button:MD_BTN_LEFT];
}
- (void)rightMouseDown:(NSEvent *)event {
    [self.window makeFirstResponder:self];
    [self.controller handleMouseEvent:event kind:MD_MOUSE_DOWN button:MD_BTN_RIGHT];
}
- (void)rightMouseUp:(NSEvent *)event {
    [self.controller handleMouseEvent:event kind:MD_MOUSE_UP button:MD_BTN_RIGHT];
}
- (void)otherMouseDown:(NSEvent *)event {
    [self.window makeFirstResponder:self];
    [self.controller handleMouseEvent:event kind:MD_MOUSE_DOWN button:MD_BTN_MIDDLE];
}
- (void)otherMouseUp:(NSEvent *)event {
    [self.controller handleMouseEvent:event kind:MD_MOUSE_UP button:MD_BTN_MIDDLE];
}
- (void)mouseExited:(NSEvent *)event {
    (void)event;
    [self.controller handlePointerExited];
}
- (void)cursorUpdate:(NSEvent *)event {
    (void)event;
    [self.controller applyActiveCursor];
}
- (void)scrollWheel:(NSEvent *)event {
    [self.controller handleScrollEvent:event];
}
- (void)keyDown:(NSEvent *)event {
    [self.controller handleKeyEvent:event isDown:YES];
}
- (void)keyUp:(NSEvent *)event {
    [self.controller handleKeyEvent:event isDown:NO];
}
- (void)flagsChanged:(NSEvent *)event {
    [self.controller handleFlagsChanged:event];
}
- (BOOL)performKeyEquivalent:(NSEvent *)event {
    if (!self.window.isKeyWindow) return NO;
    NSEventModifierFlags mods = event.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask;
    /* Keep Cmd+Ctrl+F for native Full Screen toggle and Ctrl+Option+Esc as escape hatch. */
    if (event.keyCode == kVK_Escape &&
        (mods & NSEventModifierFlagControl) &&
        (mods & NSEventModifierFlagOption)) {
        [self.controller escapeShortcutCapture];
        return YES;
    }
    if (event.keyCode == kVK_ANSI_F &&
        (mods & NSEventModifierFlagCommand) &&
        (mods & NSEventModifierFlagControl)) {
        [self.controller toggleFullScreenSafe];
        return YES;
    }
    if (event.keyCode == kVK_ANSI_W &&
        (mods & NSEventModifierFlagCommand) != 0u &&
        [self.controller isAndroidHost]) {
        [self.controller closeViewer];
        return YES;
    }
    /* Forward Command shortcuts (Cmd+C, Cmd+V, Cmd+W, Cmd+T, Cmd+Z, etc.) directly to the remote host. */
    if ((mods & NSEventModifierFlagCommand) != 0u) {
        [self.controller handleKeyEvent:event isDown:YES];
        [self.controller handleKeyEvent:event isDown:NO];
        return YES;
    }
    return [super performKeyEquivalent:event];
}

@end

/* CGEventTap callback for capturing macOS system shortcuts (Cmd+Tab, Cmd+Space, etc.) while focused. */
static CGEventRef fc_viewer_event_tap_cb(CGEventTapProxy proxy,
                                         CGEventType type,
                                         CGEventRef event,
                                         void *refcon) {
    (void)proxy;
    FcScreenViewerController *ctrl = (__bridge FcScreenViewerController *)refcon;
    if (!ctrl) return event;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        [ctrl reenableEventTap];
        return event;
    }
    if (type != kCGEventKeyDown && type != kCGEventKeyUp && type != kCGEventFlagsChanged) {
        return event;
    }

    uint16_t kc = (uint16_t)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    CGEventFlags cg_flags = CGEventGetFlags(event);

    /* Guaranteed escape hatch: Ctrl + Option + Esc always releases capture and shows toolbar. */
    if (type == kCGEventKeyDown && kc == kVK_Escape &&
        (cg_flags & kCGEventFlagMaskControl) &&
        (cg_flags & kCGEventFlagMaskAlternate)) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [ctrl escapeShortcutCapture];
        });
        return NULL;
    }

    /* Keep Cmd+Ctrl+F for native macOS Full Screen toggle. */
    if (type == kCGEventKeyDown && kc == kVK_ANSI_F &&
        (cg_flags & kCGEventFlagMaskCommand) &&
        (cg_flags & kCGEventFlagMaskControl)) {
        return event;
    }

    /* Only intercept when our viewer window is active & key and capture is enabled. */
    NSEvent *ns_ev = [NSEvent eventWithCGEvent:event];
    if (!ns_ev) return event;

    BOOL should_intercept = NO;
    if ([NSApp isActive]) {
        NSWindow *key_win = [NSApp keyWindow];
        if (key_win != nil && key_win.delegate == (id<NSWindowDelegate>)ctrl) {
            should_intercept = YES;
        }
    }
    if (!should_intercept) return event;

    /* Intercept system shortcuts carrying Command (Cmd+Tab, Cmd+Space, Cmd+H, Cmd+Q, Cmd+M). */
    if ((cg_flags & kCGEventFlagMaskCommand) != 0u &&
        (kc == kVK_Tab || kc == kVK_Space || kc == kVK_ANSI_H ||
         kc == kVK_ANSI_Q || kc == kVK_ANSI_M || kc == kVK_ANSI_W)) {
        uint8_t md_mods = cg_modifiers_to_md(cg_flags);
        BOOL is_down = (type == kCGEventKeyDown);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (is_down) {
                [ctrl handleKeyEvent:ns_ev isDown:YES];
            } else if (type == kCGEventKeyUp) {
                [ctrl handleKeyEvent:ns_ev isDown:NO];
            }
        });
        (void)md_mods;
        return NULL;
    }
    return event;
}

static void ui_viewer_on_frame(void *ctx,
                               const uint8_t *annexb,
                               size_t len,
                               uint32_t frame_id,
                               uint64_t pts_us,
                               MdVideoCodec codec,
                               uint16_t width,
                               uint16_t height,
                               uint8_t flags);
static void ui_viewer_on_state(void *ctx,
                               const char *phase,
                               const char *platform,
                               const char *host_name,
                               const char *error_msg);
static void ui_viewer_on_clipboard(void *ctx, const char *utf8, size_t len);
static void ui_viewer_on_cursor(void *ctx, uint16_t nx, uint16_t ny, uint16_t dw, uint16_t dh);
static void ui_viewer_on_cursor_shape(void *ctx,
                                      bool visible,
                                      uint8_t fmt,
                                      uint16_t w,
                                      uint16_t h,
                                      uint16_t hx,
                                      uint16_t hy,
                                      uint32_t sid,
                                      const uint8_t *bgra,
                                      size_t bgra_len);
static void ui_viewer_on_audio(void *ctx,
                               const uint8_t *audio_data,
                               size_t audio_len,
                               uint32_t seq,
                               uint64_t pts_us,
                               uint32_t sample_rate,
                               uint8_t channels,
                               uint8_t format,
                               uint16_t frame_samples);
static void ui_viewer_on_android_state(void *ctx,
                                       bool screen_off,
                                       uint8_t capture_mode,
                                       bool locked);

enum FcAndroidNavGlyph : NSInteger {
    FC_ANDROID_NAV_BACK    = 0,
    FC_ANDROID_NAV_HOME    = 1,
    FC_ANDROID_NAV_RECENTS = 2,
};

static NSImage *make_android_nav_icon(FcAndroidNavGlyph glyph) {
    const NSSize sz = NSMakeSize(18.0, 18.0);
    NSImage *img = [NSImage imageWithSize:sz flipped:NO drawingHandler:^BOOL(NSRect dstRect) {
        (void)dstRect;
        NSColor *ink = fc_rgb(237, 237, 237, 1.0);
        [ink setStroke];

        NSBezierPath *path = nil;
        switch (glyph) {
            case FC_ANDROID_NAV_BACK: {
                /* Classic Android left-pointing triangle outline (~12.4x14.0 pt outer ink). */
                path = [NSBezierPath bezierPath];
                [path moveToPoint:NSMakePoint(2.85, 9.0)];
                [path lineToPoint:NSMakePoint(13.45, 15.1)];
                [path lineToPoint:NSMakePoint(13.45, 2.9)];
                [path closePath];
                break;
            }
            case FC_ANDROID_NAV_HOME: {
                /* Classic Android circle outline (14.0 pt outer diameter, 12.25 pt centerline). */
                path = [NSBezierPath bezierPathWithOvalInRect:NSMakeRect(2.875, 2.875, 12.25, 12.25)];
                break;
            }
            case FC_ANDROID_NAV_RECENTS: {
                /* Classic Android rounded-square outline (13.0x13.0 pt outer ink, ~2.5 pt outer radius). */
                path = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(3.375, 3.375, 11.25, 11.25)
                                                       xRadius:1.75
                                                       yRadius:1.75];
                break;
            }
        }
        if (path) {
            path.lineWidth = 1.75;
            path.lineCapStyle = NSLineCapStyleRound;
            path.lineJoinStyle = NSLineJoinStyleRound;
            [path stroke];
        }
        return YES;
    }];
    [img setTemplate:NO];
    return img;
}

@interface FcAndroidNavButton : NSButton {
    NSTrackingArea *_hoverArea;
    BOOL _hovered;
    BOOL _pressed;
}
- (void)updateSurfaceColorAnimated:(BOOL)animated;
@end

@implementation FcAndroidNavButton

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.bordered = NO;
        self.title = @"";
        self.imagePosition = NSImageOnly;
        self.imageScaling = NSImageScaleNone;
        [self setButtonType:NSButtonTypeMomentaryChange];
        self.wantsLayer = YES;
        self.layer.cornerRadius = 10.0;
        self.layer.borderWidth = 0.0;
        self.layer.backgroundColor = fc_rgb(0, 0, 0, 0.0).CGColor;
    }
    return self;
}

- (void)updateSurfaceColorAnimated:(BOOL)animated {
    CGColorRef bg = fc_rgb(0, 0, 0, 0.0).CGColor;
    if (_pressed) {
        bg = fc_rgb(38, 38, 38, 1.0).CGColor; /* #262626 high */
    } else if (_hovered) {
        bg = fc_rgb(27, 27, 27, 1.0).CGColor; /* #1b1b1b raised */
    }
    [CATransaction begin];
    [CATransaction setAnimationDuration:(animated && !_pressed) ? 0.10 : 0.0];
    self.layer.backgroundColor = bg;
    [CATransaction commit];
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_hoverArea) {
        [self removeTrackingArea:_hoverArea];
        _hoverArea = nil;
    }
    _hoverArea = [[NSTrackingArea alloc] initWithRect:self.bounds
                                              options:(NSTrackingMouseEnteredAndExited |
                                                       NSTrackingActiveAlways |
                                                       NSTrackingInVisibleRect)
                                                owner:self
                                             userInfo:nil];
    [self addTrackingArea:_hoverArea];
}

- (void)mouseEntered:(NSEvent *)event {
    [super mouseEntered:event];
    _hovered = YES;
    [self updateSurfaceColorAnimated:YES];
}

- (void)mouseExited:(NSEvent *)event {
    [super mouseExited:event];
    _hovered = NO;
    [self updateSurfaceColorAnimated:YES];
}

- (void)mouseDown:(NSEvent *)event {
    _pressed = YES;
    [self updateSurfaceColorAnimated:NO];
    [super mouseDown:event];
    _pressed = NO;
    if (self.window) {
        NSPoint pt = [self convertPoint:[self.window mouseLocationOutsideOfEventStream] fromView:nil];
        _hovered = NSPointInRect(pt, self.bounds);
    } else {
        _hovered = NO;
    }
    [self updateSurfaceColorAnimated:YES];
}

- (void)viewWillMoveToWindow:(NSWindow *)newWindow {
    [super viewWillMoveToWindow:newWindow];
    if (!newWindow) {
        _hovered = NO;
        _pressed = NO;
        [self updateSurfaceColorAnimated:NO];
    }
}

@end

static FcAndroidNavButton *make_android_nav_btn(FcAndroidNavGlyph glyph,
                                                NSString *label,
                                                id target,
                                                SEL action) {
    FcAndroidNavButton *b = [[FcAndroidNavButton alloc]
        initWithFrame:NSMakeRect(0.0, 0.0, kFcAndroidNavBtnW, kFcAndroidNavBtnH)];
    NSImage *icon = make_android_nav_icon(glyph);
    b.image = icon;
    b.alternateImage = icon;
    b.target = target;
    b.action = action;
    b.toolTip = label;
    b.accessibilityLabel = label;
    return b;
}

static void style_toolbar_btn(NSButton *b, NSString *title, BOOL danger, CGFloat height) {
    b.title = title;
    b.layer.backgroundColor = danger ? fc_rgb(184, 50, 61, 0.22).CGColor : fc_rgb(27, 27, 27, 1.0).CGColor;
    NSColor *fg = danger ? fc_rgb(255, 107, 120, 1.0) : fc_rgb(237, 237, 237, 1.0);
    b.font = [NSFont systemFontOfSize:12.0 weight:NSFontWeightMedium];
    b.attributedTitle = [[NSAttributedString alloc] initWithString:title
                                                        attributes:@{
                                                            NSFontAttributeName : b.font,
                                                            NSForegroundColorAttributeName : fg
                                                        }];
    [b sizeToFit];
    NSRect f = b.frame;
    f.size.width += 24.0;
    f.size.height = height;
    b.frame = f;
}

static NSButton *make_toolbar_btn(NSString *title, id target, SEL action, BOOL danger) {
    NSButton *b = [[NSButton alloc] initWithFrame:NSZeroRect];
    b.target = target;
    b.action = action;
    b.bordered = NO;
    b.wantsLayer = YES;
    b.layer.cornerRadius = 8.0;
    style_toolbar_btn(b, title, danger, 32.0);
    return b;
}

static void style_toggle_btn(NSButton *b, NSString *title, BOOL active) {
    CGFloat curH = (b.frame.size.height >= 32.0) ? b.frame.size.height : 32.0;
    b.title = title;
    b.layer.backgroundColor = active ? fc_rgb(237, 237, 237, 1.0).CGColor : fc_rgb(27, 27, 27, 1.0).CGColor;
    NSColor *fg = active ? fc_rgb(15, 15, 15, 1.0) : fc_rgb(237, 237, 237, 1.0);
    b.font = [NSFont systemFontOfSize:12.0 weight:NSFontWeightMedium];
    b.attributedTitle = [[NSAttributedString alloc] initWithString:title
                                                        attributes:@{
                                                            NSFontAttributeName : b.font,
                                                            NSForegroundColorAttributeName : fg
                                                        }];
    [b sizeToFit];
    NSRect f = b.frame;
    f.size.width += 24.0;
    f.size.height = curH;
    b.frame = f;
}

@implementation FcScreenViewerController

- (instancetype)initWithConfig:(const FcMacViewerConfig *)cfg
                    uiCallback:(FcViewerUiEventFn)cb
                         uiCtx:(void *)ctx {
    self = [super init];
    if (self) {
        _cfg = *cfg;
        _uiCb = cb;
        _uiCtx = ctx;
        _session = NULL;
        pthread_mutex_init(&_decodeMu, NULL);
        dispatch_queue_attr_t decAttr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        _decodeQueue = dispatch_queue_create("com.fastcontrol.viewer.decode", decAttr);
        _decodeQueued.store(0u, std::memory_order_relaxed);
        _lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
        _decodeForceFlush.store(false, std::memory_order_relaxed);
        bool initAndroid = (cfg->host_platform[0] != '\0' &&
                            strcasecmp(cfg->host_platform, "android") == 0);
        if (initAndroid) {
            if (_cfg.target_fps == 0u) _cfg.target_fps = 120u;
            _cfg.open_fullscreen = false;
        }
        _awaitingKeyframe.store(true, std::memory_order_relaxed);
        _lastIdrReqUs.store(0u, std::memory_order_relaxed);
        _hasShownFirstFrame.store(false, std::memory_order_relaxed);
        _videoW.store(initAndroid ? 1080u : (cfg->target_width ? cfg->target_width : 1920u),
                      std::memory_order_relaxed);
        _videoH.store(initAndroid ? 2400u : (cfg->target_height ? cfg->target_height : 1080u),
                      std::memory_order_relaxed);
        _hostMaxFps.store(120u, std::memory_order_relaxed);
        _closing.store(false, std::memory_order_relaxed);
        _isWindowsHost.store(false, std::memory_order_relaxed);
        _isAndroidHost.store(initAndroid, std::memory_order_relaxed);
        _androidScreenOff.store(false, std::memory_order_relaxed);
        _swapCmdCtrl.store(initAndroid, std::memory_order_relaxed);
        _captureShortcuts.store(false, std::memory_order_relaxed);
        _cursorHighlight.store(cfg->cursor_highlight, std::memory_order_relaxed);
        _syncClipboard.store(cfg->sync_clipboard, std::memory_order_relaxed);
        _streamAudio.store(cfg->stream_audio, std::memory_order_relaxed);
        _toolbarVisible = YES;
        _keepOnTop = initAndroid ? YES : NO;
        _scrollPendingDx = 0;
        _scrollPendingDy = 0;
        _scrollPendingMods = 0u;
        _scrollPendingPhase = 0u;
        _scrollHasPending = NO;
        _scrollFlushTimer = nil;
        _cursorHidden = NO;
        _hasClientCursor = NO;
        _remoteCursorVisible = YES;
        _pointerInsideVideo = NO;
        _remoteCursorShapeId = 0u;
        _remoteCursor = nil;
        _lastFittedVideoW = 0u;
        _lastFittedVideoH = 0u;
        _androidCaptureMode = MD_ANDROID_CAPTURE_UNKNOWN;
        _androidLocked = NO;
        _enteredInitialFullScreen = NO;
        _enteringFullScreen = NO;
        _exitingFullScreen = NO;
        _pendingCloseAfterExitFS = NO;
        _lastPasteboardCount = [NSPasteboard generalPasteboard].changeCount;
        _heldMouseButtons = 0u;
        _eventTap = NULL;
        _eventTapSource = NULL;
        _connectGroup = dispatch_group_create();
        if (cfg->target_width == 0u && cfg->target_height == 0u) {
            _resMode = FC_RES_NATIVE;
        } else if (cfg->target_width <= 1920u && cfg->target_height <= 1080u) {
            _resMode = FC_RES_1080P;
        } else if (cfg->target_width <= 2560u && cfg->target_height <= 1600u) {
            _resMode = FC_RES_1600P;
        } else {
            _resMode = FC_RES_NATIVE;
        }
        std::memset(&_appliedStreamCfg, 0, sizeof(_appliedStreamCfg));
        _hasAppliedStreamCfg = NO;
    }
    return self;
}

- (void)dealloc {
    [self teardownResources];
    pthread_mutex_destroy(&_decodeMu);
}

- (BOOL)isAndroidHost {
    return _isAndroidHost.load(std::memory_order_relaxed) ? YES : NO;
}

- (void)applyWindowFloatingPolicy {
    if (!_window) return;
    bool isAndroid = _isAndroidHost.load(std::memory_order_relaxed);
    BOOL isFS = ((_window.styleMask & NSWindowStyleMaskFullScreen) != 0);
    if (isAndroid && _keepOnTop && !isFS) {
        _window.collectionBehavior =
            NSWindowCollectionBehaviorMoveToActiveSpace | NSWindowCollectionBehaviorFullScreenAuxiliary;
        _window.level = NSFloatingWindowLevel;
    } else {
        _window.level = NSNormalWindowLevel;
        _window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    }
    NSButton *cBtn = [_window standardWindowButton:NSWindowCloseButton];
    NSButton *mBtn = [_window standardWindowButton:NSWindowMiniaturizeButton];
    NSButton *zBtn = [_window standardWindowButton:NSWindowZoomButton];
    BOOL hideTraffic = isAndroid ? YES : NO;
    if (cBtn) cBtn.hidden = hideTraffic;
    if (mBtn) mBtn.hidden = hideTraffic;
    if (zBtn) zBtn.hidden = hideTraffic;
}

- (void)applyChromeContainerMode {
    if (!_window || !_canvasView) return;
    bool isAndroid = _isAndroidHost.load(std::memory_order_relaxed);
    [self applyWindowFloatingPolicy];
    if (isAndroid) {
        [_hideBarTimer invalidate];
        _hideBarTimer = nil;
        _toolbarPill.hidden = YES;
        _androidHeaderBar.hidden = NO;
        _androidDockBar.hidden = NO;

        if (_statusDot.superview != _androidHeaderBar) [_androidHeaderBar addSubview:_statusDot];
        if (_hostLabel.superview != _androidHeaderBar) [_androidHeaderBar addSubview:_hostLabel];
        if (_statsLabel.superview != _androidHeaderBar) [_androidHeaderBar addSubview:_statsLabel];
        if (_streamMenuBtn.superview != _androidHeaderBar) [_androidHeaderBar addSubview:_streamMenuBtn];
        if (_disconnectBtn.superview != _androidHeaderBar) [_androidHeaderBar addSubview:_disconnectBtn];

        if (_backBtn.superview != _androidDockBar) [_androidDockBar addSubview:_backBtn];
        if (_homeBtn.superview != _androidDockBar) [_androidDockBar addSubview:_homeBtn];
        if (_recentsBtn.superview != _androidDockBar) [_androidDockBar addSubview:_recentsBtn];
        if (_screenOffBtn.superview != _androidDockBar) [_androidDockBar addSubview:_screenOffBtn];
        if (_phoneMenuBtn.superview != _androidDockBar) [_androidDockBar addSubview:_phoneMenuBtn];

        style_toolbar_btn(_disconnectBtn, @"Close", YES, 32.0);
        style_toolbar_btn(_streamMenuBtn, @"Stream", NO, 32.0);
        style_toolbar_btn(_phoneMenuBtn, @"Phone", NO, 36.0);
        NSRect sf = _screenOffBtn.frame;
        sf.size.height = 36.0;
        _screenOffBtn.frame = sf;
        style_toggle_btn(_screenOffBtn, @"Screen Off",
                         _androidScreenOff.load(std::memory_order_relaxed) ? YES : NO);
    } else {
        _androidHeaderBar.hidden = YES;
        _androidDockBar.hidden = YES;
        _toolbarPill.hidden = NO;

        if (_statusDot.superview != _toolbarPill) [_toolbarPill addSubview:_statusDot];
        if (_hostLabel.superview != _toolbarPill) [_toolbarPill addSubview:_hostLabel];
        if (_statsLabel.superview != _toolbarPill) [_toolbarPill addSubview:_statsLabel];
        if (_streamMenuBtn.superview != _toolbarPill) [_toolbarPill addSubview:_streamMenuBtn];
        if (_disconnectBtn.superview != _toolbarPill) [_toolbarPill addSubview:_disconnectBtn];
        style_toolbar_btn(_disconnectBtn, @"Disconnect", YES, 32.0);
    }
}

- (void)buildWindow {
    NSScreen *scr = [NSScreen mainScreen];
    NSRect vis = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1440, 900);
    bool isAndroid = _isAndroidHost.load(std::memory_order_relaxed);
    CGFloat w = 0.0;
    CGFloat h = 0.0;
    NSRect frame = NSZeroRect;
    if (isAndroid) {
        double aspect = 1080.0 / 2400.0;
        CGFloat maxVidH = std::min((CGFloat)760.0, vis.size.height * 0.88 - kFcAndroidChromeH);
        CGFloat vidW = std::round(maxVidH * aspect);
        w = std::max((CGFloat)392.0, vidW);
        CGFloat vidH = std::min(maxVidH, std::round(w / aspect));
        h = std::min(vis.size.height * 0.90, vidH + kFcAndroidChromeH);

        /* Position phone sidekick cleanly beside the main FastControl window when space allows
         * instead of burying it dead-center behind _mainWindow. */
        CGFloat ox = vis.origin.x + vis.size.width - w - 16.0;
        CGFloat oy = vis.origin.y + std::round((vis.size.height - h) * 0.5);
        for (NSWindow *aw in [NSApp windows]) {
            if (!aw.isVisible || aw.delegate == (id<NSWindowDelegate>)self) continue;
            if ([aw.title isEqualToString:@"FastControl"]) {
                CGFloat rightX = NSMaxX(aw.frame) + 16.0;
                CGFloat leftX = aw.frame.origin.x - w - 16.0;
                if (rightX + w <= NSMaxX(vis)) {
                    ox = rightX;
                } else if (leftX >= vis.origin.x) {
                    ox = leftX;
                }
                oy = std::max(vis.origin.y + 8.0,
                              std::min(NSMaxY(vis) - h - 8.0,
                                       NSMidY(aw.frame) - h * 0.5));
                break;
            }
        }
        frame = NSMakeRect(std::max(vis.origin.x, std::min(NSMaxX(vis) - w, ox)),
                           std::max(vis.origin.y, std::min(NSMaxY(vis) - h, oy)),
                           w, h);
    } else {
        w = std::min((CGFloat)1440.0, vis.size.width * 0.90);
        h = std::min((CGFloat)900.0, vis.size.height * 0.90);
        frame = NSMakeRect(vis.origin.x + (vis.size.width - w) * 0.5,
                           vis.origin.y + (vis.size.height - h) * 0.5,
                           w, h);
    }

    NSWindowStyleMask mask = NSWindowStyleMaskTitled |
                             NSWindowStyleMaskClosable |
                             NSWindowStyleMaskMiniaturizable |
                             NSWindowStyleMaskResizable |
                             NSWindowStyleMaskFullSizeContentView;
    _window = [[NSWindow alloc] initWithContentRect:frame
                                          styleMask:mask
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    _window.releasedWhenClosed = NO;
    _window.delegate = self;
    _window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    _window.backgroundColor = isAndroid ? fc_rgb(10, 10, 10, 1.0) : NSColor.blackColor;
    _window.titleVisibility = NSWindowTitleHidden;
    _window.titlebarAppearsTransparent = YES;
    _window.minSize = isAndroid ? NSMakeSize(360, 560) : NSMakeSize(640, 400);
    _window.acceptsMouseMovedEvents = YES;
    _window.title = [NSString stringWithFormat:@"%s - Live Screen",
                     _cfg.host_name[0] ? _cfg.host_name : "FastControl"];

    NSView *root = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
    root.wantsLayer = YES;
    root.layer.backgroundColor = (isAndroid ? fc_rgb(10, 10, 10, 1.0) : NSColor.blackColor).CGColor;
    _window.contentView = root;

    _canvasView = [[FcRemoteCanvasView alloc] initWithFrame:root.bounds];
    _canvasView.controller = self;
    _canvasView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [root addSubview:_canvasView];

    _centerStatusLabel = [NSTextField labelWithString:@"Connecting To Live Screen"];
    _centerStatusLabel.font = [NSFont systemFontOfSize:16.0 weight:NSFontWeightMedium];
    _centerStatusLabel.textColor = fc_rgb(237, 237, 237, 0.9);
    _centerStatusLabel.alignment = NSTextAlignmentCenter;
    _centerStatusLabel.translatesAutoresizingMaskIntoConstraints = NO;
    [_canvasView addSubview:_centerStatusLabel];

    /* External Android top header bar (48 px, #131313 surface, 1 px #1f1f1f bottom hairline, draggable). */
    _androidHeaderBar = [[FcDraggableHeaderView alloc] initWithFrame:NSMakeRect(0, h - kFcAndroidHeaderH, w, kFcAndroidHeaderH)];
    _androidHeaderBar.wantsLayer = YES;
    _androidHeaderBar.layer.backgroundColor = fc_rgb(19, 19, 19, 1.0).CGColor;
    _androidHeaderBar.hidden = !isAndroid;
    [root addSubview:_androidHeaderBar];

    _androidHeaderLine = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, w, 1.0)];
    _androidHeaderLine.wantsLayer = YES;
    _androidHeaderLine.layer.backgroundColor = fc_rgb(31, 31, 31, 1.0).CGColor;
    [_androidHeaderBar addSubview:_androidHeaderLine];

    /* External Android bottom control dock (52 px, #131313 surface, 1 px #1f1f1f top hairline). */
    _androidDockBar = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, w, kFcAndroidDockH)];
    _androidDockBar.wantsLayer = YES;
    _androidDockBar.layer.backgroundColor = fc_rgb(19, 19, 19, 1.0).CGColor;
    _androidDockBar.hidden = !isAndroid;
    [root addSubview:_androidDockBar];

    _androidDockLine = [[NSView alloc] initWithFrame:NSMakeRect(0, kFcAndroidDockH - 1.0, w, 1.0)];
    _androidDockLine.wantsLayer = YES;
    _androidDockLine.layer.backgroundColor = fc_rgb(31, 31, 31, 1.0).CGColor;
    [_androidDockBar addSubview:_androidDockLine];

    /* Desktop floating top pill toolbar: #131313 fill, 1px #1f1f1f hairline, 12px radius, 44px height. */
    _toolbarPill = [[NSView alloc] initWithFrame:NSMakeRect(0, h - 56, 720, 44)];
    _toolbarPill.wantsLayer = YES;
    _toolbarPill.layer.backgroundColor = fc_rgb(19, 19, 19, 0.96).CGColor;
    _toolbarPill.layer.borderColor = fc_rgb(31, 31, 31, 1.0).CGColor;
    _toolbarPill.layer.borderWidth = 1.0;
    _toolbarPill.layer.cornerRadius = 12.0;
    _toolbarPill.hidden = isAndroid;
    [root addSubview:_toolbarPill];

    _statusDot = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 8, 8)];
    _statusDot.wantsLayer = YES;
    _statusDot.layer.cornerRadius = 4.0;
    _statusDot.layer.backgroundColor = fc_rgb(233, 176, 79, 1.0).CGColor;
    [_toolbarPill addSubview:_statusDot];

    _hostLabel = [NSTextField labelWithString:[NSString stringWithUTF8String:_cfg.host_name[0] ? _cfg.host_name : "Computer"]];
    _hostLabel.font = [NSFont systemFontOfSize:14.0 weight:NSFontWeightBold];
    _hostLabel.textColor = fc_rgb(237, 237, 237, 1.0);
    _hostLabel.lineBreakMode = NSLineBreakByTruncatingTail;
    [_toolbarPill addSubview:_hostLabel];

    _statsLabel = [NSTextField labelWithString:@"Connecting"];
    _statsLabel.font = [NSFont monospacedSystemFontOfSize:12.0 weight:NSFontWeightRegular];
    _statsLabel.textColor = fc_rgb(161, 161, 161, 1.0);
    _statsLabel.lineBreakMode = NSLineBreakByClipping;
    [_toolbarPill addSubview:_statsLabel];

    _backBtn = make_android_nav_btn(FC_ANDROID_NAV_BACK, @"Back", self, @selector(onAndroidBack:));
    [_androidDockBar addSubview:_backBtn];

    _homeBtn = make_android_nav_btn(FC_ANDROID_NAV_HOME, @"Home", self, @selector(onAndroidHome:));
    [_androidDockBar addSubview:_homeBtn];

    _recentsBtn = make_android_nav_btn(FC_ANDROID_NAV_RECENTS, @"Recents", self, @selector(onAndroidRecents:));
    [_androidDockBar addSubview:_recentsBtn];

    _screenOffBtn = make_toolbar_btn(@"Screen Off", self, @selector(onAndroidToggleScreenOff:), NO);
    style_toggle_btn(_screenOffBtn, @"Screen Off", NO);
    _screenOffBtn.toolTip = @"Turn Off Phone Display While Streaming";
    [_toolbarPill addSubview:_screenOffBtn];

    _phoneMenuBtn = make_toolbar_btn(@"Phone", self, @selector(onAndroidPhoneMenu:), NO);
    _phoneMenuBtn.toolTip = @"Phone Power, Volume, And Notifications";
    [_toolbarPill addSubview:_phoneMenuBtn];

    _streamMenuBtn = make_toolbar_btn(@"Stream", self, @selector(onStreamMenu:), NO);
    [_toolbarPill addSubview:_streamMenuBtn];

    _audioBtn = make_toolbar_btn(@"Audio", self, @selector(onToggleAudio:), NO);
    style_toggle_btn(_audioBtn, @"Audio", _streamAudio.load(std::memory_order_relaxed) ? YES : NO);
    _audioBtn.toolTip = @"Stream Remote System Audio To This Mac";
    [_toolbarPill addSubview:_audioBtn];

    _swapBtn = make_toolbar_btn(@"Swap Cmd/Ctrl", self, @selector(onToggleSwapCmdCtrl:), NO);
    _swapBtn.hidden = YES;
    [_toolbarPill addSubview:_swapBtn];

    _shortcutBtn = make_toolbar_btn(@"Shortcuts", self, @selector(onToggleShortcuts:), NO);
    _shortcutBtn.toolTip = @"Capture System Shortcuts Such As Cmd+Tab. Press Ctrl+Option+Esc To Release.";
    _shortcutBtn.hidden = isAndroid;
    [_toolbarPill addSubview:_shortcutBtn];

    _fullScreenBtn = make_toolbar_btn(@"Full Screen", self, @selector(onToggleFullScreen:), NO);
    [_toolbarPill addSubview:_fullScreenBtn];

    _disconnectBtn = make_toolbar_btn(isAndroid ? @"Close" : @"Disconnect", self, @selector(onDisconnect:), YES);
    [_toolbarPill addSubview:_disconnectBtn];

    [NSLayoutConstraint activateConstraints:@[
        [_centerStatusLabel.centerXAnchor constraintEqualToAnchor:_canvasView.centerXAnchor],
        [_centerStatusLabel.centerYAnchor constraintEqualToAnchor:_canvasView.centerYAnchor]
    ]];

    [self applyChromeContainerMode];
    [self layoutToolbar];
}

- (void)layoutToolbar {
    if (!_window) return;
    NSRect bounds = _window.contentView.bounds;
    bool isAndroid = _isAndroidHost.load(std::memory_order_relaxed);

    if (isAndroid) {
        CGFloat w = bounds.size.width;
        CGFloat h = bounds.size.height;
        CGFloat canvasH = std::max((CGFloat)1.0, h - kFcAndroidChromeH);

        _androidHeaderBar.frame = NSMakeRect(0.0, h - kFcAndroidHeaderH, w, kFcAndroidHeaderH);
        _androidHeaderLine.frame = NSMakeRect(0.0, 0.0, w, 1.0);
        _canvasView.frame = NSMakeRect(0.0, kFcAndroidDockH, w, canvasH);
        _androidDockBar.frame = NSMakeRect(0.0, 0.0, w, kFcAndroidDockH);
        _androidDockLine.frame = NSMakeRect(0.0, kFcAndroidDockH - 1.0, w, 1.0);

        /* Band 1: Top Header Bar (48 px, 12 px outer padding, 8 px gaps, Stream + Close on right). */
        const CGFloat padX = 12.0;
        const CGFloat gap = 8.0;
        const CGFloat hdrMidY = kFcAndroidHeaderH * 0.5;
        [_streamMenuBtn sizeToFit];
        [_disconnectBtn sizeToFit];
        CGFloat closeW = std::max((CGFloat)56.0, _disconnectBtn.frame.size.width + 24.0);
        CGFloat streamW = std::max((CGFloat)64.0, _streamMenuBtn.frame.size.width + 24.0);
        CGFloat closeX = w - padX - closeW;
        CGFloat streamX = closeX - gap - streamW;
        _disconnectBtn.hidden = NO;
        _streamMenuBtn.hidden = NO;
        _disconnectBtn.frame = NSMakeRect(closeX, 8.0, closeW, 32.0);
        _streamMenuBtn.frame = NSMakeRect(streamX, 8.0, streamW, 32.0);

        CGFloat lx = padX;
        if (!_statusDot.hidden) {
            _statusDot.frame = NSMakeRect(lx, hdrMidY - 4.0, 8.0, 8.0);
            lx += 8.0 + gap;
        }
        CGFloat leftMaxX = std::max(lx, streamX - padX);
        [_hostLabel sizeToFit];
        [_statsLabel sizeToFit];
        CGFloat rawHostW = _hostLabel.frame.size.width + 2.0;
        CGFloat rawStatsW = _statsLabel.frame.size.width + 2.0;
        BOOL showStats = (w >= 420.0) && ((leftMaxX - lx) >= (std::min(rawHostW, (CGFloat)120.0) + gap + rawStatsW));
        _hostLabel.hidden = NO;
        _statsLabel.hidden = !showStats;
        if (showStats) {
            CGFloat availHostW = std::max((CGFloat)48.0, leftMaxX - lx - gap - rawStatsW);
            CGFloat hostW = std::min(rawHostW, availHostW);
            _hostLabel.frame = NSMakeRect(lx, hdrMidY - _hostLabel.frame.size.height * 0.5,
                                          hostW, _hostLabel.frame.size.height);
            lx += hostW + gap;
            _statsLabel.frame = NSMakeRect(lx, hdrMidY - _statsLabel.frame.size.height * 0.5,
                                           std::max((CGFloat)0.0, leftMaxX - lx),
                                           _statsLabel.frame.size.height);
        } else {
            CGFloat hostW = std::max((CGFloat)0.0, leftMaxX - lx);
            _hostLabel.frame = NSMakeRect(lx, hdrMidY - _hostLabel.frame.size.height * 0.5,
                                          hostW, _hostLabel.frame.size.height);
        }

        /* Band 3: Bottom Android Navigation Dock (52 px, #131313 surface, 1 px #1f1f1f top hairline).
         * Classic 3-button vector Android nav icons (Back, Home, Recents: 44x36 pt, 12 pt gap = 156 pt)
         * sit dead-center horizontally, with Screen Off on the left (>= 380 pt) and Phone on the right. */
        _backBtn.hidden = NO;
        _homeBtn.hidden = NO;
        _recentsBtn.hidden = NO;
        _phoneMenuBtn.hidden = NO;
        _audioBtn.hidden = YES;
        _fullScreenBtn.hidden = YES;
        _shortcutBtn.hidden = YES;
        _swapBtn.hidden = YES;

        auto dockTextBtnWidth = [](NSButton *b) -> CGFloat {
            [b sizeToFit];
            return std::max((CGFloat)56.0, b.frame.size.width + 24.0);
        };
        CGFloat bwScreenOff = dockTextBtnWidth(_screenOffBtn);
        CGFloat bwPhone = dockTextBtnWidth(_phoneMenuBtn);

        CGFloat navStartX = 0.0;
        CGFloat phoneX = 0.0;
        BOOL showScreenOff = NO;
        fc_android_dock_layout(w, bwScreenOff, bwPhone, &navStartX, &phoneX, &showScreenOff);

        const CGFloat dockBtnY = 8.0;
        _backBtn.frame = NSMakeRect(navStartX, dockBtnY, kFcAndroidNavBtnW, kFcAndroidNavBtnH);
        _homeBtn.frame = NSMakeRect(navStartX + kFcAndroidNavBtnW + kFcAndroidNavGap,
                                    dockBtnY, kFcAndroidNavBtnW, kFcAndroidNavBtnH);
        _recentsBtn.frame = NSMakeRect(navStartX + (kFcAndroidNavBtnW + kFcAndroidNavGap) * 2.0,
                                       dockBtnY, kFcAndroidNavBtnW, kFcAndroidNavBtnH);

        _phoneMenuBtn.frame = NSMakeRect(phoneX, dockBtnY, bwPhone, kFcAndroidNavBtnH);
        _screenOffBtn.hidden = !showScreenOff;
        if (showScreenOff) {
            _screenOffBtn.frame = NSMakeRect(kFcAndroidDockPadX, dockBtnY, bwScreenOff, kFcAndroidNavBtnH);
        }
        return;
    }

    if (!_toolbarPill) return;
    _canvasView.frame = bounds;
    CGFloat availW = std::max((CGFloat)200.0, bounds.size.width - 16.0);

    _backBtn.hidden = YES;
    _homeBtn.hidden = YES;
    _recentsBtn.hidden = YES;
    _screenOffBtn.hidden = YES;
    _phoneMenuBtn.hidden = YES;
    _shortcutBtn.hidden = NO;
    _audioBtn.hidden = NO;
    _fullScreenBtn.hidden = NO;
    _disconnectBtn.hidden = NO;
    _streamMenuBtn.hidden = NO;

    NSArray<NSButton *> *btns = @[_streamMenuBtn, _audioBtn, _swapBtn, _shortcutBtn, _fullScreenBtn, _disconnectBtn];

    /* Pre-measure intrinsic button widths once (idempotent via sizeToFit). */
    std::vector<CGFloat> baseBtnW(btns.count, 0.0);
    for (NSUInteger i = 0; i < btns.count; ++i) {
        [btns[i] sizeToFit];
        baseBtnW[i] = btns[i].frame.size.width;
    }
    [_hostLabel sizeToFit];
    CGFloat hostW = std::min((CGFloat)160.0, _hostLabel.frame.size.width + 2.0);
    [_statsLabel sizeToFit];
    CGFloat statsW = std::max((CGFloat)140.0, std::min((CGFloat)230.0, _statsLabel.frame.size.width + 4.0));

    BOOL showHost = YES;
    BOOL showStats = YES;
    CGFloat padX = 12.0;
    CGFloat btnGap = 8.0;
    CGFloat btnPad = 24.0;

    auto measureTotal = [&]() -> CGFloat {
        CGFloat w = padX;
        if (!_statusDot.hidden) w += 16.0;
        if (showHost) w += hostW + 12.0;
        if (showStats) w += statsW + 12.0;
        NSUInteger visibleBtns = 0;
        for (NSUInteger i = 0; i < btns.count; ++i) {
            if (btns[i].hidden) continue;
            w += baseBtnW[i] + btnPad;
            if (visibleBtns > 0) w += btnGap;
            visibleBtns++;
        }
        return w + padX;
    };

    if (measureTotal() > availW) showStats = NO;
    if (measureTotal() > availW) showHost = NO;
    if (measureTotal() > availW) { padX = 8.0; btnGap = 8.0; btnPad = 16.0; }

    _hostLabel.hidden = !showHost;
    _statsLabel.hidden = !showStats;

    CGFloat x = padX;
    const CGFloat midY = 22.0;

    if (!_statusDot.hidden) {
        _statusDot.frame = NSMakeRect(x, midY - 4.0, 8.0, 8.0);
        x += 16.0;
    }

    if (showHost) {
        _hostLabel.frame = NSMakeRect(x, midY - _hostLabel.frame.size.height * 0.5,
                                      hostW, _hostLabel.frame.size.height);
        x += hostW + 12.0;
    }

    if (showStats) {
        _statsLabel.frame = NSMakeRect(x, midY - _statsLabel.frame.size.height * 0.5,
                                       statsW, _statsLabel.frame.size.height);
        x += statsW + 12.0;
    }

    NSUInteger placed = 0;
    for (NSUInteger i = 0; i < btns.count; ++i) {
        NSButton *b = btns[i];
        if (b.hidden) continue;
        if (placed > 0) x += btnGap;
        CGFloat bw = baseBtnW[i] + btnPad;
        b.frame = NSMakeRect(x, 6.0, bw, 32.0);
        x += bw;
        placed++;
    }
    CGFloat totalW = x + padX;
    BOOL isFS = (_window.styleMask & NSWindowStyleMaskFullScreen) != 0;
    CGFloat topMargin = isFS ? 42.0 : 32.0;
    CGFloat y = _toolbarVisible ? (bounds.size.height - topMargin - 44.0) : (bounds.size.height + 16.0);
    _toolbarPill.frame = NSMakeRect(std::max((CGFloat)8.0, (bounds.size.width - totalW) * 0.5),
                                    y, totalW, 44.0);
}

- (void)resolveTargetWidth:(uint16_t *)outW
                    height:(uint16_t *)outH
            maxBitrateKbps:(uint16_t *)outKbps {
    bool isAndroid = _isAndroidHost.load(std::memory_order_relaxed);
    uint16_t tw = 0u;
    uint16_t th = 0u;
    if (_resMode == FC_RES_1600P) {
        tw = 2560u;
        th = 1600u;
    } else if (_resMode == FC_RES_1080P) {
        tw = 1920u;
        th = 1080u;
    }
    uint16_t kbps = 65000u;
    if (isAndroid) {
        kbps = (_cfg.preset == MD_QUALITY_LOW_BANDWIDTH) ? 8000u :
               (_cfg.preset == MD_QUALITY_BALANCED) ? 16000u : 24000u;
    } else {
        kbps = (_cfg.preset == MD_QUALITY_LOW_BANDWIDTH) ? 12000u :
               (_cfg.preset == MD_QUALITY_BALANCED) ? 32000u : 65000u;
    }
    if (outW) *outW = tw;
    if (outH) *outH = th;
    if (outKbps) *outKbps = kbps;
}

- (void)openAndConnect {
    [self buildWindow];

    bool isAndroid = _isAndroidHost.load(std::memory_order_relaxed);
    uint16_t initW = 0u;
    uint16_t initH = 0u;
    uint16_t initKbps = 65000u;
    [self resolveTargetWidth:&initW height:&initH maxBitrateKbps:&initKbps];
    _cfg.target_width = initW;
    _cfg.target_height = initH;
    _cfg.max_bitrate_kbps = initKbps;
    if (_cfg.target_fps == 0u) _cfg.target_fps = 120u;

    /* Seed applied stream config so the initial full-screen resize does not trigger a redundant reconfigure. */
    std::memset(&_appliedStreamCfg, 0, sizeof(_appliedStreamCfg));
    _appliedStreamCfg.target_width = _cfg.target_width;
    _appliedStreamCfg.target_height = _cfg.target_height;
    _appliedStreamCfg.target_fps = _cfg.target_fps;
    _appliedStreamCfg.max_bitrate_kbps = _cfg.max_bitrate_kbps;
    _appliedStreamCfg.codec = _cfg.codec;
    _appliedStreamCfg.preset = _cfg.preset;
    uint8_t initFlags = MD_STREAM_FLAG_HIDPI |
                        (_streamAudio.load(std::memory_order_relaxed) ? MD_STREAM_FLAG_AUDIO : 0u);
    if (!isAndroid) {
        initFlags |= MD_STREAM_FLAG_CLIENT_CURSOR;
        if (_cfg.codec == MD_CODEC_HEVC && _cfg.preset == MD_QUALITY_CRISP_TEXT) {
            initFlags |= MD_STREAM_FLAG_CHROMA_444;
        }
    }
    _appliedStreamCfg.hi_dpi = initFlags;
    _hasAppliedStreamCfg = YES;
    if (_streamAudio.load(std::memory_order_relaxed)) {
        _audioPlayer.start(48000u);
    }

    [_window makeKeyAndOrderFront:nil];
    [_window makeFirstResponder:_canvasView];
    [NSApp activateIgnoringOtherApps:YES];

    if (_cfg.open_fullscreen && !_enteredInitialFullScreen) {
        _enteredInitialFullScreen = YES;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(80 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
                           if (!self->_closing.load(std::memory_order_acquire) &&
                               self->_window &&
                               (self->_window.styleMask & NSWindowStyleMaskFullScreen) == 0) {
                               [self->_window toggleFullScreen:nil];
                           }
                       });
    }

    if (_uiCb) {
        _uiCb(_uiCtx, true, "connecting", NULL);
    }

    FcMacViewerCallbacks cbs;
    std::memset(&cbs, 0, sizeof(cbs));
    cbs.user_ctx = (__bridge void *)self;
    cbs.on_frame = ui_viewer_on_frame;
    cbs.on_state = ui_viewer_on_state;
    cbs.on_clipboard = ui_viewer_on_clipboard;
    cbs.on_cursor = ui_viewer_on_cursor;
    cbs.on_cursor_shape = ui_viewer_on_cursor_shape;
    cbs.on_audio = ui_viewer_on_audio;
    cbs.on_android_state = ui_viewer_on_android_state;

    MdStatus st = fc_mac_viewer_session_create(&_cfg, &cbs, &_session);
    if (st != MD_OK || !_session) {
        _centerStatusLabel.stringValue = @"Could Not Initialize Live Screen";
        if (_uiCb) _uiCb(_uiCtx, false, "failed", "Could Not Initialize Live Screen");
        return;
    }

    __weak FcScreenViewerController *weakSelf = self;
    _wakeObserver = [[NSWorkspace sharedWorkspace].notificationCenter
        addObserverForName:NSWorkspaceDidWakeNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    FcScreenViewerController *strong = weakSelf;
                    if (!strong || strong->_closing.load(std::memory_order_acquire)) return;
                    if (strong->_session) {
                        (void)fc_mac_viewer_session_resume(strong->_session, true);
                    }
                }];

    _statsTimer = [NSTimer scheduledTimerWithTimeInterval:0.4
                                                   target:self
                                                 selector:@selector(onStatsTick:)
                                                 userInfo:nil
                                                  repeats:YES];

    FcMacViewerSession *sess = _session;
    dispatch_group_async(_connectGroup, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        (void)fc_mac_viewer_session_connect(sess);
    });
}

- (void)requestIdrThrottledUs:(uint64_t)minIntervalUs {
    if (!_session || _closing.load(std::memory_order_acquire)) return;
    uint64_t now_us = md_now_us();
    uint64_t prev_us = _lastIdrReqUs.load(std::memory_order_relaxed);
    if (minIntervalUs == 0u || now_us >= prev_us + minIntervalUs) {
        if (_lastIdrReqUs.compare_exchange_strong(prev_us, now_us, std::memory_order_acq_rel)) {
            (void)fc_mac_viewer_session_request_idr(_session);
        }
    }
}

- (void)processVideoFrameOnDecodeQueue:(NSData *)frameData
                               frameId:(uint32_t)frameId
                                 ptsUs:(uint64_t)ptsUs
                                 codec:(MdVideoCodec)codec
                                 width:(uint16_t)width
                                height:(uint16_t)height
                                 flags:(uint8_t)flags {
    if (_closing.load(std::memory_order_acquire) || !frameData || frameData.length == 0) return;

    pthread_mutex_lock(&_decodeMu);
    bool is_key = false;
    bool fmt_changed = false;
    bool is_config_only = false;
    CMSampleBufferRef sb = _converter.createSampleBuffer(
        (const uint8_t *)frameData.bytes, frameData.length, ptsUs, codec, flags,
        &is_key, &fmt_changed, &is_config_only);
    uint16_t cw = _converter.width();
    uint16_t ch = _converter.height();
    pthread_mutex_unlock(&_decodeMu);

    if (!sb) {
        if (is_config_only) {
            /* Standalone VPS/SPS/PPS config or SEI-only packet: preserve contiguous frame_id
             * tracking without firing a spurious IDR storm. */
            uint32_t prevFid = _lastEnqueuedFrameId.load(std::memory_order_relaxed);
            if (prevFid != 0u && frameId != 0u) {
                uint32_t expFid = (prevFid == UINT32_MAX) ? 1u : (prevFid + 1u);
                if (frameId == expFid) {
                    _lastEnqueuedFrameId.store(frameId, std::memory_order_relaxed);
                }
            }
            return;
        }
        if (_awaitingKeyframe.load(std::memory_order_acquire)) {
            [self requestIdrThrottledUs:250000u];
        }
        return;
    }

    if (_awaitingKeyframe.load(std::memory_order_acquire)) {
        if (!is_key) {
            CFRelease(sb);
            [self requestIdrThrottledUs:250000u];
            return;
        }
        _awaitingKeyframe.store(false, std::memory_order_release);
    }

    AVSampleBufferDisplayLayer *layer = _canvasView.displayLayer;
    if (!layer) {
        CFRelease(sb);
        return;
    }
    AVSampleBufferVideoRenderer *renderer = layer.sampleBufferRenderer;
    if (_decodeForceFlush.exchange(false, std::memory_order_acq_rel)) {
        [renderer flush];
        _lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
    }
    if (renderer.status == AVQueuedSampleBufferRenderingStatusFailed) {
        [renderer flush];
        _lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
        if (!is_key) {
            _awaitingKeyframe.store(true, std::memory_order_release);
            CFRelease(sb);
            [self requestIdrThrottledUs:0u];
            return;
        }
    }
    if (fmt_changed) {
        [renderer flush];
        _lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
        if (!is_key) {
            _awaitingKeyframe.store(true, std::memory_order_release);
            CFRelease(sb);
            [self requestIdrThrottledUs:0u];
            return;
        }
    }
    uint32_t prevFid = _lastEnqueuedFrameId.load(std::memory_order_relaxed);
    if (!is_key && prevFid != 0u && frameId != 0u) {
        uint32_t expFid = (prevFid == UINT32_MAX) ? 1u : (prevFid + 1u);
        if (frameId != expFid) {
            /* Network/host frame gap: flush broken reference chain and request fresh IDR immediately. */
            [renderer flush];
            _lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
            _awaitingKeyframe.store(true, std::memory_order_release);
            CFRelease(sb);
            [self requestIdrThrottledUs:80000u];
            return;
        }
    }
    if (!renderer.isReadyForMoreMediaData) {
        if (is_key) {
            [renderer flush];
            _lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
        } else {
            /* Immediately flush and request IDR rather than feeding dependent P-frames against a dropped ref. */
            [renderer flush];
            _lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
            _awaitingKeyframe.store(true, std::memory_order_release);
            CFRelease(sb);
            [self requestIdrThrottledUs:250000u];
            return;
        }
    }

    uint16_t eff_w = (cw > 0u) ? cw : width;
    uint16_t eff_h = (ch > 0u) ? ch : height;
    bool dims_changed = false;
    if (eff_w > 0u && eff_h > 0u) {
        uint16_t prev_w = _videoW.exchange(eff_w, std::memory_order_relaxed);
        uint16_t prev_h = _videoH.exchange(eff_h, std::memory_order_relaxed);
        dims_changed = (prev_w != eff_w || prev_h != eff_h);
    }

    [renderer enqueueSampleBuffer:sb];
    CFRelease(sb);
    if (frameId != 0u) {
        _lastEnqueuedFrameId.store(frameId, std::memory_order_relaxed);
    }

    bool first_frame = !_hasShownFirstFrame.exchange(true, std::memory_order_acq_rel);
    if (first_frame || (dims_changed && _isAndroidHost.load(std::memory_order_relaxed))) {
        uint16_t fit_w = eff_w;
        uint16_t fit_h = eff_h;
        BOOL animateFit = first_frame ? NO : YES;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self->_closing.load(std::memory_order_acquire)) return;
            if (first_frame) {
                self->_centerStatusLabel.hidden = YES;
                [self scheduleToolbarAutoHide];
            }
            if (self->_isAndroidHost.load(std::memory_order_relaxed) && fit_w > 0u && fit_h > 0u) {
                [self fitWindowForAndroidVideoWidth:fit_w height:fit_h animate:animateFit];
            }
        });
    }
}

- (void)enqueueVideoFrame:(const uint8_t *)annexb
                      len:(size_t)len
                  frameId:(uint32_t)frameId
                    ptsUs:(uint64_t)ptsUs
                    codec:(MdVideoCodec)codec
                    width:(uint16_t)width
                   height:(uint16_t)height
                    flags:(uint8_t)flags {
    if (_closing.load(std::memory_order_acquire) || !annexb || len == 0u || !_decodeQueue) return;

    bool keyOrConfig = ((flags & (MD_VIDEO_FLAG_KEYFRAME | MD_VIDEO_FLAG_CONFIG)) != 0u);
    if (!keyOrConfig && _decodeQueued.load(std::memory_order_acquire) >= 2u) {
        /* Keep decode queue strictly bounded so VideoToolbox never stalls md_io_thread_main
         * or accumulates stale FIFO P-frame lag. */
        _decodeForceFlush.store(true, std::memory_order_release);
        _lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
        _awaitingKeyframe.store(true, std::memory_order_release);
        [self requestIdrThrottledUs:250000u];
        return;
    }

    NSData *frameCopy = [NSData dataWithBytes:annexb length:len];
    if (!frameCopy) return;
    _decodeQueued.fetch_add(1u, std::memory_order_acq_rel);
    __weak FcScreenViewerController *weakSelf = self;
    dispatch_async(_decodeQueue, ^{
        @autoreleasepool {
            FcScreenViewerController *strong = weakSelf;
            if (!strong) return;
            [strong processVideoFrameOnDecodeQueue:frameCopy
                                           frameId:frameId
                                             ptsUs:ptsUs
                                             codec:codec
                                             width:width
                                            height:height
                                             flags:flags];
            strong->_decodeQueued.fetch_sub(1u, std::memory_order_acq_rel);
        }
    });
}

- (void)fitWindowForAndroidVideoWidth:(uint16_t)vw height:(uint16_t)vh animate:(BOOL)animate {
    if (!_window || vw == 0u || vh == 0u) return;
    if (_enteringFullScreen || _exitingFullScreen ||
        (_window.styleMask & NSWindowStyleMaskFullScreen) != 0) {
        return;
    }
    if (_lastFittedVideoW == vw && _lastFittedVideoH == vh) {
        return;
    }
    _lastFittedVideoW = vw;
    _lastFittedVideoH = vh;

    NSScreen *scr = _window.screen ?: [NSScreen mainScreen];
    NSRect vis = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1440, 900);
    double aspect = (double)vw / (double)vh;
    BOOL portrait = (vh >= vw);
    CGFloat contentW = 0.0;
    CGFloat contentH = 0.0;
    if (portrait) {
        CGFloat maxVidH = std::min((CGFloat)780.0, vis.size.height * 0.90 - kFcAndroidChromeH);
        CGFloat vidW = std::round(maxVidH * aspect);
        contentW = std::max((CGFloat)392.0, std::min(vis.size.width * 0.88, vidW));
        CGFloat vidH = std::min(maxVidH, std::round(contentW / aspect));
        contentH = std::min(vis.size.height * 0.90, vidH + kFcAndroidChromeH);
        _window.minSize = NSMakeSize(360, 560);
    } else {
        CGFloat maxVidW = std::min((CGFloat)960.0, vis.size.width * 0.84);
        CGFloat maxVidH = std::min((CGFloat)620.0, vis.size.height * 0.85 - kFcAndroidChromeH);
        CGFloat vidW = maxVidW;
        CGFloat vidH = std::round(vidW / aspect);
        if (vidH > maxVidH) {
            vidH = maxVidH;
            vidW = std::round(vidH * aspect);
        }
        contentW = std::max((CGFloat)480.0, vidW);
        contentH = std::max((CGFloat)340.0, vidH + kFcAndroidChromeH);
        _window.minSize = NSMakeSize(480, 340);
    }

    NSRect cur = _window.frame;
    CGFloat cx = NSMidX(cur);
    CGFloat cy = NSMidY(cur);
    NSRect target = [_window frameRectForContentRect:NSMakeRect(0, 0, contentW, contentH)];
    target.origin.x = std::round(cx - target.size.width * 0.5);
    target.origin.y = std::round(cy - target.size.height * 0.5);
    if (target.origin.x < vis.origin.x) target.origin.x = vis.origin.x;
    if (target.origin.y < vis.origin.y) target.origin.y = vis.origin.y;
    if (NSMaxX(target) > NSMaxX(vis)) target.origin.x = NSMaxX(vis) - target.size.width;
    if (NSMaxY(target) > NSMaxY(vis)) target.origin.y = NSMaxY(vis) - target.size.height;
    [_window setFrame:target display:YES animate:animate];
    [self layoutToolbar];
}

- (void)handleAndroidStateScreenOff:(BOOL)screenOff
                        captureMode:(uint8_t)captureMode
                             locked:(BOOL)locked {
    if (_closing.load(std::memory_order_acquire)) return;
    _androidScreenOff.store(screenOff ? true : false, std::memory_order_release);
    _androidCaptureMode = captureMode;
    _androidLocked = locked;
    if (_screenOffBtn) {
        style_toggle_btn(_screenOffBtn, @"Screen Off", screenOff);
        [self layoutToolbar];
    }
}

- (void)handleStatePhase:(NSString *)phase
                platform:(NSString *)platform
                hostName:(NSString *)hostName
                errorMsg:(NSString *)errorMsg {
    if (_closing.load(std::memory_order_acquire)) return;
    if (hostName.length > 0) {
        _hostLabel.stringValue = hostName;
        _window.title = [NSString stringWithFormat:@"%@ - Live Screen", hostName];
    }
    BOOL isWin = [platform isEqualToString:@"windows"];
    if (isWin && !_isWindowsHost.exchange(true, std::memory_order_acq_rel)) {
        _swapCmdCtrl.store(true, std::memory_order_release);
        _swapBtn.hidden = NO;
        style_toggle_btn(_swapBtn, @"Swap Cmd/Ctrl", YES);
    }
    BOOL isAndroid = [platform.lowercaseString isEqualToString:@"android"];
    if (isAndroid && !_isAndroidHost.exchange(true, std::memory_order_acq_rel)) {
        _swapCmdCtrl.store(true, std::memory_order_release);
        _keepOnTop = YES;
        _cfg.target_fps = 120u;
        _hasAppliedStreamCfg = NO;
        if (_window) {
            _window.minSize = NSMakeSize(360, 560);
            _window.backgroundColor = fc_rgb(10, 10, 10, 1.0);
        }
        [self applyChromeContainerMode];
        [self layoutToolbar];
        [self applyActiveCursor];
        uint16_t vw = _videoW.load(std::memory_order_relaxed);
        uint16_t vh = _videoH.load(std::memory_order_relaxed);
        if (vw > 0u && vh > 0u) {
            [self fitWindowForAndroidVideoWidth:vw height:vh animate:NO];
        }
    }

    if ([phase isEqualToString:@"connected"]) {
        uint16_t hMaxFps = 120u;
        if (_session) {
            fc_mac_viewer_session_get_host_info(_session, NULL, 0u, NULL, 0u, &hMaxFps);
            if (hMaxFps >= 30u && hMaxFps <= 240u) {
                _hostMaxFps.store(hMaxFps, std::memory_order_relaxed);
            }
        }
        _statusDot.hidden = YES;
        _centerStatusLabel.stringValue = @"Waiting For Video Frame";
        [self layoutToolbar];
        if (!_hasAppliedStreamCfg ||
            ((_appliedStreamCfg.hi_dpi & MD_STREAM_FLAG_AUDIO) != 0u) !=
                _streamAudio.load(std::memory_order_acquire)) {
            [self applyStreamConfigNow];
        }
        [self requestIdrThrottledUs:0u];
        if (_streamAudio.load(std::memory_order_acquire)) {
            _audioPlayer.start(48000u);
        }
        if (_uiCb) _uiCb(_uiCtx, true, "connected", NULL);
    } else if ([phase isEqualToString:@"reconnecting"]) {
        _statusDot.hidden = NO;
        _statusDot.layer.backgroundColor = fc_rgb(233, 176, 79, 1.0).CGColor;
        _statsLabel.stringValue = @"Reconnecting";
        _hasAppliedStreamCfg = NO;
        _heldMouseButtons = 0u;
        _lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
        _decodeForceFlush.store(true, std::memory_order_release);
        _awaitingKeyframe.store(true, std::memory_order_release);
        [self revealToolbarAutoHide:NO];
    } else if ([phase isEqualToString:@"failed"]) {
        _statusDot.hidden = NO;
        _statusDot.layer.backgroundColor = fc_rgb(255, 107, 120, 1.0).CGColor;
        _statsLabel.stringValue = @"Offline";
        _centerStatusLabel.hidden = NO;
        _centerStatusLabel.stringValue = errorMsg.length ? errorMsg : @"Could Not Connect To Live Screen";
        _heldMouseButtons = 0u;
        [self revealToolbarAutoHide:NO];
        if (_uiCb) _uiCb(_uiCtx, true, "failed", errorMsg ? errorMsg.UTF8String : "Could Not Connect");
    }
}

- (void)handleRemoteClipboardText:(NSString *)text {
    if (!_syncClipboard.load(std::memory_order_acquire) || text.length == 0) return;
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    [pb setString:text forType:NSPasteboardTypeString];
    _lastPasteboardCount = pb.changeCount;
}

- (void)pollLocalClipboard {
    if (!_syncClipboard.load(std::memory_order_acquire) || !_session || !_window.isKeyWindow) return;
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    NSInteger cc = pb.changeCount;
    if (cc == _lastPasteboardCount) return;
    _lastPasteboardCount = cc;
    NSString *str = [pb stringForType:NSPasteboardTypeString];
    if (str.length == 0) return;
    NSData *utf8 = [str dataUsingEncoding:NSUTF8StringEncoding];
    if (utf8.length > 0 && utf8.length <= 262144) {
        (void)fc_mac_viewer_session_send_clipboard(_session, (const char *)utf8.bytes, utf8.length);
    }
}

- (void)onStatsTick:(NSTimer *)timer {
    (void)timer;
    if (_closing.load(std::memory_order_acquire) || !_session) return;
    [self pollLocalClipboard];

    MdTelemetrySnapshot snap;
    fc_mac_viewer_session_get_telemetry(_session, &snap);
    if (snap.session_state == MD_STATE_CONNECTED) {
        if (!_hasAppliedStreamCfg) {
            [self applyStreamConfigNow];
        }
        AVSampleBufferDisplayLayer *layer = _canvasView.displayLayer;
        if (layer && layer.sampleBufferRenderer.status == AVQueuedSampleBufferRenderingStatusFailed) {
            __weak FcScreenViewerController *weakSelf = self;
            if (_decodeQueue) {
                dispatch_async(_decodeQueue, ^{
                    FcScreenViewerController *strong = weakSelf;
                    if (!strong || strong->_closing.load(std::memory_order_acquire)) return;
                    AVSampleBufferDisplayLayer *dl = strong->_canvasView.displayLayer;
                    if (dl && dl.sampleBufferRenderer.status == AVQueuedSampleBufferRenderingStatusFailed) {
                        [dl.sampleBufferRenderer flush];
                        strong->_lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
                        strong->_awaitingKeyframe.store(true, std::memory_order_release);
                        [strong requestIdrThrottledUs:0u];
                    }
                });
            }
        } else if (_awaitingKeyframe.load(std::memory_order_acquire)) {
            [self requestIdrThrottledUs:400000u];
        }
        uint16_t vw = _videoW.load(std::memory_order_relaxed);
        uint16_t vh = _videoH.load(std::memory_order_relaxed);
        const char *codecStr = (snap.codec == MD_CODEC_H264) ? "H.264" : "HEVC";
        double fps = (double)snap.fps_x10 / 10.0;
        double rttMs = (double)snap.rtt_us / 1000.0;
        if (_isAndroidHost.load(std::memory_order_relaxed)) {
            _statsLabel.stringValue = [NSString stringWithFormat:@"%.0f FPS  %.1f ms", fps, rttMs];
        } else {
            _statsLabel.stringValue = [NSString stringWithFormat:@"%.0f FPS  %.1f ms  %s  %ux%u",
                                       fps, rttMs, codecStr, (unsigned)vw, (unsigned)vh];
        }
        [self layoutToolbar];
    }
}

- (void)scheduleToolbarAutoHide {
    if (_isAndroidHost.load(std::memory_order_relaxed)) return;
    [_hideBarTimer invalidate];
    _hideBarTimer = [NSTimer scheduledTimerWithTimeInterval:2.2
                                                     target:self
                                                   selector:@selector(onAutoHideToolbar:)
                                                   userInfo:nil
                                                    repeats:NO];
}

- (void)onAutoHideToolbar:(NSTimer *)timer {
    (void)timer;
    if (_closing.load(std::memory_order_acquire) || !_window) return;
    if (_isAndroidHost.load(std::memory_order_relaxed)) return;
    if (!_centerStatusLabel.hidden) return;
    NSPoint mouse = [_window mouseLocationOutsideOfEventStream];
    if (NSPointInRect(mouse, _toolbarPill.frame)) {
        [self scheduleToolbarAutoHide];
        return;
    }
    _toolbarVisible = NO;
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
        ctx.duration = 0.18;
        [self layoutToolbar];
    }];
}

- (void)revealToolbarAutoHide:(BOOL)autoHide {
    if (_isAndroidHost.load(std::memory_order_relaxed)) return;
    [_hideBarTimer invalidate];
    _hideBarTimer = nil;
    if (!_toolbarVisible) {
        _toolbarVisible = YES;
        [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
            ctx.duration = 0.16;
            [self layoutToolbar];
        }];
    }
    [self unhideCursorIfNeeded];
    if (autoHide) {
        [self scheduleToolbarAutoHide];
    }
}

- (void)hideCursorIfNeeded {
    if (!_cursorHidden && _window.isKeyWindow && [NSApp isActive]) {
        [NSCursor hide];
        _cursorHidden = YES;
    }
}

- (void)unhideCursorIfNeeded {
    if (_cursorHidden) {
        [NSCursor unhide];
        _cursorHidden = NO;
    }
}

- (void)applyActiveCursor {
    if (!_window || !_window.isKeyWindow || ![NSApp isActive]) return;
    if (_isAndroidHost.load(std::memory_order_relaxed)) {
        [self unhideCursorIfNeeded];
        [[NSCursor arrowCursor] set];
        return;
    }
    if (!_pointerInsideVideo || !_centerStatusLabel.hidden) {
        [self unhideCursorIfNeeded];
        [[NSCursor arrowCursor] set];
        return;
    }
    if (_hasClientCursor) {
        if (_remoteCursorVisible && _remoteCursor != nil) {
            [self unhideCursorIfNeeded];
            [_remoteCursor set];
        } else if (!_remoteCursorVisible) {
            [self hideCursorIfNeeded];
        } else {
            [self unhideCursorIfNeeded];
            [[NSCursor arrowCursor] set];
        }
    } else {
        [self hideCursorIfNeeded];
    }
}

- (void)handlePointerExited {
    _pointerInsideVideo = NO;
    [self unhideCursorIfNeeded];
    [[NSCursor arrowCursor] set];
}

- (void)handleRemoteCursorShapeVisible:(BOOL)visible
                                format:(uint8_t)fmt
                                 width:(uint16_t)w
                                height:(uint16_t)h
                                  hotX:(uint16_t)hx
                                  hotY:(uint16_t)hy
                               shapeId:(uint32_t)sid
                                  bgra:(NSData *)bgraData {
    if (_closing.load(std::memory_order_acquire)) return;
    if (!visible) {
        _hasClientCursor = YES;
        _remoteCursorVisible = NO;
        [self applyActiveCursor];
        return;
    }
    if (fmt == 0u) {
        /* Host disabled baked-in cursor and delegated rendering to the local native OS cursor. */
        _hasClientCursor = YES;
        _remoteCursorVisible = YES;
        _remoteCursor = nil;
        _remoteCursorShapeId = 0u;
        [self applyActiveCursor];
        return;
    }
    if (fmt == 1u && w > 0u && h > 0u && w <= 128u && h <= 128u &&
        bgraData != nil && bgraData.length >= (NSUInteger)w * (NSUInteger)h * 4u) {
        if (sid != 0u && sid == _remoteCursorShapeId && _remoteCursor != nil) {
            _hasClientCursor = YES;
            _remoteCursorVisible = YES;
            [self applyActiveCursor];
            return;
        }
        size_t px_count = (size_t)w * (size_t)h;
        const uint8_t *src = (const uint8_t *)bgraData.bytes;
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        if (cs) {
            CGContextRef ctx = CGBitmapContextCreate(
                NULL, w, h, 8, (size_t)w * 4u, cs,
                (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst));
            CGColorSpaceRelease(cs);
            if (ctx) {
                uint8_t *dst = (uint8_t *)CGBitmapContextGetData(ctx);
                if (dst) {
                    for (size_t i = 0u; i < px_count; ++i) {
                        uint8_t b = src[i * 4u + 0u];
                        uint8_t g = src[i * 4u + 1u];
                        uint8_t r = src[i * 4u + 2u];
                        uint8_t a = src[i * 4u + 3u];
                        dst[i * 4u + 0u] = (uint8_t)(((uint32_t)b * a + 127u) / 255u);
                        dst[i * 4u + 1u] = (uint8_t)(((uint32_t)g * a + 127u) / 255u);
                        dst[i * 4u + 2u] = (uint8_t)(((uint32_t)r * a + 127u) / 255u);
                        dst[i * 4u + 3u] = a;
                    }
                    CGImageRef cgImg = CGBitmapContextCreateImage(ctx);
                    if (cgImg) {
                        double scale = 1.0;
                        uint16_t vw = _videoW.load(std::memory_order_relaxed);
                        uint16_t vh = _videoH.load(std::memory_order_relaxed);
                        if (_canvasView && vw > 0u && vh > 0u) {
                            NSRect b = _canvasView.bounds;
                            double rx = 0, ry = 0, rw = 0, rh = 0;
                            fc_macos_viewer_compute_video_rect(b.size.width, b.size.height, vw, vh, &rx, &ry, &rw, &rh);
                            if (rw > 1.0) {
                                scale = std::max(0.5, std::min(1.5, rw / (double)vw));
                            }
                        }
                        CGFloat ptW = (CGFloat)std::max(12.0, std::min(64.0, (double)w * scale));
                        CGFloat ptH = (CGFloat)std::max(12.0, std::min(64.0, (double)h * scale));
                        CGFloat hsX = (CGFloat)std::min<double>(ptW - 1.0, ((double)hx * ptW) / (double)w);
                        CGFloat hsY = (CGFloat)std::min<double>(ptH - 1.0, ((double)hy * ptH) / (double)h);
                        NSImage *img = [[NSImage alloc] initWithCGImage:cgImg size:NSMakeSize(ptW, ptH)];
                        CGImageRelease(cgImg);
                        if (img) {
                            _remoteCursor = [[NSCursor alloc] initWithImage:img hotSpot:NSMakePoint(hsX, hsY)];
                            _remoteCursorShapeId = sid;
                            _hasClientCursor = YES;
                            _remoteCursorVisible = YES;
                        }
                    }
                }
                CGContextRelease(ctx);
            }
        }
        [self applyActiveCursor];
    }
}

- (void)handlePointerPositionInView:(NSPoint)pt {
    if (!_window || !_canvasView) return;
    NSRect bounds = _canvasView.bounds;
    if (!_isAndroidHost.load(std::memory_order_relaxed)) {
        BOOL nearTop = (pt.y >= bounds.size.height - 8.0);
        BOOL overToolbar = _toolbarVisible && NSPointInRect(pt, NSInsetRect(_toolbarPill.frame, -8.0, -8.0));
        if (nearTop) {
            _pointerInsideVideo = NO;
            [self revealToolbarAutoHide:YES];
            [[NSCursor arrowCursor] set];
            return;
        }
        if (overToolbar) {
            _pointerInsideVideo = NO;
            [self unhideCursorIfNeeded];
            [[NSCursor arrowCursor] set];
            return;
        }
    }
    double rx = 0, ry = 0, rw = 0, rh = 0;
    fc_macos_viewer_compute_video_rect(bounds.size.width, bounds.size.height,
                                       _videoW.load(std::memory_order_relaxed),
                                       _videoH.load(std::memory_order_relaxed),
                                       &rx, &ry, &rw, &rh);
    int32_t nx = 0, ny = 0;
    bool inside = fc_macos_viewer_map_point(pt.x, pt.y, rx, ry, rw, rh, &nx, &ny);
    _pointerInsideVideo = inside ? YES : NO;
    [self applyActiveCursor];
}

static inline uint8_t fc_mouse_btn_mask(MdMouseButton btn) {
    switch (btn) {
        case MD_BTN_LEFT:   return 1u << 0;
        case MD_BTN_RIGHT:  return 1u << 1;
        case MD_BTN_MIDDLE: return 1u << 2;
        default:            return 0u;
    }
}

- (void)handleMouseEvent:(NSEvent *)event kind:(MdMouseAction)action button:(MdMouseButton)btn {
    if (!_session || _closing.load(std::memory_order_acquire)) return;
    NSPoint pt = [_canvasView convertPoint:event.locationInWindow fromView:nil];
    uint8_t btnMask = fc_mouse_btn_mask(btn);
    if (!_isAndroidHost.load(std::memory_order_relaxed) &&
        _toolbarVisible && NSPointInRect(pt, _toolbarPill.frame)) {
        if (action == MD_MOUSE_DOWN) {
            return;
        }
        if (action == MD_MOUSE_MOVE_ABS && _heldMouseButtons == 0u) {
            return;
        }
        if (action == MD_MOUSE_UP && (_heldMouseButtons & btnMask) == 0u) {
            return;
        }
    }
    NSRect bounds = _canvasView.bounds;
    double rx = 0, ry = 0, rw = 0, rh = 0;
    fc_macos_viewer_compute_video_rect(bounds.size.width, bounds.size.height,
                                       _videoW.load(std::memory_order_relaxed),
                                       _videoH.load(std::memory_order_relaxed),
                                       &rx, &ry, &rw, &rh);
    int32_t nx = 0, ny = 0;
    bool inside = fc_macos_viewer_map_point(pt.x, pt.y, rx, ry, rw, rh, &nx, &ny);
    if (_isAndroidHost.load(std::memory_order_relaxed) && !inside) {
        if (action == MD_MOUSE_DOWN) {
            return;
        }
        if (action == MD_MOUSE_MOVE_ABS && _heldMouseButtons == 0u) {
            return;
        }
        if (action == MD_MOUSE_UP && (_heldMouseButtons & btnMask) == 0u) {
            return;
        }
    }

    MdMouseEvent ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.action = (uint8_t)action;
    ev.button = (uint8_t)btn;
    ev.click_count = (action == MD_MOUSE_DOWN || action == MD_MOUSE_UP)
        ? (uint8_t)std::max<NSInteger>(1, std::min<NSInteger>(event.clickCount, 3))
        : 0u;
    uint16_t unused_kc = 0u;
    fc_macos_viewer_translate_key(0u, ns_modifiers_to_md(event.modifierFlags),
                                  _swapCmdCtrl.load(std::memory_order_relaxed),
                                  &unused_kc, &ev.modifiers);
    ev.x = nx;
    ev.y = ny;

    bool fast = (action == MD_MOUSE_MOVE_ABS);
    MdStatus mst = fc_mac_viewer_session_send_mouse(_session, &ev, fast);
    if (action == MD_MOUSE_DOWN && mst == MD_OK) {
        _heldMouseButtons |= btnMask;
    } else if (action == MD_MOUSE_UP) {
        _heldMouseButtons &= (uint8_t)~btnMask;
    }
}

- (void)flushPendingScroll {
    if (_scrollFlushTimer) {
        dispatch_source_cancel(_scrollFlushTimer);
        _scrollFlushTimer = nil;
    }
    if (!_scrollHasPending || !_session || _closing.load(std::memory_order_acquire)) {
        _scrollHasPending = NO;
        _scrollPendingDx = 0;
        _scrollPendingDy = 0;
        return;
    }
    MdScrollEvent ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.dx_px = _scrollPendingDx;
    ev.dy_px = _scrollPendingDy;
    ev.modifiers = _scrollPendingMods;
    ev.phase = _scrollPendingPhase;
    _scrollHasPending = NO;
    _scrollPendingDx = 0;
    _scrollPendingDy = 0;
    if (ev.dx_px == 0 && ev.dy_px == 0 && ev.phase != 1u && ev.phase != 3u) {
        return;
    }
    (void)fc_mac_viewer_session_send_scroll(_session, &ev);
}

- (void)handleScrollEvent:(NSEvent *)event {
    if (!_session || _closing.load(std::memory_order_acquire)) return;
    int32_t dx = 0;
    int32_t dy = 0;
    if (event.hasPreciseScrollingDeltas) {
        dx = (int32_t)std::llround(event.scrollingDeltaX);
        dy = (int32_t)std::llround(event.scrollingDeltaY);
    } else {
        dx = (int32_t)std::llround(event.scrollingDeltaX * 16.0);
        dy = (int32_t)std::llround(event.scrollingDeltaY * 16.0);
    }
    uint8_t phase = 0u;
    if (event.phase == NSEventPhaseBegan) phase = 1u;
    else if (event.phase == NSEventPhaseChanged) phase = 2u;
    else if (event.phase == NSEventPhaseEnded || event.phase == NSEventPhaseCancelled) phase = 3u;

    if (dx == 0 && dy == 0 && phase != 1u && phase != 3u) return;

    uint16_t unused_kc = 0u;
    uint8_t mods = 0u;
    fc_macos_viewer_translate_key(0u, ns_modifiers_to_md(event.modifierFlags),
                                  _swapCmdCtrl.load(std::memory_order_relaxed),
                                  &unused_kc, &mods);

    _scrollPendingDx += dx;
    _scrollPendingDy += dy;
    _scrollPendingMods = mods;
    _scrollPendingPhase = phase;
    _scrollHasPending = YES;

    /* Flush discrete mouse wheel clicks and gesture Began/Ended immediately; coalesce
     * continuous 60-120 Hz trackpad deltas over 8 ms to prevent reliable control-channel floods. */
    if (!event.hasPreciseScrollingDeltas || phase == 1u || phase == 3u) {
        [self flushPendingScroll];
        return;
    }
    if (!_scrollFlushTimer) {
        __weak FcScreenViewerController *weakSelf = self;
        dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                         dispatch_get_main_queue());
        dispatch_source_set_timer(timer,
                                  dispatch_time(DISPATCH_TIME_NOW, (int64_t)(8 * NSEC_PER_MSEC)),
                                  DISPATCH_TIME_FOREVER,
                                  (uint64_t)(1 * NSEC_PER_MSEC));
        dispatch_source_set_event_handler(timer, ^{
            FcScreenViewerController *strong = weakSelf;
            if (strong) [strong flushPendingScroll];
        });
        _scrollFlushTimer = timer;
        dispatch_resume(timer);
    }
}

- (void)handleKeyEvent:(NSEvent *)event isDown:(BOOL)isDown {
    if (!_session || _closing.load(std::memory_order_acquire)) return;
    const bool isAndroid = _isAndroidHost.load(std::memory_order_relaxed);
    if (isAndroid && isDown &&
        (event.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) == 0u) {
        NSString *chars = event.characters;
        if (chars.length > 0) {
            bool hasUnicodeText = false;
            for (NSUInteger i = 0; i < chars.length; ++i) {
                unichar c = [chars characterAtIndex:i];
                if (c >= 0x80u && (c < 0xF700u || c > 0xF8FFu)) {
                    hasUnicodeText = true;
                    break;
                }
            }
            if (hasUnicodeText) {
                NSData *utf8 = [chars dataUsingEncoding:NSUTF8StringEncoding];
                if (utf8.length > 0 && utf8.length <= 4096) {
                    (void)fc_mac_viewer_session_send_text(_session, (const char *)utf8.bytes, utf8.length);
                    return;
                }
            }
        }
    }
    MdKeyEvent ev;
    std::memset(&ev, 0, sizeof(ev));
    fc_macos_viewer_translate_key((uint16_t)event.keyCode,
                                  ns_modifiers_to_md(event.modifierFlags),
                                  _swapCmdCtrl.load(std::memory_order_relaxed),
                                  &ev.mac_keycode,
                                  &ev.modifiers);
    if (isAndroid && !isDown && _heldKeys.count(ev.mac_keycode) == 0u) {
        return;
    }
    ev.is_down = isDown ? 1u : 0u;
    if (isDown) _heldKeys.insert(ev.mac_keycode);
    else _heldKeys.erase(ev.mac_keycode);
    (void)fc_mac_viewer_session_send_key(_session, &ev);
}

- (void)handleFlagsChanged:(NSEvent *)event {
    if (!_session || _closing.load(std::memory_order_acquire)) return;
    uint16_t raw_kc = (uint16_t)event.keyCode;
    NSEventModifierFlags f = event.modifierFlags;
    BOOL down = NO;
    switch (raw_kc) {
        case kVK_Shift:
        case kVK_RightShift:   down = (f & NSEventModifierFlagShift) != 0; break;
        case kVK_Control:
        case kVK_RightControl: down = (f & NSEventModifierFlagControl) != 0; break;
        case kVK_Option:
        case kVK_RightOption:  down = (f & NSEventModifierFlagOption) != 0; break;
        case kVK_Command:
        case kVK_RightCommand: down = (f & NSEventModifierFlagCommand) != 0; break;
        case kVK_CapsLock:     down = (f & NSEventModifierFlagCapsLock) != 0; break;
        case kVK_Function:     down = (f & NSEventModifierFlagFunction) != 0; break;
        default: return;
    }
    MdKeyEvent ev;
    std::memset(&ev, 0, sizeof(ev));
    fc_macos_viewer_translate_key(raw_kc, ns_modifiers_to_md(f),
                                  _swapCmdCtrl.load(std::memory_order_relaxed),
                                  &ev.mac_keycode, &ev.modifiers);
    ev.is_down = down ? 1u : 0u;
    if (down) _heldKeys.insert(ev.mac_keycode);
    else _heldKeys.erase(ev.mac_keycode);
    (void)fc_mac_viewer_session_send_key(_session, &ev);
}

- (void)releaseAllHeldKeys {
    if (!_session || _heldKeys.empty()) {
        _heldKeys.clear();
        return;
    }
    for (uint16_t kc : _heldKeys) {
        MdKeyEvent ev;
        std::memset(&ev, 0, sizeof(ev));
        ev.mac_keycode = kc;
        ev.is_down = 0u;
        ev.modifiers = 0u;
        (void)fc_mac_viewer_session_send_key(_session, &ev);
    }
    _heldKeys.clear();
}

- (void)releaseAllHeldMouseButtons {
    uint8_t mask = _heldMouseButtons;
    _heldMouseButtons = 0u;
    if (!_session || mask == 0u) {
        return;
    }
    static const MdMouseButton kBtns[3] = { MD_BTN_LEFT, MD_BTN_RIGHT, MD_BTN_MIDDLE };
    for (int i = 0; i < 3; ++i) {
        if ((mask & fc_mouse_btn_mask(kBtns[i])) == 0u) continue;
        MdMouseEvent ev;
        std::memset(&ev, 0, sizeof(ev));
        ev.action = (uint8_t)MD_MOUSE_UP_AT_CURSOR;
        ev.button = (uint8_t)kBtns[i];
        ev.click_count = 1u;
        (void)fc_mac_viewer_session_send_mouse(_session, &ev, false);
    }
}

- (void)updateVideoCursorFromHostX:(uint16_t)nx y:(uint16_t)ny {
    if (!_canvasView) return;
    BOOL show = _cursorHighlight.load(std::memory_order_relaxed) && _centerStatusLabel.hidden;
    if (!show) {
        if (!_canvasView.cursorRingLayer.hidden) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            _canvasView.cursorRingLayer.hidden = YES;
            [CATransaction commit];
        }
        return;
    }
    NSRect bounds = _canvasView.bounds;
    double rx = 0, ry = 0, rw = 0, rh = 0;
    fc_macos_viewer_compute_video_rect(bounds.size.width, bounds.size.height,
                                       _videoW.load(std::memory_order_relaxed),
                                       _videoH.load(std::memory_order_relaxed),
                                       &rx, &ry, &rw, &rh);
    CGFloat px = (CGFloat)(rx + ((double)nx / 65535.0) * rw);
    CGFloat py = (CGFloat)(ry + (1.0 - ((double)ny / 65535.0)) * rh);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _canvasView.cursorRingLayer.hidden = NO;
    _canvasView.cursorRingLayer.position = CGPointMake(px, py);
    [CATransaction commit];
}

- (void)installEventTapIfWanted {
    [self removeEventTap];
    if (!_captureShortcuts.load(std::memory_order_acquire)) return;
    CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) |
                       CGEventMaskBit(kCGEventKeyUp) |
                       CGEventMaskBit(kCGEventFlagsChanged);
    _eventTap = CGEventTapCreate(kCGSessionEventTap,
                                 kCGHeadInsertEventTap,
                                 kCGEventTapOptionDefault,
                                 mask,
                                 fc_viewer_event_tap_cb,
                                 (__bridge void *)self);
    if (!_eventTap) {
        _captureShortcuts.store(false, std::memory_order_release);
        style_toggle_btn(_shortcutBtn, @"Shortcuts", NO);
        md_host_request_accessibility_permission();
        return;
    }
    _eventTapSource = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, _eventTap, 0);
    CFRunLoopAddSource(CFRunLoopGetMain(), _eventTapSource, kCFRunLoopCommonModes);
    CGEventTapEnable(_eventTap, true);
}

- (void)removeEventTap {
    if (_eventTapSource) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), _eventTapSource, kCFRunLoopCommonModes);
        CFRelease(_eventTapSource);
        _eventTapSource = NULL;
    }
    if (_eventTap) {
        CGEventTapEnable(_eventTap, false);
        CFMachPortInvalidate(_eventTap);
        CFRelease(_eventTap);
        _eventTap = NULL;
    }
}

- (void)reenableEventTap {
    if (_eventTap) {
        CGEventTapEnable(_eventTap, true);
    }
}

- (void)escapeShortcutCapture {
    if (_captureShortcuts.exchange(false, std::memory_order_acq_rel)) {
        [self removeEventTap];
        style_toggle_btn(_shortcutBtn, @"Shortcuts", NO);
        [self layoutToolbar];
    }
    [self revealToolbarAutoHide:YES];
}

- (void)applyStreamConfigNow {
    if (!_session || _closing.load(std::memory_order_acquire)) return;
    MdStreamConfig sc;
    std::memset(&sc, 0, sizeof(sc));
    bool isAndroid = _isAndroidHost.load(std::memory_order_relaxed);
    uint16_t tw = 0u;
    uint16_t th = 0u;
    uint16_t kbps = 65000u;
    [self resolveTargetWidth:&tw height:&th maxBitrateKbps:&kbps];
    sc.target_width = tw;
    sc.target_height = th;
    sc.target_fps = _cfg.target_fps ? _cfg.target_fps : 120u;
    sc.max_bitrate_kbps = kbps;
    sc.codec = _cfg.codec;
    sc.preset = _cfg.preset;
    if (isAndroid) {
        sc.hi_dpi = MD_STREAM_FLAG_HIDPI |
                    (_streamAudio.load(std::memory_order_relaxed) ? MD_STREAM_FLAG_AUDIO : 0u);
    } else {
        sc.hi_dpi = MD_STREAM_FLAG_HIDPI | MD_STREAM_FLAG_CLIENT_CURSOR |
                    ((_cfg.codec == MD_CODEC_HEVC && _cfg.preset == MD_QUALITY_CRISP_TEXT)
                         ? MD_STREAM_FLAG_CHROMA_444 : 0u) |
                    (_streamAudio.load(std::memory_order_relaxed) ? MD_STREAM_FLAG_AUDIO : 0u);
    }
    if (_hasAppliedStreamCfg &&
        _appliedStreamCfg.target_width == sc.target_width &&
        _appliedStreamCfg.target_height == sc.target_height &&
        _appliedStreamCfg.target_fps == sc.target_fps &&
        _appliedStreamCfg.max_bitrate_kbps == sc.max_bitrate_kbps &&
        _appliedStreamCfg.codec == sc.codec &&
        _appliedStreamCfg.preset == sc.preset &&
        _appliedStreamCfg.hi_dpi == sc.hi_dpi) {
        return;
    }
    bool codecChanged = (!_hasAppliedStreamCfg ||
                         _appliedStreamCfg.codec != sc.codec ||
                         ((_appliedStreamCfg.hi_dpi ^ sc.hi_dpi) & MD_STREAM_FLAG_CHROMA_444) != 0u);
    MdStatus send_st = fc_mac_viewer_session_set_stream_config(_session, &sc);
    if (send_st != MD_OK) {
        _hasAppliedStreamCfg = NO;
        return;
    }
    _cfg.target_width = sc.target_width;
    _cfg.target_height = sc.target_height;
    _cfg.max_bitrate_kbps = sc.max_bitrate_kbps;
    _appliedStreamCfg = sc;
    _hasAppliedStreamCfg = YES;
    if (codecChanged) {
        _lastEnqueuedFrameId.store(0u, std::memory_order_relaxed);
        _decodeForceFlush.store(true, std::memory_order_release);
        _awaitingKeyframe.store(true, std::memory_order_release);
        [self requestIdrThrottledUs:0u];
    }
}

/* Toolbar Actions */

- (void)onStreamMenu:(id)sender {
    (void)sender;
    bool isAndroid = _isAndroidHost.load(std::memory_order_relaxed);
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Stream"];

    NSMenuItem *rHdr = [[NSMenuItem alloc] initWithTitle:@"Resolution" action:nil keyEquivalent:@""];
    rHdr.enabled = NO;
    [menu addItem:rHdr];
    struct { NSString *title; FcViewerResMode mode; } resChoices[3] = {
        {@"Native", FC_RES_NATIVE},
        {isAndroid ? @"1600p" : @"2560 x 1600", FC_RES_1600P},
        {isAndroid ? @"1080p" : @"1920 x 1080", FC_RES_1080P}
    };
    for (int i = 0; i < 3; ++i) {
        NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:resChoices[i].title
                                                    action:@selector(onPickResolution:)
                                             keyEquivalent:@""];
        it.target = self;
        it.tag = (NSInteger)resChoices[i].mode;
        it.state = (_resMode == resChoices[i].mode) ? NSControlStateValueOn : NSControlStateValueOff;
        [menu addItem:it];
    }

    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *qHdr = [[NSMenuItem alloc] initWithTitle:@"Quality" action:nil keyEquivalent:@""];
    qHdr.enabled = NO;
    [menu addItem:qHdr];
    struct { NSString *title; MdQualityPreset preset; } presets[3] = {
        {@"Crisp Text", MD_QUALITY_CRISP_TEXT},
        {@"Balanced", MD_QUALITY_BALANCED},
        {@"Low Bandwidth", MD_QUALITY_LOW_BANDWIDTH}
    };
    for (int i = 0; i < 3; ++i) {
        NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:presets[i].title
                                                    action:@selector(onPickPreset:)
                                             keyEquivalent:@""];
        it.target = self;
        it.tag = (NSInteger)presets[i].preset;
        it.state = (_cfg.preset == presets[i].preset) ? NSControlStateValueOn : NSControlStateValueOff;
        [menu addItem:it];
    }

    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *fHdr = [[NSMenuItem alloc] initWithTitle:@"Frame Rate" action:nil keyEquivalent:@""];
    fHdr.enabled = NO;
    [menu addItem:fHdr];
    std::vector<uint16_t> fpsChoices = {60u, 90u, 120u};
    uint16_t hMaxFps = _hostMaxFps.load(std::memory_order_relaxed);
    if (hMaxFps > 120u && hMaxFps <= 240u) {
        fpsChoices.push_back(hMaxFps);
    }
    for (uint16_t fv : fpsChoices) {
        NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"%u FPS", (unsigned)fv]
                                                    action:@selector(onPickFps:)
                                             keyEquivalent:@""];
        it.target = self;
        it.tag = (NSInteger)fv;
        it.state = (_cfg.target_fps == fv) ? NSControlStateValueOn : NSControlStateValueOff;
        [menu addItem:it];
    }

    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *cHdr = [[NSMenuItem alloc] initWithTitle:@"Codec" action:nil keyEquivalent:@""];
    cHdr.enabled = NO;
    [menu addItem:cHdr];
    NSMenuItem *hevc = [[NSMenuItem alloc] initWithTitle:@"HEVC" action:@selector(onPickCodec:) keyEquivalent:@""];
    hevc.target = self; hevc.tag = (NSInteger)MD_CODEC_HEVC;
    hevc.state = (_cfg.codec == MD_CODEC_HEVC) ? NSControlStateValueOn : NSControlStateValueOff;
    [menu addItem:hevc];
    NSMenuItem *h264 = [[NSMenuItem alloc] initWithTitle:@"H.264" action:@selector(onPickCodec:) keyEquivalent:@""];
    h264.target = self; h264.tag = (NSInteger)MD_CODEC_H264;
    h264.state = (_cfg.codec == MD_CODEC_H264) ? NSControlStateValueOn : NSControlStateValueOff;
    [menu addItem:h264];

    if (isAndroid || _audioBtn.hidden || _fullScreenBtn.hidden) {
        [menu addItem:[NSMenuItem separatorItem]];
        if (isAndroid || _audioBtn.hidden) {
            NSMenuItem *aud = [[NSMenuItem alloc] initWithTitle:@"Audio" action:@selector(onToggleAudio:) keyEquivalent:@""];
            aud.target = self;
            aud.state = _streamAudio.load(std::memory_order_relaxed) ? NSControlStateValueOn : NSControlStateValueOff;
            [menu addItem:aud];
        }
        if (isAndroid) {
            NSMenuItem *pin = [[NSMenuItem alloc] initWithTitle:@"Keep On Top"
                                                         action:@selector(onToggleKeepOnTop:)
                                                  keyEquivalent:@""];
            pin.target = self;
            pin.state = _keepOnTop ? NSControlStateValueOn : NSControlStateValueOff;
            [menu addItem:pin];
        } else if (_fullScreenBtn.hidden) {
            BOOL isFS = (_window && (_window.styleMask & NSWindowStyleMaskFullScreen) != 0);
            NSMenuItem *fs = [[NSMenuItem alloc] initWithTitle:(isFS ? @"Exit Full Screen" : @"Full Screen")
                                                        action:@selector(onToggleFullScreen:)
                                                 keyEquivalent:@""];
            fs.target = self;
            [menu addItem:fs];
        }
    }

    [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(0, -4) inView:_streamMenuBtn];
}

- (void)sendAndroidAction:(uint8_t)actionId arg:(uint8_t)arg {
    if (!_session || _closing.load(std::memory_order_acquire)) return;
    (void)fc_mac_viewer_session_send_android_action(_session, actionId, arg);
}

- (void)onAndroidBack:(id)sender {
    (void)sender;
    [self sendAndroidAction:(uint8_t)MD_ANDROID_ACTION_BACK arg:0u];
}

- (void)onAndroidHome:(id)sender {
    (void)sender;
    [self sendAndroidAction:(uint8_t)MD_ANDROID_ACTION_HOME arg:0u];
}

- (void)onAndroidRecents:(id)sender {
    (void)sender;
    [self sendAndroidAction:(uint8_t)MD_ANDROID_ACTION_RECENTS arg:0u];
}

- (void)onAndroidToggleScreenOff:(id)sender {
    (void)sender;
    bool next = !_androidScreenOff.load(std::memory_order_acquire);
    _androidScreenOff.store(next, std::memory_order_release);
    if (_screenOffBtn) {
        style_toggle_btn(_screenOffBtn, @"Screen Off", next ? YES : NO);
        [self layoutToolbar];
    }
    [self sendAndroidAction:(uint8_t)MD_ANDROID_ACTION_SCREEN_OFF
                        arg:next ? MD_ANDROID_SCREEN_OFF : MD_ANDROID_SCREEN_ON];
}

- (void)onAndroidMenuAction:(NSMenuItem *)item {
    if (!item) return;
    [self sendAndroidAction:(uint8_t)item.tag arg:0u];
}

- (void)onAndroidPhoneMenu:(id)sender {
    (void)sender;
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Phone"];

    if (_recentsBtn.hidden) {
        NSMenuItem *rec = [[NSMenuItem alloc] initWithTitle:@"Recents"
                                                     action:@selector(onAndroidRecents:)
                                              keyEquivalent:@""];
        rec.target = self;
        [menu addItem:rec];
        [menu addItem:[NSMenuItem separatorItem]];
    }

    NSMenuItem *scrOff = [[NSMenuItem alloc] initWithTitle:@"Screen Off"
                                                    action:@selector(onAndroidToggleScreenOff:)
                                             keyEquivalent:@""];
    scrOff.target = self;
    scrOff.state = _androidScreenOff.load(std::memory_order_relaxed)
                       ? NSControlStateValueOn : NSControlStateValueOff;
    [menu addItem:scrOff];
    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *wake = [[NSMenuItem alloc] initWithTitle:@"Wake"
                                                  action:@selector(onAndroidMenuAction:)
                                           keyEquivalent:@""];
    wake.target = self;
    wake.tag = (NSInteger)MD_ANDROID_ACTION_WAKE;
    [menu addItem:wake];

    NSMenuItem *pwr = [[NSMenuItem alloc] initWithTitle:@"Power"
                                                 action:@selector(onAndroidMenuAction:)
                                          keyEquivalent:@""];
    pwr.target = self;
    pwr.tag = (NSInteger)MD_ANDROID_ACTION_POWER;
    [menu addItem:pwr];

    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *vup = [[NSMenuItem alloc] initWithTitle:@"Volume Up"
                                                 action:@selector(onAndroidMenuAction:)
                                          keyEquivalent:@""];
    vup.target = self;
    vup.tag = (NSInteger)MD_ANDROID_ACTION_VOLUME_UP;
    [menu addItem:vup];

    NSMenuItem *vdn = [[NSMenuItem alloc] initWithTitle:@"Volume Down"
                                                 action:@selector(onAndroidMenuAction:)
                                          keyEquivalent:@""];
    vdn.target = self;
    vdn.tag = (NSInteger)MD_ANDROID_ACTION_VOLUME_DOWN;
    [menu addItem:vdn];

    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *notif = [[NSMenuItem alloc] initWithTitle:@"Notifications"
                                                   action:@selector(onAndroidMenuAction:)
                                            keyEquivalent:@""];
    notif.target = self;
    notif.tag = (NSInteger)MD_ANDROID_ACTION_NOTIFICATIONS;
    [menu addItem:notif];

    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *aud = [[NSMenuItem alloc] initWithTitle:@"Audio"
                                                 action:@selector(onToggleAudio:)
                                          keyEquivalent:@""];
    aud.target = self;
    aud.state = _streamAudio.load(std::memory_order_relaxed) ? NSControlStateValueOn : NSControlStateValueOff;
    [menu addItem:aud];

    [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(0, -4) inView:_phoneMenuBtn];
}

- (void)onPickResolution:(NSMenuItem *)item {
    _resMode = (FcViewerResMode)item.tag;
    [self applyStreamConfigNow];
}

- (void)onPickPreset:(NSMenuItem *)item {
    _cfg.preset = (MdQualityPreset)item.tag;
    [self applyStreamConfigNow];
}

- (void)onPickFps:(NSMenuItem *)item {
    _cfg.target_fps = (uint16_t)item.tag;
    [self applyStreamConfigNow];
}

- (void)onPickCodec:(NSMenuItem *)item {
    _cfg.codec = (MdVideoCodec)item.tag;
    [self applyStreamConfigNow];
}

- (void)onToggleAudio:(id)sender {
    (void)sender;
    bool next = !_streamAudio.load(std::memory_order_acquire);
    [self setStreamAudioEnabled:next ? YES : NO];
    BOOL isAndroid = _isAndroidHost.load(std::memory_order_relaxed) ? YES : NO;
    [[NSNotificationCenter defaultCenter]
        postNotificationName:@"FcViewerAudioPrefChangedNotification"
                      object:nil
                    userInfo:@{ @"isAndroid" : @(isAndroid), @"enabled" : @(next ? YES : NO) }];
}

- (void)onToggleSwapCmdCtrl:(id)sender {
    (void)sender;
    bool next = !_swapCmdCtrl.load(std::memory_order_acquire);
    _swapCmdCtrl.store(next, std::memory_order_release);
    style_toggle_btn(_swapBtn, @"Swap Cmd/Ctrl", next ? YES : NO);
    [self layoutToolbar];
}

- (void)onToggleShortcuts:(id)sender {
    (void)sender;
    bool next = !_captureShortcuts.load(std::memory_order_acquire);
    _captureShortcuts.store(next, std::memory_order_release);
    style_toggle_btn(_shortcutBtn, @"Shortcuts", next ? YES : NO);
    [self layoutToolbar];
    if (next) [self installEventTapIfWanted];
    else [self removeEventTap];
}

- (void)onToggleKeepOnTop:(id)sender {
    (void)sender;
    _keepOnTop = !_keepOnTop;
    [self applyWindowFloatingPolicy];
}

- (void)toggleFullScreenSafe {
    if (!_window) return;
    if (_isAndroidHost.load(std::memory_order_relaxed) &&
        (_window.styleMask & NSWindowStyleMaskFullScreen) == 0 &&
        _keepOnTop) {
        /* Switch off FullScreenAuxiliary before entering Full Screen so AppKit never throws. */
        _window.level = NSNormalWindowLevel;
        _window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    }
    [_window toggleFullScreen:nil];
}

- (void)onToggleFullScreen:(id)sender {
    (void)sender;
    [self toggleFullScreenSafe];
}

- (void)onDisconnect:(id)sender {
    (void)sender;
    [self closeViewer];
}

- (void)setCursorHighlightEnabled:(BOOL)enabled {
    _cursorHighlight.store(enabled ? true : false, std::memory_order_release);
    if (!enabled && _canvasView) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_canvasView.cursorRingLayer.hidden = YES;
        });
    }
}

- (void)setSyncClipboardEnabled:(BOOL)enabled {
    _syncClipboard.store(enabled ? true : false, std::memory_order_release);
}

- (void)setStreamAudioEnabled:(BOOL)enabled {
    bool want = enabled ? true : false;
    _streamAudio.store(want, std::memory_order_release);
    if (want) {
        _audioPlayer.start(48000u);
    } else {
        _audioPlayer.stop();
    }
    void (^applyOnMain)(void) = ^{
        if (self->_closing.load(std::memory_order_acquire)) return;
        self->_cfg.stream_audio = want;
        if (self->_audioBtn) {
            style_toggle_btn(self->_audioBtn, @"Audio", want ? YES : NO);
            [self layoutToolbar];
        }
        [self applyStreamConfigNow];
    };
    if ([NSThread isMainThread]) {
        applyOnMain();
    } else {
        dispatch_async(dispatch_get_main_queue(), applyOnMain);
    }
}

- (void)enqueueAudioBytes:(const uint8_t *)pcm len:(size_t)len seq:(uint32_t)seq sampleRate:(uint32_t)sr channels:(uint8_t)ch {
    if (_closing.load(std::memory_order_acquire) || !_streamAudio.load(std::memory_order_acquire)) return;
    _audioPlayer.enqueue(pcm, len, seq, sr, ch);
}

- (void)focusWindow {
    if (_closing.load(std::memory_order_acquire) || !_window) return;
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

/* NSWindowDelegate */

- (void)windowDidResize:(NSNotification *)notification {
    (void)notification;
    [self layoutToolbar];
    [_canvasView syncBackingScale];
    [_resizeTimer invalidate];
    _resizeTimer = [NSTimer scheduledTimerWithTimeInterval:0.25
                                                    target:self
                                                  selector:@selector(onResizeSettled:)
                                                  userInfo:nil
                                                   repeats:NO];
}

- (void)windowDidChangeBackingProperties:(NSNotification *)notification {
    (void)notification;
    [_canvasView syncBackingScale];
}

- (void)windowDidChangeScreen:(NSNotification *)notification {
    (void)notification;
    [_canvasView syncBackingScale];
}

- (void)onResizeSettled:(NSTimer *)timer {
    (void)timer;
    _resizeTimer = nil;
    [self applyStreamConfigNow];
}

- (void)windowWillEnterFullScreen:(NSNotification *)notification {
    (void)notification;
    _enteringFullScreen = YES;
}

- (void)windowDidEnterFullScreen:(NSNotification *)notification {
    (void)notification;
    _enteringFullScreen = NO;
    if (_pendingCloseAfterExitFS && _window) {
        if (!_exitingFullScreen) {
            _exitingFullScreen = YES;
            [_window toggleFullScreen:nil];
        }
        return;
    }
    style_toggle_btn(_fullScreenBtn, @"Exit Full Screen", NO);
    [self layoutToolbar];
    [self scheduleToolbarAutoHide];
}

- (void)windowDidFailToEnterFullScreen:(NSWindow *)window {
    (void)window;
    _enteringFullScreen = NO;
    if (_pendingCloseAfterExitFS) {
        [self finishWindowClose];
    }
}

- (void)windowWillExitFullScreen:(NSNotification *)notification {
    (void)notification;
    _exitingFullScreen = YES;
}

- (void)windowDidExitFullScreen:(NSNotification *)notification {
    (void)notification;
    _exitingFullScreen = NO;
    if (_pendingCloseAfterExitFS) {
        [self finishWindowClose];
        return;
    }
    style_toggle_btn(_fullScreenBtn, @"Full Screen", NO);
    [self applyWindowFloatingPolicy];
    [self layoutToolbar];
}

- (void)windowDidFailToExitFullScreen:(NSWindow *)window {
    (void)window;
    _exitingFullScreen = NO;
    if (_pendingCloseAfterExitFS) {
        [self finishWindowClose];
    }
}

- (void)windowDidBecomeKey:(NSNotification *)notification {
    (void)notification;
    [self pollLocalClipboard];
}

- (void)windowDidResignKey:(NSNotification *)notification {
    (void)notification;
    [self unhideCursorIfNeeded];
    [self releaseAllHeldKeys];
    [self releaseAllHeldMouseButtons];
}

- (void)windowWillClose:(NSNotification *)notification {
    (void)notification;
    [self teardownResources];
}

- (void)teardownResources {
    if (_closing.exchange(true, std::memory_order_acq_rel)) return;

    _hasClientCursor = NO;
    _remoteCursor = nil;
    _pointerInsideVideo = NO;
    [self unhideCursorIfNeeded];
    [[NSCursor arrowCursor] set];
    [self removeEventTap];
    if (_scrollFlushTimer) {
        dispatch_source_cancel(_scrollFlushTimer);
        _scrollFlushTimer = nil;
    }
    _scrollHasPending = NO;
    _scrollPendingDx = 0;
    _scrollPendingDy = 0;
    [_statsTimer invalidate]; _statsTimer = nil;
    [_hideBarTimer invalidate]; _hideBarTimer = nil;
    [_resizeTimer invalidate]; _resizeTimer = nil;

    if (_wakeObserver) {
        [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:_wakeObserver];
        _wakeObserver = nil;
    }

    [self releaseAllHeldKeys];
    [self releaseAllHeldMouseButtons];
    _audioPlayer.stop();

    if (_decodeQueue) {
        dispatch_sync(_decodeQueue, ^{});
    }

    FcMacViewerSession *sess = _session;
    if (sess) {
        fc_mac_viewer_session_disconnect(sess);
    }

    if (_decodeQueue) {
        dispatch_sync(_decodeQueue, ^{});
    }

    if (_canvasView.displayLayer) {
        [_canvasView.displayLayer.sampleBufferRenderer flush];
    }

    _session = NULL;
    if (sess) {
        FcScreenViewerController *retainedSelf = self;
        dispatch_group_notify(_connectGroup, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            fc_mac_viewer_session_destroy(sess);
            (void)retainedSelf;
        });
    }

    pthread_mutex_lock(&_decodeMu);
    _converter.reset();
    pthread_mutex_unlock(&_decodeMu);

    if (_uiCb) {
        _uiCb(_uiCtx, false, "closed", NULL);
        _uiCb = NULL;
    }
}

static NSMutableSet<FcScreenViewerController *> *fc_exiting_viewers(void) {
    static NSMutableSet<FcScreenViewerController *> *s_set = nil;
    if (!s_set) {
        s_set = [NSMutableSet set];
    }
    return s_set;
}

- (void)finishWindowClose {
    _pendingCloseAfterExitFS = NO;
    _enteringFullScreen = NO;
    _exitingFullScreen = NO;
    NSWindow *w = _window;
    _window = nil;
    if (w) {
        w.delegate = nil;
        [w orderOut:nil];
        [w close];
    }
    [fc_exiting_viewers() removeObject:self];
}

- (void)closeViewer {
    [self teardownResources];
    NSWindow *w = _window;
    if (!w) {
        [fc_exiting_viewers() removeObject:self];
        return;
    }
    BOOL isFS = ((w.styleMask & NSWindowStyleMaskFullScreen) != 0);
    if (isFS || _enteringFullScreen || _exitingFullScreen) {
        /* Never call [NSWindow close] synchronously while AppKit's full-screen transition
         * controller is active; wait for windowDidExitFullScreen: to prevent SIGSEGV in
         * -[_NSExitFullScreenTransitionController dealloc]. */
        _pendingCloseAfterExitFS = YES;
        [fc_exiting_viewers() addObject:self];
        if (isFS && !_exitingFullScreen) {
            _exitingFullScreen = YES;
            [w toggleFullScreen:nil];
        }
        __weak FcScreenViewerController *weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2000 * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
                           FcScreenViewerController *strong = weakSelf;
                           if (strong && strong->_pendingCloseAfterExitFS) {
                               [strong finishWindowClose];
                           }
                       });
        return;
    }
    [self finishWindowClose];
}

@end

static void ui_viewer_on_frame(void *ctx,
                               const uint8_t *annexb,
                               size_t len,
                               uint32_t frame_id,
                               uint64_t pts_us,
                               MdVideoCodec codec,
                               uint16_t width,
                               uint16_t height,
                               uint8_t flags) {
    FcScreenViewerController *ctrl = (__bridge FcScreenViewerController *)ctx;
    if (!ctrl) return;
    [ctrl enqueueVideoFrame:annexb len:len frameId:frame_id ptsUs:pts_us
                      codec:codec width:width height:height flags:flags];
}

static void ui_viewer_on_state(void *ctx,
                               const char *phase,
                               const char *platform,
                               const char *host_name,
                               const char *error_msg) {
    FcScreenViewerController *ctrl = (__bridge FcScreenViewerController *)ctx;
    if (!ctrl) return;
    NSString *p = phase ? [NSString stringWithUTF8String:phase] : @"";
    NSString *pl = platform ? [NSString stringWithUTF8String:platform] : @"";
    NSString *hn = host_name ? [NSString stringWithUTF8String:host_name] : @"";
    NSString *err = error_msg ? [NSString stringWithUTF8String:error_msg] : @"";
    dispatch_async(dispatch_get_main_queue(), ^{
        [ctrl handleStatePhase:p platform:pl hostName:hn errorMsg:err];
    });
}

static void ui_viewer_on_clipboard(void *ctx, const char *utf8, size_t len) {
    FcScreenViewerController *ctrl = (__bridge FcScreenViewerController *)ctx;
    if (!ctrl || !utf8 || len == 0u) return;
    NSString *text = [[NSString alloc] initWithBytes:utf8 length:len encoding:NSUTF8StringEncoding];
    if (!text) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [ctrl handleRemoteClipboardText:text];
    });
}

static void ui_viewer_on_cursor(void *ctx, uint16_t nx, uint16_t ny, uint16_t dw, uint16_t dh) {
    (void)dw; (void)dh;
    FcScreenViewerController *ctrl = (__bridge FcScreenViewerController *)ctx;
    if (!ctrl) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [ctrl updateVideoCursorFromHostX:nx y:ny];
    });
}

static void ui_viewer_on_cursor_shape(void *ctx,
                                      bool visible,
                                      uint8_t fmt,
                                      uint16_t w,
                                      uint16_t h,
                                      uint16_t hx,
                                      uint16_t hy,
                                      uint32_t sid,
                                      const uint8_t *bgra,
                                      size_t bgra_len) {
    FcScreenViewerController *ctrl = (__bridge FcScreenViewerController *)ctx;
    if (!ctrl) return;
    NSData *copy = (bgra && bgra_len > 0u) ? [NSData dataWithBytes:bgra length:bgra_len] : nil;
    dispatch_async(dispatch_get_main_queue(), ^{
        [ctrl handleRemoteCursorShapeVisible:visible ? YES : NO
                                      format:fmt
                                       width:w
                                      height:h
                                        hotX:hx
                                        hotY:hy
                                     shapeId:sid
                                        bgra:copy];
    });
}

static void ui_viewer_on_audio(void *ctx,
                               const uint8_t *audio_data,
                               size_t audio_len,
                               uint32_t seq,
                               uint64_t pts_us,
                               uint32_t sample_rate,
                               uint8_t channels,
                               uint8_t format,
                               uint16_t frame_samples) {
    (void)pts_us; (void)frame_samples;
    FcScreenViewerController *ctrl = (__bridge FcScreenViewerController *)ctx;
    if (!ctrl || !audio_data || audio_len == 0u || format != MD_AUDIO_FMT_PCM16) return;
    [ctrl enqueueAudioBytes:audio_data len:audio_len seq:seq sampleRate:sample_rate channels:channels];
}

static void ui_viewer_on_android_state(void *ctx,
                                       bool screen_off,
                                       uint8_t capture_mode,
                                       bool locked) {
    FcScreenViewerController *ctrl = (__bridge FcScreenViewerController *)ctx;
    if (!ctrl) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [ctrl handleAndroidStateScreenOff:screen_off ? YES : NO
                              captureMode:capture_mode
                                   locked:locked ? YES : NO];
    });
}

/* =========================================================================
 * Multi-Window Viewer Registry Called By md_mac_app.mm
 * ========================================================================= */

static NSMutableDictionary<NSString *, FcScreenViewerController *> *fc_active_viewers(void) {
    static NSMutableDictionary<NSString *, FcScreenViewerController *> *s_map = nil;
    if (!s_map) {
        s_map = [NSMutableDictionary dictionary];
    }
    return s_map;
}

struct FcViewerWindowWrap {
    FcViewerUiEventFn fn;
    void *ctx;
    NSString *key;
    __weak FcScreenViewerController *owner;
};

static void viewer_multi_ui_cb(void *ctx, bool covered, const char *phase, const char *err) {
    FcViewerWindowWrap *w = (FcViewerWindowWrap *)ctx;
    if (!w) return;
    FcViewerUiEventFn fn = w->fn;
    void *uctx = w->ctx;
    if (!covered && phase && std::strcmp(phase, "closed") == 0) {
        NSString *key = w->key;
        FcScreenViewerController *owner = w->owner;
        dispatch_async(dispatch_get_main_queue(), ^{
            NSMutableDictionary<NSString *, FcScreenViewerController *> *map = fc_active_viewers();
            if (key != nil && owner != nil && map[key] == owner) {
                [map removeObjectForKey:key];
            }
            bool any_open = (map.count > 0u);
            if (fn) fn(uctx, any_open, any_open ? "connected" : "closed", err);
        });
        delete w;
        return;
    }
    if (fn) fn(uctx, covered, phase, err);
}

bool fc_mac_viewer_open_window(const FcMacViewerConfig *cfg,
                               FcViewerUiEventFn on_ui_event,
                               void *ui_ctx) {
    if (!cfg) return false;
    @autoreleasepool {
        NSMutableDictionary<NSString *, FcScreenViewerController *> *map = fc_active_viewers();
        NSString *key = (cfg->server_id[0] != '\0')
                            ? [NSString stringWithUTF8String:cfg->server_id]
                            : [NSString stringWithUTF8String:cfg->base_url];
        if (!key || key.length == 0) key = @"default";

        FcScreenViewerController *existing = map[key];
        if (existing != nil) {
            [existing focusWindow];
            return true;
        }
        FcViewerWindowWrap *w = new FcViewerWindowWrap{on_ui_event, ui_ctx, key, nil};
        FcScreenViewerController *ctrl = [[FcScreenViewerController alloc] initWithConfig:cfg
                                                                               uiCallback:viewer_multi_ui_cb
                                                                                    uiCtx:w];
        w->owner = ctrl;
        map[key] = ctrl;
        [ctrl openAndConnect];
        return true;
    }
}

void fc_mac_viewer_close_window(void) {
    @autoreleasepool {
        NSMutableDictionary<NSString *, FcScreenViewerController *> *map = fc_active_viewers();
        NSArray<FcScreenViewerController *> *all = [map.allValues copy];
        [map removeAllObjects];
        for (FcScreenViewerController *v in all) {
            [v closeViewer];
        }
    }
}

bool fc_mac_viewer_is_window_open(void) {
    return fc_active_viewers().count > 0u;
}

void fc_mac_viewer_set_cursor_highlight(bool enabled) {
    for (FcScreenViewerController *v in fc_active_viewers().allValues) {
        [v setCursorHighlightEnabled:enabled ? YES : NO];
    }
}

void fc_mac_viewer_set_sync_clipboard(bool enabled) {
    for (FcScreenViewerController *v in fc_active_viewers().allValues) {
        [v setSyncClipboardEnabled:enabled ? YES : NO];
    }
}

void fc_mac_viewer_set_stream_audio(bool enabled) {
    for (FcScreenViewerController *v in fc_active_viewers().allValues) {
        if (![v isAndroidHost]) {
            [v setStreamAudioEnabled:enabled ? YES : NO];
        }
    }
}

void fc_mac_viewer_set_stream_audio_android(bool enabled) {
    for (FcScreenViewerController *v in fc_active_viewers().allValues) {
        if ([v isAndroidHost]) {
            [v setStreamAudioEnabled:enabled ? YES : NO];
        }
    }
}

bool fc_mac_viewer_selftest_perf_guards(void) {
    @autoreleasepool {
        /* 1. Non-blocking numeric IP connect: Pass 1 (allow_dns=false) must resolve literal IPv4
         * immediately without stalling on an unresolvable mDNS hostname. */
        MdEndpoint paths[MD_MAX_PATHS];
        size_t count = 0u;
        uint64_t t0 = md_now_us();
        append_unique_endpoint(paths, &count, "definitely-nonexistent-slow-host.invalid.local",
                               MD_DEFAULT_PORT, MD_PATH_LAN, false, false);
        append_unique_endpoint(paths, &count, "192.168.1.16",
                               MD_DEFAULT_PORT, MD_PATH_LAN, false, false);
        append_unique_endpoint(paths, &count, "192.168.1.16",
                               MD_DEFAULT_PORT, MD_PATH_LAN, false, false);
        uint64_t dt_us = md_now_us() - t0;
        if (count != 1u || std::strcmp(paths[0].host, "192.168.1.16") != 0 || dt_us > 50000u) {
            return false;
        }

        /* 2. FcAnnexBConverter must treat SEI-only and VPS/SPS/PPS-only packets as config-only
         * (returning NULL with is_config_only=true) instead of poisoning AVSampleBufferVideoRenderer,
         * while still marking VCL frames without format descriptions as non-config decode misses. */
        FcAnnexBConverter conv;
        bool is_key = false;
        bool fmt_changed = false;
        bool is_config_only = false;

        /* 2a. HEVC PREFIX_SEI (nt=39 -> header byte 0x4E = 39<<1) before fmt_desc_ */
        static const uint8_t kHevcSeiOnly[] = {
            0x00, 0x00, 0x00, 0x01, 0x4E, 0x01, 0x05, 0x04, 0xDE, 0xAD, 0xBE, 0xEF, 0x80
        };
        CMSampleBufferRef sb = conv.createSampleBuffer(
            kHevcSeiOnly, sizeof(kHevcSeiOnly), 1000u, MD_CODEC_HEVC, 0u,
            &is_key, &fmt_changed, &is_config_only);
        if (sb != NULL || !is_config_only) {
            if (sb) CFRelease(sb);
            return false;
        }

        /* 2b. H.264 SEI (nt=6 -> header byte 0x06) before fmt_desc_ */
        static const uint8_t kH264SeiOnly[] = {
            0x00, 0x00, 0x00, 0x01, 0x06, 0x05, 0x02, 0xAA, 0xBB, 0x80
        };
        sb = conv.createSampleBuffer(
            kH264SeiOnly, sizeof(kH264SeiOnly), 2000u, MD_CODEC_H264, 0u,
            &is_key, &fmt_changed, &is_config_only);
        if (sb != NULL || !is_config_only) {
            if (sb) CFRelease(sb);
            return false;
        }

        /* 2c. HEVC P-frame VCL (nt=1 -> header byte 0x02) before fmt_desc_ must NOT be config-only */
        static const uint8_t kHevcPFrame[] = {
            0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0xD0, 0x11, 0x22, 0x33
        };
        sb = conv.createSampleBuffer(
            kHevcPFrame, sizeof(kHevcPFrame), 3000u, MD_CODEC_HEVC, 0u,
            &is_key, &fmt_changed, &is_config_only);
        if (sb != NULL || is_config_only) {
            if (sb) CFRelease(sb);
            return false;
        }

        /* 2d. Standalone HEVC VPS+SPS+PPS config packet (no VCL) -> NULL with is_config_only=true */
        static const uint8_t kHevcConfigOnly[] = {
            0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF,
            0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00,
            0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xC1, 0x72, 0xB4, 0x62
        };
        sb = conv.createSampleBuffer(
            kHevcConfigOnly, sizeof(kHevcConfigOnly), 4000u, MD_CODEC_HEVC, MD_VIDEO_FLAG_CONFIG,
            &is_key, &fmt_changed, &is_config_only);
        if (sb != NULL || !is_config_only) {
            if (sb) CFRelease(sb);
            return false;
        }

        /* 3. AVSampleBufferDisplayLayer renderer flush recovery sanity check. */
        AVSampleBufferDisplayLayer *layer = [[AVSampleBufferDisplayLayer alloc] init];
        if (!layer || !layer.sampleBufferRenderer) {
            return false;
        }
        [layer.sampleBufferRenderer flush];
        if (layer.sampleBufferRenderer.status == AVQueuedSampleBufferRenderingStatusFailed) {
            return false;
        }

        /* 4. External Android chrome geometry invariants: exact 48 px header + 52 px dock = 100 px,
         * zero overlap with phone canvas, and clean [0, 65535] coordinate mapping over canvas. */
        if (kFcAndroidHeaderH != 48.0 || kFcAndroidDockH != 52.0 ||
            kFcAndroidChromeH != (kFcAndroidHeaderH + kFcAndroidDockH)) {
            return false;
        }
        double rx = 0.0, ry = 0.0, rw = 0.0, rh = 0.0;
        CGFloat testW = 392.0;
        CGFloat testH = 870.0;
        CGFloat canvasH = testH - kFcAndroidChromeH;
        fc_macos_viewer_compute_video_rect(testW, canvasH, 1080u, 2400u, &rx, &ry, &rw, &rh);
        if (rw < 300.0 || rh < 700.0 || (ry + rh) > canvasH + 0.5) {
            return false;
        }
        int32_t nx = -1, ny = -1;
        bool inside = fc_macos_viewer_map_point(rx + rw * 0.5, ry + rh * 0.5, rx, ry, rw, rh, &nx, &ny);
        if (!inside || nx < 32000 || nx > 33500 || ny < 32000 || ny > 33500) {
            return false;
        }

        /* 5. Android vector 3-button nav icons + dead-center dock layout invariants. */
        const FcAndroidNavGlyph kGlyphs[3] = {
            FC_ANDROID_NAV_BACK, FC_ANDROID_NAV_HOME, FC_ANDROID_NAV_RECENTS
        };
        for (int gi = 0; gi < 3; ++gi) {
            NSImage *icon = make_android_nav_icon(kGlyphs[gi]);
            if (!icon || icon.size.width != 18.0 || icon.size.height != 18.0) {
                return false;
            }
            NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
                initWithBitmapDataPlanes:NULL
                              pixelsWide:36
                              pixelsHigh:36
                           bitsPerSample:8
                         samplesPerPixel:4
                                hasAlpha:YES
                                isPlanar:NO
                          colorSpaceName:NSCalibratedRGBColorSpace
                             bytesPerRow:0
                            bitsPerPixel:0];
            if (!rep) return false;
            NSGraphicsContext *ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
            if (!ctx) return false;
            [NSGraphicsContext saveGraphicsState];
            [NSGraphicsContext setCurrentContext:ctx];
            [icon drawInRect:NSMakeRect(0.0, 0.0, 36.0, 36.0)
                    fromRect:NSZeroRect
                   operation:NSCompositingOperationSourceOver
                    fraction:1.0];
            [NSGraphicsContext restoreGraphicsState];
            const uint8_t *px = rep.bitmapData;
            int lit_pixels = 0;
            if (px) {
                const NSInteger stride = rep.bytesPerRow;
                for (NSInteger py = 0; py < 36; ++py) {
                    for (NSInteger pxx = 0; pxx < 36; ++pxx) {
                        if (px[py * stride + pxx * 4 + 3] > 200u) lit_pixels++;
                    }
                }
            }
            if (lit_pixels < 40) return false;
        }

        CGFloat navX = 0.0, phoneX = 0.0;
        BOOL showScreenOff = NO;
        /* Default 392 pt width: dead-center 156 pt nav group + Screen Off left + Phone right, zero overlap. */
        fc_android_dock_layout(392.0, 86.0, 64.0, &navX, &phoneX, &showScreenOff);
        if (!showScreenOff || navX != 118.0 || phoneX != 316.0 ||
            (kFcAndroidDockPadX + 86.0 + kFcAndroidDockGap) > navX ||
            (navX + kFcAndroidNavGroupW + kFcAndroidDockGap) > phoneX) {
            return false;
        }
        /* Threshold 380 pt width: still fits cleanly with zero overlap. */
        fc_android_dock_layout(380.0, 86.0, 64.0, &navX, &phoneX, &showScreenOff);
        if (!showScreenOff || navX != 112.0 || phoneX != 304.0 ||
            (kFcAndroidDockPadX + 86.0 + kFcAndroidDockGap) > navX ||
            (navX + kFcAndroidNavGroupW + kFcAndroidDockGap) > phoneX) {
            return false;
        }
        /* Narrow 360 pt minSize: Screen Off tucks into Phone menu, nav group stays dead-center. */
        fc_android_dock_layout(360.0, 86.0, 64.0, &navX, &phoneX, &showScreenOff);
        if (showScreenOff || navX != 102.0 || phoneX != 284.0 ||
            (navX + kFcAndroidNavGroupW + kFcAndroidDockGap) > phoneX) {
            return false;
        }
        return true;
    }
}
