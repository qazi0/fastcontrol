/*
 * fastcontrol: Native iOS Live Screen Viewer
 * Zero-copy VideoToolbox AVSampleBufferDisplayLayer + C17 md_transport_client + AudioUnit RemoteIO.
 * Supports iPhone/iPad -> Mac, Windows, and Android hosts with 120 Hz ProMotion, touch/trackpad,
 * remote keyboard, clipboard paste, and low-latency audio.
 */

#import "FcIosScreenViewController.h"
#import "FcIosSpki.h"

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <QuartzCore/QuartzCore.h>
#import <VideoToolbox/VideoToolbox.h>

#include "screen/md_crypto.h"
#include "screen/md_input.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_types.h"
#include "screen/md_wire.h"
#include "yyjson.h"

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
#include <string>
#include <vector>

@implementation FcIosScreenLaunchConfig
@end

/* =========================================================================
 * Annex-B -> Length-Prefixed CMSampleBuffer Assembler (HEVC + H.264)
 * ========================================================================= */

class FcIosSampleBufferAssembler {
public:
    FcIosSampleBufferAssembler() = default;
    ~FcIosSampleBufferAssembler() { reset(); }

    void reset() {
        if (fmt_desc_) {
            CFRelease(fmt_desc_);
            fmt_desc_ = NULL;
        }
        vps_.clear();
        sps_.clear();
        pps_.clear();
        codec_ = (MdVideoCodec)0;
        width_ = 0u;
        height_ = 0u;
        pending_fmt_change_ = false;
    }

    CMSampleBufferRef createSampleBuffer(const uint8_t *annexb,
                                         size_t len,
                                         MdVideoCodec codec,
                                         bool *out_is_keyframe,
                                         bool *out_format_changed,
                                         bool *out_is_config_only) {
        if (out_is_keyframe) *out_is_keyframe = false;
        if (out_format_changed) *out_format_changed = false;
        if (out_is_config_only) *out_is_config_only = false;
        if (!annexb || len < 4u) return NULL;

        if (codec != codec_) {
            reset();
            codec_ = codec;
        }

        scratch_.clear();
        scratch_.reserve(len + 64u);

        bool params_changed = false;
        bool is_keyframe = false;
        bool has_vcl = false;

        size_t sc_len = 0u;
        size_t pos = findStartCode(annexb, len, 0u, &sc_len);
        while (pos < len) {
            size_t nalu_start = pos + sc_len;
            size_t next_sc_len = 0u;
            size_t next_pos = findStartCode(annexb, len, nalu_start, &next_sc_len);
            size_t nalu_len = (next_pos > nalu_start) ? (next_pos - nalu_start) : 0u;
            while (nalu_len > 0u && annexb[nalu_start + nalu_len - 1u] == 0x00u) {
                nalu_len--;
            }

            if (nalu_len > 0u) {
                const uint8_t *nalu = annexb + nalu_start;
                bool is_param = false;
                if (codec == MD_CODEC_HEVC) {
                    uint8_t ntype = (uint8_t)((nalu[0] >> 1u) & 0x3Fu);
                    if (ntype == 32u) {
                        if (vps_.size() != nalu_len || std::memcmp(vps_.data(), nalu, nalu_len) != 0) {
                            vps_.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                        is_param = true;
                    } else if (ntype == 33u) {
                        if (sps_.size() != nalu_len || std::memcmp(sps_.data(), nalu, nalu_len) != 0) {
                            sps_.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                        is_param = true;
                    } else if (ntype == 34u) {
                        if (pps_.size() != nalu_len || std::memcmp(pps_.data(), nalu, nalu_len) != 0) {
                            pps_.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                        is_param = true;
                    } else if (ntype == 19u || ntype == 20u || ntype == 21u) {
                        is_keyframe = true;
                        has_vcl = true;
                    } else if (ntype < 32u) {
                        has_vcl = true;
                    }
                } else if (codec == MD_CODEC_H264) {
                    uint8_t ntype = (uint8_t)(nalu[0] & 0x1Fu);
                    if (ntype == 7u) {
                        if (sps_.size() != nalu_len || std::memcmp(sps_.data(), nalu, nalu_len) != 0) {
                            sps_.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                        is_param = true;
                    } else if (ntype == 8u) {
                        if (pps_.size() != nalu_len || std::memcmp(pps_.data(), nalu, nalu_len) != 0) {
                            pps_.assign(nalu, nalu + nalu_len);
                            params_changed = true;
                        }
                        is_param = true;
                    } else if (ntype == 5u) {
                        is_keyframe = true;
                        has_vcl = true;
                    } else if (ntype >= 1u && ntype <= 5u) {
                        has_vcl = true;
                    }
                }

                if (!is_param) {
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
                if (!has_vcl && out_is_config_only) *out_is_config_only = true;
                return NULL;
            }
            pending_fmt_change_ = true;
        }
        if (!has_vcl || !fmt_desc_ || scratch_.empty()) {
            if (!has_vcl && out_is_config_only) *out_is_config_only = true;
            return NULL;
        }
        if (out_format_changed) *out_format_changed = pending_fmt_change_;
        pending_fmt_change_ = false;

        CMBlockBufferRef block = NULL;
        OSStatus err = CMBlockBufferCreateWithMemoryBlock(
            kCFAllocatorDefault, NULL, scratch_.size(), kCFAllocatorDefault,
            NULL, 0, scratch_.size(), 0, &block);
        if (err != kCMBlockBufferNoErr || !block) return NULL;
        err = CMBlockBufferReplaceDataBytes(scratch_.data(), block, 0, scratch_.size());
        if (err != kCMBlockBufferNoErr) {
            CFRelease(block);
            return NULL;
        }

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
        if (err != noErr || !sb) return NULL;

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
 * Low-Latency iOS AudioUnit RemoteIO PCM16 Player
 * ========================================================================= */

class FcIosAudioPlayer {
public:
    FcIosAudioPlayer() {
        ring_.assign(kRingSamples, 0);
        pthread_mutex_init(&mu_, NULL);
    }

    ~FcIosAudioPlayer() {
        stop();
        pthread_mutex_destroy(&mu_);
    }

    bool start(uint32_t sample_rate, uint8_t channels) {
        if (sample_rate == 0u) sample_rate = 48000u;
        if (channels == 0u || channels > 2u) channels = 2u;
        pthread_mutex_lock(&mu_);
        if (running_ && sample_rate_ == sample_rate && channels_ == channels) {
            pthread_mutex_unlock(&mu_);
            return true;
        }
        pthread_mutex_unlock(&mu_);
        stop();

        AVAudioSession *session = [AVAudioSession sharedInstance];
        [session setCategory:AVAudioSessionCategoryPlayback
                 withOptions:AVAudioSessionCategoryOptionMixWithOthers
                       error:nil];
        [session setPreferredSampleRate:(double)sample_rate error:nil];
        [session setPreferredIOBufferDuration:0.005 error:nil];
        [session setActive:YES error:nil];

        AudioComponentDescription desc;
        std::memset(&desc, 0, sizeof(desc));
        desc.componentType = kAudioUnitType_Output;
        desc.componentSubType = kAudioUnitSubType_RemoteIO;
        desc.componentManufacturer = kAudioUnitManufacturer_Apple;
        AudioComponent comp = AudioComponentFindNext(NULL, &desc);
        if (!comp) return false;

        AudioUnit au = NULL;
        if (AudioComponentInstanceNew(comp, &au) != noErr || !au) return false;

        AudioStreamBasicDescription asbd;
        std::memset(&asbd, 0, sizeof(asbd));
        asbd.mSampleRate = (Float64)sample_rate;
        asbd.mFormatID = kAudioFormatLinearPCM;
        asbd.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
        asbd.mBitsPerChannel = 16;
        asbd.mChannelsPerFrame = channels;
        asbd.mFramesPerPacket = 1;
        asbd.mBytesPerFrame = channels * 2u;
        asbd.mBytesPerPacket = asbd.mBytesPerFrame;

        OSStatus st = AudioUnitSetProperty(au,
                                           kAudioUnitProperty_StreamFormat,
                                           kAudioUnitScope_Input,
                                           0,
                                           &asbd,
                                           sizeof(asbd));
        if (st != noErr) {
            AudioComponentInstanceDispose(au);
            return false;
        }

        AURenderCallbackStruct cb;
        cb.inputProc = &FcIosAudioPlayer::renderCallback;
        cb.inputProcRefCon = this;
        st = AudioUnitSetProperty(au,
                                  kAudioUnitProperty_SetRenderCallback,
                                  kAudioUnitScope_Input,
                                  0,
                                  &cb,
                                  sizeof(cb));
        if (st != noErr || AudioUnitInitialize(au) != noErr || AudioOutputUnitStart(au) != noErr) {
            AudioComponentInstanceDispose(au);
            return false;
        }

        pthread_mutex_lock(&mu_);
        au_ = au;
        sample_rate_ = sample_rate;
        channels_ = channels;
        read_pos_ = 0u;
        write_pos_ = 0u;
        primed_ = false;
        running_ = true;
        pthread_mutex_unlock(&mu_);
        return true;
    }

    void pushPcm16(const uint8_t *data, size_t len, uint32_t sample_rate, uint8_t channels) {
        if (!data || len < 4u) return;
        if (!running_ || sample_rate_ != sample_rate || channels_ != channels) {
            if (!start(sample_rate, channels)) return;
        }
        const int16_t *samples = (const int16_t *)data;
        size_t count = len / 2u;

        pthread_mutex_lock(&mu_);
        size_t max_buf = (size_t)sample_rate_ * (size_t)channels_ / 8u; /* ~125 ms max latency cap */
        size_t buffered = write_pos_ - read_pos_;
        if (buffered + count > max_buf) {
            size_t target = (size_t)sample_rate_ * (size_t)channels_ / 30u; /* trim to ~33 ms */
            if (buffered > target) {
                read_pos_ = write_pos_ - target;
            }
        }
        for (size_t i = 0u; i < count; ++i) {
            ring_[(write_pos_++) & kRingMask] = samples[i];
        }
        size_t prime_threshold = (size_t)sample_rate_ * (size_t)channels_ / 50u; /* 20 ms */
        if (!primed_ && (write_pos_ - read_pos_) >= prime_threshold) {
            primed_ = true;
        }
        pthread_mutex_unlock(&mu_);
    }

    void stop() {
        pthread_mutex_lock(&mu_);
        AudioUnit au = au_;
        au_ = NULL;
        running_ = false;
        primed_ = false;
        read_pos_ = 0u;
        write_pos_ = 0u;
        pthread_mutex_unlock(&mu_);
        if (au) {
            AudioOutputUnitStop(au);
            AudioUnitUninitialize(au);
            AudioComponentInstanceDispose(au);
        }
    }

private:
    static OSStatus renderCallback(void *inRefCon,
                                   AudioUnitRenderActionFlags *ioActionFlags,
                                   const AudioTimeStamp *inTimeStamp,
                                   UInt32 inBusNumber,
                                   UInt32 inNumberFrames,
                                   AudioBufferList *ioData) {
        (void)ioActionFlags;
        (void)inTimeStamp;
        (void)inBusNumber;
        FcIosAudioPlayer *self = (FcIosAudioPlayer *)inRefCon;
        if (!ioData || ioData->mNumberBuffers == 0) return noErr;
        int16_t *out = (int16_t *)ioData->mBuffers[0].mData;
        if (!out) return noErr;

        pthread_mutex_lock(&self->mu_);
        size_t needed = (size_t)inNumberFrames * (size_t)self->channels_;
        size_t avail = self->write_pos_ - self->read_pos_;
        if (!self->primed_ || avail == 0u) {
            std::memset(out, 0, needed * sizeof(int16_t));
            pthread_mutex_unlock(&self->mu_);
            return noErr;
        }
        size_t take = std::min(needed, avail);
        for (size_t i = 0u; i < take; ++i) {
            out[i] = self->ring_[(self->read_pos_++) & kRingMask];
        }
        if (take < needed) {
            std::memset(out + take, 0, (needed - take) * sizeof(int16_t));
            self->primed_ = false;
        }
        pthread_mutex_unlock(&self->mu_);
        return noErr;
    }

    static constexpr size_t kRingSamples = 65536u;
    static constexpr size_t kRingMask = kRingSamples - 1u;
    pthread_mutex_t mu_;
    AudioUnit au_ = NULL;
    std::vector<int16_t> ring_;
    size_t read_pos_ = 0u;
    size_t write_pos_ = 0u;
    uint32_t sample_rate_ = 48000u;
    uint8_t channels_ = 2u;
    bool primed_ = false;
    bool running_ = false;
};

/* =========================================================================
 * Hidden UIKeyInput Sink For Native iOS Software & Hardware Keyboard
 * ========================================================================= */

@interface FcIosKeyboardSinkView : UIView <UIKeyInput>
@property(nonatomic, copy) void (^onInsertText)(NSString *text);
@property(nonatomic, copy) void (^onDeleteBackward)(void);
@property(nonatomic, assign) UITextAutocorrectionType autocorrectionType;
@property(nonatomic, assign) UITextAutocapitalizationType autocapitalizationType;
@property(nonatomic, assign) UITextSpellCheckingType spellCheckingType;
@property(nonatomic, assign) UITextSmartQuotesType smartQuotesType;
@property(nonatomic, assign) UITextSmartDashesType smartDashesType;
@property(nonatomic, assign) UIKeyboardAppearance keyboardAppearance;
@property(nonatomic, assign) UIReturnKeyType returnKeyType;
@end

@implementation FcIosKeyboardSinkView
- (instancetype)initWithFrame:(CGRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        _autocorrectionType = UITextAutocorrectionTypeNo;
        _autocapitalizationType = UITextAutocapitalizationTypeNone;
        _spellCheckingType = UITextSpellCheckingTypeNo;
        _smartQuotesType = UITextSmartQuotesTypeNo;
        _smartDashesType = UITextSmartDashesTypeNo;
        _keyboardAppearance = UIKeyboardAppearanceDark;
        _returnKeyType = UIReturnKeyDefault;
    }
    return self;
}
- (BOOL)canBecomeFirstResponder { return YES; }
- (BOOL)hasText { return YES; }
- (void)insertText:(NSString *)text {
    if (self.onInsertText && text.length > 0) self.onInsertText(text);
}
- (void)deleteBackward {
    if (self.onDeleteBackward) self.onDeleteBackward();
}
@end

/* =========================================================================
 * Pinned HTTPS Delegate For /api/screen/bootstrap & /api/clipboard
 * ========================================================================= */

@interface FcIosScreenPinDelegate : NSObject <NSURLSessionDelegate>
@property(nonatomic, copy) NSString *expectedPin;
@end

@implementation FcIosScreenPinDelegate
- (void)URLSession:(NSURLSession *)session
didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
 completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential * _Nullable))completionHandler {
    (void)session;
    if ([challenge.protectionSpace.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust]) {
        SecTrustRef trust = challenge.protectionSpace.serverTrust;
        if (self.expectedPin.length == 64 && trust != NULL) {
            if (fc_ios_trust_matches_spki_pin(trust, self.expectedPin.UTF8String)) {
                completionHandler(NSURLSessionAuthChallengeUseCredential,
                                  [NSURLCredential credentialForTrust:trust]);
                return;
            }
            completionHandler(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
            return;
        }
    }
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
}
@end

static bool is_tailscale_ip_ios(const char *host) {
    if (!host || !host[0]) return false;
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        return (ntohl(v4.s_addr) & 0xFFC00000u) == 0x64400000u;
    }
    return std::strstr(host, ".ts.net") != NULL;
}

static bool is_loopback_host_ios(const char *host) {
    if (!host || !host[0]) return false;
    if (std::strcmp(host, "localhost") == 0 || std::strcmp(host, "::1") == 0) return true;
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        return (ntohl(v4.s_addr) & 0xFF000000u) == 0x7F000000u;
    }
    return false;
}

static bool resolve_host_ipv4_ios(const char *host, bool allow_dns, char out_ip[MD_MAX_HOST_LEN]) {
    if (!host || !host[0] || !out_ip) return false;
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        std::snprintf(out_ip, MD_MAX_HOST_LEN, "%s", host);
        return true;
    }
    if (!allow_dns) return false;
    struct addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return false;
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

static void append_ep_ios(MdEndpoint *paths,
                          size_t *count,
                          const char *host,
                          uint16_t port,
                          MdPathKind kind,
                          bool allow_loopback,
                          bool allow_dns) {
    if (!paths || !count || *count >= MD_MAX_PATHS || !host || !host[0] || port == 0u) return;
    char ip[MD_MAX_HOST_LEN];
    if (!resolve_host_ipv4_ios(host, allow_dns, ip)) return;
    if (!allow_loopback && is_loopback_host_ios(ip)) return;
    for (size_t i = 0u; i < *count; ++i) {
        if (paths[i].port == port && std::strcmp(paths[i].host, ip) == 0) return;
    }
    std::snprintf(paths[*count].host, sizeof(paths[*count].host), "%s", ip);
    paths[*count].port = port;
    paths[*count].kind = kind;
    (*count)++;
}

/* =========================================================================
 * FcIosScreenViewController
 * ========================================================================= */

@interface FcIosScreenViewController () {
@public
    FcIosScreenLaunchConfig *_cfg;
    FcIosScreenStateCallback _stateCallback;

    UIView *_topBar;
    UILabel *_titleLabel;
    UILabel *_statsLabel;
    UIButton *_modeButton;
    UIButton *_audioButton;
    UIButton *_closeTopButton;

    UIView *_stageView;
    UIView *_videoCanvasView;
    AVSampleBufferDisplayLayer *_displayLayer;
    UIView *_cursorDot;
    UIActivityIndicatorView *_spinner;
    UILabel *_statusOverlayLabel;

    UIView *_macroTray;
    UIView *_bottomBar;
    UIButton *_cmdButton;
    UIButton *_kbButton;
    UIButton *_delButton;
    UIButton *_rclickButton;
    FcIosKeyboardSinkView *_kbSink;
    NSLayoutConstraint *_bottomBarBottomConstraint;

    dispatch_queue_t _sessionQueue;
    dispatch_queue_t _decodeQueue;
    MdIdentity _clientId;
    MdTransport *_transport;
    FcIosSampleBufferAssembler *_assembler;
    FcIosAudioPlayer *_audioPlayer;
    std::atomic<bool> _stopping;
    std::atomic<bool> _connected;
    std::atomic<bool> _audioEnabled;
    std::atomic<uint64_t> _framesDecoded;
    std::atomic<uint32_t> _fpsX10;
    uint64_t _fpsWinStartUs;
    uint32_t _fpsWinFrames;

    BOOL _isAndroidHost;
    BOOL _isWindowsHost;
    BOOL _trackpadMode;
    BOOL _macroTrayVisible;
    BOOL _keyboardVisible;
    CGFloat _keyboardHeight;

    uint16_t _videoW;
    uint16_t _videoH;
    double _zoomScale;
    CGPoint _panOffset;
    double _cursorNormX;
    double _cursorNormY;
    CGPoint _lastDragPt;
    CGPoint _lastScrollPt;
    BOOL _draggingButtonDown;
    NSTimer *_statsTimer;
    NSTimer *_deleteRepeatTimer;
}
@end

static void ios_on_video_frame(void *user_ctx,
                               const uint8_t *frame_data,
                               size_t frame_len,
                               uint32_t frame_id,
                               uint64_t pts_us,
                               MdVideoCodec codec,
                               uint16_t width,
                               uint16_t height,
                               uint8_t flags);
static void ios_on_audio_frame(void *user_ctx,
                               const uint8_t *audio_data,
                               size_t audio_len,
                               uint32_t seq,
                               uint64_t pts_us,
                               uint32_t sample_rate,
                               uint8_t channels,
                               uint8_t format,
                               uint16_t frame_samples);
static void ios_on_ctrl_msg(void *user_ctx,
                            MdCtrlKind kind,
                            const uint8_t *payload,
                            size_t payload_len);
static void ios_on_session_state(void *user_ctx,
                                 MdSessionState state,
                                 const MdTelemetrySnapshot *telemetry);

@implementation FcIosScreenViewController

- (instancetype)initWithConfig:(FcIosScreenLaunchConfig *)config
                 stateCallback:(FcIosScreenStateCallback)callback {
    self = [super initWithNibName:nil bundle:nil];
    if (self) {
        _cfg = config;
        _stateCallback = [callback copy];
        _sessionQueue = dispatch_queue_create("com.fastcontrol.ios.screen.session", DISPATCH_QUEUE_SERIAL);
        _decodeQueue = dispatch_queue_create("com.fastcontrol.ios.screen.decode", DISPATCH_QUEUE_SERIAL);
        _assembler = new FcIosSampleBufferAssembler();
        _audioPlayer = new FcIosAudioPlayer();
        _stopping.store(false, std::memory_order_relaxed);
        _connected.store(false, std::memory_order_relaxed);
        _audioEnabled.store(config.streamAudio ? true : false, std::memory_order_relaxed);
        _framesDecoded.store(0u, std::memory_order_relaxed);
        _fpsX10.store(0u, std::memory_order_relaxed);
        _fpsWinStartUs = 0u;
        _fpsWinFrames = 0u;

        NSString *plat = config.hostPlatform.lowercaseString ?: @"";
        _isAndroidHost = [plat isEqualToString:@"android"];
        _isWindowsHost = [plat isEqualToString:@"windows"];
        _trackpadMode = _isAndroidHost ? NO : config.trackpadMode;
        _zoomScale = 1.0;
        _panOffset = CGPointZero;
        _cursorNormX = 0.5;
        _cursorNormY = 0.5;
        self.modalPresentationStyle = UIModalPresentationFullScreen;
    }
    return self;
}

- (void)dealloc {
    [self teardownSessionSync];
    delete _audioPlayer;
    _audioPlayer = NULL;
    delete _assembler;
    _assembler = NULL;
}

- (UIStatusBarStyle)preferredStatusBarStyle {
    return UIStatusBarStyleLightContent;
}

- (BOOL)prefersHomeIndicatorAutoHidden {
    return YES;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor colorWithRed:0.04 green:0.045 blue:0.055 alpha:1.0];

    [self buildUi];
    [self attachGestures];

    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onKeyboardFrameChange:)
                                                 name:UIKeyboardWillChangeFrameNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onAppDidBecomeActive:)
                                                 name:UIApplicationDidBecomeActiveNotification
                                               object:nil];

    __weak FcIosScreenViewController *weakSelf = self;
    _statsTimer = [NSTimer scheduledTimerWithTimeInterval:0.5
                                                  repeats:YES
                                                    block:^(NSTimer * _Nonnull t) {
                                                        (void)t;
                                                        [weakSelf refreshStatsHud];
                                                    }];
    [self notifyStateCovered:YES phase:@"connecting" error:nil];
    [self startSessionAsync];
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    [self layoutVideoCanvas];
}

- (void)viewWillDisappear:(BOOL)animated {
    [super viewWillDisappear:animated];
    [_statsTimer invalidate];
    _statsTimer = nil;
    [_deleteRepeatTimer invalidate];
    _deleteRepeatTimer = nil;
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (UIButton *)makeDockButtonTitle:(NSString *)title
                       systemIcon:(NSString *)iconName
                           action:(SEL)action {
    UIButtonConfiguration *cfg = [UIButtonConfiguration plainButtonConfiguration];
    cfg.baseForegroundColor = [UIColor colorWithWhite:0.93 alpha:1.0];
    cfg.background.backgroundColor = [UIColor colorWithRed:0.12 green:0.13 blue:0.16 alpha:1.0];
    cfg.background.cornerRadius = 10.0;
    cfg.contentInsets = NSDirectionalEdgeInsetsMake(0, 10, 0, 10);
    cfg.imagePadding = 5.0;
    if (iconName.length > 0) {
        UIImageSymbolConfiguration *sym = [UIImageSymbolConfiguration configurationWithPointSize:15.0
                                                                                          weight:UIImageSymbolWeightMedium];
        cfg.image = [UIImage systemImageNamed:iconName withConfiguration:sym];
    }
    if (title.length > 0) {
        cfg.attributedTitle = [[NSAttributedString alloc]
            initWithString:title
                attributes:@{ NSFontAttributeName : [UIFont systemFontOfSize:13.0 weight:UIFontWeightMedium] }];
    }
    UIButton *btn = [UIButton buttonWithConfiguration:cfg primaryAction:nil];
    btn.translatesAutoresizingMaskIntoConstraints = NO;
    [btn addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    [btn.heightAnchor constraintEqualToConstant:44.0].active = YES;
    return btn;
}

- (void)buildUi {
    UIColor *barBg = [UIColor colorWithRed:0.07 green:0.08 blue:0.10 alpha:0.96];
    UIColor *lineCol = [UIColor colorWithWhite:1.0 alpha:0.10];

    /* Top Bar */
    _topBar = [[UIView alloc] init];
    _topBar.translatesAutoresizingMaskIntoConstraints = NO;
    _topBar.backgroundColor = barBg;
    [self.view addSubview:_topBar];

    UIView *topLine = [[UIView alloc] init];
    topLine.translatesAutoresizingMaskIntoConstraints = NO;
    topLine.backgroundColor = lineCol;
    [_topBar addSubview:topLine];

    _titleLabel = [[UILabel alloc] init];
    _titleLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _titleLabel.text = _cfg.hostName.length > 0 ? _cfg.hostName : @"Remote Screen";
    _titleLabel.textColor = [UIColor whiteColor];
    _titleLabel.font = [UIFont systemFontOfSize:15.0 weight:UIFontWeightSemibold];
    [_topBar addSubview:_titleLabel];

    _statsLabel = [[UILabel alloc] init];
    _statsLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _statsLabel.text = @"Connecting";
    _statsLabel.textColor = [UIColor colorWithWhite:0.62 alpha:1.0];
    _statsLabel.font = [UIFont monospacedDigitSystemFontOfSize:12.0 weight:UIFontWeightRegular];
    [_topBar addSubview:_statsLabel];

    _modeButton = [self makeDockButtonTitle:(_trackpadMode ? @"Trackpad" : @"Touch")
                                 systemIcon:nil
                                     action:@selector(onToggleInputMode)];
    [_topBar addSubview:_modeButton];

    _audioButton = [self makeDockButtonTitle:nil
                                  systemIcon:(_audioEnabled.load() ? @"speaker.wave.2.fill" : @"speaker.slash.fill")
                                      action:@selector(onToggleAudio)];
    [_topBar addSubview:_audioButton];

    _closeTopButton = [self makeDockButtonTitle:@"Close" systemIcon:nil action:@selector(onCloseTapped)];
    UIButtonConfiguration *closeCfg = _closeTopButton.configuration;
    closeCfg.background.backgroundColor = [UIColor colorWithRed:0.20 green:0.10 blue:0.11 alpha:1.0];
    closeCfg.baseForegroundColor = [UIColor colorWithRed:1.0 green:0.45 blue:0.45 alpha:1.0];
    _closeTopButton.configuration = closeCfg;
    [_topBar addSubview:_closeTopButton];

    /* Video Stage */
    _stageView = [[UIView alloc] init];
    _stageView.translatesAutoresizingMaskIntoConstraints = NO;
    _stageView.backgroundColor = [UIColor colorWithRed:0.03 green:0.035 blue:0.045 alpha:1.0];
    _stageView.clipsToBounds = YES;
    [self.view addSubview:_stageView];

    _videoCanvasView = [[UIView alloc] initWithFrame:_stageView.bounds];
    _videoCanvasView.backgroundColor = [UIColor blackColor];
    [_stageView addSubview:_videoCanvasView];

    _displayLayer = [[AVSampleBufferDisplayLayer alloc] init];
    _displayLayer.videoGravity = AVLayerVideoGravityResizeAspect;
    _displayLayer.backgroundColor = [UIColor blackColor].CGColor;
    [_videoCanvasView.layer addSublayer:_displayLayer];

    _cursorDot = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 12, 12)];
    _cursorDot.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.92];
    _cursorDot.layer.cornerRadius = 6.0;
    _cursorDot.layer.borderColor = [UIColor colorWithWhite:0.0 alpha:0.75].CGColor;
    _cursorDot.layer.borderWidth = 1.5;
    _cursorDot.hidden = !_trackpadMode;
    _cursorDot.userInteractionEnabled = NO;
    [_videoCanvasView addSubview:_cursorDot];

    _spinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleLarge];
    _spinner.translatesAutoresizingMaskIntoConstraints = NO;
    _spinner.color = [UIColor whiteColor];
    [_spinner startAnimating];
    [_stageView addSubview:_spinner];

    _statusOverlayLabel = [[UILabel alloc] init];
    _statusOverlayLabel.translatesAutoresizingMaskIntoConstraints = NO;
    _statusOverlayLabel.text = @"Connecting To Screen...";
    _statusOverlayLabel.textColor = [UIColor colorWithWhite:0.78 alpha:1.0];
    _statusOverlayLabel.font = [UIFont systemFontOfSize:14.0 weight:UIFontWeightMedium];
    _statusOverlayLabel.textAlignment = NSTextAlignmentCenter;
    _statusOverlayLabel.numberOfLines = 2;
    [_stageView addSubview:_statusOverlayLabel];

    /* Expandable Macro / Shortcut Tray */
    _macroTray = [[UIView alloc] init];
    _macroTray.translatesAutoresizingMaskIntoConstraints = NO;
    _macroTray.backgroundColor = barBg;
    _macroTray.hidden = YES;
    [self.view addSubview:_macroTray];

    UIScrollView *trayScroll = [[UIScrollView alloc] init];
    trayScroll.translatesAutoresizingMaskIntoConstraints = NO;
    trayScroll.showsHorizontalScrollIndicator = NO;
    [_macroTray addSubview:trayScroll];

    UIStackView *trayStack = [[UIStackView alloc] init];
    trayStack.translatesAutoresizingMaskIntoConstraints = NO;
    trayStack.axis = UILayoutConstraintAxisHorizontal;
    trayStack.spacing = 8.0;
    [trayScroll addSubview:trayStack];

    NSString *modPrefix = _isWindowsHost ? @"Ctrl" : @"Cmd";
    NSArray<NSDictionary *> *shortcuts = @[
        @{ @"t" : [NSString stringWithFormat:@"%@+A", modPrefix], @"tag" : @101 },
        @{ @"t" : [NSString stringWithFormat:@"%@+C", modPrefix], @"tag" : @102 },
        @{ @"t" : [NSString stringWithFormat:@"%@+V", modPrefix], @"tag" : @103 },
        @{ @"t" : [NSString stringWithFormat:@"%@+K", modPrefix], @"tag" : @104 },
        @{ @"t" : @"Esc",   @"tag" : @105 },
        @{ @"t" : @"Tab",   @"tag" : @106 },
        @{ @"t" : @"Enter", @"tag" : @107 },
        @{ @"t" : @"Up",    @"tag" : @108 },
        @{ @"t" : @"Down",  @"tag" : @109 },
        @{ @"t" : @"Reset Zoom", @"tag" : @110 },
    ];
    for (NSDictionary *item in shortcuts) {
        UIButton *sb = [self makeDockButtonTitle:item[@"t"] systemIcon:nil action:@selector(onMacroButtonTapped:)];
        sb.tag = [item[@"tag"] integerValue];
        [trayStack addArrangedSubview:sb];
    }

    /* Bottom Dock Bar */
    _bottomBar = [[UIView alloc] init];
    _bottomBar.translatesAutoresizingMaskIntoConstraints = NO;
    _bottomBar.backgroundColor = barBg;
    [self.view addSubview:_bottomBar];

    UIView *botLine = [[UIView alloc] init];
    botLine.translatesAutoresizingMaskIntoConstraints = NO;
    botLine.backgroundColor = lineCol;
    [_bottomBar addSubview:botLine];

    UIStackView *dock = [[UIStackView alloc] init];
    dock.translatesAutoresizingMaskIntoConstraints = NO;
    dock.axis = UILayoutConstraintAxisHorizontal;
    dock.distribution = UIStackViewDistributionFillEqually;
    dock.spacing = 8.0;
    [_bottomBar addSubview:dock];

    if (_isAndroidHost) {
        UIButton *backBtn = [self makeDockButtonTitle:@"Back" systemIcon:@"chevron.backward" action:@selector(onAndroidBack)];
        UIButton *homeBtn = [self makeDockButtonTitle:@"Home" systemIcon:@"circle" action:@selector(onAndroidHome)];
        UIButton *recBtn = [self makeDockButtonTitle:@"Recents" systemIcon:@"square" action:@selector(onAndroidRecents)];
        _kbButton = [self makeDockButtonTitle:nil systemIcon:@"keyboard" action:@selector(onToggleKeyboard)];
        [dock addArrangedSubview:backBtn];
        [dock addArrangedSubview:homeBtn];
        [dock addArrangedSubview:recBtn];
        [dock addArrangedSubview:_kbButton];
    } else {
        _cmdButton = [self makeDockButtonTitle:(_isWindowsHost ? @"Ctrl" : @"Cmd")
                                    systemIcon:@"command"
                                        action:@selector(onToggleMacroTray)];
        _kbButton = [self makeDockButtonTitle:nil systemIcon:@"keyboard" action:@selector(onToggleKeyboard)];
        _delButton = [self makeDockButtonTitle:nil systemIcon:@"delete.left" action:@selector(onDeleteTapped)];
        [_delButton addTarget:self action:@selector(onDeleteTouchDown) forControlEvents:UIControlEventTouchDown];
        [_delButton addTarget:self action:@selector(onDeleteTouchUp)
             forControlEvents:(UIControlEventTouchUpInside | UIControlEventTouchUpOutside | UIControlEventTouchCancel)];
        _rclickButton = [self makeDockButtonTitle:@"R-Click" systemIcon:nil action:@selector(onRightClickTapped)];
        [dock addArrangedSubview:_cmdButton];
        [dock addArrangedSubview:_kbButton];
        [dock addArrangedSubview:_delButton];
        [dock addArrangedSubview:_rclickButton];
    }

    /* Hidden Keyboard Sink */
    _kbSink = [[FcIosKeyboardSinkView alloc] initWithFrame:CGRectMake(0, 0, 1, 1)];
    _kbSink.hidden = YES;
    __weak FcIosScreenViewController *weakSelf = self;
    _kbSink.onInsertText = ^(NSString *text) {
        [weakSelf handleKeyboardText:text];
    };
    _kbSink.onDeleteBackward = ^{
        [weakSelf sendMacKeycode:51 modifiers:0]; /* kVK_Delete */
    };
    [self.view addSubview:_kbSink];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    _bottomBarBottomConstraint = [_bottomBar.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor];

    [NSLayoutConstraint activateConstraints:@[
        [_topBar.topAnchor constraintEqualToAnchor:self.view.topAnchor],
        [_topBar.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [_topBar.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        [_topBar.bottomAnchor constraintEqualToAnchor:safe.topAnchor constant:52.0],

        [topLine.leadingAnchor constraintEqualToAnchor:_topBar.leadingAnchor],
        [topLine.trailingAnchor constraintEqualToAnchor:_topBar.trailingAnchor],
        [topLine.bottomAnchor constraintEqualToAnchor:_topBar.bottomAnchor],
        [topLine.heightAnchor constraintEqualToConstant:1.0],

        [_titleLabel.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12.0],
        [_titleLabel.topAnchor constraintEqualToAnchor:safe.topAnchor constant:6.0],

        [_statsLabel.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12.0],
        [_statsLabel.topAnchor constraintEqualToAnchor:_titleLabel.bottomAnchor constant:1.0],

        [_closeTopButton.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-10.0],
        [_closeTopButton.centerYAnchor constraintEqualToAnchor:safe.topAnchor constant:26.0],

        [_audioButton.trailingAnchor constraintEqualToAnchor:_closeTopButton.leadingAnchor constant:-8.0],
        [_audioButton.centerYAnchor constraintEqualToAnchor:_closeTopButton.centerYAnchor],
        [_audioButton.widthAnchor constraintEqualToConstant:44.0],

        [_modeButton.trailingAnchor constraintEqualToAnchor:_audioButton.leadingAnchor constant:-8.0],
        [_modeButton.centerYAnchor constraintEqualToAnchor:_closeTopButton.centerYAnchor],

        [_titleLabel.trailingAnchor constraintLessThanOrEqualToAnchor:_modeButton.leadingAnchor constant:-8.0],
        [_statsLabel.trailingAnchor constraintLessThanOrEqualToAnchor:_modeButton.leadingAnchor constant:-8.0],

        [_bottomBar.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [_bottomBar.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        _bottomBarBottomConstraint,

        [botLine.leadingAnchor constraintEqualToAnchor:_bottomBar.leadingAnchor],
        [botLine.trailingAnchor constraintEqualToAnchor:_bottomBar.trailingAnchor],
        [botLine.topAnchor constraintEqualToAnchor:_bottomBar.topAnchor],
        [botLine.heightAnchor constraintEqualToConstant:1.0],

        [dock.topAnchor constraintEqualToAnchor:_bottomBar.topAnchor constant:8.0],
        [dock.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:10.0],
        [dock.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-10.0],
        [dock.bottomAnchor constraintEqualToAnchor:_bottomBar.safeAreaLayoutGuide.bottomAnchor constant:-8.0],

        [_macroTray.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [_macroTray.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        [_macroTray.bottomAnchor constraintEqualToAnchor:_bottomBar.topAnchor],
        [_macroTray.heightAnchor constraintEqualToConstant:56.0],

        [trayScroll.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:10.0],
        [trayScroll.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-10.0],
        [trayScroll.topAnchor constraintEqualToAnchor:_macroTray.topAnchor constant:6.0],
        [trayScroll.bottomAnchor constraintEqualToAnchor:_macroTray.bottomAnchor constant:-6.0],

        [trayStack.leadingAnchor constraintEqualToAnchor:trayScroll.contentLayoutGuide.leadingAnchor],
        [trayStack.trailingAnchor constraintEqualToAnchor:trayScroll.contentLayoutGuide.trailingAnchor],
        [trayStack.topAnchor constraintEqualToAnchor:trayScroll.contentLayoutGuide.topAnchor],
        [trayStack.bottomAnchor constraintEqualToAnchor:trayScroll.contentLayoutGuide.bottomAnchor],
        [trayStack.heightAnchor constraintEqualToAnchor:trayScroll.frameLayoutGuide.heightAnchor],

        [_stageView.topAnchor constraintEqualToAnchor:_topBar.bottomAnchor],
        [_stageView.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [_stageView.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        [_stageView.bottomAnchor constraintEqualToAnchor:_bottomBar.topAnchor],

        [_spinner.centerXAnchor constraintEqualToAnchor:_stageView.centerXAnchor],
        [_spinner.centerYAnchor constraintEqualToAnchor:_stageView.centerYAnchor constant:-16.0],

        [_statusOverlayLabel.topAnchor constraintEqualToAnchor:_spinner.bottomAnchor constant:12.0],
        [_statusOverlayLabel.leadingAnchor constraintEqualToAnchor:_stageView.leadingAnchor constant:24.0],
        [_statusOverlayLabel.trailingAnchor constraintEqualToAnchor:_stageView.trailingAnchor constant:-24.0],
    ]];
}

- (void)attachGestures {
    UITapGestureRecognizer *tap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(onSingleTap:)];
    tap.numberOfTapsRequired = 1;
    tap.numberOfTouchesRequired = 1;

    UITapGestureRecognizer *doubleTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(onDoubleTap:)];
    doubleTap.numberOfTapsRequired = 2;
    doubleTap.numberOfTouchesRequired = 1;

    UITapGestureRecognizer *twoFingerTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(onTwoFingerTap:)];
    twoFingerTap.numberOfTapsRequired = 1;
    twoFingerTap.numberOfTouchesRequired = 2;

    UILongPressGestureRecognizer *longPress = [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(onLongPress:)];
    longPress.minimumPressDuration = 0.38;

    UIPanGestureRecognizer *onePan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(onOneFingerPan:)];
    onePan.minimumNumberOfTouches = 1;
    onePan.maximumNumberOfTouches = 1;

    UIPanGestureRecognizer *twoPan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(onTwoFingerPan:)];
    twoPan.minimumNumberOfTouches = 2;
    twoPan.maximumNumberOfTouches = 2;

    UIPinchGestureRecognizer *pinch = [[UIPinchGestureRecognizer alloc] initWithTarget:self action:@selector(onPinch:)];

    [_stageView addGestureRecognizer:tap];
    [_stageView addGestureRecognizer:doubleTap];
    [_stageView addGestureRecognizer:twoFingerTap];
    [_stageView addGestureRecognizer:longPress];
    [_stageView addGestureRecognizer:onePan];
    [_stageView addGestureRecognizer:twoPan];
    [_stageView addGestureRecognizer:pinch];
}

/* =========================================================================
 * Geometry, Zoom, And Cursor Mapping
 * ========================================================================= */

- (CGRect)aspectFitRectInStage {
    CGSize stage = _stageView.bounds.size;
    if (stage.width <= 1.0 || stage.height <= 1.0) return CGRectZero;
    double vw = (_videoW > 0u) ? (double)_videoW : stage.width;
    double vh = (_videoH > 0u) ? (double)_videoH : stage.height;
    double sa = stage.width / stage.height;
    double va = vw / vh;
    double rw = stage.width;
    double rh = stage.height;
    if (va > sa) {
        rh = stage.width / va;
    } else {
        rw = stage.height * va;
    }
    rw *= _zoomScale;
    rh *= _zoomScale;
    double maxPanX = std::max(0.0, (rw - stage.width) * 0.5);
    double maxPanY = std::max(0.0, (rh - stage.height) * 0.5);
    _panOffset.x = std::max(-maxPanX, std::min(_panOffset.x, maxPanX));
    _panOffset.y = std::max(-maxPanY, std::min(_panOffset.y, maxPanY));
    double rx = (stage.width - rw) * 0.5 + _panOffset.x;
    double ry = (stage.height - rh) * 0.5 + _panOffset.y;
    return CGRectMake(rx, ry, rw, rh);
}

- (void)layoutVideoCanvas {
    CGRect fit = [self aspectFitRectInStage];
    _videoCanvasView.frame = fit;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _displayLayer.frame = _videoCanvasView.bounds;
    [self updateCursorDotPosition];
    [CATransaction commit];
}

- (void)updateCursorDotPosition {
    _cursorDot.hidden = YES;
}

- (void)mapStagePoint:(CGPoint)pt outNx:(int32_t *)outNx outNy:(int32_t *)outNy {
    CGRect fit = _videoCanvasView.frame;
    if (fit.size.width <= 1.0 || fit.size.height <= 1.0) {
        *outNx = 32768;
        *outNy = 32768;
        return;
    }
    double nx = (pt.x - fit.origin.x) / fit.size.width;
    double ny = (pt.y - fit.origin.y) / fit.size.height;
    nx = std::max(0.0, std::min(nx, 1.0));
    ny = std::max(0.0, std::min(ny, 1.0));
    _cursorNormX = nx;
    _cursorNormY = ny;
    *outNx = (int32_t)std::llround(nx * 65535.0);
    *outNy = (int32_t)std::llround(ny * 65535.0);
    [self updateCursorDotPosition];
}

/* =========================================================================
 * Input Injection Helpers
 * ========================================================================= */

- (void)sendMouseEvent:(MdMouseEvent)ev fast:(BOOL)fast {
    MdTransport *tr = _transport;
    if (!tr || !_connected.load(std::memory_order_acquire)) return;
    uint8_t buf[32];
    size_t len = 0u;
    if (md_input_encode_mouse(&ev, buf, sizeof(buf), &len) != MD_OK) return;
    if (fast) {
        md_transport_client_send_mouse_fast(tr, buf, len);
    } else {
        md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_MOUSE, buf, len);
    }
}

- (void)sendScrollDx:(int32_t)dx dy:(int32_t)dy phase:(uint8_t)phase {
    MdTransport *tr = _transport;
    if (!tr || !_connected.load(std::memory_order_acquire)) return;
    MdScrollEvent ev;
    ev.dx_px = dx;
    ev.dy_px = dy;
    ev.modifiers = 0u;
    ev.phase = phase;
    uint8_t buf[32];
    size_t len = 0u;
    if (md_input_encode_scroll(&ev, buf, sizeof(buf), &len) == MD_OK) {
        md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_SCROLL, buf, len);
    }
}

- (void)sendMacKeycode:(uint16_t)keycode modifiers:(uint8_t)mods {
    MdTransport *tr = _transport;
    if (!tr || !_connected.load(std::memory_order_acquire)) return;
    MdKeyEvent down = {keycode, 1u, mods};
    MdKeyEvent up = {keycode, 0u, mods};
    uint8_t buf[16];
    size_t len = 0u;
    if (md_input_encode_key(&down, buf, sizeof(buf), &len) == MD_OK) {
        md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_KEY, buf, len);
    }
    if (md_input_encode_key(&up, buf, sizeof(buf), &len) == MD_OK) {
        md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_KEY, buf, len);
    }
}

- (void)sendTextUtf8:(NSString *)text {
    MdTransport *tr = _transport;
    if (!tr || !_connected.load(std::memory_order_acquire) || text.length == 0) return;
    NSData *d = [text dataUsingEncoding:NSUTF8StringEncoding];
    if (d.length > 0 && d.length <= 1024) {
        md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_TEXT, (const uint8_t *)d.bytes, d.length);
    }
}

- (void)sendAndroidAction:(uint8_t)actionId arg:(uint8_t)arg {
    MdTransport *tr = _transport;
    if (!tr || !_connected.load(std::memory_order_acquire)) return;
    MdAndroidActionCmd cmd = {actionId, arg};
    uint8_t buf[8];
    size_t len = 0u;
    if (md_input_encode_android_action(&cmd, buf, sizeof(buf), &len) == MD_OK) {
        md_transport_client_send_ctrl(tr, MD_CTRL_ANDROID_ACTION, buf, len);
    }
}

/* =========================================================================
 * Touch & Gesture Handlers
 * ========================================================================= */

- (void)onSingleTap:(UITapGestureRecognizer *)gr {
    int32_t nx = (int32_t)std::llround(_cursorNormX * 65535.0);
    int32_t ny = (int32_t)std::llround(_cursorNormY * 65535.0);
    if (!_trackpadMode) {
        [self mapStagePoint:[gr locationInView:_stageView] outNx:&nx outNy:&ny];
    }
    MdMouseEvent down = {MD_MOUSE_DOWN, MD_BTN_LEFT, 1u, 0u, nx, ny};
    MdMouseEvent up = {MD_MOUSE_UP, MD_BTN_LEFT, 1u, 0u, nx, ny};
    [self sendMouseEvent:down fast:NO];
    [self sendMouseEvent:up fast:NO];
}

- (void)onDoubleTap:(UITapGestureRecognizer *)gr {
    int32_t nx = (int32_t)std::llround(_cursorNormX * 65535.0);
    int32_t ny = (int32_t)std::llround(_cursorNormY * 65535.0);
    if (!_trackpadMode) {
        [self mapStagePoint:[gr locationInView:_stageView] outNx:&nx outNy:&ny];
    }
    MdMouseEvent down = {MD_MOUSE_DOWN, MD_BTN_LEFT, 2u, 0u, nx, ny};
    MdMouseEvent up = {MD_MOUSE_UP, MD_BTN_LEFT, 2u, 0u, nx, ny};
    [self sendMouseEvent:down fast:NO];
    [self sendMouseEvent:up fast:NO];
}

- (void)onTwoFingerTap:(UITapGestureRecognizer *)gr {
    (void)gr;
    [self onRightClickTapped];
}

- (void)onLongPress:(UILongPressGestureRecognizer *)gr {
    if (gr.state != UIGestureRecognizerStateBegan) return;
    int32_t nx = (int32_t)std::llround(_cursorNormX * 65535.0);
    int32_t ny = (int32_t)std::llround(_cursorNormY * 65535.0);
    if (!_trackpadMode) {
        [self mapStagePoint:[gr locationInView:_stageView] outNx:&nx outNy:&ny];
    }
    MdMouseEvent down = {MD_MOUSE_DOWN, MD_BTN_RIGHT, 1u, 0u, nx, ny};
    MdMouseEvent up = {MD_MOUSE_UP, MD_BTN_RIGHT, 1u, 0u, nx, ny};
    [self sendMouseEvent:down fast:NO];
    [self sendMouseEvent:up fast:NO];
}

- (void)onOneFingerPan:(UIPanGestureRecognizer *)gr {
    CGPoint pt = [gr locationInView:_stageView];
    if (_trackpadMode) {
        if (gr.state == UIGestureRecognizerStateBegan) {
            _lastDragPt = pt;
            return;
        }
        CGFloat dx = pt.x - _lastDragPt.x;
        CGFloat dy = pt.y - _lastDragPt.y;
        _lastDragPt = pt;
        CGRect fit = _videoCanvasView.frame;
        if (fit.size.width > 1.0 && fit.size.height > 1.0) {
            _cursorNormX = std::max(0.0, std::min(1.0, _cursorNormX + (dx * 1.4) / fit.size.width));
            _cursorNormY = std::max(0.0, std::min(1.0, _cursorNormY + (dy * 1.4) / fit.size.height));
            [self updateCursorDotPosition];
            MdMouseEvent mv = {
                MD_MOUSE_MOVE_ABS,
                MD_BTN_NONE,
                0u,
                0u,
                (int32_t)std::llround(_cursorNormX * 65535.0),
                (int32_t)std::llround(_cursorNormY * 65535.0)
            };
            [self sendMouseEvent:mv fast:YES];
        }
        return;
    }

    int32_t nx = 0, ny = 0;
    [self mapStagePoint:pt outNx:&nx outNy:&ny];
    if (gr.state == UIGestureRecognizerStateBegan) {
        _draggingButtonDown = YES;
        MdMouseEvent down = {MD_MOUSE_DOWN, MD_BTN_LEFT, 1u, 0u, nx, ny};
        [self sendMouseEvent:down fast:NO];
    } else if (gr.state == UIGestureRecognizerStateChanged) {
        MdMouseEvent mv = {MD_MOUSE_MOVE_ABS, MD_BTN_LEFT, 0u, 0u, nx, ny};
        [self sendMouseEvent:mv fast:YES];
    } else if (_draggingButtonDown) {
        _draggingButtonDown = NO;
        MdMouseEvent up = {MD_MOUSE_UP, MD_BTN_LEFT, 1u, 0u, nx, ny};
        [self sendMouseEvent:up fast:NO];
    }
}

- (void)onTwoFingerPan:(UIPanGestureRecognizer *)gr {
    CGPoint pt = [gr locationInView:_stageView];
    if (gr.state == UIGestureRecognizerStateBegan) {
        _lastScrollPt = pt;
        return;
    }
    CGFloat dx = pt.x - _lastScrollPt.x;
    CGFloat dy = pt.y - _lastScrollPt.y;
    _lastScrollPt = pt;
    if (_zoomScale > 1.05) {
        _panOffset.x += dx;
        _panOffset.y += dy;
        [self layoutVideoCanvas];
        return;
    }
    uint8_t phase = (gr.state == UIGestureRecognizerStateEnded) ? 3u : 2u;
    [self sendScrollDx:(int32_t)std::llround(dx * 2.0)
                    dy:(int32_t)std::llround(dy * 2.0)
                 phase:phase];
}

- (void)onPinch:(UIPinchGestureRecognizer *)gr {
    if (gr.state == UIGestureRecognizerStateChanged) {
        _zoomScale = std::max(1.0, std::min(4.0, _zoomScale * (double)gr.scale));
        gr.scale = 1.0;
        if (_zoomScale <= 1.01) {
            _zoomScale = 1.0;
            _panOffset = CGPointZero;
        }
        [self layoutVideoCanvas];
    }
}

/* =========================================================================
 * Toolbar & Keyboard Actions
 * ========================================================================= */

- (void)onToggleInputMode {
    _trackpadMode = !_trackpadMode;
    UIButtonConfiguration *cfg = _modeButton.configuration;
    cfg.attributedTitle = [[NSAttributedString alloc]
        initWithString:(_trackpadMode ? @"Trackpad" : @"Touch")
            attributes:@{ NSFontAttributeName : [UIFont systemFontOfSize:13.0 weight:UIFontWeightMedium] }];
    _modeButton.configuration = cfg;
    [self updateCursorDotPosition];
}

- (void)onToggleAudio {
    bool next = !_audioEnabled.load(std::memory_order_acquire);
    _audioEnabled.store(next, std::memory_order_release);
    UIImageSymbolConfiguration *sym = [UIImageSymbolConfiguration configurationWithPointSize:15.0
                                                                                      weight:UIImageSymbolWeightMedium];
    UIButtonConfiguration *cfg = _audioButton.configuration;
    cfg.image = [UIImage systemImageNamed:(next ? @"speaker.wave.2.fill" : @"speaker.slash.fill")
                        withConfiguration:sym];
    _audioButton.configuration = cfg;
    if (!next && _audioPlayer) {
        _audioPlayer->stop();
    }
    [self applyCurrentStreamConfig];
}

- (void)onToggleMacroTray {
    _macroTrayVisible = !_macroTrayVisible;
    _macroTray.hidden = !_macroTrayVisible;
}

- (void)onToggleKeyboard {
    if (_kbSink.isFirstResponder) {
        [_kbSink resignFirstResponder];
    } else {
        [_kbSink becomeFirstResponder];
    }
}

- (void)handleKeyboardText:(NSString *)text {
    if ([text isEqualToString:@"\n"]) {
        [self sendMacKeycode:36 modifiers:0]; /* kVK_Return */
    } else if ([text isEqualToString:@"\t"]) {
        [self sendMacKeycode:48 modifiers:0]; /* kVK_Tab */
    } else {
        [self sendTextUtf8:text];
    }
}

- (void)onDeleteTapped {
    [self sendMacKeycode:51 modifiers:0];
}

- (void)onDeleteTouchDown {
    [_deleteRepeatTimer invalidate];
    __weak FcIosScreenViewController *weakSelf = self;
    _deleteRepeatTimer = [NSTimer scheduledTimerWithTimeInterval:0.35
                                                         repeats:NO
                                                           block:^(NSTimer * _Nonnull t) {
                                                               (void)t;
                                                               FcIosScreenViewController *st = weakSelf;
                                                               if (!st) return;
                                                               st->_deleteRepeatTimer = [NSTimer scheduledTimerWithTimeInterval:0.06
                                                                                                                        repeats:YES
                                                                                                                          block:^(NSTimer * _Nonnull t2) {
                                                                                                                              (void)t2;
                                                                                                                              [weakSelf sendMacKeycode:51 modifiers:0];
                                                                                                                          }];
                                                           }];
}

- (void)onDeleteTouchUp {
    [_deleteRepeatTimer invalidate];
    _deleteRepeatTimer = nil;
}

- (void)onRightClickTapped {
    int32_t nx = (int32_t)std::llround(_cursorNormX * 65535.0);
    int32_t ny = (int32_t)std::llround(_cursorNormY * 65535.0);
    MdMouseEvent down = {MD_MOUSE_DOWN, MD_BTN_RIGHT, 1u, 0u, nx, ny};
    MdMouseEvent up = {MD_MOUSE_UP, MD_BTN_RIGHT, 1u, 0u, nx, ny};
    [self sendMouseEvent:down fast:NO];
    [self sendMouseEvent:up fast:NO];
}

- (void)onAndroidBack    { [self sendAndroidAction:MD_ANDROID_ACTION_BACK arg:0]; }
- (void)onAndroidHome    { [self sendAndroidAction:MD_ANDROID_ACTION_HOME arg:0]; }
- (void)onAndroidRecents { [self sendAndroidAction:MD_ANDROID_ACTION_RECENTS arg:0]; }

- (void)onMacroButtonTapped:(UIButton *)sender {
    uint8_t mod = _isWindowsHost ? MD_MOD_CTRL : MD_MOD_CMD;
    switch (sender.tag) {
        case 101: [self sendMacKeycode:0 modifiers:mod]; break;   /* A */
        case 102: [self sendMacKeycode:8 modifiers:mod]; break;   /* C */
        case 103: [self pasteIosClipboardToHost]; break;         /* V */
        case 104: [self sendMacKeycode:40 modifiers:mod]; break;  /* K */
        case 105: [self sendMacKeycode:53 modifiers:0]; break;    /* Esc */
        case 106: [self sendMacKeycode:48 modifiers:0]; break;    /* Tab */
        case 107: [self sendMacKeycode:36 modifiers:0]; break;    /* Return */
        case 108: [self sendMacKeycode:126 modifiers:0]; break;   /* Up */
        case 109: [self sendMacKeycode:125 modifiers:0]; break;   /* Down */
        case 110:
            _zoomScale = 1.0;
            _panOffset = CGPointZero;
            [self layoutVideoCanvas];
            break;
        default: break;
    }
}

- (void)pasteIosClipboardToHost {
    NSString *clip = [UIPasteboard generalPasteboard].string;
    uint8_t mod = _isWindowsHost ? MD_MOD_CTRL : MD_MOD_CMD;
    if (clip.length > 0 && _transport && _connected.load(std::memory_order_acquire)) {
        NSData *d = [clip dataUsingEncoding:NSUTF8StringEncoding];
        if (d.length > 0 && d.length <= 65536) {
            md_transport_client_send_ctrl(_transport, MD_CTRL_CLIPBOARD_TEXT, (const uint8_t *)d.bytes, d.length);
        }
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(60 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
                       [self sendMacKeycode:9 modifiers:mod]; /* kVK_ANSI_V */
                   });
}

- (void)onKeyboardFrameChange:(NSNotification *)note {
    CGRect endFrame = [note.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue];
    CGRect inView = [self.view convertRect:endFrame fromView:nil];
    CGFloat overlap = std::max((CGFloat)0.0, self.view.bounds.size.height - inView.origin.y);
    _keyboardHeight = overlap;
    _keyboardVisible = (overlap > 20.0);
    _bottomBarBottomConstraint.constant = -overlap;
    NSTimeInterval dur = [note.userInfo[UIKeyboardAnimationDurationUserInfoKey] doubleValue];
    [UIView animateWithDuration:std::max(0.15, dur) animations:^{
        [self.view layoutIfNeeded];
        [self layoutVideoCanvas];
    }];
}

- (void)onAppDidBecomeActive:(NSNotification *)note {
    (void)note;
    if (_stopping.load(std::memory_order_acquire)) return;
    dispatch_async(_sessionQueue, ^{
        if (self->_transport && !self->_stopping.load(std::memory_order_acquire)) {
            md_transport_client_resume(self->_transport, true);
        }
    });
}

- (void)onCloseTapped {
    [self closeViewer];
}

- (void)closeViewer {
    if (_stopping.exchange(true, std::memory_order_acq_rel)) return;
    [_kbSink resignFirstResponder];
    [self teardownSessionSync];
    [self notifyStateCovered:NO phase:@"closed" error:nil];
    [self dismissViewControllerAnimated:YES completion:nil];
}

/* =========================================================================
 * Bootstrap + C17 md_transport_client Session Lifecycle
 * ========================================================================= */

- (void)notifyStateCovered:(BOOL)covered phase:(NSString *)phase error:(NSString *)err {
    FcIosScreenStateCallback cb = _stateCallback;
    if (!cb) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        cb(covered, phase ?: @"idle", err);
    });
}

- (MdStreamConfig)buildStreamConfig {
    MdStreamConfig sc;
    std::memset(&sc, 0, sizeof(sc));
    sc.target_width = 0u;
    sc.target_height = 0u;
    sc.target_fps = 120u;
    sc.max_bitrate_kbps = _isAndroidHost ? 16000u : 28000u;
    sc.codec = MD_CODEC_HEVC;
    sc.preset = MD_QUALITY_CRISP_TEXT;
    sc.hi_dpi = MD_STREAM_FLAG_HIDPI | (_audioEnabled.load(std::memory_order_acquire) ? MD_STREAM_FLAG_AUDIO : 0u);
    return sc;
}

- (void)applyCurrentStreamConfig {
    dispatch_async(_sessionQueue, ^{
        if (!self->_transport || self->_stopping.load(std::memory_order_acquire)) return;
        MdStreamConfig sc = [self buildStreamConfig];
        md_transport_client_set_stream_config(self->_transport, &sc);
    });
}

- (void)startSessionAsync {
    dispatch_async(_sessionQueue, ^{
        [self connectOnSessionQueue];
    });
}

- (void)connectOnSessionQueue {
    if (_stopping.load(std::memory_order_acquire)) return;

    NSString *dir = _cfg.dataDir.length > 0 ? _cfg.dataDir : NSTemporaryDirectory();
    [[NSFileManager defaultManager] createDirectoryAtPath:dir
                              withIntermediateDirectories:YES
                                               attributes:nil
                                                    error:nil];
    std::string idPath = std::string(dir.UTF8String) + "/ios_screen_id.bin";
    if (md_identity_load_or_create(idPath.c_str(), &_clientId) != MD_OK) {
        [self showConnectFailure:@"Could Not Load Device Identity"];
        return;
    }

    char cx_b64[64];
    char ced_b64[64];
    if (md_b64url_encode(_clientId.x25519_pk, MD_KEY_LEN, cx_b64, sizeof(cx_b64)) != MD_OK ||
        md_b64url_encode(_clientId.ed25519_pk, MD_ED25519_PK_LEN, ced_b64, sizeof(ced_b64)) != MD_OK) {
        [self showConnectFailure:@"Device Key Encoding Failed"];
        return;
    }

    NSString *devName = [UIDevice currentDevice].name ?: @"iPhone";
    NSDictionary *reqObj = @{
        @"clientX25519Pk" : [NSString stringWithUTF8String:cx_b64],
        @"clientEd25519Pk" : [NSString stringWithUTF8String:ced_b64],
        @"deviceName" : devName
    };
    NSData *reqBody = [NSJSONSerialization dataWithJSONObject:reqObj options:0 error:nil];

    NSString *baseClean = _cfg.baseUrl ?: @"";
    while ([baseClean hasSuffix:@"/"]) {
        baseClean = [baseClean substringToIndex:baseClean.length - 1];
    }
    NSURL *bootUrl = [NSURL URLWithString:[baseClean stringByAppendingString:@"/api/screen/bootstrap"]];
    if (!bootUrl) {
        [self showConnectFailure:@"Invalid Server Address"];
        return;
    }

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:bootUrl
                                                       cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                   timeoutInterval:8.0];
    req.HTTPMethod = @"POST";
    [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
    if (_cfg.token.length > 0) {
        [req setValue:[NSString stringWithFormat:@"Bearer %@", _cfg.token] forHTTPHeaderField:@"Authorization"];
    }
    req.HTTPBody = reqBody;

    NSURLSessionConfiguration *scfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    scfg.timeoutIntervalForRequest = 8.0;
    scfg.timeoutIntervalForResource = 10.0;
    FcIosScreenPinDelegate *del = [[FcIosScreenPinDelegate alloc] init];
    if (_cfg.tlsPin.length == 64) del.expectedPin = _cfg.tlsPin.lowercaseString;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:scfg delegate:del delegateQueue:nil];

    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block NSInteger statusCode = 0;
    __block NSData *respData = nil;
    __block NSError *respErr = nil;
    [[session dataTaskWithRequest:req completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
        if ([r isKindOfClass:[NSHTTPURLResponse class]]) {
            statusCode = ((NSHTTPURLResponse *)r).statusCode;
        }
        respData = d;
        respErr = e;
        dispatch_semaphore_signal(sem);
    }] resume];
    [session finishTasksAndInvalidate];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(10 * NSEC_PER_SEC)));

    if (_stopping.load(std::memory_order_acquire)) return;
    if (respErr || statusCode != 200 || respData.length == 0) {
        NSString *msg = respErr.localizedDescription ?:
            (statusCode == 401 ? @"Pairing Token Rejected" : @"Could Not Reach Screen Host");
        [self showConnectFailure:msg];
        return;
    }

    yyjson_doc *rdoc = yyjson_read((const char *)respData.bytes, respData.length, 0);
    if (!rdoc) {
        [self showConnectFailure:@"Invalid Bootstrap Response"];
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(rdoc);
    yyjson_val *v_avail = yyjson_obj_get(root, "available");
    if (!v_avail || !yyjson_get_bool(v_avail)) {
        yyjson_val *v_err = yyjson_obj_get(root, "error");
        NSString *emsg = (v_err && yyjson_is_str(v_err))
            ? [NSString stringWithUTF8String:yyjson_get_str(v_err)]
            : @"Live Screen Unavailable On This Host";
        yyjson_doc_free(rdoc);
        [self showConnectFailure:emsg];
        return;
    }

    yyjson_val *v_port = yyjson_obj_get(root, "udpPort");
    yyjson_val *v_hx = yyjson_obj_get(root, "hostX25519Pk");
    yyjson_val *v_seq = yyjson_obj_get(root, "handshakeSeqFloor");
    yyjson_val *v_eps = yyjson_obj_get(root, "endpoints");
    uint16_t udpPort = (v_port && yyjson_is_uint(v_port)) ? (uint16_t)yyjson_get_uint(v_port) : MD_DEFAULT_PORT;
    uint64_t seqFloor = (v_seq && yyjson_is_uint(v_seq)) ? yyjson_get_uint(v_seq) : 0u;

    uint8_t hostPk[MD_KEY_LEN];
    size_t pkLen = 0u;
    if (!v_hx || !yyjson_is_str(v_hx) ||
        md_b64url_decode(yyjson_get_str(v_hx), hostPk, sizeof(hostPk), &pkLen) != MD_OK ||
        pkLen != MD_KEY_LEN) {
        yyjson_doc_free(rdoc);
        [self showConnectFailure:@"Invalid Host Screen Key"];
        return;
    }

    MdEndpoint paths[MD_MAX_PATHS];
    size_t pathCount = 0u;
    NSString *baseHost = bootUrl.host ?: @"";
    bool allowLoopback = is_loopback_host_ios(baseHost.UTF8String);

    auto collect = [&](bool allowDns) {
        if (baseHost.length > 0) {
            MdPathKind bk = is_tailscale_ip_ios(baseHost.UTF8String) ? MD_PATH_TAILSCALE : MD_PATH_LAN;
            append_ep_ios(paths, &pathCount, baseHost.UTF8String, udpPort, bk, allowLoopback, allowDns);
        }
        if (v_eps && yyjson_is_arr(v_eps)) {
            size_t idx = 0, max_i = 0;
            yyjson_val *item = NULL;
            yyjson_arr_foreach(v_eps, idx, max_i, item) {
                if (!yyjson_is_obj(item)) continue;
                yyjson_val *vh = yyjson_obj_get(item, "host");
                yyjson_val *vp = yyjson_obj_get(item, "port");
                yyjson_val *vk = yyjson_obj_get(item, "kind");
                if (!vh || !yyjson_is_str(vh)) continue;
                uint16_t ep = (vp && yyjson_is_uint(vp)) ? (uint16_t)yyjson_get_uint(vp) : udpPort;
                const char *ks = (vk && yyjson_is_str(vk)) ? yyjson_get_str(vk) : "lan";
                MdPathKind pk = (std::strcmp(ks, "tailscale") == 0 || is_tailscale_ip_ios(yyjson_get_str(vh)))
                    ? MD_PATH_TAILSCALE
                    : MD_PATH_LAN;
                append_ep_ios(paths, &pathCount, yyjson_get_str(vh), ep, pk, allowLoopback, allowDns);
            }
        }
    };
    collect(false);
    if (pathCount == 0u) collect(true);
    yyjson_doc_free(rdoc);

    if (pathCount == 0u) {
        [self showConnectFailure:@"No Reachable UDP Endpoints"];
        return;
    }

    MdClientTransportConfig tcfg;
    std::memset(&tcfg, 0, sizeof(tcfg));
    tcfg.client_identity = &_clientId;
    std::memcpy(tcfg.host_x25519_pk, hostPk, MD_KEY_LEN);
    std::snprintf(tcfg.device_name, sizeof(tcfg.device_name), "%s", devName.UTF8String);
    std::memcpy(tcfg.paths, paths, pathCount * sizeof(MdEndpoint));
    tcfg.path_count = pathCount;
    tcfg.initial_stream = [self buildStreamConfig];
    tcfg.initial_handshake_seq = seqFloor + 1u;
    tcfg.callbacks.user_ctx = (__bridge void *)self;
    tcfg.callbacks.on_video_frame = ios_on_video_frame;
    tcfg.callbacks.on_audio_frame = ios_on_audio_frame;
    tcfg.callbacks.on_ctrl_msg = ios_on_ctrl_msg;
    tcfg.callbacks.on_session_state = ios_on_session_state;

    MdTransport *tr = NULL;
    MdStatus st = md_transport_client_create(&tcfg, &tr);
    if (st != MD_OK || !tr) {
        [self showConnectFailure:@"Could Not Start UDP Client"];
        return;
    }
    _transport = tr;
    st = md_transport_client_connect(tr);
    if (st != MD_OK) {
        [self showConnectFailure:@"UDP Handshake Failed"];
        return;
    }
}

- (void)showConnectFailure:(NSString *)message {
    [self notifyStateCovered:YES phase:@"failed" error:message];
    dispatch_async(dispatch_get_main_queue(), ^{
        [self->_spinner stopAnimating];
        self->_statusOverlayLabel.hidden = NO;
        self->_statusOverlayLabel.text = message ?: @"Connection Failed";
        self->_statsLabel.text = @"Offline";
    });
}

- (void)teardownSessionSync {
    _stopping.store(true, std::memory_order_release);
    _connected.store(false, std::memory_order_release);
    if (_audioPlayer) _audioPlayer->stop();
    MdTransport *tr = _transport;
    _transport = NULL;
    if (tr) {
        md_transport_client_disconnect(tr);
        md_transport_stop(tr);
        md_transport_destroy(tr);
    }
    md_identity_wipe(&_clientId);
}

- (void)handleVideoFrameBytes:(const uint8_t *)bytes
                          len:(size_t)len
                        codec:(MdVideoCodec)codec
                        width:(uint16_t)width
                       height:(uint16_t)height {
    if (_stopping.load(std::memory_order_acquire) || !bytes || len < 4u) return;
    NSData *copy = [NSData dataWithBytes:bytes length:len];
    dispatch_async(_decodeQueue, ^{
        if (self->_stopping.load(std::memory_order_acquire) || !self->_assembler) return;
        bool isKey = false, fmtChanged = false, configOnly = false;
        CMSampleBufferRef sb = self->_assembler->createSampleBuffer(
            (const uint8_t *)copy.bytes, copy.length, codec, &isKey, &fmtChanged, &configOnly);
        if (!sb) {
            if (!configOnly && self->_transport) {
                md_transport_client_request_idr(self->_transport);
            }
            return;
        }
        uint16_t fw = self->_assembler->width() ?: width;
        uint16_t fh = self->_assembler->height() ?: height;
        self->_framesDecoded.fetch_add(1u, std::memory_order_relaxed);
        uint64_t nowUs = md_now_us();
        if (self->_fpsWinStartUs == 0u) {
            self->_fpsWinStartUs = nowUs;
            self->_fpsWinFrames = 1u;
        } else {
            self->_fpsWinFrames++;
            uint64_t dt = (nowUs > self->_fpsWinStartUs) ? (nowUs - self->_fpsWinStartUs) : 0u;
            if (dt >= 500000u) {
                self->_fpsX10.store((uint32_t)((uint64_t)self->_fpsWinFrames * 10000000ULL / dt),
                                    std::memory_order_relaxed);
                self->_fpsWinStartUs = nowUs;
                self->_fpsWinFrames = 0u;
            }
        }
        CFRetain(sb);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!self->_stopping.load(std::memory_order_acquire) && self->_displayLayer) {
                if (@available(iOS 17.0, *)) {
                    AVSampleBufferVideoRenderer *r = self->_displayLayer.sampleBufferRenderer;
                    if (r.status == AVQueuedSampleBufferRenderingStatusFailed || fmtChanged) {
                        [r flush];
                    }
                    [r enqueueSampleBuffer:sb];
                } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                    if (self->_displayLayer.status == AVQueuedSampleBufferRenderingStatusFailed || fmtChanged) {
                        [self->_displayLayer flush];
                    }
                    [self->_displayLayer enqueueSampleBuffer:sb];
#pragma clang diagnostic pop
                }
                if (fw > 0u && fh > 0u && (fw != self->_videoW || fh != self->_videoH)) {
                    self->_videoW = fw;
                    self->_videoH = fh;
                    [self layoutVideoCanvas];
                }
                if (!self->_statusOverlayLabel.hidden) {
                    [self->_spinner stopAnimating];
                    self->_statusOverlayLabel.hidden = YES;
                }
            }
            CFRelease(sb);
        });
        CFRelease(sb);
    });
}

- (void)refreshStatsHud {
    MdTransport *tr = _transport;
    if (!tr || _stopping.load(std::memory_order_acquire)) return;
    MdTelemetrySnapshot snap;
    md_transport_get_telemetry(tr, &snap);
    uint32_t fps = _fpsX10.load(std::memory_order_relaxed) / 10u;
    uint32_t rttMs = (snap.rtt_us + 500u) / 1000u;
    if (_connected.load(std::memory_order_acquire)) {
        _statsLabel.text = [NSString stringWithFormat:@"%u FPS  %u ms", fps, rttMs];
    }
}

@end

static void ios_on_video_frame(void *user_ctx,
                               const uint8_t *frame_data,
                               size_t frame_len,
                               uint32_t frame_id,
                               uint64_t pts_us,
                               MdVideoCodec codec,
                               uint16_t width,
                               uint16_t height,
                               uint8_t flags) {
    (void)frame_id; (void)pts_us; (void)flags;
    FcIosScreenViewController *vc = (__bridge FcIosScreenViewController *)user_ctx;
    if (vc) {
        [vc handleVideoFrameBytes:frame_data len:frame_len codec:codec width:width height:height];
    }
}

static void ios_on_audio_frame(void *user_ctx,
                               const uint8_t *audio_data,
                               size_t audio_len,
                               uint32_t seq,
                               uint64_t pts_us,
                               uint32_t sample_rate,
                               uint8_t channels,
                               uint8_t format,
                               uint16_t frame_samples) {
    (void)seq; (void)pts_us; (void)frame_samples;
    FcIosScreenViewController *vc = (__bridge FcIosScreenViewController *)user_ctx;
    if (!vc || format != MD_AUDIO_FMT_PCM16) return;
    if (!vc->_audioEnabled.load(std::memory_order_acquire)) return;
    if (vc->_audioPlayer) {
        vc->_audioPlayer->pushPcm16(audio_data, audio_len, sample_rate, channels);
    }
}

static void ios_on_ctrl_msg(void *user_ctx,
                            MdCtrlKind kind,
                            const uint8_t *payload,
                            size_t payload_len) {
    FcIosScreenViewController *vc = (__bridge FcIosScreenViewController *)user_ctx;
    if (!vc || kind != MD_CTRL_CLIPBOARD_TEXT || !payload || payload_len == 0u) return;
    if (!vc->_cfg.syncClipboard) return;
    NSString *text = [[NSString alloc] initWithBytes:payload length:payload_len encoding:NSUTF8StringEncoding];
    if (text.length > 0) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [UIPasteboard generalPasteboard].string = text;
        });
    }
}

static void ios_on_session_state(void *user_ctx,
                                 MdSessionState state,
                                 const MdTelemetrySnapshot *telemetry) {
    (void)telemetry;
    FcIosScreenViewController *vc = (__bridge FcIosScreenViewController *)user_ctx;
    if (!vc || vc->_stopping.load(std::memory_order_acquire)) return;
    if (state == MD_STATE_CONNECTED) {
        vc->_connected.store(true, std::memory_order_release);
        [vc notifyStateCovered:YES phase:@"connected" error:nil];
    } else if (state == MD_STATE_RESUMING) {
        vc->_connected.store(false, std::memory_order_release);
        [vc notifyStateCovered:YES phase:@"reconnecting" error:nil];
    } else if (state == MD_STATE_DISCONNECTED || state == MD_STATE_IDLE) {
        vc->_connected.store(false, std::memory_order_release);
        [vc notifyStateCovered:YES phase:@"disconnected" error:nil];
    }
}
