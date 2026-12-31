#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/AudioHardware.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include "md_platform_internal.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

@class MdCaptureCallbackContext;
@class MdCaptureStreamDelegate;

/*
 * Self-contained ARC-retained completion boxes for ScreenCaptureKit async callbacks.
 * Async completion handlers capture ONLY these Objective-C objects (never raw C pointers
 * to MdCapturePipeline), making late post-timeout or post-destroy UAF impossible.
 */
@interface MdScOpResult : NSObject {
@public
    dispatch_semaphore_t _sem;
    NSError *_error;
    BOOL _timedOut;
}
- (instancetype)init;
- (void)completeWithError:(NSError *)err;
- (BOOL)waitSeconds:(int64_t)seconds outError:(NSError * __autoreleasing *)outErr;
@end

@implementation MdScOpResult

- (instancetype)init {
    self = [super init];
    if (self) {
        _sem = dispatch_semaphore_create(0);
        _error = nil;
        _timedOut = NO;
    }
    return self;
}

- (void)completeWithError:(NSError *)err {
    @synchronized(self) {
        if (!_timedOut) {
            _error = err;
        }
    }
    dispatch_semaphore_signal(_sem);
}

- (BOOL)waitSeconds:(int64_t)seconds outError:(NSError * __autoreleasing *)outErr {
    dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC);
    long rc = dispatch_semaphore_wait(_sem, dl);
    @synchronized(self) {
        if (rc != 0) {
            _timedOut = YES;
            if (outErr) {
                *outErr = nil;
            }
            return NO;
        }
        if (outErr) {
            *outErr = _error;
        }
        return YES;
    }
}

@end

@interface MdScContentResult : NSObject {
@public
    dispatch_semaphore_t _sem;
    SCShareableContent *_content;
    NSError *_error;
    BOOL _timedOut;
}
- (instancetype)init;
- (void)completeWithContent:(SCShareableContent *)content error:(NSError *)err;
- (BOOL)waitSeconds:(int64_t)seconds
         outContent:(SCShareableContent * __autoreleasing *)outContent
           outError:(NSError * __autoreleasing *)outErr;
@end

@implementation MdScContentResult

- (instancetype)init {
    self = [super init];
    if (self) {
        _sem = dispatch_semaphore_create(0);
        _content = nil;
        _error = nil;
        _timedOut = NO;
    }
    return self;
}

- (void)completeWithContent:(SCShareableContent *)content error:(NSError *)err {
    @synchronized(self) {
        if (!_timedOut) {
            _content = content;
            _error = err;
        }
    }
    dispatch_semaphore_signal(_sem);
}

- (BOOL)waitSeconds:(int64_t)seconds
         outContent:(SCShareableContent * __autoreleasing *)outContent
           outError:(NSError * __autoreleasing *)outErr {
    dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC);
    long rc = dispatch_semaphore_wait(_sem, dl);
    @synchronized(self) {
        if (rc != 0) {
            _timedOut = YES;
            if (outContent) {
                *outContent = nil;
            }
            if (outErr) {
                *outErr = nil;
            }
            return NO;
        }
        if (outContent) {
            *outContent = _content;
        }
        if (outErr) {
            *outErr = _error;
        }
        return YES;
    }
}

@end

struct CaptureConfigSnapshot {
    uint16_t target_width;
    uint16_t target_height;
    uint16_t fps;
    uint32_t focus_window_id;
    bool crop_to_window;
    bool chroma_444;
    bool client_cursor;
    bool capture_audio;
};

struct MdCapturePipeline {
    MdVideoCodec codec;
    uint16_t target_width;
    uint16_t target_height;
    uint16_t fps;
    uint16_t desired_fps;
    uint32_t bitrate_kbps;
    uint32_t focus_window_id;
    bool crop_to_window;
    bool chroma_444;
    bool enc_chroma_444;
    bool client_cursor;
    bool applied_client_cursor;
    bool capture_audio;
    bool applied_capture_audio;

    MdEncodedFrameCallback cb;
    void *cb_ctx;
    MdCapturedAudioCallback audio_cb;
    void *audio_cb_ctx;

    std::atomic<uint32_t> next_frame_id;
    std::atomic<uint32_t> next_audio_seq;
    std::atomic<bool> running;

    std::atomic<uint32_t> eff_focus_window_id;
    std::atomic<bool> eff_crop_to_window;
    std::atomic<int> eff_codec;

    dispatch_queue_t op_queue;
    dispatch_queue_t sample_queue;
    dispatch_queue_t audio_queue;

    /* Owned strictly by serial audio_queue (zero lock contention with video). */
    int16_t audio_accum[240 * 2];
    uint32_t audio_accum_frames;
    uint32_t audio_silent_chunks;
    uint32_t audio_last_sr;

    /* Dedicated audio callback config lock (never held by VideoToolbox or sample_queue). */
    pthread_mutex_t audio_lock;
    bool audio_enabled_rt;
    MdCapturedAudioCallback audio_cb_rt;
    void *audio_cb_ctx_rt;

    pthread_mutex_t lock;
    MdHardwareEncoder *encoder;
    MdVideoCodec enc_codec;
    uint16_t enc_width;
    uint16_t enc_height;
    CVPixelBufferRef last_pixel_buffer;
    bool force_next_idr;
    bool reconfiguring;
    bool abr_fps_sync_scheduled;
    uint64_t sample_seq;
    uint64_t focus_epoch;

    SCStream *stream;
    MdCaptureStreamDelegate *delegate;
    MdCaptureCallbackContext *cb_context;

    /* Host physical speaker mute state (silences Mac speakers while SCStream captures unmuted audio). */
    bool host_muted_by_us;
    bool host_muted_per_channel;
    AudioDeviceID host_muted_dev;
};

/* =========================================================================
 * Crash-Safe Dynamic CoreAudio Host Speaker Mute-And-Restore
 * (Verified: ScreenCaptureKit captures full unmuted audio while speaker mute=1)
 * ========================================================================= */

typedef Boolean (*FcAudioObjectHasPropertyFn)(AudioObjectID, const AudioObjectPropertyAddress *);
typedef OSStatus (*FcAudioObjectIsSettableFn)(AudioObjectID, const AudioObjectPropertyAddress *, Boolean *);
typedef OSStatus (*FcAudioObjectGetDataFn)(AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32 *, void *);
typedef OSStatus (*FcAudioObjectSetDataFn)(AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32, const void *);

struct FcCoreAudioApi {
    FcAudioObjectHasPropertyFn has_prop;
    FcAudioObjectIsSettableFn is_settable;
    FcAudioObjectGetDataFn get_data;
    FcAudioObjectSetDataFn set_data;
    bool loaded;
};

static pthread_mutex_t g_mac_mute_mu = PTHREAD_MUTEX_INITIALIZER;
static bool g_mac_mute_active = false;
static bool g_mac_mute_per_channel = false;
static AudioDeviceID g_mac_muted_dev = kAudioObjectUnknown;
static bool g_mac_mute_atexit_reg = false;

static const FcCoreAudioApi *mac_coreaudio_api(void) {
    static FcCoreAudioApi api = {NULL, NULL, NULL, NULL, false};
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/CoreAudio.framework/CoreAudio",
                         RTLD_LAZY | RTLD_LOCAL);
        if (h) {
            api.has_prop = (FcAudioObjectHasPropertyFn)dlsym(h, "AudioObjectHasProperty");
            api.is_settable = (FcAudioObjectIsSettableFn)dlsym(h, "AudioObjectIsPropertySettable");
            api.get_data = (FcAudioObjectGetDataFn)dlsym(h, "AudioObjectGetPropertyData");
            api.set_data = (FcAudioObjectSetDataFn)dlsym(h, "AudioObjectSetPropertyData");
            api.loaded = (api.has_prop && api.is_settable && api.get_data && api.set_data);
        }
    });
    return api.loaded ? &api : NULL;
}

static bool mac_audio_restore_path(char *out, size_t cap) {
    const char *fc_home = std::getenv("FASTCONTROL_HOME");
    if (fc_home && fc_home[0] != '\0') {
        int n = std::snprintf(out, cap, "%s/mac_audio_restore.txt", fc_home);
        return (n > 0 && (size_t)n < cap);
    }
    const char *home = std::getenv("HOME");
    if (!home || home[0] == '\0') return false;
    int n = std::snprintf(out, cap, "%s/.fastcontrol/mac_audio_restore.txt", home);
    return (n > 0 && (size_t)n < cap);
}

static void mac_audio_persist_restore_marker(AudioDeviceID dev, bool per_channel) {
    char path[512];
    if (!mac_audio_restore_path(path, sizeof(path))) return;
    char dir[512];
    std::snprintf(dir, sizeof(dir), "%s", path);
    char *slash = std::strrchr(dir, '/');
    if (slash && slash > dir) {
        *slash = '\0';
        (void)mkdir(dir, 0700);
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    char buf[64];
    int len = std::snprintf(buf, sizeof(buf), "%u %d\n", (unsigned)dev, per_channel ? 1 : 0);
    if (len > 0) {
        (void)write(fd, buf, (size_t)len);
    }
    close(fd);
}

static void mac_audio_remove_restore_marker(void) {
    char path[512];
    if (mac_audio_restore_path(path, sizeof(path))) {
        (void)unlink(path);
    }
}

static bool mac_audio_set_device_mute(const FcCoreAudioApi *ca,
                                      AudioDeviceID dev,
                                      bool per_channel,
                                      UInt32 val) {
    if (!ca || dev == kAudioObjectUnknown) return false;
    if (!per_channel) {
        AudioObjectPropertyAddress maddr = {
            kAudioDevicePropertyMute,
            kAudioObjectPropertyScopeOutput,
            kAudioObjectPropertyElementMain
        };
        return ca->set_data(dev, &maddr, 0u, NULL, sizeof(val), &val) == noErr;
    }
    bool any_ok = false;
    for (UInt32 ch = 1u; ch <= 2u; ++ch) {
        AudioObjectPropertyAddress caddr = {
            kAudioDevicePropertyMute,
            kAudioObjectPropertyScopeOutput,
            ch
        };
        if (ca->has_prop(dev, &caddr)) {
            Boolean settable = false;
            if (ca->is_settable(dev, &caddr, &settable) == noErr && settable) {
                if (ca->set_data(dev, &caddr, 0u, NULL, sizeof(val), &val) == noErr) {
                    any_ok = true;
                }
            }
        }
    }
    return any_ok;
}

static void mac_audio_atexit_restore(void) {
    const FcCoreAudioApi *ca = mac_coreaudio_api();
    pthread_mutex_lock(&g_mac_mute_mu);
    bool active = g_mac_mute_active;
    bool per_ch = g_mac_mute_per_channel;
    AudioDeviceID dev = g_mac_muted_dev;
    g_mac_mute_active = false;
    g_mac_muted_dev = kAudioObjectUnknown;
    pthread_mutex_unlock(&g_mac_mute_mu);
    if (active && dev != kAudioObjectUnknown) {
        (void)mac_audio_set_device_mute(ca, dev, per_ch, 0u);
        mac_audio_remove_restore_marker();
    }
}

static void mac_audio_recover_stale_mute_file(void) {
    char path[512];
    if (!mac_audio_restore_path(path, sizeof(path))) return;
    FILE *fp = std::fopen(path, "r");
    if (!fp) return;
    unsigned dev_u = 0u;
    int per_ch_i = 0;
    bool parsed = (std::fscanf(fp, "%u %d", &dev_u, &per_ch_i) >= 1);
    std::fclose(fp);
    (void)unlink(path);
    if (parsed && dev_u != 0u) {
        const FcCoreAudioApi *ca = mac_coreaudio_api();
        (void)mac_audio_set_device_mute(ca, (AudioDeviceID)dev_u, per_ch_i != 0, 0u);
    }
}

extern "C" void md_mac_audio_restore_if_pending(void) {
    mac_audio_atexit_restore();
    mac_audio_recover_stale_mute_file();
}

static void mac_audio_mute_host_speaker(MdCapturePipeline *pipe) {
    if (!pipe) return;
    pthread_mutex_lock(&g_mac_mute_mu);
    bool already = pipe->host_muted_by_us;
    pthread_mutex_unlock(&g_mac_mute_mu);
    if (already) return;
    const FcCoreAudioApi *ca = mac_coreaudio_api();
    if (!ca) return;

    AudioObjectPropertyAddress def_addr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 sz = sizeof(dev);
    if (ca->get_data(kAudioObjectSystemObject, &def_addr, 0u, NULL, &sz, &dev) != noErr ||
        dev == kAudioObjectUnknown) {
        return;
    }

    bool per_channel = false;
    UInt32 orig_muted = 0u;
    AudioObjectPropertyAddress maddr = {
        kAudioDevicePropertyMute,
        kAudioObjectPropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    Boolean has_master = ca->has_prop(dev, &maddr);
    Boolean settable_master = false;
    if (has_master) {
        (void)ca->is_settable(dev, &maddr, &settable_master);
    }

    if (has_master && settable_master) {
        sz = sizeof(orig_muted);
        if (ca->get_data(dev, &maddr, 0u, NULL, &sz, &orig_muted) != noErr) {
            return;
        }
        if (orig_muted != 0u) {
            /* Respect user-muted output; do not take ownership or unmute later. */
            return;
        }
    } else {
        AudioObjectPropertyAddress c1addr = {
            kAudioDevicePropertyMute,
            kAudioObjectPropertyScopeOutput,
            1u
        };
        Boolean settable_c1 = false;
        if (!ca->has_prop(dev, &c1addr) ||
            ca->is_settable(dev, &c1addr, &settable_c1) != noErr ||
            !settable_c1) {
            return;
        }
        sz = sizeof(orig_muted);
        if (ca->get_data(dev, &c1addr, 0u, NULL, &sz, &orig_muted) != noErr || orig_muted != 0u) {
            return;
        }
        per_channel = true;
    }

    if (!mac_audio_set_device_mute(ca, dev, per_channel, 1u)) {
        return;
    }

    pthread_mutex_lock(&g_mac_mute_mu);
    pipe->host_muted_by_us = true;
    pipe->host_muted_per_channel = per_channel;
    pipe->host_muted_dev = dev;
    g_mac_mute_active = true;
    g_mac_mute_per_channel = per_channel;
    g_mac_muted_dev = dev;
    if (!g_mac_mute_atexit_reg) {
        g_mac_mute_atexit_reg = true;
        std::atexit(mac_audio_atexit_restore);
    }
    pthread_mutex_unlock(&g_mac_mute_mu);
    mac_audio_persist_restore_marker(dev, per_channel);
}

static void mac_audio_restore_host_speaker(MdCapturePipeline *pipe) {
    if (!pipe) return;
    pthread_mutex_lock(&g_mac_mute_mu);
    if (!pipe->host_muted_by_us) {
        pthread_mutex_unlock(&g_mac_mute_mu);
        return;
    }
    AudioDeviceID dev = pipe->host_muted_dev;
    bool per_channel = pipe->host_muted_per_channel;
    pipe->host_muted_by_us = false;
    pipe->host_muted_per_channel = false;
    pipe->host_muted_dev = kAudioObjectUnknown;
    if (g_mac_muted_dev == dev) {
        g_mac_mute_active = false;
        g_mac_muted_dev = kAudioObjectUnknown;
    }
    pthread_mutex_unlock(&g_mac_mute_mu);

    const FcCoreAudioApi *ca = mac_coreaudio_api();
    (void)mac_audio_set_device_mute(ca, dev, per_channel, 0u);
    mac_audio_remove_restore_marker();
}

static uint32_t alloc_next_frame_id(MdCapturePipeline *pipe) {
    uint32_t id = pipe->next_frame_id.fetch_add(1u, std::memory_order_acq_rel);
    if (id == 0u) {
        id = pipe->next_frame_id.fetch_add(1u, std::memory_order_acq_rel);
    }
    return id;
}

/* Allocate frame_id strictly on actual emitted frames so MD_ERR_BUSY / VT rate-control drops
 * never create phantom frame_id gaps on the wire. */
static void capture_on_encoded_frame(void *ctx,
                                     const uint8_t *annexb_data,
                                     size_t len,
                                     uint32_t frame_id,
                                     uint64_t pts_us,
                                     MdVideoCodec codec,
                                     uint16_t width,
                                     uint16_t height,
                                     bool is_keyframe,
                                     uint32_t encode_us) {
    (void)frame_id;
    MdCapturePipeline *pipe = (MdCapturePipeline *)ctx;
    if (!pipe || !pipe->cb) {
        return;
    }
    uint32_t emitted_id = alloc_next_frame_id(pipe);
    pipe->cb(pipe->cb_ctx,
             annexb_data,
             len,
             emitted_id,
             pts_us,
             codec,
             width,
             height,
             is_keyframe,
             encode_us);
}

static const uint16_t kMacCaptureMaxW = 8192u;
static const uint16_t kMacCaptureMaxH = 4320u;

static uint16_t even_clamp(double value, uint16_t min_v, uint16_t max_v) {
    uint16_t min_even = (uint16_t)((min_v + 1u) & ~1u);
    uint16_t max_even = (uint16_t)(max_v & ~1u);
    if (value <= (double)min_even) {
        return min_even;
    }
    if (value >= (double)max_even) {
        return max_even;
    }
    uint16_t u = (uint16_t)std::llround(value);
    u = (uint16_t)(u & ~1u);
    if (u < min_even) {
        u = min_even;
    }
    if (u > max_even) {
        u = max_even;
    }
    return u;
}

static double display_scale_for_rect(CGRect rect) {
    CGDirectDisplayID disp_id = CGMainDisplayID();
    uint32_t cnt = 0u;
    if (CGGetDisplaysWithRect(rect, 1u, &disp_id, &cnt) != kCGErrorSuccess || cnt == 0u) {
        disp_id = CGMainDisplayID();
    }
    CGRect bounds = CGDisplayBounds(disp_id);
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(disp_id);
    double scale = 2.0;
    if (mode) {
        size_t pw = CGDisplayModeGetPixelWidth(mode);
        if (pw > 0u && bounds.size.width > 0.0) {
            double ratio = (double)pw / bounds.size.width;
            if (ratio >= 1.0 && ratio <= 4.0) {
                scale = ratio;
            }
        }
        CGDisplayModeRelease(mode);
    }
    return scale;
}

static void publish_effective_state_locked(MdCapturePipeline *pipe) {
    uint32_t wid = pipe->crop_to_window ? pipe->focus_window_id : 0u;
    bool cropped = pipe->crop_to_window && (pipe->focus_window_id != 0u);
    pipe->eff_focus_window_id.store(wid, std::memory_order_release);
    pipe->eff_crop_to_window.store(cropped, std::memory_order_release);
    pipe->eff_codec.store((int)pipe->codec, std::memory_order_release);
}

static void release_encoder_and_buffer_after_drain(MdCapturePipeline *pipe) {
    MdHardwareEncoder *enc_to_destroy = NULL;
    CVPixelBufferRef pb_to_release = NULL;
    pthread_mutex_lock(&pipe->lock);
    enc_to_destroy = pipe->encoder;
    pipe->encoder = NULL;
    pipe->enc_width = 0u;
    pipe->enc_height = 0u;
    pb_to_release = pipe->last_pixel_buffer;
    pipe->last_pixel_buffer = NULL;
    pipe->force_next_idr = true;
    pipe->reconfiguring = false;
    pipe->abr_fps_sync_scheduled = false;
    pipe->desired_fps = pipe->fps;
    pipe->focus_epoch += 1u;
    pthread_mutex_unlock(&pipe->lock);

    if (enc_to_destroy != NULL) {
        md_hw_encoder_destroy(enc_to_destroy);
    }
    if (pb_to_release != NULL) {
        CFRelease(pb_to_release);
    }
}

static MdStatus build_filter_and_config(const CaptureConfigSnapshot &snap,
                                        SCContentFilter **out_filter,
                                        SCStreamConfiguration **out_cfg) {
    MdScContentResult *box = [[MdScContentResult alloc] init];
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                               onScreenWindowsOnly:YES
                                                 completionHandler:^(SCShareableContent *sc, NSError *err) {
        @autoreleasepool {
            [box completeWithContent:sc error:err];
        }
    }];

    SCShareableContent *content = nil;
    NSError *fetch_err = nil;
    if (![box waitSeconds:2 outContent:&content outError:&fetch_err]) {
        return MD_ERR_TIMEOUT;
    }
    if (!content || fetch_err != nil) {
        return MD_ERR_PERMISSION;
    }

    SCContentFilter *filter = nil;
    uint16_t out_w = snap.target_width;
    uint16_t out_h = snap.target_height;

    if (snap.crop_to_window && snap.focus_window_id != 0u) {
        SCWindow *matched = nil;
        for (SCWindow *w in content.windows) {
            if ((uint32_t)w.windowID == snap.focus_window_id) {
                matched = w;
                break;
            }
        }
        if (matched == nil) {
            return MD_ERR_INVALID_ARG;
        }
        filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:matched];
        CGRect frame = matched.frame;
        if (frame.size.width >= 64.0 && frame.size.height >= 64.0) {
            double scale = display_scale_for_rect(frame);
            double desired_w = frame.size.width * scale;
            double desired_h = frame.size.height * scale;
            double bound_w = (snap.target_width > 0u)
                                 ? std::min<double>((double)snap.target_width, (double)kMacCaptureMaxW)
                                 : (double)kMacCaptureMaxW;
            double bound_h = (snap.target_height > 0u)
                                 ? std::min<double>((double)snap.target_height, (double)kMacCaptureMaxH)
                                 : (double)kMacCaptureMaxH;
            if (desired_w > bound_w && desired_w > 0.0) {
                double r = bound_w / desired_w;
                desired_w *= r;
                desired_h *= r;
            }
            if (desired_h > bound_h && desired_h > 0.0) {
                double r = bound_h / desired_h;
                desired_w *= r;
                desired_h *= r;
            }
            out_w = even_clamp(desired_w, 320u, kMacCaptureMaxW);
            out_h = even_clamp(desired_h, 240u, kMacCaptureMaxH);
        } else {
            out_w = even_clamp((snap.target_width > 0u) ? (double)snap.target_width : 1920.0, 320u, kMacCaptureMaxW);
            out_h = even_clamp((snap.target_height > 0u) ? (double)snap.target_height : 1080.0, 240u, kMacCaptureMaxH);
        }
    } else {
        CGDirectDisplayID main_id = CGMainDisplayID();
        SCDisplay *main_disp = nil;
        for (SCDisplay *d in content.displays) {
            if (d.displayID == main_id) {
                main_disp = d;
                break;
            }
        }
        if (main_disp == nil && content.displays.count > 0) {
            main_disp = content.displays.firstObject;
        }
        if (main_disp == nil) {
            return MD_ERR_IO;
        }
        filter = [[SCContentFilter alloc] initWithDisplay:main_disp excludingWindows:@[]];
        double phys_w = (double)main_disp.width;
        double phys_h = (double)main_disp.height;
        CGDisplayModeRef dmode = CGDisplayCopyDisplayMode(main_disp.displayID);
        if (dmode) {
            size_t pw = CGDisplayModeGetPixelWidth(dmode);
            size_t ph = CGDisplayModeGetPixelHeight(dmode);
            if (pw >= 640u && ph >= 400u) {
                phys_w = (double)pw;
                phys_h = (double)ph;
            }
            CGDisplayModeRelease(dmode);
        }
        /* Native (0x0) captures the exact physical display resolution (e.g. 3456x2234, 5120x2880,
         * 6016x3384), bounded only by hardware VideoToolbox limits (8192x4320) and even alignment.
         * Non-zero target_width/target_height acts as an aspect-preserving bounding box. */
        double desired_w = phys_w;
        double desired_h = phys_h;
        double bound_w = (snap.target_width > 0u)
                             ? std::min<double>(phys_w, (double)snap.target_width)
                             : phys_w;
        double bound_h = (snap.target_height > 0u)
                             ? std::min<double>(phys_h, (double)snap.target_height)
                             : phys_h;
        bound_w = std::min<double>(bound_w, (double)kMacCaptureMaxW);
        bound_h = std::min<double>(bound_h, (double)kMacCaptureMaxH);
        if (desired_w > bound_w && desired_w > 0.0) {
            double r = bound_w / desired_w;
            desired_w *= r;
            desired_h *= r;
        }
        if (desired_h > bound_h && desired_h > 0.0) {
            double r = bound_h / desired_h;
            desired_w *= r;
            desired_h *= r;
        }
        out_w = even_clamp(desired_w, 320u, kMacCaptureMaxW);
        out_h = even_clamp(desired_h, 240u, kMacCaptureMaxH);
    }

    SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
    cfg.width = (size_t)out_w;
    cfg.height = (size_t)out_h;
    cfg.pixelFormat = snap.chroma_444
                          ? kCVPixelFormatType_32BGRA
                          : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    cfg.colorSpaceName = kCGColorSpaceSRGB;
    cfg.showsCursor = snap.client_cursor ? NO : YES;
    cfg.scalesToFit = YES;
    if (@available(macOS 14.0, *)) {
        cfg.captureResolution = SCCaptureResolutionBest;
    }
    if (@available(macOS 13.0, *)) {
        cfg.capturesAudio = snap.capture_audio ? YES : NO;
        cfg.excludesCurrentProcessAudio = YES;
        cfg.sampleRate = 48000;
        cfg.channelCount = 2;
    }
    uint16_t safe_fps = (snap.fps >= 10u && snap.fps <= 240u) ? snap.fps : 120u;
    cfg.queueDepth = (safe_fps > 60u) ? 4 : 3;
    cfg.minimumFrameInterval = CMTimeMake(1, (int32_t)safe_fps);

    *out_filter = filter;
    *out_cfg = cfg;
    return MD_OK;
}

@interface MdCaptureCallbackContext : NSObject {
@public
    pthread_mutex_t _mu;
    pthread_mutex_t _audio_mu;
    bool _retired;
    MdCapturePipeline *_pipe;
    bool _audio_retired;
    MdCapturePipeline *_audio_pipe;
}
- (instancetype)initWithPipeline:(MdCapturePipeline *)pipe;
- (void)retire;
@end

@implementation MdCaptureCallbackContext

- (instancetype)initWithPipeline:(MdCapturePipeline *)pipe {
    self = [super init];
    if (self) {
        pthread_mutex_init(&_mu, NULL);
        pthread_mutex_init(&_audio_mu, NULL);
        _retired = false;
        _pipe = pipe;
        _audio_retired = false;
        _audio_pipe = pipe;
    }
    return self;
}

- (void)retire {
    pthread_mutex_lock(&_mu);
    pthread_mutex_lock(&_audio_mu);
    _retired = true;
    _pipe = NULL;
    _audio_retired = true;
    _audio_pipe = NULL;
    pthread_mutex_unlock(&_audio_mu);
    pthread_mutex_unlock(&_mu);
}

- (void)dealloc {
    pthread_mutex_destroy(&_audio_mu);
    pthread_mutex_destroy(&_mu);
}

@end

@interface MdCaptureStreamDelegate : NSObject <SCStreamOutput, SCStreamDelegate> {
    MdCaptureCallbackContext *_ctx;
}
- (instancetype)initWithContext:(MdCaptureCallbackContext *)ctx;
@end

@implementation MdCaptureStreamDelegate

- (instancetype)initWithContext:(MdCaptureCallbackContext *)ctx {
    self = [super init];
    if (self) {
        _ctx = ctx;
    }
    return self;
}

static inline int16_t clamp_f32_to_i16(float v) {
    if (!std::isfinite(v)) return 0;
    if (v >= 1.0f) return 32767;
    if (v <= -1.0f) return -32768;
    return (int16_t)(v * 32767.0f);
}

static void handle_macos_audio_sample(MdCaptureCallbackContext *ctx, CMSampleBufferRef sampleBuffer) {
    if (!ctx || !sampleBuffer || !CMSampleBufferIsValid(sampleBuffer) ||
        !CMSampleBufferDataIsReady(sampleBuffer)) {
        return;
    }
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sampleBuffer);
    if (!fmt) return;
    const AudioStreamBasicDescription *asbd = CMAudioFormatDescriptionGetStreamBasicDescription(fmt);
    if (!asbd || asbd->mSampleRate <= 0.0 || asbd->mChannelsPerFrame == 0u) return;

    CMItemCount num_frames_cm = CMSampleBufferGetNumSamples(sampleBuffer);
    if (num_frames_cm <= 0 || num_frames_cm > 16384) return;
    uint32_t num_frames = (uint32_t)num_frames_cm;
    uint32_t sr = (uint32_t)(asbd->mSampleRate + 0.5);
    uint32_t ch = (uint32_t)asbd->mChannelsPerFrame;
    bool is_float = (asbd->mFormatFlags & kAudioFormatFlagIsFloat) != 0u;
    bool is_non_interleaved = (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0u;

    size_t needed = 0u;
    OSStatus sz_err = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sampleBuffer, &needed, NULL, 0u, NULL, NULL, 0u, NULL);
    if ((sz_err != noErr && sz_err != kCMSampleBufferError_ArrayTooSmall) ||
        needed < sizeof(AudioBufferList) || needed > 65536u) {
        return;
    }

    alignas(16) uint8_t stack_buf[512];
    std::vector<uint8_t> heap_buf;
    AudioBufferList *abl = NULL;
    if (needed <= sizeof(stack_buf)) {
        abl = (AudioBufferList *)stack_buf;
    } else {
        heap_buf.resize(needed + 16u);
        uintptr_t aligned = ((uintptr_t)heap_buf.data() + 15u) & ~(uintptr_t)15u;
        abl = (AudioBufferList *)aligned;
    }
    CMBlockBufferRef block_buf = NULL;
    OSStatus err = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sampleBuffer, NULL, abl, needed, NULL, NULL,
        kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &block_buf);
    if (err != noErr || !block_buf || abl->mNumberBuffers == 0u) {
        if (block_buf) CFRelease(block_buf);
        return;
    }

    MdCapturedAudioCallback acb = NULL;
    void *actx = NULL;
    MdCapturePipeline *pipe = NULL;

    /* Acquire ONLY ctx->_audio_mu and pipe->audio_lock (zero contention with VideoToolbox / sample_queue). */
    pthread_mutex_lock(&ctx->_audio_mu);
    if (!ctx->_audio_retired && ctx->_audio_pipe) {
        pipe = ctx->_audio_pipe;
        pthread_mutex_lock(&pipe->audio_lock);
        if (pipe->running.load(std::memory_order_acquire) && pipe->audio_enabled_rt && pipe->audio_cb_rt) {
            acb = pipe->audio_cb_rt;
            actx = pipe->audio_cb_ctx_rt;
        }
        pthread_mutex_unlock(&pipe->audio_lock);
    }
    if (!pipe || !acb) {
        pthread_mutex_unlock(&ctx->_audio_mu);
        CFRelease(block_buf);
        return;
    }

    if (pipe->audio_last_sr != sr) {
        pipe->audio_accum_frames = 0u;
        pipe->audio_last_sr = sr;
    }

    uint64_t base_pts_us = md_now_us();
    uint64_t chunk_dur_us = (sr > 0u) ? ((240ULL * 1000000ULL) / (uint64_t)sr) : 5000ULL;
    uint64_t emitted_chunks = 0u;
    for (uint32_t i = 0u; i < num_frames; ++i) {
        int16_t l = 0, r = 0;
        if (is_float && asbd->mBitsPerChannel == 32u) {
            if (is_non_interleaved && abl->mNumberBuffers >= 2u &&
                abl->mBuffers[0].mData && abl->mBuffers[1].mData &&
                abl->mBuffers[0].mDataByteSize >= (i + 1u) * sizeof(float) &&
                abl->mBuffers[1].mDataByteSize >= (i + 1u) * sizeof(float)) {
                const float *fl = (const float *)abl->mBuffers[0].mData;
                const float *fr = (const float *)abl->mBuffers[1].mData;
                l = clamp_f32_to_i16(fl[i]);
                r = clamp_f32_to_i16(fr[i]);
            } else if (abl->mBuffers[0].mData) {
                const float *fi = (const float *)abl->mBuffers[0].mData;
                if (ch >= 2u && abl->mBuffers[0].mDataByteSize >= (i * ch + 2u) * sizeof(float)) {
                    l = clamp_f32_to_i16(fi[i * ch]);
                    r = clamp_f32_to_i16(fi[i * ch + 1u]);
                } else if (abl->mBuffers[0].mDataByteSize >= (i + 1u) * sizeof(float)) {
                    l = clamp_f32_to_i16(fi[i]);
                    r = l;
                }
            }
        } else if (!is_float && asbd->mBitsPerChannel == 16u) {
            if (is_non_interleaved && abl->mNumberBuffers >= 2u &&
                abl->mBuffers[0].mData && abl->mBuffers[1].mData &&
                abl->mBuffers[0].mDataByteSize >= (i + 1u) * sizeof(int16_t) &&
                abl->mBuffers[1].mDataByteSize >= (i + 1u) * sizeof(int16_t)) {
                const int16_t *sl = (const int16_t *)abl->mBuffers[0].mData;
                const int16_t *sr_buf = (const int16_t *)abl->mBuffers[1].mData;
                l = sl[i];
                r = sr_buf[i];
            } else if (abl->mBuffers[0].mData) {
                const int16_t *si = (const int16_t *)abl->mBuffers[0].mData;
                if (ch >= 2u && abl->mBuffers[0].mDataByteSize >= (i * ch + 2u) * sizeof(int16_t)) {
                    l = si[i * ch];
                    r = si[i * ch + 1u];
                } else if (abl->mBuffers[0].mDataByteSize >= (i + 1u) * sizeof(int16_t)) {
                    l = si[i];
                    r = l;
                }
            }
        }
        pipe->audio_accum[pipe->audio_accum_frames * 2u + 0u] = l;
        pipe->audio_accum[pipe->audio_accum_frames * 2u + 1u] = r;
        pipe->audio_accum_frames++;

        if (pipe->audio_accum_frames == 240u) {
            bool silent = true;
            for (size_t k = 0u; k < 480u; ++k) {
                if (pipe->audio_accum[k] != 0) { silent = false; break; }
            }
            if (silent) {
                if (pipe->audio_silent_chunks < 1000u) pipe->audio_silent_chunks++;
            } else {
                pipe->audio_silent_chunks = 0u;
            }
            if (pipe->audio_silent_chunks <= 50u) {
                uint32_t seq = pipe->next_audio_seq.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                acb(actx,
                    (const uint8_t *)pipe->audio_accum,
                    sizeof(pipe->audio_accum),
                    seq,
                    base_pts_us + emitted_chunks * chunk_dur_us,
                    sr,
                    2u,
                    MD_AUDIO_FMT_PCM16,
                    240u);
                emitted_chunks++;
            }
            pipe->audio_accum_frames = 0u;
        }
    }

    pthread_mutex_unlock(&ctx->_audio_mu);
    CFRelease(block_buf);
}

- (void)stream:(SCStream *)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
    (void)stream;
    @autoreleasepool {
        if (@available(macOS 13.0, *)) {
            if (type == SCStreamOutputTypeAudio) {
                handle_macos_audio_sample(_ctx, sampleBuffer);
                return;
            }
        }
        if (type != SCStreamOutputTypeScreen || !sampleBuffer || !CMSampleBufferIsValid(sampleBuffer)) {
            return;
        }

        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
        if (attachments && CFArrayGetCount(attachments) > 0) {
            CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
            if (dict) {
                NSNumber *status_num = (__bridge NSNumber *)CFDictionaryGetValue(dict, (__bridge CFStringRef)SCStreamFrameInfoStatus);
                if (status_num && (SCFrameStatus)status_num.integerValue != SCFrameStatusComplete) {
                    return;
                }
            }
        }

        CVImageBufferRef img_buf = CMSampleBufferGetImageBuffer(sampleBuffer);
        if (!img_buf) {
            return;
        }

        /* Always use md_now_us() (CLOCK_MONOTONIC) so SCStream samples and force-keyframe
         * re-encodes share one monotonic clock (preventing sleep-induced mach_absolute_time
         * vs CLOCK_MONOTONIC PTS divergence that stalls VideoToolbox). */
        uint64_t capture_start_us = md_now_us();
        uint64_t pts_us = capture_start_us;

        uint16_t pb_w = even_clamp((double)CVPixelBufferGetWidth(img_buf), 64u, kMacCaptureMaxW);
        uint16_t pb_h = even_clamp((double)CVPixelBufferGetHeight(img_buf), 64u, kMacCaptureMaxH);

        MdCaptureCallbackContext *ctx = _ctx;
        if (!ctx) {
            return;
        }

        pthread_mutex_lock(&ctx->_mu);
        if (ctx->_retired || !ctx->_pipe) {
            pthread_mutex_unlock(&ctx->_mu);
            return;
        }
        MdCapturePipeline *pipe = ctx->_pipe;

        MdHardwareEncoder *old_enc = NULL;
        bool need_replace = false;
        MdVideoCodec req_codec = MD_CODEC_HEVC;
        bool req_444 = false;
        uint16_t req_fps = 60u;
        uint32_t req_kbps = 14000u;

        pthread_mutex_lock(&pipe->lock);
        if (!pipe->running.load(std::memory_order_acquire) || pipe->reconfiguring) {
            pthread_mutex_unlock(&pipe->lock);
            pthread_mutex_unlock(&ctx->_mu);
            return;
        }

        if (pipe->last_pixel_buffer != NULL) {
            CFRelease(pipe->last_pixel_buffer);
        }
        pipe->last_pixel_buffer = (CVPixelBufferRef)CFRetain(img_buf);

        bool want_444 = (pipe->chroma_444 && pipe->codec == MD_CODEC_HEVC);
        if (!pipe->encoder || pipe->enc_width != pb_w || pipe->enc_height != pb_h ||
            pipe->enc_codec != pipe->codec || pipe->enc_chroma_444 != want_444) {
            old_enc = pipe->encoder;
            pipe->encoder = NULL;
            need_replace = true;
            req_codec = pipe->codec;
            req_444 = want_444;
            req_fps = pipe->fps;
            req_kbps = pipe->bitrate_kbps;
        }
        pthread_mutex_unlock(&pipe->lock);

        if (old_enc != NULL) {
            md_hw_encoder_destroy(old_enc);
        }

        if (need_replace) {
            MdHardwareEncoder *next_enc = NULL;
            if (md_hw_encoder_create_ex(req_codec,
                                        pb_w,
                                        pb_h,
                                        req_fps,
                                        req_kbps,
                                        req_444,
                                        capture_on_encoded_frame,
                                        pipe,
                                        &next_enc) == MD_OK) {
                MdHardwareEncoder *discard_enc = NULL;
                pthread_mutex_lock(&pipe->lock);
                if (pipe->running.load(std::memory_order_acquire) && !pipe->reconfiguring) {
                    discard_enc = pipe->encoder;
                    pipe->encoder = next_enc;
                    MdVideoCodec actual_codec = md_hw_encoder_get_codec(next_enc);
                    pipe->enc_codec = actual_codec;
                    pipe->codec = actual_codec;
                    pipe->enc_chroma_444 = (actual_codec == MD_CODEC_HEVC) ? req_444 : false;
                    pipe->enc_width = pb_w;
                    pipe->enc_height = pb_h;
                    pipe->force_next_idr = true;
                    publish_effective_state_locked(pipe);
                    next_enc = NULL;
                }
                pthread_mutex_unlock(&pipe->lock);
                if (discard_enc != NULL) {
                    md_hw_encoder_destroy(discard_enc);
                }
                if (next_enc != NULL) {
                    md_hw_encoder_destroy(next_enc);
                }
            }
        }

        pthread_mutex_lock(&pipe->lock);
        if (pipe->running.load(std::memory_order_acquire) && !pipe->reconfiguring && pipe->encoder) {
            bool want_idr = need_replace || pipe->force_next_idr;
            pipe->force_next_idr = false;
            MdStatus enc_st = md_hw_encoder_encode_pixel_buffer(pipe->encoder,
                                                                img_buf,
                                                                0u,
                                                                pts_us,
                                                                capture_start_us,
                                                                want_idr);
            if (enc_st == MD_OK) {
                pipe->sample_seq += 1u;
            } else if (want_idr) {
                pipe->force_next_idr = true;
            }
        }
        pthread_mutex_unlock(&pipe->lock);
        pthread_mutex_unlock(&ctx->_mu);
    }
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    (void)stream;
    (void)error;
    @autoreleasepool {
        MdCaptureCallbackContext *ctx = _ctx;
        if (!ctx) {
            return;
        }
        /*
         * Holding ctx->_mu guarantees zero didOutputSampleBuffer calls are in flight
         * and prevents md_capture_destroy from freeing pipe until encoder + IOSurface
         * are completely torn down (zero VTCompressionSession / CVPixelBuffer leaks).
         */
        MdHardwareEncoder *enc_to_destroy = NULL;
        CVPixelBufferRef pb_to_release = NULL;
        MdCapturePipeline *stopped_pipe = NULL;
        pthread_mutex_lock(&ctx->_mu);
        pthread_mutex_lock(&ctx->_audio_mu);
        ctx->_audio_retired = true;
        ctx->_audio_pipe = NULL;
        pthread_mutex_unlock(&ctx->_audio_mu);
        if (!ctx->_retired && ctx->_pipe) {
            MdCapturePipeline *pipe = ctx->_pipe;
            stopped_pipe = pipe;
            pthread_mutex_lock(&pipe->lock);
            pipe->running.store(false, std::memory_order_release);
            enc_to_destroy = pipe->encoder;
            pipe->encoder = NULL;
            pipe->enc_width = 0u;
            pipe->enc_height = 0u;
            pb_to_release = pipe->last_pixel_buffer;
            pipe->last_pixel_buffer = NULL;
            pipe->force_next_idr = true;
            pipe->reconfiguring = false;
            pipe->abr_fps_sync_scheduled = false;
            if (pipe->cb_context == ctx) {
                pipe->stream = nil;
                pipe->delegate = nil;
                pipe->cb_context = nil;
            }
            pthread_mutex_unlock(&pipe->lock);
            ctx->_retired = true;
            ctx->_pipe = NULL;
        }
        if (stopped_pipe != NULL) {
            mac_audio_restore_host_speaker(stopped_pipe);
        }
        if (enc_to_destroy != NULL) {
            md_hw_encoder_destroy(enc_to_destroy);
        }
        if (pb_to_release != NULL) {
            CFRelease(pb_to_release);
        }
        pthread_mutex_unlock(&ctx->_mu);
    }
}

@end

void md_macos_wake_display(void) {
    IOPMAssertionID assertion_id = 0;
    IOReturn ret = IOPMAssertionDeclareUserActivity(CFSTR("FastControl remote session activity"),
                                                    kIOPMUserActiveLocal,
                                                    &assertion_id);
    if (ret == kIOReturnSuccess && assertion_id != 0) {
        IOPMAssertionRelease(assertion_id);
    }
}

static void retire_and_stop_stream(SCStream *stream,
                                   MdCaptureStreamDelegate *delegate,
                                   MdCaptureCallbackContext *ctx) {
    @autoreleasepool {
        if (ctx != nil) {
            [ctx retire];
        }
        if (stream != nil) {
            if (delegate != nil) {
                NSError *rm_err = nil;
                [stream removeStreamOutput:delegate type:SCStreamOutputTypeScreen error:&rm_err];
                (void)rm_err;
                if (@available(macOS 13.0, *)) {
                    NSError *rm_aerr = nil;
                    [stream removeStreamOutput:delegate type:SCStreamOutputTypeAudio error:&rm_aerr];
                    (void)rm_aerr;
                }
            }
            MdScOpResult *box = [[MdScOpResult alloc] init];
            [stream stopCaptureWithCompletionHandler:^(NSError *err) {
                @autoreleasepool {
                    [box completeWithError:err];
                }
            }];
            NSError *stop_err = nil;
            (void)[box waitSeconds:2 outError:&stop_err];
        }
    }
}

static void stop_on_op_queue(MdCapturePipeline *pipe) {
    @autoreleasepool {
        SCStream *active_stream = nil;
        MdCaptureStreamDelegate *active_delegate = nil;
        MdCaptureCallbackContext *active_ctx = nil;

        pthread_mutex_lock(&pipe->lock);
        pipe->running.store(false, std::memory_order_release);
        active_stream = pipe->stream;
        active_delegate = pipe->delegate;
        active_ctx = pipe->cb_context;
        pipe->stream = nil;
        pipe->delegate = nil;
        pipe->cb_context = nil;
        pthread_mutex_unlock(&pipe->lock);

        retire_and_stop_stream(active_stream, active_delegate, active_ctx);
        dispatch_sync(pipe->sample_queue, ^{});
        dispatch_sync(pipe->audio_queue, ^{});
        release_encoder_and_buffer_after_drain(pipe);
        mac_audio_restore_host_speaker(pipe);
    }
}

static MdStatus start_on_op_queue(MdCapturePipeline *pipe) {
    @autoreleasepool {
        if (pipe->running.load(std::memory_order_acquire)) {
            return MD_OK;
        }
        if (!CGPreflightScreenCaptureAccess()) {
            mac_audio_restore_host_speaker(pipe);
            return MD_ERR_PERMISSION;
        }

        /* Always fully tear down any stale stream/encoder/pixel buffer before starting fresh. */
        bool has_stale = false;
        CaptureConfigSnapshot snap;
        pthread_mutex_lock(&pipe->lock);
        has_stale = (pipe->stream != nil || pipe->cb_context != nil ||
                     pipe->encoder != NULL || pipe->last_pixel_buffer != NULL);
        snap.target_width = pipe->target_width;
        snap.target_height = pipe->target_height;
        snap.fps = pipe->fps;
        snap.focus_window_id = pipe->focus_window_id;
        snap.crop_to_window = pipe->crop_to_window;
        snap.chroma_444 = (pipe->chroma_444 && pipe->codec == MD_CODEC_HEVC);
        snap.client_cursor = pipe->client_cursor;
        snap.capture_audio = pipe->capture_audio;
        pthread_mutex_unlock(&pipe->lock);

        if (has_stale) {
            stop_on_op_queue(pipe);
        }

        md_macos_wake_display();

        SCContentFilter *filter = nil;
        SCStreamConfiguration *cfg = nil;
        MdStatus f_st = build_filter_and_config(snap, &filter, &cfg);
        if (f_st != MD_OK) {
            if (f_st == MD_ERR_INVALID_ARG && snap.crop_to_window) {
                snap.focus_window_id = 0u;
                snap.crop_to_window = false;
                f_st = build_filter_and_config(snap, &filter, &cfg);
                if (f_st == MD_OK) {
                    pthread_mutex_lock(&pipe->lock);
                    pipe->focus_window_id = 0u;
                    pipe->crop_to_window = false;
                    publish_effective_state_locked(pipe);
                    pthread_mutex_unlock(&pipe->lock);
                }
            }
            if (f_st != MD_OK) {
                mac_audio_restore_host_speaker(pipe);
                return f_st;
            }
        }

        /* Reset audio accumulator before attaching a fresh stream (audio_queue is idle here). */
        pipe->audio_accum_frames = 0u;
        pipe->audio_silent_chunks = 0u;
        pipe->audio_last_sr = 48000u;

        MdCaptureCallbackContext *ctx = [[MdCaptureCallbackContext alloc] initWithPipeline:pipe];
        MdCaptureStreamDelegate *delegate = [[MdCaptureStreamDelegate alloc] initWithContext:ctx];
        SCStream *stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:delegate];
        NSError *add_err = nil;
        if (![stream addStreamOutput:delegate
                                type:SCStreamOutputTypeScreen
                  sampleHandlerQueue:pipe->sample_queue
                               error:&add_err]) {
            [ctx retire];
            mac_audio_restore_host_speaker(pipe);
            return MD_ERR_IO;
        }
        if (@available(macOS 13.0, *)) {
            NSError *aud_err = nil;
            (void)[stream addStreamOutput:delegate
                                     type:SCStreamOutputTypeAudio
                       sampleHandlerQueue:pipe->audio_queue
                                    error:&aud_err];
        }

        pthread_mutex_lock(&pipe->lock);
        pipe->stream = stream;
        pipe->delegate = delegate;
        pipe->cb_context = ctx;
        pipe->reconfiguring = false;
        pipe->abr_fps_sync_scheduled = false;
        pipe->desired_fps = snap.fps;
        pipe->applied_client_cursor = snap.client_cursor;
        pipe->applied_capture_audio = snap.capture_audio;
        pipe->running.store(true, std::memory_order_release);
        publish_effective_state_locked(pipe);
        pthread_mutex_unlock(&pipe->lock);

        MdScOpResult *box = [[MdScOpResult alloc] init];
        [stream startCaptureWithCompletionHandler:^(NSError *err) {
            @autoreleasepool {
                [box completeWithError:err];
            }
        }];

        NSError *start_err = nil;
        BOOL completed = [box waitSeconds:3 outError:&start_err];
        if (!completed || start_err != nil) {
            if (start_err != nil) {
                std::fprintf(stderr, "[screen] SCStream startCapture failed (audio=%d): %s (%ld)\n",
                             snap.capture_audio ? 1 : 0,
                             start_err.localizedDescription.UTF8String ?: "",
                             (long)start_err.code);
            }
            pthread_mutex_lock(&pipe->lock);
            pipe->running.store(false, std::memory_order_release);
            if (pipe->stream == stream) {
                pipe->stream = nil;
                pipe->delegate = nil;
                pipe->cb_context = nil;
            }
            pthread_mutex_unlock(&pipe->lock);

            retire_and_stop_stream(stream, delegate, ctx);
            dispatch_sync(pipe->sample_queue, ^{});
            dispatch_sync(pipe->audio_queue, ^{});
            release_encoder_and_buffer_after_drain(pipe);
            mac_audio_restore_host_speaker(pipe);
            if (completed && start_err != nil && snap.capture_audio) {
                /* Retry once without system audio so an audio-capture error never blocks video. */
                pthread_mutex_lock(&pipe->lock);
                pipe->capture_audio = false;
                pthread_mutex_lock(&pipe->audio_lock);
                pipe->audio_enabled_rt = false;
                pthread_mutex_unlock(&pipe->audio_lock);
                pthread_mutex_unlock(&pipe->lock);
                return start_on_op_queue(pipe);
            }
            return !completed ? MD_ERR_TIMEOUT : MD_ERR_PERMISSION;
        }

        if (snap.capture_audio) {
            mac_audio_mute_host_speaker(pipe);
        } else {
            mac_audio_restore_host_speaker(pipe);
        }

        return MD_OK;
    }
}

static MdStatus update_stream_filter_and_config(SCStream *stream,
                                                SCContentFilter *filter,
                                                SCStreamConfiguration *cfg,
                                                bool *out_filter_applied) {
    *out_filter_applied = false;

    MdScOpResult *f_box = [[MdScOpResult alloc] init];
    [stream updateContentFilter:filter completionHandler:^(NSError *err) {
        @autoreleasepool {
            [f_box completeWithError:err];
        }
    }];
    NSError *filter_err = nil;
    if (![f_box waitSeconds:2 outError:&filter_err]) {
        return MD_ERR_TIMEOUT;
    }
    if (filter_err != nil) {
        return MD_ERR_IO;
    }
    *out_filter_applied = true;

    MdScOpResult *c_box = [[MdScOpResult alloc] init];
    [stream updateConfiguration:cfg completionHandler:^(NSError *err) {
        @autoreleasepool {
            [c_box completeWithError:err];
        }
    }];
    NSError *cfg_err = nil;
    if (![c_box waitSeconds:2 outError:&cfg_err]) {
        return MD_ERR_TIMEOUT;
    }
    if (cfg_err != nil) {
        return MD_ERR_IO;
    }
    return MD_OK;
}

static void rebuild_stream_from_committed_on_op_queue(MdCapturePipeline *pipe) {
    stop_on_op_queue(pipe);
    (void)start_on_op_queue(pipe);
}

MdStatus md_capture_create(MdVideoCodec codec,
                           uint16_t width,
                           uint16_t height,
                           uint16_t fps,
                           uint32_t bitrate_kbps,
                           MdEncodedFrameCallback cb,
                           void *cb_ctx,
                           MdCapturePipeline **out_pipe) {
    if (!out_pipe || !cb) {
        return MD_ERR_INVALID_ARG;
    }
    if (codec != MD_CODEC_HEVC && codec != MD_CODEC_H264) {
        return MD_ERR_UNSUPPORTED;
    }

    @autoreleasepool {
        MdCapturePipeline *pipe = new MdCapturePipeline();
        pipe->codec = codec;
        pipe->target_width = (width == 0u || width >= 320u) ? width : 320u;
        pipe->target_height = (height == 0u || height >= 240u) ? height : 240u;
        pipe->fps = (fps >= 10u && fps <= 240u) ? fps : 120u;
        pipe->desired_fps = pipe->fps;
        pipe->bitrate_kbps = (bitrate_kbps >= 500u) ? bitrate_kbps : 65000u;
        pipe->focus_window_id = 0u;
        pipe->crop_to_window = false;
        pipe->chroma_444 = false;
        pipe->enc_chroma_444 = false;
        pipe->client_cursor = false;
        pipe->applied_client_cursor = false;
        pipe->capture_audio = false;
        pipe->applied_capture_audio = false;
        pipe->cb = cb;
        pipe->cb_ctx = cb_ctx;
        pipe->audio_cb = NULL;
        pipe->audio_cb_ctx = NULL;
        pipe->next_frame_id.store(1u, std::memory_order_relaxed);
        pipe->next_audio_seq.store(0u, std::memory_order_relaxed);
        pipe->running.store(false, std::memory_order_relaxed);
        pipe->eff_focus_window_id.store(0u, std::memory_order_relaxed);
        pipe->eff_crop_to_window.store(false, std::memory_order_relaxed);
        pipe->eff_codec.store((int)codec, std::memory_order_relaxed);
        pipe->op_queue = dispatch_queue_create("com.fastcontrol.capture.ops", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_attr_t sample_q_attr =
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        pipe->sample_queue = dispatch_queue_create("com.fastcontrol.capture.samples", sample_q_attr);
        dispatch_queue_attr_t audio_q_attr =
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        pipe->audio_queue = dispatch_queue_create("com.fastcontrol.capture.audio", audio_q_attr);
        pipe->audio_accum_frames = 0u;
        pipe->audio_silent_chunks = 0u;
        pipe->audio_last_sr = 48000u;
        pthread_mutex_init(&pipe->audio_lock, NULL);
        pipe->audio_enabled_rt = false;
        pipe->audio_cb_rt = NULL;
        pipe->audio_cb_ctx_rt = NULL;
        pipe->encoder = NULL;
        pipe->enc_codec = codec;
        pipe->enc_width = 0u;
        pipe->enc_height = 0u;
        pipe->last_pixel_buffer = NULL;
        pipe->force_next_idr = true;
        pipe->reconfiguring = false;
        pipe->abr_fps_sync_scheduled = false;
        pipe->sample_seq = 0u;
        pipe->focus_epoch = 1u;
        pipe->stream = nil;
        pipe->delegate = nil;
        pipe->cb_context = nil;
        pipe->host_muted_by_us = false;
        pipe->host_muted_per_channel = false;
        pipe->host_muted_dev = kAudioObjectUnknown;
        pthread_mutex_init(&pipe->lock, NULL);

        mac_audio_recover_stale_mute_file();

        *out_pipe = pipe;
        return MD_OK;
    }
}

void md_capture_set_chroma_444(MdCapturePipeline *pipe, bool chroma_444) {
    if (!pipe) return;
    pthread_mutex_lock(&pipe->lock);
    pipe->chroma_444 = chroma_444;
    pthread_mutex_unlock(&pipe->lock);
}

void md_capture_set_client_cursor(MdCapturePipeline *pipe, bool client_cursor) {
    if (!pipe) return;
    pthread_mutex_lock(&pipe->lock);
    pipe->client_cursor = client_cursor;
    pthread_mutex_unlock(&pipe->lock);
}

void md_capture_set_audio(MdCapturePipeline *pipe,
                          bool enabled,
                          MdCapturedAudioCallback cb,
                          void *cb_ctx) {
    if (!pipe) return;
    pthread_mutex_lock(&pipe->lock);
    pipe->capture_audio = enabled;
    pipe->audio_cb = cb;
    pipe->audio_cb_ctx = cb_ctx;
    pthread_mutex_lock(&pipe->audio_lock);
    pipe->audio_enabled_rt = enabled;
    pipe->audio_cb_rt = cb;
    pipe->audio_cb_ctx_rt = cb_ctx;
    pthread_mutex_unlock(&pipe->audio_lock);
    pthread_mutex_unlock(&pipe->lock);
}

bool md_capture_is_running(const MdCapturePipeline *pipe) {
    return pipe != NULL && pipe->running.load(std::memory_order_acquire);
}

bool md_capture_has_retained_resources(const MdCapturePipeline *pipe) {
    if (!pipe) {
        return false;
    }
    MdCapturePipeline *p = (MdCapturePipeline *)pipe;
    pthread_mutex_lock(&p->lock);
    bool retained = (p->encoder != NULL || p->last_pixel_buffer != NULL ||
                     p->stream != nil || p->delegate != nil || p->cb_context != nil);
    pthread_mutex_unlock(&p->lock);
    return retained;
}

void md_capture_simulate_stream_error(MdCapturePipeline *pipe) {
    if (!pipe) {
        return;
    }
    @autoreleasepool {
        MdCaptureStreamDelegate *delegate = nil;
        SCStream *stream = nil;
        pthread_mutex_lock(&pipe->lock);
        delegate = pipe->delegate;
        stream = pipe->stream;
        pthread_mutex_unlock(&pipe->lock);
        if (delegate != nil) {
            NSError *err = [NSError errorWithDomain:@"FastControlTest" code:1 userInfo:nil];
            [delegate stream:stream didStopWithError:err];
        } else {
            md_capture_stop(pipe);
        }
    }
}

void md_capture_get_effective_focus(const MdCapturePipeline *pipe,
                                    uint32_t *out_window_id,
                                    bool *out_cropped) {
    if (!pipe) {
        if (out_window_id) *out_window_id = 0u;
        if (out_cropped) *out_cropped = false;
        return;
    }
    bool cropped = pipe->eff_crop_to_window.load(std::memory_order_acquire);
    uint32_t wid = cropped ? pipe->eff_focus_window_id.load(std::memory_order_acquire) : 0u;
    if (out_window_id) *out_window_id = wid;
    if (out_cropped) *out_cropped = cropped && (wid != 0u);
}

MdVideoCodec md_capture_get_effective_codec(const MdCapturePipeline *pipe) {
    if (!pipe) {
        return MD_CODEC_HEVC;
    }
    int c = pipe->eff_codec.load(std::memory_order_acquire);
    return (c == (int)MD_CODEC_H264) ? MD_CODEC_H264 : MD_CODEC_HEVC;
}

MdStatus md_capture_start(MdCapturePipeline *pipe) {
    if (!pipe) {
        return MD_ERR_INVALID_ARG;
    }
    @autoreleasepool {
        __block MdStatus st = MD_OK;
        dispatch_sync(pipe->op_queue, ^{
            @autoreleasepool {
                st = start_on_op_queue(pipe);
            }
        });
        return st;
    }
}

MdStatus md_capture_set_focus_window(MdCapturePipeline *pipe, uint32_t window_id, bool crop) {
    if (!pipe) {
        return MD_ERR_INVALID_ARG;
    }
    @autoreleasepool {
        __block MdStatus st = MD_OK;
        dispatch_sync(pipe->op_queue, ^{
            @autoreleasepool {
                CaptureConfigSnapshot prev_snap;
                CaptureConfigSnapshot candidate;
                SCStream *active_stream = nil;
                bool is_running = false;

                pthread_mutex_lock(&pipe->lock);
                prev_snap.target_width = pipe->target_width;
                prev_snap.target_height = pipe->target_height;
                prev_snap.fps = pipe->fps;
                prev_snap.focus_window_id = pipe->focus_window_id;
                prev_snap.crop_to_window = pipe->crop_to_window;
                prev_snap.chroma_444 = (pipe->chroma_444 && pipe->codec == MD_CODEC_HEVC);
                prev_snap.client_cursor = pipe->client_cursor;
                prev_snap.capture_audio = pipe->capture_audio;

                candidate = prev_snap;
                candidate.focus_window_id = (crop && window_id != 0u) ? window_id : 0u;
                candidate.crop_to_window = crop && (window_id != 0u);
                active_stream = pipe->stream;
                is_running = pipe->running.load(std::memory_order_acquire);
                pthread_mutex_unlock(&pipe->lock);

                if (!is_running || active_stream == nil) {
                    if (candidate.crop_to_window && CGPreflightScreenCaptureAccess()) {
                        SCContentFilter *probe_filter = nil;
                        SCStreamConfiguration *probe_cfg = nil;
                        MdStatus v_st = build_filter_and_config(candidate, &probe_filter, &probe_cfg);
                        if (v_st != MD_OK) {
                            st = v_st;
                            return;
                        }
                    }
                    pthread_mutex_lock(&pipe->lock);
                    pipe->focus_window_id = candidate.focus_window_id;
                    pipe->crop_to_window = candidate.crop_to_window;
                    pipe->focus_epoch += 1u;
                    publish_effective_state_locked(pipe);
                    pthread_mutex_unlock(&pipe->lock);
                    st = MD_OK;
                    return;
                }

                SCContentFilter *new_filter = nil;
                SCStreamConfiguration *new_cfg = nil;
                MdStatus build_st = build_filter_and_config(candidate, &new_filter, &new_cfg);
                if (build_st != MD_OK) {
                    st = build_st;
                    return;
                }

                bool filter_applied = false;
                MdStatus upd_st = update_stream_filter_and_config(
                    active_stream, new_filter, new_cfg, &filter_applied);
                if (upd_st != MD_OK) {
                    if (upd_st == MD_ERR_TIMEOUT) {
                        rebuild_stream_from_committed_on_op_queue(pipe);
                    } else if (filter_applied) {
                        SCContentFilter *prev_filter = nil;
                        SCStreamConfiguration *prev_cfg = nil;
                        bool rb_ok = false;
                        if (build_filter_and_config(prev_snap, &prev_filter, &prev_cfg) == MD_OK) {
                            bool ignored = false;
                            rb_ok = (update_stream_filter_and_config(
                                         active_stream, prev_filter, prev_cfg, &ignored) == MD_OK);
                        }
                        if (!rb_ok) {
                            rebuild_stream_from_committed_on_op_queue(pipe);
                        }
                    }
                    st = upd_st;
                    return;
                }

                CVPixelBufferRef stale_pb = NULL;
                pthread_mutex_lock(&pipe->lock);
                pipe->focus_window_id = candidate.focus_window_id;
                pipe->crop_to_window = candidate.crop_to_window;
                pipe->focus_epoch += 1u;
                stale_pb = pipe->last_pixel_buffer;
                pipe->last_pixel_buffer = NULL;
                pipe->force_next_idr = true;
                publish_effective_state_locked(pipe);
                if (pipe->encoder) {
                    (void)md_hw_encoder_force_keyframe(pipe->encoder);
                }
                pthread_mutex_unlock(&pipe->lock);
                if (stale_pb != NULL) {
                    CFRelease(stale_pb);
                }
                st = MD_OK;
            }
        });
        return st;
    }
}

MdStatus md_capture_reconfigure(MdCapturePipeline *pipe,
                                MdVideoCodec codec,
                                uint16_t width,
                                uint16_t height,
                                uint16_t fps,
                                uint32_t bitrate_kbps) {
    if (!pipe) {
        return MD_ERR_INVALID_ARG;
    }
    if (codec != MD_CODEC_HEVC && codec != MD_CODEC_H264) {
        return MD_ERR_UNSUPPORTED;
    }

    @autoreleasepool {
        __block MdStatus st = MD_OK;
        dispatch_sync(pipe->op_queue, ^{
            @autoreleasepool {
                CaptureConfigSnapshot candidate;
                SCStream *active_stream = nil;
                bool is_running = false;
                bool dims_changed = false;
                bool stream_cfg_changed = false;
                bool codec_changed = false;
                uint16_t val_w = 0u;
                uint16_t val_h = 0u;
                uint16_t new_w = 0u;
                uint16_t new_h = 0u;
                uint16_t new_fps = 0u;
                uint32_t new_kbps = 0u;

                pthread_mutex_lock(&pipe->lock);
                new_w = (width == 0u || width >= 320u) ? width : pipe->target_width;
                new_h = (height == 0u || height >= 240u) ? height : pipe->target_height;
                new_fps = (fps >= 10u && fps <= 240u) ? fps : pipe->fps;
                new_kbps = (bitrate_kbps >= 500u) ? bitrate_kbps : pipe->bitrate_kbps;

                bool req_444 = (pipe->chroma_444 && codec == MD_CODEC_HEVC);
                bool req_client_cursor = pipe->client_cursor;
                bool req_capture_audio = pipe->capture_audio;
                codec_changed = (pipe->codec != codec || pipe->enc_chroma_444 != req_444);
                dims_changed = (new_w != pipe->target_width || new_h != pipe->target_height);
                stream_cfg_changed = dims_changed || (new_fps != pipe->fps) ||
                                     (pipe->enc_chroma_444 != req_444) ||
                                     (pipe->applied_client_cursor != req_client_cursor) ||
                                     (pipe->applied_capture_audio != req_capture_audio);
                val_w = (pipe->encoder != NULL && pipe->enc_width >= 64u && !dims_changed)
                            ? pipe->enc_width
                            : (new_w >= 64u ? new_w : (pipe->enc_width >= 64u ? pipe->enc_width : 1920u));
                val_h = (pipe->encoder != NULL && pipe->enc_height >= 64u && !dims_changed)
                            ? pipe->enc_height
                            : (new_h >= 64u ? new_h : (pipe->enc_height >= 64u ? pipe->enc_height : 1080u));

                candidate.target_width = new_w;
                candidate.target_height = new_h;
                candidate.fps = new_fps;
                candidate.focus_window_id = pipe->focus_window_id;
                candidate.crop_to_window = pipe->crop_to_window;
                candidate.chroma_444 = req_444;
                candidate.client_cursor = req_client_cursor;
                candidate.capture_audio = req_capture_audio;
                active_stream = pipe->stream;
                is_running = pipe->running.load(std::memory_order_acquire);
                pthread_mutex_unlock(&pipe->lock);

                MdHardwareEncoder *validated_enc = NULL;
                if (codec_changed) {
                    MdStatus enc_st = md_hw_encoder_create_ex(codec,
                                                              val_w,
                                                              val_h,
                                                              new_fps,
                                                              new_kbps,
                                                              req_444,
                                                              capture_on_encoded_frame,
                                                              pipe,
                                                              &validated_enc);
                    if (enc_st != MD_OK || validated_enc == NULL) {
                        st = (enc_st != MD_OK) ? enc_st : MD_ERR_UNSUPPORTED;
                        return;
                    }
                }

                if (is_running && active_stream != nil && stream_cfg_changed) {
                    SCContentFilter *unused_filter = nil;
                    SCStreamConfiguration *cfg = nil;
                    MdStatus build_st = build_filter_and_config(candidate, &unused_filter, &cfg);
                    if (build_st != MD_OK) {
                        if (validated_enc != NULL) {
                            md_hw_encoder_destroy(validated_enc);
                        }
                        st = build_st;
                        return;
                    }

                    MdScOpResult *box = [[MdScOpResult alloc] init];
                    [active_stream updateConfiguration:cfg completionHandler:^(NSError *err) {
                        @autoreleasepool {
                            [box completeWithError:err];
                        }
                    }];
                    NSError *cfg_err = nil;
                    BOOL completed = [box waitSeconds:2 outError:&cfg_err];
                    if (!completed || cfg_err != nil) {
                        if (validated_enc != NULL) {
                            md_hw_encoder_destroy(validated_enc);
                        }
                        if (!completed) {
                            rebuild_stream_from_committed_on_op_queue(pipe);
                            st = MD_ERR_TIMEOUT;
                        } else {
                            st = MD_ERR_IO;
                        }
                        return;
                    }
                }

                CVPixelBufferRef stale_pb = NULL;
                bool trigger_post_switch_idr = false;

                if (validated_enc != NULL) {
                    pthread_mutex_lock(&pipe->lock);
                    pipe->reconfiguring = true;
                    pthread_mutex_unlock(&pipe->lock);

                    dispatch_sync(pipe->sample_queue, ^{});

                    MdHardwareEncoder *enc_to_destroy = NULL;
                    bool install_validated = false;
                    pthread_mutex_lock(&pipe->lock);
                    enc_to_destroy = pipe->encoder;
                    pipe->encoder = NULL;
                    install_validated = pipe->running.load(std::memory_order_acquire) &&
                                        !dims_changed &&
                                        pipe->enc_width == val_w &&
                                        pipe->enc_height == val_h;
                    pthread_mutex_unlock(&pipe->lock);

                    if (enc_to_destroy != NULL) {
                        md_hw_encoder_destroy(enc_to_destroy);
                    }

                    MdVideoCodec actual_codec = md_hw_encoder_get_codec(validated_enc);
                    pthread_mutex_lock(&pipe->lock);
                    pipe->codec = actual_codec;
                    pipe->target_width = new_w;
                    pipe->target_height = new_h;
                    pipe->fps = new_fps;
                    pipe->desired_fps = new_fps;
                    pipe->bitrate_kbps = new_kbps;
                    pipe->applied_client_cursor = candidate.client_cursor;
                    pipe->applied_capture_audio = candidate.capture_audio;
                    if (dims_changed) {
                        pipe->focus_epoch += 1u;
                        stale_pb = pipe->last_pixel_buffer;
                        pipe->last_pixel_buffer = NULL;
                    }
                    publish_effective_state_locked(pipe);

                    if (install_validated && pipe->running.load(std::memory_order_acquire)) {
                        pipe->encoder = validated_enc;
                        pipe->enc_codec = actual_codec;
                        pipe->enc_chroma_444 = (actual_codec == MD_CODEC_HEVC) ? req_444 : false;
                        pipe->enc_width = val_w;
                        pipe->enc_height = val_h;
                        pipe->force_next_idr = true;
                        validated_enc = NULL;
                        trigger_post_switch_idr = (pipe->last_pixel_buffer != NULL);
                    } else {
                        pipe->enc_width = 0u;
                        pipe->enc_height = 0u;
                        pipe->force_next_idr = true;
                    }
                    pipe->reconfiguring = false;
                    pthread_mutex_unlock(&pipe->lock);

                    if (validated_enc != NULL) {
                        md_hw_encoder_destroy(validated_enc);
                    }
                } else {
                    pthread_mutex_lock(&pipe->lock);
                    pipe->codec = codec;
                    pipe->target_width = new_w;
                    pipe->target_height = new_h;
                    pipe->fps = new_fps;
                    pipe->desired_fps = new_fps;
                    pipe->bitrate_kbps = new_kbps;
                    pipe->applied_client_cursor = candidate.client_cursor;
                    pipe->applied_capture_audio = candidate.capture_audio;
                    if (dims_changed) {
                        pipe->focus_epoch += 1u;
                        stale_pb = pipe->last_pixel_buffer;
                        pipe->last_pixel_buffer = NULL;
                    }
                    publish_effective_state_locked(pipe);

                    if (pipe->encoder != NULL) {
                        (void)md_hw_encoder_reconfigure(pipe->encoder, pipe->bitrate_kbps, pipe->fps);
                        if (dims_changed) {
                            pipe->force_next_idr = true;
                            (void)md_hw_encoder_force_keyframe(pipe->encoder);
                        }
                    }
                    pthread_mutex_unlock(&pipe->lock);
                }

                if (stale_pb != NULL) {
                    CFRelease(stale_pb);
                }
                if (trigger_post_switch_idr) {
                    (void)md_capture_force_keyframe(pipe);
                }
                if (is_running) {
                    if (candidate.capture_audio) {
                        mac_audio_mute_host_speaker(pipe);
                    } else {
                        mac_audio_restore_host_speaker(pipe);
                    }
                }
                st = MD_OK;
            }
        });
        return st;
    }
}

MdStatus md_capture_force_keyframe(MdCapturePipeline *pipe) {
    if (!pipe) {
        return MD_ERR_INVALID_ARG;
    }

    @autoreleasepool {
        MdCaptureCallbackContext *ctx = nil;
        dispatch_queue_t sq = nil;
        uint64_t req_sample_seq = 0u;
        uint64_t req_focus_epoch = 0u;
        MdStatus st = MD_OK;

        pthread_mutex_lock(&pipe->lock);
        pipe->force_next_idr = true;
        if (pipe->encoder) {
            st = md_hw_encoder_force_keyframe(pipe->encoder);
        }
        if (pipe->running.load(std::memory_order_acquire) && pipe->cb_context != nil) {
            ctx = pipe->cb_context;
            sq = pipe->sample_queue;
            req_sample_seq = pipe->sample_seq;
            req_focus_epoch = pipe->focus_epoch;
        }
        pthread_mutex_unlock(&pipe->lock);

        if (ctx != nil && sq != nil) {
            dispatch_async(sq, ^{
                @autoreleasepool {
                    pthread_mutex_lock(&ctx->_mu);
                    if (!ctx->_retired && ctx->_pipe != NULL) {
                        MdCapturePipeline *p = ctx->_pipe;
                        pthread_mutex_lock(&p->lock);
                        if (p->running.load(std::memory_order_acquire) &&
                            !p->reconfiguring &&
                            p->encoder != NULL &&
                            p->last_pixel_buffer != NULL &&
                            p->force_next_idr &&
                            p->sample_seq == req_sample_seq &&
                            p->focus_epoch == req_focus_epoch) {
                            uint16_t pb_w = even_clamp((double)CVPixelBufferGetWidth(p->last_pixel_buffer), 64u, kMacCaptureMaxW);
                            uint16_t pb_h = even_clamp((double)CVPixelBufferGetHeight(p->last_pixel_buffer), 64u, kMacCaptureMaxH);
                            if (pb_w == p->enc_width && pb_h == p->enc_height) {
                                uint64_t now_us = md_now_us();
                                p->force_next_idr = false;
                                if (md_hw_encoder_encode_pixel_buffer(
                                        p->encoder, p->last_pixel_buffer, 0u, now_us, now_us, true) != MD_OK) {
                                    p->force_next_idr = true;
                                }
                            }
                        }
                        pthread_mutex_unlock(&p->lock);
                    }
                    pthread_mutex_unlock(&ctx->_mu);
                }
            });
        }

        return st;
    }
}

MdStatus md_capture_set_bitrate(MdCapturePipeline *pipe, uint32_t bitrate_kbps, uint32_t fps) {
    if (!pipe) {
        return MD_ERR_INVALID_ARG;
    }

    @autoreleasepool {
        bool schedule_sync = false;
        MdCaptureCallbackContext *ctx = nil;
        dispatch_queue_t oq = nil;

        pthread_mutex_lock(&pipe->lock);
        if (bitrate_kbps >= 500u) {
            pipe->bitrate_kbps = bitrate_kbps;
        }
        bool running = pipe->running.load(std::memory_order_acquire);
        if (fps >= 10u && fps <= 240u) {
            uint16_t req_fps = (uint16_t)fps;
            pipe->desired_fps = req_fps;
            if (!running) {
                pipe->fps = req_fps;
            } else if (pipe->desired_fps != pipe->fps &&
                       !pipe->abr_fps_sync_scheduled &&
                       pipe->cb_context != nil) {
                pipe->abr_fps_sync_scheduled = true;
                schedule_sync = true;
                ctx = pipe->cb_context;
                oq = pipe->op_queue;
            }
        }
        if (pipe->encoder) {
            (void)md_hw_encoder_reconfigure(pipe->encoder, pipe->bitrate_kbps, pipe->fps);
        }
        pthread_mutex_unlock(&pipe->lock);

        if (schedule_sync && ctx != nil && oq != nil) {
            dispatch_async(oq, ^{
                @autoreleasepool {
                    for (int iter = 0; iter < 16; ++iter) {
                        @autoreleasepool {
                            CaptureConfigSnapshot snap;
                            SCStream *active_stream = nil;
                            uint16_t target_fps = 0u;
                            bool ok_to_update = false;

                            pthread_mutex_lock(&ctx->_mu);
                            if (!ctx->_retired && ctx->_pipe != NULL) {
                                MdCapturePipeline *p = ctx->_pipe;
                                pthread_mutex_lock(&p->lock);
                                if (p->running.load(std::memory_order_acquire) && p->stream != nil &&
                                    p->desired_fps != p->fps) {
                                    target_fps = p->desired_fps;
                                    snap.target_width = p->target_width;
                                    snap.target_height = p->target_height;
                                    snap.fps = target_fps;
                                    snap.focus_window_id = p->focus_window_id;
                                    snap.crop_to_window = p->crop_to_window;
                                    snap.chroma_444 = (p->chroma_444 && p->codec == MD_CODEC_HEVC);
                                    snap.client_cursor = p->client_cursor;
                                    snap.capture_audio = p->capture_audio;
                                    active_stream = p->stream;
                                    ok_to_update = true;
                                } else {
                                    p->abr_fps_sync_scheduled = false;
                                }
                                pthread_mutex_unlock(&p->lock);
                            }
                            pthread_mutex_unlock(&ctx->_mu);

                            if (!ok_to_update || active_stream == nil) {
                                return;
                            }

                            SCContentFilter *unused_filter = nil;
                            SCStreamConfiguration *cfg = nil;
                            if (build_filter_and_config(snap, &unused_filter, &cfg) != MD_OK) {
                                pthread_mutex_lock(&ctx->_mu);
                                if (!ctx->_retired && ctx->_pipe != NULL) {
                                    MdCapturePipeline *p = ctx->_pipe;
                                    pthread_mutex_lock(&p->lock);
                                    p->abr_fps_sync_scheduled = false;
                                    if (p->desired_fps == target_fps) {
                                        p->desired_fps = p->fps;
                                    }
                                    pthread_mutex_unlock(&p->lock);
                                }
                                pthread_mutex_unlock(&ctx->_mu);
                                return;
                            }

                            MdScOpResult *box = [[MdScOpResult alloc] init];
                            [active_stream updateConfiguration:cfg completionHandler:^(NSError *err) {
                                @autoreleasepool {
                                    [box completeWithError:err];
                                }
                            }];
                            NSError *cfg_err = nil;
                            BOOL completed = [box waitSeconds:2 outError:&cfg_err];
                            if (!completed) {
                                MdCapturePipeline *rebuild_pipe = NULL;
                                pthread_mutex_lock(&ctx->_mu);
                                if (!ctx->_retired && ctx->_pipe != NULL) {
                                    MdCapturePipeline *p = ctx->_pipe;
                                    pthread_mutex_lock(&p->lock);
                                    p->abr_fps_sync_scheduled = false;
                                    p->desired_fps = p->fps;
                                    if (p->running.load(std::memory_order_acquire) && p->stream == active_stream) {
                                        rebuild_pipe = p;
                                    }
                                    pthread_mutex_unlock(&p->lock);
                                }
                                pthread_mutex_unlock(&ctx->_mu);
                                if (rebuild_pipe != NULL) {
                                    rebuild_stream_from_committed_on_op_queue(rebuild_pipe);
                                }
                                return;
                            }

                            if (cfg_err != nil) {
                                bool retry_newer = false;
                                pthread_mutex_lock(&ctx->_mu);
                                if (!ctx->_retired && ctx->_pipe != NULL) {
                                    MdCapturePipeline *p = ctx->_pipe;
                                    pthread_mutex_lock(&p->lock);
                                    if (p->running.load(std::memory_order_acquire) &&
                                        p->stream == active_stream &&
                                        p->desired_fps != target_fps &&
                                        p->desired_fps != p->fps &&
                                        iter + 1 < 16) {
                                        retry_newer = true;
                                    } else {
                                        if (p->desired_fps == target_fps) {
                                            p->desired_fps = p->fps;
                                        }
                                        p->abr_fps_sync_scheduled = false;
                                    }
                                    pthread_mutex_unlock(&p->lock);
                                }
                                pthread_mutex_unlock(&ctx->_mu);
                                if (retry_newer) {
                                    continue;
                                }
                                return;
                            }

                            bool more_work = false;
                            pthread_mutex_lock(&ctx->_mu);
                            if (!ctx->_retired && ctx->_pipe != NULL) {
                                MdCapturePipeline *p = ctx->_pipe;
                                pthread_mutex_lock(&p->lock);
                                if (p->running.load(std::memory_order_acquire) && p->stream == active_stream) {
                                    p->fps = target_fps;
                                    if (p->encoder != NULL) {
                                        (void)md_hw_encoder_reconfigure(p->encoder, p->bitrate_kbps, p->fps);
                                    }
                                    if (p->desired_fps != p->fps && iter + 1 < 16) {
                                        more_work = true;
                                    } else {
                                        p->abr_fps_sync_scheduled = false;
                                    }
                                } else {
                                    p->abr_fps_sync_scheduled = false;
                                }
                                pthread_mutex_unlock(&p->lock);
                            }
                            pthread_mutex_unlock(&ctx->_mu);

                            if (!more_work) {
                                return;
                            }
                        }
                    }
                }
            });
        }

        return MD_OK;
    }
}

void md_capture_stop(MdCapturePipeline *pipe) {
    if (!pipe) {
        return;
    }
    @autoreleasepool {
        dispatch_sync(pipe->op_queue, ^{
            @autoreleasepool {
                stop_on_op_queue(pipe);
            }
        });
    }
}

void md_capture_destroy(MdCapturePipeline *pipe) {
    if (!pipe) {
        return;
    }
    @autoreleasepool {
        md_capture_stop(pipe);
        pthread_mutex_destroy(&pipe->audio_lock);
        pthread_mutex_destroy(&pipe->lock);
        delete pipe;
    }
}

void *md_macos_begin_latency_critical_activity(void) {
    @autoreleasepool {
        NSActivityOptions opts =
            NSActivityUserInitiated | NSActivityIdleDisplaySleepDisabled | NSActivityLatencyCritical;
        id<NSObject> activity =
            [[NSProcessInfo processInfo] beginActivityWithOptions:opts
                                                           reason:@"FastControl Live Screen Streaming"];
        if (activity == nil) {
            return NULL;
        }
        return (void *)CFBridgingRetain(activity);
    }
}

void md_macos_end_latency_critical_activity(void *token) {
    if (!token) {
        return;
    }
    @autoreleasepool {
        id<NSObject> activity = CFBridgingRelease(token);
        if (activity != nil) {
            [[NSProcessInfo processInfo] endActivity:activity];
        }
    }
}
